#include "tui/terminal.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <ftxui/screen/string.hpp>
#include <iostream>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>

namespace kilncode {
namespace {
volatile std::sig_atomic_t g_resumed = 0;
volatile std::sig_atomic_t g_resized = 0;
termios g_saved_term{};
volatile std::sig_atomic_t g_raw_active = 0;

void handle_sigtstp(int) {
    if (g_raw_active) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_term);
        static constexpr char kLeave[] = "\033[?2004l\r\033[2K";
        auto n = ::write(STDERR_FILENO, kLeave, sizeof(kLeave) - 1);
        (void)n;
    }
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
}

void handle_sigcont(int) {
    g_resumed = 1;
}

void handle_sigwinch(int) {
    g_resized = 1;
}

class RawInput {
    termios saved_{};
    struct sigaction prev_tstp_{};
    struct sigaction prev_cont_{};
    struct sigaction prev_winch_{};

  public:
    void apply_raw() const {
        auto raw = saved_;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_iflag &= ~ICRNL;
        // Handle Ctrl+C as an editor key even on PTYs without a foreground
        // group. Keep job control enabled and restore VINTR before each task.
        raw.c_cc[VINTR] = _POSIX_VDISABLE;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) system_error("set terminal mode");
        std::cerr << "\033[?2004h" << std::flush;
    }
    void install_tstp() const {
        struct sigaction st{};
        st.sa_handler = handle_sigtstp;
        sigemptyset(&st.sa_mask);
        sigaction(SIGTSTP, &st, nullptr);
    }
    RawInput() {
        if (tcgetattr(STDIN_FILENO, &saved_) != 0) system_error("read terminal settings");
        g_saved_term = saved_;
        g_raw_active = 1;
        g_resumed = 0;
        g_resized = 0;
        struct sigaction st{}, sc{}, sw{};
        st.sa_handler = handle_sigtstp;
        sc.sa_handler = handle_sigcont;
        sw.sa_handler = handle_sigwinch;
        sigemptyset(&st.sa_mask);
        sigemptyset(&sc.sa_mask);
        sigemptyset(&sw.sa_mask);
        sigaction(SIGTSTP, &st, &prev_tstp_);
        sigaction(SIGCONT, &sc, &prev_cont_);
        sigaction(SIGWINCH, &sw, &prev_winch_);
        apply_raw();
    }
    ~RawInput() {
        g_raw_active = 0;
        g_resized = 0;
        sigaction(SIGTSTP, &prev_tstp_, nullptr);
        sigaction(SIGCONT, &prev_cont_, nullptr);
        sigaction(SIGWINCH, &prev_winch_, nullptr);
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
        std::cerr << "\033[?2004l" << std::flush;
    }
};

size_t previous(const std::string& s, size_t pos) {
    if (pos) --pos;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xc0) == 0x80)
        --pos;
    return pos;
}

size_t following(std::string_view s, size_t pos) {
    if (pos < s.size()) ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xc0) == 0x80)
        ++pos;
    return pos;
}

struct Screen {
    int cols, rows;
    Screen() {
        winsize ws{};
        ioctl(STDERR_FILENO, TIOCGWINSZ, &ws);
        // Keep the last column free so the terminal never wraps a frame row.
        cols = std::max(1, (ws.ws_col ? ws.ws_col : 80) - 1);
        rows = ws.ws_row ? ws.ws_row : 24;
    }
};

int width(std::string_view s) {
    return ftxui::string_width(std::string(s));
}
size_t fit(std::string_view s, int cells) {
    if (cells <= 0) return 0;
    size_t pos = 0;
    while (pos < s.size()) {
        auto next = following(s, pos);
        cells -= width(s.substr(pos, next - pos));
        if (cells < 0) break;
        pos = next;
    }
    return pos;
}

std::string line(std::string_view s, int cols) {
    if (cols <= 0) return {};
    auto text = printable(s);
    for (auto& c : text)
        if (c == '\n' || c == '\t') c = ' ';
    auto end = fit(text, cols);
    if (end == text.size()) return text;
    return text.substr(0, fit(text, cols - 1)) + "…";
}

