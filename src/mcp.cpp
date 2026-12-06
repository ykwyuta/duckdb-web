#include "web/web_server.hpp"
#include "web/json.hpp"

#include "duckdb/common/string_util.hpp"

namespace duckdb {
namespace web {

using duckdb_yyjson::yyjson_val;

static constexpr const char *MCP_LATEST_PROTOCOL = "2025-06-18";
static constexpr const char *MCP_SUPPORTED_PROTOCOLS[] = {"2025-06-18", "2025-03-26", "2024-11-05"};

namespace {

struct McpTool {
	const char *name;
	const char *description;
	//! JSON schema of the arguments
	const char *input_schema;
	bool read_only;
};

const McpTool MCP_TOOLS[] = {
    {"query",
     "Run SQL against the DuckDB database the web UI is attached to and return the result as JSON. Use this for "
     "ad-hoc questions; changes (CREATE, INSERT, ...) are visible in the web UI immediately. Use add_cell instead "
     "when the user should see the query and its result in a notebook.",
     R"JSON({"type":"object","properties":{"sql":{"type":"string","description":"One or more SQL statements; the result of the last one is returned"},"max_rows":{"type":"integer","description":"Maximum number of rows to return (default 100)"}},"required":["sql"]})JSON",
     false},
    {"list_tables", "List the attached databases, their schemas, tables and views with their columns and types.",
     R"JSON({"type":"object","properties":{"database":{"type":"string","description":"Only list this database"}}})JSON",
     true},
    {"describe_table",
     "Describe a table or view: columns and types, the row count and, with summarize=true, per-column statistics "
     "(min, max, distinct count, null percentage, quartiles) and a preview of the first rows.",
     R"JSON({"type":"object","properties":{"table":{"type":"string"},"schema":{"type":"string"},"database":{"type":"string"},"summarize":{"type":"boolean"}},"required":["table"]})JSON",
     true},
    {"list_notebooks", "List the notebooks of the web UI, and which one is open in the browser.",
     R"JSON({"type":"object","properties":{}})JSON", true},
    {"get_notebook",
     "Get a notebook's cells (id and SQL) and the status of each cell's last run. Defaults to the notebook open in "
     "the web UI.",
     R"JSON({"type":"object","properties":{"notebook_id":{"type":"string"}}})JSON", true},
    {"create_notebook",
     "Create a notebook, optionally with SQL cells, and open it in the web UI. With run=true every cell is executed.",
     R"JSON({"type":"object","properties":{"name":{"type":"string"},"cells":{"type":"array","items":{"type":"string"}},"run":{"type":"boolean"},"open":{"type":"boolean","description":"Show it in the web UI (default true)"}},"required":["name"]})JSON",
     false},
    {"rename_notebook", "Rename a notebook.",
     R"JSON({"type":"object","properties":{"notebook_id":{"type":"string"},"name":{"type":"string"}},"required":["notebook_id","name"]})JSON",
     false},
    {"delete_notebook", "Delete a notebook.",
     R"JSON({"type":"object","properties":{"notebook_id":{"type":"string"}},"required":["notebook_id"]})JSON", false},
    {"open_notebook", "Show a notebook (and optionally scroll to a cell) in the web UI.",
     R"JSON({"type":"object","properties":{"notebook_id":{"type":"string"},"cell_id":{"type":"string"}},"required":["notebook_id"]})JSON",
     true},
    {"add_cell",
     "Add a SQL cell to a notebook (default: the one open in the web UI) and, unless run=false, run it. The cell and "
     "its result appear live in the web UI. Returns the cell id and the first rows of the result.",
     R"JSON({"type":"object","properties":{"sql":{"type":"string"},"notebook_id":{"type":"string"},"position":{"type":"integer","description":"0-based index; appended at the end when omitted"},"after_cell_id":{"type":"string"},"run":{"type":"boolean"},"max_rows":{"type":"integer"}},"required":["sql"]})JSON",
     false},
    {"update_cell", "Replace the SQL of a cell; with run=true the cell is executed afterwards.",
     R"JSON({"type":"object","properties":{"cell_id":{"type":"string"},"sql":{"type":"string"},"notebook_id":{"type":"string"},"run":{"type":"boolean"},"max_rows":{"type":"integer"}},"required":["cell_id","sql"]})JSON",
     false},
    {"delete_cell", "Delete a cell from a notebook.",
     R"JSON({"type":"object","properties":{"cell_id":{"type":"string"},"notebook_id":{"type":"string"}},"required":["cell_id"]})JSON",
     false},
    {"move_cell", "Move a cell to another position (0-based) in its notebook.",
     R"JSON({"type":"object","properties":{"cell_id":{"type":"string"},"position":{"type":"integer"},"notebook_id":{"type":"string"}},"required":["cell_id","position"]})JSON",
     false},
    {"run_cell", "Run a notebook cell; the web UI shows its progress and result. Returns the first rows.",
     R"JSON({"type":"object","properties":{"cell_id":{"type":"string"},"notebook_id":{"type":"string"},"max_rows":{"type":"integer"}},"required":["cell_id"]})JSON",
     false},
    {"run_notebook", "Run all cells of a notebook from top to bottom, stopping at the first error.",
     R"JSON({"type":"object","properties":{"notebook_id":{"type":"string"}}})JSON", false},
    {"get_cell_result", "Read rows of the last result of a cell, with paging.",
     R"JSON({"type":"object","properties":{"cell_id":{"type":"string"},"notebook_id":{"type":"string"},"offset":{"type":"integer"},"limit":{"type":"integer"}},"required":["cell_id"]})JSON",
     true},
    {"cancel_query", "Cancel the query running in a notebook.",
     R"JSON({"type":"object","properties":{"notebook_id":{"type":"string"}}})JSON", false},
};

class McpError : public std::exception {
public:
	McpError(int code_p, string message_p) : code(code_p), message(std::move(message_p)) {
	}
	const char *what() const noexcept override {
		return message.c_str();
	}
	int code;
	string message;
};

string RpcResult(const string &id_json, const string &result_json) {
	return "{\"jsonrpc\":\"2.0\",\"id\":" + id_json + ",\"result\":" + result_json + "}";
}

string RpcError(const string &id_json, int code, const string &message) {
	JsonWriter writer;
	writer.BeginObject().Field("code", static_cast<int64_t>(code)).Field("message", message).EndObject();
	return "{\"jsonrpc\":\"2.0\",\"id\":" + id_json + ",\"error\":" + writer.Take() + "}";
}

string ToolText(const string &text, bool is_error) {
	JsonWriter writer;
	writer.BeginObject();
	writer.Key("content").BeginArray();
	writer.BeginObject().Field("type", string("text")).Field("text", text).EndObject();
	writer.EndArray();
	writer.Field("isError", is_error);
	writer.EndObject();
	return writer.Take();
}

string RequireString(yyjson_val *args, const char *name) {
	auto value = Json::GetString(args, name);
	if (value.empty()) {
		throw InvalidInputException("Missing required argument \"%s\"", name);
	}
	return value;
}

idx_t GetLimit(yyjson_val *args, const char *name, idx_t default_value, idx_t max_value = 10000) {
	auto value = Json::GetInt(args, name, static_cast<int64_t>(default_value));
	if (value < 0) {
		return default_value;
	}
	return MinValue<idx_t>(static_cast<idx_t>(value), max_value);
}

string NotebookState(WebServer &server, const NotebookData &notebook) {
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("id", notebook.id).Field("name", notebook.name);
	writer.Key("cells").BeginArray();
	for (idx_t i = 0; i < notebook.cells.size(); i++) {
		auto &cell = notebook.cells[i];
		writer.BeginObject();
		writer.Field("index", i).Field("cell_id", cell.id).Field("sql", cell.sql);
		auto result = server.GetCellResult(notebook.id, cell.id);
		if (result) {
			writer.Field("status", string(CellStatusToString(result->status)));
			writer.Field("row_count", result->row_count);
			if (!result->error.empty()) {
				writer.Field("error", result->error);
			}
		} else {
			writer.Field("status", string("not run"));
		}
		writer.EndObject();
	}
	writer.EndArray();
	writer.EndObject();
	return writer.Take();
}

void PublishFocus(WebServer &server, const string &notebook_id, const string &cell_id) {
	JsonWriter writer;
	writer.BeginObject().Field("notebook_id", notebook_id).Field("cell_id", cell_id).EndObject();
	server.Events().Publish("focus", writer.Take());
}

//! Runs a cell and renders its result for the model; returns whether it failed
bool RunCellForModel(WebServer &server, const string &notebook_id, const string &cell_id, idx_t max_rows,
                     string &text) {
	auto result = server.ExecuteCell(notebook_id, cell_id, "mcp");
	text = result->PageJson(0, max_rows);
	return result->status != CellStatus::SUCCESS;
}

string CallTool(WebServer &server, const string &name, yyjson_val *args, bool &is_error) {
	auto &store = server.Notebooks();
	if (name == "query") {
		auto sql = RequireString(args, "sql");
		auto max_rows = GetLimit(args, "max_rows", 100);
		server.PublishActivity("mcp", "query", sql);
		auto result = server.RunQuery(sql, MaxValue<idx_t>(max_rows, 1), "mcp");
		is_error = result->status != CellStatus::SUCCESS;
		return result->PageJson(0, max_rows);
	}
	if (name == "list_tables") {
		auto catalog = server.CatalogJson();
		auto filter = Json::GetString(args, "database");
		if (filter.empty()) {
			return catalog;
		}
		auto doc = JsonDocument::Parse(catalog);
		auto databases = Json::Get(doc->Root(), "databases");
		JsonWriter writer;
		writer.BeginObject().Key("databases").BeginArray();
		size_t idx, max;
		yyjson_val *database;
		yyjson_arr_foreach(databases, idx, max, database) {
			if (StringUtil::CIEquals(Json::GetString(database, "name"), filter)) {
				writer.Raw(Json::Serialize(database));
			}
		}
		writer.EndArray().EndObject();
		return writer.Take();
	}
	if (name == "describe_table") {
		auto table = RequireString(args, "table");
		auto schema = Json::GetString(args, "schema");
		auto database = Json::GetString(args, "database");
		if (Json::GetBool(args, "summarize", false)) {
			return server.TableSummaryJson(database, schema, table);
		}
		return server.DescribeTableJson(database, schema, table);
	}
	if (name == "list_notebooks") {
		string active;
		try {
			active = server.ResolveNotebook(string());
		} catch (std::exception &) {
		}
		JsonWriter writer;
		writer.BeginObject();
		writer.Field("open_in_ui", active);
		writer.Key("notebooks").BeginArray();
		for (auto &notebook : store.List()) {
			writer.Raw(notebook.SummaryJson());
		}
		writer.EndArray();
		writer.EndObject();
		return writer.Take();
	}
	if (name == "get_notebook") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		return NotebookState(server, store.Get(id));
	}
	if (name == "create_notebook") {
		vector<string> cells;
		auto cell_list = Json::Get(args, "cells");
		if (Json::IsArray(cell_list)) {
			size_t idx, max;
			yyjson_val *cell;
			yyjson_arr_foreach(cell_list, idx, max, cell) {
				cells.push_back(Json::AsString(cell));
			}
		}
		auto notebook = store.Create(Json::GetString(args, "name"), cells);
		server.PublishNotebookList();
		server.PublishActivity("mcp", "create_notebook", notebook.name);
		if (Json::GetBool(args, "open", true)) {
			server.SetActiveNotebook(notebook.id);
			PublishFocus(server, notebook.id, string());
		}
		if (Json::GetBool(args, "run", false)) {
			for (auto &cell : notebook.cells) {
				auto result = server.ExecuteCell(notebook.id, cell.id, "mcp");
				if (result->status != CellStatus::SUCCESS) {
					break;
				}
			}
		}
		return NotebookState(server, store.Get(notebook.id));
	}
	if (name == "rename_notebook") {
		auto notebook = store.Rename(RequireString(args, "notebook_id"), RequireString(args, "name"));
		server.PublishNotebook(notebook, "mcp");
		server.PublishNotebookList();
		return notebook.SummaryJson();
	}
	if (name == "delete_notebook") {
		auto id = RequireString(args, "notebook_id");
		store.Delete(id);
		server.ReleaseSession(id);
		server.PublishNotebookList();
		server.PublishActivity("mcp", "delete_notebook", id);
		return "{\"deleted\":true}";
	}
	if (name == "open_notebook") {
		auto id = server.ResolveNotebook(RequireString(args, "notebook_id"));
		server.SetActiveNotebook(id);
		PublishFocus(server, id, Json::GetString(args, "cell_id"));
		return "{\"opened\":true}";
	}
	if (name == "add_cell") {
		auto sql = Json::GetString(args, "sql");
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		optional_idx position;
		auto position_value = Json::GetInt(args, "position", -1);
		if (position_value >= 0) {
			position = static_cast<idx_t>(position_value);
		}
		auto after = Json::GetString(args, "after_cell_id");
		if (!after.empty()) {
			auto after_idx = store.Get(id).FindCell(after);
			if (!after_idx.IsValid()) {
				throw InvalidInputException("Cell \"%s\" does not exist", after);
			}
			position = after_idx.GetIndex() + 1;
		}
		string cell_id;
		auto notebook = store.AddCell(id, sql, position, cell_id);
		server.PublishNotebook(notebook, "mcp");
		PublishFocus(server, id, cell_id);
		server.PublishActivity("mcp", "add_cell", sql);
		JsonWriter writer;
		writer.BeginObject().Field("notebook_id", id).Field("cell_id", cell_id);
		if (Json::GetBool(args, "run", true)) {
			string text;
			is_error = RunCellForModel(server, id, cell_id, GetLimit(args, "max_rows", 50), text);
			writer.Key("result").Raw(text);
		}
		writer.EndObject();
		return writer.Take();
	}
	if (name == "update_cell") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		auto cell_id = RequireString(args, "cell_id");
		auto notebook = store.UpdateCell(id, cell_id, Json::GetString(args, "sql"));
		server.PublishNotebook(notebook, "mcp");
		PublishFocus(server, id, cell_id);
		JsonWriter writer;
		writer.BeginObject().Field("notebook_id", id).Field("cell_id", cell_id);
		if (Json::GetBool(args, "run", false)) {
			string text;
			is_error = RunCellForModel(server, id, cell_id, GetLimit(args, "max_rows", 50), text);
			writer.Key("result").Raw(text);
		}
		writer.EndObject();
		return writer.Take();
	}
	if (name == "delete_cell") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		auto notebook = store.DeleteCell(id, RequireString(args, "cell_id"));
		server.PublishNotebook(notebook, "mcp");
		return "{\"deleted\":true}";
	}
	if (name == "move_cell") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		auto position = Json::GetInt(args, "position", 0);
		auto notebook =
		    store.MoveCell(id, RequireString(args, "cell_id"), static_cast<idx_t>(MaxValue<int64_t>(position, 0)));
		server.PublishNotebook(notebook, "mcp");
		return NotebookState(server, notebook);
	}
	if (name == "run_cell") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		auto cell_id = RequireString(args, "cell_id");
		PublishFocus(server, id, cell_id);
		string text;
		is_error = RunCellForModel(server, id, cell_id, GetLimit(args, "max_rows", 50), text);
		return text;
	}
	if (name == "run_notebook") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		auto notebook = store.Get(id);
		PublishFocus(server, id, string());
		server.PublishActivity("mcp", "run_notebook", notebook.name);
		for (auto &cell : notebook.cells) {
			auto result = server.ExecuteCell(id, cell.id, "mcp");
			if (result->status != CellStatus::SUCCESS) {
				is_error = true;
				break;
			}
		}
		return NotebookState(server, store.Get(id));
	}
	if (name == "get_cell_result") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		auto cell_id = RequireString(args, "cell_id");
		auto result = server.GetCellResult(id, cell_id);
		if (!result) {
			throw InvalidInputException("Cell \"%s\" has not been run yet", cell_id);
		}
		return result->PageJson(GetLimit(args, "offset", 0, NumericLimits<idx_t>::Maximum()),
		                        GetLimit(args, "limit", 50));
	}
	if (name == "cancel_query") {
		auto id = server.ResolveNotebook(Json::GetString(args, "notebook_id"));
		return server.CancelNotebook(id) ? "{\"cancelled\":true}" : "{\"cancelled\":false}";
	}
	throw McpError(-32602, "Unknown tool: " + name);
}

