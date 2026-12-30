#pragma once
#include "core/common.hpp"
#include "protocol/auth.hpp"
#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <sys/types.h>

namespace kilncode {
using Clock = std::chrono::steady_clock;
using Pump = std::function<void()>;
enum class PermissionMode { Full, Auto };
enum class RoleKind { Commander, Executor, Auditor };
enum class CorpsState { Idle, Thinking, ToolRunning, Auditing, AwaitingApproval, Halted };

struct InvalidEffort : Error {
    Json available;
    InvalidEffort(std::string message, Json levels)
        : Error(std::move(message)), available(std::move(levels)) {}
};
struct Halted : Error {
    using Error::Error;
};
struct ReasoningLevelSpec {
    std::string id, label;
    Json wire;
};
struct ReasoningSchema {
    std::string default_level;
    std::vector<ReasoningLevelSpec> levels;
    bool supported() const { return !levels.empty(); }
    bool is_fixed() const { return levels.size() == 1; }
    const ReasoningLevelSpec* find(std::string_view id) const;
    std::optional<std::string> resolve_on_switch(const std::optional<std::string>& current) const;
    static ReasoningSchema parse(const std::string& profile, const Json& definition);
};

struct ModelProfile {
    std::string name, model, base_url, provider;
    AuthSpec auth;
    ProtocolKind protocol = ProtocolKind::OpenAIResponses;
    uint32_t context_limit = 200000;
    double compact_ratio = 0.8;
    std::optional<int64_t> max_output_tokens;
    ReasoningSchema reasoning;
    std::optional<std::string> reasoning_level;
    Json level() const { return reasoning_level ? Json(*reasoning_level) : Json(nullptr); }
    std::string target_id() const;
    Json wire() const;
    Json request_options() const;
    Json extra = Json::object();
    std::string origin() const {
        return protocol == ProtocolKind::AnthropicMessages ? "anthropic_messages"
                                                           : "openai_responses";
    }
};

struct Paths {
    fs::path root, home, space, run, swarms, sessions;
    Paths() = default;
    explicit Paths(const fs::path& dir);
    static Paths from_space(const fs::path& home, const fs::path& space,
                            const fs::path& root_hint = {});
    void init() const;
    fs::path meta(const std::string& id) const { return run / (id + ".meta.json"); }
    fs::path socket(const std::string& id) const { return run / (id + ".sock"); }
    fs::path swarm_meta(const std::string& id) const { return swarms / (id + ".meta.json"); }
    fs::path swarm_lock(const std::string& id) const { return swarms / (id + ".lock"); }
    fs::path swarm_socket(const std::string& id) const { return swarms / (id + ".sock"); }
};

struct ModelWindow {
    uint32_t limit = 128000;
    double ratio = 0.8;
};
struct ProviderSetup {
    std::string base_url, key, model, effort = "auto", protocol = "responses";
    // Discovery is transient. Only the two selected IDs can become profiles.
    std::vector<std::string> models;
    std::map<std::string, uint32_t> advertised;
    std::map<std::string, ModelWindow> windows;
    bool remember_key = true;
    std::string executor_model, executor_effort, name, key_env;
};
bool valid_provider_model(const std::string& id);
void validate_provider_key(const std::string& key);
std::vector<std::string> discover_models(const std::string& url, const std::string& key,
                                         const Pump& tick, std::map<std::string, uint32_t>& advertised,
                                         ProtocolKind protocol = ProtocolKind::OpenAIResponses,
                                         std::string_view key_env = {});
struct Settings {
    Paths paths;
    Json data;
    std::map<std::string, ModelProfile> profiles;
    Json session_windows = Json::object();
    std::map<std::string, std::string> secrets;
    std::set<std::string> explicitly_cleared;
    std::vector<std::string> secret_values;
    std::string commander, executor, auditor;
    std::string commander_effort, executor_effort, auditor_effort;
    PermissionMode permission = PermissionMode::Full;
    int slots = 4, unit_turns = 25, timeout = 300, attempts = 5, base_delay = 1000,
        max_delay = 16000;
    explicit Settings(Paths p, std::string cli_permission = {}, bool global_only = false);
    std::string resolve_model(const std::string& role, const std::string& provider,
                              const std::string& model, bool exact = false) const;
    const ModelProfile& select(const std::string& role, const std::string& name) const;
    void assign(const std::string& role, const std::string& name, std::string effort = {});
    void choose(const std::string& role, const std::string& name, std::string effort = {});
    ModelProfile active(RoleKind role) const;
    ModelProfile active(const std::string& role) const;
    Json choices(const std::string& role) const;
    Json routing() const;
    void set_permission(const std::string& name);
    std::string missing_key(const ModelProfile& profile) const;
    bool configured() const { return !commander.empty(); }
    std::set<std::string> custom_providers;
    std::string save_provider(const ProviderSetup& setup, const ModelProfile* existing = nullptr);
    std::string catalog_key(const ModelProfile& profile) const;
    void save_default(const std::string& profile, const std::string& effort,
                      const std::string& role = "commander");
    void set_context(const std::string& name, uint32_t limit, double ratio, bool persist);
    void update_provider_key(const ModelProfile& profile, const std::string& key, bool remember_key);
    Json worker_route(const std::string& name) const;
    void restore_worker_route(const std::string& name, const Json& route);
    bool project_pins(const std::string& role) const { return project_candidates_.contains(role); }
    TransportOptions wire(const ModelProfile& profile, const Pump& pump = {}) const;
    std::string clean(std::string text) const;
    void scrub(Json& value) const;
    void rebuild_secret_values();
    std::string mode() const { return permission == PermissionMode::Full ? "full" : "auto"; }

