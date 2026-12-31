#include "tui/app_ui.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>
#include <iostream>
#include <memory>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <termios.h>

namespace kilncode {
std::string format_compact_threshold(uint64_t limit, double ratio) {
    const auto tokens = std::ceil(limit * ratio);
    std::ostringstream out;
    out << ratio * 100 << "%（约 ";
    if (tokens >= 1000000) out << tokens / 1000000 << "M";
    else if (tokens >= 1000) out << tokens / 1000 << "K";
    else out << tokens;
    return out.str() + "）";
}

namespace {
using namespace ftxui;
auto accent = Color::RGB(239, 157, 88);
auto teal = Color::RGB(84, 196, 177);

volatile std::sig_atomic_t g_alt_screen = 0;
volatile std::sig_atomic_t g_alt_resumed = 0;
struct sigaction g_alt_prev_tstp{};
struct sigaction g_alt_prev_cont{};

void handle_alt_sigtstp(int) {
    if (g_alt_screen == 2) suspend_screen();
    else if (g_alt_screen) {
        static constexpr char kLeaveAlt[] = "\033[?1049l";
        auto n = ::write(STDERR_FILENO, kLeaveAlt, sizeof(kLeaveAlt) - 1);
        (void)n;
    }
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
}

void handle_alt_sigcont(int) {
    resume_screen();
    if (g_alt_screen) g_alt_resumed = 1;
}

void install_alt_tstp_handler() {
    struct sigaction st{};
    st.sa_handler = handle_alt_sigtstp;
    sigemptyset(&st.sa_mask);
    sigaction(SIGTSTP, &st, nullptr);
}

void enter_alt_screen_guard() {
    if (g_alt_screen || !isatty(STDERR_FILENO)) return;
    g_alt_resumed = 0;
    struct sigaction st{}, sc{};
    st.sa_handler = handle_alt_sigtstp;
    sc.sa_handler = handle_alt_sigcont;
    sigemptyset(&st.sa_mask);
    sigemptyset(&sc.sa_mask);
    sigaction(SIGTSTP, &st, &g_alt_prev_tstp);
    sigaction(SIGCONT, &sc, &g_alt_prev_cont);
    g_alt_screen = SessionScreen::current() ? 2 : 1;
}

void leave_alt_screen_guard() {
    if (!g_alt_screen) return;
    g_alt_screen = 0;
    g_alt_resumed = 0;
    sigaction(SIGTSTP, &g_alt_prev_tstp, nullptr);
    sigaction(SIGCONT, &g_alt_prev_cont, nullptr);
}

int width() {
    winsize size{};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &size);
    return std::clamp(size.ws_col ? int(size.ws_col) - 1 : 79, 1, 130);
}
void draw_frame(Element e, std::ostream& out = std::cerr) {
    auto screen = Screen::Create(Dimension::Fixed(width()), Dimension::Fit(e));
    Render(screen, e);
    out << screen.ToString() << "\n" << std::flush;
}
std::string context_summary(const Json& context) {
    const auto limit = context.at("limit").get<uint64_t>();
    auto text = dump(context.at("used")) + "/" + format_context(limit);
    if (context.contains("compact_ratio"))
        text += " · 压缩阈值 " + format_compact_threshold(limit, context.at("compact_ratio").get<double>());
    return text;
}

std::string route(const Json& spec) {
    auto id = spec.at("reasoning_level");
    return spec.value("profile", "") + "(" +
           (id.is_null() ? std::string("-") : id.get<std::string>()) + ")";
}

std::vector<std::string> format_apply_patch_approval(const Json& req, int cols) {
    std::vector<std::string> rows;
    if (!req.contains("arguments") || !req.at("arguments").is_object()) return rows;
    const auto& args = req.at("arguments");
    if (!args.contains("patch") || !args.at("patch").is_string()) return rows;
    const auto& patch = args.at("patch").get_ref<const std::string&>();
    if (patch.empty()) return rows;

    const int room = std::max(12, cols - 12);
    const int diff_room = std::max(12, cols - 4);
    if (req.value("patch_has_delete", false)) rows.push_back("  [包含删除文件]");

    constexpr size_t kMaxFiles = 8;
    constexpr size_t kMaxDiffLines = 10;
    size_t file_count = 0, omitted_files = 0;
    size_t diff_shown = 0, diff_omitted = 0;
    bool in_add = false, in_update = false;

    size_t pos = 0;
    while (pos <= patch.size()) {
        auto nl = patch.find('\n', pos);
        std::string_view raw(patch.data() + pos,
                             nl == std::string::npos ? patch.size() - pos : nl - pos);
        if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1);
        pos = (nl == std::string::npos) ? (patch.size() + 1) : (nl + 1);

        std::string trimmed = trim(raw);
        if (trimmed == "*** Begin Patch" || trimmed == "*** End Patch" ||
            trimmed == "*** End of File" || trimmed.starts_with("*** Environment ID:")) {
            continue;
        }
        if (trimmed.starts_with("*** Add File: ")) {
            in_add = true;
            in_update = false;
            if (++file_count <= kMaxFiles)
                rows.push_back("  [新增文件] " + line(printable(trim(trimmed.substr(14))), room));
            else
                ++omitted_files;
            continue;
        }
        if (trimmed.starts_with("*** Delete File: ")) {
            in_add = false;
            in_update = false;
            ++file_count;
            // Always surface file deletions even in large multi-hunk patches.
            rows.push_back("  [删除文件] " + line(printable(trim(trimmed.substr(17))), room));
            continue;
        }
        if (trimmed.starts_with("*** Update File: ")) {
            in_add = false;
            in_update = true;
            if (++file_count <= kMaxFiles)
                rows.push_back("  [修改文件] " + line(printable(trim(trimmed.substr(17))), room));
            else
                ++omitted_files;
            continue;
        }
        if (trimmed.starts_with("*** Move to: ")) {
            if (file_count <= kMaxFiles)
                rows.push_back("  [移动至] " + line(printable(trim(trimmed.substr(13))), room));
            continue;
        }
        if (in_update && trimmed.starts_with("@@")) {
            auto ctx = trim(trimmed.substr(2));
            if (!ctx.empty() && diff_shown < kMaxDiffLines)
                rows.push_back("  ⋮ " + line(printable(ctx), diff_room));
            continue;
        }
        if ((in_add || in_update) && !raw.empty() && (raw.front() == '+' || raw.front() == '-')) {
            if (diff_shown < kMaxDiffLines) {
                ++diff_shown;
                const char* marker = raw.front() == '+' ? "  + " : "  - ";
                rows.push_back(std::string(marker) + line(printable(raw.substr(1)), diff_room));
            } else {
                ++diff_omitted;
            }
        }
    }
    if (omitted_files > 0)
        rows.push_back("  … (+" + std::to_string(omitted_files) + " 个文件)");
    if (diff_omitted > 0)
        rows.push_back("  … (+" + std::to_string(diff_omitted) + " 行)");
    return rows;
}

