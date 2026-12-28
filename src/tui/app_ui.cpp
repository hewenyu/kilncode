#include "corps/commander.hpp"
#include <algorithm>
#include <cstdlib>
#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>

namespace kilncode {
namespace {
using namespace ftxui;
auto accent = Color::RGB(239, 157, 88);
auto teal = Color::RGB(84, 196, 177);
int width() {
    winsize size{};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &size);
    return std::clamp(size.ws_col ? int(size.ws_col) - 1 : 96, 30, 130);
}
void draw_frame(Element e) {
    auto screen = Screen::Create(Dimension::Fixed(width()), Dimension::Fit(e));
    Render(screen, e);
    std::cerr << screen.ToString() << "\n" << std::flush;
}
std::string route(const Json& spec) {
    auto id = spec.at("reasoning_level");
    return spec.value("profile", "") + "(" +
           (id.is_null() ? std::string("-") : id.get<std::string>()) + ")";
}
std::string next(std::istringstream& in) {
    std::string word;
    in >> word;
    return word;
}
std::string rest(std::istringstream& in) {
    std::string line;
    std::getline(in, line);
    return trim(line);
}
void levels(const Settings& settings, const std::string& role) {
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
} // namespace

void render_status(const Json& meta, bool welcome) {
    auto& routes = meta.at("routing");
    auto& context = meta.at("context");
    std::string mode = meta.at("permission_mode") == "full" ? "FULL" : "AUTO";
    auto title = meta.value("corps_id", "");
    if (!meta.value("label", "").empty()) title += " [" + meta.value("label", "") + "]";
    std::string model = "CMD: " + route(routes.at("commander"));
    std::string executor = "EXEC: " + route(routes.at("executor"));
    std::string usage = "CTX: " + dump(context.at("used")) + "/" + dump(context.at("limit"));
    if (std::getenv("NO_COLOR")) {
        std::cerr << title << " | " << model << " | " << executor << " | " << usage << " | " << mode
                  << "\n";
        return;
    }
    Elements rows;
    if (welcome)
        rows.push_back(hbox({text(" ◆ kilncode " KILNCODE_VERSION "  ") | bold | color(accent),
                             text(one_line(meta.value("root", ""), 88)) | dim}));
    rows.push_back(hbox({text(" " + title) | bold | color(teal), filler(),
                         text(usage + "   " + mode + " ") | color(accent)}));
    if (int(model.size() + executor.size()) + 9 < width())
        rows.push_back(hbox({text(" " + model), text("  │  ") | dim, text(executor)}));
    else {
        rows.push_back(text(" " + model));
        rows.push_back(text(" " + executor));
    }
    if (welcome)
        rows.push_back(text(" /help  帮助   /corps  兵团   /swarm  蜂群   /effort  思考等级") |
                       dim);
    draw_frame(vbox(std::move(rows)) | borderRounded);
}

void render_approval(const Json& req) {
    auto reason = printable(req.value("audit_reason", ""));
    auto args = printable(dump(req.at("arguments"), 2));
    auto task = printable(one_line(req.value("task", ""), 200));
    if (isatty(STDERR_FILENO)) std::cerr << "\033[?1049h\033[H";
    Elements body = {text(" 需要裁决  ·  " + req.value("actor", "")) | bold | color(accent),
                     text(" " + req.value("approval_id", "")) | dim};
    if (!task.empty()) body.push_back(text(" 任务: " + task) | dim);
    body.push_back(separator());
    body.push_back(paragraph(" " + reason));
    body.push_back(separator());
    body.push_back(text(" " + req.value("tool_name", "")) | bold);
    body.push_back(paragraph(args));
    body.push_back(separator());
    body.push_back(text(" 1  放行一次     2  放行并加入白名单") | color(teal));
    body.push_back(text(" 3  拒绝，可在数字后补充原因"));
    draw_frame(vbox(std::move(body)) | borderRounded);
    std::cerr << "裁决 [1/2/3] 默认拒绝 › " << std::flush;
}

void leave_approval_screen() {
    if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
    if (isatty(STDERR_FILENO)) std::cerr << "\033[?1049l";
}

ApprovalConsoleHooks terminal_approval_hooks(bool headless) {
    ApprovalConsoleHooks hooks;
    hooks.interactive = [headless] { return isatty(STDIN_FILENO) && !headless; };
    hooks.show = [](const Json& req) { render_approval(req); };
    hooks.clear = [](const std::string& id, const std::string& decision) {
        leave_approval_screen();
        std::cerr << "\r\033[2K  裁决  " << id << "  " << decision << "\n" << std::flush;
    };
    hooks.poll_input = [](std::string& action, std::string& note) -> bool {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 0) <= 0 || !(input.revents & POLLIN)) return false;
        char bytes[2048];
        auto n = ::read(STDIN_FILENO, bytes, sizeof(bytes));
        if (n <= 0) return false;
        auto text = trim(std::string_view(bytes, static_cast<size_t>(n)));
        auto end = text.find(' ');
        auto raw_action = text.substr(0, end);
        note = end == text.npos ? "" : trim(text.substr(end + 1));
        if (raw_action == "y" || raw_action == "1" || raw_action == "allow_once")
            action = "allow_once";
        else if (raw_action == "2" || raw_action == "allow_and_whitelist")
            action = "allow_and_whitelist";
        else
            action = "reject";
        return true;
    };
    return hooks;
}

