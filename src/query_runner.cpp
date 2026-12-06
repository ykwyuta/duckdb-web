#include "web/web_server.hpp"
#include "web/json.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/common/sql_identifier.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace duckdb {
namespace web {

const char *CellStatusToString(CellStatus status) {
	switch (status) {
	case CellStatus::IDLE:
		return "idle";
	case CellStatus::QUEUED:
		return "queued";
	case CellStatus::RUNNING:
		return "running";
	case CellStatus::SUCCESS:
		return "success";
	case CellStatus::FAILED:
		return "error";
	case CellStatus::CANCELLED:
		return "cancelled";
	}
	return "idle";
}

//===--------------------------------------------------------------------===//
// CellResult
//===--------------------------------------------------------------------===//
static void WriteResultMetadata(JsonWriter &writer, const CellResult &result) {
	writer.Field("run_id", result.run_id);
	writer.Field("notebook_id", result.notebook_id);
	writer.Field("cell_id", result.cell_id);
	writer.Field("status", string(CellStatusToString(result.status)));
	writer.Field("source", result.source);
	writer.Field("started", result.started);
	writer.Field("elapsed_ms", result.elapsed_ms);
	writer.Key("progress").Double(result.progress);
	if (!result.error.empty()) {
		writer.Field("error", result.error);
		writer.Field("error_type", result.error_type);
	}
	writer.Field("statement_type", result.statement_type);
	writer.Field("statement_count", result.statement_count);
	writer.Field("row_count", result.row_count);
	writer.Field("stored_rows", result.stored_rows);
	writer.Field("truncated", result.stored_rows < result.row_count);
	writer.Key("columns").BeginArray();
	for (idx_t i = 0; i < result.names.size(); i++) {
		writer.BeginObject();
		writer.Field("name", result.names[i]);
		writer.Field("type", result.types[i].ToString());
		writer.EndObject();
	}
	writer.EndArray();
}

string CellResult::StateJson() const {
	JsonWriter writer;
	writer.BeginObject();
	WriteResultMetadata(writer, *this);
	writer.EndObject();
	return writer.Take();
}

vector<Value> CellResult::GetRow(idx_t row) const {
	idx_t offset = 0;
	for (auto &chunk : chunks) {
		if (row < offset + chunk->size()) {
			vector<Value> values;
			for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
				values.push_back(chunk->GetValue(col, row - offset));
			}
			return values;
		}
		offset += chunk->size();
	}
	return vector<Value>();
}

string CellResult::PageJson(idx_t offset, idx_t limit) const {
	JsonWriter writer;
	writer.BeginObject();
	WriteResultMetadata(writer, *this);
	writer.Field("offset", offset);
	writer.Key("rows").BeginArray();
	idx_t chunk_start = 0;
	idx_t end = MinValue<idx_t>(stored_rows, offset + limit);
	for (auto &chunk : chunks) {
		auto chunk_end = chunk_start + chunk->size();
		if (chunk_end <= offset) {
			chunk_start = chunk_end;
			continue;
		}
		if (chunk_start >= end) {
			break;
		}
		auto from = offset > chunk_start ? offset - chunk_start : 0;
		auto to = MinValue<idx_t>(chunk->size(), end - chunk_start);
		for (idx_t row = from; row < to; row++) {
			writer.BeginArray();
			for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
				writer.DuckValue(chunk->GetValue(col, row));
			}
			writer.EndArray();
		}
		chunk_start = chunk_end;
	}
	writer.EndArray();
	writer.EndObject();
	return writer.Take();
}

static string CsvEscape(const string &value, char delimiter) {
	bool needs_quotes = value.find(delimiter) != string::npos || value.find('"') != string::npos ||
	                    value.find('\n') != string::npos || value.find('\r') != string::npos;
	if (!needs_quotes) {
		return value;
	}
	return "\"" + StringUtil::Replace(value, "\"", "\"\"") + "\"";
}

