#include "core/types.hpp"
#include "protocol/protocol.hpp"
#include <cstdlib>
#include <sys/file.h>

namespace kilncode {
void Settings::append_provider(const std::string& name, const Json& profile) {
    for (const auto& [id, existing] : profiles)
        if (id == name || existing.provider == name)
            throw Error("provider already exists: " + name);
    // Parse only the just-confirmed profile. Never reload unrelated settings or
    // extend a candidate list explicitly supplied by the workspace.
    load_profiles(Json{{name, profile}});
    data["profiles"][name] = profile;
    for (const auto* role : {"commander", "executor"})
        if (!project_pins(role)) data["roles"][role]["candidates"].push_back(name);
}

void add_provider(const Paths& paths, const std::string& name, const std::string& url,
                  const std::string& model, const std::string& key_env, const std::string& protocol,
                  Settings* live) {
    paths.init();
    auto guard = lock_file(paths.home / "workspaces" / ".names.lock", LOCK_EX);
    if (!identifier(name)) throw Error("invalid provider name");
    if (model.empty() || trim(model) != model || model.find_first_of("\r\n\t") != model.npos)
        throw Error("invalid model name");
    if (protocol != "responses" && protocol != "messages")
        throw Error("protocol must be responses or messages");
    if (key_env.empty() || (key_env.front() >= '0' && key_env.front() <= '9'))
        throw Error("expected an API key environment variable name");
    validate_base_url(url);
    Json profile = {{"provider", name},
                    {"model", model},
                    {"base_url", url},
                    {"api_key_env", key_env},
                    {"protocol", protocol == "messages" ? "anthropic_messages" : "openai_responses"}};
    AuthSpec::parse(name, profile);

    // Validate the global layer with built-in defaults. Persist only the user-owned
    // patch, never project overrides, environment values or merged credentials.
    const auto file = paths.home / "config.json";
    auto config = load_json(file);
    const Settings global(paths, {}, true);
    if (config["profiles"].contains(name) || global.profiles.contains(name))
        throw Error("profile already exists: " + name);
    for (const auto& [id, existing] : global.profiles)
        if (existing.provider == name) throw Error("provider already exists: " + name);
    config["profiles"][name] = std::move(profile);
    for (const auto* role : {"commander", "executor"}) {
        auto& candidates = config["roles"][role]["candidates"];
        candidates = global.data.at("roles").at(role).at("candidates");
        candidates.push_back(name);
    }
    // Leave room for atomic_json's trailing newline.
    if (dump(config).size() >= json_file_limit)
        throw Error("adding this provider would exceed the configuration size limit");
    std::optional<Settings> staged;
    if (live) {
        staged.emplace(*live);
        staged->append_provider(name, config.at("profiles").at(name));
    }
    atomic_json(file, config, true);
    if (staged) {
        *live = std::move(*staged);
        unsetenv(key_env.c_str()); // As at startup, never pass the key to spawned tools.
    }
}
}
