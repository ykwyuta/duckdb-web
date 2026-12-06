//===----------------------------------------------------------------------===//
//                         DuckDB Web UI
//
// web/web_server.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/unordered_map.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>

namespace duckdb_httplib {
class Server;
struct Request;
struct Response;
} // namespace duckdb_httplib

namespace duckdb {
namespace web {

using HttpRequest = duckdb_httplib::Request;
using HttpResponse = duckdb_httplib::Response;

int64_t NowMillis();
string GenerateId();

//===--------------------------------------------------------------------===//
// Events
//===--------------------------------------------------------------------===//
struct ServerEvent {
	uint64_t seq;
	string type;
	//! JSON payload
	string data;
};

//! Fan-out of change notifications to every connected browser (Server-Sent Events)
class EventBus {
public:
	void Publish(const string &type, string data);
	//! Waits until an event newer than `after` exists, the timeout passes or the bus stops
	vector<ServerEvent> WaitForEvents(uint64_t after, int64_t timeout_ms, bool &stopped);
	uint64_t LatestSeq();
	void Stop();
	void Reset();

private:
	static constexpr idx_t MAX_BUFFERED_EVENTS = 1024;
	std::mutex lock;
	std::condition_variable cv;
	std::deque<ServerEvent> events;
	uint64_t seq = 0;
	bool stopped = false;
};

//===--------------------------------------------------------------------===//
// Notebooks
//===--------------------------------------------------------------------===//
struct CellData {
	string id;
	string sql;
};

struct NotebookData {
	string id;
	string name;
	int64_t created = 0;
	int64_t updated = 0;
	vector<CellData> cells;

	optional_idx FindCell(const string &cell_id) const;
	string ToJson() const;
	string SummaryJson() const;
	static NotebookData FromJson(const string &json);
};

//! Notebooks, persisted as one JSON file each in <data_dir>/notebooks
class NotebookStore {
public:
	void Open(const string &data_dir);
	string GetDirectory() const;

	vector<NotebookData> List();
	bool TryGet(const string &id, NotebookData &result);
	NotebookData Get(const string &id);
	NotebookData Create(const string &name, const vector<string> &cell_sql);
	NotebookData Rename(const string &id, const string &name);
	void Delete(const string &id);
	//! Inserts a cell at `position` (appends if invalid); returns the notebook and the new cell id
	NotebookData AddCell(const string &id, const string &sql, optional_idx position, string &cell_id);
	NotebookData UpdateCell(const string &id, const string &cell_id, const string &sql);
	NotebookData DeleteCell(const string &id, const string &cell_id);
	NotebookData MoveCell(const string &id, const string &cell_id, idx_t position);

private:
	NotebookData &GetInternal(const string &id);
	void Persist(const NotebookData &notebook);
	string NotebookPath(const string &id) const;

private:
	std::mutex lock;
	string directory;
	unordered_map<string, NotebookData> notebooks;
};

//===--------------------------------------------------------------------===//
// Query execution
//===--------------------------------------------------------------------===//
enum class CellStatus : uint8_t { IDLE, QUEUED, RUNNING, SUCCESS, FAILED, CANCELLED };
const char *CellStatusToString(CellStatus status);

//! The (possibly truncated) result of the last execution of a cell
struct CellResult {
	string run_id;
	string notebook_id;
	string cell_id;
	string sql;
	//! "ui" or "mcp"
	string source;
	CellStatus status = CellStatus::IDLE;
	int64_t started = 0;
	double elapsed_ms = 0;
	double progress = -1;
	string error;
	string error_type;
	string statement_type;
	idx_t statement_count = 0;
	vector<string> names;
	vector<LogicalType> types;
	//! Total number of rows produced by the query
	idx_t row_count = 0;
	//! Rows kept for paging (at most max_rows)
	vector<unique_ptr<DataChunk>> chunks;
	idx_t stored_rows = 0;
	string summary_json;

