#include "plugin/registry.hpp"
#include <algorithm>
#include <array>

namespace kilncode {
bool reserved_tool(std::string_view name) {
    static constexpr std::array names = {
        "read_file",  "edit_file",       "shell",      "corps_list", "corps_inspect",
        "corps_send", "blackboard_post", "spawn_unit", "unit_send",  "unit_receive"};
    return std::find(names.begin(), names.end(), name) != names.end();
}
void Registry::reload() {
    std::map<std::string, Plugin> merged;
    for (bool local : {false, true}) {
        auto base = local ? cfg_.paths.root / ".kilncode" : cfg_.paths.home;
        if (local) {
            std::error_code ec;
            auto st = fs::symlink_status(base, ec);
            if (!ec && fs::is_symlink(st))
                throw Error("workspace .kilncode directory must not be a symlink");
        }
        auto dir = base / "plugins";
        {
            std::error_code ec;
            auto st = fs::symlink_status(dir, ec);
            if (ec) continue;
            if (local && fs::is_symlink(st))
                throw Error("workspace plugins directory must not be a symlink");
            if (!fs::is_directory(st)) continue;
        }
        std::set<std::string> in_layer;
        for (auto& entry : fs::directory_iterator(dir)) {
            if (entry.is_symlink() || !entry.is_directory() ||
                entry.path().filename().string().starts_with('.'))
                continue;
            auto file = entry.path() / "plugin.json";
            if (!fs::exists(file)) continue;
            Plugin plugin;
            auto& m = plugin.manifest;
            m = load_json(file);
            plugin.local = local;
            auto name = m.value("name", "");
            auto kind = m.value("kind", "");
            auto mode = m.value("mode", "oneshot");
            if (!identifier(name) || reserved_tool(name) || !in_layer.insert(name).second)
                throw Error("reserved, duplicate or invalid plugin name: " + name);
            if (kind == "preset") {
                if (!m.contains("system_prompt") || !m.at("system_prompt").is_string())
                    throw Error("missing preset system_prompt");
                if (m.contains("allowed_tools"))
                    m.at("allowed_tools").get<std::vector<std::string>>();
                if (m.contains("preferred_profile")) {
                    const auto& p = cfg_.select("executor", m.at("preferred_profile"));
                    auto pref = m.value("preferred_reasoning", "");
                    if (!pref.empty() && p.reasoning.supported()) with_effort(p, pref);
                }
            } else {
                if (kind == "hook") {
                    static const std::set<std::string> points = {"pre_tool", "post_file_edit",
                                                                 "pre_turn", "on_corps_msg"};
                    if (!points.contains(m.value("hook_point", "")))
                        throw Error("invalid hook point for " + name);
                } else if (kind == "tool") {
                    if (!m.contains("input_schema"))
                        m["input_schema"] = {{"type", "object"}, {"properties", Json::object()}};
                    if (m.at("input_schema").value("type", "") != "object")
                        throw Error("expected object input_schema for " + name);
                } else
                    throw Error("plugin must be tool, hook or preset");
                if (mode != "oneshot" && mode != "daemon")
                    throw Error("invalid plugin mode: " + mode);
                auto exe = fs::canonical(entry.path() / m.at("exec").get<std::string>());
                if (!exe.string().starts_with(fs::canonical(entry.path()).string() + "/") ||
                    !fs::is_regular_file(exe) || access(exe.c_str(), X_OK) != 0)
                    throw Error("expected an executable inside " + entry.path().string());
                plugin.executable = exe;
                auto h = m.value("harness", Json::object());
                auto timeout = h.value("timeout_sec", 60);
                auto idle = h.value("idle_sec", m.value("idle_sec", 60));
                if (timeout < 1 || timeout > 86400 || idle < 1 || idle > 86400)
                    throw Error("invalid plugin timeout");
                auto lease = h.value("lease", "");
                if (!lease.empty() && lease != "git-write" && lease != "pkg-install" &&
                    lease != "build-test")
                    throw Error("invalid plugin lease for " + name);
            }
            merged.insert_or_assign(name, std::move(plugin));
        }
    }
    items_ = std::move(merged);
}

const Json* Registry::find(const std::string& name, const std::string& kind) const {
    auto it = items_.find(name);
    if (it == items_.end() || it->second.manifest.at("kind") != kind) return nullptr;
    return &it->second.manifest;
}

const Json* Registry::find_any(const std::string& name) const {
    auto it = items_.find(name);
    if (it == items_.end()) return nullptr;
    return &it->second.manifest;
}

bool Registry::global(const std::string& name) const {
    auto it = items_.find(name);
    return it != items_.end() && !it->second.local;
}

std::string Registry::fingerprint(const std::string& name) const {
    auto it = items_.find(name);
    if (it == items_.end()) return {};
    auto& p = it->second;
    // A local override or changed executable must not inherit an earlier approval.
    return sha256(p.executable.string() + "\n" + dump(p.manifest) + "\n" +
                  sha256(slurp(p.executable, 64 * 1024 * 1024)));
}

std::string Registry::executable_preview(const std::string& name) const {
    auto it = items_.find(name);
    if (it == items_.end() || it->second.executable.empty()) return {};
    try {
        auto text = slurp(it->second.executable, 65536, false);
        if (text.find('\0') != std::string::npos) return "(binary executable)";
        return clip(text, 4000);
    } catch (const std::exception&) {
        return "(binary or unreadable executable)";
    }
}

Json Registry::list() const {
    Json result = Json::array();
    for (auto& [name, item] : items_)
        result.push_back({{"name", name},
                          {"kind", item.manifest.at("kind")},
                          {"source", item.local ? "workspace" : "global"},
                          {"mode", item.manifest.value("mode", "oneshot")},
                          {"pid", item.daemon ? item.daemon->pid() : 0}});
    return result;
}
Json Registry::schemas() const {
    Json result = Json::array();
    for (auto& [name, p] : items_) {
        const auto& m = p.manifest;
        if (m.at("kind") == "tool")
            result.push_back({{"name", name},
                              {"description", m.value("description", name)},
                              {"parameters", m.at("input_schema")}});
    }
    return result;
}
std::vector<std::string> Registry::hooks(const std::string& point) const {
    std::vector<std::string> names;
    for (auto& [name, p] : items_)
        if (p.manifest.at("kind") == "hook" && p.manifest.at("hook_point") == point)
            names.push_back(name);
    return names;
}
void Registry::reap() {
    for (auto& [name, item] : items_) {
        if (!item.daemon || item.busy) continue;
        int idle = item.manifest.value("harness", Json::object())
                       .value("idle_sec", item.manifest.value("idle_sec", 60));
        if (Clock::now() - item.last >= std::chrono::seconds(idle)) item.daemon.reset();
    }
}
void Registry::detach_in_child() noexcept {
    for (auto& [name, item] : items_) {
        if (item.daemon) {
            item.daemon->detach_in_fork();
            item.daemon.reset();
        }
    }
}
Result Registry::invoke(const std::string& name, const Json& args, const Pump& pump) {
    auto& item = items_.at(name);
    auto& m = item.manifest;
    const bool rpc = m.value("mode", "oneshot") == "daemon";
    auto timeout = m.value("harness", Json::object()).value("timeout_sec", 60);
    std::vector<std::string> argv{item.executable.string()};
    Json input = args;
    if (rpc)
        input = {{"jsonrpc", "2.0"},
                 {"id", ++serial_},
                 {"method", m.value("method", name)},
                 {"params", args}};
    if (item.daemon && !item.daemon->alive()) item.daemon.reset();
    if (!item.daemon) item.daemon = std::make_unique<Child>(argv, false, unit_channel_);
    item.busy = true;
    try {
        auto clean = [this](std::string s) { return cfg_.clean(std::move(s)); };
        const auto deadline = Clock::now() + std::chrono::seconds(timeout);
        std::string payload = dump(input) + "\n";
        Result result;
        Json out;
        for (int frame = 0;; ++frame) {
            int left = timeout;
            if (rpc) {
                auto rem = std::chrono::duration_cast<std::chrono::seconds>(
                               deadline - Clock::now() + std::chrono::milliseconds(999))
                               .count();
                if (rem <= 0) {
                    result = {"process timed out after " + std::to_string(timeout) + " seconds\n",
                              "error"};
                    break;
                }
                left = static_cast<int>(rem);
            }
            result = item.daemon->communicate(frame == 0 ? payload : std::string{}, rpc, left, pump,
                                              clean);
            if (!rpc || result.status != "ok") break;
            if (result.details.value("stdout_truncated", false))
                throw Error("plugin " + name + " response too large");
            out = Json::parse(result.content, nullptr, false);
            if (out.is_discarded()) throw Error("plugin " + name + " did not return JSON");
            if (out.is_object() && out.value("jsonrpc", "") == "2.0" && !out.contains("id") &&
                out.contains("method")) {
                if (frame >= 1024) throw Error("daemon " + name + " emitted too many notifications");
                continue;
            }
            break;
        }
        item.busy = false;
        item.last = Clock::now();
        if (!rpc || result.status != "ok") item.daemon.reset();
        if (result.status != "ok") return result;
        if (result.details.value("stdout_truncated", false))
            throw Error("plugin " + name + " response too large");
        if (!rpc) {
            out = Json::parse(result.content, nullptr, false);
            if (out.is_discarded()) throw Error("plugin " + name + " did not return JSON");
        } else {
            if (!out.is_object() || out.value("jsonrpc", "") != "2.0" || !out.contains("id") ||
                out.at("id") != serial_)
                throw Error("unexpected daemon response");
            if (out.contains("error")) throw Error("daemon " + name + ": " + dump(out.at("error")));
            if (!out.contains("result")) throw Error("daemon " + name + " missing result");
            out = Json(out.at("result"));
        }
        result.content = dump(out);
        return result;
    } catch (...) {
        item.busy = false;
        item.daemon.reset();
        throw;
    }
}
}