std::vector<std::string> approval_card_lines(const Json& req, int cols, bool can_whitelist,
                                             const char* wl_disabled_hint, bool full_exec_args,
                                             const std::string& args_text) {
    std::vector<std::string> rows;
    const auto actor = printable(req.value("actor", ""));
    const auto id = printable(req.value("approval_id", ""));
    const auto tool = printable(req.value("tool_name", ""));
    const auto reason = printable(clip(req.value("audit_reason", ""), 800));
    const auto task = printable(one_line(req.value("task", ""), 200));
    auto push_wrapped = [&](const std::string& prefix, const std::string& text) {
        const int room = std::max(12, cols - cells(prefix));
        std::istringstream in(text);
        bool first = true;
        for (std::string part; std::getline(in, part);) {
            std::string_view rest(part);
            do {
                auto n = fit(rest, room);
                if (!n && !rest.empty()) break;
                rows.push_back((first ? prefix : std::string(cells(prefix), ' ')) +
                               std::string(rest.substr(0, n)));
                rest.remove_prefix(n);
                first = false;
            } while (!rest.empty());
        }
    };
    rows.push_back("操作方: " + actor + "   编号: " + id);
    if (!task.empty()) rows.push_back("任务: " + line(task, std::max(12, cols - 6)));
    if (!reason.empty()) push_wrapped("原因: ", reason);
    rows.push_back("工具: " + tool);
    const auto& args = req.at("arguments");
    if (tool == "shell" && args.is_object() && args.contains("command") &&
        args.at("command").is_string()) {
        // Security invariant: never hide the tail of an executable shell command.
        push_wrapped("  $ ", printable(clip(args.at("command").get<std::string>(), 36000)));
    } else if (tool == "exec_command" && args.is_object() && args.contains("cmd") &&
               args.at("cmd").is_string()) {
        if (args.contains("workdir") && args.at("workdir").is_string() &&
            !args.at("workdir").get_ref<const std::string&>().empty()) {
            rows.push_back("  目录: " +
                           line(printable(args.at("workdir").get<std::string>()),
                                std::max(12, cols - 8)));
        }
        push_wrapped("  $ ", printable(clip(args.at("cmd").get<std::string>(), 36000)));
    } else if (full_exec_args) {
        push_wrapped("  ", args_text);
    } else if (tool == "apply_patch") {
        auto patch_rows = format_apply_patch_approval(req, cols);
        if (!patch_rows.empty()) {
            for (auto& pr : patch_rows) rows.push_back(std::move(pr));
        } else {
            push_wrapped("  ", args_text);
        }
    } else if (tool == "edit_file" && args.is_object() && args.contains("path") &&
               args.at("path").is_string()) {
        rows.push_back("  文件: " +
                       line(printable(args.at("path").get<std::string>()), std::max(12, cols - 8)));
        const bool is_delete = args.contains("delete") && args.at("delete").is_boolean() &&
                               args.at("delete").get<bool>();
        const bool is_replace_all = args.contains("replace_all") &&
                                    args.at("replace_all").is_boolean() &&
                                    args.at("replace_all").get<bool>();
        if (is_delete) rows.push_back("  [删除文件]");
        if (is_replace_all) rows.push_back("  [整文件替换]");
        auto push_diff = [&](const char* marker, const std::string& content) {
            constexpr size_t max_lines = 8;
            const int room = std::max(12, cols - 4);
            std::vector<std::string> lines;
            size_t pos = 0;
            while (pos <= content.size()) {
                auto nl = content.find('\n', pos);
                auto part = content.substr(pos, nl == content.npos ? content.size() - pos : nl - pos);
                if (!part.empty() && part.back() == '\r') part.pop_back();
                lines.push_back(std::move(part));
                if (nl == content.npos) break;
                pos = nl + 1;
            }
            if (lines.size() > 1 && lines.back().empty()) lines.pop_back();
            const size_t shown = std::min(lines.size(), max_lines);
            for (size_t i = 0; i < shown; ++i)
                rows.push_back(std::string(marker) + line(printable(lines[i]), room));
            if (lines.size() > shown)
                rows.push_back("  … (+" + std::to_string(lines.size() - shown) + " 行)");
        };
        if (args.contains("old_str") && args.at("old_str").is_string()) {
            const auto& old_str = args.at("old_str").get_ref<const std::string&>();
            if (!old_str.empty()) push_diff("  - ", old_str);
        }
        if (args.contains("new_str") && args.at("new_str").is_string()) {
            const auto& new_str = args.at("new_str").get_ref<const std::string&>();
            if (!is_delete || !new_str.empty()) push_diff("  + ", new_str);
        }
    } else {
        push_wrapped("  ", args_text);
    }
    if (can_whitelist) {
        rows.push_back("1 放行一次  ·  2 放行并加入白名单  ·  3 拒绝（可在数字后补充原因）");
        rows.push_back("裁决 [1/2/3] 默认拒绝 › ");
    } else {
        rows.push_back(std::string("1 放行一次（") + wl_disabled_hint +
                       "）  ·  3 拒绝（可在数字后补充原因）");
        rows.push_back("裁决 [1/3] 默认拒绝 › ");
    }
    return rows;
}

