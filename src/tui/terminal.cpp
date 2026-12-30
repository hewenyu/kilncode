#include "tui/terminal_internal.hpp"
#include <algorithm>
#include <cctype>
#include <iostream>

namespace kilncode {

using namespace tui_detail;

bool Terminal::details_key(const std::string& key, bool pasting) {
    auto* screen = SessionScreen::current();
    if (!screen) return false;
    if (!screen->details_open()) {
        if (pasting || key != "\024") return false;
        details_paste_ = false;
    } else if (paste_packet(key, details_paste_)) return true;
    if (key == "\024" || key == "\033" || key == "\003") {
        screen->toggle_details();
        if (!g_raw_active) screen->restore_session_input();
    } else screen->scroll(key);
    return true;
}

void Terminal::refresh_screen() {
    auto* screen = SessionScreen::current();
    if (!screen) return;
    if (!g_raw_active && !screen->in_overlay()) {
        // During tools, handle navigation and interruption immediately. Track
        // paste delimiters in the deferred input until the editor consumes it.
        auto& queued = screen->typeahead;
        if (queued.empty()) typeahead_paste_ = paste_state_.pasting;
        for (int n = 0; n < 8192 && queued.size() < 4096 && device_readable(0); ++n) {
            auto key = read_device_key();
            if (key.empty()) break;
            if (mouse_report(key) || details_key(key, typeahead_paste_)) continue;
            if (!paste_packet(key, typeahead_paste_) && key == "\033" && screen->elapsed_ms() >= 0) {
                interrupted = 1;
                break;
            }
            // Coalesce only paste text. A full 128 KiB paste must leave room
            // for its terminator and an interrupt, without unbounded buffering.
            if (typeahead_paste_ && paste_text(key) && !queued.empty() &&
                queued.back().size() < 128 && paste_text(queued.back()))
                queued.back() += key;
            else queued.push_back(std::move(key));
        }
    }
    screen->refresh();
}

void Terminal::clear_screen(const std::string& notice) {
    if (auto* screen = SessionScreen::current()) screen->clear(notice);
    else std::cerr << notice << "\n";
}

Input Terminal::next(std::string& prompt, const std::function<bool()>& tick) {
    Frame frame;
    return edit(frame, prompt, tick);
}

Input Terminal::edit(Frame& frame, std::string& prompt, const std::function<bool()>& tick) {
    auto& raw = frame.raw;
    auto& panel = frame.panel;
    const bool running = frame.running;
    auto& mentions = frame.mentions;
    Menu menu(slash_commands());
    bool help = false, dismissed = running, cleared = false;
    Frame::Clock::time_point quit_until{};
    auto& [pasting, overflow, paste_cr, paste_room, paste] = paste_state_;
    std::string status, query;
    auto& text = input_.text;
    auto browsing_draft = [&] { return position_ < history_.size() && !draft_.text.empty(); };
    auto slash = [&] {
        return !running && !help && !dismissed && text.starts_with('/') &&
               text.find_first_of(" \t\n") == std::string::npos;
    };
    auto reset = [&] {
        input_ = {};
        draft_ = {};
        paste.clear();
        cursor_ = 0;
        position_ = history_.size();
        pasting = paste_cr = help = dismissed = overflow = false;
        if (!displaced_.text.empty()) {
            input_ = std::move(displaced_);
            displaced_ = {};
            cursor_ = displaced_cursor_;
        }
    };
    auto clear_input = [&] {
        reset();
        if (SessionScreen::current()) {
            // A cancelled draft is editor state, not a transcript entry.
            cleared = true;
        } else {
            panel.clear();
            std::cerr << "^C\n";
        }
    };

    auto cut = [&](size_t start, size_t end) {
        if (start == end) return;
        if (!login_argument(text)) {
            cut_ = input_;
            cut_.erase(end, text.size() - end);
            cut_.erase(0, start);
        }
        input_.erase(start, end - start);
        cursor_ = start;
    };
    const Items setup_options{{"/provider", "/provider", "配置自定义提供商"}};
    Menu setup(setup_options);
    setup.filter("");
    bool onboarding = false;
    auto prefix = [&](int cols) {
        auto label = running ? std::string("  › ") : prefix_ + " › ";
        return cells(label) + 4 <= cols ? label : "› ";
    };
    auto draw = [&] {
        TerminalSize size;
        panel.title = cleared ? "^C  已清空草稿" : frame.tasks ? "任务" : running ? "回复" : help ? "快捷键" :
                      onboarding ? "首次连接" : slash() ? "命令" : mentions.visible ? "引用" : "输入";
        if (frame.tasks) {
            std::vector<std::string> rows;
            if (size.rows >= 3) rows.emplace_back("任务仍在运行");
            int active = frame.tasks->rows(rows, std::max(1, size.rows - 2), size.cols);
            if (int(rows.size()) < size.rows)
                rows.emplace_back(size.cols >= 38 ? "↑↓ 或数字选择 · Enter 确认 · Esc 返回"
                                                   : "↑↓/数字  Enter 确认  Esc 返回");
            panel.show(rows, size, active, 0, active);
            return;
        }
        auto label = prefix(size.cols);
        int indent = cells(label);
        std::string preview;
        std::string_view view(text);
        auto caret = cursor_;
        if (pasting && !paste.empty() && !overflow) {
            preview = text;
            // Avoid laying out the entire unfinished block on every network poll.
            const std::string_view paste_preview = paste.size() > 256 ? "[粘贴中…]" : std::string_view(paste);
            preview.insert(cursor_, paste_preview);
            caret += paste_preview.size();
            view = preview;
        }
        if (login_argument(view)) view = "/login ***";
        Wrapped layout(view, input_.blocks, std::min(caret, view.size()), size.cols - indent);
        // Bound the live preview even for a response with no line breaks.
        // Once committed, the unabridged line is printed exactly once.
        std::vector<std::string> rows;
        if (running && !frame.partial.empty() && size.rows >= 3) {
            int room = std::min(4, std::max(1, size.rows - 4));
            std::string_view rest(frame.partial);
            while (!rest.empty() && int(rows.size()) < room) {
                auto n = fit(rest, size.cols);
                if (int(rows.size()) == room - 1 && n < rest.size()) {
                    int col = 0;
                    auto start = visible_start(frame.partial, 0, frame.partial.size(), size.cols - 1, col);
                    rows.push_back("…" + frame.partial.substr(start));
                    break;
                }
                if (!n) break;
                rows.emplace_back(rest.substr(0, n));
                rest.remove_prefix(n);
            }
        }
        if (cleared && !size.framed && size.rows > 2) rows.emplace_back("^C  已清空草稿");
        if (!frame.notice.empty() && int(rows.size()) + 2 < size.rows)
            rows.push_back(frame.notice);
        if ((!displaced_.text.empty() || (text.empty() && browsing_draft())) &&
            int(rows.size()) + 2 < size.rows)
            rows.emplace_back(text.empty() ? "原草稿已保留 · Ctrl+D 恢复"
                                           : "原草稿已保留 · 重新排队或发送后恢复");
        if (has_queued() && int(rows.size()) + 2 < size.rows) {
            auto count = std::to_string(queued_.size()) + " 条";
            rows.push_back((queue_paused_ ? "队列已暂停 " : "已排队 ") + count +
                           (queue_paused_ ? " · 退出会丢弃" : "") + " · Shift+← 或 Alt+↑ 取回编辑");
            if (int(rows.size()) + 4 < size.rows) rows.push_back("  ↳ " + queued_.back().expand(true));
        }
        const int offset = int(rows.size());
        int padding = size.rows - offset >= 4 && (!(slash() || onboarding || help) || size.rows >= 6) ? 1 : 0;
        int menu_room = mentions.visible ? 2 : 0;
        int limit = std::clamp(size.rows - offset - 2 * padding - menu_room - 1, 1, 6);
        int first = std::max(0, layout.row - limit + 1);
        int row = padding + layout.row - first;
        rows.resize(offset + padding);
        for (int i = first; i < std::min(int(layout.rows.size()), first + limit); ++i) {
            auto content = i == first ? label : std::string(indent, ' ');
            if (!view.empty()) content += layout.rows[i].text;
            else {
                int room = size.cols - indent;
                if (running)
                    content += room >= 36 ? "可先写下一条，回复结束后按 Enter 发送" : "可先写下一条";
                else if (room >= cells("输入任务，或按 / 查看命令")) content += "输入任务，或按 / 查看命令";
                else if (room >= cells("输入任务，/ 查看命令")) content += "输入任务，/ 查看命令";
                else content += room >= cells("/ 查看命令") ? "/ 查看命令" : "/";
            }
            rows.push_back(std::move(content));
        }
        if (padding) rows.emplace_back();
        int band = int(rows.size()) - offset;
        int available = size.rows - int(rows.size()) - 1;
        int active = -1;
        if (help && available > 0) {
            const char* shortcuts[] = {"快捷键  ·  Esc 收起", "  /model  模型   /provider  提供商",
                                       SessionScreen::current() ? "  Ctrl+T  执行详情   Esc  返回或中止任务"
                                                                : "  Esc  返回或中止模型请求",
                                       "  /effort  推理强度   /window  上下文窗口",
                                       "  /clear  新对话   Ctrl+L  只清屏",
                                       "  滚轮 / PgUp / PgDn  回看   End  回到底部",
                                       "  @  引用文件或协作者   ←→  切换分类",
                                       "  Tab  回复时排队   Shift+← 或 Alt+↑  取回",
                                       "  ↑↓  移动光标或浏览历史   Ctrl+R  搜索历史",
                                       "  Shift+Enter 或 Alt+Enter  换行   Tab  补全",
                                       "  Ctrl+A / E  行首 / 行尾   Ctrl+U / K  剪切至行首 / 行尾",
                                       "  Ctrl+W  剪切上个词   Ctrl+Y  粘回",
                                       "  Ctrl+G  快捷键   Ctrl+C  清空草稿，连按两次退出"};
            for (auto hint : shortcuts) {
                if (!available--) break;
                rows.emplace_back(hint);
            }
        } else if (mentions.visible && available > 0) {
            active = mentions.draw(rows, available, size.cols);
        } else if ((onboarding || slash()) && available > 0) {
            if (onboarding && available >= 5) {
                rows.emplace_back(size.cols >= 42 ? "连接模型服务 · 准备好 Base URL 和 API 密钥"
                                                   : "连接模型服务 · Base URL 和 API 密钥");
                --available;
            }
            auto& choices = onboarding ? setup : menu;
            active = choices.rows(rows, std::max(1, available - 1), size.cols);
            if (available > 1) {
                if (onboarding) rows.emplace_back("Enter 开始配置 · Esc 收起");
                else rows.emplace_back(size.cols >= 38 ? "↑↓ 选择 · Tab 补全 · Esc 收起" : "↑↓ 选择  Tab 补全  Esc");
            }
        }
        if (size.rows > 1) {
            if (overflow) rows.emplace_back("超过 128 KiB，已保留草稿");
            else if (running) rows.push_back(frame.progress(size.cols, !view.empty()));
            else {
                std::string hint = help ? "Ctrl+C 收起" : !view.empty() ? "Ctrl+C 清空" :
                                   quit_until != Frame::Clock::time_point{} ? "再按 Ctrl+C 退出" : "Ctrl+C ×2 退出";
                if (!help && SessionScreen::current() && cells(status + "  Ctrl+T 详情  " + hint) <= size.cols)
                    hint = "Ctrl+T 详情  " + hint;
                rows.push_back(footer(status, size.cols, hint));
            }
        }
        panel.show(rows, size, row + offset, indent + layout.col, active, band, view.empty(), offset);
    };

    bool dirty = true;
    int budget = 8192; // Never starve the network pump behind a large paste.
    std::chrono::steady_clock::time_point next_tick{};
    for (;;) {
        if (terminating || (running && interrupted)) return Input::Exit;
        if (quit_until != Frame::Clock::time_point{} && Frame::Clock::now() >= quit_until) {
            quit_until = {};
            cleared = false;
            dirty = true;
        }
        if (interrupted) {
            interrupted = 0;
            if (help) {
                help = false;
            } else {
                if (text.empty() && !pasting && !overflow) return Input::Exit;
                clear_input();
            }
            dirty = true;
        }
        if (tick && tick_due(pasting, next_tick) && tick() && !pasting) return Input::Mail;
        if (redraw(raw)) dirty = true;
        if (!running && !pasting) {
            auto next = status_ ? status_() : "? 快捷键";
            if (next != status) {
                status = std::move(next);
                dirty = true;
            }
        }
        // Reject accidental inline credentials before a subsequent edit can
        // separate the argument from the command or copy it into the cut buffer.
        if (login_argument(text) && text != "/login ***") {
            input_ = {"/login ***", {}};
            cursor_ = text.size();
        }
        bool setup_visible = !running && text.empty() && !pasting && !dismissed && !help && needs_key_ && needs_key_();
        if (setup_visible != onboarding) {
            onboarding = setup_visible;
            setup.selected = 0;
            dirty = true;
        }
        if (!pasting && !frame.tasks) mentions.update(text, cursor_, root_, peers_);
        if (!slash()) query.clear();
        else if (query != text) menu.filter(query = text, true);
        // Handle a second buffered Ctrl+C before writing more to a slow PTY.
        if (dirty && (quit_until == Frame::Clock::time_point{} || !readable(0))) draw();
        dirty = false;
        if (running) {
            if (!budget-- || !readable(0)) return Input::Pending;
        } else if (!readable(60)) continue;
        auto key = read_key();
        if (key == "\033[I" || key == "\033[O") {
            dirty = true;
            continue;
        }
        if (key.empty()) return Input::Exit;
        Menu* hovered = pasting || help || frame.tasks ? nullptr :
                        mentions.visible ? &mentions.menu : slash() ? &menu : nullptr;
        if (mouse_report(key, hovered)) {
            dirty = !readable(0);
            continue;
        }
        if (details_key(key, pasting || frame.menu_paste)) {
            quit_until = {};
            cleared = false;
            dirty = !readable(0);
            continue;
        }
        if (frame.tasks) {
            auto& choices = *frame.tasks;
            if (key == "\003") return Input::Exit;
            if (paste_packet(key, frame.menu_paste)) continue;
            if (key == "\033") frame.tasks.reset();
            else if (key == "\033[A") choices.move(false);
            else if (key == "\033[B" || key == "\t") choices.move(true);
            // The same number can mean background or exit. Only Enter commits.
            else if (key.size() == 1 && key[0] >= '1' && key[0] <= '9' &&
                     size_t(key[0] - '1') < choices.items.size())
                choices.selected = size_t(key[0] - '1');
            else if (key == "\r" || key == "\n") {
                const auto& selected = choices.items[choices.selected].value;
                if (selected == "background") return Input::Background;
                if (selected == "exit") return Input::QuitTask;
                return Input::Exit;
            }
            dirty = true;
            continue;
        }
        if (!pasting && !help && mentions.visible && key == "\033") {
            mentions.visible = false;
            dirty = true;
            continue;
        }
        if (running && key == "\003" && text.empty() && !pasting && !overflow) {
            frame.open_tasks(has_queued() || !displaced_.text.empty() || browsing_draft());
            dirty = true;
            continue;
        }
        if (running && (key == "\003" || (!pasting && key == "\033"))) {
            paste_state_ = {};
            return Input::Exit;
        }
        if (!pasting && !help && text.empty() && (key == "\004" || key == "\003") &&
            (browsing_draft() || !displaced_.text.empty())) {
            if (browsing_draft()) {
                position_ = history_.size();
                input_ = std::move(draft_);
                cursor_ = draft_cursor_;
            } else reset();
            dirty = true;
            continue;
        }
        if (!pasting && !help && key == "\004" && text.empty()) return Input::Exit;
        if (key == "\003") {
            if (help) {
                help = false;
            } else {
                auto now = Frame::Clock::now();
                if (!text.empty() || pasting || overflow) clear_input();
                else if (now < quit_until) return Input::Exit;
                if (text.empty()) quit_until = now + std::chrono::seconds(1);
            }
            dirty = true;
            continue;
        }
        quit_until = {};
        cleared = false;
        if (pasting) {
            if (key == "\033[201~") {
                pasting = false;
                if (!overflow) cursor_ += input_.paste(cursor_, paste);
                paste.clear();
                dirty = true;
            } else if (!overflow && paste_text(key)) {
                for (char c : key) {
                    if (c != '\n' || !paste_cr) paste += c == '\r' ? '\n' : c;
                    paste_cr = c == '\r';
                }
                overflow = paste.size() > paste_room;
            }
            continue;
        }
        dirty = !readable(0);
        if (overflow) {
            overflow = false;
            if (key == "\n" || key == "\r" || key == "\t") continue;
        }
        frame.notice.clear();
        if (key == "\014" && !running) {
            clear_screen("已清屏 · 保留当前对话和草稿");
            dirty = true;
            continue;
        }
        if (!help && SessionScreen::current() && SessionScreen::current()->scroll(key)) {
            dirty = true;
            continue;
        }
        if (!help && mentions.visible) {
            auto& choices = mentions.menu;
            if (key == "\033[A" || key == "\033[B") {
                choices.move(key == "\033[B");
                continue;
            }
            if (key == "\033[C" || key == "\033[D") {
                mentions.scope = (mentions.scope + (key == "\033[C" ? 1 : 2)) % 3;
                mentions.filter();
                continue;
            }
            if (!choices.matches.empty() && (key == "\t" || key == "\r" || key == "\n")) {
                auto value = choices.items[choices.matches[choices.selected]].value;
                auto start = mentions.start, end = mentions.end;
                bool add_space = end == text.size() || text[end] != ' ';
                if (input_.bytes() - (end - start) + value.size() + add_space > input_limit) {
                    overflow = true;
                    continue;
                }
                input_.erase(start, end - start);
                if (add_space) value += ' ';
                text.insert(start, value);
                cursor_ = start + value.size() + !add_space;
                continue;
            }
        }
        if (has_queued() && (key == "\033[1;2D" || key == "\033[1;3A")) {
            if (!text.empty()) {
                if (!displaced_.text.empty()) {
                    frame.notice = "请先完成当前编辑，原草稿仍保留";
                    continue;
                }
                displaced_ = std::move(input_);
                displaced_cursor_ = cursor_;
            }
            input_ = std::move(queued_.back());
            queued_.pop_back();
            if (!has_queued()) queue_paused_ = false;
            cursor_ = text.size();
            position_ = history_.size();
            help = false;
            continue;
        }
        if (running && key == "\t") {
            auto value = trim(input_.expand(false));
            if (value.empty()) continue;
            if (local_input(value)) frame.notice = "本地命令和协作指令不能排队，请在空闲时发送";
            else if (queued_.size() >= 8) frame.notice = "队列已满，已保留草稿";
            else if (queue_paused_ || !route_ || frame.route != route_() ||
                     (has_queued() && queue_route_ != frame.route)) {
                pause_queue();
                frame.notice = "队列已暂停，请核对模型后重新发送";
            } else {
                queue_route_ = frame.route;
                queued_.push_back(std::move(input_));
                reset();
            }
            continue;
        }
        // Never block the transport on a picker or implicitly queue a second request.
        if (running && (key == "\r" || key == "\n" || key == "\022" || key == "\007")) continue;
        if (!running && (key == "\007" || (text.empty() && key == "?"))) {
            help = !help;
            continue;
        }
        if (key == "\033" || (help && key == "\004")) {
            if (help) help = false;
            else dismissed = true;
            continue;
        }
        help = false;
        if (key == "\022") {
            if (history_.empty()) continue;
            Items choices;
            for (auto it = history_.rbegin(); it != history_.rend(); ++it)
                choices.push_back({{}, it->expand(true), {}});
            panel.clear();
            std::string search;
            auto result = inline_prompt(raw, "搜索历史", choices, choices.size(), tick, false, search);
            if (result == mail_ready) return Input::Mail;
            if (result >= 0) {
                input_ = history_[history_.size() - 1 - result];
                cursor_ = text.size();
                position_ = history_.size();
                dismissed = true;
            }
            dirty = true;
            continue;
        }
        if (key == "\033[200~") {
            pasting = true;
            paste_cr = false;
            paste_room = input_limit - input_.bytes();
            continue;
        }
        auto enter = key == "\r" || key == "\n";
        bool down = key == "\033[B";
        if (key == "\033[A" || down) {
            if (slash() && !menu.matches.empty()) {
                menu.move(down);
                continue;
            }
            if (onboarding && (down || !position_ || setup.selected)) {
                setup.move(down);
                continue;
            }
            TerminalSize size;
            Wrapped layout(text, input_.blocks, cursor_, size.cols - cells(prefix(size.cols)));
            int target = layout.row + (down ? 1 : -1);
            if (target >= 0 && target < int(layout.rows.size())) {
                cursor_ = layout.position(target);
            } else if (down ? position_ < history_.size() : position_ > 0) {
                if (position_ == history_.size()) {
                    draft_ = input_;
                    draft_cursor_ = cursor_;
                }
                if (down) ++position_;
                else --position_;
                input_ = position_ == history_.size() ? draft_ : history_[position_];
                cursor_ = position_ == history_.size() ? draft_cursor_ : text.size();
                dismissed = true;
            }
            continue;
        }
        if (onboarding && (enter || key == "\t")) {
            text = setup.items[setup.selected].value;
            cursor_ = text.size();
            dismissed = true;
            if (!enter) continue;
        }
        if (slash() && !menu.matches.empty() && (enter || key == "\t")) {
            const auto& item = menu.items[menu.matches[menu.selected]];
            if (key == "\t" || item.value != text) {
                // Never execute a destructive or argument-taking command by prefix.
                bool complete = key == "\t" || item.value == "/exit" || item.value == "/quit" ||
                                item.value == "/rollback" || item.value == "/clean" || item.value == "/clear" ||
                                item.label.find('<') != std::string::npos;
                input_ = {item.value + (complete ? " " : ""), {}};
                cursor_ = text.size();
                if (complete) continue;
            }
        }
        if (key == "\033\r" || key == "\033\n" || key == "\033[13;2u" ||
            key == "\033[27;2;13~" || key == "\033[13;3u") {
            if (input_.bytes() < input_limit) text.insert(cursor_++, 1, '\n');
        } else if (enter && cursor_ == text.size() && text.ends_with('\\')) {
            text.back() = '\n';
        } else if (enter) {
            bool hidden = login_argument(text);
            prompt = hidden ? "/login ***" : trim(input_.expand(false));
            panel.clear();
            if (auto* view = SessionScreen::current()) view->follow(prompt);
            std::cerr << prefix_ << " › " << (hidden ? prompt : printable(input_.expand(true))) << "\n";
            if (!hidden) remember(std::move(input_), prompt);
            reset();
            return Input::Line;
        } else if (key == "\177" || key == "\b" || key == "\025" || key == "\027") {
            size_t p = previous(text, cursor_);
            if (key == "\025") p = line_start(text, cursor_);
            if (key == "\027") {
                p = cursor_;
                while (p && std::isspace(static_cast<unsigned char>(text[p - 1]))) --p;
                while (p && !std::isspace(static_cast<unsigned char>(text[p - 1]))) --p;
            }
            if (key == "\025" || key == "\027") cut(p, cursor_);
            else {
                input_.erase(p, cursor_ - p);
                cursor_ = p;
            }
            if (text.empty()) dismissed = false;
        } else if (key == "\013") {
            auto end = line_end(text, cursor_);
            cut(cursor_, end == cursor_ && end < text.size() ? end + 1 : end);
        } else if (key == "\031") {
            if (input_.bytes() + cut_.bytes() <= input_limit) {
                input_.insert(cursor_, cut_);
                cursor_ += cut_.text.size();
            } else overflow = true;
        } else if (key == "\033[3~" || key == "\004")
            input_.erase(cursor_, following(text, cursor_) - cursor_);
        else if (key == "\033[D") cursor_ = previous(text, cursor_);
        else if (key == "\033[C") cursor_ = following(text, cursor_);
        else if (key == "\001" || key == "\033[H" || key == "\033OH" || key == "\033[1~" || key == "\033[7~")
            cursor_ = line_start(text, cursor_);
        else if (key == "\005" || key == "\033[F" || key == "\033OF" || key == "\033[4~" || key == "\033[8~")
            cursor_ = line_end(text, cursor_);
        else if (key == "\t" || text_key(key)) {
            if (text.empty()) dismissed = false;
            if (input_.bytes() + key.size() <= input_limit) {
                text.insert(cursor_, key);
                cursor_ += key.size();
            } else overflow = true;
        }
    }
}

} // namespace kilncode
