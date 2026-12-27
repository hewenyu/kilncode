#include "tools.hpp"
#include <algorithm>
#include <iostream>

namespace kiln {
namespace {
Json string_arg(const std::string& description) {
    return {{"type", "string"}, {"description", description}};
}

Json number_arg(int max, const std::string& description) {
    return {{"type", "integer"}, {"minimum", 1}, {"maximum", max}, {"description", description}};
}

Json schema(const std::string& name, const std::string& description, Json fields,
            std::vector<std::string> required = {}) {
    return {{"name", name},
            {"description", description},
            {"parameters",
             {{"type", "object"},
              {"properties", fields},
              {"required", required},
              {"additionalProperties", false}}}};
}

void validate(const Json& spec, const Json& args) {
    if (!args.is_object()) throw Error("tool arguments must be a JSON object");
    for (const auto& key : spec.at("required")) {
        if (!args.contains(key.get<std::string>()))
            throw Error("missing argument: " + key.get<std::string>());
    }
    const auto& fields = spec.at("properties");
    for (const auto& [key, value] : args.items()) {
        if (!fields.contains(key)) throw Error("unexpected argument: " + key);
        const auto& field = fields.at(key);
        if (field.at("type") == "string") {
            if (!value.is_string() ||
                value.get_ref<const std::string&>().find('\0') != std::string::npos)
                throw Error("invalid string: " + key);
        } else if (!value.is_number_integer() || value < field.at("minimum") ||
                   value > field.at("maximum")) {
            throw Error("integer out of range: " + key);
        }
    }
}

bool approve(const std::string& name, const Json& args) {
    if (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) return false;
    for (const auto& [key, value] : args.items()) {
        if (key == "path") continue;
        std::cerr << "  " << printable(key) << " │ "
                  << printable(value.is_string() ? value.get<std::string>() : dump(value)) << "\n";
    }
    std::cerr << "允许本次 " << name << "？[y/N] " << std::flush;
    std::string response;
    if (!std::getline(std::cin, response)) return false;
    return !interrupted && (response == "y" || response == "Y" || response == "yes");
}
}

Tools::Tools(const Config& config) : config_(config), files_(config) {
    const auto path = string_arg("Relative workspace path");
    tools_ = {
        {schema("list_files", "List one directory (default .).", {{"path", path}}), true,
         [this](const Json& a) { return Result{files_.list(a)}; }},
        {schema("read_file", "Read text with line numbers. Read before changing existing files.",
                {{"path", path},
                 {"offset", number_arg(1048576, "First line, default 1")},
                 {"limit", number_arg(2000, "Line count, default 200")}},
                {"path"}),
         true, [this](const Json& a) { return Result{files_.read(a)}; }},
        {schema("search",
                "Find literal text recursively in a directory or one file. Returns path:line.",
                {{"query", string_arg("Case-sensitive text")}, {"path", path}}, {"query"}),
         true, [this](const Json& a) { return Result{files_.search(a)}; }},
        {schema("write_file", "Create a file and parents or replace a previously read file.",
                {{"path", path}, {"content", string_arg("Full file contents")}},
                {"path", "content"}),
         false, [this](const Json& a) { return Result{files_.change(a, false)}; }},
        {schema("edit_file", "Replace one exact, unique substring in a previously read file.",
                {{"path", path},
                 {"old_text", string_arg("Unique text, without line numbers")},
                 {"new_text", string_arg("Replacement text")}},
                {"path", "old_text", "new_text"}),
         false, [this](const Json& a) { return Result{files_.change(a, true)}; }},
        {schema("shell",
                "Run a non-interactive /bin/sh command at the workspace root. No persistent shell.",
                {{"command", string_arg("Command or short script")},
                 {"timeout_seconds", number_arg(120, "Default 30 seconds")}},
                {"command"}),
         false, shell}};
}

Json Tools::definitions() const {
    auto all = Json::array();
    for (const auto& tool : tools_) {
        auto spec = tool.schema;
        spec["read_only"] = tool.read_only;
        all.push_back(std::move(spec));
    }
    return all;
}

Result Tools::run(const Json& call) {
    auto name = call.at("name").get<std::string>();
    const auto& args = call.at("arguments");
    try {
        auto it = std::find_if(tools_.begin(), tools_.end(),
                               [&](const Tool& t) { return t.schema.at("name") == name; });
        if (it == tools_.end()) throw Error("unknown tool: " + name);
        validate(it->schema.at("parameters"), args);
        std::cerr << "  → " << name;
        for (const auto& key : {"path", "query", "command"}) {
            if (args.contains(key)) std::cerr << " " << printable(clip(dump(args.at(key)), 180));
        }
        std::cerr << "\n";
        if (!it->read_only) {
            if (config_.permission == Permission::ReadOnly)
                return {"Read-only mode: operation denied.", "denied"};
            if (config_.permission == Permission::Ask && !approve(name, args))
                return {"Permission denied. Do not retry or bypass this operation.", "denied"};
        }
        if (interrupted) return {"Interrupted before execution", "denied"};
        auto result = it->invoke(args);
        result.content = clip(redact(std::move(result.content), config_.api_key));
        return result;
    } catch (const std::exception& e) {
        return {clip(redact(e.what(), config_.api_key)), "error"};
    }
}
}
