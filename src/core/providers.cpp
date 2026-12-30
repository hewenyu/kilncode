#include "core/types.hpp"
#include "protocol/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <sys/file.h>

namespace kilncode {
bool valid_provider_model(const std::string& id) {
    return !id.empty() && id.size() <= 512 && trim(id) == id && printable(id) == id &&
           id.find_first_of("\r\n\t") == id.npos;
}

void validate_provider_key(const std::string& key) {
    if (key.size() < 4 || std::any_of(key.begin(), key.end(),
                                     [](unsigned char c) { return c <= 0x20 || c >= 0x7f; }))
        throw Error("API 密钥至少 4 位，请使用不含空白的可打印 ASCII 字符。");
}

// Session and worker snapshots identify the destination without storing its URL.
std::string ModelProfile::target_id() const {
    return sha256(dump(Json::array({name, provider, origin(), base_url, model,
                                    auth.endpoint_path, auth.append_v1, auth.provider,
                                    auth.connection_id, auth.gateway_url, auth.discovery_url})));
}

namespace {
Json response_levels() {
    Json levels = Json::array({Json{{"id", "auto"}, {"wire", Json::object()}}});
    for (auto id : {"low", "medium", "high"})
        levels.push_back({{"id", id}, {"wire", {{"reasoning", {{"effort", id}}}}}});
    return {{"default", "auto"}, {"levels", std::move(levels)}};
}

// Keep a readable local name for IDs such as vendor/code.v2. The exact
// upstream ID stays in the model field and is never normalized on the wire.
std::string profile_stem(const std::string& model, const std::string& provider) {
    std::string id;
    for (unsigned char c : model) {
        if (c < 128 && std::isalnum(c)) id += static_cast<char>(c);
        else if (!id.empty() && id.back() != '-') id += '-';
    }
    if (id.ends_with('-')) id.pop_back();
    if (id.empty()) id = provider.substr(0, 44) + "-model";
    // Long IDs often differ only in the deployment suffix.
    if (id.size() > 52) id = id.substr(0, 23) + "-" + id.substr(id.size() - 28);
    return id;
}

std::string key_slot(const std::string& name, const std::string& url) {
    return "KILNCODE_LOCAL_" + sha256(name + "\n" + url).substr(0, 24);
}

void validate_window(uint32_t limit, double ratio) {
    if (limit < 64 || limit > 16000000 || !std::isfinite(ratio) || ratio <= 0 || ratio > 1)
        throw Error("上下文窗口或压缩比例超出范围。");
}

void bind_key(Json& profile, const std::string& slot) {
    profile["api_key_env"] = slot;
    if (profile.contains("auth")) {
        auto& auth = profile.at("auth");
        if (!auth.is_object()) throw Error("profile auth must be an object");
        auth["kind"] = "api_key";
        auth.erase("api_key_envs");
        if (auth.contains("scheme") && auth.at("scheme").is_string() &&
            auth.at("scheme").get<std::string>() == "none")
            auth.erase("scheme");
    }
}

// Serialize changes to the user file only. Never persist the effective merged
// settings, which can include arbitrary project policy or session-only keys.
struct UserConfig {
    Fd lock;
    fs::path file;
    Json yaml;
    explicit UserConfig(const Paths& paths) : file(paths.home / "config.yaml") {
        paths.init();
        lock = lock_file(paths.home / "workspaces" / ".names.lock", LOCK_EX);
        yaml = load_yaml(file);
    }
    static void check_target(const Settings& current, const ModelProfile& profile) {
        auto it = current.profiles.find(profile.name);
        if (it == current.profiles.end() || it->second.provider != profile.provider ||
            it->second.base_url != profile.base_url || it->second.model != profile.model ||
            it->second.protocol != profile.protocol)
            throw Error("全局配置与当前模型不同，请重新打开配置。");
    }
    void commit() const { save_yaml(file, yaml); }
};

void set_default(Json& roles, const std::string& role, const std::string& id, const std::string& effort) {
    auto& item = roles[role];
    item["default"] = id;
    if (effort.empty()) item.erase("default_reasoning");
    else item["default_reasoning"] = effort;
}
} // namespace

std::vector<std::string> discover_models(const std::string& url, const std::string& key,
                                         const Pump& tick, std::map<std::string, uint32_t>& advertised,
                                         ProtocolKind protocol, std::string_view key_env) {
    advertised.clear();
    validate_base_url(url);
    auto path = api_key_endpoint(url, protocol, {});
    path.replace(path.rfind('/'), std::string::npos, "/models");
    std::vector<std::pair<std::string, std::string>> headers;
    if (!key.empty()) {
        validate_provider_key(key);
        const bool bearer = protocol == ProtocolKind::OpenAIResponses ||
                            key_env.ends_with("_AUTH_TOKEN") ||
                            key_env.ends_with("_BEARER_TOKEN");
        if (bearer)
            headers.emplace_back("Authorization", "Bearer " + key);
        else
            headers.emplace_back("x-api-key", key);
    }
    if (protocol == ProtocolKind::AnthropicMessages)
        headers.emplace_back("anthropic-version", "2023-06-01");
    const auto reply = http_get_json(path, headers, false, {key}, tick);
    const auto& items = reply.contains("data") ? reply.at("data") :
                        reply.contains("models") ? reply.at("models") : reply;
    std::set<std::string> seen;
    std::vector<std::string> ids;
    if (items.is_array()) {
        for (const auto& item : items) {
            const auto& value = item.contains("id") ? item.at("id") : item;
            if (!value.is_string()) continue;
            auto id = value.get<std::string>();
            if (!valid_provider_model(id) || (!key.empty() && id.find(key) != id.npos) ||
                !seen.insert(id).second) continue;
            ids.push_back(id);
            for (auto field : {"context_length", "context_window", "max_context_length"}) {
                if (!item.contains(field)) continue;
                const auto& n = item.at(field);
                if (n.is_number_integer() && n >= 64 && n <= 16000000) {
                    advertised[id] = n.get<uint32_t>();
                    break;
                }
            }
            if (ids.size() == 1024) break;
        }
    }
    return ids;
}

void Settings::expand_providers(Json& layer) {
    if (!layer.is_object()) throw Error("configuration must be a mapping");
    Json providers = layer.contains("providers") ? layer.at("providers") : Json::object();
    if (!providers.is_object()) throw Error("providers must be a mapping");
    for (const auto& [name, provider] : providers.items()) {
        if (!identifier(name) || !provider.is_object()) throw Error("invalid provider definition");
        for (const auto& [k, v] : provider.items()) {
            (void)v;
            if (k != "base_url" && k != "protocol" && k != "api_key" && k != "api_key_env" &&
                k != "require_key")
                throw Error("unknown key '" + k + "' under providers." + name);
        }
        custom_providers.insert(name);
    }
    layer.erase("providers");
    if (!layer.contains("profiles") || !layer["profiles"].is_object()) return;
    for (auto& [id, profile] : layer.at("profiles").items()) {
        if (!profile.is_object()) continue;
        if (profile.contains("provider") && !profile.at("provider").is_string())
            throw Error(id + ": provider must be a string");
        auto name = profile.contains("provider") ? profile.at("provider").get<std::string>()
                                                 : std::string{};
        const bool custom = providers.contains(name);
        auto& source = custom ? providers.at(name) : profile;
        if (custom) {
            if (!source.is_object() || profile.contains("base_url") || profile.contains("api_key") ||
                profile.contains("protocol") || profile.contains("api_key_env"))
                throw Error("configure base_url, protocol, api_key and api_key_env once under providers." +
                            name);
            if (source.contains("base_url") && !source.at("base_url").is_string())
                throw Error("providers." + name + ".base_url must be a string");
            const auto url = source.contains("base_url") ? source.at("base_url").get<std::string>()
                                                         : std::string{};
            validate_base_url(url);
            if (source.contains("protocol") && !source.at("protocol").is_string())
                throw Error("providers." + name + ".protocol must be a string");
            const auto protocol = source.contains("protocol")
                                      ? source.at("protocol").get<std::string>()
                                      : std::string("responses");
            if (protocol != "responses" && protocol != "messages")
                throw Error("provider protocol must be responses or messages");
            profile["base_url"] = url;
            profile["protocol"] = protocol == "messages" ? "anthropic_messages" : "openai_responses";
            if (protocol == "responses" && !profile.contains("reasoning"))
                profile["reasoning"] = response_levels();
            if (source.contains("api_key_env")) profile["api_key_env"] = source.at("api_key_env");
        }
        if (source.contains("require_key") && !source.at("require_key").is_boolean())
            throw Error("require_key must be a boolean");
        if (source.contains("api_key") && !source.at("api_key").is_string())
            throw Error("api_key must be a string");
        if (source.contains("api_key") ||
            (source.contains("require_key") && source.at("require_key").get<bool>())) {
            if (source.contains("api_key_env")) throw Error("choose api_key or api_key_env");
            const auto key =
                source.contains("api_key") ? source.at("api_key").get<std::string>() : std::string{};
            if (!key.empty()) validate_provider_key(key);
            if (profile.contains("base_url") && !profile.at("base_url").is_string())
                throw Error(id + ": base_url must be a string");
            const auto base = profile.contains("base_url") ? profile.at("base_url").get<std::string>()
                                                           : std::string{};
            const auto slot = key_slot(id, base);
            secrets[slot] = key;
            key_sources_[id] = key.empty() ? "未设置" : "config.yaml";
            profile.erase("api_key");
            bind_key(profile, slot);
        }
    }
}

std::string Settings::catalog_key(const ModelProfile& m) const {
    if (!custom_providers.contains(m.provider)) throw Error("请在 YAML 中维护此高级配置。");
    if (!missing_key(m).empty()) throw Error("请先用 /provider 更新 API 密钥。");
    if (m.auth.kind == "none") return {};
    if (m.auth.kind != "api_key" || m.auth.primary_env.empty() || m.auth.scheme != "auto")
        throw Error("自定义认证方式请手动添加模型。");
    return secrets.at(m.auth.primary_env);
}

std::string Settings::save_provider(const ProviderSetup& setup, const ModelProfile* existing) {
    UserConfig file(paths);
    Settings global(paths, {}, true);
    std::set<std::string> taken;
    for (const auto* scope : {this, &global})
        for (const auto& [id, m] : scope->profiles) {
            taken.insert(m.provider);
            taken.insert(id);
        }
    auto name = existing ? existing->provider : setup.name;
    if (name.empty()) {
        name = "custom";
        for (int n = 2; taken.contains(name) || global.custom_providers.contains(name); ++n)
            name = "custom-" + std::to_string(n);
    }
    Json provider;
    if (existing) {
        file.check_target(global, *existing);
        if (!global.custom_providers.contains(name)) throw Error("提供商已变更，请重新打开配置。");
        for (const auto& [id, m] : global.profiles)
            if (m.provider == name && m.model == setup.model)
                throw Error("模型列表已在其他会话更新，请重新打开配置。");
        if (!file.yaml.contains("providers") || !file.yaml.at("providers").is_object() ||
            !file.yaml.at("providers").contains(name) ||
            !file.yaml.at("providers").at(name).is_object())
            throw Error("提供商已变更，请重新打开配置。");
        provider = file.yaml.at("providers").at(name);
        // A session key follows models from the same confirmed service. Leave
        // the saved key (or environment variable) in the user file untouched.
        if (key_sources_.contains(existing->name) && key_sources_.at(existing->name) == "session") {
            provider.erase("api_key_env");
            provider["api_key"] = catalog_key(*existing);
        }
    } else {
        if (!identifier(name) || taken.contains(name) || global.custom_providers.contains(name))
            throw Error("invalid or duplicate provider name");
        provider = {{"base_url", setup.base_url}, {"protocol", setup.protocol}};
        if (!setup.key_env.empty()) provider["api_key_env"] = setup.key_env;
        if (!setup.key.empty()) {
            if (setup.remember_key) provider["api_key"] = setup.key;
            else provider["require_key"] = true;
        }
        file.yaml["providers"][name] = provider;
        if (!setup.key.empty()) provider["api_key"] = setup.key;
    }
    Json patch = {{"providers", {{name, provider}}}};
    std::set<std::string> reserved(setup.models.begin(), setup.models.end());
    reserved.insert(setup.model);
    reserved.insert(setup.executor_model);
    for (const auto& [id, profile] : global.profiles) reserved.insert(profile.model);
    std::map<std::string, std::string> ids;
    auto add = [&](const std::string& model) {
        if (!valid_provider_model(model) || (!setup.key.empty() && model.find(setup.key) != model.npos))
            throw Error("无效的模型 ID。");
        if (ids.contains(model)) return ids.at(model);
        // A generated alias must never hide another actual ID in the catalog.
        auto id = setup.name.empty() ? model : setup.name;
        if (!identifier(id) || taken.contains(id)) {
            auto stem = profile_stem(model, name);
            id = stem;
            for (int n = 2; taken.contains(id) || reserved.contains(id); ++n)
                id = stem + "-" + std::to_string(n);
        }
        ids[model] = id;
        taken.insert(id);
        Json entry = {{"provider", name}, {"model", model}};
        if (auto it = setup.windows.find(model); it != setup.windows.end()) {
            entry["context_limit"] = it->second.limit;
            entry["compact_ratio"] = it->second.ratio;
        }
        patch["profiles"][id] = entry;
        file.yaml["profiles"][id] = entry;
        return id;
    };
    const auto lead = add(setup.model);
    const auto worker = setup.executor_model.empty() ? lead : add(setup.executor_model);

    Settings staged = *this;
    staged.expand_providers(patch);
    staged.load_profiles(patch.at("profiles"));
    for (const auto& [id, definition] : patch.at("profiles").items()) {
        staged.data["profiles"][id] = definition;
        if ((!setup.key.empty() && !setup.remember_key) ||
            (existing && key_sources_.contains(existing->name) && key_sources_.at(existing->name) == "session"))
            staged.key_sources_[id] = "session";
        for (auto role : {"commander", "executor"}) {
            auto& defaults = file.yaml["roles"][role];
            if (defaults.contains("candidates")) defaults["candidates"].push_back(id);
            if (!project_pins(role)) staged.data["roles"][role]["candidates"].push_back(id);
        }
    }
    if (!global.configured()) {
        const auto effort = setup.protocol == "messages" ? "" : setup.effort;
        const auto exec_effort = setup.protocol == "messages" || setup.executor_effort.empty()
                                     ? effort : setup.executor_effort;
        auto& roles = file.yaml["roles"];
        set_default(roles, "commander", lead, effort);
        set_default(roles, "executor", worker, exec_effort);
        if (!configured()) {
            staged.data["roles"].merge_patch(roles);
            staged.data["roles"]["auditor"]["profile"] = lead;
            staged.follow_commander_ = true;
            staged.load_roles();
        }
    } else if (!configured()) {
        throw Error("配置已在其他终端中创建，请重新打开。");
    }
    file.commit();
    *this = std::move(staged);
    return lead;
}

void add_provider(const Paths& paths, const std::string& name, const std::string& url,
                  const std::string& model, const std::string& key_env, const std::string& protocol) {
    if (!identifier(name)) throw Error("invalid provider name");
    if (key_env.empty() || (key_env.front() >= '0' && key_env.front() <= '9'))
        throw Error("expected an API key environment variable name");
    ProviderSetup setup;
    setup.name = name;
    setup.base_url = url;
    setup.model = model;
    setup.key_env = key_env;
    setup.protocol = protocol;
    Settings(paths, {}, true).save_provider(setup);
}

void Settings::save_default(const std::string& profile, const std::string& effort, const std::string& role) {
    UserConfig file(paths);
    const auto& m = select(role, profile);
    const Settings current(paths, {}, true);
    file.check_target(current, m);
    with_effort(current.select(role, profile), effort);
    set_default(file.yaml["roles"], role, profile, effort);
    file.commit();
    set_default(data["roles"], role, profile, effort);
}

void Settings::set_context(const std::string& name, uint32_t limit, double ratio, bool persist) {
    validate_window(limit, ratio);
    auto& profile = profiles.at(name);
    if (persist) {
        UserConfig file(paths);
        file.check_target(Settings(paths, {}, true), profile);
        auto& def = file.yaml["profiles"][profile.name];
        def["context_limit"] = limit;
        def["compact_ratio"] = ratio;
        file.commit();
        session_windows.erase(name);
    } else {
        session_windows[name] = {{"target", profile.target_id()}, {"context_limit", limit},
                                 {"compact_ratio", ratio}};
    }
    profile.context_limit = limit;
    profile.compact_ratio = ratio;
}

void Settings::update_provider_key(const ModelProfile& profile, const std::string& key, bool remember) {
    validate_provider_key(key);
    if (profile.name != commander || profile.base_url != profiles.at(commander).base_url)
        throw Error("配置已变更，请重新选择提供商。");
    UserConfig file(paths);
    file.check_target(Settings(paths, {}, true), profile);
    auto& config = file.yaml;
    const bool custom = config.contains("providers") && config.at("providers").contains(profile.provider);
    if (remember) {
        auto& source = custom ? config["providers"][profile.provider] : config["profiles"][profile.name];
        source.erase("require_key");
        source.erase("api_key_env");
        source["api_key"] = key;
    }
    Settings staged = *this;
    for (auto& [id, m] : staged.profiles) {
        if (id != profile.name &&
            !(custom && m.provider == profile.provider && m.base_url == profile.base_url)) continue;
        const auto slot = key_slot(id, m.base_url);
        auto& def = staged.data["profiles"][id];
        bind_key(def, slot);
        m.auth = AuthSpec::parse(id, def);
        staged.secrets[slot] = key;
        staged.key_sources_[id] = remember ? "config.yaml" : "session";
    }
    staged.rebuild_secret_values();
    if (remember) file.commit();
    *this = std::move(staged);
}

Json Settings::worker_route(const std::string& name) const {
    const auto& m = profiles.at(name);
    const auto source = key_sources_.find(name);
    return {{"target", m.target_id()},
            {"session_key", source != key_sources_.end() && source->second == "session"},
            {"context_limit", m.context_limit},
            {"compact_ratio", m.compact_ratio}};
}

void Settings::restore_worker_route(const std::string& name, const Json& route) {
    if (!route.is_object() || !route.contains("target") || !route.at("target").is_string())
        throw Error("invalid worker route");
    auto it = profiles.find(name);
    if (it == profiles.end() || route.at("target").get<std::string>() != it->second.target_id())
        throw Error("执行模型配置已变更，请重新打开会话。");
    auto& m = it->second;
    if (!route.contains("context_limit") || !route.at("context_limit").is_number_integer())
        throw Error("invalid worker route context_limit");
    const auto raw_limit = route.at("context_limit").get<int64_t>();
    if (raw_limit < 64 || raw_limit > 16000000) throw Error("上下文窗口或压缩比例超出范围。");
    if (!route.contains("compact_ratio") || !route.at("compact_ratio").is_number())
        throw Error("invalid worker route compact_ratio");
    const auto limit = static_cast<uint32_t>(raw_limit);
    const auto ratio = route.at("compact_ratio").get<double>();
    validate_window(limit, ratio);
    m.context_limit = limit;
    m.compact_ratio = ratio;

    // The existing secrets frame carries the key. A freshly loaded environment-based
    // or anonymous profile still needs its in-memory binding to that slot restored.
    if (!route.contains("session_key") || !route.at("session_key").is_boolean())
        throw Error("invalid worker route session_key");
    if (route.at("session_key").get<bool>()) {
        const auto slot = key_slot(name, m.base_url);
        if (!secrets.contains(slot) || secrets.at(slot).empty()) throw Error("缺少本次会话密钥。");
        auto& def = data["profiles"][name];
        bind_key(def, slot);
        m.auth = AuthSpec::parse(name, def);
        key_sources_[name] = "session";
    }
}
} // namespace kilncode
