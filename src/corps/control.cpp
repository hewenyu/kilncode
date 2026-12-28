#include "corps/commander.hpp"
#include "tui/terminal.hpp"
#include <algorithm>
#include <charconv>
#include <iostream>
#include <poll.h>
#include <sstream>

namespace kilncode {
const std::vector<MenuItem>& slash_commands() {
    static const std::vector<MenuItem> items = {
        {"/model", "/model [模型] [强度]", "选择模型和推理强度"},
        {"/provider", "/provider [提供商]", "选择 API 提供商"},
        {"/effort", "/effort [强度]", "调整推理强度"},
        {"/status", "/status [代号]", "查看会话状态"},
        {"/swarm", "/swarm <目标>", "并行派工"},
        {"/compact", "/compact", "压缩上下文"},
        {"/help", "/help", "查看命令与用法"},
        {"/models", "/models", "查看所有候选模型"},
        {"/use", "/use <角色> <配置> [强度]", "切换指挥官或执行者模型"},
        {"/corps", "/corps [--all]", "列出兵团和战情板"},
        {"/msg", "/msg <代号> <留言>", "发送留言"},
        {"/urgent", "/urgent <代号> <指令>", "紧急协作"},
        {"/inbox", "/inbox", "查看收件箱"},
        {"/post", "/post <消息>", "向战情板发布消息"},
        {"/board", "/board", "查看战情板"},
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
        {"/clean", "/clean [代号]", "清理已离线的历史"},
        {"/exit", "/exit", "退出会话"},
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
                        {"resident_events", log_->events().size()},
                        {"limit", active_profile.context_limit},
                        {"compact_ratio", active_profile.compact_ratio}};
    meta_["routing"] = cfg_.routing();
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
    if (announce)
        std::cerr << "\n  " << role << "  " << after.name << " (" << after.reasoning_level.value_or("-")
                  << ")" << (adjusted ? "  已自动对齐新模型的思考等级" : "") << "\n";
    refresh();
    payload["routing"] = meta_.at("routing");
    return payload;
}
Json Corps::control(const Json& req) {
    auto op = req.at("op").get<std::string>();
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
        if (req.contains("target_session_id") && req.at("target_session_id") != opt_.session_id)
            throw Error("session changed before delivery: " + opt_.id);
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

void prompt_provider(const Paths& paths, const Pump& tick) {
    const auto name = read_field("提供商名称", tick);
    if (name.empty()) return;
    if (!identifier(name)) throw Error("invalid provider name");
    const auto address = read_field("API 地址（Base URL）", tick);
    if (address.empty()) return;
    const auto model = read_field("模型 ID", tick);
    if (model.empty()) return;
    const auto env = read_field("密钥环境变量名（只填变量名，请勿粘贴密钥）", tick);
    if (env.empty()) return;
    const std::vector<MenuItem> protocols = {{"responses", "OpenAI Responses", ""},
                                             {"messages", "Anthropic Messages", ""}};
    int pos = pick_option("选择 API 协议", protocols, 0, tick, false);
    if (pos < 0) return;
    const auto& protocol = protocols[pos];
    if (pick_option("保存到全局配置 · " + name + " · " + model + " · " + protocol.value,
                    {{"cancel", "取消", ""}, {"save", "保存", "下次启动时生效"}}, 0, tick, false) != 1)
        return;
    add_provider(paths, name, address, model, env, protocol.value);
    std::cerr << "  已保存。下次启动时使用 --provider " << name << " 选择。\n";
}
} // namespace

void Corps::pick_route(const std::string& command) {
    // Resolve the whole choice locally. Esc and concurrent UDS changes cannot apply half a route.
    const auto before = cfg_.active("commander");
    const auto candidates = cfg_.choices("commander");
    auto tick = [this] {
        pulse();
        if (stop_ || terminating) throw Cancelled("interrupted");
    };
    auto pick = [&](const std::string& title, const std::vector<MenuItem>& rows,
                    const std::string& current, bool mark_current = true) -> int {
        const auto pos = std::find_if(rows.begin(), rows.end(),
                                     [&](const auto& row) { return row.value == current; });
        return pick_option(title, rows, static_cast<size_t>(pos - rows.begin()), tick, mark_current);
    };
    enum class Step { Provider, Model, Effort };
    auto first = command == "/provider" ? Step::Provider
                 : command == "/model" ? Step::Model : Step::Effort;
    auto step = first;
    std::string provider, name = before.name, level;
    for (;;) {
        std::vector<MenuItem> rows;
        if (step == Step::Provider) {
            std::set<std::string> seen;
            for (const auto& item : candidates) {
                auto id = item.at("provider").get<std::string>();
                if (seen.insert(id).second)
                    rows.push_back({id, id, item.value("protocol", "") + " · " +
                                            item.value("auth_source", "")});
            }
            rows.push_back({"", "+ 新增 API 提供商", "保存至全局配置"});
            int choice = pick("选择 API 提供商", rows, before.provider);
            if (choice < 0) return;
            provider = rows[choice].value;
            if (provider.empty()) return prompt_provider(cfg_.paths, tick);
            step = Step::Model;
        } else if (step == Step::Model) {
            for (const auto& item : candidates) {
                if (!provider.empty() && item.at("provider") != provider) continue;
                auto id = item.at("profile").get<std::string>();
                rows.push_back({id, id + " · " + item.value("model", ""),
                                item.value("provider", "") + " · " + item.value("protocol", "")});
            }
            int choice = pick("选择模型" + (provider.empty() ? "" : " · " + provider), rows, before.name);
            if (choice == -2 || (choice < 0 && step == first)) return;
            if (choice < 0) {
                step = Step::Provider;
                continue;
            }
            name = rows[choice].value;
            step = Step::Effort;
        } else {
            const auto& m = cfg_.select("commander", name);
            const auto& levels = m.reasoning.levels;
            if (levels.size() < 2) {
                if (first == Step::Effort) {
                    show_levels(cfg_, "commander");
                    return;
                }
                if (!levels.empty()) level = levels.front().id;
            } else {
                for (const auto& e : levels)
                    rows.push_back({e.id, e.label == e.id ? e.id : e.label + " · " + e.id,
                                    e.id == m.reasoning.default_level ? "默认" : ""});
                auto highlighted = name == before.name ? before.reasoning_level.value_or("")
                                                       : m.reasoning.default_level;
                int choice = pick("选择推理强度 · " + m.model, rows, highlighted, name == before.name);
                if (choice == -2 || (choice < 0 && first == Step::Effort)) return;
                if (choice < 0) {
                    step = Step::Model;
                    continue;
                }
                level = rows[choice].value;
            }
            break;
        }
    }
    if (cfg_.commander != before.name || cfg_.commander_effort != before.reasoning_level.value_or(""))
        throw Error("选择期间模型或推理强度已变更，请重新选择。");
    if (name == before.name && level == cfg_.commander_effort) return;
    Json req = {{"op", "switch_model"}, {"role", "commander"}, {"profile", name}};
    if (!level.empty()) req["reasoning_level"] = level;
    switch_route(req);
}

bool Corps::command(const std::string& line) {
    if (!line.starts_with('/') && !line.starts_with('@')) return false;
    std::istringstream input(line);
    auto cmd = next_word(input);
    if (cmd == "/help") {
        for (const auto& item : slash_commands())
            std::cerr << "  " << item.label << "    " << item.description << "\n";
        std::cerr << "  @代号 指令    普通协作\n"
                     "  /effort commander|executor [强度]    查看或调整对应角色\n";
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
    } else if (cmd == "/compact") {
        std::cerr << (log_->compact(true) ? "已追加压缩锚点。" : "还没有可压缩的对话。") << "\n";
        refresh();
        render_status(meta_);
    } else if (cmd == "/reload" || cmd == "/plugins") {
        if (cmd == "/reload") plugins_.reload();
        std::cerr << "插件  " << printable(dump(plugins_.list())) << "\n";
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
            if (!who.empty()) {
                if (who == opt_.id) throw Error("cannot clean the active corps");
                query.args.push_back(who);
            }
        }
        history(cfg_, query);
    } else if (cmd == "/stats" || cmd == "/scripts" || cmd == "/show" || cmd == "/context" ||
               cmd == "/candidates") {
        Options query;
        query.command = cmd.substr(1);
        if (cmd == "/context" || cmd == "/show") query.args.push_back(opt_.id);
        if (cmd == "/context") {
            auto arg = rest_line(input);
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