string ToolList() {
	JsonWriter writer;
	writer.BeginObject();
	writer.Key("tools").BeginArray();
	for (auto &tool : MCP_TOOLS) {
		writer.BeginObject();
		writer.Field("name", string(tool.name));
		writer.Field("description", string(tool.description));
		writer.Key("inputSchema").Raw(tool.input_schema);
		writer.Key("annotations").BeginObject().Field("readOnlyHint", tool.read_only).EndObject();
		writer.EndObject();
	}
	writer.EndArray();
	writer.EndObject();
	return writer.Take();
}

string Initialize(yyjson_val *params) {
	auto requested = Json::GetString(params, "protocolVersion");
	string version = MCP_LATEST_PROTOCOL;
	for (auto supported : MCP_SUPPORTED_PROTOCOLS) {
		if (requested == supported) {
			version = requested;
		}
	}
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("protocolVersion", version);
	writer.Key("capabilities").BeginObject();
	writer.Key("tools").BeginObject().Field("listChanged", false).EndObject();
	writer.EndObject();
	writer.Key("serverInfo").BeginObject();
	writer.Field("name", string("duckdb-web")).Field("title", string("DuckDB Web UI"));
	writer.Field("version", string(DuckDB::LibraryVersion()));
	writer.EndObject();
	writer.Field("instructions",
	             string("This server exposes a live DuckDB database and the notebooks of its web UI. Use query for "
	                    "ad-hoc SQL and list_tables/describe_table to explore the schema. To show work to the user, "
	                    "use add_cell (and the other notebook tools): cells and results appear immediately in the "
	                    "browser."));
	writer.EndObject();
	return writer.Take();
}

} // namespace