string CellResult::ToCsv(char delimiter) const {
	string result;
	for (idx_t i = 0; i < names.size(); i++) {
		if (i > 0) {
			result += delimiter;
		}
		result += CsvEscape(names[i], delimiter);
	}
	result += "\n";
	for (auto &chunk : chunks) {
		for (idx_t row = 0; row < chunk->size(); row++) {
			for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
				if (col > 0) {
					result += delimiter;
				}
				auto value = chunk->GetValue(col, row);
				if (!value.IsNull()) {
					result += CsvEscape(value.ToString(), delimiter);
				}
			}
			result += "\n";
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Column summary
//===--------------------------------------------------------------------===//
enum class SummaryKind : uint8_t { NUMERIC, TEMPORAL, BOOLEAN, TEXT, OTHER };

static SummaryKind GetSummaryKind(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		return SummaryKind::BOOLEAN;
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
		return SummaryKind::TEMPORAL;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::ENUM:
	case LogicalTypeId::UUID:
		return SummaryKind::TEXT;
	default:
		break;
	}
	if (type.IsNumeric()) {
		return SummaryKind::NUMERIC;
	}
	return SummaryKind::OTHER;
}

static const char *SummaryKindToString(SummaryKind kind) {
	switch (kind) {
	case SummaryKind::NUMERIC:
		return "numeric";
	case SummaryKind::TEMPORAL:
		return "temporal";
	case SummaryKind::BOOLEAN:
		return "boolean";
	case SummaryKind::TEXT:
		return "text";
	default:
		return "other";
	}
}

static bool TryGetNumber(const Value &value, SummaryKind kind, double &result) {
	try {
		if (kind == SummaryKind::NUMERIC) {
			result = value.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
			return std::isfinite(result);
		}
		if (kind == SummaryKind::TEMPORAL) {
			auto ts = value.DefaultCastAs(LogicalType::TIMESTAMP).GetValue<timestamp_t>();
			if (!Value::IsFinite(ts)) {
				return false;
			}
			result = static_cast<double>(Timestamp::GetEpochMicroSeconds(ts));
			return true;
		}
	} catch (std::exception &) {
	}
	return false;
}

static string FormatBound(double value, SummaryKind kind, const LogicalType &type) {
	if (kind == SummaryKind::TEMPORAL) {
		auto ts = Timestamp::FromEpochMicroSeconds(static_cast<int64_t>(value));
		if (type.id() == LogicalTypeId::DATE) {
			return Value::TIMESTAMP(ts).DefaultCastAs(LogicalType::DATE).ToString();
		}
		return Value::TIMESTAMP(ts).ToString();
	}
	char buffer[64];
	snprintf(buffer, sizeof(buffer), "%.6g", value);
	return buffer;
}

string CellResult::ColumnSummaryJson() {
	if (!summary_json.empty()) {
		return summary_json;
	}
	static constexpr idx_t MAX_DISTINCT = 10000;
	static constexpr idx_t BIN_COUNT = 20;
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("row_count", stored_rows);
	writer.Field("complete", stored_rows == row_count);
	writer.Key("columns").BeginArray();
	for (idx_t col = 0; col < names.size(); col++) {
		auto kind = GetSummaryKind(types[col]);
		idx_t nulls = 0;
		idx_t count = 0;
		bool distinct_overflow = false;
		unordered_map<string, idx_t> counts;
		vector<double> numbers;
		string min_text, max_text;
		bool has_text_bounds = false;
		for (auto &chunk : chunks) {
			for (idx_t row = 0; row < chunk->size(); row++) {
				auto value = chunk->GetValue(col, row);
				count++;
				if (value.IsNull()) {
					nulls++;
					continue;
				}
				auto text = value.ToString();
				auto entry = counts.find(text);
				if (entry != counts.end()) {
					entry->second++;
				} else if (counts.size() < MAX_DISTINCT) {
					counts[text] = 1;
				} else {
					distinct_overflow = true;
				}
				double number;
				if ((kind == SummaryKind::NUMERIC || kind == SummaryKind::TEMPORAL) &&
				    TryGetNumber(value, kind, number)) {
					numbers.push_back(number);
				} else if (kind == SummaryKind::TEXT) {
					if (!has_text_bounds || text < min_text) {
						min_text = text;
					}
					if (!has_text_bounds || text > max_text) {
						max_text = text;
					}
					has_text_bounds = true;
				}
			}
		}
		writer.BeginObject();
		writer.Field("name", names[col]);
		writer.Field("type", types[col].ToString());
		writer.Field("kind", string(SummaryKindToString(kind)));
		writer.Field("count", count);
		writer.Field("nulls", nulls);
		writer.Field("distinct", static_cast<idx_t>(counts.size()));
		writer.Field("distinct_overflow", distinct_overflow);
		if (!numbers.empty()) {
			auto minmax = std::minmax_element(numbers.begin(), numbers.end());
			double min_value = *minmax.first;
			double max_value = *minmax.second;
			writer.Field("min", FormatBound(min_value, kind, types[col]));
			writer.Field("max", FormatBound(max_value, kind, types[col]));
			if (kind == SummaryKind::NUMERIC) {
				double sum = 0;
				for (auto n : numbers) {
					sum += n;
				}
				writer.Field("mean", sum / static_cast<double>(numbers.size()));
			}
			idx_t bins = min_value == max_value ? 1 : BIN_COUNT;
			bool integral = kind == SummaryKind::NUMERIC && counts.size() <= BIN_COUNT;
			if (integral) {
				// few distinct values: one bin per value reads better than ranges
				bins = 0;
			}
			writer.Key("histogram").BeginArray();
			if (bins == 0) {
				vector<std::pair<double, idx_t>> values;
				for (auto &entry : counts) {
					values.emplace_back(std::stod(entry.first), entry.second);
				}
				std::sort(values.begin(), values.end());
				for (auto &entry : values) {
					auto label = FormatBound(entry.first, kind, types[col]);
					writer.BeginObject().Field("lo", label).Field("hi", label).Field("count", entry.second).EndObject();
				}
			} else {
				vector<idx_t> histogram(bins, 0);
				double width = (max_value - min_value) / static_cast<double>(bins);
				for (auto n : numbers) {
					idx_t bin = width == 0 ? 0 : static_cast<idx_t>((n - min_value) / width);
					histogram[MinValue<idx_t>(bin, bins - 1)]++;
				}
				for (idx_t b = 0; b < bins; b++) {
					writer.BeginObject();
					writer.Field("lo", FormatBound(min_value + width * static_cast<double>(b), kind, types[col]));
					writer.Field("hi", FormatBound(min_value + width * static_cast<double>(b + 1), kind, types[col]));
					writer.Field("count", histogram[b]);
					writer.EndObject();
				}
			}
			writer.EndArray();
		} else if (has_text_bounds) {
			writer.Field("min", min_text);
			writer.Field("max", max_text);
		}
		if (kind != SummaryKind::NUMERIC && kind != SummaryKind::TEMPORAL) {
			vector<std::pair<string, idx_t>> top(counts.begin(), counts.end());
			std::sort(top.begin(), top.end(), [](const std::pair<string, idx_t> &a, const std::pair<string, idx_t> &b) {
				if (a.second != b.second) {
					return a.second > b.second;
				}
				return a.first < b.first;
			});
			if (top.size() > 10) {
				top.resize(10);
			}
			writer.Key("top").BeginArray();
			for (auto &entry : top) {
				writer.BeginObject().Field("value", entry.first).Field("count", entry.second).EndObject();
			}
			writer.EndArray();
		}
		writer.EndObject();
	}
	writer.EndArray();
	writer.EndObject();
	summary_json = writer.Take();
	return summary_json;
}

//===--------------------------------------------------------------------===//
// Execution
//===--------------------------------------------------------------------===//
static void SetError(CellResult &result, const string &message, const string &type) {
	result.status = CellStatus::FAILED;
	result.error = message;
	result.error_type = type;
}

//! Executes every statement of `sql`; the result of the last statement is kept
static void ExecuteStatements(Connection &connection, CellResult &out, idx_t max_rows) {
	auto start = std::chrono::steady_clock::now();
	auto finish = [&]() {
		out.elapsed_ms =
		    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
	};
	vector<unique_ptr<SQLStatement>> statements;
	try {
		statements = connection.ExtractStatements(out.sql);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		SetError(out, error.Message(), Exception::ExceptionTypeToString(error.Type()));
		finish();
		return;
	}
	out.statement_count = statements.size();
	if (statements.empty()) {
		out.status = CellStatus::SUCCESS;
		finish();
		return;
	}
	for (idx_t i = 0; i < statements.size(); i++) {
		unique_ptr<QueryResult> result;
		try {
			result = connection.Query(std::move(statements[i]));
		} catch (std::exception &ex) {
			ErrorData error(ex);
			SetError(out, error.Message(), Exception::ExceptionTypeToString(error.Type()));
			break;
		}
		if (result->HasError()) {
			auto type = result->GetErrorType();
			if (type == ExceptionType::INTERRUPT) {
				out.status = CellStatus::CANCELLED;
				out.error = "Query was cancelled";
				out.error_type = "Interrupt";
			} else {
				SetError(out, result->GetError(), Exception::ExceptionTypeToString(type));
			}
			if (statements.size() > 1) {
				out.error = StringUtil::Format("Statement %llu of %llu: %s", i + 1, statements.size(), out.error);
			}
			break;
		}
		if (i + 1 < statements.size()) {
			continue;
		}
		try {
			out.statement_type = StatementTypeToString(result->GetStatementType());
			for (auto &name : result->GetNames()) {
				out.names.push_back(name.GetIdentifierName());
			}
			out.types = result->GetTypes();
			out.row_count = result->RowCount();
			while (out.stored_rows < max_rows) {
				auto chunk = result->Fetch();
				if (!chunk || chunk->size() == 0) {
					break;
				}
				auto remaining = max_rows - out.stored_rows;
				if (chunk->size() > remaining) {
					chunk->SetChildCardinality(remaining);
				}
				out.stored_rows += chunk->size();
				out.chunks.push_back(std::move(chunk));
			}
			out.status = CellStatus::SUCCESS;
		} catch (std::exception &ex) {
			ErrorData error(ex);
			if (error.Type() == ExceptionType::INTERRUPT) {
				out.status = CellStatus::CANCELLED;
				out.error = "Query was cancelled";
				out.error_type = "Interrupt";
			} else {
				SetError(out, error.Message(), Exception::ExceptionTypeToString(error.Type()));
			}
		}
	}
	finish();
}

unique_ptr<Connection> WebServer::NewConnection() {
	if (!db) {
		throw InvalidInputException("The web UI server is not running");
	}
	return make_uniq<Connection>(*db);
}

shared_ptr<NotebookSession> WebServer::GetSession(const string &notebook_id) {
	std::lock_guard<std::mutex> guard(sessions_lock);
	auto entry = sessions.find(notebook_id);
	if (entry != sessions.end()) {
		return entry->second;
	}
	auto session = make_shared_ptr<NotebookSession>();
	session->connection = NewConnection();
	// progress is reported through the event stream, not printed
	session->connection->Query("SET enable_progress_bar = true");
	session->connection->Query("SET enable_progress_bar_print = false");
	sessions[notebook_id] = session;
	return session;
}

void WebServer::ReleaseSession(const string &notebook_id) {
	shared_ptr<NotebookSession> session;
	{
		std::lock_guard<std::mutex> guard(sessions_lock);
		auto entry = sessions.find(notebook_id);
		if (entry == sessions.end()) {
			return;
		}
		session = entry->second;
		sessions.erase(entry);
	}
	session->connection->Interrupt();
}

shared_ptr<CellResult> WebServer::ExecuteCell(const string &notebook_id, const string &cell_id, const string &source) {
	auto notebook = store.Get(notebook_id);
	auto idx = notebook.FindCell(cell_id);
	if (!idx.IsValid()) {
		throw InvalidInputException("Cell \"%s\" does not exist in notebook \"%s\"", cell_id, notebook_id);
	}
	auto session = GetSession(notebook_id);
	auto result = make_shared_ptr<CellResult>();
	result->run_id = GenerateId();
	result->notebook_id = notebook_id;
	result->cell_id = cell_id;
	result->sql = notebook.cells[idx.GetIndex()].sql;
	result->source = source;
	result->started = NowMillis();
	result->status = CellStatus::QUEUED;
	{
		std::lock_guard<std::mutex> guard(session->state_lock);
		session->results[cell_id] = result;
	}
	PublishCellState(*result);

	std::lock_guard<std::mutex> execution_guard(session->execution_lock);
	{
		std::lock_guard<std::mutex> guard(session->state_lock);
		if (session->results[cell_id] != result) {
			// superseded by a newer run of the same cell while queued
			return result;
		}
		result->status = CellStatus::RUNNING;
		session->running = result;
	}
	PublishCellState(*result);
	if (source == "mcp") {
		PublishActivity(source, "run_cell", result->sql);
	}

	auto final_result = make_shared_ptr<CellResult>();
	final_result->run_id = result->run_id;
	final_result->notebook_id = notebook_id;
	final_result->cell_id = cell_id;
	final_result->sql = result->sql;
	final_result->source = source;
	final_result->started = result->started;
	ExecuteStatements(*session->connection, *final_result, config.max_rows);
	{
		std::lock_guard<std::mutex> guard(session->state_lock);
		session->running.reset();
		auto current = session->results.find(cell_id);
		if (current != session->results.end() && current->second == result) {
			current->second = final_result;
		}
	}
	PublishCellState(*final_result);
	{
		std::lock_guard<std::mutex> guard(monitor_lock);
		catalog_check_requested = true;
	}
	monitor_cv.notify_all();
	return final_result;
}

bool WebServer::CancelNotebook(const string &notebook_id) {
	shared_ptr<NotebookSession> session;
	{
		std::lock_guard<std::mutex> guard(sessions_lock);
		auto entry = sessions.find(notebook_id);
		if (entry == sessions.end()) {
			return false;
		}
		session = entry->second;
	}
	bool was_running;
	{
		std::lock_guard<std::mutex> guard(session->state_lock);
		was_running = session->running != nullptr;
	}
	if (was_running) {
		session->connection->Interrupt();
	}
	return was_running;
}

shared_ptr<CellResult> WebServer::GetCellResult(const string &notebook_id, const string &cell_id) {
	std::lock_guard<std::mutex> guard(sessions_lock);
	auto entry = sessions.find(notebook_id);
	if (entry == sessions.end()) {
		return nullptr;
	}
	std::lock_guard<std::mutex> state_guard(entry->second->state_lock);
	auto result = entry->second->results.find(cell_id);
	if (result == entry->second->results.end()) {
		return nullptr;
	}
	return result->second;
}

unique_ptr<CellResult> WebServer::RunQuery(const string &sql, idx_t max_rows, const string &source) {
	auto connection = NewConnection();
	auto result = make_uniq<CellResult>();
	result->run_id = GenerateId();
	result->sql = sql;
	result->source = source;
	result->started = NowMillis();
	ExecuteStatements(*connection, *result, max_rows);
	{
		std::lock_guard<std::mutex> guard(monitor_lock);
		catalog_check_requested = true;
	}
	monitor_cv.notify_all();
	return result;
}

//===--------------------------------------------------------------------===//
// Catalog
//===--------------------------------------------------------------------===//
string WebServer::ComputeCatalogSignature(Connection &connection) {
	auto &context = *connection.context;
	string signature;
	context.RunFunctionInTransaction([&]() {
		auto databases = DatabaseManager::Get(context).GetDatabases(context);
		for (auto &database : databases) {
			signature += database->GetName().GetIdentifierName();
			signature += ':';
			try {
				auto version = database->GetCatalog().GetCatalogVersion(context);
				signature += version.IsValid() ? std::to_string(version.GetIndex()) : "?";
			} catch (std::exception &) {
				signature += "!";
			}
			signature += ';';
		}
	});
	return signature;
}

void WebServer::CheckCatalog(Connection &connection) {
	string signature;
	try {
		signature = ComputeCatalogSignature(connection);
	} catch (std::exception &) {
		return;
	}
	bool changed;
	{
		std::lock_guard<std::mutex> guard(monitor_lock);
		changed = !catalog_signature.empty() && catalog_signature != signature;
		catalog_signature = signature;
	}
	if (changed) {
		events.Publish("catalog_changed", "{}");
	}
}

static unique_ptr<QueryResult> RunChecked(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	if (result->HasError()) {
		result->ThrowError();
	}
	return result;
}

template <class CALLBACK>
static void ForEachRow(QueryResult &result, CALLBACK &&callback) {
	while (true) {
		auto chunk = result.Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			callback(*chunk, row);
		}
	}
}

