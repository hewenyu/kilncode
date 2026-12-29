#include "corps/uds.hpp"
#include "event/log.hpp"
#include "security/security.hpp"
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>

namespace kilncode {
ApprovalBroker::ApprovalBroker(const Settings& cfg, std::string corps_id, std::string actor,
                               int unit_channel, ApprovalConsoleHooks console,
                               fs::path policy_dir)
    : cfg_(cfg), corps_id_(std::move(corps_id)), actor_(std::move(actor)),
      unit_channel_(unit_channel), console_(std::move(console)),
      policy_dir_(policy_dir.empty() ? cfg.paths.run : std::move(policy_dir)) {}

Json ApprovalBroker::pending_array() const {
    Json out = Json::array();
    for (const auto& item : pending_)
        out.push_back(item);
    return out;
}

void ApprovalBroker::enqueue_external(const Json& request) {
    const auto id = request.at("approval_id").get<std::string>();
    pending_[id] = request;
    enqueued_at_[id] = Clock::now();
}

std::string ApprovalBroker::first_pending_id() const {
    return pending_.empty() ? std::string{} : pending_.begin().key();
}

std::string ApprovalBroker::whitelist_hash(const std::string& name, Json args,
                                           const std::string& fingerprint) const {
    if (name == "corps_msg_in") {
        args.erase("ts_ms");
        args.erase("id");
    }
    return sha256(name + "\n" + fingerprint + "\n" + dump(args));
}

std::vector<Json> ApprovalBroker::take_decisions_for(const std::string& actor) {
    std::vector<Json> out;
    for (auto it = decisions_.begin(); it != decisions_.end();) {
        if (it.value().at("actor") == actor) {
            out.push_back(it.value());
            it = decisions_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

void ApprovalBroker::clear_console() {
    if (active_console_id_.empty()) return;
    if (console_.clear) console_.clear(active_console_id_, "cancelled");
    active_console_id_.clear();
}

void ApprovalBroker::expire_pending(int timeout_sec,
                                    const std::function<void(const Json&)>& on_event,
                                    const std::function<void()>& on_change) {
    if (timeout_sec <= 0 || pending_.empty()) return;
    const auto now = Clock::now();
    const auto limit = std::chrono::seconds(timeout_sec);
    std::vector<std::string> expired;
    for (const auto& [id, req] : pending_.items()) {
        (void)req;
        auto it = enqueued_at_.find(id);
        if (it != enqueued_at_.end() && now - it->second >= limit) expired.push_back(id);
    }
    for (const auto& id : expired)
        decide(id, "reject", "approval timed out (no operator response)", on_event, on_change);
}

void ApprovalBroker::clear_all() {
    clear_console();
    pending_ = Json::object();
    enqueued_at_.clear();
}

bool ApprovalBroker::decide(const std::string& id, const std::string& decision,
                            const std::string& note,
                            const std::function<void(const Json&)>& on_event,
                            const std::function<void()>& on_change) {
    if (!pending_.contains(id)) return false;
    if (decision != "allow_once" && decision != "allow_and_whitelist" && decision != "reject")
        throw Error("invalid approval decision");
    auto request = pending_.at(id);
    if (decision == "allow_and_whitelist") {
        auto file = policy_dir_ / (corps_id_ + ".whitelist.json");
        auto guard = lock_file(policy_dir_ / (corps_id_ + ".policy.lock"), LOCK_EX);
        auto permanent = load_json(file);
        const std::string hash =
            (request.contains("whitelist_hash") && request.at("whitelist_hash").is_string() &&
             !request.at("whitelist_hash").get<std::string>().empty())
                ? request.at("whitelist_hash").get<std::string>()
                : whitelist_hash(request.at("tool_name"), request.at("arguments"),
                                 request.value("fingerprint", ""));
        permanent[hash] = {{"name", request.at("tool_name")}, {"granted_ms", now_ms()}};
        atomic_json(file, permanent, true);
    }
    Json result = {{"approval_id", id},
                   {"actor", request.at("actor")},
                   {"decision", decision},
                   {"allowed", decision != "reject"},
                   {"reason", request.at("audit_reason")},
                   {"note", clip(note, 2048)}};
    pending_.erase(id);
    enqueued_at_.erase(id);
    decisions_[id] = result;
    if (active_console_id_ == id) {
        if (console_.clear) console_.clear(id, decision);
        active_console_id_.clear();
    }
    if (request.at("actor") != actor_ && on_event)
        on_event({{"type", "approval_resolved"}, {"payload", result}});
    if (on_change) on_change();
    return true;
}

void ApprovalBroker::close_actor(const std::string& actor, Log& log,
                                 const std::function<void(const Json&)>& on_event,
                                 const std::function<void()>& on_change) {
    std::vector<std::string> ids;
    for (auto& [id, req] : pending_.items())
        if (req.at("actor") == actor) ids.push_back(id);
    for (auto& id : ids)
        decide(id, "reject", "cancelled", on_event, on_change);
    ids.clear();
    for (auto& [id, result] : decisions_.items())
        if (result.at("actor") == actor) ids.push_back(id);
    for (auto& id : ids) {
        // An interrupted wait_for_decision() cannot append its normal completion event.
        if (actor == actor_) log.append("approval_resolved", decisions_.at(id));
        decisions_.erase(id);
    }
}

void ApprovalBroker::poll_console(const std::function<void(const Json&)>& on_event,
                                  const std::function<void()>& on_change) {
    if (pending_.empty()) return;
    if (!console_.interactive || !console_.interactive()) return;
    if (active_console_id_.empty()) {
        auto request = pending_.begin().value();
        active_console_id_ = request.at("approval_id").get<std::string>();
        if (console_.show) console_.show(request);
    }
    std::string action, note;
    if (!console_.poll_input || !console_.poll_input(action, note)) return;
    auto id = active_console_id_;
    decide(id, action, cfg_.clean(note), on_event, on_change);
}

Json ApprovalBroker::wait_for_decision(const Json& request, Log& log, const Pump& check,
                                       const std::function<void()>& on_await) {
    auto id = request.at("approval_id").get<std::string>();
    const bool in_unit = unit_channel_ >= 0;
    bool completed = false;
    bool cancelled = false;
    struct CleanupGuard {
        ApprovalBroker& broker;
        const std::string& id;
        bool in_unit;
        bool& completed;
        bool& cancelled;
        ~CleanupGuard() {
            if (completed || cancelled) return;
            if (!in_unit) broker.pending_.erase(id);
            broker.decisions_.erase(id);
            if (broker.active_console_id_ == id) {
                try {
                    broker.clear_console();
                } catch (...) {
                }
            }
        }
    } guard{*this, id, in_unit, completed, cancelled};
    try {
        if (!in_unit) pending_[id] = request;
        log.append("approval_requested", request);
        if (on_await) on_await();
        while (!decisions_.contains(id)) {
            check();
            if (in_unit) {
                for (;;) {
                    auto input = read_frame(unit_channel_, child_input_);
                    if (input.empty()) break;
                    auto decision = Json::parse(input);
                    if (decision.is_object() && decision.contains("approval_id") &&
                        decision.at("approval_id").is_string())
                        decisions_[decision.at("approval_id").get<std::string>()] = decision;
                }
                if (decisions_.contains(id)) break;
                pollfd fd{unit_channel_, POLLIN, 0};
                poll(&fd, 1, 25);
            } else {
                poll(nullptr, 0, 20);
            }
        }
        auto result = decisions_.at(id);
        decisions_.erase(id);
        log.append("approval_resolved", result);
        completed = true;
        return result;
    } catch (const Cancelled&) {
        cancelled = true;
        throw;
    }
}
} // namespace kilncode
