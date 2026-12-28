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
    auto list = definition.value("levels", Json::array());
    if (!list.is_array()) throw Error(profile + ": reasoning.levels must be a list");
    for (const auto& row : list) {
        if (!row.is_object()) throw Error(profile + ": reasoning level must be an object");
        if (row.contains("id") && !row.at("id").is_string())
            throw Error(profile + ": reasoning level id must be a string");
        auto id = row.value("id", "");
        if (row.contains("wire") && !row.at("wire").is_object())
            throw Error(profile + ": reasoning level wire must be an object");
        auto wire = row.value("wire", Json::object());
        if (id.empty() || id.size() > 128 || id.find_first_of(" \t\r\n") != id.npos ||
            printable(id) != id || schema.find(id) || !wire.is_object())
            throw Error(profile + ": invalid or duplicate reasoning level " + id);
        if (wire.contains("thinking") && wire["thinking"].is_object() &&
            wire["thinking"].contains("budget_tokens")) {
            auto& b = wire["thinking"]["budget_tokens"];
            if (!b.is_number_integer() || b < 1 || b > 100000000)
                throw Error(profile + ": invalid thinking budget");
        }
        schema.levels.push_back({id, row.value("label", id), wire});
    }
    schema.default_level =
        definition.value("default", schema.is_fixed() ? schema.levels.front().id : "");
    if (definition.contains("default") && schema.default_level.empty())
        throw Error(profile + ": reasoning.default cannot be empty");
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

void Settings::assign(const std::string& role, const std::string& name, std::string effort) {
    const auto& target = select(role, name);
    auto& current = role == "commander" ? commander_effort : executor_effort;
    if (effort.empty()) effort = target.reasoning.resolve_on_switch(std::nullopt).value_or("");
    const auto selected = with_effort(target, effort);
    current = selected.reasoning_level.value_or("");
    (role == "commander" ? commander : executor) = name;
}

void Settings::choose(const std::string& role, const std::string& name, std::string effort) {
    const auto& target = select(role, name);
    auto& current = role == "commander" ? commander_effort : executor_effort;
    if (effort.empty()) effort = target.reasoning.resolve_on_switch(current).value_or("");
    const auto selected = with_effort(target, effort);
    current = selected.reasoning_level.value_or("");
    (role == "commander" ? commander : executor) = name;
}

ModelProfile Settings::active(RoleKind role) const {
    if (role == RoleKind::Auditor) return with_effort(profiles.at(auditor), auditor_effort);
    bool lead = role == RoleKind::Commander;
    return with_effort(profiles.at(lead ? commander : executor),
                       lead ? commander_effort : executor_effort);
}

ModelProfile Settings::active(const std::string& role) const {
    if (role == "auditor") return active(RoleKind::Auditor);
    if (role == "commander") return active(RoleKind::Commander);
    return active(RoleKind::Executor);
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
    }
    for (const auto& k : m.auth.key_envs) {
        if (cleared.contains(k)) continue;
        if (has(k)) return k;
    }
    return {};
}
} // namespace
Json Settings::choices(const std::string& role) const {
    auto out = Json::array();
    for (const auto& id : data.at("roles").at(role).at("candidates")) {
        const auto& m = profiles.at(id.get<std::string>());
        Json labels = Json::object();
        for (auto& level : m.reasoning.levels)
            labels[level.id] = level.label;
        out.push_back({{"profile", id},
                       {"model", m.model},
                       {"protocol", m.origin()},
                       {"auth_kind", m.auth.kind},
                       {"auth_source", m.auth.display_source(
                                           resolved_auth_env(m, secrets, explicitly_cleared))},
                       {"levels", effort_options(m)},
                       {"labels", labels},
                       {"default_level", m.level()}});
    }
    return out;
}
Json Settings::routing() const {
    Json out = Json::object();
    for (auto role : {"commander", "executor", "auditor"}) {
        auto m = active(role);
        out[role] = {{"profile", m.name},
                     {"protocol", m.origin()},
                     {"model", m.model},
                     {"auth_kind", m.auth.kind},
                     {"auth_source", m.auth.display_source(
                                         resolved_auth_env(m, secrets, explicitly_cleared))},
                     {"reasoning_level", m.level()},
                     {"available_levels", effort_options(m)},
                     {"fixed", m.reasoning.is_fixed()},
                     {"context_limit", m.context_limit}};
    }
    return out;
}
}
