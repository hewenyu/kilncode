#include "core/schema.hpp"
#include <algorithm>
#include <optional>
#include <string_view>

namespace kilncode {
namespace {
bool matches_type(std::string_view type, const Json& data) {
    return (type == "object" && data.is_object()) || (type == "array" && data.is_array()) ||
           (type == "boolean" && data.is_boolean()) || (type == "number" && data.is_number()) ||
           (type == "string" && data.is_string()) ||
           (type == "integer" && data.is_number_integer()) || (type == "null" && data.is_null());
}
} // namespace

void validate_json_schema(const Json& schema, const Json& data, const std::string& at,
                          bool enforce_max_items) {
    if (!schema.is_object()) throw Error("invalid schema at " + at);
    if (schema.contains("type")) {
        const auto& t = schema.at("type");
        if (t.is_string()) {
            auto expected = t.get<std::string>();
            if (!matches_type(expected, data))
                throw Error("invalid " + at + ": expected " + expected);
        } else if (t.is_array()) {
            bool ok = false;
            std::string names;
            for (const auto& entry : t) {
                if (!entry.is_string()) continue;
                auto expected = entry.get<std::string>();
                if (!names.empty()) names += "|";
                names += expected;
                if (matches_type(expected, data)) {
                    ok = true;
                    break;
                }
            }
            if (!ok) throw Error("invalid " + at + ": expected " + names);
        }
    }
    if (schema.contains("enum")) {
        if (!schema.at("enum").is_array()) throw Error("invalid schema enum at " + at);
        if (std::find(schema["enum"].begin(), schema["enum"].end(), data) == schema["enum"].end())
            throw Error("unsupported " + at);
    }
    if (data.is_string() && data.get_ref<const std::string&>().find('\0') != std::string::npos)
        throw Error("NUL character in " + at);
    if (data.is_number()) {
        if (schema.contains("minimum")) {
            if (!schema.at("minimum").is_number()) throw Error("invalid schema minimum at " + at);
            if (data < schema.at("minimum")) throw Error("out of range: " + at);
        }
        if (schema.contains("maximum")) {
            if (!schema.at("maximum").is_number()) throw Error("invalid schema maximum at " + at);
            if (data > schema.at("maximum")) throw Error("out of range: " + at);
        }
    }
    if (data.is_object()) {
        const auto required = schema.value("required", Json::array());
        if (!required.is_array()) throw Error("invalid schema required at " + at);
        for (const auto& k : required)
            if (!k.is_string() || !data.contains(k.get<std::string>()))
                throw Error("missing argument " +
                            (k.is_string() ? k.get<std::string>() : dump(k)));
        const auto fields = schema.value("properties", Json::object());
        if (!fields.is_object()) throw Error("invalid schema properties at " + at);
        for (const auto& [key, v] : data.items()) {
            if (key.find('\0') != std::string::npos)
                throw Error("NUL character in key of " + at);
            if (fields.contains(key))
                validate_json_schema(fields.at(key), v, at + "." + key, enforce_max_items);
            else if (schema.contains("additionalProperties")) {
                if (!schema.at("additionalProperties").is_boolean())
                    throw Error("invalid schema additionalProperties at " + at);
                if (!schema.at("additionalProperties").get<bool>())
                    throw Error("unknown argument " + key);
                validate_json_schema(Json::object(), v, at + "." + key, enforce_max_items);
            } else {
                validate_json_schema(Json::object(), v, at + "." + key, enforce_max_items);
            }
        }
    }
    if (data.is_array()) {
        auto non_negative_count = [&](const char* field) -> std::optional<size_t> {
            if (!schema.contains(field)) return std::nullopt;
            const auto& raw = schema.at(field);
            if (!raw.is_number_integer()) throw Error(std::string("invalid schema ") + field);
            if (raw.is_number_unsigned()) return raw.get<size_t>();
            auto v = raw.get<int64_t>();
            if (v < 0) throw Error(std::string("negative schema ") + field);
            return static_cast<size_t>(v);
        };
        if (auto min_items = non_negative_count("minItems"); min_items && data.size() < *min_items)
            throw Error("too few items in " + at);
        if (enforce_max_items) {
            if (auto max_items = non_negative_count("maxItems");
                max_items && data.size() > *max_items)
                throw Error("too many items in " + at);
        }
        if (schema.contains("items")) {
            for (const auto& v : data)
                validate_json_schema(schema["items"], v, at + "[]", enforce_max_items);
        } else {
            for (const auto& v : data)
                validate_json_schema(Json::object(), v, at + "[]", enforce_max_items);
        }
    }
}
} // namespace kilncode