static string GetText(DataChunk &chunk, idx_t col, idx_t row) {
	auto value = chunk.GetValue(col, row);
	return value.IsNull() ? string() : value.ToString();
}

string WebServer::CatalogJson() {
	auto connection = NewConnection();
	struct ColumnInfo {
		string name;
		string type;
		bool nullable;
	};
	struct TableInfo {
		string name;
		string kind;
		string comment;
		Value estimated_rows;
		vector<ColumnInfo> columns;
	};
	struct SchemaInfo {
		string name;
		vector<TableInfo> tables;
		unordered_map<string, idx_t> table_index;
	};
	struct DatabaseInfo {
		string name;
		string path;
		string type;
		bool readonly;
		vector<SchemaInfo> schemas;
		unordered_map<string, idx_t> schema_index;
	};
	vector<DatabaseInfo> databases;
	unordered_map<string, idx_t> database_index;

	auto default_db = RunChecked(*connection, "SELECT current_database()");
	string current_database;
	ForEachRow(*default_db, [&](DataChunk &chunk, idx_t row) { current_database = GetText(chunk, 0, row); });

	auto db_result = RunChecked(*connection, "SELECT database_name, path, type, readonly FROM duckdb_databases() "
	                                         "WHERE NOT internal ORDER BY database_name");
	ForEachRow(*db_result, [&](DataChunk &chunk, idx_t row) {
		DatabaseInfo info;
		info.name = GetText(chunk, 0, row);
		info.path = GetText(chunk, 1, row);
		info.type = GetText(chunk, 2, row);
		auto readonly = chunk.GetValue(3, row);
		info.readonly = !readonly.IsNull() && BooleanValue::Get(readonly);
		database_index[info.name] = databases.size();
		databases.push_back(std::move(info));
	});
	auto find_schema = [&](const string &db_name, const string &schema_name) -> SchemaInfo * {
		auto db_entry = database_index.find(db_name);
		if (db_entry == database_index.end()) {
			return nullptr;
		}
		auto &db_info = databases[db_entry->second];
		auto schema_entry = db_info.schema_index.find(schema_name);
		if (schema_entry == db_info.schema_index.end()) {
			SchemaInfo schema;
			schema.name = schema_name;
			db_info.schema_index[schema_name] = db_info.schemas.size();
			db_info.schemas.push_back(std::move(schema));
			return &db_info.schemas.back();
		}
		return &db_info.schemas[schema_entry->second];
	};
	auto schema_result = RunChecked(*connection, "SELECT database_name, schema_name FROM duckdb_schemas() "
	                                             "WHERE NOT internal ORDER BY database_name, schema_name");
	ForEachRow(*schema_result,
	           [&](DataChunk &chunk, idx_t row) { find_schema(GetText(chunk, 0, row), GetText(chunk, 1, row)); });

	auto table_result = RunChecked(
	    *connection,
	    "SELECT database_name, schema_name, table_name, 'table' AS kind, estimated_size, comment FROM duckdb_tables() "
	    "WHERE NOT internal UNION ALL "
	    "SELECT database_name, schema_name, view_name, 'view', NULL, comment FROM duckdb_views() WHERE NOT internal "
	    "ORDER BY 1, 2, 3");
	ForEachRow(*table_result, [&](DataChunk &chunk, idx_t row) {
		auto schema = find_schema(GetText(chunk, 0, row), GetText(chunk, 1, row));
		if (!schema) {
			return;
		}
		TableInfo table;
		table.name = GetText(chunk, 2, row);
		table.kind = GetText(chunk, 3, row);
		table.estimated_rows = chunk.GetValue(4, row);
		table.comment = GetText(chunk, 5, row);
		schema->table_index[table.name] = schema->tables.size();
		schema->tables.push_back(std::move(table));
	});
	auto column_result = RunChecked(*connection,
	                                "SELECT database_name, schema_name, table_name, column_name, data_type, is_nullable "
	                                "FROM duckdb_columns() WHERE NOT internal "
	                                "ORDER BY database_name, schema_name, table_name, column_index");
	ForEachRow(*column_result, [&](DataChunk &chunk, idx_t row) {
		auto schema = find_schema(GetText(chunk, 0, row), GetText(chunk, 1, row));
		if (!schema) {
			return;
		}
		auto table_entry = schema->table_index.find(GetText(chunk, 2, row));
		if (table_entry == schema->table_index.end()) {
			return;
		}
		ColumnInfo column;
		column.name = GetText(chunk, 3, row);
		column.type = GetText(chunk, 4, row);
		auto nullable = chunk.GetValue(5, row);
		column.nullable = nullable.IsNull() || BooleanValue::Get(nullable);
		schema->tables[table_entry->second].columns.push_back(std::move(column));
	});

	JsonWriter writer;
	writer.BeginObject();
	writer.Field("current_database", current_database);
	writer.Key("databases").BeginArray();
	for (auto &database : databases) {
		writer.BeginObject();
		writer.Field("name", database.name).Field("path", database.path).Field("type", database.type);
		writer.Field("readonly", database.readonly);
		writer.Key("schemas").BeginArray();
		for (auto &schema : database.schemas) {
			writer.BeginObject();
			writer.Field("name", schema.name);
			writer.Key("tables").BeginArray();
			for (auto &table : schema.tables) {
				writer.BeginObject();
				writer.Field("name", table.name).Field("kind", table.kind);
				if (!table.comment.empty()) {
					writer.Field("comment", table.comment);
				}
				if (!table.estimated_rows.IsNull()) {
					writer.Key("estimated_rows").Raw(table.estimated_rows.ToString());
				}
				writer.Key("columns").BeginArray();
				for (auto &column : table.columns) {
					writer.BeginObject().Field("name", column.name).Field("type", column.type);
					writer.Field("nullable", column.nullable).EndObject();
				}
				writer.EndArray();
				writer.EndObject();
			}
			writer.EndArray();
			writer.EndObject();
		}
		writer.EndArray();
		writer.EndObject();
	}
	writer.EndArray();
	writer.EndObject();
	return writer.Take();
}

