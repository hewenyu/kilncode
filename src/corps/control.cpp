#include "corps/commander.hpp"
#include <algorithm>
#include <iostream>
#include <poll.h>

namespace kilncode {
void Corps::emit(const Json& event) {
    if (unit_.active()) {
        auto type = event.value("type", "");
        if (type == "model_request" || type == "session_meta" || type == "assistant_output" ||
            type == "user_input")
            return;
        write_all(unit_.channel, dump(event) + "\n");
    } else if (server_) {
        if (event.contains("provider_opaque")) {
            auto public_event = event;
            public_event.erase("provider_opaque");
            server_->publish(public_event);
        } else
            server_->publish(event);
    }
}

void Corps::refresh(bool notify) {
    auto status =
        paused_ ? "paused" : (!approvals_.empty() ? "awaiting_approval" : state_name(state_));
    if (unit_.active()) {
        if (notify)
            emit({{"type", "unit_state"},
                  {"actor", actor_},
                  {"status", status},
                  {"context_tokens", log_->tokens()}});
        return;
    }
    meta_["revision"] = meta_.value("revision", uint64_t{}) + 1;
    meta_["updated_ms"] = now_ms();
    meta_["status"] = status;
    auto active_profile = cfg_.active(role_);
    meta_["context"] = {{"used", log_->tokens()},
                        {"limit", active_profile.context_limit},
                        {"compact_ratio", active_profile.compact_ratio}};
    meta_["routing"] = cfg_.routing();
    meta_["changes"] = changes_;
    meta_["seq"] = log_->seq();
    meta_["mail_cursor"] = mail_cursor_;
    meta_["board_cursor"] = board_cursor_;
    meta_["wave"] = wave_;
    meta_["pending_approvals"] = approvals_.pending_array();
    atomic_json(cfg_.paths.meta(opt_.id), meta_);
    if (notify)
        emit({{"type", "state"},
              {"corps_id", opt_.id},
              {"status", status},
              {"ts_ms", now_ms()},
              {"snapshot", meta_}});
}
void Corps::transition(CorpsState state) {
    state_ = state;
    refresh();
}
void Corps::record_change(const Json& change) {
    changes_.insert(change.at("path").get<std::string>());
    log_->append("file_mutation", change);
    refresh();
}
Json Corps::authorize(const std::string& name, const Json& args) {
    const auto saved = state_;
    // Cancelled inbox reviews can return directly to the prompt. Restore the
    // state before the caller drains pending approvals and publishes a snapshot.
    struct Restore {
        CorpsState& state;
        CorpsState previous;
        ~Restore() { state = previous; }
    } restore{state_, saved};
    return gate_.authorize(
        name, args, meta_.value("task", ""), *log_, [this] { check(); },
        [this] { transition(CorpsState::Auditing); },
        [this] { transition(CorpsState::AwaitingApproval); },
        [this, saved] { transition(saved); });
}
bool Corps::decide(const std::string& id, const std::string& decision, const std::string& note) {
    return approvals_.decide(
        id, decision, note, [this](const Json& ev) { emit(ev); }, [this] { refresh(); });
}
void Corps::close_pending(const std::string& actor) {
    approvals_.close_actor(
        actor, *log_, [this](const Json& ev) { emit(ev); }, [this] { refresh(); });
}

Json Corps::switch_route(const Json& req) {
    auto role = req.at("role").get<std::string>();
    if (role != "commander" && role != "executor")
        throw Error("role must be commander or executor");
    auto before = cfg_.active(role);
    auto name = req.value("profile", before.name);
    if (req.at("op") == "set_reasoning" && req.contains("profile"))
        throw Error("use switch_model to change profile");
    if (req.at("op") == "switch_model" && !req.contains("profile")) throw Error("missing profile");
    bool explicit_level = req.contains("reasoning_level");
    if (!explicit_level && (req.value("op", "") == "set_reasoning" || !req.contains("profile")))
        throw Error("missing reasoning_level");
    if (explicit_level &&
        (!req.at("reasoning_level").is_string() || req.at("reasoning_level") == ""))
        throw Error("expected reasoning level ID");
    auto level = req.value("reasoning_level", "");
    cfg_.choose(role, name, level);
    auto after = cfg_.active(role);
    bool adjusted = !explicit_level && before.level() != after.level();
    Json payload = {{"role", role},
                    {"previous_profile", before.name},
                    {"previous_level", before.level()},
                    {"profile", after.name},
                    {"reasoning_level", after.level()},
                    {"adjusted", adjusted}};
    log_->append("model_switch", payload, nullptr, &after);
    std::cerr << "\n  " << role << "  " << after.name << " (" << after.reasoning_level.value_or("-")
              << ")" << (adjusted ? "  已自动对齐新模型的思考等级" : "") << "\n";
    refresh();
    if (interactive_) render_status(meta_);
    payload["routing"] = meta_.at("routing");
    return payload;
}
Json Corps::control(const Json& req) {
    auto op = req.at("op").get<std::string>();
    if (op == "snapshot") return meta_;
    if (op == "tail_turns")
        return {{"turns", tail_turns(log_->events(), std::clamp(req.value("limit", 5), 1, 50))}};
    if (op == "changes" || op == "file_changes")
        return {{"changes", journal_view(cfg_.paths, opt_.id, 40)}};
    if (op == "switch_model" || op == "set_reasoning") return switch_route(req);
    if (op == "resolve_approval") {
        auto id = req.at("approval_id").get<std::string>();
        if (!decide(id, req.at("decision"), cfg_.clean(req.value("note", ""))))
            throw Error("approval is already resolved or unknown");
        return {{"approval_id", id}, {"resolved", true}};
    }
    if (op == "send_msg") {
        auto message = req;
        cfg_.scrub(message);
        auto id = enqueue(cfg_.paths.run, opt_.id, message);
        return {{"queued", true}, {"id", id}, {"online", true}, {"to", opt_.id}};
    }
    if (op == "control") {
        auto action = req.at("action").get<std::string>();
        if (action == "pause") {
            paused_ = true;
            if (busy_) interrupted = 1;
        } else if (action == "resume") {
            if (state_ == CorpsState::Halted) throw Error("use kilncode resume after a halt");
            paused_ = false;
            if (!busy_) interrupted = 0;
        } else if (action == "abort_tool") {
            if (busy_) {
                interrupted = 1;
            } else if (!approvals_.empty()) {
                // An idle inbox approval precedes the new turn. Reject it so that the
                // message is consumed and does not immediately prompt a second time.
                decide(approvals_.first_pending_id(), "reject", "cancelled");
            } else {
                throw Error("no active task");
            }
        } else if (action == "shutdown" && opt_.headless) {
            stop_ = true;
            interrupted = 1;
        } else
            throw Error("unknown control action");
        refresh();
        return {{"status", meta_.at("status")}, {"action", action}};
    }
    throw Error("unknown control operation");
}

void Corps::pulse() {
    if (watching_) return;
    watching_ = true;
    struct Exit {
        bool& value;
        ~Exit() { value = false; }
    } exit{watching_};
    if (server_) {
        server_->tick([this](const Json& req) { return control(req); });
        if (!approvals_.empty())
            approvals_.poll_console([this](const Json& ev) { emit(ev); }, [this] { refresh(); });
    }
    if (Clock::now() >= next_check_) {
        next_check_ = Clock::now() + std::chrono::milliseconds(100);
        plugins_.reap();
        if (!unit_.active()) {
            try {
                gather_mail();
                last_mail_error_.clear();
            } catch (const std::exception& e) {
                if (busy_) throw;
                auto msg = cfg_.clean(e.what());
                if (msg != last_mail_error_) {
                    last_mail_error_ = msg;
                    std::cerr << "  收件箱读取异常  " << printable(msg) << "\n";
                }
            }
        }
    }
}

void Corps::check() {
    if (unit_.active()) {
        pollfd channel{unit_.channel, 0, 0};
        if (poll(&channel, 1, 0) > 0 && (channel.revents & (POLLHUP | POLLERR | POLLNVAL)))
            throw Cancelled("commander disconnected");
    }
    pulse();
    if (interrupted || terminating || paused_ || stop_)
        throw Cancelled(paused_ ? "paused" : "interrupted");
}

void Corps::finish() {
    if (unit_.active()) return;
    approvals_.clear_all();
    meta_["online"] = false;
    meta_["pid"] = 0;
    meta_["active_units"] = Json::array();
    refresh(false);
    emit({{"type", "offline"}, {"corps_id", opt_.id}, {"status", meta_.at("status")}});
}
} // namespace kilncode
