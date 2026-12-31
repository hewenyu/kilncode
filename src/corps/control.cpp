#include "corps/commander.hpp"
#include "ops/history.hpp"
#include "swarm/swarm_board.hpp"
#include "tui/screen.hpp"
#include "tui/terminal.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iostream>
#include <poll.h>
#include <sstream>

namespace kilncode {
void show_levels(const Settings& settings, const std::string& role);

const std::vector<MenuItem>& slash_commands() {
    static const std::vector<MenuItem> items = {
        {"/model", "/model [角色|模型] [强度]", "选择主力与执行模型、推理强度"},
        {"/provider", "/provider [提供商]", "选择提供商、添加地址或更新密钥"},
        {"/effort", "/effort [强度]", "调整推理强度"},
        {"/rollback", "/rollback [轮次]", "撤销文件改动"},
        {"/compact", "/compact", "压缩上下文"},
        {"/clear", "/clear", "清屏并开始新对话，保留历史和文件"},
        {"/swarm", "/swarm <目标>", "并行派工"},
        {"/help", "/help", "查看命令与用法"},
        {"/window", "/window [角色]", "按模型设置上下文窗口与自动压缩比例"},
        {"/status", "/status [代号]", "查看会话状态"},
        {"/models", "/models", "查看所有候选模型"},
        {"/use", "/use <角色> <配置> [强度]", "切换指挥官或执行者模型"},
        {"/corps", "/corps [--all]", "列出兵团和战情板"},
        {"/msg", "/msg <代号> <留言>", "发送留言"},
        {"/urgent", "/urgent <代号> <指令>", "紧急协作"},
        {"/inbox", "/inbox", "查看收件箱"},
        {"/post", "/post <消息>", "向战情板发布消息"},
        {"/board", "/board", "查看战情板"},
        {"/boards", "/boards [--all]", "只读查看公开的无指挥官蜂群看板"},
        {"/claim", "/claim <路径…>", "声明防区"},
        {"/plugins", "/plugins", "列出插件"},
        {"/skills", "/skills", "列出工作区技能"},
        {"/reload", "/reload", "重新加载插件"},
        {"/context", "/context [步骤]", "查看模型输入"},
        {"/show", "/show", "查阅会话历史"},
        {"/journal", "/journal [代号]", "只读查看文件变更"},
        {"/stats", "/stats", "查看使用情况"},
        {"/scripts", "/scripts [关键词]", "查看历史脚本"},
        {"/candidates", "/candidates", "发现重复的操作"},
        {"/forge", "/forge [--skill] <哈希> <名称>", "生成插件或技能"},
        {"/pause", "/pause [代号]", "暂停执行"},
        {"/resume", "/resume [代号]", "解除暂停"},
        {"/abort", "/abort <代号>", "中止当前操作"},
        {"/clean", "/clean <代号> | /clean --all", "清理本工作区离线历史，批量需确认"},
        {"/exit", "/exit", "退出会话"},
        {"/quit", "/quit", "退出会话"},
    };
    return items;
}

void Corps::emit(const Json& event) {
    if (unit_.active()) {
        auto type = event.value("type", "");
        if (type == "model_request" || type == "session_meta" || type == "assistant_output" ||
            type == "user_input" || type == "approval_resolved")
            return;
        write_all_bounded(unit_.channel, dump(event) + "\n", 10000, true);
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
        if (!notify) return;
        const bool running_tool = state_ == CorpsState::ToolRunning;
        Json state = {{"type", "unit_state"},
                      {"actor", actor_},
                      {"status", status},
                      {"context_tokens", log_->tokens()},
                      {"output_tokens", telemetry_.total_output_tokens()},
                      {"tok_s", telemetry_.tok_s},
                      {"cache_pct", telemetry_.cache_pct},
                      {"phase", running_tool ? "tool" : stream_phase_name(telemetry_.phase)},
                      {"retry_sec", running_tool ? 0 : telemetry_.retry_sec}};
        // tool_call events for the whole batch precede execution. Only the
        // dispatch transition identifies which tool is actually running.
        if (running_tool) {
            auto name = meta_.value("tool", "");
            state["tool"] = identifier(name) ? cfg_.clean(name) : "?";
            if (name == "read_file" || name == "edit_file")
                state["path"] = one_line(cfg_.clean(meta_.value("tool_path", "")), 256);
        }
        telemetry_.last_unit_emit = Clock::now();
        emit(state);
        return;
    }
    meta_["revision"] = meta_.value("revision", uint64_t{}) + 1;
    meta_["updated_ms"] = now_ms();
    meta_["status"] = status;
    auto active_profile = cfg_.active(role_);
    uint64_t ctx_used = log_->tokens();
    if (telemetry_.live_input_tokens > 0)
        ctx_used = std::max<uint64_t>(ctx_used, static_cast<uint64_t>(telemetry_.live_input_tokens));
    meta_["context"] = {{"used", ctx_used},
                        {"resident_events", log_->events().size()},
                        {"limit", active_profile.context_limit},
                        {"compact_ratio", active_profile.compact_ratio}};
    meta_["routing"] = cfg_.routing();
    meta_["session_windows"] = cfg_.session_windows;
    meta_["changes"] = changes_;
    meta_["seq"] = log_->seq();
    meta_["mail_cursor"] = mail_cursor_;
    meta_["board_cursor"] = board_cursor_;
    meta_["wave"] = wave_;
    meta_["pending_approvals"] = approvals_.pending_array();
    atomic_json(cfg_.paths.meta(opt_.id), meta_, true);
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

Json Corps::switch_route(const Json& req, bool announce) {
    if (!cfg_.configured()) throw Error("请先用 /provider 配置模型。");
    auto role = req.at("role").get<std::string>();
    if (role != "commander" && role != "executor")
        throw Error("role must be commander or executor");
    auto before = cfg_.active(role);
    if (req.contains("expected_profile") && req.at("expected_profile") != before.name)
        throw Error("当前模型已变更，请核对模型和推理强度后重试。");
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
    if (announce)
        std::cerr << "\n  " << (role == "commander" ? "主力模型" : "执行模型")
                  << "  " << after.name << " (" << after.reasoning_level.value_or("-")
                  << ") · 仅本次会话" << (adjusted ? " · 已自动对齐新模型的思考等级" : "") << "\n";
    if (announce && interactive_ && role == "commander") {
        if (auto key = cfg_.missing_key(after); !key.empty())
            std::cerr << "  未设置 " << key << " · 输入 /provider 更新 API 密钥。\n";
    }
    refresh();
    payload["routing"] = meta_.at("routing");
    return payload;
}
Json Corps::control(const Json& req) {
    auto op = req.at("op").get<std::string>();
    if (req.contains("target_session_id") && req.at("target_session_id") != opt_.session_id)
        throw Error("session changed: " + opt_.id);
    if (op == "snapshot") return meta_;
    if (op == "tail_turns")
        return {{"turns", log_->recent_turns(std::clamp(req.value("limit", 5), 1, 50))}};
    if (op == "changes") {
        try {
            return {{"changes", journal_view(cfg_.paths, opt_.id, 40)}};
        } catch (const JournalBusy&) {
            return {{"busy", true}, {"changes", Json::array()}};
        }
    }
    if (op == "switch_model" || op == "set_reasoning") return switch_route(req, false);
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
    if (op == "steer") {
        if (!req.contains("content") || !req.at("content").is_string())
            throw Error("steer requires non-empty content");
        const auto& raw = req.at("content").get_ref<const std::string&>();
        if (raw.size() > 32 * 1024) throw Error("steer content exceeds 32 KiB");
        auto text = cfg_.clean(trim(raw));
        if (text.empty()) throw Error("steer requires non-empty content");
        if (!busy_ || paused_)
            return {{"ok", false}, {"error", "corps is idle; no active turn to steer"}};
        if (rpc_steers_.size() >= 16) throw Error("steering queue is full");
        rpc_steers_.push_back(std::move(text));
        return {{"ok", true}, {"queued", true}, {"mode", "mid_turn_steer"}};
    }
    if (op == "control") {
        auto action = req.at("action").get<std::string>();
        if (action == "pause") {
            paused_ = true;
            if (busy_) interrupted = 1;
        } else if (action == "resume") {
            paused_ = false;
            if (!busy_) interrupted = 0;
        } else if (action == "abort_tool") {
            if (busy_ || state_ == CorpsState::Auditing) {
                interrupted = 1;
            } else if (!approvals_.empty()) {
                // An idle inbox approval precedes the new turn. Reject it so that the
                // message is consumed and does not immediately prompt a second time.
                decide(approvals_.first_pending_id(), "reject", "cancelled");
            } else {
                throw Error("no active task");
            }
        } else if (action == "shutdown") {
            if (!opt_.headless) throw Error("shutdown is only available for background sessions");
            stop_ = true;
            interrupted = 1;
        } else
            throw Error("unknown control action");
        refresh();
        return {{"status", meta_.at("status")}, {"action", action}};
    }
    throw Error("unknown control operation");
}

void Corps::pulse(const std::function<void()>& before_snapshot) {
    if (watching_) return;
    watching_ = true;
    struct Exit {
        bool& value;
        ~Exit() { value = false; }
    } exit{watching_};
    if (server_) {
        server_->tick([this, &before_snapshot](const Json& req) {
            if (before_snapshot && req.at("op") == "snapshot") before_snapshot();
            return control(req);
        });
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
                auto msg = cfg_.clean(e.what());
                if (msg != last_mail_error_) {
                    last_mail_error_ = msg;
                    std::cerr << "  收件箱读取异常  " << printable(msg) << "\n";
                }
            }
        }
    }
    if (terminal_) terminal_->refresh_screen();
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
    tools_.terminate_pty_sessions(/*graceful=*/false);
    if (unit_.active()) return;
    approvals_.clear_all();
    meta_["online"] = false;
    meta_["pid"] = 0;
    meta_["active_units"] = Json::array();
    refresh(false);
    emit({{"type", "offline"}, {"corps_id", opt_.id}, {"status", meta_.at("status")}});
}