void render_approval(const Json& req) {
    auto& out = SessionScreen::display();
    const auto tool_name = req.value("tool_name", "");
    const bool full_exec_args =
        (tool_name == "shell" || tool_name == "exec_command" || req.contains("plugin"));
    const bool can_whitelist = req.value("allow_whitelist", true);
    auto reason = printable(clip(req.value("audit_reason", ""), 800));
    auto raw_args = dump(req.at("arguments"), 2);
    if (full_exec_args && raw_args.size() > 36000) raw_args = dump(req.at("arguments"));
    auto args = printable(full_exec_args ? clip(raw_args, 36000) : clip(raw_args, 1600));
    auto task = printable(one_line(req.value("task", ""), 200));
    const char* wl_disabled_hint =
        req.value("arguments_truncated", false)
            ? "参数已截断，不可加入白名单"
            : (req.value("arguments_redacted", false)
                   ? "参数已脱敏，不可加入白名单"
                   : "安全策略禁止加入白名单");
    if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
    auto term = std::getenv("TERM");
    if (isatty(STDERR_FILENO) && (!term || std::string_view(term) != "dumb")) {
        enter_alt_screen_guard();
        if (auto* view = SessionScreen::current()) {
            // Context-preserving docked approval pane keeps recent transcript visible above
            // while never clipping executable commands or plugin arguments.
            view->open_approval_pane(approval_card_lines(req, TerminalSize{}.cols, can_whitelist,
                                                         wl_disabled_hint, full_exec_args, args));
            return;
        }
        out << "\033[?1049h\033[H";
    }
    const auto patch_rows =
        tool_name == "apply_patch" ? format_apply_patch_approval(req, width()) : std::vector<std::string>{};
    if (std::getenv("NO_COLOR") || !g_alt_screen || width() < 56) {
        out << "需要裁决 · " << printable(req.value("actor", "")) << " ("
                  << printable(req.value("approval_id", "")) << ")\n";
        if (!task.empty()) out << "任务: " << task << "\n";
        out << "原因: " << reason << "\n";
        out << "工具: " << printable(tool_name) << "\n";
        if (!patch_rows.empty()) {
            for (const auto& pr : patch_rows) out << pr << "\n";
        } else {
            out << args << "\n";
        }
        if (can_whitelist) {
            out << "1 放行一次 | 2 放行并加入白名单\n"
                   "3 拒绝，可在数字后补充原因\n";
            out << "裁决 [1/2/3] 默认拒绝 › " << std::flush;
        } else {
            out << "1 放行一次（" << wl_disabled_hint << "）\n"
                   "3 拒绝，可在数字后补充原因\n";
            out << "裁决 [1/3] 默认拒绝 › " << std::flush;
        }
        return;
    }
    Elements body = {text(" 需要裁决  ·  " + printable(req.value("actor", ""))) | bold | color(accent),
                     text(" " + printable(req.value("approval_id", ""))) | dim};
    if (!task.empty()) body.push_back(text(" 任务: " + task) | dim);
    body.push_back(separator());
    body.push_back(paragraph(" " + reason));
    body.push_back(separator());
    body.push_back(text(" " + printable(tool_name)) | bold);
    if (!patch_rows.empty()) {
        for (const auto& pr : patch_rows) {
            auto elem = text(pr);
            if (pr.starts_with("  + ")) elem = elem | color(Color::GreenLight);
            else if (pr.starts_with("  - ")) elem = elem | color(Color::RedLight);
            else if (pr.starts_with("  [删除文件]") || pr.starts_with("  [包含删除文件]"))
                elem = elem | bold | color(Color::RedLight);
            else if (pr.starts_with("  [新增文件]") || pr.starts_with("  [修改文件]") ||
                     pr.starts_with("  [移动至]"))
                elem = elem | bold | color(teal);
            else if (pr.starts_with("  ⋮ ") || pr.starts_with("  … "))
                elem = elem | dim;
            body.push_back(std::move(elem));
        }
    } else {
        body.push_back(paragraph(args));
    }
    body.push_back(separator());
    if (can_whitelist) {
        body.push_back(text(" 1  放行一次     2  放行并加入白名单") | color(teal));
        body.push_back(text(" 3  拒绝，可在数字后补充原因"));
        draw_frame(vbox(std::move(body)) | borderRounded, out);
        out << "裁决 [1/2/3] 默认拒绝 › " << std::flush;
    } else {
        body.push_back(text(std::string(" 1  放行一次（") + wl_disabled_hint + "）") | color(teal));
        body.push_back(text(" 3  拒绝，可在数字后补充原因"));
        draw_frame(vbox(std::move(body)) | borderRounded, out);
        out << "裁决 [1/3] 默认拒绝 › " << std::flush;
    }
}

