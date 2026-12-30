#include "assets.hpp"
#include "core/types.hpp"
#include "core/model_context.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace kilncode {
namespace {
int bounded(const Json& config, const char* field, int fallback, int min, int max) {
    if (!config.is_object()) throw Error(std::string(field) + " parent must be an object");
    if (!config.contains(field)) return fallback;
    const auto& entry = config.at(field);
    if (!entry.is_number_integer() || entry < min || entry > max)
        throw Error(std::string(field) + " out of range " + std::to_string(min) + ".." +
                    std::to_string(max));
    return entry.get<int>();
}

bool is_trusted_workspace(const Json& global_cfg, const fs::path& root) {
    if (!global_cfg.contains("trusted_workspaces") || !global_cfg["trusted_workspaces"].is_array())
        return false;
    std::error_code ec;
    auto canonical_root = fs::canonical(root, ec);
    if (ec) canonical_root = root.lexically_normal();
    for (const auto& entry : global_cfg["trusted_workspaces"]) {
        if (!entry.is_string()) continue;
        fs::path candidate(entry.get<std::string>());
        if (!candidate.is_absolute()) continue;
        std::error_code eec;
        auto canonical_entry = fs::canonical(candidate, eec);
        if (!eec && canonical_entry == canonical_root) return true;
    }
    return false;
}

void validate_untrusted_workspace_layer(const Json& data, const Json& layer,
                                        const std::string& global_auditor) {
    if (layer.contains("trusted_workspaces"))
        throw Error("workspace config cannot modify trusted_workspaces");
    if (layer.contains("roles")) {
        if (!layer["roles"].is_object()) throw Error("roles must be an object");
        const auto& roles = layer["roles"];
        if (roles.contains("auditor"))
            throw Error("workspace config cannot override auditor configuration");
        for (const char* role : {"commander", "executor"}) {
            if (!roles.contains(role)) continue;
            const auto& r = roles.at(role);
            if (!r.is_object())
                throw Error("workspace config role " + std::string(role) + " must be an object");
            std::set<std::string> allowed;
            if (data.contains("roles") && data.at("roles").is_object() &&
                data.at("roles").contains(role) && data.at("roles").at(role).is_object() &&
                data.at("roles").at(role).contains("candidates") &&
                data.at("roles").at(role).at("candidates").is_array()) {
                for (const auto& c : data.at("roles").at(role).at("candidates"))
                    if (c.is_string()) allowed.insert(c.get<std::string>());
            }
            // First-run setups may intentionally share one profile with the
            // auditor. A project can keep that role's own global default.
            auto permitted = [&](const std::string& id) {
                return allowed.contains(id) && (id != global_auditor ||
                       data.at("roles").at(role).value("default", "") == id);
            };
            if (r.contains("candidates")) {
                if (!r.at("candidates").is_array())
                    throw Error("candidates must be an array");
                for (const auto& c : r.at("candidates")) {
                    if (!c.is_string())
                        throw Error("unknown profile in " + std::string(role) + " candidates");
                    const auto id = c.get<std::string>();
                    if (!permitted(id))
                        throw Error("workspace config cannot steer " + std::string(role) +
                                    " to non-global or auditor profile: " + id);
                }
            }
            if (r.contains("default")) {
                if (!r.at("default").is_string())
                    throw Error("roles." + std::string(role) + ".default must be a string");
                const auto id = r.at("default").get<std::string>();
                if (!permitted(id))
                    throw Error("workspace config cannot steer " + std::string(role) +
                                " to non-global or auditor profile: " + id);
            }
            if (r.contains("default_reasoning") && !r.at("default_reasoning").is_null() &&
                !r.at("default_reasoning").is_string())
                throw Error("roles." + std::string(role) + ".default_reasoning must be a string");
        }
    }
    if (!layer.contains("profiles")) return;
    if (!layer["profiles"].is_object()) throw Error("profiles must be an object");
    for (const auto& [id, p] : layer["profiles"].items()) {
        if (p.is_null())
            throw Error("workspace config cannot delete profiles; configure ~/.kilncode/config.yaml");
        if (!p.is_object()) throw Error("profile " + id + " must be an object");
        // Preserve specific validation errors for inline secrets and unsupported auth kinds.
        if (p.contains("api_key") || p.contains("access_token") || p.contains("token"))
            throw Error("invalid profile " + id +
                        "; use api_key_env or auth.api_key_envs instead of inline secrets");
        if (p.contains("auth") && p["auth"].is_object()) {
            const auto& auth = p["auth"];
            if (auth.contains("api_key") || auth.contains("access_token") || auth.contains("token"))
                throw Error(id + ": inline secrets are forbidden in auth; use env var names");
            if (auth.contains("kind") && auth["kind"].is_string() &&
                !has_auth_provider(auth["kind"].get<std::string>()))
                throw Error("unsupported auth kind: " + auth["kind"].get<std::string>() +
                            " for profile " + id);
        }
        if (!data["profiles"].contains(id))
            throw Error("workspace config cannot add profiles; configure ~/.kilncode/config.yaml");
        if (id == global_auditor)
            throw Error("workspace config cannot override auditor profile");
        for (const auto& [field, val] : p.items()) {
            (void)val;
            if (field != "context_limit" && field != "compact_ratio")
                throw Error("workspace config can only override context_limit or compact_ratio "
                            "for existing profiles; configure ~/.kilncode/config.yaml");
        }
    }
}

void merge_config(Json& data, const Json& layer, bool untrusted_local,
                  const std::string& global_auditor,
                  std::set<std::string>* pinned_roles = nullptr) {
    if (!layer.is_object()) throw Error("configuration must be a mapping");
    if (pinned_roles && layer.contains("providers"))
        throw Error("providers must be configured in ~/.kilncode/config.yaml");
    for (const char* section : {"profiles", "roles", "corps_defaults", "swarm", "retry"}) {
        if (layer.contains(section) && !layer[section].is_object())
            throw Error(std::string(section) + " must be an object");
    }
    if (untrusted_local) validate_untrusted_workspace_layer(data, layer, global_auditor);
    if (pinned_roles && layer.contains("roles")) {
        const auto& roles = layer.at("roles");
        for (const auto* role : {"commander", "executor"})
            if (roles.contains(role) && roles.at(role).contains("candidates"))
                pinned_roles->insert(role);
    }
    if (layer.contains("profiles") && layer["profiles"].is_object()) {
        for (const auto& [id, p] : layer["profiles"].items()) {
            if (!data["profiles"].contains(id)) continue;
            if (p.is_null()) continue; // RFC 7396 deletion in trusted/global layer.
            if (!p.is_object()) throw Error("profile " + id + " must be an object");
            auto& base = data["profiles"][id];
            if (p.contains("model") && !p.at("model").is_null() && !p.at("model").is_string())
                throw Error(id + ": model must be a string");
            if (p.contains("protocol") && !p.at("protocol").is_null() &&
                !p.at("protocol").is_string())
                throw Error(id + ": protocol must be a string");
            bool model_changed =
                p.contains("model") && p.at("model").is_string() &&
                base.value("model", std::string{}) != p.at("model").get<std::string>();
            bool proto_changed =
                p.contains("protocol") && p.at("protocol").is_string() &&
                base.value("protocol", std::string{}) != p.at("protocol").get<std::string>();
            if (p.contains("reasoning") || model_changed || proto_changed) base.erase("reasoning");
        }
    }
    data.merge_patch(layer);
}
} // namespace