// Drop whole fields from the right instead of leaving half a percentage or
// key hint on a narrow screen. Keep the active model visible at all sizes.
std::string footer(std::string text, int cols) {
    while (width(text) > cols) {
        auto split = text.rfind("  │  ");
        if (split == text.npos) break;
        text.resize(split);
    }
    return text;
}

// Repaint only the rows belonging to this prompt. Leave transcript scrollback
// and the approval screen alone. Coordinates are display cells, not bytes.
struct InlinePanel {
    int above = -1;
    bool color = !std::getenv("NO_COLOR");

    void clear() {
        if (above < 0) return;
        std::cerr << "\r";
        if (above) std::cerr << "\033[" << above << "A";
        std::cerr << "\033[J";
        above = -1;
    }
    ~InlinePanel() { clear(); }

    void show(const std::vector<std::string>& rows, int cols, int row, int col, int active = -1) {
        std::string out;
        for (int i = 0; i < int(rows.size()); ++i) {
            if (i) out += "\n";
            if (color && i == active) out += "\033[38;5;109m";
            if (color && i == int(rows.size()) - 1 && i != row) out += "\033[2m";
            out += line(rows[i], cols);
            if (color) out += "\033[0m";
        }
        out += "\r";
        int back = int(rows.size()) - row - 1;
        if (back) out += "\033[" + std::to_string(back) + "A";
        if (col) out += "\033[" + std::to_string(std::min(col, cols)) + "C";
        clear();
        std::cerr << out << std::flush;
        above = row;
    }
};

std::string lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

using Items = std::vector<MenuItem>;
struct Menu {
    const Items& items;
    std::vector<size_t> matches;
    size_t selected = 0;

    explicit Menu(const Items& choices) : items(choices) {}
    void filter(const std::string& query, bool slash = false) {
        auto key = lower(query);
        selected = 0;
        matches.clear();
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& item = items[i];
            if (slash ? item.value.starts_with(key)
                      : lower(item.value + " " + item.label + " " + item.description).find(key) !=
                            std::string::npos) {
                if (slash && item.value == key) selected = matches.size();
                matches.push_back(i);
            }
        }
    }
    void move(bool down) {
        if (matches.empty()) return;
        selected = (selected + (down ? 1 : matches.size() - 1)) % matches.size();
    }
    int rows(std::vector<std::string>& out, int budget, int cols,
             size_t current = std::string::npos) const {
        if (budget <= 0) return -1;
        if (matches.empty()) {
            out.push_back("  没有匹配项");
            return -1;
        }
        auto count = std::min<size_t>({matches.size(), size_t(budget), 7});
        auto first = std::min(matches.size() - count, selected > count / 2 ? selected - count / 2 : 0);
        int column = 0;
        for (auto i : matches)
            column = std::max(column, std::min(cols / 2, width(items[i].label) + 2));
        int active = -1;
        for (size_t j = first; j < first + count; ++j) {
            if (j == selected) active = int(out.size());
            auto index = matches[j];
            const auto& item = items[index];
            std::string label = item.label;
            if (index == current) label = line(label, cols - 10) + " (当前)";
            if (!item.description.empty() && width(label) + 7 < cols)
                label += std::string(std::max(2, column - width(label)), ' ') + item.description;
            out.push_back((j == selected ? "› " : "  ") + label);
        }
        return active;
    }
};

// Read one UTF-8 character or one terminal escape sequence. A lone Esc closes
// the active view. Bracketed paste delimiters never enter the draft.
int pending_byte = -1;
std::string read_key() {
    char ch{};
    if (pending_byte >= 0) {
        ch = static_cast<char>(pending_byte);
        pending_byte = -1;
    } else if (::read(STDIN_FILENO, &ch, 1) != 1) return {};
    std::string key(1, ch);
    unsigned char u = ch;
    int limit = ch == 27 ? 32 : u < 0xc0 ? 1 : u < 0xe0 ? 2 : u < 0xf0 ? 3 : 4;
    while (int(key.size()) < limit) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (poll(&fd, 1, 35) <= 0 || ::read(fd.fd, &ch, 1) != 1) break;
        key += ch;
        if (u != 27) continue;
        if (key.size() == 2) {
            if (ch == '\r' || ch == '\n') break;
            if (ch != '[' && ch != 'O') {
                pending_byte = static_cast<unsigned char>(ch);
                return "\033";
            }
        } else if (key[1] == 'O' || (ch >= '@' && ch <= '~')) break;
    }
    return key;
}