	string StateJson() const;
	//! Rows [offset, offset + limit) as JSON, together with the metadata
	string PageJson(idx_t offset, idx_t limit) const;
	string ColumnSummaryJson();
	string ToCsv(char delimiter) const;
	vector<Value> GetRow(idx_t row) const;
};

//! A notebook's connection: cells of one notebook share session state (SET, USE, temp tables, ...)
struct NotebookSession {
	std::mutex execution_lock;
	std::mutex state_lock;
	unique_ptr<Connection> connection;
	unordered_map<string, shared_ptr<CellResult>> results;
	shared_ptr<CellResult> running;
};

struct WebServerConfig {
	string host = "127.0.0.1";
	int64_t port = 4214;
	string data_dir;
	string token;
	idx_t max_rows = 100000;
};

//===--------------------------------------------------------------------===//
// Server
//===--------------------------------------------------------------------===//
class WebServer {
public:
	WebServer();
	~WebServer();

	static WebServer &Instance();

	//! Starts the server for the given database; a running server is kept if it serves the same database
	string Start(DatabaseInstance &db, const WebServerConfig &config);
	string Stop();
	bool IsRunning();
	string GetUrl();

	//===--- Operations shared by the HTTP API and the MCP endpoint ---===//
	EventBus &Events() {
		return events;
	}
	NotebookStore &Notebooks() {
		return store;
	}
	const WebServerConfig &Config() const {
		return config;
	}
	//! Runs the SQL of a cell on its notebook's connection, blocking until done
	shared_ptr<CellResult> ExecuteCell(const string &notebook_id, const string &cell_id, const string &source);
	bool CancelNotebook(const string &notebook_id);
	//! Closes the connection of a deleted notebook
	void ReleaseSession(const string &notebook_id);
	shared_ptr<CellResult> GetCellResult(const string &notebook_id, const string &cell_id);
	//! Runs an ad-hoc query on a fresh connection
	unique_ptr<CellResult> RunQuery(const string &sql, idx_t max_rows, const string &source);

	string CatalogJson();
	string TableSummaryJson(const string &database, const string &schema, const string &table);
	string DescribeTableJson(const string &database, const string &schema, const string &table);
	string AutocompleteJson(const string &sql);
	string FormatSqlJson(const string &sql);
	string InfoJson();
	string SaveUpload(const string &file_name, const string &content);

	void PublishNotebook(const NotebookData &notebook, const string &origin);
	void PublishNotebookList();
	void PublishCellState(const CellResult &result);
	void PublishActivity(const string &source, const string &action, const string &detail);
	void CheckCatalog(Connection &connection);

	void SetActiveNotebook(const string &notebook_id);
	//! The notebook the UI shows; falls back to the most recently updated one, creating one if there are none
	string ResolveNotebook(const string &notebook_id);

	unique_ptr<Connection> NewConnection();

private:
	void RegisterRoutes();
	void MonitorLoop();
	void StopInternal();
	shared_ptr<NotebookSession> GetSession(const string &notebook_id);
	string ComputeCatalogSignature(Connection &connection);
	bool CheckRequest(const HttpRequest &req, HttpResponse &res);

private:
	std::mutex lifecycle_lock;
	shared_ptr<DatabaseInstance> db;
	WebServerConfig config;
	unique_ptr<duckdb_httplib::Server> server;
	std::thread listener;
	std::thread monitor;
	std::atomic<bool> running {false};
	string url;
	int bound_port = 0;

	EventBus events;
	NotebookStore store;

	std::mutex sessions_lock;
	unordered_map<string, shared_ptr<NotebookSession>> sessions;

	std::mutex monitor_lock;
	std::condition_variable monitor_cv;
	bool monitor_stop = false;
	bool catalog_check_requested = false;
	string catalog_signature;

	std::mutex active_lock;
	string active_notebook;
};

//! Handles one MCP (Model Context Protocol) JSON-RPC message; returns an empty string for notifications
string HandleMcpMessage(WebServer &server, const string &body, string &session_id, int &status);

//! Embedded static files of the web UI
struct WebAsset {
	const char *path;
	const char *content_type;
	const unsigned char *data;
	size_t size;
};
const WebAsset *FindWebAsset(const string &path);

} // namespace web
} // namespace duckdb
