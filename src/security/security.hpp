#pragma once
#include "core/types.hpp"
#include "harness/harness.hpp"
#include "plugin/registry.hpp"
#include "tui/app_ui.hpp"

namespace kilncode {
class Log;

class ApprovalBroker {
    const Settings& cfg_;
    std::string corps_id_, actor_;
    int unit_channel_ = -1;
    ApprovalConsoleHooks console_;
    Json pending_ = Json::object();
    Json decisions_ = Json::object();
    std::string active_console_id_, child_input_;

  public:
    ApprovalBroker(const Settings& cfg, std::string corps_id, std::string actor,
                   int unit_channel, ApprovalConsoleHooks console);
    const Json& pending() const { return pending_; }
    bool empty() const { return pending_.empty(); }
    bool contains(const std::string& id) const { return pending_.contains(id); }
    Json pending_array() const;
    void enqueue_external(const Json& request);
    std::string first_pending_id() const;
    std::vector<Json> take_decisions_for(const std::string& actor);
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

  public:
    PermissionGate(const Settings& cfg, const Harness& files, const Registry& plugins,
                   const std::string& corps_id, const std::string& actor,
                   ApprovalBroker& approvals);
    bool whitelisted(const std::string& name, const Json& args) const;
    Json authorize(const std::string& name, const Json& args, const std::string& task, Log& log,
                   const Pump& check, const std::function<void()>& on_audit,
                   const std::function<void()>& on_await,
                   const std::function<void()>& on_restore);
};
} // namespace kilncode
