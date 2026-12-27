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

Json defaults() {
    auto cfg = Json::parse(assets::defaults);
    for (auto& [name, m] : cfg.at("profiles").items()) {
        auto model = env("KILNCODE_MODEL", m.at("model"));
        if (m.at("model") != model) m.erase("reasoning");
        m["model"] = model;
        m["base_url"] = env("KILNCODE_BASE_URL", m.at("base_url"));
    }
    auto origin = env("KILNCODE_PROTOCOL", "responses");
    if (origin != "responses" && origin != "anthropic" && origin != "openai_responses" &&
        origin != "anthropic_messages")
        throw Error("invalid KILNCODE_PROTOCOL");
    if (origin.starts_with("anthropic"))
        for (auto role : {"commander", "executor"})
            cfg["roles"][role]["default"] = "flash-messages";
    return cfg;
}

void merge_config(Json& data, const fs::path& file) {
    auto layer = load_json(file);
    if (layer.contains("profiles") && layer["profiles"].is_object()) {
        for (const auto& [id, p] : layer["profiles"].items()) {
            if (!data["profiles"].contains(id)) continue;
            auto& base = data["profiles"][id];
            if (p.contains("reasoning") ||
                (p.contains("model") && base.value("model", "") != p.value("model", "")) ||
                (p.contains("protocol") && base.value("protocol", "") != p.value("protocol", "")))
                base.erase("reasoning");
        }
    }
    data.merge_patch(layer);
}
}
Settings::Settings(Paths p) : paths(std::move(p)), data(defaults()) {
    merge_config(data, paths.home / "config.json");
    merge_config(data, paths.root / ".kilncode/config.json");
    const auto& defs = data.at("profiles");
    if (!defs.is_object()) throw Error("profiles must be an object");
    for (const auto& [name, d] : defs.items()) {
        if (!identifier(name) || !d.is_object()) throw Error("invalid profile name or definition");
        ModelProfile m;
        m.name = name;
        auto proto = d.value("protocol", "");
        if (proto == "anthropic_messages")
            m.protocol = ProtocolKind::AnthropicMessages;
        else if (proto != "openai_responses")
            throw Error("invalid protocol for profile " + name);
        m.model = d.value("model", "");
        m.base_url = d.value("base_url", "");
        m.api_key_env = d.value("api_key_env", "");
        if (m.model.empty() || m.base_url.empty() ||
            (!m.api_key_env.empty() && !identifier(m.api_key_env)) || d.contains("api_key"))
            throw Error("invalid profile " + name + "; use model, base_url and api_key_env");
        m.context_limit = bounded(d, "context_limit", 200000, 64, 16000000);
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
                             "model", "stream", "store"})
                if (patch.contains(key)) throw Error(name + ": reserved profile option " + key);
        };
        options(m.extra);
        for (auto& level : m.reasoning.levels)
            options(level.wire);
        if (!m.api_key_env.empty()) secrets[m.api_key_env] = env(m.api_key_env);
        profiles.emplace(name, std::move(m));
    }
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
        choose(role, cfg.at("default"), level);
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
TransportOptions Settings::wire(const ModelProfile& p) const {
    TransportOptions io;
    io.base_url = p.base_url;
    io.protocol = p.protocol;
    io.anonymous = p.api_key_env.empty();
    if (!io.anonymous) io.api_key = secrets.at(p.api_key_env);
    if (!io.anonymous && io.api_key.empty())
        throw Error("missing " + p.api_key_env + " for profile " + p.name);
    return io;
}
std::string Settings::clean(std::string text) const {
    for (const auto& [key, value] : secrets)
        if (!value.empty()) text = redact(std::move(text), value);
    return text;
}
void Settings::scrub(Json& value) const {
    if (value.is_string())
        value = clean(value.get<std::string>());
    else if (value.is_array() || value.is_object())
        for (auto& item : value)
            scrub(item);
}
}
