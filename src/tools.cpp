#include "tools.hpp"
#include "peers.hpp"
#include "session.hpp"
#include <algorithm>
#include <fcntl.h>
#include <iostream>
#include <sys/file.h>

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
        } else if (field.at("type") == "array") {
            if (!value.is_array()) throw Error("expected an array: " + key);
        } else if (!value.is_number_integer() || value < field.at("minimum") ||
                   value > field.at("maximum")) {
            throw Error("integer out of range: " + key);
        }
    }
}

bool approve(const std::string& name, const Json& args) {
    if (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) return false;
    for (const auto& [key, value] : args.items()) {
        if (key == "path") {
            std::cerr << "  path │ " << printable(dump(value)) << "\n";
            continue;
        }
        std::cerr << "  " << printable(key) << " │ "
                  << printable(value.is_string() ? value.get<std::string>() : dump(value, 2))
                  << "\n";
    }
    std::cerr << "允许本次 " << name << "？[y/N] " << std::flush;
    std::string response;
    char ch;
    while (!interrupted) {
        if (::read(STDIN_FILENO, &ch, 1) != 1) return false;
        if (ch == '\n') break;
        if (response.size() < 8) response.push_back(ch);
    }
    return !interrupted && (response == "y" || response == "Y" || response == "yes");
}
}

Tools::Tools(const Config& config, Mailbox* mailbox, const Session& session)
    : config_(config), files_(config), mailbox_(mailbox) {
    const auto path = string_arg("Relative workspace path");
    tools_ = {
        {schema("list_files", "List one directory (default .).", {{"path", path}}), Read,
         [this](const Json& a) { return Result{files_.list(a)}; }},
        {schema("read_file", "Read text with line numbers. Read before changing existing files.",
                {{"path", path},
                 {"offset", number_arg(1048576, "First line, default 1")},
                 {"limit", number_arg(2000, "Line count, default 200")}},
                {"path"}),
         Read, [this](const Json& a) { return Result{files_.read(a)}; }},
        {schema("search",
                "Find literal text recursively in a directory or one file. Returns path:line.",
                {{"query", string_arg("Case-sensitive text")}, {"path", path}}, {"query"}),
         Read, [this](const Json& a) { return Result{files_.search(a)}; }},
        {schema("write_file", "Create a file and parents or replace a previously read file.",
                {{"path", path}, {"content", string_arg("Full file contents")}},
                {"path", "content"}),
         Write, [this](const Json& a) { return files_.change(a, false); }},
        {schema("edit_file", "Replace one exact, unique substring in a previously read file.",
                {{"path", path},
                 {"old_text", string_arg("Unique text, without line numbers")},
                 {"new_text", string_arg("Replacement text")}},
                {"path", "old_text", "new_text"}),
         Write, [this](const Json& a) { return files_.change(a, true); }},
        {schema("shell",
                "Run a non-interactive /bin/sh command at the workspace root. No persistent shell.",
                {{"command", string_arg("Command or short script")},
                 {"timeout_seconds", number_arg(120, "Default 30 seconds")}},
                {"command"}),
         Shell, shell},
        {schema("list_agents",
                "Inspect peer agents, tasks, progress and availability. Supply a terminal name to "
                "also see its latest swarm assignments, status and files changed.",
                {{"name", string_arg("Exact peer name")}}),
         Peer, [this](const Json& a) { return Result{dump(peers(config_, a.value("name", "")))}; }},
        {schema("send_message",
                "Send one message to a peer by name. For a question to another terminal, set "
                "wait_seconds. Workers exchange notes without auto-replies.",
                {{"to", string_arg("Agent name without @")},
                 {"text", string_arg("Message or question")},
                 {"wait_seconds", number_arg(60, "Ask another terminal and wait up to this long")}},
                {"to", "text"}),
         Peer,
         [this](const Json& a) {
             int wait = config_.worker() ? 0 : a.value("wait_seconds", 0);
             auto result = mailbox_->send(a.at("to"), a.at("text"), wait ? "question" : "note");
             if (wait && result.at("online").get<bool>())
                 result["replies"] = mailbox_->receive(wait, false, result.at("id"));
             return Result{dump(result)};
         }},
        {schema("receive_messages",
                "Read incoming messages or recent replies. Optionally wait briefly for a teammate.",
                {{"wait_seconds", number_arg(30, "Seconds to wait for messages")}}),
         Peer,
         [this](const Json& a) {
             auto wait = a.value("wait_seconds", 0);
             auto rows = mailbox_->receive(wait, config_.worker());
             if (rows.empty() && !wait && !config_.worker()) rows = mailbox_->recent();
             return Result{dump(rows)};
         }},
        {schema("delegate",
                "Dispatch 2-4 concurrent workers sharing this directory and wait for all reports. "
                "Assign distinct relative paths. Empty files means read-only. Workers can message "
                "each other but cannot run commands.",
                {{"tasks", task_schema()}}, {"tasks"}),
         Delegate, [this, &session](const Json& a) {
             return delegate(config_, mailbox_, session.id(), a.at("tasks"));
         }}};
}

bool Tools::enabled(Access access) const {
    switch (access) {
    case Read:
        return true;
    case Write:
        return config_.permission != Permission::ReadOnly;
    case Shell:
        return !config_.worker() && config_.permission != Permission::ReadOnly;
    case Peer:
        return mailbox_ && !config_.answering;
    case Delegate:
        return config_.swarm && config_.save && !config_.worker() && !config_.answering;
    }
    return false;
}

Json Tools::definitions() const {
    auto all = Json::array();
    for (const auto& tool : tools_)
        all.push_back(tool.schema);
    return all;
}

Json Tools::available() const {
    auto names = Json::array();
    for (const auto& tool : tools_) {
        if (enabled(tool.access)) names.push_back(tool.schema.at("name"));
    }
    return names;
}

Result Tools::run(const Json& call) {
    auto name = call.at("name").get<std::string>();
    const auto& args = call.at("arguments");
    try {
        auto it = std::find_if(tools_.begin(), tools_.end(),
                               [&](const Tool& t) { return t.schema.at("name") == name; });
        if (it == tools_.end()) throw Error("unknown tool: " + name);
        validate(it->schema.at("parameters"), args);
        if (!enabled(it->access))
            return {"Operation denied by the current role or permissions.", "denied"};
        {
            Fd console;
            if (config_.worker()) {
                console = Fd(open(config_.board().c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
                if (!console || flock(console.get(), LOCK_EX) < 0)
                    system_error("lock worker console");
                std::cerr << "    @" << config_.name;
            }
            const bool ask = (it->access == Write || it->access == Shell) &&
                             config_.permission == Permission::Ask;
            std::cerr << "  → " << name;
            for (const auto& key : {"path", "query", "command", "to"}) {
                if (!args.contains(key) || ask) continue;
                std::cerr << " " << printable(clip(dump(args.at(key)), 180));
            }
            std::cerr << "\n";
            if (ask && !approve(name, args))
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
