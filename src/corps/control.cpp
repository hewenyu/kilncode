#include "corps/commander.hpp"
#include "core/model_context.hpp"
#include "protocol/protocol.hpp"
#include "swarm/swarm_board.hpp"
#include "tui/terminal.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <poll.h>
#include <sstream>

namespace kilncode {
const std::vector<MenuItem>& slash_commands() {
    static const std::vector<MenuItem> items = {
        {"/model", "/model [模型] [强度]", "选择主力与执行模型、推理强度"},
        {"/provider", "/provider [提供商]", "选择提供商、添加地址或更新密钥"},
        {"/window", "/window [角色]", "按模型设置上下文窗口与自动压缩比例"},
        {"/clear", "/clear", "清屏并开始新对话，保留历史和文件"},
        {"/help", "/help", "查看命令与用法"},
        {"/exit", "/exit", "退出会话"},
        {"/effort", "/effort [强度]", "调整推理强度"},
        {"/status", "/status [代号]", "查看会话状态"},
        {"/swarm", "/swarm <目标>", "并行派工"},
        {"/compact", "/compact", "压缩上下文"},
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
        {"/reload", "/reload", "重新加载插件"},
        {"/context", "/context [步骤]", "查看模型输入"},
        {"/show", "/show", "查阅会话历史"},
        {"/journal", "/journal [代号]", "只读查看文件变更"},
        {"/stats", "/stats", "查看使用情况"},
        {"/scripts", "/scripts [关键词]", "查看历史脚本"},
        {"/candidates", "/candidates", "发现重复的操作"},
        {"/forge", "/forge <哈希> <名称>", "生成插件"},
        {"/pause", "/pause [代号]", "暂停执行"},
        {"/resume", "/resume [代号]", "解除暂停"},
        {"/abort", "/abort <代号>", "中止当前操作"},
        {"/rollback", "/rollback [轮次]", "撤销文件改动"},
        {"/clean", "/clean <代号> | /clean --all", "清理本工作区离线历史，批量需确认"},
        {"/quit", "/quit", "退出会话"},
    };
    return items;
}

namespace {
void write_worker_frame(int fd, std::string_view data) {
    if (fd < 0) return;
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (!data.empty()) {
        if (interrupted || terminating) throw Cancelled("interrupted");
        auto n = ::write(fd, data.data(), data.size());
        if (n > 0) {
            data.remove_prefix(static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (Clock::now() >= deadline) throw Error("commander channel write timed out");
            pollfd pfd{fd, POLLOUT, 0};
            auto rc = ::poll(&pfd, 1, 25);
            if (rc < 0 && errno != EINTR) system_error("poll commander channel");
            if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                throw Cancelled("commander disconnected");
            continue;
        }
        if (n < 0 && (errno == EPIPE || errno == ECONNRESET))
            throw Cancelled("commander disconnected");
        system_error("write commander channel");
    }
}
} // namespace

void Corps::emit(const Json& event) {
    if (unit_.active()) {
        auto type = event.value("type", "");
        if (type == "model_request" || type == "session_meta" || type == "assistant_output" ||
            type == "user_input")
            return;
        write_worker_frame(unit_.channel, dump(event) + "\n");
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
        Json state = {{"type", "unit_state"}, {"actor", actor_},
                      {"status", status}, {"context_tokens", log_->tokens()}};
        // tool_call events for the whole batch precede execution. Only the
        // dispatch transition identifies which tool is actually running.
        if (state_ == CorpsState::ToolRunning) {
            auto name = meta_.value("tool", "");
            state["tool"] = identifier(name) ? cfg_.clean(name) : "?";
            if (name == "read_file" || name == "edit_file")
                state["path"] = one_line(cfg_.clean(meta_.value("tool_path", "")), 256);
        }
        emit(state);
        return;
    }
    meta_["revision"] = meta_.value("revision", uint64_t{}) + 1;
    meta_["updated_ms"] = now_ms();
    meta_["status"] = status;
    auto active_profile = cfg_.active(role_);
    meta_["context"] = {{"used", log_->tokens()},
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
    if (unit_.active()) return;
    approvals_.clear_all();
    meta_["online"] = false;
    meta_["pid"] = 0;
    meta_["active_units"] = Json::array();
    refresh(false);
    emit({{"type", "offline"}, {"corps_id", opt_.id}, {"status", meta_.at("status")}});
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
void show_levels(const Settings& settings, const std::string& role) {
    if (role != "commander" && role != "executor")
        throw Error("role must be commander or executor");
    if (!settings.configured()) {
        std::cerr << "  请先用 /provider 配置模型。\n";
        return;
    }
    auto m = settings.active(role);
    std::cerr << "  " << role << " · " << m.name << "  ";
    if (!m.reasoning.supported()) std::cerr << "无思考档位";
    for (auto& option : m.reasoning.levels)
        std::cerr << (m.reasoning_level == option.id ? "● " : "○ ") << printable(option.label)
                  << " [" << option.id << "]  ";
    if (m.reasoning.is_fixed()) std::cerr << "锁定";
    std::cerr << "\n";
}
template <class T>
T parse_positive_uint(const std::string& arg, const std::string& error_msg) {
    if (arg.empty() || arg.find_first_not_of("0123456789") != arg.npos) throw Error(error_msg);
    T value = 0;
    auto [ptr, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    if (ec != std::errc{} || ptr != arg.data() + arg.size() || value < 1) throw Error(error_msg);
    return value;
}

std::string effort_hint(const ReasoningLevelSpec& level) {
    const auto& wire = level.wire;
    if (wire.empty()) return "不附加推理参数";
    if (wire.contains("thinking") && wire.at("thinking").is_object()) {
        const auto& thinking = wire.at("thinking");
        if (thinking.contains("budget_tokens"))
            return "推理预算 " + dump(thinking.at("budget_tokens")) + " tokens";
        if (thinking.contains("type") && thinking.at("type") == "disabled") return "关闭推理";
    }
    for (auto field : {"reasoning", "output_config"}) {
        if (!wire.contains(field) || !wire.at(field).contains("effort")) continue;
        const auto& effort = wire.at(field).at("effort");
        if (effort == "none") return "关闭推理";
        if (effort == "low") return "轻量推理";
        if (effort == "medium") return "平衡速度与推理";
        if (effort == "high") return "深入推理";
        if (effort == "max" || effort == "xhigh") return "更深入推理";
    }
    return "自定义推理参数";
}

// Keep choices local until the last confirmation. The picker returns -1 for
// "back" and -2 for a cancellation of the entire flow.
int pick(const std::string& title, const std::vector<MenuItem>& rows,
         const std::string& value, const Pump& tick, bool current = true,
         const std::string& highlight = {}, const std::vector<std::string>& preview = {},
         std::string* filter = nullptr) {
    auto index = [&](const std::string& id) -> size_t {
        if (id.empty()) return rows.size();
        auto pos = std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return item.value == id; });
        return static_cast<size_t>(pos - rows.begin());
    };
    return pick_option(title, rows, index(value), tick, current, preview, false, index(highlight), filter);
}

int scope(const std::string& title, const Pump& tick, const std::vector<std::string>& preview = {}) {
    return pick_option("应用范围 · " + title,
                       {{"session", "仅本次会话", "不更改启动设置"},
                        {"default", "设为默认", "保存至全局配置"}}, 0, tick, false, preview);
}

std::string percentage(double ratio) {
    std::ostringstream out;
    out << ratio * 100 << '%';
    return out.str();
}

int prompt_window(uint32_t& limit, double& ratio, const Pump& tick, bool at_ratio,
                  const ModelProfile* active, const std::string& label,
                  uint32_t suggested = 0, const std::string& source = {}) {
    const auto target = active ? label + " · " + active->model : label;
    for (;;) {
        const auto value = at_ratio ? percentage(ratio) : format_context(limit);
        std::vector<MenuItem> rows;
        if (at_ratio) {
            for (double preset : {0.7, 0.8, 0.9})
                rows.push_back({percentage(preset), format_compact_threshold(limit, preset),
                                !active && preset == 0.8 ? "建议" : ""});
        } else {
            for (auto size : {"128K", "256K", "512K", "1M"})
                rows.push_back({size, size, ""});
        }
        auto add_custom = [&](const std::string& id, double threshold) {
            if (std::none_of(rows.begin(), rows.end(), [&](const auto& row) { return row.value == id; }))
                rows.push_back({id, at_ratio ? format_compact_threshold(limit, threshold) : id, ""});
        };
        std::string current;
        if (active) {
            current = at_ratio ? percentage(active->compact_ratio) : format_context(active->context_limit);
            add_custom(current, active->compact_ratio);
        }
        if (!active && !at_ratio && suggested) {
            auto id = format_context(suggested);
            add_custom(id, ratio);
            for (auto& item : rows) if (item.value == id) item.description = source;
        }
        add_custom(value, ratio);
        rows.push_back({"", "自定义", at_ratio ? "输入压缩触发百分比" : "输入 token 数"});
        int choice = pick(at_ratio ? "自动压缩比例 · 上下文 " + format_context(limit) + " · " + target
                                   : "上下文窗口 · " + target +
                                     (!active && !suggested ? " · 未知规格，请选择或自定义" : ""),
                          rows, current, tick, true, value);
        if (choice < 0) {
            if (choice == -2 || !at_ratio) return choice;
            at_ratio = false;
            continue;
        }
        auto input = rows[choice].value;
        bool back = false;
        for (;;) {
            if (input.empty()) {
                input = read_field(at_ratio ? "输入压缩比例 · 例如 75% 或 0.75" : "输入上下文窗口 · 64 到 16M",
                                   tick, false, {}, &back);
                if (back) break;
                if (input.empty()) return -2;
            }
            if (at_ratio) {
                bool percent = input.ends_with('%');
                if (percent) input.pop_back();
                char* end = nullptr;
                auto number = std::strtod(input.c_str(), &end);
                if (percent || number > 1) number /= 100;
                if (end == input.c_str() + input.size() && number > 0 && number <= 1) {
                    if (!percent || input + "%" != value) ratio = number;
                    break;
                }
                std::cerr << "  请输入大于 0 且不超过 100 的百分比。\n";
            } else {
                uint32_t number = 0, scale = 1;
                if (input.ends_with('K') || input.ends_with('k')) scale = 1000;
                if (input.ends_with('M') || input.ends_with('m')) scale = 1000000;
                if (scale != 1) input.pop_back();
                auto [end, status] = std::from_chars(input.data(), input.data() + input.size(), number);
                if (status == std::errc{} && end == input.data() + input.size() &&
                    number <= 16000000 / scale && number * scale >= 64) {
                    limit = number * scale;
                    break;
                }
                std::cerr << "  请输入 64 到 16M 之间的整数，可用 K 或 M。\n";
            }
            input.clear();
        }
        if (back) continue;
        if (at_ratio) return 0;
        at_ratio = true;
    }
}

std::string window_summary(const ModelWindow& w) {
    return format_context(w.limit) + " · 压缩阈值 " + format_compact_threshold(w.limit, w.ratio);
}

int new_window(ProviderSetup& setup, const std::string& id, const std::string& label,
               const Pump& tick, bool at_ratio) {
    auto hint = public_context(id);
    std::string source = hint.disputed ? "models.dev · 部署规格有差异，请核对" : "models.dev";
    if (setup.advertised.contains(id)) {
        hint.limit = setup.advertised.at(id);
        source = "提供商返回";
    }
    auto [it, fresh] = setup.windows.try_emplace(id);
    auto& w = it->second;
    if (fresh && hint.limit) w.limit = hint.limit;
    return prompt_window(w.limit, w.ratio, tick, at_ratio, nullptr, label + " · " + id,
                         hint.limit, source);
}

bool valid_key(const std::string& key) {
    if (key.empty()) return true;
    try {
        validate_provider_key(key);
        return true;
    } catch (const Error& e) {
        std::cerr << "  " << e.what() << "\n";
        return false;
    }
}

void update_key(Settings& cfg, const ModelProfile& profile, const Pump& tick) {
    if (profile.auth.kind != "api_key" && profile.auth.kind != "none")
        throw Error("当前配置不使用 API 密钥。");
    const auto target = api_key_endpoint(profile.base_url, profile.protocol, profile.auth);
    std::cerr << "  " << profile.provider << " · " << printable(profile.model) << "\n"
              << "  请求地址  " << printable(cfg.clean(target)) << "\n"
              << "  " << cfg.routing().at("commander").value("auth_source", "")
              << " · 更新后下次请求生效。\n";
    auto check = [&] {
        if (cfg.commander != profile.name) throw Error("配置已变更，请重新选择提供商。");
    };
    for (;;) {
        auto key = read_field("输入 API 密钥 · 隐藏输入", tick, true);
        if (key.empty()) return;
        check();
        if (!valid_key(key)) continue;
        int choice = pick_option("密钥保存方式 · " + profile.provider,
                                 {{"session", "仅本次会话", "不写入磁盘"},
                                  {"save", "保存到本机", "明文保存密钥 · 仅本人可读写 · config.yaml"}},
                                 0, tick, false);
        if (choice == -2) return;
        if (choice < 0) continue;
        check();
        cfg.update_provider_key(profile, key, choice == 1);
        std::cerr << "  " << (choice ? "已保存" : "本次会话已设置") << " " << profile.provider
                  << " 的 API 密钥 · 下次请求时使用。\n";
        return;
    }
}

std::optional<ProviderSetup> prompt_provider(const Pump& tick) {
    ProviderSetup setup;
    enum class Step { Address, Key, Model, Manual, Effort, Executor, Limits, WorkerLimits, Confirm };
    Step step = Step::Address;
    using Stage = SessionScreen::Setup;
    struct Guide {
        SessionScreen* view = SessionScreen::current();
        ~Guide() { if (view) view->setup = Stage::None; }
    } guide;
    std::string main_filter, worker_filter;
    bool separate = false, worker = false, back_to_ratio = false;
    const std::vector<MenuItem> protocols = {{"responses", "OpenAI Responses", "/responses"},
                                             {"messages", "Anthropic Messages", "/messages"}};
    const std::vector<MenuItem> levels = {{"auto", "auto", "由提供商决定，不附加推理参数"},
                                         {"low", "low", "轻量推理"},
                                         {"medium", "medium", "平衡速度与推理"},
                                         {"high", "high", "深入推理"}};
    for (;;) {
        if (guide.view) {
            guide.view->setup = step == Step::Address || step == Step::Key ? Stage::Service
                              : step == Step::Limits || step == Step::WorkerLimits ? Stage::Limits
                              : step == Step::Confirm ? Stage::Confirm
                              : step == Step::Executor || worker ? Stage::Worker : Stage::Main;
        }
        const bool distinct = separate && setup.model != setup.executor_model;
        auto& model = worker ? setup.executor_model : setup.model;
        auto& effort = worker ? setup.executor_effort : setup.effort;
        const std::string role = worker ? "执行模型" : "主力模型";
        bool back = false;
        if (step == Step::Address) {
            auto url = read_field("Base URL · 输入提供商地址（含 API 路径）", tick, false, setup.base_url);
            if (url.empty()) return std::nullopt;
            try {
                validate_base_url(url);
            } catch (const Error&) {
                std::cerr << "  请用 HTTPS 或本机 HTTP 地址，不含账号和查询参数。\n";
                continue;
            }
            if (url != setup.base_url) {
                setup = ProviderSetup{};
                setup.base_url = url;
                separate = false;
            }
            step = Step::Key;
        } else if (step == Step::Key) {
            bool submitted = false;
            setup.key = read_field("输入 API 密钥 · 隐藏输入，可留空", tick, true, {}, &back,
                                   {"  " + setup.base_url, "  回车后向该地址请求模型列表"}, &submitted);
            if (back) {
                step = Step::Address;
                continue;
            }
            if (!submitted) return std::nullopt;
            if (!valid_key(setup.key)) continue;
            std::cerr << "  正在获取模型列表…" << std::flush;
            bool rejected = false;
            main_filter.clear();
            worker_filter.clear();
            setup.windows.clear();
            try {
                setup.models = discover_models(setup.base_url, setup.key, tick, setup.advertised);
            } catch (const Cancelled&) {
                std::cerr << "\r\033[K";
                throw;
            } catch (const Error& e) {
                setup.models.clear();
                const std::string_view reason = e.what();
                rejected = reason.find("HTTP 401") != reason.npos || reason.find("HTTP 403") != reason.npos;
            }
            std::cerr << "\r\033[K";
            if (rejected) {
                int action = pick_option("模型列表访问被拒绝 · 检查地址与 API 密钥",
                                         {{"retry", "重新输入密钥", ""},
                                          {"manual", "手动输入模型 ID", "跳过获取列表"}},
                                         0, tick, false);
                if (action == -2) return std::nullopt;
                if (action <= 0) continue;
            }
            if (setup.models.empty()) std::cerr << "  未获取到模型列表。可手动填写，Esc 返回修改密钥。\n";
            step = Step::Model;
        } else if (step == Step::Model) {
            if (setup.models.empty()) {
                step = Step::Manual;
                continue;
            }
            std::vector<MenuItem> rows;
            for (const auto& id : setup.models) rows.push_back({id, id, ""});
            rows.push_back({"", "手动输入模型 ID", ""});
            int pos = pick("选择模型 · " + role, rows, model, tick, false, {},
                           {"  仅保存你选择的模型 · 空格分隔多个关键词"},
                           worker ? &worker_filter : &main_filter);
            if (pos == -2) return std::nullopt;
            if (pos < 0) step = worker ? Step::Executor : Step::Key;
            else if (rows[pos].value.empty()) step = Step::Manual;
            else {
                model = rows[pos].value;
                step = Step::Effort;
            }
        } else if (step == Step::Manual) {
            auto id = read_field("手动输入模型 ID · " + role, tick, false, model, &back);
            if (back) {
                step = !setup.models.empty() ? Step::Model : worker ? Step::Executor : Step::Key;
                continue;
            }
            if (id.empty()) return std::nullopt;
            if (!valid_provider_model(id) || (!setup.key.empty() && id.find(setup.key) != id.npos)) {
                std::cerr << "  无效的模型 ID，请输入不超过 512 字节的模型名。\n";
                continue;
            }
            model = id;
            step = Step::Effort;
        } else if (step == Step::Effort) {
            if (setup.protocol == "messages") effort = "auto";
            else {
                int pos = pick("选择推理强度 · " + model, levels, effort, tick, false);
                if (pos == -2) return std::nullopt;
                if (pos < 0) {
                    step = Step::Model;
                    continue;
                }
                effort = levels[pos].value;
            }
            step = worker ? Step::Limits : Step::Executor;
        } else if (step == Step::Executor) {
            worker = false;
            int pos = pick_option("执行模型 · 并行任务使用",
                                  {{"same", "跟随主力", setup.model + " · " + setup.effort},
                                   {"separate", "单独选择", "独立设置模型和推理强度"}},
                                  separate ? 1 : 0, tick, false);
            if (pos == -2) return std::nullopt;
            if (pos < 0) step = setup.protocol == "messages" ? Step::Model : Step::Effort;
            else {
                worker = separate = pos == 1;
                if (!separate) {
                    setup.executor_model.clear();
                    setup.executor_effort.clear();
                }
                step = separate ? Step::Model : Step::Limits;
            }
        } else if (step == Step::Limits || step == Step::WorkerLimits) {
            bool second = step == Step::WorkerLimits;
            auto label = second ? "执行模型" : distinct ? "主力模型" : "主力与执行共用";
            int choice = new_window(setup, second ? setup.executor_model : setup.model,
                                    label, tick, back_to_ratio);
            back_to_ratio = false;
            if (choice == -2) return std::nullopt;
            if (choice < 0 && second) {
                step = Step::Limits;
                back_to_ratio = true;
            } else if (choice < 0) {
                step = !separate ? Step::Executor : setup.protocol == "messages" ? Step::Model : Step::Effort;
            } else step = !second && distinct ? Step::WorkerLimits : Step::Confirm;
        } else {
            auto main = setup.model + " · " + setup.effort;
            auto executor = separate ? setup.executor_model + " · " + setup.executor_effort : main;
            std::vector<std::string> preview = {
                "  " + setup.base_url + " · " + setup.protocol, "  主力  " + main};
            if (distinct) preview.push_back("  " + window_summary(setup.windows.at(setup.model)));
            preview.push_back("  执行  " + executor);
            preview.push_back("  " + window_summary(setup.windows.at(distinct ? setup.executor_model : setup.model)));
            std::vector<MenuItem> actions = {
                {"save", "保存并使用", setup.key.empty() ? "无 API 密钥" : "明文保存密钥 · 仅本人可读写 · config.yaml"}};
            if (!setup.key.empty()) actions.push_back({"session", "仅本次密钥", "保存配置，密钥不写入磁盘"});
            actions.push_back({"protocol", "切换协议", "Responses 或 Messages"});
            actions.push_back({"edit", "返回修改", "从 Base URL 开始"});
            actions.push_back({"cancel", "取消", "不保存配置"});
            int pos = pick_option("确认提供商", actions, 0, tick, false, preview);
            if (pos == -2 || (pos >= 0 && actions[pos].value == "cancel")) return std::nullopt;
            if (pos < 0) {
                step = distinct ? Step::WorkerLimits : Step::Limits;
                back_to_ratio = true;
            } else if (actions[pos].value == "edit") {
                worker = false;
                step = Step::Address;
            } else if (actions[pos].value == "protocol") {
                int protocol = pick("选择 API 协议", protocols, setup.protocol, tick);
                if (protocol == -2) return std::nullopt;
                if (protocol < 0) continue;
                setup.protocol = protocols[protocol].value;
                if (setup.protocol == "messages") {
                    setup.effort = "auto";
                    if (separate) setup.executor_effort = "auto";
                }
            } else {
                setup.remember_key = actions[pos].value == "save";
                return setup;
            }
        }
    }
}
} // namespace

void Corps::pick_route(const std::string& command, const std::string& target_role) {
    auto tick = [this] {
        pulse();
        if (stop_ || terminating) throw Cancelled("interrupted");
    };
    auto protocol = [](const ModelProfile& m) {
        return m.protocol == ProtocolKind::AnthropicMessages ? "Messages" : "Responses";
    };
    auto refresh_choices = [&] {
        for (const auto* role : {"commander", "executor"})
            meta_["candidates"][role] = cfg_.choices(role);
        refresh();
    };
    auto apply = [&](const std::string& role, const std::string& name, const std::string& effort) {
        Json req = {{"op", "switch_model"}, {"role", role}, {"profile", name}};
        if (!effort.empty()) req["reasoning_level"] = effort;
        switch_route(req, false);
    };
    auto configure = [&] {
        const bool first = !cfg_.configured();
        const auto before = first ? Json{} : cfg_.routing();
        auto setup = prompt_provider(tick);
        if (!setup) return;
        if (!first && cfg_.routing() != before) throw Error("配置已变更，请重新选择提供商。");
        const auto name = cfg_.save_provider(*setup);
        refresh_choices();
        if (cfg_.project_pins("commander") || cfg_.project_pins("executor")) {
            std::cerr << "  已保存至全局配置。当前项目限制了候选模型，保留原有选择。\n";
            return;
        }
        const auto& provider = cfg_.profiles.at(name).provider;
        if (!first) {
            const auto executor = setup->executor_model.empty() ? name :
                cfg_.resolve_model("executor", provider, setup->executor_model);
            const auto& effort = setup->executor_effort.empty() ? setup->effort : setup->executor_effort;
            const bool messages = setup->protocol == "messages";
            apply("commander", name, messages ? "" : setup->effort);
            apply("executor", executor, messages ? "" : effort);
        }
        auto describe = [&](const std::string& role) {
            const auto model = cfg_.active(role);
            return model.model + (model.reasoning_level ? " · " + *model.reasoning_level : "");
        };
        std::cerr << "  已保存并使用 " << provider << (first ? " · 已设为默认" : " · 仅本次会话")
                  << " · 下次请求生效\n  主力 " << describe("commander")
                  << "   执行 " << describe("executor") << "\n";
    };
    if (!cfg_.configured()) return configure();
    auto check = [&](const std::string& role, const ModelProfile& before) {
        auto now = cfg_.active(role);
        if (now.name != before.name || now.reasoning_level != before.reasoning_level)
            throw Error("选择期间模型或推理强度已变更，请重新选择。");
    };
    if (command == "/window") {
        const auto lead = cfg_.commander, worker = cfg_.executor;
        const bool shared = lead == worker;
        std::vector<MenuItem> choices;
        std::set<std::string> seen;
        auto offer = [&](const std::string& id, const std::string& label) {
            if (!seen.insert(id).second) return;
            const auto& m = cfg_.profiles.at(id);
            const auto detail = label == m.model ? "" : m.model + " · ";
            choices.push_back({id, label, detail + format_context(m.context_limit) +
                               " · " + percentage(m.compact_ratio) + " · " + m.provider});
        };
        offer(lead, shared ? "主力与执行共用" : "主力模型");
        offer(worker, "执行模型");
        for (auto role : {"commander", "executor"})
            for (const auto& item : cfg_.choices(role)) {
                auto id = item.at("profile").get<std::string>();
                offer(id, cfg_.profiles.at(id).model);
            }
        const bool choose = target_role.empty() && choices.size() > 1;
        auto id = target_role == "executor" ? worker : lead;
        std::string query;
        for (;;) {
            if (choose) {
                int pos = pick("选择要调整的角色或模型", choices, id, tick, false, {}, {}, &query);
                if (pos < 0) return;
                id = choices[pos].value;
            }
            const auto before = cfg_.profiles.at(id);
            std::string label = id == lead ? (shared ? "主力与执行共用" : "主力模型") :
                                id == worker ? "执行模型" : before.provider;
            auto limit = before.context_limit;
            auto ratio = before.compact_ratio;
            bool at_ratio = false;
            for (;;) {
                int result = prompt_window(limit, ratio, tick, at_ratio, &before, label);
                if (result == -2 || (result < 0 && !choose)) return;
                if (result < 0) break;
                auto summary = format_context(limit) + " · 压缩阈值 " + format_compact_threshold(limit, ratio);
                int choice = scope(label, tick, {"  " + before.model, "  " + summary});
                if (choice == -2) return;
                if (choice < 0) {
                    at_ratio = true;
                    continue;
                }
                if (lead != cfg_.commander || worker != cfg_.executor)
                    throw Error("角色或窗口共用状态已变更，请重新选择。");
                cfg_.set_context(before.name, limit, ratio, choice == 1);
                refresh_choices();
                std::cerr << "  " << label << " " << before.model << " · " << summary
                          << (choice ? " · 已设为默认\n" : " · 仅本次会话\n");
                return;
            }
        }
    }

    enum class Step { Role, Provider, Model, Effort, Scope };
    const Step first = command == "/provider" ? Step::Provider
                       : command == "/model" ? Step::Role : Step::Effort;
    auto step = first;
    std::string role = "commander", provider, name, level, model_filter;
    auto before = cfg_.active(role);
    for (;;) {
        std::vector<MenuItem> rows;
        if (step == Step::Role) {
            for (const auto* id : {"commander", "executor"}) {
                auto active = cfg_.active(id);
                rows.push_back({id, rows.empty() ? "主力模型" : "执行模型",
                                active.model + " · " + active.reasoning_level.value_or("-")});
            }
            int choice = pick("选择角色", rows, role, tick, false);
            if (choice < 0) return;
            model_filter.clear();
            if (role != rows[choice].value) {
                name.clear();
                level.clear();
            }
            role = rows[choice].value;
            before = cfg_.active(role);
            step = Step::Model;
        } else if (step == Step::Provider) {
            std::set<std::string> seen;
            for (const auto& item : cfg_.choices(role)) {
                auto id = item.at("provider").get<std::string>();
                if (!seen.insert(id).second) continue;
                const auto& m = cfg_.profiles.at(item.at("profile").get<std::string>());
                auto address = m.base_url.substr(0, m.base_url.find_first_of("?#"));
                if (address.find('@') != address.npos) address.clear();
                rows.push_back({id, id, printable(cfg_.clean(address)) + " · " + protocol(m)});
            }
            rows.push_back({"+", "+ 新增 API 提供商", "自定义地址与密钥"});
            rows.push_back({"*", "更新 API 密钥", before.provider});
            const bool missing = !cfg_.missing_key(before).empty();
            int choice = pick("选择 API 提供商", rows, before.provider, tick, true,
                              provider.empty() && missing ? "*" : provider);
            if (choice < 0) return;
            model_filter.clear();
            provider = rows[choice].value;
            if (provider == "+") return configure();
            if (provider == "*") {
                check(role, before);
                update_key(cfg_, before, tick);
                refresh_choices();
                return;
            }
            step = Step::Model;
        } else if (step == Step::Model) {
            for (const auto& item : cfg_.choices(role)) {
                if (!provider.empty() && item.at("provider") != provider) continue;
                auto id = item.at("profile").get<std::string>();
                const auto& m = cfg_.profiles.at(id);
                const auto effort = !m.reasoning.supported() ? "无推理档位" :
                                    m.reasoning.is_fixed() ? "固定 " + m.reasoning.default_level :
                                    std::to_string(m.reasoning.levels.size()) + " 档推理";
                const bool custom = cfg_.custom_providers.contains(m.provider);
                const auto label = m.model == id || custom ? m.model : m.model + " · " + id;
                const auto alias = custom && m.model != id ? " · " + id : "";
                const auto source = m.provider == id ? "" : m.provider + " · ";
                const auto startup = cfg_.data.at("roles").at(role).at("default") == id;
                rows.push_back({id, label, (startup ? "启动默认 · " : "") + source + effort +
                                           " · 上下文 " + format_context(m.context_limit) + " · " + protocol(m) + alias});
            }
            // Keep /model local and immediate. Network access is an explicit
            // action under an existing custom provider, never a side effect of browsing.
            std::vector<std::string> hint;
            if (!provider.empty() && cfg_.custom_providers.contains(provider)) {
                hint.emplace_back("  输入「刷新」或「手动」管理模型");
                rows.push_back({"!", "刷新模型列表", "向该服务查询新模型"});
                rows.push_back({"+", "手动添加模型", "输入模型 ID"});
            } else if (provider.empty() && !cfg_.custom_providers.empty()) {
                hint.emplace_back("  已配置模型 · 空格组合筛选 · /provider 添加模型");
            }
            std::string title = role == "executor" ? "选择模型 · 执行模型" : "选择模型 · 主力模型";
            if (!provider.empty()) title += " · " + provider;
            int choice = pick(title, rows, before.name, tick, true, name, hint, &model_filter);
            if (choice == -2) return;
            if (choice < 0) {
                step = first;
                continue;
            }
            if (rows[choice].value == "!" || rows[choice].value == "+") {
                const auto source = cfg_.select(role, cfg_.resolve_model(role, provider, ""));
                model_filter.clear();
                ProviderSetup setup;
                auto& additions = setup.models;
                const bool manual = rows[choice].value == "+";
                if (manual) {
                    auto id = read_field("手动添加模型 ID · " + provider, tick);
                    if (id.empty()) continue;
                    if (!valid_provider_model(id) || cfg_.clean(id) != id) {
                        std::cerr << "  无效的模型 ID。\n";
                        continue;
                    }
                    additions.push_back(id);
                } else {
                    if (!cfg_.missing_key(source).empty()) {
                        std::cerr << "  请先用 /provider 更新 API 密钥。\n";
                        continue;
                    }
                    std::cerr << "  正在获取模型列表…" << std::flush;
                    try {
                        additions = discover_models(source.base_url, cfg_.catalog_key(source), tick, setup.advertised);
                    } catch (const Cancelled&) {
                        std::cerr << "\r\033[K";
                        throw;
                    } catch (const Error&) {
                        // The manual path stays available even for gateways
                        // that only grant inference permissions.
                    }
                    std::cerr << "\r\033[K";
                    if (additions.empty()) {
                        std::cerr << "  未获取到模型列表 · 可手动添加模型，或返回检查密钥。\n";
                        continue;
                    }
                }
                std::set<std::string> known;
                for (const auto& [id, m] : cfg_.profiles)
                    if (m.provider == provider) known.insert(m.model);
                std::erase_if(additions, [&](const auto& id) { return known.contains(id); });
                if (additions.empty()) {
                    std::cerr << (manual ? "  该模型已在列表中。\n" : "  模型列表已是最新。\n");
                    continue;
                }
                std::string query;
                bool at_ratio = false;
                for (;;) {
                    if (!at_ratio) {
                        if (manual) setup.model = additions.front();
                        else {
                            std::vector<MenuItem> found;
                            for (const auto& id : additions) found.push_back({id, id, ""});
                            auto title = "发现 " + std::to_string(found.size()) + " 个新模型 · 选择一个添加";
                            int pos = pick(title, found, setup.model, tick, false, {}, {}, &query);
                            if (pos == -2) return;
                            if (pos < 0) break;
                            setup.model = found[pos].value;
                        }
                    }
                    int result = new_window(setup, setup.model, provider, tick, at_ratio);
                    if (result == -2) return;
                    at_ratio = false;
                    if (result < 0) {
                        if (manual) break;
                        continue;
                    }
                    int confirm = pick_option("确认添加", {{"add", "添加到 " + provider, "保留当前角色"},
                                                          {"cancel", "返回", "不保存"}}, 0, tick, false,
                                              {"  " + setup.model, "  " + window_summary(setup.windows.at(setup.model))});
                    if (confirm == -2) return;
                    if (confirm < 0) {
                        at_ratio = true;
                        continue;
                    }
                    if (confirm == 0) {
                        check(role, before);
                        auto added = cfg_.save_provider(setup, &source);
                        refresh_choices();
                        std::cerr << "  已添加 1 个模型 · 未切换当前模型";
                        if (cfg_.project_pins(role)) std::cerr << " · 当前项目限制候选列表";
                        else name = added;
                        level.clear();
                        std::cerr << "\n";
                    }
                    break;
                }
                continue;
            }
            if (name != rows[choice].value) level.clear();
            name = rows[choice].value;
            step = Step::Effort;
        } else if (step == Step::Effort) {
            if (first == Step::Effort) name = before.name;
            const auto& m = cfg_.select(role, name);
            const auto& levels = m.reasoning.levels;
            if (levels.size() < 2) {
                if (first == Step::Effort) {
                    show_levels(cfg_, role);
                    return;
                }
                if (!levels.empty()) level = levels.front().id;
            } else {
                const auto& settings = cfg_.data.at("roles").at(role);
                const bool startup = settings.at("default") == name;
                auto initial = m.reasoning.default_level;
                if (startup && settings.contains("default_reasoning") && settings.at("default_reasoning").is_string())
                    initial = settings.at("default_reasoning").get<std::string>();
                for (const auto& e : levels) {
                    const auto hint = startup && e.id == initial ? "启动默认 · " :
                                      e.id == m.reasoning.default_level ? "模型预设 · " : "";
                    rows.push_back({e.id, e.label.empty() ? e.id : e.label, hint + effort_hint(e)});
                }
                const auto current = name == before.name ? before.reasoning_level.value_or("") : "";
                auto focus = level.empty() ? (current.empty() ? initial : current) : level;
                int choice = pick("选择推理强度 · " + m.model, rows, current, tick, true, focus);
                if (choice == -2 || (choice < 0 && first == Step::Effort)) return;
                if (choice < 0) {
                    step = Step::Model;
                    continue;
                }
                level = rows[choice].value;
            }
            check(role, before);
            step = Step::Scope;
        } else {
            const auto& m = cfg_.select(role, name);
            const std::string target = role == "executor" ? "执行模型" : "主力模型";
            auto effort = level.empty() ? "" : " · " + level;
            int choice = scope(target + effort, tick, {"  " + m.model});
            if (choice == -2) return;
            if (choice < 0) {
                step = m.reasoning.levels.size() > 1 ? Step::Effort : Step::Model;
                continue;
            }
            check(role, before);
            if (choice == 1) cfg_.save_default(name, level, role);
            if (name != before.name || level != before.reasoning_level.value_or(""))
                apply(role, name, level);
            if (choice == 1) refresh_choices();
            std::cerr << "  " << target << " " << m.model << effort
                      << (choice ? " · 已设为默认" : " · 仅本次会话")
                      << " · 下次请求生效\n";
            if (role == "commander") {
                if (auto key = cfg_.missing_key(cfg_.active(role)); !key.empty())
                    std::cerr << "  未设置 " << key << " · 输入 /provider 更新 API 密钥。\n";
            }
            return;
        }
    }
}

void Corps::reset_conversation() {
    // Keep the workspace, routing, mailbox cursors and wave numbering. No old
    // model observations, including read-before-edit records, carry over.
    turn_id_ = 0;
    files_.turn_id = 0;
    files_.forget_reads();
    changes_.clear();
    cache_rate_.clear();
    cache_profile_.clear();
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
        for (const auto& item : slash_commands())
            std::cerr << "  " << item.label << "    " << item.description << "\n";
        std::cerr << "  @代号 指令    普通协作\n"
                     "  /effort commander|executor [强度]    查看或调整对应角色\n";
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
        auto raw_rows = discover_swarms(cfg_.paths, arg == "--all", /*reap=*/false);
        if (raw_rows.empty()) {
            std::cout << "没有无指挥官蜂群看板。\n";
        } else {
            for (const auto& row : raw_rows) {
                auto b = sanitize_swarm_public(row, &cfg_, 5, /*include_pending_ids=*/false);
                const auto state = b.value("state", "open");
                const auto status = b.value("status", state);
                const bool active = b.value("active", false);
                const auto& ctrl = b.at("controller");
                std::cout << (active ? "● " : "○ ") << printable(b.value("name", "")) << "  ("
                          << printable(b.value("session_id", "")) << ")  " << printable(state);
                if (status != state) std::cout << "/" << printable(status);
                std::cout << "  " << printable(b.value("permission_mode", "full"));
                if (ctrl.value("taken_over", false))
                    std::cout << "  controller=" << printable(ctrl.value("owner", ""));
                if (!b.value("executor_model", "").empty())
                    std::cout << "  exec=" << printable(b.value("executor_model", ""));
                std::cout << "  " << printable(one_line(b.value("root", ""), 160)) << "\n";
                if (!b.value("goal", "").empty())
                    std::cout << "  goal: " << printable(one_line(b.value("goal", ""), 200))
                              << "\n";
                for (const auto& r : b.value("reports", Json::array())) {
                    std::cout << "  ↳ [" << (r.value("ok", false) ? "ok" : "fail") << "] "
                              << printable(r.value("name", "")) << " ("
                              << printable(r.value("unit_id", ""))
                              << "): " << printable(one_line(r.value("summary", ""), 160)) << "\n";
                }
            }
        }
    } else if (cmd == "/corps" || cmd == "/board") {
        if (cmd == "/corps") show_status(discover(cfg_.paths, next_word(input) == "--all"), false);
        auto board = lines(cfg_.paths.space / "blackboard.jsonl");
        if (board.size() > 8) board.erase(board.begin(), board.end() - 8);
        for (auto& entry : board)
            std::cout << "  @" << printable(entry.value("actor", "")) << "  "
                      << printable(one_line(entry.value("content", ""), 300)) << "\n";
    } else if (cmd == "/status") {
        auto id = next_word(input);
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
        for (auto& e : lines(cfg_.paths.run / (opt_.id + ".inbox.jsonl")))
            std::cerr << "  @" << printable(e.value("from", "")) << "  "
                      << printable(e.value("content", "")) << "\n";
    } else if (cmd == "/pause" || cmd == "/resume" || cmd == "/abort") {
        auto to = next_word(input);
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
    } else if (cmd == "/journal" || cmd == "/forge" || cmd == "/clean") {
        Options query;
        std::function<bool()> confirm_clean;
        query.command = cmd.substr(1);
        if (cmd == "/journal") {
            auto who = next_word(input);
            query.args.push_back(who.empty() ? opt_.id : who);
        } else if (cmd == "/forge") {
            auto hash = next_word(input);
            auto name = next_word(input);
            if (hash.empty() || name.empty() || !next_word(input).empty())
                throw Error("use /forge <command hash> <plugin name>");
            query.args = {hash, name};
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