static string QualifiedName(const string &database, const string &schema, const string &table) {
	string result;
	if (!database.empty()) {
		result += SQLIdentifier::ToString(database) + ".";
	}
	if (!schema.empty()) {
		result += SQLIdentifier::ToString(schema) + ".";
	}
	result += SQLIdentifier::ToString(table);
	return result;
}

static string ResultToJson(QueryResult &result) {
	JsonWriter writer;
	writer.BeginObject();
	writer.Key("columns").BeginArray();
	auto &names = result.GetNames();
	auto &types = result.GetTypes();
	for (idx_t i = 0; i < names.size(); i++) {
		writer.BeginObject().Field("name", names[i].GetIdentifierName()).Field("type", types[i].ToString()).EndObject();
	}
	writer.EndArray();
	writer.Key("rows").BeginArray();
	ForEachRow(result, [&](DataChunk &chunk, idx_t row) {
		writer.BeginArray();
		for (idx_t col = 0; col < chunk.ColumnCount(); col++) {
			writer.DuckValue(chunk.GetValue(col, row));
		}
		writer.EndArray();
	});
	writer.EndArray();
	writer.EndObject();
	return writer.Take();
}

string WebServer::TableSummaryJson(const string &database, const string &schema, const string &table) {
	auto connection = NewConnection();
	auto name = QualifiedName(database, schema, table);
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("name", name);
	auto count = RunChecked(*connection, "SELECT count(*) FROM " + name);
	ForEachRow(*count,
	           [&](DataChunk &chunk, idx_t row) { writer.Key("row_count").Raw(chunk.GetValue(0, row).ToString()); });
	auto summary = RunChecked(*connection, "SUMMARIZE " + name);
	writer.Key("summary").Raw(ResultToJson(*summary));
	auto preview = RunChecked(*connection, "FROM " + name + " LIMIT 100");
	writer.Key("preview").Raw(ResultToJson(*preview));
	writer.EndObject();
	return writer.Take();
}

