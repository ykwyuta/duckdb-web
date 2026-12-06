#include "web/json.hpp"

#include <cmath>
#include <cstdlib>

namespace duckdb {
namespace web {

using namespace duckdb_yyjson; // NOLINT

void JsonWriter::Separator() {
	if (after_key) {
		after_key = false;
		return;
	}
	if (!needs_comma.empty()) {
		if (needs_comma.back()) {
			result += ',';
		}
		needs_comma.back() = true;
	}
}

JsonWriter &JsonWriter::BeginObject() {
	Separator();
	result += '{';
	needs_comma.push_back(false);
	return *this;
}

JsonWriter &JsonWriter::EndObject() {
	result += '}';
	needs_comma.pop_back();
	return *this;
}

JsonWriter &JsonWriter::BeginArray() {
	Separator();
	result += '[';
	needs_comma.push_back(false);
	return *this;
}

JsonWriter &JsonWriter::EndArray() {
	result += ']';
	needs_comma.pop_back();
	return *this;
}

JsonWriter &JsonWriter::Key(const string &key) {
	Separator();
	result += Escape(key);
	result += ':';
	after_key = true;
	return *this;
}

JsonWriter &JsonWriter::String(const string &value) {
	Separator();
	result += Escape(value);
	return *this;
}

JsonWriter &JsonWriter::Int(int64_t value) {
	Separator();
	result += std::to_string(value);
	return *this;
}

JsonWriter &JsonWriter::UInt(uint64_t value) {
	Separator();
	result += std::to_string(value);
	return *this;
}

JsonWriter &JsonWriter::Double(double value) {
	Separator();
	if (!std::isfinite(value)) {
		result += "null";
		return *this;
	}
	char buffer[64];
	snprintf(buffer, sizeof(buffer), "%.17g", value);
	result += buffer;
	return *this;
}

JsonWriter &JsonWriter::Bool(bool value) {
	Separator();
	result += value ? "true" : "false";
	return *this;
}

JsonWriter &JsonWriter::Null() {
	Separator();
	result += "null";
	return *this;
}

JsonWriter &JsonWriter::Raw(const string &json) {
	Separator();
	result += json;
	return *this;
}

JsonWriter &JsonWriter::DuckValue(const Value &value) {
	if (value.IsNull()) {
		return Null();
	}
	if (value.type().id() == LogicalTypeId::BOOLEAN) {
		return Bool(BooleanValue::Get(value));
	}
	return String(value.ToString());
}

string JsonWriter::Escape(const string &value) {
	string out;
	out.reserve(value.size() + 2);
	out += '"';
	for (unsigned char c : value) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		default:
			if (c < 0x20) {
				char buffer[8];
				snprintf(buffer, sizeof(buffer), "\\u%04x", c);
				out += buffer;
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	out += '"';
	return out;
}

JsonDocument::~JsonDocument() {
	if (doc) {
		yyjson_doc_free(doc);
	}
}

unique_ptr<JsonDocument> JsonDocument::Parse(const string &text) {
	auto result = make_uniq<JsonDocument>();
	yyjson_read_err err;
	result->doc = yyjson_read_opts(const_cast<char *>(text.c_str()), text.size(), YYJSON_READ_NOFLAG, nullptr, &err);
	if (!result->doc) {
		throw InvalidInputException("Malformed JSON at position %llu: %s", static_cast<uint64_t>(err.pos),
		                            err.msg ? err.msg : "unknown error");
	}
	return result;
}

yyjson_val *JsonDocument::Root() const {
	return doc ? yyjson_doc_get_root(doc) : nullptr;
}

Json::val_t Json::Get(val_t obj, const char *key) {
	if (!obj || !yyjson_is_obj(obj)) {
		return nullptr;
	}
	return yyjson_obj_get(obj, key);
}

bool Json::IsObject(val_t val) {
	return val && yyjson_is_obj(val);
}

bool Json::IsArray(val_t val) {
	return val && yyjson_is_arr(val);
}

bool Json::IsString(val_t val) {
	return val && yyjson_is_str(val);
}

bool Json::IsNumber(val_t val) {
	return val && yyjson_is_num(val);
}

bool Json::HasString(val_t obj, const char *key) {
	return IsString(Get(obj, key));
}

string Json::AsString(val_t val) {
	if (!IsString(val)) {
		return string();
	}
	return string(yyjson_get_str(val), yyjson_get_len(val));
}

string Json::GetString(val_t obj, const char *key, const string &default_value) {
	auto val = Get(obj, key);
	if (!IsString(val)) {
		return default_value;
	}
	return AsString(val);
}

int64_t Json::GetInt(val_t obj, const char *key, int64_t default_value) {
	auto val = Get(obj, key);
	if (!IsNumber(val)) {
		if (IsString(val)) {
			auto str = AsString(val);
			char *end = nullptr;
			auto parsed = strtoll(str.c_str(), &end, 10);
			if (end && *end == '\0' && !str.empty()) {
				return parsed;
			}
		}
		return default_value;
	}
	return static_cast<int64_t>(yyjson_get_num(val));
}

bool Json::GetBool(val_t obj, const char *key, bool default_value) {
	auto val = Get(obj, key);
	if (!val || !yyjson_is_bool(val)) {
		return default_value;
	}
	return yyjson_get_bool(val);
}

string Json::Serialize(val_t val) {
	if (!val) {
		return "null";
	}
	size_t len = 0;
	auto text = yyjson_val_write(val, YYJSON_WRITE_NOFLAG, &len);
	if (!text) {
		return "null";
	}
	string result(text, len);
	free(text);
	return result;
}

} // namespace web
} // namespace duckdb