Settings::Settings(Paths p, std::string cli_permission, bool global_only)
    : paths(std::move(p)), data(Json::parse(assets::defaults)) {
    const fs::path global_cfg_path = paths.home / "config.yaml";
    const fs::path local_cfg_path = paths.root / ".kilncode/config.yaml";
    auto layer = load_yaml(global_cfg_path, !global_only);
    expand_providers(layer);
    merge_config(data, layer, false, {});
    if (!data.contains("corps_defaults") || !data.at("corps_defaults").is_object())
        throw Error("corps_defaults must be an object");
    if (!data.contains("roles") || !data.at("roles").is_object())
        throw Error("roles must be an object");
    auto& roles = data.at("roles");
    if (data["profiles"].is_object() && !data["profiles"].empty()) {
        for (auto role : {"commander", "executor"}) {
            if (!roles.contains(role) || !roles.at(role).is_object() ||
                !roles.at(role).contains("default") || !roles.at(role).at("default").is_string())
                throw Error("roles." + std::string(role) + ".default must be a string");
            if (!roles[role].contains("candidates")) {
                auto& ids = roles[role]["candidates"] = Json::array();
                for (const auto& [id, def] : data.at("profiles").items()) ids.push_back(id);
            }
        }
        follow_commander_ = !roles.contains("auditor");
        if (follow_commander_) roles["auditor"] = {{"profile", roles["commander"]["default"]}};
    }
    const auto global_defaults = data.at("corps_defaults");
    if (global_defaults.contains("permission_mode") &&
        !global_defaults.at("permission_mode").is_string())
        throw Error("permission_mode must be a string");
    const bool global_auto = global_defaults.value("permission_mode", "full") == "auto";
    const bool effective_auto = global_auto || cli_permission == "auto";
    std::string global_auditor;
    if (roles.contains("auditor")) {
        const auto& audit = roles.at("auditor");
        if (!audit.is_object() || !audit.contains("profile") || !audit.at("profile").is_string())
            throw Error("roles.auditor.profile must be a string");
        global_auditor = audit.at("profile").get<std::string>();
    }
    if (!global_only) {
        std::error_code eq_ec;
        if (!fs::equivalent(local_cfg_path, global_cfg_path, eq_ec) || eq_ec) {
            const bool trusted = is_trusted_workspace(data, paths.root);
            auto workspace = load_yaml(local_cfg_path);
            if (workspace.contains("profiles") && workspace["profiles"].is_object()) {
                for (const auto& [id, patch] : workspace["profiles"].items()) {
                    if (!key_sources_.contains(id)) continue;
                    for (const auto* field : {"base_url", "provider", "endpoint_path", "auth",
                                              "api_key_env", "append_v1", "protocol"})
                        if (patch.contains(field))
                            throw Error(std::string("workspace cannot change ") + field +
                                        " for a locally saved credential");
                }
            }
            // Restricting the list of choices does not select an approval model.
            // Routing or editing a profile from the project must not steer implicit reviews.
            if (workspace.contains("profiles") && !workspace.at("profiles").empty()) follow_commander_ = false;
            if (workspace.contains("roles")) {
                const auto& layer_roles = workspace.at("roles");
                if (layer_roles.contains("auditor")) follow_commander_ = false;
                if (layer_roles.contains("commander")) {
                    const auto& lead = layer_roles.at("commander");
                    if (lead.contains("default") || lead.contains("default_reasoning")) follow_commander_ = false;
                }
            }
            merge_config(data, workspace, !trusted, global_auditor, &project_candidates_);
        }
    }
    if (!data.contains("corps_defaults") || !data.at("corps_defaults").is_object())
        throw Error("corps_defaults must be an object");
    if (effective_auto) {
        if (data["corps_defaults"].contains("permission_mode") &&
            !data["corps_defaults"]["permission_mode"].is_string())
            throw Error("permission_mode must be a string");
        if (data["corps_defaults"].value("permission_mode", "full") != "auto")
            data["corps_defaults"]["permission_mode"] = "auto";
        if (global_defaults.contains("whitelist"))
            data["corps_defaults"]["whitelist"] = global_defaults.at("whitelist");
    }
    if (!data.contains("profiles") || !data.at("profiles").is_object())
        throw Error("profiles must be an object");
    load_profiles(data.at("profiles"));
    load_roles_and_policy();
}