string WebServer::DescribeTableJson(const string &database, const string &schema, const string &table) {
	auto connection = NewConnection();
	auto name = QualifiedName(database, schema, table);
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("name", name);
	auto describe = RunChecked(*connection, "DESCRIBE " + name);
	writer.Key("columns").Raw(ResultToJson(*describe));
	auto count = RunChecked(*connection, "SELECT count(*) FROM " + name);
	ForEachRow(*count,
	           [&](DataChunk &chunk, idx_t row) { writer.Key("row_count").Raw(chunk.GetValue(0, row).ToString()); });
	writer.EndObject();
	return writer.Take();
}

string WebServer::AutocompleteJson(const string &sql) {
	auto connection = NewConnection();
	JsonWriter writer;
	writer.BeginObject();
	auto result = connection->Query("SELECT suggestion, suggestion_start FROM sql_auto_complete($1)", sql);
	if (result->HasError()) {
		// the autocomplete extension may not be available: try to load it once
		auto load = connection->Query("LOAD autocomplete");
		if (!load->HasError()) {
			result = connection->Query("SELECT suggestion, suggestion_start FROM sql_auto_complete($1)", sql);
		}
	}
	if (result->HasError()) {
		writer.Field("available", false);
		writer.Key("suggestions").BeginArray().EndArray();
	} else {
		writer.Field("available", true);
		writer.Key("suggestions").BeginArray();
		ForEachRow(*result, [&](DataChunk &chunk, idx_t row) {
			writer.BeginObject();
			writer.Field("text", GetText(chunk, 0, row));
			auto start = chunk.GetValue(1, row);
			writer.Field("start", start.IsNull() ? int64_t(0) : start.GetValue<int64_t>());
			writer.EndObject();
		});
		writer.EndArray();
	}
	writer.EndObject();
	return writer.Take();
}

