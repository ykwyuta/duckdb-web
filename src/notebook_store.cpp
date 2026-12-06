#include "web/web_server.hpp"
#include "web/json.hpp"

#include "duckdb/common/string_util.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <random>

namespace duckdb {
namespace web {

int64_t NowMillis() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(
	           std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

string GenerateId() {
	static std::mutex id_lock;
	std::lock_guard<std::mutex> guard(id_lock);
	static std::mt19937_64 *engine = new std::mt19937_64(std::random_device()());
	static const char *alphabet = "0123456789abcdefghijklmnopqrstuvwxyz";
	string result;
	for (idx_t i = 0; i < 12; i++) {
		result += alphabet[(*engine)() % 36];
	}
	return result;
}

//===--------------------------------------------------------------------===//
// EventBus
//===--------------------------------------------------------------------===//
void EventBus::Publish(const string &type, string data) {
	{
		std::lock_guard<std::mutex> guard(lock);
		ServerEvent event;
		event.seq = ++seq;
		event.type = type;
		event.data = std::move(data);
		events.push_back(std::move(event));
		while (events.size() > MAX_BUFFERED_EVENTS) {
			events.pop_front();
		}
	}
	cv.notify_all();
}

vector<ServerEvent> EventBus::WaitForEvents(uint64_t after, int64_t timeout_ms, bool &is_stopped) {
	std::unique_lock<std::mutex> guard(lock);
	cv.wait_for(guard, std::chrono::milliseconds(timeout_ms), [&]() { return stopped || seq > after; });
	is_stopped = stopped;
	vector<ServerEvent> result;
	for (auto &event : events) {
		if (event.seq > after) {
			result.push_back(event);
		}
	}
	return result;
}

uint64_t EventBus::LatestSeq() {
	std::lock_guard<std::mutex> guard(lock);
	return seq;
}

void EventBus::Stop() {
	{
		std::lock_guard<std::mutex> guard(lock);
		stopped = true;
	}
	cv.notify_all();
}

void EventBus::Reset() {
	std::lock_guard<std::mutex> guard(lock);
	stopped = false;
	events.clear();
}

//===--------------------------------------------------------------------===//
// NotebookData
//===--------------------------------------------------------------------===//
optional_idx NotebookData::FindCell(const string &cell_id) const {
	for (idx_t i = 0; i < cells.size(); i++) {
		if (cells[i].id == cell_id) {
			return i;
		}
	}
	return optional_idx();
}

string NotebookData::ToJson() const {
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("id", id).Field("name", name).Field("created", created).Field("updated", updated);
	writer.Key("cells").BeginArray();
	for (auto &cell : cells) {
		writer.BeginObject().Field("id", cell.id).Field("sql", cell.sql).EndObject();
	}
	writer.EndArray();
	writer.EndObject();
	return writer.Take();
}

string NotebookData::SummaryJson() const {
	JsonWriter writer;
	writer.BeginObject();
	writer.Field("id", id).Field("name", name).Field("created", created).Field("updated", updated);
	writer.Field("cell_count", static_cast<idx_t>(cells.size()));
	writer.EndObject();
	return writer.Take();
}

NotebookData NotebookData::FromJson(const string &json) {
	auto doc = JsonDocument::Parse(json);
	auto root = doc->Root();
	if (!Json::IsObject(root)) {
		throw InvalidInputException("Notebook file is not a JSON object");
	}
	NotebookData result;
	result.id = Json::GetString(root, "id");
	result.name = Json::GetString(root, "name", "Untitled");
	result.created = Json::GetInt(root, "created", 0);
	result.updated = Json::GetInt(root, "updated", result.created);
	auto cells = Json::Get(root, "cells");
	if (Json::IsArray(cells)) {
		size_t idx, max;
		duckdb_yyjson::yyjson_val *cell;
		yyjson_arr_foreach(cells, idx, max, cell) {
			CellData data;
			data.id = Json::GetString(cell, "id");
			if (data.id.empty()) {
				data.id = GenerateId();
			}
			data.sql = Json::GetString(cell, "sql");
			result.cells.push_back(std::move(data));
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// NotebookStore
//===--------------------------------------------------------------------===//
static bool IsValidId(const string &id) {
	if (id.empty() || id.size() > 64) {
		return false;
	}
	for (auto c : id) {
		if (!StringUtil::CharacterIsAlphaNumeric(c) && c != '-' && c != '_') {
			return false;
		}
	}
	return true;
}

void NotebookStore::Open(const string &data_dir) {
	std::lock_guard<std::mutex> guard(lock);
	notebooks.clear();
	directory.clear();
	if (data_dir.empty()) {
		return;
	}
	namespace stdfs = std::filesystem;
	auto dir = stdfs::u8path(data_dir) / "notebooks";
	std::error_code ec;
	stdfs::create_directories(dir, ec);
	if (ec || !stdfs::is_directory(dir, ec)) {
		// fall back to keeping notebooks in memory
		return;
	}
	directory = dir.u8string();
	for (auto &entry : stdfs::directory_iterator(dir, ec)) {
		auto name = entry.path().filename().u8string();
		if (!entry.is_regular_file(ec) || !StringUtil::EndsWith(name, ".json")) {
			continue;
		}
		try {
			std::ifstream in(entry.path(), std::ios::binary);
			if (!in) {
				continue;
			}
			std::stringstream buffer;
			buffer << in.rdbuf();
			auto notebook = NotebookData::FromJson(buffer.str());
			if (!IsValidId(notebook.id)) {
				notebook.id = name.substr(0, name.size() - 5);
			}
			if (IsValidId(notebook.id)) {
				notebooks[notebook.id] = std::move(notebook);
			}
		} catch (std::exception &) {
			// skip unreadable notebooks
		}
	}
}

string NotebookStore::GetDirectory() const {
	return directory;
}

string NotebookStore::NotebookPath(const string &id) const {
	return (std::filesystem::u8path(directory) / (id + ".json")).u8string();
}

void NotebookStore::Persist(const NotebookData &notebook) {
	if (directory.empty()) {
		return;
	}
	auto path = NotebookPath(notebook.id);
	auto tmp_path = path + ".tmp";
	auto content = notebook.ToJson();
	{
		std::ofstream out(std::filesystem::u8path(tmp_path), std::ios::binary | std::ios::trunc);
		if (!out) {
			throw IOException("Could not write notebook file \"%s\"", tmp_path);
		}
		out.write(content.data(), static_cast<std::streamsize>(content.size()));
	}
	std::error_code ec;
	std::filesystem::rename(std::filesystem::u8path(tmp_path), std::filesystem::u8path(path), ec);
	if (ec) {
		throw IOException("Could not write notebook file \"%s\": %s", path, ec.message());
	}
}

vector<NotebookData> NotebookStore::List() {
	std::lock_guard<std::mutex> guard(lock);
	vector<NotebookData> result;
	for (auto &entry : notebooks) {
		result.push_back(entry.second);
	}
	std::sort(result.begin(), result.end(), [](const NotebookData &a, const NotebookData &b) {
		if (a.created != b.created) {
			return a.created < b.created;
		}
		return a.id < b.id;
	});
	return result;
}

bool NotebookStore::TryGet(const string &id, NotebookData &result) {
	std::lock_guard<std::mutex> guard(lock);
	auto entry = notebooks.find(id);
	if (entry == notebooks.end()) {
		return false;
	}
	result = entry->second;
	return true;
}

NotebookData &NotebookStore::GetInternal(const string &id) {
	auto entry = notebooks.find(id);
	if (entry == notebooks.end()) {
		throw InvalidInputException("Notebook \"%s\" does not exist", id);
	}
	return entry->second;
}

NotebookData NotebookStore::Get(const string &id) {
	std::lock_guard<std::mutex> guard(lock);
	return GetInternal(id);
}

NotebookData NotebookStore::Create(const string &name, const vector<string> &cell_sql) {
	std::lock_guard<std::mutex> guard(lock);
	NotebookData notebook;
	notebook.id = GenerateId();
	notebook.name = name.empty() ? "Untitled Notebook" : name;
	notebook.created = NowMillis();
	notebook.updated = notebook.created;
	for (auto &sql : cell_sql) {
		notebook.cells.push_back(CellData {GenerateId(), sql});
	}
	if (notebook.cells.empty()) {
		notebook.cells.push_back(CellData {GenerateId(), ""});
	}
	Persist(notebook);
	notebooks[notebook.id] = notebook;
	return notebook;
}

NotebookData NotebookStore::Rename(const string &id, const string &name) {
	std::lock_guard<std::mutex> guard(lock);
	auto &notebook = GetInternal(id);
	notebook.name = name.empty() ? "Untitled Notebook" : name;
	notebook.updated = NowMillis();
	Persist(notebook);
	return notebook;
}

void NotebookStore::Delete(const string &id) {
	std::lock_guard<std::mutex> guard(lock);
	GetInternal(id);
	notebooks.erase(id);
	if (!directory.empty()) {
		std::error_code ec;
		std::filesystem::remove(std::filesystem::u8path(NotebookPath(id)), ec);
	}
}

NotebookData NotebookStore::AddCell(const string &id, const string &sql, optional_idx position, string &cell_id) {
	std::lock_guard<std::mutex> guard(lock);
	auto &notebook = GetInternal(id);
	cell_id = GenerateId();
	CellData cell {cell_id, sql};
	if (position.IsValid() && position.GetIndex() < notebook.cells.size()) {
		notebook.cells.insert(notebook.cells.begin() + static_cast<int64_t>(position.GetIndex()), std::move(cell));
	} else {
		notebook.cells.push_back(std::move(cell));
	}
	notebook.updated = NowMillis();
	Persist(notebook);
	return notebook;
}

NotebookData NotebookStore::UpdateCell(const string &id, const string &cell_id, const string &sql) {
	std::lock_guard<std::mutex> guard(lock);
	auto &notebook = GetInternal(id);
	auto idx = notebook.FindCell(cell_id);
	if (!idx.IsValid()) {
		throw InvalidInputException("Cell \"%s\" does not exist in notebook \"%s\"", cell_id, id);
	}
	notebook.cells[idx.GetIndex()].sql = sql;
	notebook.updated = NowMillis();
	Persist(notebook);
	return notebook;
}

NotebookData NotebookStore::DeleteCell(const string &id, const string &cell_id) {
	std::lock_guard<std::mutex> guard(lock);
	auto &notebook = GetInternal(id);
	auto idx = notebook.FindCell(cell_id);
	if (!idx.IsValid()) {
		throw InvalidInputException("Cell \"%s\" does not exist in notebook \"%s\"", cell_id, id);
	}
	notebook.cells.erase(notebook.cells.begin() + static_cast<int64_t>(idx.GetIndex()));
	notebook.updated = NowMillis();
	Persist(notebook);
	return notebook;
}

NotebookData NotebookStore::MoveCell(const string &id, const string &cell_id, idx_t position) {
	std::lock_guard<std::mutex> guard(lock);
	auto &notebook = GetInternal(id);
	auto idx = notebook.FindCell(cell_id);
	if (!idx.IsValid()) {
		throw InvalidInputException("Cell \"%s\" does not exist in notebook \"%s\"", cell_id, id);
	}
	auto cell = notebook.cells[idx.GetIndex()];
	notebook.cells.erase(notebook.cells.begin() + static_cast<int64_t>(idx.GetIndex()));
	position = MinValue<idx_t>(position, notebook.cells.size());
	notebook.cells.insert(notebook.cells.begin() + static_cast<int64_t>(position), std::move(cell));
	notebook.updated = NowMillis();
	Persist(notebook);
	return notebook;
}

} // namespace web
} // namespace duckdb