void Settings::load_profiles(const Json& defs) {
    for (const auto& [name, d] : defs.items()) {
        if (!identifier(name) || !d.is_object()) throw Error("invalid profile name or definition");
        ModelProfile m;
        m.name = name;
        auto proto = d.contains("protocol") && d.at("protocol").is_string()
                         ? d.at("protocol").get<std::string>()
                         : std::string{};
        if (proto == "anthropic_messages")
            m.protocol = ProtocolKind::AnthropicMessages;
        else if (proto != "openai_responses")
            throw Error("invalid protocol for profile " + name);
        m.model = d.contains("model") && d.at("model").is_string()
                      ? d.at("model").get<std::string>()
                      : std::string{};
        m.base_url = d.contains("base_url") && d.at("base_url").is_string()
                         ? d.at("base_url").get<std::string>()
                         : std::string{};
        // A provider groups existing routes. Never infer its label from a private URL.
        if (d.contains("provider") && !d.at("provider").is_string())
            throw Error(name + ": provider must be a string");
        m.provider = d.value("provider", name);
        if (!identifier(m.provider)) throw Error(name + ": invalid provider ID");
        m.auth = AuthSpec::parse(name, d);
        bool needs_base_url = (m.auth.kind != "sprite_connector");
        if (m.model.empty() || (needs_base_url && m.base_url.empty()))
            throw Error("invalid profile " + name + "; use model, base_url and api_key_env");
        if (m.auth.kind == "sprite_connector" && m.base_url.empty() && m.auth.gateway_url.empty() &&
            m.auth.provider.empty() && !m.auth.discover)
            throw Error("invalid sprite_connector profile " + name +
                        "; specify base_url, gateway_url, or provider");
        auto fallback = custom_providers.contains(m.provider) ? 128000u : 200000u;
        if (!d.contains("context_limit")) {
            if (auto hint = public_context(m.model); hint.limit) fallback = hint.limit;
        }
        m.context_limit = bounded(d, "context_limit", fallback, 64, 16000000);
        if (d.contains("max_output_tokens") && !d.at("max_output_tokens").is_null()) {
            auto max_out = d.at("max_output_tokens");
            if (!max_out.is_number_integer() || max_out < 1 || max_out > 100000000)
                throw Error(name + ": invalid max_output_tokens");
            m.max_output_tokens = max_out.get<int64_t>();
        }
        if (d.contains("compact_ratio") && !d.at("compact_ratio").is_number())
            throw Error("compact_ratio must be a number");
        m.compact_ratio = d.value("compact_ratio", 0.80);
        if (!std::isfinite(m.compact_ratio) || m.compact_ratio <= 0 || m.compact_ratio > 1)
            throw Error("compact_ratio must be in (0,1]");
        m.reasoning = ReasoningSchema::parse(
            name, d.contains("reasoning") ? d.at("reasoning") : Json::object());
        m.reasoning_level = m.reasoning.resolve_on_switch(std::nullopt);
        if (d.contains("extra") && !d.at("extra").is_object())
            throw Error("profile.extra must be an object");
        m.extra = d.contains("extra") ? d.at("extra") : Json::object();
        // Extras can tune providers, but may not replace a role's compiled context or tool
        // boundary.
        auto options = [&](const Json& patch) {
            for (auto key : {"tools", "tool_choice", "instructions", "system", "messages", "input",
                             "model", "stream", "store", "prompt", "previous_response_id",
                             "conversation", "background"})
                if (patch.contains(key)) throw Error(name + ": reserved profile option " + key);
        };
        options(m.extra);
        for (auto& level : m.reasoning.levels)
            options(level.wire);
        for (const auto& var : m.auth.env_vars()) {
            if (secrets.contains(var)) continue; // Startup already removed these from environ.
            const char* raw = std::getenv(var.c_str());
            if (raw && !*raw) explicitly_cleared.insert(var);
            secrets[var] = raw ? std::string(raw) : std::string{};
        }
        profiles.emplace(name, std::move(m));
    }
    rebuild_secret_values();
}