string WebServer::FormatSqlJson(const string &sql) {
	auto connection = NewConnection();
	auto result = connection->Query("SELECT duckdb_format_sql($1)", sql);
	if (result->HasError()) {
		auto load = connection->Query("LOAD autocomplete");
		if (!load->HasError()) {
			result = connection->Query("SELECT duckdb_format_sql($1)", sql);
		}
	}
	if (result->HasError()) {
		result->ThrowError();
	}
	string formatted = sql;
	ForEachRow(*result, [&](DataChunk &chunk, idx_t row) { formatted = GetText(chunk, 0, row); });
	JsonWriter writer;
	writer.BeginObject().Field("sql", formatted).EndObject();
	return writer.Take();
}

string WebServer::InfoJson() {
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("version", string(DuckDB::LibraryVersion()));
	writer.Field("source_id", string(DuckDB::SourceID()));
	writer.Field("url", url);
	writer.Field("data_dir", config.data_dir);
	writer.Field("notebook_dir", store.GetDirectory());
	writer.Field("max_rows", config.max_rows);
	writer.Field("mcp_endpoint", url + "/mcp");
	writer.EndObject();
	return writer.Take();
}

string WebServer::SaveUpload(const string &file_name, const string &content) {
	if (config.data_dir.empty()) {
		throw InvalidInputException("Uploads need a data directory (SET web_ui_data_dir)");
	}
	string clean_name;
	for (auto c : file_name) {
		if (StringUtil::CharacterIsAlphaNumeric(c) || c == '.' || c == '-' || c == '_') {
			clean_name += c;
		} else {
			clean_name += '_';
		}
	}
	if (clean_name.empty() || clean_name[0] == '.') {
		clean_name = "upload" + clean_name;
	}
	namespace stdfs = std::filesystem;
	auto dir = stdfs::u8path(config.data_dir) / "uploads";
	std::error_code ec;
	stdfs::create_directories(dir, ec);
	auto path = (dir / clean_name).u8string();
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	if (!out) {
		throw IOException("Could not write upload \"%s\"", path);
	}
	out.write(content.data(), static_cast<std::streamsize>(content.size()));
	return path;
}

} // namespace web
} // namespace duckdb