void render_units(const Json& units) {
    Elements rows = {text("  蜂群  ·  " + std::to_string(units.size()) + " 名执行者") | bold |
                     color(accent)};
    for (auto& unit : units) {
        std::string id = unit.value("name", "");
        auto level = unit.value("reasoning_level", Json(nullptr));
        auto selected = unit.value("profile", "") + "(" +
                        (level.is_null() ? "-" : level.get<std::string>()) + ")";
        rows.push_back(hbox({text("  " + id + "  ") | color(teal), text(selected + "  "),
                             text(unit.value("status", "")) | dim}));
    }
    draw_frame(vbox(std::move(rows)) | borderRounded);
}
void show_status(const Json& rows, bool json) {
    if (json) {
        std::cout << dump(rows, 2) << "\n";
        return;
    }
    if (rows.empty()) std::cout << "没有已登记的兵团。\n";
    for (auto& row : rows) {
        std::cout << (row.value("online", false) ? "● " : "○ ") << row.value("corps_id", "")
                  << "  [" << one_line(row.value("label", "")) << "]  " << row.value("status", "")
                  << "  " << one_line(row.value("root", "")) << "\n";
        if (row.contains("routing")) {
            std::cout << "  CMD " << route(row["routing"]["commander"]) << "  EXEC "
                      << route(row["routing"]["executor"]) << "  CTX "
                      << row.at("context").at("used") << "/" << row.at("context").at("limit")
                      << "  " << row.value("permission_mode", "") << "\n";
        }
        for (auto field : {"task", "summary", "last_error"})
            if (!row.value(field, "").empty())
                std::cout << "  " << one_line(row.value(field, ""), 320) << "\n";
        if (!row.at("territory").empty())
            std::cout << "  防区 " << dump(row.at("territory")) << "\n";
        if (!row.at("changes").empty()) std::cout << "  已改 " << dump(row.at("changes")) << "\n";
        auto units = row.at("active_units").empty() ? row.value("last_units", Json::array())
                                                    : row.at("active_units");
        for (auto& u : units)
            std::cout << "  ↳ " << u.value("name", "") << "  " << u.value("status", "") << "  "
                      << one_line(u.value("task", "")) << "  "
                      << dump(u.value("changes", Json::array())) << "\n";
    }
    std::cout.flush();
}

