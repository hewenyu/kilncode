#include "tui/terminal_internal.hpp"
#include <algorithm>
#include <iostream>
#include <sstream>

namespace kilncode {
namespace tui_detail {

// Keep percentages intact. On narrow screens the cache reading and active
// key take precedence over the directory and optional shortcut hint.
std::string footer(std::string text, int cols, const std::string& action) {
    int room = cols - cells(action) - 2;
    if (room < 4) return cols >= cells(action) ? action : "Ctrl+C";
    if (cells(text) > room) {
        constexpr std::string_view sep = "  │  ";
        std::vector<std::string> fields;
        size_t start = 0;
        for (;;) {
            auto end = text.find(sep, start);
            fields.push_back(text.substr(start, end - start));
            if (end == text.npos) break;
            start = end + sep.size();
        }
        text = fields.front();
        for (size_t i = 1; i < fields.size(); ++i) text += "  " + fields[i];
        if (cells(text) > room && fields.size() == 5) {
            auto& model = fields[0];
            auto& cache = fields[3];
            auto detail = fields[2] + "  " + cache;
            int folder_room = room - cells(model) - cells(detail) - 4;
            if (folder_room >= 4)
                text = model + "  " + line(fields[1], folder_room) + "  " + detail;
            else if (cells(model) + 2 + cells(detail) <= room)
                text = model + "  " + detail;
            else {
                int available = room - cells(cache) - 2;
                if (cells(model) > available && model.find(" · ") != model.npos)
                    model.resize(model.find(" · "));
                if (available > 1) text = line(model, available) + "  " + cache;
                else text = cells(cache) <= room + 1 ? cache : line(model, room);
            }
        } else if (cells(text) > room) text = line(fields.front(), room);
    }
    return text + std::string(cols - cells(text) - cells(action), ' ') + action;
}

std::string Panel::erase(TerminalSize size) const {
    if (above < 0) return {};
    int up = above;
    if (size.cols < previous_cols) {
        // xterm reflows from the bottom up on shrink, skipping whichever
        // row currently holds the cursor. Screen reserves the last cell,
        // but the terminal uses its full width during reflow.
        // When height shrinks too, xterm first discards rows below
        // the cursor. Count only rows guaranteed to survive, otherwise
        // a clipped footer can erase an earlier reply.
        int lost = std::max(0, previous_rows - size.rows);
        int kept = std::max(above + 1, int(previous.size()) - lost);
        for (int i = kept - 1; i >= 0; --i) {
            if (i == up) continue;
            std::string_view rest(previous[i]);
            while (!rest.empty()) {
                auto n = fit(rest, size.cols + 1);
                if (!n || n == rest.size()) break;
                rest.remove_prefix(n);
                ++up;
            }
        }
    }
    std::string out = "\r";
    if (up) out += "\033[" + std::to_string(up) + "A";
    return out + "\033[J";
}

void Panel::clear() {
    if (auto* view = SessionScreen::current()) view->editing(false);
    if (above >= 0) std::cerr << erase(TerminalSize{});
    above = -1;
}

Panel::~Panel() { clear(); }

void Panel::show(const std::vector<std::string>& rows, TerminalSize size, int row, int col,
                 int active, int band, bool placeholder, int offset) {
    if (auto* view = SessionScreen::current()) {
        view->editing(true);
        view->show(size, rows, row, col, active, band, placeholder, offset, title);
        return;
    }
    std::string out = erase(size);
    int cols = size.cols;
    previous_cols = cols;
    previous_rows = size.rows;
    previous.clear();
    previous.reserve(rows.size());
    for (int i = 0; i < int(rows.size()); ++i) {
        if (i) out += "\n";
        bool painted = color && (i == active || (i >= offset && i < band + offset));
        if (painted) {
            if (i == active) out += light ? "\033[48;5;152;38;5;23m" : "\033[48;5;23;38;5;159m";
            else if (placeholder)
                out += light ? "\033[48;5;255;38;5;240m" : "\033[48;5;236;38;5;250m";
            else out += light ? "\033[48;5;255;38;5;234m" : "\033[48;5;236;38;5;255m";
        }
        previous.push_back(line(rows[i], cols));
        out += previous.back();
        // EL paints with the active background without adding spaces
        // that wrap into extra lines when the window narrows.
        if (painted) out += "\033[K\033[0m";
    }
    out += "\r";
    int back = int(rows.size()) - row - 1;
    if (back) out += "\033[" + std::to_string(back) + "A";
    if (col) out += "\033[" + std::to_string(std::min(col, cols)) + "C";
    std::cerr << out << std::flush;
    above = row;
}

// IDs from a shared namespace often differ only in their final component.
// Fit both ends in display cells. The underlying value is never shortened.
std::string menu_text(const std::string& text, int cols) {
    if (cells(text) <= cols) return text;
    if (cols < 5 || text.find("://") != text.npos) return line(text, cols);
    int tail;
    auto start = visible_start(text, 0, text.size(), cols * 3 / 5, tail);
    if (auto slash = text.find('/', start); slash != text.npos) {
        start = slash;
        tail = cells(text.substr(start));
    }
    return text.substr(0, fit(text, cols - tail - 1)) + "…" + text.substr(start);
}

Menu::Menu(const Items& choices) : items(choices) {}

void Menu::filter(const std::string& query, bool slash) {
    const auto key = lower(query);
    std::istringstream input(key);
    std::vector<std::string> words;
    for (std::string word; input >> word;) words.push_back(word);
    int best = 0;
    selected = 0;
    matches.clear();
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (slash) {
            if (!item.value.starts_with(key)) continue;
            if (item.value == key) selected = matches.size();
        } else if (!words.empty()) {
            const auto text = lower(item.value + " " + item.label + " " + item.description);
            if (std::any_of(words.begin(), words.end(), [&](const auto& w) {
                    return text.find(w) == std::string::npos;
                })) continue;
            // Prefer a real model ID over a generated alias and over longer variants.
            int rank = item.label == query ? 4 : lower(item.label) == key ? 3 :
                       item.value == query ? 2 : lower(item.value) == key ? 1 : 0;
            if (rank > best) {
                best = rank;
                selected = matches.size();
            }
        }
        matches.push_back(i);
    }
}

void Menu::move(bool down) {
    if (matches.empty()) return;
    selected = (selected + (down ? 1 : matches.size() - 1)) % matches.size();
}

int Menu::rows(std::vector<std::string>& out, int budget, int cols, size_t current) const {
    if (budget <= 0) return -1;
    if (matches.empty()) {
        out.push_back("  没有匹配项");
        return -1;
    }
    auto count = std::min<size_t>({matches.size(), size_t(budget), max_rows});
    auto first = std::min(matches.size() - count, selected > count / 2 ? selected - count / 2 : 0);
    int column = 0;
    for (auto i : matches)
        column = std::max(column, std::min(cols / 2, cells(items[i].label) + 2));
    int active = -1;
    for (size_t j = first; j < first + count; ++j) {
        if (j == selected) active = int(out.size());
        auto index = matches[j];
        const auto& item = items[index];
        std::string label = item.label;
        int room = cols - (index == current ? 10 : 2);
        if (cells(label) > room) {
            auto alias = " · " + item.value;
            if (!item.value.empty() && label.ends_with(alias)) label.resize(label.size() - alias.size());
            label = menu_text(label, room);
        }
        if (index == current) label += " (当前)";
        if (!item.description.empty() && cells(label) + 7 < cols)
            label += std::string(std::max(2, column - cells(label)), ' ') + item.description;
        out.push_back((j == selected ? "› " : "  ") + label);
    }
    return active;
}

// The same short-lived editor filters choices and accepts provider fields.
// Neither form shares a buffer or history with the conversation.
int inline_prompt(RawInput& raw, const std::string& title, const Items& items, size_t current,
                  const std::function<bool()>& tick, bool mark_current, std::string& query,
                  bool masked, bool can_back, const std::vector<std::string>& completed,
                  bool tab_advances, size_t highlight) {
    Panel panel;
    Menu menu(items);
    menu.filter(query);
    // Backtracking restores the pending choice, while the check mark stays on the active setting.
    const size_t initial = highlight < items.size() ? highlight : current;
    auto focus = std::find(menu.matches.begin(), menu.matches.end(), initial);
    if (focus != menu.matches.end()) menu.selected = size_t(focus - menu.matches.begin());
    const bool picker = !items.empty();
    panel.title = picker ? "选择" : masked ? "密钥 · 隐藏输入" : "填写";
    const std::string prefix = picker ? "筛选  " : "› ";
    size_t cursor = query.size();
    bool dirty = true, pasting = false;
    std::string paste, warning;
    std::chrono::steady_clock::time_point next_tick{};
    for (;;) {
        if (terminating || interrupted) return -2;
        if (tick && tick_due(pasting, next_tick) && tick() && !pasting) return mail_ready;
        if (redraw(raw) || dirty) {
            TerminalSize size;
            int col = 0, room = std::max(0, size.cols - cells(prefix));
            // Mask before measuring or clipping. No partial secret ever reaches the frame.
            std::string mask;
            size_t caret = cursor;
            if (masked) {
                for (size_t i = 0; i < query.size(); i = following(query, i)) {
                    if (i == cursor) caret = mask.size();
                    mask += '*';
                }
                if (cursor == query.size()) caret = mask.size();
            }
            const auto& display = masked ? mask : query;
            auto start = visible_start(display, 0, caret, room, col);
            auto view = std::string_view(display).substr(start);
            // On small screens keep the active field and choices ahead of the recap.
            const int spare = std::max(0, size.rows - 3 - std::min(2, int(items.size())));
            const int shown = std::min(spare, int(completed.size()));
            std::vector<std::string> rows(completed.end() - shown, completed.end());
            if (picker)
                for (auto& row : rows) row = menu_text(row, size.cols);
            // Even in a tiny split pane, keep one selectable row visible.
            if (!picker || size.rows >= 3) rows.push_back(picker ? menu_text(title, size.cols) : title);
            const int field = int(rows.size());
            if (!picker || size.rows >= 2) rows.push_back(prefix + display.substr(start, fit(view, room)));
            int active = -1;
            int budget = std::max(1, size.rows - 3 - shown);
            if (picker)
                active = menu.rows(rows, budget, size.cols, mark_current ? current : items.size());
            if (!warning.empty()) rows.push_back(warning);
            else if (!picker) {
                if (masked && can_back)
                    rows.emplace_back(size.cols >= 38 ? "Enter 下一步 · Esc 返回 · Ctrl+C 取消"
                                                      : "Enter  Esc 返回  Ctrl+C 取消");
                else if (masked) rows.emplace_back("Enter 确认 · Esc 取消");
                else if (can_back) rows.emplace_back("Enter / Tab 下一步 · Esc 返回 · Shift+Tab 上一步 · Ctrl+C 取消");
                else rows.emplace_back("Enter / Tab 下一步 · Esc 取消");
            } else if (menu.matches.empty()) rows.emplace_back("Ctrl+U 清空筛选 · Esc 返回");
            else if (int(menu.matches.size()) > std::min(budget, Menu::max_rows)) {
                rows.push_back("↑↓ " + std::to_string(menu.selected + 1) + "/" +
                               std::to_string(menu.matches.size()) + "  Enter 确认  Esc 返回");
            } else rows.push_back(size.cols >= 34 ? "↑↓ 选择 · Enter 确认 · Esc 返回" : "↑↓ 选择 · Enter · Esc");
            if (picker && int(rows.size()) > size.rows) rows.pop_back(); // navigation hint
            panel.show(rows, size, field, cells(prefix) + col, active);
            dirty = false;
        }
        if (!readable(60)) continue;
        auto key = read_key();
        if (key.empty() || key == "\003" || key == "\004") return -2;
        if (mouse_report(key, picker && !pasting ? &menu : nullptr)) {
            dirty = !readable(0);
            continue;
        }
        if (key == "\033[I" || key == "\033[O") {
            dirty = true;
            continue;
        }
        if (pasting) {
            if (key != "\033[201~") {
                if (paste.size() + key.size() + query.size() > 4096) warning = "输入过长";
                else if (text_key(key) || key == "\r" || key == "\n") paste += key;
                continue;
            }
            pasting = false;
            key = trim(paste);
            if (key.find_first_of("\r\n") != key.npos) warning = "请输入单行文本";
            if (!warning.empty() || key.empty()) {
                dirty = true;
                continue;
            }
        }
        dirty = !readable(0);
        if (key == "\033" || (key == "\033[Z" && (can_back || picker))) return -1;
        if (key == "\r" || key == "\n" ||
            (key == "\t" && ((!picker && !masked) || tab_advances))) {
            if (!warning.empty()) continue;
            if (!picker && !masked && trim(query).empty()) {
                query.clear();
                cursor = 0;
                warning = "此项必填 · Ctrl+C 取消";
                dirty = true;
                continue;
            }
            if (!picker) return 0;
            if (!menu.matches.empty()) return int(menu.matches[menu.selected]);
            continue;
        }
        warning.clear();
        if (key == "\033[200~") {
            paste.clear();
            pasting = true;
        } else if (picker && (key == "\033[A" || key == "\033[B" || key == "\t"))
            menu.move(key != "\033[A");
        else if (key == "\033[D") cursor = previous(query, cursor);
        else if (key == "\033[C") cursor = following(query, cursor);
        else if (key == "\001" || key == "\033[H") cursor = 0;
        else if (key == "\005" || key == "\033[F") cursor = query.size();
        else {
            if (key == "\177" || key == "\b" || key == "\025") {
                if (picker && key == "\025") cursor = query.size();
                auto start = key == "\025" ? 0 : previous(query, cursor);
                query.erase(start, cursor - start);
                cursor = start;
            } else if (key == "\033[3~") query.erase(cursor, following(query, cursor) - cursor);
            else if (text_key(key)) {
                if (query.size() + key.size() > 4096) warning = "输入过长";
                else {
                    query.insert(cursor, key);
                    cursor += key.size();
                }
            }
            if (picker) {
                menu.filter(query);
                if (query.empty() && initial < items.size()) menu.selected = initial;
            }
        }
    }
}

} // namespace tui_detail

