#include "web_extension.hpp"
#include "web/web_server.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <cstdlib>

namespace duckdb {

namespace {

enum class WebUIAction : uint8_t { START, START_SERVER, STOP_SERVER, IS_STARTED };

struct WebUIBindData : public TableFunctionData {
	explicit WebUIBindData(WebUIAction action_p) : action(action_p) {
	}
	WebUIAction action;
};

struct WebUIState : public GlobalTableFunctionState {
	bool finished = false;
};

Value GetSetting(ClientContext &context, const char *name) {
	Value value;
	if (context.TryGetCurrentSetting(Identifier(name), value)) {
		return value;
	}
	return Value();
}

web::WebServerConfig ReadConfig(ClientContext &context) {
	web::WebServerConfig config;
	auto port = GetSetting(context, "web_ui_port");
	if (!port.IsNull()) {
		auto port_value = port.GetValue<int64_t>();
		if (port_value < 0 || port_value > 65535) {
			throw InvalidInputException("web_ui_port must be between 0 and 65535");
		}
		config.port = port_value;
	}
	auto host = GetSetting(context, "web_ui_host");
	if (!host.IsNull() && !host.ToString().empty()) {
		config.host = host.ToString();
	}
	auto token = GetSetting(context, "web_ui_token");
	if (!token.IsNull()) {
		config.token = token.ToString();
	}
	auto max_rows = GetSetting(context, "web_ui_max_rows");
	if (!max_rows.IsNull()) {
		config.max_rows = MaxValue<idx_t>(1, max_rows.GetValue<uint64_t>());
	}
	auto data_dir = GetSetting(context, "web_ui_data_dir");
	if (!data_dir.IsNull() && !data_dir.ToString().empty()) {
		config.data_dir = FileSystem::GetFileSystem(context).ExpandPath(data_dir.ToString());
	} else {
		auto &fs = FileSystem::GetFileSystem(context);
		auto home = fs.GetHomeDirectory();
		if (!home.empty()) {
			config.data_dir = fs.JoinPath(home, ".duckdb", "extension_data", "web");
		}
	}
	return config;
}

void OpenBrowser(const string &url) {
	if (std::getenv("DUCKDB_WEB_UI_NO_BROWSER")) {
		return;
	}
#if defined(_WIN32)
	string command = "start \"\" \"" + url + "\"";
#elif defined(__APPLE__)
	string command = "open \"" + url + "\" >/dev/null 2>&1 &";
#else
	string command = "xdg-open \"" + url + "\" >/dev/null 2>&1 &";
#endif
	auto rc = std::system(command.c_str());
	(void)rc;
}

unique_ptr<FunctionData> BindWebUI(WebUIAction action, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	names.emplace_back("result");
	return_types.push_back(action == WebUIAction::IS_STARTED ? LogicalType::BOOLEAN : LogicalType::VARCHAR);
	return make_uniq<WebUIBindData>(action);
}

template <WebUIAction ACTION>
unique_ptr<FunctionData> WebUIBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                   vector<Identifier> &names) {
	return BindWebUI(ACTION, return_types, names);
}

unique_ptr<GlobalTableFunctionState> WebUIInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<WebUIState>();
}

void WebUIFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<WebUIState>();
	if (state.finished) {
		return;
	}
	state.finished = true;
	auto &data = input.bind_data->Cast<WebUIBindData>();
	auto &server = web::WebServer::Instance();
	switch (data.action) {
	case WebUIAction::START:
	case WebUIAction::START_SERVER: {
		auto url = server.Start(DatabaseInstance::GetDatabase(context), ReadConfig(context));
		string message = "Web UI started at " + url + " (MCP endpoint: " + url + "/mcp)";
		if (data.action == WebUIAction::START) {
			OpenBrowser(url);
		}
		output.data[0].Append(Value(message));
		break;
	}
	case WebUIAction::STOP_SERVER:
		output.data[0].Append(Value(server.Stop()));
		break;
	case WebUIAction::IS_STARTED:
		output.data[0].Append(Value::BOOLEAN(server.IsRunning()));
		break;
	}
}

void RegisterWebUIFunction(ExtensionLoader &loader, const char *name, table_function_bind_t bind) {
	TableFunction function(name, {}, WebUIFunction, bind, WebUIInit);
	function.stability = FunctionStability::VOLATILE;
	loader.RegisterFunction(function);
}

void LoadInternal(ExtensionLoader &loader) {
	RegisterWebUIFunction(loader, "start_web_ui", WebUIBind<WebUIAction::START>);
	RegisterWebUIFunction(loader, "start_web_ui_server", WebUIBind<WebUIAction::START_SERVER>);
	RegisterWebUIFunction(loader, "stop_web_ui_server", WebUIBind<WebUIAction::STOP_SERVER>);
	RegisterWebUIFunction(loader, "web_ui_is_started", WebUIBind<WebUIAction::IS_STARTED>);

	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption("web_ui_port", "Port of the web UI server (0 picks a free port)", LogicalType::BIGINT,
	                          Value::BIGINT(4214));
	config.AddExtensionOption("web_ui_host",
	                          "Interface the web UI server listens on; anything but a loopback address exposes the "
	                          "database to the network",
	                          LogicalType::VARCHAR, Value("127.0.0.1"));
	config.AddExtensionOption("web_ui_data_dir",
	                          "Directory for notebooks and uploads (default: ~/.duckdb/extension_data/web)",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption("web_ui_token",
	                          "If set, the web UI and MCP endpoint require this token (Authorization: Bearer, or "
	                          "?token= once in the browser)",
	                          LogicalType::VARCHAR, Value(""));
	config.AddExtensionOption("web_ui_max_rows", "Maximum number of result rows the web UI keeps per cell",
	                          LogicalType::UBIGINT, Value::UBIGINT(100000));
	loader.SetDescription("Open-source web UI for DuckDB with live notebooks and an MCP endpoint");
}

} // namespace

void WebExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string WebExtension::Name() {
	return "web";
}

std::string WebExtension::Version() const {
#ifdef EXT_VERSION_WEB
	return EXT_VERSION_WEB;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(web, loader) {
	duckdb::LoadInternal(loader);
}
}
