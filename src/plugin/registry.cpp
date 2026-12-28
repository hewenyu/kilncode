#include "plugin/registry.hpp"
#include <algorithm>
#include <array>

namespace kilncode {
namespace {
constexpr size_t kMaxPluginFiles = 1024;
constexpr size_t kMaxPluginBytes = 64 * 1024 * 1024;

std::vector<std::string> collect_plugin_files(const fs::path& dir) {
    std::error_code ec;
    auto root_st = fs::symlink_status(dir, ec);
    if (ec || fs::is_symlink(root_st) || !fs::is_directory(root_st))
        throw Error("invalid plugin directory: " + dir.string());
    std::vector<std::string> rels;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::none, ec), end;
         !ec && it != end; it.increment(ec)) {
        auto rel = it->path().lexically_relative(dir).generic_string();
        std::error_code st_ec;
        auto st = fs::symlink_status(it->path(), st_ec);
        if (st_ec) throw Error("cannot inspect plugin file: " + rel);
        if (fs::is_symlink(st))
            throw Error("symlink not allowed inside plugin directory: " + rel);
        if (fs::is_directory(st)) continue;
        if (!fs::is_regular_file(st))
            throw Error("non-regular file not allowed inside plugin directory: " + rel);
        rels.push_back(std::move(rel));
        if (rels.size() > kMaxPluginFiles)
            throw Error("plugin directory exceeds file count limit");
    }
    if (ec) throw Error("cannot scan plugin directory: " + ec.message());
    std::sort(rels.begin(), rels.end());
    return rels;
}

void validate_schema_node(const Json& node, const std::string& at) {
    if (!node.is_object()) throw Error("invalid schema object at " + at);
    if (node.contains("type")) {
        const auto& t = node.at("type");
        if (!t.is_string() && !t.is_array()) throw Error("invalid schema type at " + at);
        if (t.is_array()) {
            for (const auto& entry : t)
                if (!entry.is_string()) throw Error("invalid schema type list at " + at);
        }
    }
    if (node.contains("enum") && !node.at("enum").is_array())
        throw Error("invalid schema enum at " + at);
    if (node.contains("required")) {
        if (!node.at("required").is_array()) throw Error("invalid schema required at " + at);
        for (const auto& k : node.at("required"))
            if (!k.is_string()) throw Error("invalid schema required key at " + at);
    }
    for (const char* bound : {"minItems", "maxItems"}) {
        if (!node.contains(bound)) continue;
        const auto& v = node.at(bound);
        if (!v.is_number_integer() || (!v.is_number_unsigned() && v.get<int64_t>() < 0))
            throw Error(std::string("invalid schema ") + bound + " at " + at);
    }
    if (node.contains("properties")) {
        if (!node.at("properties").is_object()) throw Error("invalid schema properties at " + at);
        for (const auto& [k, v] : node.at("properties").items())
            validate_schema_node(v, at + "." + k);
    }
    if (node.contains("items")) validate_schema_node(node.at("items"), at + "[]");
}

int parse_timeout_field(const Json& obj, const char* key, int fallback) {
    if (!obj.contains(key)) return fallback;
    const auto& v = obj.at(key);
    if (!v.is_number_integer()) throw Error("invalid plugin timeout");
    int64_t n = v.get<int64_t>();
    if (n < 1 || n > 86400) throw Error("invalid plugin timeout");
    return static_cast<int>(n);
}
} // namespace

