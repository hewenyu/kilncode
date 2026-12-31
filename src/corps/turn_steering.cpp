#include "corps/commander.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <iostream>

namespace kilncode {

void Corps::shell_output(std::string_view chunk) {
    if (unit_.active()) return;
    if (auto* screen = SessionScreen::current()) screen->update_tool_preview(chunk);
}

bool Corps::has_pending_steer() const {
    if (unit_.active()) return false;
    return !rpc_steers_.empty() || (terminal_ && terminal_->has_pending_steer());
}

bool Corps::consume_steering(bool before_tools, bool stream_preempt) {
    if (unit_.active()) return false;
    bool injected = false;
    auto inject = [&](std::string steering) {
        steering = cfg_.clean(trim(steering));
        if (steering.empty()) return;
        log_->append("context_note", {{"source", "user_steering"}, {"text", steering}});
        const char* suffix = stream_preempt ? "（将在下一推理步生效）: "
                             : before_tools ? "（已拦截待执行工具）: "
                                            : ": ";
        std::cerr << "  ↳ 已注入补充指令" << suffix << one_line(steering, 120) << "\n";
        injected = true;
    };
    while (!rpc_steers_.empty()) {
        auto next = std::move(rpc_steers_.front());
        rpc_steers_.pop_front();
        inject(std::move(next));
    }
    if (terminal_) {
        terminal_->drain_tool_typeahead();
        const bool steer_only = before_tools || stream_preempt;
        while (auto next = terminal_->take_queued(steer_only, /*echo_prompt=*/false)) {
            inject(std::move(*next));
        }
    }
    return injected;
}

void Corps::skip_remaining_calls_for_steering(
    const Json& calls, size_t from_index, const ModelProfile& used,
    const std::function<void(const std::string&, const Json&, const std::string&,
                             const std::string&, const Json&)>& track) {
    auto* view = SessionScreen::current();
    for (size_t j = from_index; j < calls.size(); ++j) {
        const auto& item = calls.at(j);
        const auto name = item.value("name", "");
        const auto& args = item.at("arguments");
        std::string target;
        if (!unit_.active()) {
            for (auto field : {"pattern", "glob", "path", "command", "cmd", "to", "corps_id"}) {
                if (args.contains(field) && args.at(field).is_string() &&
                    !args.at(field).get_ref<const std::string&>().empty()) {
                    target = cfg_.clean(args.at(field).get<std::string>());
                    break;
                }
            }
            if (target.empty() && args.contains("session_id") &&
                args.at("session_id").is_number_integer()) {
                target = "#" + std::to_string(args.at("session_id").get<int64_t>());
            }
        }
        Json details = {
            {"call_id", item.at("id")},
            {"name", name},
            {"status", "skipped_by_steering"},
            {"content",
             "Skipped before execution because the user sent a mid-turn steering instruction. "
             "Follow the new user instruction immediately without executing the superseded call."},
            {"duration_ms", 0},
            {"changed", false}};
        log_->append("tool_result", details, nullptr, &used);
        track(name, args, "skipped_by_steering", item.at("id"), details);
        if (view) view->finish_tool(name, target, details);
    }
}

void Corps::record_step_metrics(Json& out_payload, int64_t attempt_wall_start_ms) {
    auto& timing = telemetry_.timing;
    if (timing.request_sent_ms <= 0) timing.request_sent_ms = attempt_wall_start_ms;
    if (telemetry_.attempt_started != LiveTelemetry::TimePoint{}) {
        auto done_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           Clock::now() - telemetry_.attempt_started)
                           .count();
        timing.response_done_ms = done_ms >= 0 ? done_ms : 0;
    }
    Json t = Json::object();
    if (timing.request_sent_ms > 0) t["request_sent_ms"] = timing.request_sent_ms;
    if (timing.first_byte_ms >= 0) t["ttfb_ms"] = timing.first_byte_ms;
    if (timing.first_thinking_ms >= 0) t["first_thinking_ms"] = timing.first_thinking_ms;
    if (timing.first_visible_text_ms >= 0)
        t["first_visible_text_ms"] = timing.first_visible_text_ms;
    if (timing.first_tool_arg_ms >= 0) t["first_tool_arg_ms"] = timing.first_tool_arg_ms;
    if (timing.thinking_ms > 0) t["thinking_ms"] = timing.thinking_ms;
    if (timing.response_done_ms >= 0) t["stream_ms"] = timing.response_done_ms;
    if (!t.empty()) out_payload["timing"] = std::move(t);
    if (!unit_.active()) {
        if (auto* screen = SessionScreen::current()) screen->record_step_timing(timing);
    }
}

void Corps::render_interrupted_delivery(const std::string& status_label) const {
    if (!unit_.active() && delivery_.has_activity(changes_))
        std::cerr << delivery_.render_interrupted(cfg_, changes_, cache_rate_, status_label);
}

void Corps::halt(const std::string& reason) {
    tools_.terminate_pty_sessions(/*graceful=*/true);
    close_pending(actor_);
    approvals_.clear_console();
    meta_["last_error"] = reason;
    meta_["tool"] = "";
    if (!unit_.active()) {
        log_->append("corps_halted", {{"reason", reason}, {"attempts", cfg_.attempts}});
        transition(CorpsState::Halted);
        std::cerr << "\n\033[1;31m  HALTED  " << actor_ << "  " << printable(reason) << "\033[0m\n"
                  << "  kilncode resume " << actor_ << "\n";
        render_interrupted_delivery("已暂停");
    }
}

} // namespace kilncode
