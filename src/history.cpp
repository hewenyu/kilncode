#include "protocol.hpp"
#include "session.hpp"
#include <algorithm>
#include <charconv>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

namespace kiln {
namespace {
std::string summary(std::string_view s, size_t limit = 96) {
    auto text = trim(s);
    for (char& ch : text) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    }
    if (text.size() > limit) {
        text = clip(text, limit);
        text.erase(text.rfind('\n'));
        text += "…";
    }
    return printable(text);
}

void sessions(const Config& config, bool json) {
    auto rows = Json::array();
    for (const auto& recording : recordings(config)) {
        auto events = read_events(recording, false);
        std::string title;
        int turns = 0;
        for (const auto& event : events) {
            if (event.at("type") != "user") continue;
            if (!turns++) title = summary(event.at("text").get<std::string>());
        }
        rows.push_back({{"id", recording.id},
                        {"updated", events.back().at("time")},
                        {"agent", recording.agent},
                        {"role", recording.role},
                        {"parent", events.front().value("parent", "")},
                        {"turns", turns},
                        {"title", title}});
        if (!json)
            std::cout << recording.id << "  " << recording.role << " " << recording.agent << "  "
                      << turns << " 轮  " << title << "\n";
    }
    if (json)
        std::cout << dump(rows, 2) << "\n";
    else if (rows.empty())
        std::cout << "当前目录还没有会话。\n";
}

std::string command_group(const std::string& command) {
    std::istringstream words(command);
    std::string program, arg;
    words >> program;
    while (program.find('=') != std::string::npos && words >> arg)
        program = arg;
    program = fs::path(program).filename();
    words >> arg;
    if (program == "git" || program == "npm" || program == "cargo" || program == "go" ||
        program == "docker" || program == "cmake") {
        if (!arg.empty()) return program + " " + arg;
    }
    if (program.starts_with("python") || program == "node" || program == "bash" ||
        program == "sh" || program == "ruby" || program == "perl") {
        if (command.find("<<") != command.npos) return program + " <<";
        if (arg == "-c" || arg == "-e" || arg == "-m") return program + " " + arg;
        if (!arg.empty() && arg[0] != '-') return program + " " + arg;
    }
    return program;
}

using Counts = std::map<std::string, Json>;
Json& count(Counts& table, const std::string& name, const std::string& status) {
    auto& row = table[name];
    if (row.is_null())
        row = {{"name", name}, {"count", 0},  {"ok", 0},
               {"error", 0},   {"denied", 0}, {"unknown", 0}};
    row["count"] = row.at("count").get<int>() + 1;
    row[status] = row.value(status, 0) + 1;
    return row;
}

Json ranked(const Counts& table) {
    auto rows = Json::array();
    for (const auto& [key, row] : table)
        rows.push_back(row);
    std::stable_sort(rows.begin(), rows.end(),
                     [](const Json& a, const Json& b) { return a.at("count") > b.at("count"); });
    return rows;
}

void usage_report(const Config& config, bool json, bool scripts, const std::string& filter) {
    Counts tools, commands;
    auto all = recordings(config);
    long long input = 0, output = 0;
    for (const auto& recording : all) {
        std::map<std::string, Json> pending;
        std::string prompt;
        size_t step = 0;
        for (const auto& event : read_events(recording, false)) {
            if (event.at("type") == "request") ++step;
            if (event.at("type") == "user") prompt = event.at("text").get<std::string>();
            if (event.at("type") == "assistant") {
                const auto& usage = event.at("usage");
                input += usage.value("input_tokens", 0LL);
                output += usage.value("output_tokens", 0LL);
                for (const auto& call : event.at("calls")) {
                    const auto& args = call.at("arguments");
                    if (!args.is_object()) continue;
                    auto id = call.at("id").get<std::string>();
                    if (call.at("name") == "shell" && args.contains("command") &&
                        args.at("command").is_string())
                        pending[id] = {{"code", args.at("command")}, {"path", ""}};
                    if (scripts && call.at("name") == "write_file" && args.contains("path") &&
                        args.at("path").is_string() && args.contains("content") &&
                        args.at("content").is_string()) {
                        auto path = args.at("path").get<std::string>();
                        static const std::set<std::string> extensions{
                            ".py", ".sh", ".bash", ".js",  ".mjs", ".ts",
                            ".rb", ".pl", ".lua",  ".awk", ".ps1"};
                        if (extensions.contains(fs::path(path).extension()) ||
                            args.at("content").get_ref<const std::string&>().starts_with("#!"))
                            pending[id] = {{"code", args.at("content")}, {"path", path}};
                    }
                }
            }
            if (event.at("type") != "tool") continue;
            auto status = event.at("status").get<std::string>();
            count(tools, event.at("name").get<std::string>(), status);
            auto id = event.at("call_id").get<std::string>();
            if (auto it = pending.find(id); it != pending.end()) {
                auto code = it->second.at("code").get<std::string>();
                auto path = it->second.at("path").get<std::string>();
                if (scripts) {
                    if (filter.empty() || code.find(filter) != code.npos ||
                        prompt.find(filter) != prompt.npos || path.find(filter) != path.npos ||
                        recording.id == filter) {
                        Json row{{"session", recording.id},
                                 {"step", step},
                                 {"call_id", id},
                                 {"prompt", prompt},
                                 {"time", event.at("time")},
                                 {"status", status},
                                 {"tool", event.at("name")},
                                 {"path", path},
                                 {"code", code}};
                        if (json)
                            std::cout << dump(row) << "\n";
                        else
                            std::cout << recording.id << "  #" << step << "  " << status << "  "
                                      << printable(path) << "\n"
                                      << printable(prompt) << "\n"
                                      << printable(code) << "\n\n";
                    }
                    pending.erase(it);
                    continue;
                }
                auto& row = count(commands, command_group(code), status);
                if (!row.contains("example")) {
                    row["example"] = code;
                    row["session"] = recording.id;
                    row["call_id"] = id;
                    row["prompt"] = prompt;
                }
                pending.erase(it);
            }
        }
    }
    if (scripts) return;
    Json data{{"sessions", all.size()},
              {"input_tokens", input},
              {"output_tokens", output},
              {"tools", ranked(tools)},
              {"commands", ranked(commands)}};
    if (json) {
        std::cout << dump(data, 2) << "\n";
        return;
    }
    std::cout << all.size() << " 个会话  ·  输入 " << input << " / 输出 " << output << " tokens\n";
    for (const auto& section : {"tools", "commands"}) {
        if (data.at(section).empty()) continue;
        std::cout << (std::string_view(section) == "tools" ? "\n工具" : "\n常用命令与脚本")
                  << "    总计 / 成功 / 错误 / 拒绝 / 未知\n";
        for (const auto& row : data.at(section)) {
            std::cout << "  " << printable(row.at("name").get<std::string>()) << "    "
                      << row.at("count") << " / " << row.at("ok") << " / " << row.at("error")
                      << " / " << row.at("denied") << " / " << row.at("unknown") << "\n";
            if (row.contains("example")) {
                std::cout << "    " << summary(row.at("example").get<std::string>(), 160) << "\n"
                          << "    ↳ " << row.at("session").get<std::string>() << "  "
                          << summary(row.at("prompt").get<std::string>()) << "\n";
            }
        }
    }
}
}