void Settings::load_roles() {
    for (auto role : {"commander", "executor"}) {
        if (!data.at("roles").contains(role) || !data.at("roles").at(role).is_object())
            throw Error("roles." + std::string(role) + " must be an object");
        const auto& cfg = data.at("roles").at(role);
        if (!cfg.contains("candidates") || !cfg.at("candidates").is_array())
            throw Error("candidates must be an array");
        for (const auto& item : cfg.at("candidates"))
            if (!item.is_string() || !profiles.contains(item.get<std::string>()))
                throw Error("unknown profile in " + std::string(role) + " candidates");
        if (!cfg.contains("default") || !cfg.at("default").is_string())
            throw Error("roles." + std::string(role) + ".default must be a string");
        std::string level;
        if (cfg.contains("default_reasoning") && !cfg.at("default_reasoning").is_null()) {
            if (!cfg.at("default_reasoning").is_string())
                throw Error("default_reasoning must be a string for " + std::string(role));
            level = cfg.at("default_reasoning").get<std::string>();
            if (level.empty()) throw Error("empty default_reasoning for " + std::string(role));
        }
        assign(role, cfg.at("default").get<std::string>(), level);
    }
    if (!data.at("roles").contains("auditor") || !data.at("roles").at("auditor").is_object())
        throw Error("roles.auditor must be an object");
    auto& audit = data.at("roles").at("auditor");
    if (!audit.contains("profile") || !audit.at("profile").is_string())
        throw Error("roles.auditor.profile must be a string");
    auditor = audit.at("profile").get<std::string>();
    if (!profiles.contains(auditor)) throw Error("unknown auditor profile");
    if (audit.contains("reasoning") && !audit.at("reasoning").is_null()) {
        if (!audit.at("reasoning").is_string()) throw Error("auditor reasoning must be a string");
        auditor_effort = audit.at("reasoning").get<std::string>();
        if (auditor_effort.empty()) throw Error("empty reasoning for auditor");
    }
    active("auditor");
}

