#include "corps/commander.hpp"
#include <algorithm>
#include <cstdlib>
#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <iostream>
#include <poll.h>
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
} // namespace

void render_status(const Json& meta, bool welcome) {
    auto& routes = meta.at("routing");
    auto& context = meta.at("context");
    std::string mode = meta.at("permission_mode") == "full" ? "FULL" : "AUTO";
    auto title = printable(meta.value("corps_id", ""));
    if (!meta.value("label", "").empty()) title += " [" + printable(meta.value("label", "")) + "]";
    std::string model = "CMD: " + printable(route(routes.at("commander")));
    std::string executor = "EXEC: " + printable(route(routes.at("executor")));
    std::string usage = "CTX: " + dump(context.at("used")) + "/" + dump(context.at("limit"));
    if (std::getenv("NO_COLOR")) {
        std::cerr << title << " | " << model << " | " << executor << " | " << usage << " | " << mode
                  << "\n";
        return;
    }
    Elements rows;
    if (welcome)
        rows.push_back(hbox({text(" ◆ kilncode " KILNCODE_VERSION "  ") | bold | color(accent),
                             text(printable(one_line(meta.value("root", ""), 88))) | dim}));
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
    if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
    if (isatty(STDERR_FILENO)) std::cerr << "\033[?1049h\033[H";
    Elements body = {text(" 需要裁决  ·  " + printable(req.value("actor", ""))) | bold | color(accent),
                     text(" " + printable(req.value("approval_id", ""))) | dim};
    if (!task.empty()) body.push_back(text(" 任务: " + task) | dim);
    body.push_back(separator());
    body.push_back(paragraph(" " + reason));
    body.push_back(separator());
    body.push_back(text(" " + printable(req.value("tool_name", ""))) | bold);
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
        std::cerr << "\r\033[2K  裁决  " << printable(id) << "  " << printable(decision) << "\n"
                  << std::flush;
    };
    hooks.poll_input = [](std::string& action, std::string& note) -> bool {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 0) <= 0) return false;
        if ((input.revents & (POLLHUP | POLLERR | POLLNVAL)) && !(input.revents & POLLIN)) {
            action = "reject";
            note = "stdin closed";
            return true;
        }
        if (!(input.revents & POLLIN)) return false;
        char bytes[2048];
        auto n = ::read(STDIN_FILENO, bytes, sizeof(bytes));
        if (n < 0) return false;
        if (n == 0) {
            action = "reject";
            note = "stdin closed";
            return true;
        }
        auto text = trim(std::string_view(bytes, static_cast<size_t>(n)));
        auto end = text.find(' ');
        auto raw_action = text.substr(0, end);
        if (raw_action.empty()) return false;
        note = end == text.npos ? "" : trim(text.substr(end + 1));
        if (raw_action == "y" || raw_action == "Y" || raw_action == "1" ||
            raw_action == "allow_once")
            action = "allow_once";
        else if (raw_action == "2" || raw_action == "allow_and_whitelist")
            action = "allow_and_whitelist";
        else if (raw_action == "n" || raw_action == "N" || raw_action == "3" ||
                 raw_action == "reject")
            action = "reject";
        else {
            std::cerr << "\r\033[2K请输入 1、2 或 3 › " << std::flush;
            return false;
        }
        return true;
    };
    return hooks;
}

void render_units(const Json& units) {
    Elements rows = {text("  蜂群  ·  " + std::to_string(units.size()) + " 名执行者") | bold |
                     color(accent)};
    for (auto& unit : units) {
        std::string id = printable(unit.value("name", ""));
        auto level = unit.value("reasoning_level", Json(nullptr));
        auto selected = printable(unit.value("profile", "") + "(" +
                                  (level.is_null() ? "-" : level.get<std::string>()) + ")");
        rows.push_back(hbox({text("  " + id + "  ") | color(teal), text(selected + "  "),
                             text(printable(unit.value("status", ""))) | dim}));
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
        const bool online = row.value("online", false);
        auto raw_status = row.value("status", "");
        auto display_status = (!online && raw_status != "halted" && raw_status != "offline")
                                  ? ("offline (" + raw_status + ")")
                                  : raw_status;
        std::cout << (online ? "● " : "○ ") << printable(row.value("corps_id", ""))
                  << "  [" << printable(one_line(row.value("label", ""))) << "]  "
                  << printable(display_status) << "  " << printable(one_line(row.value("root", "")))
                  << "\n";
        if (row.contains("routing")) {
            std::cout << "  CMD " << printable(route(row["routing"]["commander"])) << "  EXEC "
                      << printable(route(row["routing"]["executor"])) << "  CTX "
                      << row.at("context").at("used") << "/" << row.at("context").at("limit")
                      << "  " << printable(row.value("permission_mode", "")) << "\n";
        }
        for (auto field : {"task", "summary", "last_error"})
            if (!row.value(field, "").empty())
                std::cout << "  " << printable(one_line(row.value(field, ""), 320)) << "\n";
        if (!row.at("territory").empty())
            std::cout << "  防区 " << printable(dump(row.at("territory"))) << "\n";
        if (!row.at("changes").empty())
            std::cout << "  已改 " << printable(dump(row.at("changes"))) << "\n";
        auto units = row.at("active_units").empty() ? row.value("last_units", Json::array())
                                                    : row.at("active_units");
        for (auto& u : units)
            std::cout << "  ↳ " << printable(u.value("name", "")) << "  "
                      << printable(u.value("status", "")) << "  "
                      << printable(one_line(u.value("task", ""))) << "  "
                      << printable(dump(u.value("changes", Json::array()))) << "\n";
    }
    std::cout.flush();
}

} // namespace kilncode