void show(const Events& events, bool json) {
    size_t step = 0;
    for (const auto& event : events) {
        if (json) {
            std::cout << dump(event) << "\n";
            continue;
        }
        auto type = event.at("type").get<std::string>();
        if (type == "session") {
            std::cout << "会话 " << event.at("id").get<std::string>() << "\n";
        } else if (type == "request") {
            std::cout << "  #" << ++step << "  " << event.at("protocol").get<std::string>() << "  "
                      << printable(event.at("model").get<std::string>()) << "\n";
        } else if (type == "user" || type == "assistant") {
            std::cout << (type == "user" ? "\n你" : "\nKilnCode") << " · "
                      << event.at("time").get<std::string>() << "\n"
                      << printable(trim(event.at("text").get<std::string>())) << "\n";
            if (type == "assistant") {
                for (const auto& call : event.at("calls")) {
                    std::cout << "  → " << printable(call.at("name").get<std::string>()) << " "
                              << printable(dump(call.at("arguments"))) << "\n";
                }
            }
        } else if (type == "tool") {
            std::cout << "  ← " << printable(event.at("name").get<std::string>()) << " ["
                      << event.at("status").get<std::string>() << "]\n"
                      << printable(event.at("content").get<std::string>()) << "\n";
        } else if (type == "error") {
            std::cout << "错误  " << printable(event.at("message").get<std::string>()) << "\n";
        }
    }
}

void context(const Events& events, std::string_view step) {
    size_t wanted = 0, count = 0, selected = 0;
    if (!step.empty()) {
        auto end = step.data() + step.size();
        auto [pos, error] = std::from_chars(step.data(), end, wanted);
        if (error != std::errc{} || pos != end || !wanted)
            throw std::invalid_argument("step must be a positive integer");
    }
    for (size_t i = 1; i < events.size(); ++i) {
        if (events[i].at("type") != "request") continue;
        ++count;
        if (!wanted || count == wanted) selected = i;
    }
    if (!selected) throw Error("no such model request; recorded steps: " + std::to_string(count));
    std::cout << dump(request_body(events, selected), 2) << "\n";
}

void inspect(const Config& config, const std::string& command, const std::string& id, bool json,
             std::string_view step) {
    if (command == "sessions") return sessions(config, json);
    if (command == "stats" || command == "scripts")
        return usage_report(config, json, command == "scripts", id);
    auto events = read_events(find_session(config, id));
    if (command == "show")
        show(events, json);
    else
        context(events, step);
}
}