  private:
    void expand_providers(Json& layer);
    std::map<std::string, std::string> key_sources_;
    bool follow_commander_ = false;
    std::set<std::string> project_candidates_;
    void load_profiles(const Json& definitions);
    void load_roles();
    void load_roles_and_policy();
};

void add_provider(const Paths& paths, const std::string& name, const std::string& url,
                  const std::string& model, const std::string& key_env, const std::string& protocol);

struct Options {
    std::string id, session_id, prompt, command;
    bool resume = false, headless = false, swarm = false, json = false, repair = false;
    bool clean_all = false;
    int steps = 32, port = 0, step = 0;
    std::vector<std::string> args;
};

struct Unit {
    std::string name, actor, profile, effort, task, system;
    std::vector<std::string> files;
    bool restricted = false;
    std::set<std::string> peers;
    std::optional<std::set<std::string>> allowed;
    fs::path dir, policy_dir;
    int channel = -1;
    uint64_t turn_id = 0;
    int timeout = 0;
    bool active() const { return channel >= 0; }
    bool permits(const std::string& tool) const {
        if (allowed && !allowed->contains(tool)) return false;
        if (!restricted) return true;
        return tool != "shell" && (tool != "edit_file" || !files.empty());
    }
};

int64_t now_ms();
fs::path program_path();
Json effort_options(const ModelProfile& profile);
ModelProfile with_effort(ModelProfile profile, const std::string& effort);
std::string env(const std::string& key, std::string fallback = {});
std::string sha256(std::string_view text);
std::string sha256_chunks(const std::function<void(const TextSink&)>& read);
std::string short_label(std::string_view text);
bool identifier(std::string_view id);
void check_id(std::string_view id);
std::string state_name(CorpsState state);
constexpr size_t json_file_limit = 8 * 1024 * 1024;
Json load_yaml(const fs::path& path, bool follow_symlink = false);
void save_yaml(const fs::path& path, const Json& data);
void atomic_text(const fs::path& path, const std::string& text, bool sync);
Json load_json(const fs::path& path, Json fallback = Json::object(), bool follow_symlink = false);
void atomic_json(const fs::path& path, const Json& data, bool sync = false);
uint64_t complete_lines_size(const fs::path& path);
void preserve_line_tail(int fd, const fs::path& path, off_t offset);
void append_line(const fs::path& path, const Json& row, bool sync = false);
Fd lock_file(const fs::path& path, int mode, const Pump& pump = {});
// Sessions have one writer holding LOCK_EX for its lifetime. Their readers
// consume complete records up to the observed length, without a second flock.
enum class LineLock { Shared, TryShared, Session };
struct JournalBusy : Error {
    using Error::Error;
};
std::vector<std::pair<Json, uint64_t>> lines_with_offsets(const fs::path& path, uint64_t& from,
                                                          size_t limit = SIZE_MAX,
                                                          LineLock lock = LineLock::Shared);
Json lines(const fs::path& path, uint64_t& from, size_t limit = SIZE_MAX,
           LineLock lock = LineLock::Shared);
Json lines(const fs::path& path, LineLock lock = LineLock::Shared);
std::string slurp(const fs::path& file, size_t cap = 1024 * 1024, bool follow_symlink = false);
std::string next_id(const Paths& paths);
std::string one_line(std::string_view value, size_t limit = 160);
void nap(int ms, const Pump& pump);
}