int pick_option(const std::string& title, const std::vector<MenuItem>& items, size_t current,
                const std::function<void()>& tick, bool mark_current,
                const std::vector<std::string>& previous, bool tab_advances, size_t highlight,
                std::string* filter) {
    if (items.empty()) return -1;
    tui_detail::RawInput raw;
    std::string query = filter ? *filter : "";
    auto update = [&] {
        if (tick) tick();
        return false;
    };
    int choice = tui_detail::inline_prompt(raw, title, items, current, update, mark_current, query,
                                           false, false, previous, tab_advances, highlight);
    if (choice >= 0 && filter) *filter = std::move(query);
    return choice;
}

std::string read_field(const std::string& title, const std::function<void()>& tick,
                       bool masked, std::string initial, bool* back,
                       const std::vector<std::string>& previous, bool* submitted) {
    tui_detail::RawInput raw;
    auto update = [&] {
        if (tick) tick();
        return false;
    };
    auto result = tui_detail::inline_prompt(raw, title, {}, 0, update, false, initial, masked,
                                            back != nullptr, previous);
    if (back) *back = result == -1;
    if (submitted) *submitted = result == 0;
    return result == 0 ? trim(initial) : "";
}

void Terminal::Frame::open_tasks(bool unsent) {
    static const tui_detail::Items all{{"cancel", "1. 取消任务", "停止当前任务，留在会话中"},
                                       {"background", "2. 后台运行", "退出终端，任务继续运行"},
                                       {"exit", "3. 退出", "停止当前任务并退出"}};
    static const tui_detail::Items local{all.front(), {"exit", "2. 退出并丢弃未发消息", ""}};
    tasks.emplace(unsent ? local : all);
    tasks->filter("");
}

