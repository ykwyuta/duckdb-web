#include "web/web_server.hpp"
#include "web/json.hpp"

#include "duckdb/common/no_destructor.hpp"
#include "duckdb/common/string_util.hpp"

// vendored code with statics we do not control
DUCKDB_ALLOW_STATIC_LIFETIME_BEGIN
#include "httplib.hpp"
DUCKDB_ALLOW_STATIC_LIFETIME_END

namespace duckdb {
namespace web {

namespace httplib = duckdb_httplib;

static constexpr const char *JSON_CONTENT_TYPE = "application/json; charset=utf-8";

WebServer::WebServer() {
}

WebServer::~WebServer() {
	StopInternal();
}

WebServer &WebServer::Instance() {
	static NoDestructor<WebServer> instance;
	return *instance;
}

//===--------------------------------------------------------------------===//
// Lifecycle
//===--------------------------------------------------------------------===//
string WebServer::Start(DatabaseInstance &database, const WebServerConfig &new_config) {
	std::lock_guard<std::mutex> guard(lifecycle_lock);
	if (running) {
		if (db.get() == &database && config.port == new_config.port && config.host == new_config.host) {
			return url;
		}
		StopInternal();
	}
	config = new_config;
	db = database.shared_from_this();
	store.Open(config.data_dir);
	if (store.List().empty()) {
		store.Create("Welcome", {"-- Welcome to the DuckDB Web UI!\n"
		                         "-- Run a cell with Ctrl+Enter (Cmd+Enter on macOS), or Shift+Enter to run and "
		                         "move on.\nSELECT 'Hello, DuckDB!' AS greeting, version() AS version;",
		                         "SELECT range AS i, i * i AS square, random() AS noise\nFROM range(1000);"});
	}
	events.Reset();
	server = make_uniq<httplib::Server>();
	server->new_task_queue = [] {
		return new httplib::ThreadPool(8, 64);
	};
	server->set_payload_max_length(static_cast<size_t>(1) << 31);
	server->set_read_timeout(300, 0);
	server->set_write_timeout(60, 0);
	RegisterRoutes();

	int port = static_cast<int>(config.port);
	if (port == 0) {
		port = server->bind_to_any_port(config.host);
		if (port < 0) {
			server.reset();
			db.reset();
			throw IOException("Could not bind the web UI server to %s", config.host);
		}
	} else if (!server->bind_to_port(config.host, port)) {
		server.reset();
		db.reset();
		throw IOException("Could not bind the web UI server to %s:%d (is the port already in use? Change it with "
		                  "SET web_ui_port = ...)",
		                  config.host, port);
	}
	bound_port = port;
	auto display_host = config.host;
	if (display_host == "0.0.0.0" || display_host == "::" || display_host.empty()) {
		display_host = "localhost";
	} else if (display_host.find(':') != string::npos) {
		display_host = "[" + display_host + "]";
	}
	url = "http://" + display_host + ":" + std::to_string(port);
	auto server_ptr = server.get();
	listener = std::thread([server_ptr]() { server_ptr->listen_after_bind(); });
	server->wait_until_ready();
	{
		std::lock_guard<std::mutex> monitor_guard(monitor_lock);
		monitor_stop = false;
		catalog_signature.clear();
	}
	monitor = std::thread([this]() { MonitorLoop(); });
	running = true;
	return url;
}

void WebServer::StopInternal() {
	if (!server) {
		return;
	}
	running = false;
	events.Stop();
	{
		std::lock_guard<std::mutex> guard(monitor_lock);
		monitor_stop = true;
	}
	monitor_cv.notify_all();
	if (monitor.joinable()) {
		monitor.join();
	}
	{
		std::lock_guard<std::mutex> guard(sessions_lock);
		for (auto &session : sessions) {
			session.second->connection->Interrupt();
		}
	}
	server->stop();
	if (listener.joinable()) {
		listener.join();
	}
	server.reset();
	{
		std::lock_guard<std::mutex> guard(sessions_lock);
		sessions.clear();
	}
	db.reset();
	url.clear();
}

string WebServer::Stop() {
	std::lock_guard<std::mutex> guard(lifecycle_lock);
	if (!running) {
		return "The web UI server is not running";
	}
	auto old_url = url;
	StopInternal();
	return "Stopped the web UI server at " + old_url;
}

bool WebServer::IsRunning() {
	return running;
}

string WebServer::GetUrl() {
	std::lock_guard<std::mutex> guard(lifecycle_lock);
	return url;
}

void WebServer::MonitorLoop() {
	unique_ptr<Connection> connection;
	try {
		connection = NewConnection();
	} catch (std::exception &) {
		return;
	}
	int64_t last_check = 0;
	while (true) {
		bool any_running = false;
		bool check_requested;
		{
			std::unique_lock<std::mutex> guard(monitor_lock);
			monitor_cv.wait_for(guard, std::chrono::milliseconds(400),
			                    [&]() { return monitor_stop || catalog_check_requested; });
			if (monitor_stop) {
				return;
			}
			check_requested = catalog_check_requested;
			catalog_check_requested = false;
		}
		// report progress of running queries
		vector<shared_ptr<NotebookSession>> active;
		{
			std::lock_guard<std::mutex> guard(sessions_lock);
			for (auto &entry : sessions) {
				active.push_back(entry.second);
			}
		}
		for (auto &session : active) {
			shared_ptr<CellResult> current;
			{
				std::lock_guard<std::mutex> guard(session->state_lock);
				current = session->running;
			}
			if (!current) {
				continue;
			}
			any_running = true;
			double progress = session->connection->GetQueryProgress();
			JsonWriter writer;
			writer.BeginObject();
			writer.Field("notebook_id", current->notebook_id).Field("cell_id", current->cell_id);
			writer.Field("run_id", current->run_id);
			writer.Key("progress").Double(progress);
			writer.Field("elapsed_ms", static_cast<double>(NowMillis() - current->started));
			writer.EndObject();
			events.Publish("cell_progress", writer.Take());
		}
		// catalog changes made by other connections (e.g. the CLI) are picked up here; skip while queries run
		auto now = NowMillis();
		if (check_requested || (!any_running && now - last_check >= 1000)) {
			last_check = now;
			CheckCatalog(*connection);
		}
	}
}

//===--------------------------------------------------------------------===//
// Events
//===--------------------------------------------------------------------===//
void WebServer::PublishNotebook(const NotebookData &notebook, const string &origin) {
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("origin", origin);
	writer.Key("notebook").Raw(notebook.ToJson());
	writer.EndObject();
	events.Publish("notebook", writer.Take());
}

void WebServer::PublishNotebookList() {
	JsonWriter writer;
	writer.BeginObject();
	writer.Key("notebooks").BeginArray();
	for (auto &notebook : store.List()) {
		writer.Raw(notebook.SummaryJson());
	}
	writer.EndArray();
	writer.EndObject();
	events.Publish("notebooks", writer.Take());
}

void WebServer::PublishCellState(const CellResult &result) {
	events.Publish("cell_state", result.StateJson());
}

void WebServer::PublishActivity(const string &source, const string &action, const string &detail) {
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("source", source).Field("action", action).Field("detail", detail).Field("time", NowMillis());
	writer.EndObject();
	events.Publish("activity", writer.Take());
}

void WebServer::SetActiveNotebook(const string &notebook_id) {
	std::lock_guard<std::mutex> guard(active_lock);
	active_notebook = notebook_id;
}

string WebServer::ResolveNotebook(const string &notebook_id) {
	NotebookData notebook;
	if (!notebook_id.empty()) {
		if (!store.TryGet(notebook_id, notebook)) {
			throw InvalidInputException("Notebook \"%s\" does not exist", notebook_id);
		}
		return notebook_id;
	}
	{
		std::lock_guard<std::mutex> guard(active_lock);
		if (!active_notebook.empty() && store.TryGet(active_notebook, notebook)) {
			return active_notebook;
		}
	}
	auto notebooks = store.List();
	if (!notebooks.empty()) {
		auto latest = notebooks[0];
		for (auto &entry : notebooks) {
			if (entry.updated > latest.updated) {
				latest = entry;
			}
		}
		return latest.id;
	}
	auto created = store.Create("Notebook", {});
	PublishNotebookList();
	return created.id;
}

//===--------------------------------------------------------------------===//
// HTTP
//===--------------------------------------------------------------------===//
static string HostWithoutPort(const string &host) {
	if (!host.empty() && host[0] == '[') {
		auto end = host.find(']');
		return end == string::npos ? host : host.substr(0, end + 1);
	}
	auto colon = host.rfind(':');
	return colon == string::npos ? host : host.substr(0, colon);
}

static bool IsLoopbackHost(const string &host) {
	auto lower = StringUtil::Lower(host);
	return lower == "localhost" || lower == "127.0.0.1" || lower == "[::1]" || lower == "::1";
}

static string GetCookie(const HttpRequest &req, const string &name) {
	auto header = req.get_header_value("Cookie");
	for (auto &part : StringUtil::Split(header, ';')) {
		auto trimmed = part;
		StringUtil::Trim(trimmed);
		if (StringUtil::StartsWith(trimmed, name + "=")) {
			return trimmed.substr(name.size() + 1);
		}
	}
	return string();
}

bool WebServer::CheckRequest(const HttpRequest &req, HttpResponse &res) {
	bool loopback_only = IsLoopbackHost(config.host);
	if (loopback_only) {
		// guards against DNS rebinding: only loopback host names are served
		auto host = HostWithoutPort(req.get_header_value("Host"));
		if (!host.empty() && !IsLoopbackHost(host)) {
			res.status = 403;
			res.set_content("{\"error\":\"Forbidden host\"}", JSON_CONTENT_TYPE);
			return false;
		}
		auto origin = req.get_header_value("Origin");
		if (!origin.empty() && origin != "null") {
			auto scheme_end = origin.find("://");
			auto origin_host = scheme_end == string::npos ? origin : origin.substr(scheme_end + 3);
			if (!IsLoopbackHost(HostWithoutPort(origin_host))) {
				res.status = 403;
				res.set_content("{\"error\":\"Forbidden origin\"}", JSON_CONTENT_TYPE);
				return false;
			}
		}
	}
	if (!config.token.empty()) {
		auto auth = req.get_header_value("Authorization");
		bool ok = auth == "Bearer " + config.token || GetCookie(req, "duckdb_web_token") == config.token ||
		          (req.has_param("token") && req.get_param_value("token") == config.token);
		if (!ok) {
			res.status = 401;
			res.set_content("{\"error\":\"Unauthorized: a valid token is required\"}", JSON_CONTENT_TYPE);
			return false;
		}
		if (req.has_param("token")) {
			res.set_header("Set-Cookie", "duckdb_web_token=" + config.token + "; Path=/; HttpOnly; SameSite=Strict");
		}
	}
	return true;
}

static void SendJson(HttpResponse &res, const string &json, int status = 200) {
	res.status = status;
	res.set_header("Cache-Control", "no-store");
	res.set_content(json, JSON_CONTENT_TYPE);
}

static void SendError(HttpResponse &res, const string &message, int status = 400) {
	JsonWriter writer;
	writer.BeginObject().Field("error", message).EndObject();
	SendJson(res, writer.Take(), status);
}

template <class FUNC>
static void Guarded(HttpResponse &res, FUNC &&func) {
	try {
		func();
	} catch (std::exception &ex) {
		ErrorData error(ex);
		SendError(res, error.Message());
	}
}

static string Match(const HttpRequest &req, idx_t index) {
	auto &groups = req.matches.groups;
	return index < groups.size() ? groups[index].text : string();
}

static unique_ptr<JsonDocument> ParseBody(const HttpRequest &req) {
	if (req.body.empty()) {
		return JsonDocument::Parse("{}");
	}
	return JsonDocument::Parse(req.body);
}

static idx_t GetParamIdx(const HttpRequest &req, const string &name, idx_t default_value) {
	if (!req.has_param(name)) {
		return default_value;
	}
	try {
		return static_cast<idx_t>(std::stoull(req.get_param_value(name)));
	} catch (std::exception &) {
		return default_value;
	}
}

static string NotebookWithResults(WebServer &server, const NotebookData &notebook) {
	JsonWriter writer;
	writer.BeginObject();
	writer.Key("notebook").Raw(notebook.ToJson());
	writer.Key("results").BeginObject();
	for (auto &cell : notebook.cells) {
		auto result = server.GetCellResult(notebook.id, cell.id);
		if (result) {
			writer.Key(cell.id).Raw(result->StateJson());
		}
	}
	writer.EndObject();
	writer.EndObject();
	return writer.Take();
}

void WebServer::RegisterRoutes() {
	auto &svr = *server;
	svr.set_pre_routing_handler([this](const HttpRequest &req, HttpResponse &res) {
		if (!CheckRequest(req, res)) {
			return httplib::Server::HandlerResponse::Handled;
		}
		return httplib::Server::HandlerResponse::Unhandled;
	});

	// static assets
	auto serve_asset = [](const string &path, HttpResponse &res) {
		auto asset = FindWebAsset(path);
		if (!asset) {
			res.status = 404;
			res.set_content("Not found", "text/plain");
			return;
		}
		res.set_header("Cache-Control", "no-cache");
		res.set_content(reinterpret_cast<const char *>(asset->data), asset->size, asset->content_type);
	};
	svr.Get("/", [serve_asset](const HttpRequest &, HttpResponse &res) { serve_asset("index.html", res); });
	svr.Get(R"(/assets/([A-Za-z0-9_\-\.]+))", [serve_asset](const HttpRequest &req, HttpResponse &res) {
		serve_asset(Match(req, 1), res);
	});

	svr.Get("/api/info", [this](const HttpRequest &, HttpResponse &res) {
		Guarded(res, [&]() { SendJson(res, InfoJson()); });
	});

	// Server-Sent Events: every change to notebooks, results and the catalog
	svr.Get("/api/events", [this](const HttpRequest &req, HttpResponse &res) {
		uint64_t last = events.LatestSeq();
		auto last_id = req.get_header_value("Last-Event-ID");
		if (!last_id.empty()) {
			try {
				last = std::stoull(last_id);
			} catch (std::exception &) {
			}
		}
		res.set_header("Cache-Control", "no-store");
		res.set_header("X-Accel-Buffering", "no");
		auto first = std::make_shared<bool>(true);
		res.set_chunked_content_provider("text/event-stream", [this, last, first](size_t,
		                                                                           httplib::DataSink &sink) mutable {
			string out;
			if (*first) {
				*first = false;
				out = "retry: 1000\nevent: hello\ndata: {\"seq\":" + std::to_string(last) + "}\n\n";
				return sink.write(out.data(), out.size());
			}
			bool stopped = false;
			auto pending = events.WaitForEvents(last, 15000, stopped);
			if (stopped) {
				sink.done();
				return false;
			}
			if (pending.empty()) {
				out = ": keep-alive\n\n";
			}
			for (auto &event : pending) {
				out += "id: " + std::to_string(event.seq) + "\nevent: " + event.type + "\ndata: " + event.data + "\n\n";
				last = event.seq;
			}
			return sink.write(out.data(), out.size());
		});
	});

	svr.Get("/api/catalog", [this](const HttpRequest &, HttpResponse &res) {
		Guarded(res, [&]() { SendJson(res, CatalogJson()); });
	});
	svr.Get("/api/table", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			SendJson(res, TableSummaryJson(req.get_param_value("database"), req.get_param_value("schema"),
			                               req.get_param_value("table")));
		});
	});
	svr.Post("/api/autocomplete", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto body = ParseBody(req);
			SendJson(res, AutocompleteJson(Json::GetString(body->Root(), "sql")));
		});
	});
	svr.Post("/api/format", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto body = ParseBody(req);
			SendJson(res, FormatSqlJson(Json::GetString(body->Root(), "sql")));
		});
	});
	svr.Post("/api/focus", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto body = ParseBody(req);
			SetActiveNotebook(Json::GetString(body->Root(), "notebook_id"));
			SendJson(res, "{}");
		});
	});
	svr.Post("/api/upload", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto path = SaveUpload(req.get_param_value("filename"), req.body);
			JsonWriter writer;
			writer.BeginObject().Field("path", path).EndObject();
			SendJson(res, writer.Take());
		});
	});

	// notebooks
	svr.Get("/api/notebooks", [this](const HttpRequest &, HttpResponse &res) {
		Guarded(res, [&]() {
			JsonWriter writer;
			writer.BeginObject();
			writer.Key("notebooks").BeginArray();
			for (auto &notebook : store.List()) {
				writer.Raw(notebook.SummaryJson());
			}
			writer.EndArray();
			writer.EndObject();
			SendJson(res, writer.Take());
		});
	});
	svr.Post("/api/notebooks", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto body = ParseBody(req);
			vector<string> cells;
			auto cell_list = Json::Get(body->Root(), "cells");
			if (Json::IsArray(cell_list)) {
				size_t idx, max;
				duckdb_yyjson::yyjson_val *cell;
				yyjson_arr_foreach(cell_list, idx, max, cell) {
					cells.push_back(Json::AsString(cell));
				}
			}
			auto notebook = store.Create(Json::GetString(body->Root(), "name"), cells);
			PublishNotebookList();
			SendJson(res, NotebookWithResults(*this, notebook));
		});
	});
	svr.Get(R"(/api/notebooks/([A-Za-z0-9_\-]+))", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() { SendJson(res, NotebookWithResults(*this, store.Get(Match(req, 1)))); });
	});
	svr.Patch(R"(/api/notebooks/([A-Za-z0-9_\-]+))", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto body = ParseBody(req);
			auto notebook = store.Rename(Match(req, 1), Json::GetString(body->Root(), "name"));
			PublishNotebook(notebook, Json::GetString(body->Root(), "client"));
			PublishNotebookList();
			SendJson(res, notebook.ToJson());
		});
	});
	svr.Delete(R"(/api/notebooks/([A-Za-z0-9_\-]+))", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto id = Match(req, 1);
			store.Delete(id);
			ReleaseSession(id);
			PublishNotebookList();
			SendJson(res, "{}");
		});
	});
	svr.Post(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells)", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto body = ParseBody(req);
			auto root = body->Root();
			optional_idx position;
			auto position_value = Json::GetInt(root, "position", -1);
			if (position_value >= 0) {
				position = static_cast<idx_t>(position_value);
			}
			string cell_id;
			auto notebook = store.AddCell(Match(req, 1), Json::GetString(root, "sql"), position, cell_id);
			PublishNotebook(notebook, Json::GetString(root, "client"));
			JsonWriter writer;
			writer.BeginObject().Field("cell_id", cell_id).Key("notebook").Raw(notebook.ToJson()).EndObject();
			SendJson(res, writer.Take());
		});
	});
	svr.Patch(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+))",
	          [this](const HttpRequest &req, HttpResponse &res) {
		          Guarded(res, [&]() {
			          auto body = ParseBody(req);
			          auto notebook = store.UpdateCell(Match(req, 1), Match(req, 2),
			                                           Json::GetString(body->Root(), "sql"));
			          PublishNotebook(notebook, Json::GetString(body->Root(), "client"));
			          SendJson(res, "{}");
		          });
	          });
	svr.Delete(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+))",
	           [this](const HttpRequest &req, HttpResponse &res) {
		           Guarded(res, [&]() {
			           auto notebook = store.DeleteCell(Match(req, 1), Match(req, 2));
			           PublishNotebook(notebook, req.get_param_value("client"));
			           SendJson(res, "{}");
		           });
	           });
	svr.Post(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+)/move)",
	         [this](const HttpRequest &req, HttpResponse &res) {
		         Guarded(res, [&]() {
			         auto body = ParseBody(req);
			         auto position = Json::GetInt(body->Root(), "position", 0);
			         auto notebook = store.MoveCell(Match(req, 1), Match(req, 2),
			                                        static_cast<idx_t>(MaxValue<int64_t>(position, 0)));
			         PublishNotebook(notebook, Json::GetString(body->Root(), "client"));
			         SendJson(res, "{}");
		         });
	         });
	svr.Post(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+)/run)",
	         [this](const HttpRequest &req, HttpResponse &res) {
		         Guarded(res, [&]() {
			         auto notebook_id = Match(req, 1);
			         auto cell_id = Match(req, 2);
			         auto notebook = store.Get(notebook_id);
			         if (!notebook.FindCell(cell_id).IsValid()) {
				         throw InvalidInputException("Cell \"%s\" does not exist", cell_id);
			         }
			         // results are delivered through the event stream
			         std::thread([this, notebook_id, cell_id]() {
				         try {
					         ExecuteCell(notebook_id, cell_id, "ui");
				         } catch (std::exception &) {
				         }
			         }).detach();
			         SendJson(res, "{}");
		         });
	         });
	svr.Post(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cancel)", [this](const HttpRequest &req, HttpResponse &res) {
		Guarded(res, [&]() {
			auto cancelled = CancelNotebook(Match(req, 1));
			SendJson(res, cancelled ? "{\"cancelled\":true}" : "{\"cancelled\":false}");
		});
	});
	svr.Get(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+)/result)",
	        [this](const HttpRequest &req, HttpResponse &res) {
		        Guarded(res, [&]() {
			        auto result = GetCellResult(Match(req, 1), Match(req, 2));
			        if (!result) {
				        SendError(res, "This cell has no result", 404);
				        return;
			        }
			        SendJson(res, result->PageJson(GetParamIdx(req, "offset", 0),
			                                       MinValue<idx_t>(GetParamIdx(req, "limit", 200), 10000)));
		        });
	        });
	svr.Get(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+)/summary)",
	        [this](const HttpRequest &req, HttpResponse &res) {
		        Guarded(res, [&]() {
			        auto result = GetCellResult(Match(req, 1), Match(req, 2));
			        if (!result) {
				        SendError(res, "This cell has no result", 404);
				        return;
			        }
			        SendJson(res, result->ColumnSummaryJson());
		        });
	        });
	svr.Get(R"(/api/notebooks/([A-Za-z0-9_\-]+)/cells/([A-Za-z0-9_\-]+)/export)",
	        [this](const HttpRequest &req, HttpResponse &res) {
		        Guarded(res, [&]() {
			        auto result = GetCellResult(Match(req, 1), Match(req, 2));
			        if (!result) {
				        SendError(res, "This cell has no result", 404);
				        return;
			        }
			        bool tsv = req.get_param_value("format") == "tsv";
			        res.set_header("Content-Disposition",
			                       string("attachment; filename=\"result.") + (tsv ? "tsv" : "csv") + "\"");
			        res.set_content(result->ToCsv(tsv ? '\t' : ','),
			                        tsv ? "text/tab-separated-values; charset=utf-8" : "text/csv; charset=utf-8");
		        });
	        });

	// Model Context Protocol (Streamable HTTP transport, JSON responses)
	svr.Post("/mcp", [this](const HttpRequest &req, HttpResponse &res) {
		string session_id = req.get_header_value("Mcp-Session-Id");
		int status = 200;
		auto response = HandleMcpMessage(*this, req.body, session_id, status);
		if (!session_id.empty()) {
			res.set_header("Mcp-Session-Id", session_id);
		}
		if (response.empty()) {
			res.status = 202;
			return;
		}
		SendJson(res, response, status);
	});
	svr.Get("/mcp", [](const HttpRequest &, HttpResponse &res) {
		res.status = 405;
		res.set_header("Allow", "POST, DELETE");
	});
	svr.Delete("/mcp", [](const HttpRequest &, HttpResponse &res) { res.status = 204; });
}

} // namespace web
} // namespace duckdb
