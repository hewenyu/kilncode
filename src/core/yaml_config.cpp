#include "core/types.hpp"
#include <yaml.h>

namespace kilncode {
namespace {
// Configuration is a tree, with no aliases, merge keys or implicit dates.
struct Document {
    yaml_document_t doc{};
    std::set<int> seen;
    Document(yaml_parser_t& parser, const fs::path& path) {
        if (!yaml_parser_load(&parser, &doc))
            throw Error("invalid YAML in " + path.string() + " at line " +
                        std::to_string(parser.problem_mark.line + 1));
    }
    ~Document() { yaml_document_delete(&doc); }

    Json read(int id, unsigned depth = 0, bool key = false) {
        auto* node = yaml_document_get_node(&doc, id);
        if (!node || depth > 64 || !seen.insert(id).second)
            throw Error("YAML aliases or excessive nesting are not supported");
        if (node->type == YAML_SCALAR_NODE) {
            auto& scalar = node->data.scalar;
            std::string value(reinterpret_cast<char*>(scalar.value), scalar.length);
            if (key || scalar.style != YAML_PLAIN_SCALAR_STYLE) return value;
            if (value.empty() || value == "~" || value == "null") return nullptr;
            if (value == "true" || value == "false") return value == "true";
            if (value.find_first_not_of("-+0123456789.eE") == value.npos) {
                auto number = Json::parse(value, nullptr, false);
                if (number.is_number()) return number;
            }
            return value;
        }
        if (key) throw Error("expected scalar YAML key");
        if (node->type == YAML_SEQUENCE_NODE) {
            auto result = Json::array();
            auto& items = node->data.sequence.items;
            for (auto* i = items.start; i != items.top; ++i)
                result.push_back(read(*i, depth + 1));
            return result;
        }
        auto result = Json::object();
        auto& pairs = node->data.mapping.pairs;
        for (auto* i = pairs.start; i != pairs.top; ++i) {
            auto name = read(i->key, depth + 1, true).get<std::string>();
            if (name == "<<" || result.contains(name)) throw Error("duplicate or merge key in YAML");
            result[name] = read(i->value, depth + 1);
        }
        return result;
    }
};

// JSON string literals are also YAML double-quoted scalars. Keep names like
// "true", numeric model IDs, keys with '#' and arbitrary API keys as strings.
void emit(std::string& text, const Json& data, const std::string& indent) {
    for (const auto& [name, value] : data.items()) {
        text += indent;
        if (data.is_array()) {
            text += "-";
        } else {
            bool plain = identifier(name) && std::isalpha(static_cast<unsigned char>(name[0])) &&
                         name != "true" && name != "false" && name != "null";
            text += (plain ? name : dump(Json(name))) + ":";
        }
        if (value.is_structured() && !value.empty()) {
            text += "\n";
            emit(text, value, indent + "  ");
        } else {
            text.push_back(' ');
            text += dump(value);
            text.push_back('\n');
        }
        if (text.size() > json_file_limit) throw Error("configuration size limit exceeded");
    }
}
} // namespace

Json load_yaml(const fs::path& path, bool follow_symlink) {
    if (!fs::exists(fs::symlink_status(path))) return Json::object();
    if (follow_symlink && !fs::exists(path)) throw Error("dangling symlink: " + path.string());
    auto input = slurp(path, json_file_limit, follow_symlink);
    yaml_parser_t parser;
    if (!yaml_parser_initialize(&parser)) throw Error("YAML initialization failed");
    std::unique_ptr<yaml_parser_t, decltype(&yaml_parser_delete)> cleanup(&parser, yaml_parser_delete);
    yaml_parser_set_input_string(&parser, reinterpret_cast<const unsigned char*>(input.data()), input.size());
    Document first(parser, path);
    if (!yaml_document_get_root_node(&first.doc)) return Json::object();
    auto result = first.read(1);
    if (!result.is_object()) throw Error("expected YAML mapping in " + path.string());
    Document end(parser, path);
    if (yaml_document_get_root_node(&end.doc)) throw Error("expected a single YAML document");
    return result;
}

void save_yaml(const fs::path& path, const Json& data) {
    std::string text;
    emit(text, data, "");
    atomic_text(path, text, true);
}
} // namespace kilncode