void leave_approval_screen() {
    if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
    if (auto* view = SessionScreen::current()) view->overlay(false);
    else if (g_alt_screen) std::cerr << "\033[?1049l" << std::flush;
    leave_alt_screen_guard();
}
} // namespace

void render_welcome(const Json& meta) {
    const auto& routes = meta.at("routing");
    auto describe = [&](const char* role) {
        const auto& model = routes.at(role);
        auto effort = model.at("reasoning_level");
        auto name = one_line(model.at("model").get<std::string>());
        if (effort.is_string()) name += " · " + one_line(effort.get<std::string>());
        return name;
    };
    auto dir = one_line(meta.value("root", ""), 4096);
    if (auto home = std::getenv("HOME"); home && *home && dir.starts_with(std::string(home) + "/"))
        dir.replace(0, std::string_view(home).size(), "~");
    const bool full = meta.at("permission_mode") == "full";
    const bool colors = isatty(STDERR_FILENO) && !std::getenv("NO_COLOR");
    const std::string reset = colors ? "\033[0m" : "";
    const std::string accent = colors ? "\033[1;38;5;30m" : "";
    const std::string muted = colors ? "\033[38;5;244m" : "";
    auto id = "@" + one_line(meta.value("corps_id", ""));
    const int cols = width();
    auto field = [&](const std::string& label, const std::string& value,
                     const std::string& action = "") {
        std::string text = (cols >= 48 ? "     " : " ") + label + "  " + value;
        std::cerr << text;
        if (!action.empty() && ftxui::string_width(text + action) + 3 <= cols)
            std::cerr << muted << "   " << action << reset;
        std::cerr << "\n";
    };
    const std::string title = "  ›_ KilnCode";
    const std::string version = "  v" KILNCODE_VERSION;
    std::cerr << "\n" << accent << title << reset << muted << version << reset
              << (ftxui::string_width(title + version + id) + 3 <= cols ? "   " : "\n ")
              << id << "\n\n";
    // The welcome text stays in scrollback. Keep first-run prompts inside
    // the editor so saving a connection removes the setup instructions.
    if (!routes.empty()) {
        field(cols < 48 ? "主力" : "主力模型", describe("commander"), "/model 切换");
        field(cols < 48 ? "执行" : "执行模型", describe("executor"));
    }
    if (ftxui::string_width(dir) + (cols >= 48 ? 11 : 7) > cols && dir.rfind('/') != dir.npos)
        dir = "…" + dir.substr(dir.rfind('/'));
    field("目录", dir);
    if (full && cols < 52) {
        field("权限", "full · 无系统沙箱");
        std::cerr << "       自动运行命令与写入文件\n";
    } else {
        field("权限", full ? "full · 自动运行命令与写入文件，无系统沙箱" : "auto · 按策略审批工具调用");
    }
    if (!meta.value("label", "").empty()) field("继续", one_line(meta.value("label", ""), 120));
    std::cerr << "\n";
}

