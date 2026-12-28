#include "assets.hpp"
#include "core/types.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace kilncode {
namespace {
int bounded(const Json& config, const char* field, int fallback, int min, int max) {
    auto entry = config.value(field, Json(fallback));
    if (!entry.is_number_integer() || entry < min || entry > max)
        throw Error(std::string(field) + " out of range " + std::to_string(min) + ".." +
                    std::to_string(max));
    return entry.get<int>();
}

std::string env_alias(const char* primary, const char* alias, std::string fallback) {
    if (auto p = std::getenv(primary); p && *p) return p;
    if (alias) {
        if (auto p = std::getenv(alias); p && *p) return p;
    }
    return fallback;
}

Json defaults() {
    auto cfg = Json::parse(assets::defaults);
    for (auto& [name, m] : cfg.at("profiles").items()) {
        auto model = env_alias("KILNCODE_MODEL", "KILN_MODEL", m.at("model"));
        if (m.at("model") != model) m.erase("reasoning");
        m["model"] = model;
        m["base_url"] = env_alias("KILNCODE_BASE_URL", "KILN_BASE_URL", m.at("base_url"));
    }
    auto origin = env_alias("KILNCODE_PROTOCOL", "KILN_PROTOCOL", "responses");
    if (origin != "responses" && origin != "anthropic" && origin != "openai_responses" &&
        origin != "anthropic_messages")
        throw Error("invalid KILNCODE_PROTOCOL");
    if (origin.starts_with("anthropic")) {
        for (auto role : {"commander", "executor"})
            cfg["roles"][role]["default"] = "flash-messages";
        if (cfg["profiles"].contains("audit"))
            cfg["profiles"]["audit"]["protocol"] = "anthropic_messages";
    }
    return cfg;
}

bool is_trusted_workspace(const Json& global_cfg, const fs::path& root) {
    if (!global_cfg.contains("trusted_workspaces") || !global_cfg["trusted_workspaces"].is_array())
        return false;
    std::error_code ec;
    auto canonical_root = fs::canonical(root, ec);
    if (ec) canonical_root = root.lexically_normal();
    for (const auto& entry : global_cfg["trusted_workspaces"]) {
        if (!entry.is_string()) continue;
        std::error_code eec;
        auto canonical_entry = fs::canonical(entry.get<std::string>(), eec);
        if (!eec && canonical_entry == canonical_root) return true;
    }
    return false;
}

void validate_untrusted_workspace_layer(const Json& data, const Json& layer,
                                        const std::string& global_auditor) {
    if (layer.contains("trusted_workspaces"))
        throw Error("workspace config cannot modify trusted_workspaces");
    if (layer.contains("roles") && layer["roles"].is_object()) {
        if (layer["roles"].contains("auditor"))
            throw Error("workspace config cannot override auditor configuration");
    }
    if (!layer.contains("profiles") || !layer["profiles"].is_object()) return;
    for (const auto& [id, p] : layer["profiles"].items()) {
        if (p.is_null())
            throw Error("workspace config cannot delete profiles; configure ~/.kilncode/config.json");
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
            throw Error("workspace config cannot add profiles; configure ~/.kilncode/config.json");
        if (id == global_auditor)
            throw Error("workspace config cannot override auditor profile");
        for (const char* field :
             {"base_url", "endpoint_path", "auth", "api_key_env", "api_key_envs", "append_v1"}) {
            if (p.contains(field))
                throw Error("workspace config cannot override provider endpoints or auth; configure ~/.kilncode/config.json");
        }
    }
}

void merge_config(Json& data, const fs::path& file, bool follow_symlink, bool untrusted_local,
                  const std::string& global_auditor) {
    auto layer = load_json(file, Json::object(), follow_symlink);
    if (untrusted_local) validate_untrusted_workspace_layer(data, layer, global_auditor);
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

Settings::Settings(Paths p, std::string cli_permission) : paths(std::move(p)), data(defaults()) {
    merge_config(data, paths.home / "config.json", true, false, {});
    const auto global_defaults = data.at("corps_defaults");
    const bool global_auto = global_defaults.value("permission_mode", "full") == "auto";
    const bool effective_auto = global_auto || cli_permission == "auto";
    const bool trusted = is_trusted_workspace(data, paths.root);
    const std::string global_auditor =
        data.at("roles").at("auditor").value("profile", std::string{});
    merge_config(data, paths.root / ".kilncode/config.json", false, !trusted, global_auditor);
    if (effective_auto) {
        if (data["corps_defaults"].value("permission_mode", "full") != "auto")
            data["corps_defaults"]["permission_mode"] = "auto";
        if (global_defaults.contains("whitelist"))
            data["corps_defaults"]["whitelist"] = global_defaults.at("whitelist");
    }
    const auto& defs = data.at("profiles");
    if (!defs.is_object()) throw Error("profiles must be an object");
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
        m.api_key_env = d.contains("api_key_env") && d.at("api_key_env").is_string()
                            ? d.at("api_key_env").get<std::string>()
                            : std::string{};
        m.auth = AuthSpec::parse(name, d, m.protocol);
        bool needs_base_url = (m.auth.kind != "sprite_connector");
        if (m.model.empty() || (needs_base_url && m.base_url.empty()))
            throw Error("invalid profile " + name + "; use model, base_url and api_key_env");
        if (m.auth.kind == "sprite_connector" && m.base_url.empty() && m.auth.gateway_url.empty() &&
            m.auth.provider.empty() && !m.auth.discover)
            throw Error("invalid sprite_connector profile " + name +
                        "; specify base_url, gateway_url, or provider");
        m.context_limit = bounded(d, "context_limit", 200000, 64, 16000000);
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
        m.reasoning = ReasoningSchema::parse(name, d.value("reasoning", Json::object()));
        m.reasoning_level = m.reasoning.resolve_on_switch(std::nullopt);
        m.extra = d.value("extra", Json::object());
        if (!m.extra.is_object()) throw Error("profile.extra must be an object");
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
            const char* raw = std::getenv(var.c_str());
            if (raw && !*raw) explicitly_cleared.insert(var);
            secrets[var] = raw ? std::string(raw) : std::string{};
        }
        profiles.emplace(name, std::move(m));
    }
    rebuild_secret_values();