TelemetrySnapshot Corps::telemetry_snapshot() const {
    int context_pct = -1;
    if (cfg_.configured()) {
        const auto m = cfg_.active(role_);
        if (m.context_limit > 0) {
            uint64_t used = log_->tokens();
            if (telemetry_.live_input_tokens > 0)
                used = std::max<uint64_t>(used, static_cast<uint64_t>(telemetry_.live_input_tokens));
            used = std::min<uint64_t>(used, m.context_limit);
            context_pct = static_cast<int>((used * 100 + m.context_limit / 2) / m.context_limit);
            context_pct = std::clamp(context_pct, 0, 100);
        }
    }
    return telemetry_.snapshot(context_pct, cfg_.mode());
}

void Corps::on_stream_progress(const StreamProgress& p, const ModelProfile& used) {
    const auto now = Clock::now();
    auto rel_ms = [&]() -> int64_t {
        if (telemetry_.attempt_started == LiveTelemetry::TimePoint{}) return -1;
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now - telemetry_.attempt_started)
                      .count();
        return ms >= 0 ? ms : 0;
    };
    auto append_utf8_capped = [](std::string& dst, std::string_view src, size_t max_bytes) {
        if (src.empty() || dst.size() >= max_bytes) return;
        size_t take = std::min(src.size(), max_bytes - dst.size());
        if (take < src.size())
            while (take > 0 && (static_cast<unsigned char>(src[take]) & 0xc0) == 0x80) --take;
        dst.append(src.data(), take);
    };
    auto update_rate = [&] {
        if (!telemetry_.has_delta) return;
        double elapsed = std::chrono::duration<double>(now - telemetry_.first_delta_at).count();
        if (elapsed < 0.05) return;
        double out_tok = static_cast<double>(telemetry_.step_output_exact >= 0
                                                 ? telemetry_.step_output_exact
                                                 : telemetry_.step_output_est);
        double rate = std::round((out_tok / elapsed) * 10.0) / 10.0;
        if (std::isfinite(rate) && rate >= 0.0) telemetry_.tok_s = rate;
    };
    if ((p.kind == StreamProgress::Kind::Phase || p.kind == StreamProgress::Kind::Delta ||
         p.kind == StreamProgress::Kind::Usage) &&
        telemetry_.timing.first_byte_ms < 0) {
        if (auto ms = rel_ms(); ms >= 0) telemetry_.timing.first_byte_ms = ms;
    }
    if (p.kind == StreamProgress::Kind::Phase) {
        bool target_changed = false;
        if (p.phase == StreamPhase::PreparingTool) {
            if (telemetry_.timing.first_tool_arg_ms < 0)
                if (auto ms = rel_ms(); ms >= 0) telemetry_.timing.first_tool_arg_ms = ms;
            if (!p.tool_target.empty() &&
                (telemetry_.tool_name != p.tool_name || telemetry_.tool_target.empty() ||
                 telemetry_.tool_target != p.tool_target)) {
                telemetry_.tool_target = p.tool_target;
                target_changed = true;
            } else if (telemetry_.tool_name != p.tool_name && p.tool_target.empty()) {
                target_changed = !telemetry_.tool_target.empty();
                telemetry_.tool_target.clear();
            }
        } else if (!telemetry_.tool_target.empty()) {
            telemetry_.tool_target.clear();
            target_changed = true;
        }
        bool changed = telemetry_.phase != p.phase || telemetry_.tool_name != p.tool_name ||
                       target_changed;
        if (p.phase == StreamPhase::Thinking) {
            if (telemetry_.timing.first_thinking_ms < 0)
                if (auto ms = rel_ms(); ms >= 0) telemetry_.timing.first_thinking_ms = ms;
            if (!telemetry_.in_thinking) {
                telemetry_.in_thinking = true;
                telemetry_.thinking_started = now;
            }
        } else if (telemetry_.in_thinking) {
            auto extra = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - telemetry_.thinking_started)
                             .count();
            if (extra > 0) {
                telemetry_.thinking_ms += extra;
                telemetry_.timing.thinking_ms += extra;
            }
            telemetry_.in_thinking = false;
            telemetry_.thinking_started = {};
            if (!unit_.active() && p.phase != StreamPhase::Retrying && telemetry_.thinking_ms > 0) {
                if (auto* screen = SessionScreen::current())
                    screen->record_thinking(telemetry_.thinking_ms);
                telemetry_.thinking_ms = 0;
            }
        }
        telemetry_.phase = p.phase;
        telemetry_.tool_name = p.tool_name;
        if (p.phase != StreamPhase::Retrying) {
            telemetry_.retry_attempt = 0;
            telemetry_.retry_max = 0;
            telemetry_.retry_sec = 0;
            telemetry_.retry_reason.clear();
        }
        if (changed) {
            if (unit_.active())
                refresh(true);
            else if (auto* screen = SessionScreen::current())
                screen->refresh();
        }
    } else if (p.kind == StreamProgress::Kind::Delta) {
        if (p.is_visible_text && telemetry_.timing.first_visible_text_ms < 0)
            if (auto ms = rel_ms(); ms >= 0) telemetry_.timing.first_visible_text_ms = ms;
        if (!telemetry_.has_delta) {
            telemetry_.has_delta = true;
            telemetry_.first_delta_at = now;
        }
        int64_t est = p.delta_tokens_est > 0
                          ? static_cast<int64_t>(p.delta_tokens_est)
                          : static_cast<int64_t>((p.delta_bytes + 3) / 4);
        telemetry_.step_output_est += est;
        update_rate();
        if (unit_.active() && now - telemetry_.last_unit_emit >= std::chrono::seconds(1))
            refresh(true);
    } else if (p.kind == StreamProgress::Kind::Usage) {
        bool updated = false;
        if (p.input_tokens > 0) {
            telemetry_.live_input_tokens = p.input_tokens;
            if (p.cached_tokens >= 0 && p.cached_tokens <= p.input_tokens) {
                int pct = static_cast<int>((p.cached_tokens * 100 + p.input_tokens / 2) /
                                           p.input_tokens);
                telemetry_.cache_pct = std::clamp(pct, 0, 100);
                if (interactive_) {
                    cache_profile_ = used.name;
                    cache_rate_ = std::to_string(telemetry_.cache_pct) + "%";
                }
            }
            if (!unit_.active()) {
                meta_["context"] = {{"used", static_cast<uint64_t>(p.input_tokens)},
                                    {"resident_events", log_->events().size()},
                                    {"limit", used.context_limit},
                                    {"compact_ratio", used.compact_ratio}};
            }
            updated = true;
        }
        if (p.output_tokens >= 0) {
            telemetry_.step_output_exact = p.output_tokens;
            update_rate();
            updated = true;
        }
        if (updated) {
            if (unit_.active())
                refresh(true);
            else if (auto* screen = SessionScreen::current())
                screen->refresh();
        }
    } else if (p.kind == StreamProgress::Kind::RetryWait) {
        if (telemetry_.in_thinking) {
            telemetry_.in_thinking = false;
            telemetry_.thinking_started = {};
            telemetry_.thinking_ms = 0;
        }
        telemetry_.timing.thinking_ms = 0;
        telemetry_.tool_target.clear();
        bool phase_changed = telemetry_.phase != StreamPhase::Retrying;
        telemetry_.phase = StreamPhase::Retrying;
        telemetry_.retry_attempt = p.attempt;
        telemetry_.retry_max = p.max_attempts;
        int sec = p.remaining_ms > 0 ? (p.remaining_ms + 999) / 1000 : 0;
        bool sec_changed = sec != telemetry_.retry_sec;
        telemetry_.retry_sec = sec;
        telemetry_.retry_reason = one_line(cfg_.clean(p.reason), 120);
        if (unit_.active()) {
            if (phase_changed ||
                (sec_changed && now - telemetry_.last_unit_emit >= std::chrono::seconds(1)))
                refresh(true);
        } else if (auto* screen = SessionScreen::current()) {
            if (phase_changed) screen->record_reasoning_tokens(0);
            if (phase_changed || sec_changed) screen->refresh();
        }
    }
    if (!unit_.active() && p.reasoning_tokens > 0) {
        if (auto* screen = SessionScreen::current())
            screen->record_reasoning_tokens(p.reasoning_tokens);
    }
    if (!p.reasoning_summary.empty() || p.reasoning_summary_break) {
        if (!p.reasoning_summary.empty())
            append_utf8_capped(telemetry_.reasoning_summary, p.reasoning_summary, 2048);
        if (!unit_.active()) {
            if (auto* screen = SessionScreen::current())
                screen->record_reasoning_summary(p.reasoning_summary, p.reasoning_summary_break);
        }
    }
}