void render_status(const Json& meta) {
    auto& routes = meta.at("routing");
    auto& context = meta.at("context");
    std::string mode = meta.at("permission_mode") == "full" ? "FULL" : "AUTO";
    auto title = printable(meta.value("corps_id", ""));
    if (!meta.value("label", "").empty()) title += " [" + printable(meta.value("label", "")) + "]";
    if (routes.empty()) {
        std::cerr << title << "  │  /provider 配置服务  │  " << mode << "\n";
        return;
    }
    std::string model = "CMD: " + printable(route(routes.at("commander")));
    std::string executor = "EXEC: " + printable(route(routes.at("executor")));
    std::string usage = "CTX: " + context_summary(context);
    const bool color = !std::getenv("NO_COLOR");
    if (color) std::cerr << "\033[2m";
    int used = 0;
    int cols = width();
    for (const auto& part : {title, model, executor, usage, mode}) {
        int cells = ftxui::string_width(part);
        if (used && used + 5 + cells > cols) {
            std::cerr << "\n";
            used = 0;
        }
        if (used) std::cerr << "  │  ";
        std::cerr << part;
        used += (used ? 5 : 0) + cells;
    }
    if (color) std::cerr << "\033[0m";
    std::cerr << "\n";
}

ApprovalConsoleHooks terminal_approval_hooks(bool headless) {
    auto last_req = std::make_shared<Json>();
    ApprovalConsoleHooks hooks;
    hooks.interactive = [headless] { return isatty(STDIN_FILENO) && !headless; };
    hooks.show = [last_req](const Json& req) {
        *last_req = req;
        render_approval(req);
    };
    hooks.clear = [last_req](const std::string& id, const std::string& decision) {
        *last_req = Json();
        leave_approval_screen();
        std::cerr << "\r\033[2K  裁决  " << printable(id) << "  " << printable(decision) << "\n"
                  << std::flush;
    };
    hooks.poll_input = [last_req](std::string& action, std::string& note) -> bool {
        if (g_alt_resumed && g_alt_screen) {
            g_alt_resumed = 0;
            install_alt_tstp_handler();
            if (!last_req->is_null()) render_approval(*last_req);
        }
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 0) <= 0) return false;
        if ((input.revents & (POLLHUP | POLLERR | POLLNVAL)) && !(input.revents & POLLIN)) {
            action = "reject";
            note = "stdin closed";
            return true;
        }
        if (!(input.revents & POLLIN)) return false;
        std::string line;
        if (auto* view = SessionScreen::current()) {
            if (!view->read_approval(line)) return false;
        } else {
            char bytes[2048];
            auto n = ::read(STDIN_FILENO, bytes, sizeof(bytes));
            if (n < 0) return false;
            if (n == 0) {
                action = "reject";
                note = "stdin closed";
                return true;
            }
            line.assign(bytes, n);
        }
        auto text = trim(line);
        if (text.empty()) {
            action = "reject";
            note.clear();
            return true;
        }
        auto end = text.find_first_of(" \t\r\n");
        auto raw_action = text.substr(0, end);
        note = end == text.npos ? "" : trim(text.substr(end + 1));
        if (raw_action == "y" || raw_action == "Y" || raw_action == "1" ||
            raw_action == "allow_once")
            action = "allow_once";
        else if (raw_action == "2" || raw_action == "allow_and_whitelist") {
            if (!last_req->is_null() && !last_req->value("allow_whitelist", true)) {
                SessionScreen::display() << "\r\033[2K不可加入白名单，请输入 1 或 3 › " << std::flush;
                return false;
            }
            action = "allow_and_whitelist";
        }
        else if (raw_action == "n" || raw_action == "N" || raw_action == "3" ||
                 raw_action == "reject")
            action = "reject";
        else {
            SessionScreen::display() << "\r\033[2K请输入 1、2 或 3 › " << std::flush;
            return false;
        }
        return true;
    };
    return hooks;
}