std::string Terminal::Frame::progress(int cols, bool draft) const {
    auto* screen = SessionScreen::current();
    if (screen) return screen->mode_strip(cols, screen->telemetry(), true, draft);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    static constexpr const char* dots[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
    std::string s = panel.color ? dots[(ms / 120) % 10] : "+";
    std::string phase = streaming ? "整理回复" : "思考中";
    s += " " + phase + "… (" + SessionScreen::format_elapsed(ms) + ")";
    std::string keys = draft ? "Enter 纠偏 · Tab 排队 · Esc 中止" : "Esc 中止 · Ctrl+C 任务菜单";
    if (cells(s + "  ·  " + keys) > cols) return line(keys, cols);
    return s + "  ·  " + keys;
}

Terminal::Request::Request(Terminal* owner, std::function<void(TaskAction)> action)
    : owner_(owner), action_(std::move(action)) {
    if (!owner_) return;
    frame_ = std::make_unique<Frame>();
    frame_->running = true;
    if (owner_->route_) frame_->route = owner_->route_();
    poll();
}

Terminal::Request::~Request() { finish(); }

void Terminal::Request::poll() {
    if (!frame_) return;
    auto now = Frame::Clock::now();
    auto* screen = SessionScreen::current();
    const bool color = frame_->panel.color;
    bool due = now >= frame_->repaint;
    bool pulse_due = screen && screen->pulse_dirty() && now >= frame_->pulse_repaint;
    bool stream_due = screen && screen->changed() && !screen->details_open() &&
                      now >= frame_->stream_repaint;
    bool input_or_sig = tui_detail::g_resized || tui_detail::g_resumed || tui_detail::readable(0);
    if (!due && !pulse_due && !stream_due && !input_or_sig) return;

    // Fast body-only streaming flush keeps the live composer input row untouched.
    if (stream_due && !due && !pulse_due && !input_or_sig && screen->editing() && !frame_->tasks) {
        frame_->stream_repaint = now + std::chrono::milliseconds(color ? 33 : 250);
        screen->refresh(true);
        return;
    }

    if (due) frame_->repaint = now + std::chrono::milliseconds(color ? 120 : 1000);
    if (screen && (pulse_due || due)) {
        screen->clear_pulse_dirty();
        frame_->pulse_repaint = now + std::chrono::milliseconds(color ? 50 : 250);
    }
    if (stream_due) frame_->stream_repaint = now + std::chrono::milliseconds(color ? 33 : 250);

    std::string unused;
    auto input = owner_->edit(*frame_, unused, {});
    if (screen && screen->pulse_dirty()) {
        screen->clear_pulse_dirty();
        frame_->pulse_repaint = Frame::Clock::now() + std::chrono::milliseconds(color ? 50 : 250);
    }
    if (input == Input::Pending) return;
    if (input == Input::Background || input == Input::QuitTask) {
        // Restore job control and flush visible text before handing off the TTY.
        auto started = frame_->started;
        finish();
        if (input == Input::Background) {
            try {
                action_(TaskAction::Background);
            } catch (const Cancelled&) {
                throw;
            } catch (const Error& error) {
                std::cerr << "  无法转入后台 · " << printable(error.what()) << " · 任务继续运行\n";
                frame_ = std::make_unique<Frame>();
                frame_->running = true;
                frame_->started = started;
                if (owner_->route_) frame_->route = owner_->route_();
            }
            return;
        }
        action_(TaskAction::Exit);
    }
    interrupted = 1;
    throw Cancelled("interrupted");
}

// Completed lines go to the transcript. Only the uncommitted line is
// repainted above the editor, so partial chunks never overwrite a draft.
void Terminal::Request::append(std::string_view text) {
    if (!frame_ || text.empty()) return;
    if (auto* screen = SessionScreen::current()) {
        const bool first_chunk = !frame_->streaming;
        screen->append_assistant(text);
        frame_->streaming = true;
        const auto now = Frame::Clock::now();
        const auto interval = std::chrono::milliseconds(frame_->panel.color ? 33 : 250);
        if (first_chunk) {
            // Paint the first visible chunk immediately (0ms lag).
            screen->mark_pulse_dirty();
            frame_->stream_repaint = now + interval;
            if (screen->editing() && !screen->details_open()) screen->refresh(true);
        } else if (now >= frame_->stream_repaint) {
            frame_->stream_repaint = now + interval;
            if (screen->editing() && !screen->details_open()) screen->refresh(true);
        }
        return;
    }
    if (!frame_->streaming) frame_->partial = "  • ";
    frame_->streaming = true;
    auto chunk = printable(text);
    auto end = chunk.rfind('\n');
    if (end != std::string::npos) {
        frame_->panel.clear();
        std::cout << frame_->partial << chunk.substr(0, end + 1) << std::flush;
        frame_->partial = chunk.substr(end + 1);
        frame_->repaint = {};
    } else {
        if (frame_->partial == "  • ") frame_->repaint = {};
        frame_->partial += chunk;
    }
}

void Terminal::Request::flush() {
    if (!frame_) return;
    frame_->panel.clear();
    if (frame_->streaming) {
        if (auto* screen = SessionScreen::current()) screen->finish_assistant();
    }
    if (!frame_->partial.empty()) std::cout << frame_->partial << "\n" << std::flush;
    frame_->partial.clear();
    frame_->streaming = false;
    frame_->repaint = {};
    frame_->stream_repaint = {};
    frame_->pulse_repaint = {};
}

void Terminal::Request::retract() {
    if (!frame_) return;
    frame_->panel.clear();
    if (frame_->streaming) {
        if (auto* screen = SessionScreen::current()) screen->retract_assistant();
    }
    frame_->partial.clear();
    frame_->streaming = false;
    frame_->repaint = {};
    frame_->stream_repaint = {};
    frame_->pulse_repaint = {};
    frame_.reset();
}

void Terminal::Request::finish() {
    // A signal can arrive between transport polls, without passing through read_key().
    if (frame_ && interrupted) owner_->paste_state_ = {};
    flush();
    frame_.reset();
}

} // namespace kilncode