bool redraw(RawInput& raw) {
    if (!g_resumed && !g_resized) return false;
    if (g_resumed) {
        raw.install_tstp();
        raw.apply_raw();
    }
    g_resumed = 0;
    g_resized = 0;
    return true;
}

bool readable(int wait) {
    if (pending_byte >= 0) return true;
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    auto ready = poll(&fd, 1, wait);
    if (ready < 0 && errno != EINTR) system_error("terminal poll");
    return ready > 0;
}

// A delayed paste terminator must not stall the control socket. Throttle
// callbacks during a burst instead of pumping once for every pasted byte.
bool tick_due(bool pasting, std::chrono::steady_clock::time_point& next) {
    auto now = std::chrono::steady_clock::now();
    if (pasting && now < next) return false;
    next = now + std::chrono::milliseconds(50);
    return true;
}

bool text_key(const std::string& key) {
    return !key.empty() && static_cast<unsigned char>(key[0]) >= ' ' && key[0] != 127;
}

size_t line_start(const std::string& s, size_t pos) {
    return pos == 0 ? 0 : s.rfind('\n', pos - 1) + 1;
}
size_t line_end(const std::string& s, size_t pos) {
    return std::min(s.find('\n', pos), s.size());
}

size_t visible_start(const std::string& text, size_t begin, size_t caret, int room, int& col) {
    col = 0;
    while (caret > begin) {
        auto prev = previous(text, caret);
        int w = width(std::string_view(text).substr(prev, caret - prev));
        if (col + w > room) break;
        caret = prev;
        col += w;
    }
    return caret;
}

// The same short-lived editor filters choices and accepts provider fields.
// Neither form shares a buffer or history with the conversation.
int inline_prompt(const std::string& title, const Items& items, size_t current,
                  const std::function<void()>& tick, bool mark_current, std::string& query) {
    RawInput raw;
    InlinePanel panel;
    Menu menu(items);
    menu.filter(query);
    if (current < items.size()) menu.selected = current;
    const bool picker = !items.empty();
    const std::string prefix = picker ? "筛选  " : "› ";
    size_t cursor = 0;
    bool dirty = true, pasting = false;
    std::string paste, warning;
    std::chrono::steady_clock::time_point next_tick{};
    for (;;) {
        if (terminating || interrupted) return -2;
        if (tick && tick_due(pasting, next_tick)) tick();
        if (redraw(raw) || dirty) {
            Screen size;
            int col = 0, room = std::max(0, size.cols - width(prefix));
            auto start = visible_start(query, 0, cursor, room, col);
            auto view = std::string_view(query).substr(start);
            std::vector<std::string> rows{title, prefix + query.substr(start, fit(view, room))};
            int active = -1;
            if (picker)
                active = menu.rows(rows, size.rows - 3, size.cols, mark_current ? current : items.size());
            if (!warning.empty()) rows.push_back(warning);
            else if (!picker) rows.emplace_back("Enter 确认 · Esc 取消");
            else rows.push_back(size.cols >= 34 ? "↑↓ 选择 · Enter 确认 · Esc 返回" : "↑↓ 选择 · Enter · Esc");
            panel.show(rows, size.cols, 1, width(prefix) + col, active);
            dirty = false;
        }
        if (!readable(60)) continue;
        auto key = read_key();
        if (key.empty() || key == "\003" || key == "\004") return -2;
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
        if (key == "\033") return -1;
        if (key == "\r" || key == "\n") {
            if (!warning.empty()) continue;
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
            if (picker) menu.filter(query);
        }
    }
}
} // namespace

int pick_option(const std::string& title, const std::vector<MenuItem>& items, size_t current,
                const std::function<void()>& tick, bool mark_current) {
    if (items.empty()) return -1;
    std::string query;
    return inline_prompt(title, items, current, tick, mark_current, query);
}

std::string read_field(const std::string& title, const std::function<void()>& tick) {
    std::string value;
    return inline_prompt(title, {}, 0, tick, false, value) == 0 ? trim(value) : "";
}