std::string unit_phase(const Json& row) {
    const auto status = row.value("status", "");
    if (status == "assigned") return "○ 已分配";
    if (status == "done") return "✓ 成功";
    if (status == "error") return "× 失败";
    if (status == "interrupted") return "■ 中断";
    if (status == "not_started") return "– 未启动";
    if (status == "missing") return "? 缺少报告";
    if (status == "awaiting_approval") return "◇ 等待裁决";
    return "● 运行中";
}

std::string unit_route(const Json& row) {
    const auto level = row.value("reasoning_level", Json(nullptr));
    auto model = row.value("model", row.value("profile", ""));
    auto choice = row.value("route_source", "") == "user_executor" ? " · 用户选择" : "";
    return one_line(model) + " · " + (level.is_null() ? "默认" : one_line(level.get<std::string>())) + choice;
}

namespace {
std::string unit_detail(const Json& row, int room) {
    const auto& state = row.at("status");
    if (state == "interrupted" || state == "running") return {};
    const bool assigned = state == "assigned";
    const auto files = row.value(assigned ? "files" : "changes", Json::array());
    if ((assigned || state == "done") && !files.empty()) {
        auto text = (assigned ? "" : "已改 ") + files.front().get<std::string>();
        if (files.size() > 1) text += " 等 " + std::to_string(files.size()) + " 个文件";
        return line(text, room);
    }
    auto raw = trim(row.value(assigned ? "task" : "summary", ""));
    return line(std::string_view(raw).substr(0, raw.find('\n')), room);
}
} // namespace

