#include "ipc/uds.hpp"
#include "event/log.hpp"
#include "security/security.hpp"
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>

namespace kilncode {
namespace {
bool has_truncation_marker(const Json& value) {
    if (value.is_string()) {
        const auto& s = value.get_ref<const std::string&>();
        return s == "[truncated]" || s.ends_with("\n[truncated]");
    }
    if (value.is_array()) {
        for (const auto& item : value)
            if (has_truncation_marker(item)) return true;
        return false;
    }
    if (value.is_object()) {
        if (value.contains("_truncated") && value.at("_truncated").is_boolean() &&
            value.at("_truncated").get<bool>())
            return true;
        for (const auto& [k, v] : value.items()) {
            (void)k;
            if (has_truncation_marker(v)) return true;
        }
    }
    return false;
}
} // namespace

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

std::optional<Json> ApprovalBroker::pending_detail(const std::string& id) const {
    if (!pending_.contains(id)) return std::nullopt;
    return pending_.at(id);
}

void ApprovalBroker::enqueue_external(const Json& request) {
    const auto id = request.at("approval_id").get<std::string>();
    Json req = request;
    if (req.contains("arguments_truncated") && !req.at("arguments_truncated").is_boolean())
        throw Error("invalid arguments_truncated");
    if (req.contains("arguments_redacted") && !req.at("arguments_redacted").is_boolean())
        throw Error("invalid arguments_redacted");
    if (req.contains("allow_whitelist") && !req.at("allow_whitelist").is_boolean())
        throw Error("invalid allow_whitelist");
    if (req.contains("whitelist_hash") && !req.at("whitelist_hash").is_string())
        throw Error("invalid whitelist_hash");
    const auto tool_name = req.at("tool_name").get<std::string>();
    const auto fingerprint = req.value("fingerprint", std::string{});
    const bool clipped = req.value("arguments_truncated", false) ||
                         req.value("arguments_redacted", false) ||
                         !req.value("allow_whitelist", true) ||
                         has_truncation_marker(req.at("arguments"));
    if (clipped) {
        req["allow_whitelist"] = false;
        req.erase("whitelist_hash");
    } else {
        const auto computed = whitelist_hash(tool_name, req.at("arguments"), fingerprint);
        if (req.contains("whitelist_hash")) {
            const auto given = req.at("whitelist_hash").get<std::string>();
            if (!given.empty() && given != computed) throw Error("whitelist_hash mismatch");
        }
        req["whitelist_hash"] = computed;
        req["allow_whitelist"] = true;
    }
    pending_[id] = std::move(req);
    enqueued_at_[id] = Clock::now();
}

std::string ApprovalBroker::first_pending_id() const {
    return pending_.empty() ? std::string{} : pending_.begin().key();
}

std::string ApprovalBroker::whitelist_hash(const std::string& name, Json args,
                                           const std::string& fingerprint) const {
    if (args.is_object()) {
        if (name == "corps_msg_in") {
            args.erase("ts_ms");
            args.erase("id");
        } else if (args.contains("hook_point") && args.at("hook_point").is_string()) {
            const auto& point = args.at("hook_point").get_ref<const std::string&>();
            if (point == "pre_turn" && args.contains("step") &&
                args.at("step").is_number_integer()) {
                args.erase("step");
            } else if (point == "on_corps_msg") {
                args.erase("ts_ms");
                args.erase("id");
            }
        }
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
    decisions_ = Json::object();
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
        const bool allowed_to_whitelist =
            request.contains("allow_whitelist")
                ? (request.at("allow_whitelist").is_boolean() &&
                   request.at("allow_whitelist").get<bool>())
                : !request.value("arguments_truncated", false);
        if (!allowed_to_whitelist) {
            const bool truncated = (request.contains("arguments_truncated") &&
                                    request.at("arguments_truncated").is_boolean() &&
                                    request.at("arguments_truncated").get<bool>()) ||
                                   (request.contains("arguments") &&
                                    has_truncation_marker(request.at("arguments")));
            const bool redacted = request.contains("arguments_redacted") &&
                                  request.at("arguments_redacted").is_boolean() &&
                                  request.at("arguments_redacted").get<bool>();
            if (truncated) throw Error("cannot whitelist request with truncated arguments");
            if (redacted) throw Error("cannot whitelist request with redacted arguments");
            throw Error("cannot whitelist policy-restricted request");
        }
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
                    auto decision = Json::parse(input, nullptr, false);
                    if (decision.is_object() && decision.contains("approval_id") &&
                        decision.at("approval_id").is_string() &&
                        decision.contains("allowed") && decision.at("allowed").is_boolean() &&
                        (!decision.contains("reason") || decision.at("reason").is_string()) &&
                        (!decision.contains("note") || decision.at("note").is_string())) {
                        auto decision_id = decision.at("approval_id").get<std::string>();
                        decisions_[std::move(decision_id)] = std::move(decision);
                    }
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
        if (in_unit) {
            try {
                log.append("approval_resolved", {{"approval_id", id},
                                                 {"actor", request.at("actor")},
                                                 {"decision", "reject"},
                                                 {"allowed", false},
                                                 {"reason", request.value("audit_reason", "")},
                                                 {"note", "cancelled"}});
            } catch (...) {
            }
        }
        throw;
    }
}
} // namespace kilncode