bool reserved_tool(std::string_view name) {
    static constexpr std::array names = {
        "read_file",  "edit_file",       "shell",      "corps_list",  "corps_inspect",
        "corps_send", "blackboard_post", "spawn_unit", "unit_send",   "unit_receive",
        "corps_msg_in"};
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
            {
                std::error_code ec;
                auto fst = fs::symlink_status(file, ec);
                if (ec) continue;
                if (fs::is_symlink(fst))
                    throw Error("plugin.json must not be a symlink: " + file.string());
                if (!fs::is_regular_file(fst))
                    throw Error("plugin.json must be a regular file: " + file.string());
            }
            Plugin plugin;
            auto& m = plugin.manifest;
            m = load_json(file);
            if (!m.is_object()) throw Error("plugin manifest must be a JSON object");
            plugin.local = local;
            plugin.dir = fs::canonical(entry.path());
            if (!m.contains("name") || !m.at("name").is_string())
                throw Error("missing or invalid plugin name");
            if (!m.contains("kind") || !m.at("kind").is_string())
                throw Error("missing or invalid plugin kind");
            auto name = m.at("name").get<std::string>();
            auto kind = m.at("kind").get<std::string>();
            if (m.contains("description") && !m.at("description").is_string())
                throw Error("invalid plugin description for " + name);
            if (m.contains("mode") && !m.at("mode").is_string())
                throw Error("invalid plugin mode for " + name);
            if (m.contains("method") &&
                (!m.at("method").is_string() || m.at("method").get<std::string>().empty()))
                throw Error("invalid plugin method for " + name);
            auto mode = m.value("mode", std::string("oneshot"));
            if (!identifier(name) || reserved_tool(name) || !in_layer.insert(name).second)
                throw Error("reserved, duplicate or invalid plugin name: " + name);
            if (local && merged.contains(name) &&
                (kind == "preset" || merged.at(name).manifest.at("kind") == "preset"))
                throw Error("workspace preset cannot override global preset: " + name);
            (void)collect_plugin_files(plugin.dir);
            if (kind == "preset") {
                if (!m.contains("system_prompt") || !m.at("system_prompt").is_string())
                    throw Error("missing preset system_prompt");
                if (m.contains("allowed_tools")) {
                    if (!m.at("allowed_tools").is_array())
                        throw Error("allowed_tools must be an array for " + name);
                    for (const auto& t : m.at("allowed_tools"))
                        if (!t.is_string())
                            throw Error("allowed_tools entries must be strings for " + name);
                }
                if (m.contains("preferred_reasoning") && !m.at("preferred_reasoning").is_string())
                    throw Error("preferred_reasoning must be a string for " + name);
                if (m.contains("preferred_profile")) {
                    if (!m.at("preferred_profile").is_string())
                        throw Error("preferred_profile must be a string for " + name);
                    const auto& p = cfg_.select("executor", m.at("preferred_profile"));
                    auto pref = m.value("preferred_reasoning", std::string{});
                    const bool model_override =
                        !env("KILNCODE_MODEL").empty() || !env("KILN_MODEL").empty();
                    if (!pref.empty() && (p.reasoning.supported() || !model_override))
                        with_effort(p, pref);
                }
            } else {
                if (kind == "hook") {
                    static const std::set<std::string> points = {"pre_tool", "post_file_edit",
                                                                 "pre_turn", "on_corps_msg"};
                    if (!m.contains("hook_point") || !m.at("hook_point").is_string() ||
                        !points.contains(m.at("hook_point").get<std::string>()))
                        throw Error("invalid hook point for " + name);
                } else if (kind == "tool") {
                    if (!m.contains("input_schema"))
                        m["input_schema"] = {{"type", "object"}, {"properties", Json::object()}};
                    if (!m.at("input_schema").is_object() ||
                        m.at("input_schema").value("type", "") != "object")
                        throw Error("expected object input_schema for " + name);
                    validate_schema_node(m.at("input_schema"), name + ".input_schema");
                } else
                    throw Error("plugin must be tool, hook or preset");
                if (mode != "oneshot" && mode != "daemon")
                    throw Error("invalid plugin mode: " + mode);
                if (!m.contains("exec") || !m.at("exec").is_string() ||
                    m.at("exec").get<std::string>().empty())
                    throw Error("missing executable for " + name);
                auto raw_exe = plugin.dir / m.at("exec").get<std::string>();
                {
                    std::error_code ec;
                    auto est = fs::symlink_status(raw_exe, ec);
                    if (ec || fs::is_symlink(est))
                        throw Error("expected an executable inside " + entry.path().string());
                }
                auto exe = fs::canonical(raw_exe);
                if (!exe.string().starts_with(plugin.dir.string() + "/") ||
                    !fs::is_regular_file(exe) || access(exe.c_str(), X_OK) != 0)
                    throw Error("expected an executable inside " + entry.path().string());
                plugin.executable = exe;
                if (m.contains("harness") && !m.at("harness").is_object())
                    throw Error("invalid plugin harness object for " + name);
                const auto h = m.value("harness", Json::object());
                int top_idle = parse_timeout_field(m, "idle_sec", 60);
                (void)parse_timeout_field(h, "timeout_sec", 60);
                (void)parse_timeout_field(h, "idle_sec", top_idle);
                if (h.contains("mutates_files") && !h.at("mutates_files").is_boolean())
                    throw Error("invalid mutates_files for " + name);
                if (h.contains("default_whitelisted") && !h.at("default_whitelisted").is_boolean())
                    throw Error("invalid default_whitelisted for " + name);
                if (h.contains("lease") && !h.at("lease").is_string())
                    throw Error("invalid plugin lease for " + name);
                auto lease = h.value("lease", std::string{});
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
    const auto& p = it->second;
    std::string acc = std::string(p.local ? "local\n" : "global\n") + p.executable.string() +
                      "\n" + dump(p.manifest) + "\n";
    if (!p.dir.empty()) {
        auto rels = collect_plugin_files(p.dir);
        size_t total_bytes = 0;
        for (const auto& rel : rels) {
            auto content = slurp(p.dir / rel, kMaxPluginBytes - total_bytes, false);
            total_bytes += content.size();
            acc += std::to_string(rel.size()) + ":" + rel + ":" + std::to_string(content.size()) +
                   ":" + sha256(content) + "\n";
        }
    } else if (!p.executable.empty()) {
        acc += sha256(slurp(p.executable, kMaxPluginBytes, false)) + "\n";
    }
    // A local override or changed file inside the plugin directory must not inherit prior approval.
    return sha256(acc);
}

std::string Registry::executable_preview(const std::string& name) const {
    auto it = items_.find(name);
    if (it == items_.end() || it->second.executable.empty()) return {};
    const auto& p = it->second;
    std::string listing;
    if (!p.dir.empty()) {
        try {
            auto rels = collect_plugin_files(p.dir);
            listing = "Files in plugin directory:\n";
            for (const auto& rel : rels) {
                std::error_code ec;
                auto sz = fs::file_size(p.dir / rel, ec);
                listing += "  " + rel + (ec ? "" : " (" + std::to_string(sz) + " B)") + "\n";
            }
            listing = clip(listing, 1200) + "\nEntrypoint:\n";
        } catch (const std::exception& e) {
            listing = std::string("(plugin directory inspection error: ") + e.what() + ")\n";
        }
    }
    try {
        auto text = slurp(p.executable, 65536, false);
        if (text.find('\0') != std::string::npos) return listing + "(binary executable)";
        return clip(listing + text, 4000);
    } catch (const std::exception&) {
        return listing + "(binary or unreadable executable)";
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
        if (!item.daemon->alive()) {
            item.daemon.reset();
            item.daemon_fingerprint.clear();
            continue;
        }
        int idle = item.manifest.value("harness", Json::object())
                       .value("idle_sec", item.manifest.value("idle_sec", 60));
        if (Clock::now() - item.last >= std::chrono::seconds(idle)) {
            item.daemon.reset();
            item.daemon_fingerprint.clear();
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
    const auto current_fp = fingerprint(name);
    if (item.daemon && (!item.daemon->alive() || item.daemon_fingerprint != current_fp)) {
        item.daemon.reset();
        item.daemon_fingerprint.clear();
    }
    if (!item.daemon) {
        item.daemon = std::make_unique<Child>(
            argv, false, unit_channel_, std::vector<std::string>{"PYTHONDONTWRITEBYTECODE=1"});
        item.daemon_fingerprint = current_fp;
    }
    item.busy = true;
    try {
        auto clean = [this](std::string s) { return cfg_.clean(std::move(s)); };
        const size_t max_secret =
            cfg_.secret_values.empty() ? 0 : cfg_.secret_values.front().size();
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
                                              clean, max_secret);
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
        if (!rpc || result.status != "ok") {
            item.daemon.reset();
            item.daemon_fingerprint.clear();
        }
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
        item.daemon_fingerprint.clear();
        throw;
    }
}
}