void render_unit(const Json& row) {
    auto heading = "  " + unit_phase(row) + "  " + printable(row.value("name", ""));
    auto detail = unit_detail(row, width() - cells(heading) - 5);
    std::cerr << heading << (detail.empty() ? "" : "  " + detail) << "\n";
}

void render_units(const Json& units) {
    if (auto* view = SessionScreen::current()) {
        view->refresh(true);
        return;
    }
    const auto& first = units.front();
    std::cerr << "蜂群 · 第 " << first.at("wave_index") << " 波 · 计划 " << units.size() << " 项\n"
              << "  执行模型  " << unit_route(first) << "\n";
    for (const auto& row : units) render_unit(row);
}

void render_wave_totals(const Json& units) {
    size_t started = 0, done = 0, failed = 0, stopped = 0, unstarted = 0, missing = 0;
    for (const auto& row : units) {
        started += row.value("started", false);
        const auto& status = row.at("status");
        done += status == "done";
        failed += status == "error";
        stopped += status == "interrupted";
        unstarted += status == "not_started";
        missing += status == "missing";
    }
    std::cerr << "本轮 · 计划 " << units.size() << " · 启动 " << started << " · 成功 " << done
              << " · 失败 " << failed << " · 中断 " << stopped << " · 未启动 " << unstarted;
    if (missing) std::cerr << " · 缺少报告 " << missing;
    std::cerr << "\n";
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
        if (row.contains("routing") && row.at("routing").empty()) {
            std::cout << "  尚未配置模型 · /provider 配置服务\n";
        } else if (row.contains("routing")) {
            const auto& routes = row.at("routing");
            std::cout << "  主力模型  " << unit_route(routes.at("commander")) << "\n"
                      << "  执行模型  " << unit_route(routes.at("executor")) << "\n";
            if (row.value("permission_mode", "") == "auto" && routes.contains("auditor"))
                std::cout << "  审批模型  " << unit_route(routes.at("auditor")) << "\n";
            std::cout << "  上下文  " << context_summary(row.at("context")) << " · "
                      << printable(row.value("permission_mode", "")) << "\n";
        }
        for (auto field : {"task", "summary", "last_error"})
            if (!row.value(field, "").empty())
                std::cout << "  " << line(row.value(field, ""), width() - 4) << "\n";
        if (!row.at("territory").empty())
            std::cout << "  防区 " << printable(dump(row.at("territory"))) << "\n";
        if (!row.at("changes").empty())
            std::cout << "  已改 " << printable(dump(row.at("changes"))) << "\n";
        for (auto group : {"last_units", "active_units"}) {
            if (!row.contains(group)) continue;
            for (const auto& u : row.at(group))
                std::cout << "  ↳ 第 " << u.value("wave_index", 0) << " 波  " << unit_phase(u)
                          << "  " << printable(u.value("name", "")) << "  " << unit_route(u) << "  "
                          << unit_detail(u, 54) << "\n";
        }
    }
    std::cout.flush();
}

} // namespace kilncode