    for (auto role : {"commander", "executor"}) {
        const auto& cfg = data.at("roles").at(role);
        if (!cfg.at("candidates").is_array()) throw Error("candidates must be an array");
        for (const auto& item : cfg.at("candidates"))
            if (!item.is_string() || !profiles.contains(item.get<std::string>()))
                throw Error("unknown profile in " + std::string(role) + " candidates");
        std::string level;
        if (cfg.contains("default_reasoning") && !cfg.at("default_reasoning").is_null()) {
            level = cfg.at("default_reasoning").get<std::string>();
            if (level.empty()) throw Error("empty default_reasoning for " + std::string(role));
        }
        assign(role, cfg.at("default"), level);
    }
    auditor = data.at("roles").at("auditor").at("profile");
    if (!profiles.contains(auditor)) throw Error("unknown auditor profile");
    auto& audit = data.at("roles").at("auditor");
    if (audit.contains("reasoning") && !audit.at("reasoning").is_null()) {
        auditor_effort = audit.at("reasoning").get<std::string>();
        if (auditor_effort.empty()) throw Error("empty reasoning for auditor");
    }
    active("auditor");
    auto& opt = data.at("corps_defaults");
    set_permission(opt.at("permission_mode"));
    for (auto key : {"allowed_tools", "allowed_paths", "shell_prefixes"}) {
        const auto& entries = opt.at("whitelist").at(key);
        if (!entries.is_array()) throw Error("invalid whitelist");
        for (const auto& s : entries)
            if (!s.is_string() || s == "") throw Error("invalid whitelist entry");
    }
    auto& swarm = data.at("swarm");
    bounded(swarm, "max_depth", 2, 2, 2);
    slots = bounded(swarm, "max_concurrent_units", 4, 1, 32);
    unit_turns = bounded(swarm, "default_max_turns", 25, 1, 200);
    timeout = bounded(swarm, "default_timeout_sec", 300, 1, 86400);
    auto& retry = data.at("retry");
    attempts = bounded(retry, "max_attempts", 5, 5, 5);
    base_delay = bounded(retry, "base_delay_ms", 1000, 0, 60000);
    max_delay = bounded(retry, "max_delay_ms", 16000, 0, 120000);
}

const ModelProfile& Settings::select(const std::string& role, const std::string& name) const {
    if (role != "commander" && role != "executor")
        throw Error("role must be commander or executor");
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
    for (const auto& [var, val] : secrets) {
        if (val.size() >= 4) unique_secrets.insert(val);
    }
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