bool Corps::command(const std::string& line) {
    if (!line.starts_with('/') && !line.starts_with('@')) return false;
    std::istringstream input(line);
    auto cmd = next(input);
    if (cmd == "/help") {
        std::cerr << R"(  /models                            查看模型池与合法档位
  /use commander|executor 模型 [档位]   热切换，不影响进行中的请求
  /effort commander|executor [档位]    查看或调整思考等级
  /compact   /reload   /plugins       压缩上下文与重载插件
  /corps [--all]   /status 代号        项目兵团与跨项目状态
  /swarm 目标                         并行派工
  @代号 指令   /urgent 代号 指令        普通或紧急协作
  /msg 代号 留言   /inbox              留言与收件箱
  /claim 路径…    /post 消息   /board  防区与战情板
  /pause [代号]   /resume [代号]       暂停或恢复
  /abort 代号                          中止对方当前操作
  /stats   /scripts [关键词]  /show    复盘
  /context [步骤]   /candidates        模型输入与重复脚本
  /journal [代号]   /rollback [轮次]   变更账本与回滚
  /forge 哈希 插件名  /clean [代号]    生成插件与清理离线历史
  /exit                               退出
)";
    } else if (cmd == "/models") {
        for (auto role : {"commander", "executor"}) {
            std::cerr << role << "\n";
            for (const auto& item : cfg_.choices(role))
                std::cerr << "  " << item.value("profile", "") << "  " << item.value("model", "")
                          << "  " << dump(item.at("levels")) << "\n";
        }
    } else if (cmd == "/effort" || cmd == "/use") {
        auto role = next(input);
        if (cmd == "/effort" && role.empty()) {
            levels(cfg_, "commander");
            levels(cfg_, "executor");
            return true;
        }
        Json req = {{"op", cmd == "/use" ? "switch_model" : "set_reasoning"}, {"role", role}};
        if (cmd == "/use") req["profile"] = next(input);
        auto level = next(input);
        if (!level.empty()) req["reasoning_level"] = level;
        if (!next(input).empty()) throw Error("unexpected routing argument");
        if (cmd == "/effort" && level.empty())
            levels(cfg_, role);
        else
            switch_route(req);
    } else if (cmd == "/compact") {
        std::cerr << (log_->compact(true) ? "已追加压缩锚点。" : "还没有可压缩的对话。") << "\n";
        refresh();
        render_status(meta_);
    } else if (cmd == "/reload" || cmd == "/plugins") {
        if (cmd == "/reload") plugins_.reload();
        std::cerr << "插件  " << dump(plugins_.list()) << "\n";
    } else if (cmd == "/corps" || cmd == "/board") {
        if (cmd == "/corps") show_status(discover(cfg_.paths, next(input) == "--all"), false);
        auto board = lines(cfg_.paths.space / "blackboard.jsonl");
        if (board.size() > 8) board.erase(board.begin(), board.end() - 8);
        for (auto& entry : board)
            std::cout << "  @" << entry.value("actor", "") << "  "
                      << one_line(entry.value("content", ""), 300) << "\n";
    } else if (cmd == "/status") {
        auto id = next(input);
        show_status(Json::array({id.empty() ? meta_ : find_corps(cfg_.paths, id)}), false);
    } else if (cmd == "/post") {
        post_board(rest(input));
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
        std::cerr << note << "\n";
    } else if (cmd.starts_with('@') || cmd == "/urgent" || cmd == "/msg") {
        auto to = cmd.starts_with('@') ? cmd.substr(1) : next(input);
        auto result = send(to, rest(input), cmd == "/urgent" ? "urgent" : "normal",
                           cmd == "/msg" ? "note" : "instruction");
        std::cerr << "  → @" << to << (result.at("online") == true ? " 已送达" : " 离线，已排队")
                  << "\n";
    } else if (cmd == "/inbox") {
        for (auto& e : lines(cfg_.paths.run / (opt_.id + ".inbox.jsonl")))
            std::cerr << "  @" << e.value("from", "") << "  " << printable(e.value("content", ""))
                      << "\n";
    } else if (cmd == "/pause" || cmd == "/resume" || cmd == "/abort") {
        auto to = next(input);
        Json req = {{"op", "control"}, {"action", cmd == "/abort" ? "abort_tool" : cmd.substr(1)}};
        auto result = to.empty() || to == opt_.id
                          ? control(req)
                          : rpc(find_corps(cfg_.paths, to).at("socket").get<std::string>(), req);
        std::cerr << "  " << dump(result) << "\n";
    } else if (cmd == "/rollback") {
        auto arg = rest(input);
        uint64_t turn = 0;
        if (!arg.empty()) {
            if (arg.find_first_not_of("0123456789") != arg.npos) throw Error("invalid turn ID");
            turn = std::stoull(arg);
            if (!turn) throw Error("invalid turn ID");
        }
        std::cerr << "  " << files_.rollback(opt_.id, turn).content << "\n";
    } else if (cmd == "/journal" || cmd == "/forge" || cmd == "/clean") {
        Options query;
        query.command = cmd.substr(1);
        if (cmd == "/journal") {
            auto who = next(input);
            query.args.push_back(who.empty() ? opt_.id : who);
        } else if (cmd == "/forge") {
            auto hash = next(input);
            auto name = next(input);
            if (hash.empty() || name.empty() || !next(input).empty())
                throw Error("use /forge <command hash> <plugin name>");
            query.args = {hash, name};
        } else {
            auto who = next(input);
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
            auto arg = rest(input);
            if (!arg.empty()) {
                if (arg.find_first_not_of("0123456789") != arg.npos)
                    throw Error("expected positive step integer");
                query.step = std::stoi(arg);
                if (query.step < 1) throw Error("expected positive step integer");
            }
        }
        if (cmd == "/scripts") query.args.push_back(rest(input));
        history(cfg_, query);
    } else
        throw Error("unknown command; see /help");
    std::cout.flush();
    return true;
}
}