// A folded paste is one non-printable edit atom. The original bytes travel with
// the draft through history. Literal text that looks like a label is untouched.
namespace {
constexpr char paste_mark = '\1';
constexpr size_t input_limit = 128 * 1024;
}

size_t Terminal::Draft::bytes() const {
    size_t count = text.size();
    for (const auto& block : blocks) count += block.size() - 1;
    return count;
}
void Terminal::Draft::erase(size_t pos, size_t n) {
    if (!blocks.empty() && n) {
        auto first = text.begin() + pos;
        auto index = std::count(text.begin(), first, paste_mark);
        auto count = std::count(first, first + n, paste_mark);
        blocks.erase(blocks.begin() + index, blocks.begin() + index + count);
    }
    text.erase(pos, n);
}
size_t Terminal::Draft::paste(size_t pos, const std::string& value) {
    auto lines = std::count(value.begin(), value.end(), '\n') + 1;
    auto chars = std::count_if(value.begin(), value.end(),
                               [](unsigned char c) { return (c & 0xc0) != 0x80; });
    if (lines < 6 && chars <= 1000) {
        text.insert(pos, value);
        return value.size();
    }
    auto index = std::count(text.begin(), text.begin() + pos, paste_mark);
    blocks.insert(blocks.begin() + index, value);
    text.insert(pos, 1, paste_mark);
    return 1;
}
std::string Terminal::Draft::expand(bool labels, size_t end) const {
    std::string out;
    size_t index = 0;
    for (char c : std::string_view(text).substr(0, end)) {
        if (c != paste_mark) out += c;
        else {
            const auto& block = blocks[index++];
            auto lines = std::count(block.begin(), block.end(), '\n') + 1;
            out += labels ? "[粘贴 " + std::to_string(lines) + " 行]" : block;
        }
    }
    return out;
}

Terminal::Terminal(std::string name) : prefix_(std::move(name)) {}