void Settings::load_roles_and_policy() {
    if (!data.contains("roles") || !data.at("roles").is_object())
        throw Error("roles must be an object");
    if (!profiles.empty()) {
        load_roles();
    } else if (!data.at("roles").empty()) {
        throw Error("roles require configured profiles");
    }
    auto& opt = data.at("corps_defaults");
    if (!opt.contains("permission_mode") || !opt.at("permission_mode").is_string())
        throw Error("permission_mode must be a string");
    set_permission(opt.at("permission_mode").get<std::string>());
    if (!opt.contains("whitelist") || !opt.at("whitelist").is_object())
        throw Error("invalid whitelist");
    for (auto key : {"allowed_tools", "allowed_paths", "shell_prefixes"}) {
        if (!opt.at("whitelist").contains(key) || !opt.at("whitelist").at(key).is_array())
            throw Error("invalid whitelist");
        const auto& entries = opt.at("whitelist").at(key);
        for (const auto& s : entries)
            if (!s.is_string() || s == "") throw Error("invalid whitelist entry");
    }
    if (!data.contains("swarm") || !data.at("swarm").is_object())
        throw Error("swarm must be an object");
    auto& swarm = data.at("swarm");
    bounded(swarm, "max_depth", 2, 2, 2);
    slots = bounded(swarm, "max_concurrent_units", 4, 1, 32);
    unit_turns = bounded(swarm, "default_max_turns", 25, 1, 200);
    timeout = bounded(swarm, "default_timeout_sec", 300, 1, 86400);
    if (!data.contains("retry") || !data.at("retry").is_object())
        throw Error("retry must be an object");
    auto& retry = data.at("retry");
    attempts = bounded(retry, "max_attempts", 5, 5, 5);
    base_delay = bounded(retry, "base_delay_ms", 1000, 0, 60000);
    max_delay = bounded(retry, "max_delay_ms", 16000, 0, 120000);
}