string HandleMcpMessage(WebServer &server, const string &body, string &session_id, int &status) {
	unique_ptr<JsonDocument> doc;
	try {
		doc = JsonDocument::Parse(body);
	} catch (std::exception &ex) {
		status = 400;
		return RpcError("null", -32700, string("Parse error: ") + ex.what());
	}
	auto root = doc->Root();
	if (!Json::IsObject(root)) {
		status = 400;
		return RpcError("null", -32600, "Invalid request: expected a JSON-RPC object");
	}
	auto id_val = Json::Get(root, "id");
	auto method = Json::GetString(root, "method");
	if (!id_val) {
		// notifications and responses need no answer
		return string();
	}
	auto id_json = Json::Serialize(id_val);
	auto params = Json::Get(root, "params");
	try {
		if (method == "initialize") {
			if (session_id.empty()) {
				session_id = GenerateId();
			}
			return RpcResult(id_json, Initialize(params));
		}
		if (method == "ping") {
			return RpcResult(id_json, "{}");
		}
		if (method == "tools/list") {
			return RpcResult(id_json, ToolList());
		}
		if (method == "tools/call") {
			auto name = Json::GetString(params, "name");
			auto args = Json::Get(params, "arguments");
			bool is_error = false;
			string text;
			try {
				text = CallTool(server, name, args, is_error);
			} catch (McpError &) {
				throw;
			} catch (std::exception &ex) {
				ErrorData error(ex);
				return RpcResult(id_json, ToolText(error.Message(), true));
			}
			return RpcResult(id_json, ToolText(text, is_error));
		}
		if (method == "resources/list") {
			return RpcResult(id_json, "{\"resources\":[]}");
		}
		if (method == "prompts/list") {
			return RpcResult(id_json, "{\"prompts\":[]}");
		}
		return RpcError(id_json, -32601, "Method not found: " + method);
	} catch (McpError &ex) {
		return RpcError(id_json, ex.code, ex.message);
	} catch (std::exception &ex) {
		return RpcError(id_json, -32603, ex.what());
	}
}

} // namespace web
} // namespace duckdb
