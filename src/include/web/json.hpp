//===----------------------------------------------------------------------===//
//                         DuckDB Web UI
//
// web/json.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "yyjson.hpp"

namespace duckdb {
namespace web {

//! Appends JSON text to a string; the caller is responsible for structure (commas are handled automatically)
class JsonWriter {
public:
	JsonWriter &BeginObject();
	JsonWriter &EndObject();
	JsonWriter &BeginArray();
	JsonWriter &EndArray();
	JsonWriter &Key(const string &key);
	JsonWriter &String(const string &value);
	JsonWriter &Int(int64_t value);
	JsonWriter &UInt(uint64_t value);
	JsonWriter &Double(double value);
	JsonWriter &Bool(bool value);
	JsonWriter &Null();
	//! Inserts already serialized JSON
	JsonWriter &Raw(const string &json);
	//! Writes a DuckDB value: NULL as null, BOOLEAN as bool, everything else as its string rendering
	JsonWriter &DuckValue(const Value &value);

	template <class T>
	JsonWriter &Field(const string &key, const T &value);

	const string &GetString() const {
		return result;
	}
	string Take() {
		return std::move(result);
	}

	static string Escape(const string &value);

private:
	void Separator();

private:
	string result;
	//! Whether the current container needs a comma before the next element
	vector<bool> needs_comma;
	bool after_key = false;
};

template <>
inline JsonWriter &JsonWriter::Field(const string &key, const string &value) {
	return Key(key).String(value);
}
template <>
inline JsonWriter &JsonWriter::Field(const string &key, const int64_t &value) {
	return Key(key).Int(value);
}
template <>
inline JsonWriter &JsonWriter::Field(const string &key, const idx_t &value) {
	return Key(key).UInt(value);
}
template <>
inline JsonWriter &JsonWriter::Field(const string &key, const bool &value) {
	return Key(key).Bool(value);
}
template <>
inline JsonWriter &JsonWriter::Field(const string &key, const double &value) {
	return Key(key).Double(value);
}

//! Owns a parsed (immutable) yyjson document
class JsonDocument {
public:
	JsonDocument() = default;
	~JsonDocument();
	JsonDocument(const JsonDocument &) = delete;
	JsonDocument &operator=(const JsonDocument &) = delete;

	//! Parses the text; throws InvalidInputException on malformed JSON
	static unique_ptr<JsonDocument> Parse(const string &text);

	duckdb_yyjson::yyjson_val *Root() const;

private:
	duckdb_yyjson::yyjson_doc *doc = nullptr;
};

//! Accessors that tolerate missing or mistyped members
struct Json {
	using val_t = duckdb_yyjson::yyjson_val *;
	static val_t Get(val_t obj, const char *key);
	static bool IsObject(val_t val);
	static bool IsArray(val_t val);
	static bool IsString(val_t val);
	static bool IsNumber(val_t val);
	static bool HasString(val_t obj, const char *key);
	static string GetString(val_t obj, const char *key, const string &default_value = string());
	static int64_t GetInt(val_t obj, const char *key, int64_t default_value);
	static bool GetBool(val_t obj, const char *key, bool default_value);
	static string AsString(val_t val);
	//! Serializes the value back to JSON text
	static string Serialize(val_t val);
};

} // namespace web
} // namespace duckdb