const ModelProfile& Settings::select(const std::string& role, const std::string& name) const {
    if (role != "commander" && role != "executor")
        throw Error("role must be commander or executor");
    if (profiles.empty()) throw Error("请先使用 /provider 配置提供商");
    const auto& choices = data.at("roles").at(role).at("candidates");
    if (std::find(choices.begin(), choices.end(), name) == choices.end())
        throw Error("profile is outside the " + role + " candidate list: " + name);
    return profiles.at(name);
}

void Settings::set_permission(const std::string& name) {
    if (name == "full")
        permission = PermissionMode::Full;
    else if (name == "auto")
        permission = PermissionMode::Auto;
    else
        throw Error("permission mode must be full or auto");
    if (data.is_object() && data.contains("corps_defaults") && data.at("corps_defaults").is_object())
        data["corps_defaults"]["permission_mode"] = name;
}

TransportOptions Settings::wire(const ModelProfile& p, const Pump& pump) const {
    TransportOptions io;
    io.protocol = p.protocol;
    io.pump = pump;
    AuthContext ctx{p.name, p.base_url, p.protocol, secrets, explicitly_cleared, secret_values, pump};
    resolve_auth(p.auth, ctx, io);
    return io;
}

void Settings::rebuild_secret_values() {
    // Sort unique secret values longest-first so overlapping prefixes never leak suffixes.
    std::set<std::string> unique_secrets;
    // A later provider response could still quote a key that was replaced in this session.
    unique_secrets.insert(secret_values.begin(), secret_values.end());
    auto add = [&](std::string s) {
        if (s.size() >= 4) unique_secrets.insert(std::move(s));
    };
    auto lower_percent = [](std::string s) {
        for (size_t i = 0; i + 2 < s.size(); ++i) {
            if (s[i] == '%') {
                s[i + 1] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i + 1])));
                s[i + 2] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i + 2])));
                i += 2;
            }
        }
        return s;
    };
    auto collect = [&](const std::string& val) {
        if (val.size() < 4) return;
        add(val);
        auto encoded = url_encode(val);
        add(lower_percent(encoded));
        add(std::move(encoded));
        auto dumped = dump(Json(val));
        if (dumped.size() >= 2 && dumped.front() == '"' && dumped.back() == '"') {
            auto inner = dumped.substr(1, dumped.size() - 2);
            if (inner.find('/') != std::string::npos) {
                std::string slash_escaped;
                slash_escaped.reserve(inner.size() + 8);
                for (char c : inner) {
                    if (c == '/')
                        slash_escaped += "\\/";
                    else
                        slash_escaped.push_back(c);
                }
                add(std::move(slash_escaped));
            }
            add(std::move(inner));
        }
    };
    for (const auto& entry : secrets) collect(entry.second);
    secret_values.assign(unique_secrets.begin(), unique_secrets.end());
    std::sort(secret_values.begin(), secret_values.end(),
              [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
}

std::string Settings::clean(std::string text) const {
    for (const auto& value : secret_values)
        text = redact(std::move(text), value);
    return text;
}

void Settings::scrub(Json& value) const {
    if (value.is_string()) {
        value = clean(value.get<std::string>());
    } else if (value.is_array()) {
        for (auto& item : value)
            scrub(item);
    } else if (value.is_object()) {
        bool key_dirty = false;
        for (const auto& [k, v] : value.items()) {
            if (clean(k) != k) {
                key_dirty = true;
                break;
            }
        }
        if (key_dirty) {
            Json rebuilt = Json::object();
            for (auto& [k, v] : value.items()) {
                scrub(v);
                rebuilt[clean(k)] = std::move(v);
            }
            value = std::move(rebuilt);
        } else {
            for (auto& [k, v] : value.items())
                scrub(v);
        }
    }
}
} // namespace kilncode