Input Terminal::next(std::string& prompt, const std::function<bool()>& tick) {
    RawInput raw;
    InlinePanel panel;
    Menu menu(slash_commands());
    bool help = false, dismissed = false, pasting = false;
    bool overflow = false, paste_cr = false;
    size_t paste_room = 0;
    std::string paste, status, query;
    auto& text = input_.text;
    auto slash = [&] {
        return !help && !dismissed && text.starts_with('/') &&
               text.find_first_of(" \t\n") == std::string::npos;
    };
    auto reset = [&] {
        input_ = {};
        draft_ = {};
        paste.clear();
        cursor_ = 0;
        position_ = history_.size();
        pasting = paste_cr = help = dismissed = overflow = false;
    };

    auto draw = [&] {
        Screen size;
        std::vector<std::string> rows;
        int active = -1;
        if (help) {
            rows = {"快捷键  ·  Esc 收起", "  /model  模型   /provider  提供商",
                    "  /effort  推理强度   /status  状态", "  ↑↓  移动光标或浏览历史   Tab  补全命令",
                    "  Shift+Enter 或 Alt+Enter  换行", "  Ctrl+A / E  行首 / 行尾   Ctrl+U  删除到行首",
                    "  Ctrl+G  快捷键   Ctrl+C  清空草稿"};
            rows.resize(std::min(rows.size(), size_t(std::max(0, size.rows - 2))));
        } else if (slash() && size.rows >= 5) {
            rows.emplace_back("命令");
            active = menu.rows(rows, size.rows - 4, size.cols);
            rows.push_back(size.cols >= 38 ? "↑↓ 选择 · Tab 补全 · Esc 收起" : "↑↓ 选择  Tab 补全  Esc");
        }
        auto view = input_.expand(true);
        auto caret = input_.expand(true, cursor_).size();
        if (pasting && !paste.empty()) {
            view.insert(caret, paste);
            caret += paste.size();
        }
        std::replace(view.begin(), view.end(), '\t', ' ');
        auto prefix = prefix_ + " › ";
        if (width(prefix) + 4 > size.cols) prefix = "› ";
        int indent = width(prefix);
        int room = std::max(0, size.cols - indent);
        size_t begin = line_start(view, caret);
        int max_lines = std::clamp(size.rows - int(rows.size()) - 1, 1, 6);
        for (int n = 1; n < max_lines && begin > 0; ++n) begin = line_start(view, begin - 1);
        int row = int(rows.size()), col = 0;
        for (int n = 0; n < max_lines; ++n) {
            auto end = line_end(view, begin);
            auto start = begin;
            if (begin <= caret && caret <= end) {
                row = int(rows.size());
                start = visible_start(view, begin, caret, room, col);
            }
            auto segment = std::string_view(view).substr(start, end - start);
            rows.push_back((n == 0 ? prefix : std::string(indent, ' ')) +
                           std::string(segment.substr(0, fit(segment, room))));
            if (end == view.size()) break;
            begin = end + 1;
        }
        if (size.rows > 1)
            rows.push_back(overflow ? "超过 128 KiB，已保留草稿" : footer(status, size.cols));
        panel.show(rows, size.cols, row, indent + col, active);
    };

    bool dirty = true;
    std::chrono::steady_clock::time_point next_tick{};
    for (;;) {
        if (terminating) return Input::Exit;
        if (interrupted) {
            interrupted = 0;
            reset();
            panel.clear();
            std::cerr << "^C\n";
            dirty = true;
        }
        if (tick && tick_due(pasting, next_tick) && tick() && !pasting) return Input::Mail;
        if (redraw(raw)) dirty = true;
        if (!pasting) {
            auto next = status_ ? status_() : "? 快捷键";
            if (next != status) {
                status = std::move(next);
                dirty = true;
            }
        }
        if (!slash()) query.clear();
        else if (query != text) menu.filter(query = text, true);
        if (dirty) draw();
        dirty = false;
        if (!readable(60)) continue;
        auto key = read_key();
        if (key.empty() || (!pasting && key == "\004" && text.empty())) return Input::Exit;
        if (key == "\003") {
            interrupted = 1;
            continue;
        }
        if (pasting) {
            if (key == "\033[201~") {
                pasting = false;
                if (!overflow) cursor_ += input_.paste(cursor_, paste);
                paste.clear();
                dirty = true;
            } else if (!overflow) {
                if (key == "\r" || (key == "\n" && !paste_cr)) paste += '\n';
                else if (key == "\t" || text_key(key)) paste += key;
                paste_cr = key == "\r";
                overflow = paste.size() > paste_room;
            }
            continue;
        }
        dirty = !readable(0);
        if (overflow) {
            overflow = false;
            if (key == "\n" || key == "\r") continue;
        }
        if (key == "\007" || (text.empty() && key == "?")) {
            help = !help;
            continue;
        }
        if (key == "\033") {
            if (help) help = false;
            else dismissed = true;
            continue;
        }
        help = false;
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
            size_t start = line_start(text, cursor_), end = line_end(text, cursor_);
            if (down ? end < text.size() : start > 0) {
                int col = width(text.substr(start, cursor_ - start));
                start = down ? end + 1 : line_start(text, start - 1);
                auto target = std::string_view(text).substr(start, line_end(text, start) - start);
                cursor_ = start + fit(target, col);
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
        if (slash() && !menu.matches.empty() && (enter || key == "\t")) {
            const auto& item = menu.items[menu.matches[menu.selected]];
            if (key == "\t" || item.value != text) {
                // Never execute a destructive or argument-taking command by prefix.
                bool complete = key == "\t" || item.value == "/exit" || item.value == "/quit" ||
                                item.value == "/rollback" || item.value == "/clean" ||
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
            prompt = trim(input_.expand(false));
            panel.clear();
            std::cerr << prefix_ << " › " << printable(input_.expand(true)) << "\n";
            if (!prompt.empty() && (history_.empty() || history_.back().expand(false) != prompt)) {
                if (history_.size() == 100) history_.erase(history_.begin());
                history_.push_back(std::move(input_));
            }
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
            input_.erase(p, cursor_ - p);
            cursor_ = p;
            if (text.empty()) dismissed = false;
        } else if (key == "\013") {
            auto end = line_end(text, cursor_);
            input_.erase(cursor_, end == cursor_ && end < text.size() ? 1 : end - cursor_);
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
