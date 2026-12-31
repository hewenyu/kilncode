#pragma once
#include "core/types.hpp"
#include "harness/harness.hpp"
#include "plugin/registry.hpp"
#include "security/exec_policy.hpp"

namespace kilncode {
class Log;

class ApprovalBroker {
    const Settings& cfg_;
    std::string corps_id_, actor_;
    int unit_channel_ = -1;
    ApprovalConsoleHooks console_;
    fs::path policy_dir_;
    Json pending_ = Json::object();
    Json decisions_ = Json::object();
    std::map<std::string, Clock::time_point> enqueued_at_;
    std::string active_console_id_, child_input_;

  public:
    ApprovalBroker(const Settings& cfg, std::string corps_id, std::string actor,
                   int unit_channel, ApprovalConsoleHooks console, fs::path policy_dir = {});
    bool empty() const { return pending_.empty(); }
    Json pending_array() const;
    std::optional<Json> pending_detail(const std::string& id) const;
    void enqueue_external(const Json& request);
    std::string first_pending_id() const;
    std::vector<Json> take_decisions_for(const std::string& actor);
    void expire_pending(int timeout_sec,
                        const std::function<void(const Json&)>& on_event,
                        const std::function<void()>& on_change);
    void poll_console(const std::function<void(const Json&)>& on_event,
                      const std::function<void()>& on_change);
    void clear_console();
    void clear_all();
    bool decide(const std::string& id, const std::string& decision, const std::string& note,
                const std::function<void(const Json&)>& on_event,
                const std::function<void()>& on_change);
    void close_actor(const std::string& actor, Log& log,
                     const std::function<void(const Json&)>& on_event,
                     const std::function<void()>& on_change);
    Json wait_for_decision(const Json& request, Log& log, const Pump& check,
                           const std::function<void()>& on_await);
    std::string whitelist_hash(const std::string& name, Json args,
                               const std::string& fingerprint) const;
};

class PermissionGate {
    const Settings& cfg_;
    const Harness& files_;
    const Registry& plugins_;
    const std::string& corps_id_;
    const std::string& actor_;
    ApprovalBroker& approvals_;
    fs::path policy_dir_;

  public:
    PermissionGate(const Settings& cfg, const Harness& files, const Registry& plugins,
                   const std::string& corps_id, const std::string& actor,
                   ApprovalBroker& approvals, fs::path policy_dir = {});
    bool whitelisted(const std::string& name, const Json& args,
                     bool* via_shell_prefix = nullptr,
                     std::string* checked_fingerprint = nullptr) const;
    Json authorize(const std::string& name, const Json& args, const std::string& task, Log& log,
                   const Pump& check, const std::function<void()>& on_audit,
                   const std::function<void()>& on_await,
                   const std::function<void()>& on_restore);
};
} // namespace kilncode
