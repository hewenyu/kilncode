#include "core/types.hpp"

namespace kilncode {
const ReasoningLevelSpec* ReasoningSchema::find(std::string_view id) const {
    for (const auto& level : levels)
        if (level.id == id) return &level;
    return nullptr;
}
std::optional<std::string>
ReasoningSchema::resolve_on_switch(const std::optional<std::string>& current) const {
    if (!supported()) return std::nullopt;
    if (current && find(*current)) return current;
    return default_level;
}

ReasoningSchema ReasoningSchema::parse(const std::string& profile, const Json& definition) {
    ReasoningSchema schema;
    if (!definition.is_object()) throw Error(profile + ": reasoning must be an object");
    if (definition.contains("levels") && !definition.at("levels").is_array())
        throw Error(profile + ": reasoning.levels must be a list");
    const auto list = definition.contains("levels") ? definition.at("levels") : Json::array();
    for (const auto& row : list) {
        if (!row.is_object()) throw Error(profile + ": reasoning level must be an object");
        if (row.contains("id") && !row.at("id").is_string())
            throw Error(profile + ": reasoning level id must be a string");
        auto id = row.contains("id") ? row.at("id").get<std::string>() : std::string{};
        if (row.contains("wire") && !row.at("wire").is_object())
            throw Error(profile + ": reasoning level wire must be an object");
        auto wire = row.contains("wire") ? row.at("wire") : Json::object();
        if (id.empty() || id.size() > 128 || id.find_first_of(" \t\r\n") != id.npos ||
            printable(id) != id || schema.find(id) || !wire.is_object())
            throw Error(profile + ": invalid or duplicate reasoning level " + id);
        if (wire.contains("thinking") && wire["thinking"].is_object() &&
            wire["thinking"].contains("budget_tokens")) {
            auto& b = wire["thinking"]["budget_tokens"];
            if (!b.is_number_integer() || b < 1 || b > 100000000)
                throw Error(profile + ": invalid thinking budget");
        }
        std::string label = id;
        if (row.contains("label") && !row.at("label").is_null()) {
            if (!row.at("label").is_string())
                throw Error(profile + ": reasoning level label must be a string");
            label = row.at("label").get<std::string>();
        }
        schema.levels.push_back({id, std::move(label), wire});
    }
    if (definition.contains("default")) {
        if (!definition.at("default").is_string())
            throw Error(profile + ": reasoning.default must be a string");
        schema.default_level = definition.at("default").get<std::string>();
        if (schema.default_level.empty())
            throw Error(profile + ": reasoning.default cannot be empty");
    } else if (schema.is_fixed()) {
        schema.default_level = schema.levels.front().id;
    }
    if ((schema.supported() || !schema.default_level.empty()) && !schema.find(schema.default_level))
        throw Error(profile + ": reasoning.default must name a declared level");
    return schema;
}

Json ModelProfile::wire() const {
    if (!reasoning_level) return Json::object();
    const auto* entry = reasoning.find(*reasoning_level);
    if (!entry) throw Error("missing selected reasoning level for " + name);
    return entry->wire;
}

Json ModelProfile::request_options() const {
    Json options = {{"extra", extra}, {"wire", wire()}};
    if (max_output_tokens) options["max_output_tokens"] = *max_output_tokens;
    return options;
}

Json effort_options(const ModelProfile& profile) {
    Json ids = Json::array();
    for (auto& level : profile.reasoning.levels)
        ids.push_back(level.id);
    return ids;
}

ModelProfile with_effort(ModelProfile m, const std::string& id) {
    if (id.empty()) {
        m.reasoning_level = m.reasoning.resolve_on_switch(std::nullopt);
        return m;
    }
    if (!m.reasoning.find(id)) {
        std::string ids;
        for (auto& level : m.reasoning.levels)
            ids += (ids.empty() ? "" : ", ") + level.id;
        throw InvalidEffort(m.name + (ids.empty() ? " 不支持推理档位" : " 仅支持: " + ids),
                            effort_options(m));
    }
    m.reasoning_level = id;
    return m;
}

namespace {
void set_role_selection(Settings& self, const std::string& role, const std::string& name,
                        std::string effort, bool preserve_effort) {
    const auto& target = self.select(role, name);
    auto& current = role == "commander" ? self.commander_effort : self.executor_effort;
    if (effort.empty()) {
        std::optional<std::string> hint;
        if (preserve_effort && !current.empty()) hint = current;
        effort = target.reasoning.resolve_on_switch(hint).value_or("");
    }
    const auto selected = with_effort(target, effort);
    current = selected.reasoning_level.value_or("");
    (role == "commander" ? self.commander : self.executor) = name;
}
} // namespace

std::string Settings::resolve_model(const std::string& role, const std::string& provider,
                                    const std::string& model, bool exact) const {
    if (exact) {
        const auto& m = select(role, model);
        if (!provider.empty() && m.provider != provider)
            throw Error(model + " does not belong to provider " + provider);
        return model;
    }
    if (!configured()) throw Error("请先使用 /provider 配置提供商");
    const auto& current = role == "commander" ? commander : executor;
    std::string matched, alias;
    for (const auto& item : data.at("roles").at(role).at("candidates")) {
        const auto& m = profiles.at(item.get<std::string>());
        if (!provider.empty() && m.provider != provider) continue;
        if (model.empty()) {
            if (m.name == current) return current;
            if (matched.empty()) matched = m.name;
        } else if (model == m.model) {
            if (!matched.empty() && matched != m.name)
                throw Error("ambiguous model name; specify --profile or --provider");
            matched = m.name;
        } else if (model == m.name) {
            // A later catalog refresh can introduce a real ID equal to this alias.
            alias = m.name;
        }
    }
    if (matched.empty() && !alias.empty()) return alias;
    if (matched.empty()) throw Error("no matching provider or model in " + role + " candidates");
    return matched;
}

void Settings::assign(const std::string& role, const std::string& name, std::string effort) {
    set_role_selection(*this, role, name, std::move(effort), false);
}

void Settings::choose(const std::string& role, const std::string& name, std::string effort) {
    set_role_selection(*this, role, name, std::move(effort), true);
}

ModelProfile Settings::active(RoleKind role) const {
    if (profiles.empty()) return {}; // Offline history has no active network route.
    if (role == RoleKind::Auditor && !follow_commander_)
        return with_effort(profiles.at(auditor), auditor_effort);
    const bool lead = role != RoleKind::Executor;
    return with_effort(profiles.at(lead ? commander : executor),
                       lead ? commander_effort : executor_effort);
}

ModelProfile Settings::active(const std::string& role) const {
    if (role == "auditor") return active(RoleKind::Auditor);
    if (role == "commander") return active(RoleKind::Commander);
    if (role == "executor") return active(RoleKind::Executor);
    throw Error("unknown role: " + role);
}
namespace {
std::string resolved_auth_env(const ModelProfile& m,
                              const std::map<std::string, std::string>& secrets,
                              const std::set<std::string>& cleared) {
    if (m.auth.kind != "api_key") return {};
    auto has = [&](const std::string& k) {
        auto it = secrets.find(k);
        return it != secrets.end() && !it->second.empty();
    };
    if (!m.auth.primary_env.empty()) {
        if (cleared.contains(m.auth.primary_env)) return m.auth.primary_env;
        if (has(m.auth.primary_env)) return m.auth.primary_env;
    } else if (!m.auth.key_envs.empty() && cleared.contains(m.auth.key_envs.front())) {
        return m.auth.key_envs.front();
    }
    for (const auto& k : m.auth.key_envs) {
        if (cleared.contains(k)) continue;
        if (has(k)) return k;
    }
    return {};
}
} // namespace
std::string Settings::missing_key(const ModelProfile& m) const {
    auto has_secret = [&](const std::string& env_name) {
        if (explicitly_cleared.contains(env_name)) return false;
        auto it = secrets.find(env_name);
        return it != secrets.end() && !it->second.empty();
    };
    if (m.auth.kind == "api_key" && m.auth.scheme != "none") {
        auto source = resolved_auth_env(m, secrets, explicitly_cleared);
        if (source.empty() || explicitly_cleared.contains(source))
            return key_sources_.contains(m.name) ? "API 密钥" : m.auth.display_source();
    }
    if (m.auth.kind == "sprite_connector" && !m.auth.token_env.empty() &&
        !has_secret(m.auth.token_env))
        return m.auth.token_env;
    for (const auto& [header, env_name] : m.auth.secret_header_envs) {
        (void)header;
        if (!has_secret(env_name)) return env_name;
    }
    return {};
}

Json Settings::choices(const std::string& role) const {
    auto out = Json::array();
    if (!configured()) return out;
    for (const auto& id : data.at("roles").at(role).at("candidates")) {
        const auto& m = profiles.at(id.get<std::string>());
        Json labels = Json::object();
        for (auto& level : m.reasoning.levels)
            labels[level.id] = level.label;
        out.push_back({{"profile", id},
                       {"model", m.model},
                       {"provider", m.provider},
                       {"protocol", m.origin()},
                       {"auth_kind", m.auth.kind},
                       {"auth_source", key_sources_.contains(m.name) ? key_sources_.at(m.name) : m.auth.display_source(
                                                 resolved_auth_env(m, secrets, explicitly_cleared))},
                       {"levels", effort_options(m)},
                       {"labels", labels},
                       {"default_level", m.level()}});
    }
    return out;
}
Json Settings::routing() const {
    Json out = Json::object();
    if (!configured()) return out;
    for (auto role : {"commander", "executor", "auditor"}) {
        auto m = active(role);
        out[role] = {{"profile", m.name},
                     {"target", m.target_id()},
                     {"provider", m.provider},
                     {"protocol", m.origin()},
                     {"model", m.model},
                     {"auth_kind", m.auth.kind},
                     {"auth_source", key_sources_.contains(m.name) ? key_sources_.at(m.name) : m.auth.display_source(
                                         resolved_auth_env(m, secrets, explicitly_cleared))},
                     {"reasoning_level", m.level()},
                     {"available_levels", effort_options(m)},
                     {"fixed", m.reasoning.is_fixed()},
                     {"context_limit", m.context_limit},
                     {"compact_ratio", m.compact_ratio}};
    }
    return out;
}
}