std::string Corps::toggle_permission_mode() {
    if (cfg_.permission == PermissionMode::Full) {
        cfg_.set_permission("auto");
        meta_["permission_mode"] = cfg_.mode();
        refresh();
        return "已切换至 auto 模式（需审批确认）";
    }
    if (auto_locked_) return "已锁定 auto 模式（全局配置或 --mode auto），无法降级为 full";
    cfg_.set_permission("full");
    meta_["permission_mode"] = cfg_.mode();
    refresh();
    return "已切换至 full 模式（自动执行）";
}

namespace {
std::string next_word(std::istringstream& in) {
    std::string word;
    in >> word;
    return word;
}
std::string rest_line(std::istringstream& in) {
    std::string line;
    std::getline(in, line, '\0');
    return trim(line);
}
template <class T>
T parse_positive_uint(const std::string& arg, const std::string& error_msg) {
    if (arg.empty() || arg.find_first_not_of("0123456789") != arg.npos) throw Error(error_msg);
    T value = 0;
    auto [ptr, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    if (ec != std::errc{} || ptr != arg.data() + arg.size() || value < 1) throw Error(error_msg);
    return value;
}
} // namespace

void Corps::reset_conversation() {
    // Keep the workspace, routing, mailbox cursors and wave numbering. No old
    // model observations, including read-before-edit records, carry over.
    tools_.terminate_pty_sessions(/*graceful=*/true);
    turn_id_ = 0;
    files_.turn_id = 0;
    files_.forget_reads();
    changes_.clear();
    cache_rate_.clear();
    cache_profile_.clear();
    telemetry_.reset_turn();
    meta_.erase("turn_id");
    meta_.update({{"task", ""}, {"label", ""}, {"summary", ""}, {"last_error", ""},
                  {"tool", ""}, {"swarm", false}, {"unfinished", false},
                  {"changes", Json::array()}, {"last_units", Json::array()}});
}

bool Corps::command(const std::string& line) {
    if (line != "clear" && !line.starts_with('/') && !line.starts_with('@')) return false;
    std::istringstream input(line);
    auto cmd = next_word(input);
    if (cmd == "/help") {
        std::map<std::string_view, const MenuItem*> by_cmd;
        for (const auto& item : slash_commands()) by_cmd[item.value] = &item;
        struct Group {
            const char* title;
            std::initializer_list<const char*> cmds;
            const char* extra;
        };
        static const Group groups[] = {
            {"日常常用（80% 场景）· 日常与模型",
             {"/model", "/provider", "/effort", "/rollback", "/compact", "/clear", "/swarm", "/help"},
             "    /effort commander|executor [强度]    查看或调整对应角色\n"},
            {"蜂群与协作", {"/corps", "/boards", "/board", "/post", "/claim", "/msg", "/urgent", "/inbox"},
             "    @代号 指令    普通协作\n"},
            {"上下文与检查", {"/window", "/models", "/use", "/status", "/context", "/show", "/stats", "/scripts", "/candidates"}, nullptr},
            {"文件与插件", {"/journal", "/plugins", "/skills", "/reload", "/forge", "/clean"}, nullptr},
            {"调度与退出", {"/pause", "/resume", "/abort", "/exit", "/quit"}, nullptr},
        };
        for (const auto& g : groups) {
            std::cerr << "\n  " << g.title << "\n";
            for (const char* key : g.cmds)
                if (auto it = by_cmd.find(key); it != by_cmd.end())
                    std::cerr << "    " << it->second->label << "    " << it->second->description << "\n";
            if (g.extra) std::cerr << g.extra;
        }
    } else if (cmd == "/window") {
        auto role = next_word(input);
        if ((!role.empty() && role != "commander" && role != "executor") || !next_word(input).empty())
            throw Error("用法 /window [commander|executor]");
        pick_route(cmd, role);
    } else if (cmd == "/model" || cmd == "/provider" || cmd == "/effort") {
        auto value = next_word(input);
        if (value.empty()) {
            pick_route(cmd);
            return true;
        }
        std::string role = "commander";
        Json req = {{"op", "switch_model"}};
        if (cmd == "/effort") {
            if (value == "commander" || value == "executor") {
                role = value;
                value = next_word(input);
                if (value.empty()) {
                    show_levels(cfg_, role);
                    return true;
                }
            }
            req["op"] = "set_reasoning";
            req["reasoning_level"] = value;
        } else {
            if (cmd == "/model" && (value == "commander" || value == "executor")) {
                role = value;
                value = next_word(input);
                if (value.empty()) {
                    pick_route(cmd, role);
                    return true;
                }
            }
            const auto provider = cmd == "/provider" ? value : "";
            const auto model = cmd == "/provider" ? next_word(input) : value;
            req["profile"] = cfg_.resolve_model(role, provider, model);
            if (auto effort = next_word(input); !effort.empty()) req["reasoning_level"] = effort;
        }
        if (!next_word(input).empty()) throw Error("unexpected routing argument");
        req["role"] = role;
        switch_route(req);
    } else if (cmd == "/models") {
        if (!cfg_.configured()) {
            std::cerr << "  尚未配置模型 · /provider 配置服务\n";
            return true;
        }
        for (auto role : {"commander", "executor"}) {
            std::cerr << role << "\n";
            for (const auto& item : cfg_.choices(role))
                std::cerr << "  " << printable(item.value("profile", "")) << "  "
                          << printable(item.value("model", "")) << "  "
                          << printable(dump(item.at("levels"))) << "\n";
        }
    } else if (cmd == "/use") {
        const auto role = next_word(input);
        Json req = {{"op", "switch_model"}, {"role", role}, {"profile", next_word(input)}};
        if (auto level = next_word(input); !level.empty()) req["reasoning_level"] = level;
        if (!next_word(input).empty()) throw Error("unexpected routing argument");
        switch_route(req);
    } else if (cmd == "/clear" || cmd == "clear") {
        if (!next_word(input).empty()) throw Error("用法 /clear");
        if (terminal_->has_queued())
            throw Error("请先取回排队消息 · Shift+← 或 Alt+↑");
        auto pending = log_->clear_context();
        reset_conversation();
        refresh();
        std::string notice = "已开始新对话";
        if (pending) notice += " · 已保留 " + std::to_string(pending) + " 条待发送的协作消息";
        terminal_->clear_screen(notice + " · /show 可查看历史");
    } else if (cmd == "/compact") {
        std::cerr << (log_->compact(true) ? "已追加压缩锚点。" : "还没有可压缩的对话。") << "\n";
        refresh();
        render_status(meta_);
    } else if (cmd == "/reload" || cmd == "/plugins") {
        if (cmd == "/reload") plugins_.reload();
        const auto plugins = plugins_.list();
        std::cerr << "插件 · " << plugins.size() << " 个\n";
        for (const auto& item : plugins) {
            std::cerr << "  " << one_line(item.value("name", "")) << "  " << item.at("source").get<std::string>()
                      << " · " << one_line(item.value("kind", "")) << " · " << one_line(item.value("mode", ""));
            if (item.at("pid") != 0) std::cerr << "  PID " << item.at("pid");
            std::cerr << "\n";
        }
    } else if (cmd == "/boards") {
        auto arg = next_word(input);
        if ((!arg.empty() && arg != "--all") || !next_word(input).empty())
            throw Error("用法 /boards [--all]");
        size_t omitted = 0;
        auto raw_rows = discover_swarms(cfg_.paths, arg == "--all", /*reap=*/false, &omitted);
        size_t shown = 0;
        for (const auto& row : raw_rows) {
            try {
                print_board_line(
                    sanitize_swarm_public(row, &cfg_, 5, /*include_pending_ids=*/false));
                ++shown;
            } catch (const Json::exception&) {
                ++omitted;
            }
        }
        if (!shown) std::cout << "没有无指挥官蜂群看板。\n";
        if (omitted)
            std::cerr << "  已跳过 " << omitted << " 条损坏的蜂群看板记录。\n";
    } else if (cmd == "/corps" || cmd == "/board") {
        if (cmd == "/corps") {
            auto arg = next_word(input);
            if ((!arg.empty() && arg != "--all") || !next_word(input).empty())
                throw Error("用法 /corps [--all]");
            show_status(discover(cfg_.paths, arg == "--all"), false);
        } else if (!next_word(input).empty()) {
            throw Error("用法 /board");
        }
        auto board = lines(cfg_.paths.space / "blackboard.jsonl");
        if (board.size() > 8) board.erase(board.begin(), board.end() - 8);
        for (auto& entry : board)
            std::cout << "  @" << printable(cfg_.clean(entry.value("actor", ""))) << "  "
                      << printable(one_line(cfg_.clean(entry.value("content", "")), 300)) << "\n";
    } else if (cmd == "/status") {
        auto id = next_word(input);
        if (!next_word(input).empty()) throw Error("用法 /status [代号]");
        show_status(Json::array({id.empty() ? meta_ : find_corps(cfg_.paths, id)}), false);
    } else if (cmd == "/post") {
        post_board(rest_line(input));
        std::cerr << "已发送到战情板。\n";
    } else if (cmd == "/claim") {
        auto globs = Json::array();
        for (std::string pattern; input >> pattern;) {
            if (pattern == "-") continue;
            if (pattern.starts_with('/') || pattern.find("..") != pattern.npos)
                throw Error("use a relative glob");
            globs.push_back(pattern);
        }
        auto note = "防区变更 " + dump(globs);
        post_board(note, "territory");
        meta_["territory"] = globs;
        refresh();
        std::cerr << printable(note) << "\n";
    } else if (cmd.starts_with('@') || cmd == "/urgent" || cmd == "/msg") {
        auto to = cmd.starts_with('@') ? cmd.substr(1) : next_word(input);
        auto result = send(to, rest_line(input), cmd == "/urgent" ? "urgent" : "normal",
                           cmd == "/msg" ? "note" : "instruction");
        std::cerr << "  → @" << printable(to)
                  << (result.at("online") == true ? " 已送达" : " 离线，已排队") << "\n";
    } else if (cmd == "/inbox") {
        if (!next_word(input).empty()) throw Error("用法 /inbox");
        for (auto& e : lines(cfg_.paths.run / (opt_.id + ".inbox.jsonl")))
            std::cerr << "  @" << printable(cfg_.clean(e.value("from", ""))) << "  "
                      << printable(cfg_.clean(e.value("content", ""))) << "\n";
    } else if (cmd == "/pause" || cmd == "/resume" || cmd == "/abort") {
        auto to = next_word(input);
        if (!next_word(input).empty())
            throw Error(cmd == "/abort" ? "用法 /abort <代号>" : ("用法 " + cmd + " [代号]"));
        if (cmd == "/abort" && to.empty()) throw Error("用法 /abort <代号>");
        Json req = {{"op", "control"}, {"action", cmd == "/abort" ? "abort_tool" : cmd.substr(1)}};
        auto result = to.empty() || to == opt_.id
                          ? control(req)
                          : rpc(find_corps(cfg_.paths, to).at("socket").get<std::string>(), req,
                                2500, [this] { check(); });
        std::cerr << "  " << printable(dump(result)) << "\n";
    } else if (cmd == "/rollback") {
        auto arg = rest_line(input);
        uint64_t turn = arg.empty() ? 0 : parse_positive_uint<uint64_t>(arg, "invalid turn ID");
        std::cerr << "  " << printable(files_.rollback(opt_.id, turn).content) << "\n";
    } else if (cmd == "/skills") {
        if (!next_word(input).empty()) throw Error("用法 /skills");
        Options query;
        query.command = "skills";
        history(cfg_, query);
    } else if (cmd == "/journal" || cmd == "/forge" || cmd == "/clean") {
        Options query;
        std::function<bool()> confirm_clean;
        query.command = cmd.substr(1);
        if (cmd == "/journal") {
            auto who = next_word(input);
            query.args.push_back(who.empty() ? opt_.id : who);
        } else if (cmd == "/forge") {
            auto first = next_word(input);
            if (first == "--skill") {
                auto hash = next_word(input);
                auto name = next_word(input);
                if (hash.empty() || name.empty() || !next_word(input).empty())
                    throw Error("use /forge [--skill] <command hash> <name>");
                query.args = {"--skill", hash, name};
            } else {
                auto name = next_word(input);
                if (first.empty() || name.empty() || !next_word(input).empty())
                    throw Error("use /forge [--skill] <command hash> <name>");
                query.args = {first, name};
            }
        } else {
            auto who = next_word(input);
            if (who.empty() || !next_word(input).empty())
                throw Error("用法 /clean <代号> 或 /clean --all");
            if (who == "--all") {
                query.clean_all = true;
                confirm_clean = [this] {
                    return read_field("输入 yes 确认清理", [this] { check(); }) == "yes";
                };
            } else {
                if (who == opt_.id) throw Error("cannot clean the active corps");
                query.args.push_back(who);
            }
        }
        history(cfg_, query, confirm_clean);
    } else if (cmd == "/stats" || cmd == "/scripts" || cmd == "/show" || cmd == "/context" ||
               cmd == "/candidates") {
        Options query;
        query.command = cmd.substr(1);
        if (cmd == "/context" || cmd == "/show") query.args.push_back(opt_.id);
        if (cmd == "/context") {
            auto arg = rest_line(input);
            if (arg == "settings") {
                pick_route("/window");
                return true;
            }
            if (!arg.empty())
                query.step = parse_positive_uint<int>(arg, "expected positive step integer");
        }
        if (cmd == "/scripts") query.args.push_back(rest_line(input));
        history(cfg_, query);
    } else
        throw Error("unknown command; see /help");
    std::cout.flush();
    return true;
}
} // namespace kilncode
