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
        raw.c_lflag &= ~(ICANON | ECHO | IEXTEN);
#ifdef VDSUSP
        // Darwin reserves Ctrl+Y for delayed suspend. Leave Ctrl+Z available.
        raw.c_cc[VDSUSP] = _POSIX_VDISABLE;
#endif
        raw.c_iflag &= ~ICRNL;
        // Handle Ctrl+C as an editor key even on PTYs without a foreground
        // group. Keep job control enabled and restore VINTR outside the editor.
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

// Keep the model and exit key legible. Shrink separators first, then drop
// complete optional fields rather than clipping a percentage or a shortcut.
std::string footer(std::string text, int cols, const std::string& action) {
    int room = cols - width(action) - 2;
    if (room < 4) return cols >= width(action) ? action : "Ctrl+C";
    if (width(text) > room) {
        // Compact separators let the standard model, project, context and
        // shortcut hints share the last line on an 80-column terminal.
        std::string compact = text;
        for (auto i = compact.find("  │  "); i != compact.npos; i = compact.find("  │  ", i + 1))
            compact.replace(i, std::string_view("  │  ").size(), "  ");
        if (width(compact) <= room) text = std::move(compact);
    }
    while (width(text) > room) {
        auto split = text.rfind("  │  ");
        if (split == text.npos) break;
        text.resize(split);
    }
    if (width(text) > room && text.find(" · ") != text.npos)
        text.resize(text.find(" · "));
    text = line(text, room);
    return text + std::string(cols - width(text) - width(action), ' ') + action;
}

bool light_background() {
    const char* colors = std::getenv("COLORFGBG");
    if (!colors) return false;
    std::string_view value(colors);
    auto bg = value.substr(value.rfind(';') + 1);
    return bg == "7" || bg == "15" || bg == "255";
}

// Repaint only the rows belonging to this prompt. Leave transcript scrollback
// and the approval screen alone. Coordinates are display cells, not bytes.
struct InlinePanel {
    int above = -1, previous_cols = 0;
    bool color = !std::getenv("NO_COLOR"), light = light_background();
    std::vector<std::string> previous;

    std::string erase(int cols) const {
        if (above < 0) return {};
        int up = above;
        if (cols < previous_cols) {
            // xterm reflows from the bottom up on shrink, skipping whichever
            // row currently holds the cursor. Screen reserves the last cell,
            // but the terminal uses its full width during reflow.
            for (int i = int(previous.size()) - 1; i >= 0; --i) {
                if (i == up) continue;
                std::string_view rest(previous[i]);
                while (!rest.empty()) {
                    auto n = fit(rest, cols + 1);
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
    void clear() {
        if (above >= 0) std::cerr << erase(Screen{}.cols);
        above = -1;
    }
    ~InlinePanel() { clear(); }

    void show(const std::vector<std::string>& rows, int cols, int row, int col, int active = -1,
              int band = 0, bool placeholder = false, int offset = 0) {
        std::string out = erase(cols);
        previous_cols = cols;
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
    // Application cursor mode emits SS3 rather than CSI arrows.
    if (key.size() == 3 && key.starts_with("\033O") && key[2] >= 'A' && key[2] <= 'D')
        key[1] = '[';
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
constexpr int mail_ready = -3;
int inline_prompt(RawInput& raw, const std::string& title, const Items& items, size_t current,
                  const std::function<bool()>& tick, bool mark_current, std::string& query,
                  bool masked = false, bool can_back = false,
                  const std::vector<std::string>& completed = {}, bool tab_advances = false) {
    InlinePanel panel;
    Menu menu(items);
    menu.filter(query);
    if (current < items.size()) menu.selected = current;
    const bool picker = !items.empty();
    const std::string prefix = picker ? "筛选  " : "› ";
    size_t cursor = query.size();
    bool dirty = true, pasting = false;
    std::string paste, warning;
    std::chrono::steady_clock::time_point next_tick{};
    for (;;) {
        if (terminating || interrupted) return -2;
        if (tick && tick_due(pasting, next_tick) && tick() && !pasting) return mail_ready;
        if (redraw(raw) || dirty) {
            Screen size;
            int col = 0, room = std::max(0, size.cols - width(prefix));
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
            rows.push_back(title);
            rows.push_back(prefix + display.substr(start, fit(view, room)));
            int active = -1;
            if (picker)
                active = menu.rows(rows, size.rows - 3 - shown, size.cols, mark_current ? current : items.size());
            if (!warning.empty()) rows.push_back(warning);
            else if (!picker) {
                if (masked) rows.emplace_back("Enter 确认 · Esc 取消");
                else if (can_back) rows.emplace_back("Enter / Tab 下一步 · Esc 返回 · Shift+Tab 上一步 · Ctrl+C 取消");
                else rows.emplace_back("Enter / Tab 下一步 · Esc 取消");
            } else rows.push_back(size.cols >= 34 ? "↑↓ 选择 · Enter 确认 · Esc 返回" : "↑↓ 选择 · Enter · Esc");
            panel.show(rows, size.cols, shown + 1, width(prefix) + col, active);
            dirty = false;
        }
        if (!readable(60)) continue;
        auto key = read_key();
        if (key.empty() || key == "\003" || key == "\004") return -2;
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
                const std::function<void()>& tick, bool mark_current,
                const std::vector<std::string>& previous, bool tab_advances) {
    if (items.empty()) return -1;
    RawInput raw;
    std::string query;
    auto update = [&] {
        if (tick) tick();
        return false;
    };
    return inline_prompt(raw, title, items, current, update, mark_current, query,
                         false, false, previous, tab_advances);
}

std::string read_field(const std::string& title, const std::function<void()>& tick,
                       bool masked, std::string initial, bool* back,
                       const std::vector<std::string>& previous) {
    RawInput raw;
    auto update = [&] {
        if (tick) tick();
        return false;
    };
    auto result = inline_prompt(raw, title, {}, 0, update, false, initial, masked, back != nullptr, previous);
    if (back) *back = result == -1;
    return result == 0 ? trim(initial) : "";
}

// A folded paste is one non-printable edit atom. The original bytes travel with
// the draft through history. Literal text that looks like a label is untouched.
namespace {
constexpr char paste_mark = '\1';
constexpr size_t input_limit = 128 * 1024;

std::string paste_label(const std::string& block) {
    return "[粘贴 " + std::to_string(1 + std::count(block.begin(), block.end(), '\n')) + " 行]";
}

bool login_argument(std::string_view text) {
    auto first = text.find_first_not_of(" \t\n");
    if (first == text.npos) return false;
    text.remove_prefix(first);
    return text.starts_with("/login") && text.size() > 6 &&
           std::isspace(static_cast<unsigned char>(text[6])) && text.find_first_not_of(" \t\n", 6) != text.npos;
}

// Both drawing and vertical navigation use this cell-to-byte map. A folded
// paste stays one editable atom even if its label spans several columns.
struct Wrapped {
    struct Row {
        std::string text;
        std::vector<size_t> positions;
    };
    std::vector<Row> rows{1};
    int row = 0, col = 0;

    Wrapped(std::string_view text, const std::vector<std::string>& blocks, size_t cursor, int room) {
        size_t block = 0;
        for (size_t i = 0;;) {
            auto next = following(text, i);
            auto glyph = text.substr(i, next - i);
            std::string label;
            if (glyph == "\t") glyph = " ";
            else if (glyph.size() == 1 && glyph.front() == paste_mark) {
                label = paste_label(blocks[block++]);
                glyph = label;
            }
            auto w = width(glyph);
            if (w && !rows.back().positions.empty() && int(rows.back().positions.size()) + w > room)
                rows.emplace_back();
            auto& line = rows.back();
            if (i == cursor) {
                row = int(rows.size()) - 1;
                col = int(line.positions.size());
            }
            if (i == text.size() || glyph == "\n") {
                line.positions.push_back(i);
                if (i == text.size()) break;
                rows.emplace_back();
            } else {
                line.text += glyph;
                line.positions.insert(line.positions.end(), w, i);
            }
            i = next;
        }
    }

    size_t position(int target) const {
        const auto& offsets = rows[target].positions;
        return offsets[std::min(size_t(col), offsets.size() - 1)];
    }
};
} // namespace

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
void Terminal::Draft::insert(size_t pos, const Draft& source) {
    auto index = std::count(text.begin(), text.begin() + pos, paste_mark);
    blocks.insert(blocks.begin() + index, source.blocks.begin(), source.blocks.end());
    text.insert(pos, source.text);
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
std::string Terminal::Draft::expand(bool labels) const {
    std::string out;
    size_t index = 0;
    for (char c : text) {
        if (c != paste_mark) out += c;
        else {
            const auto& block = blocks[index++];
            out += labels ? paste_label(block) : block;
        }
    }
    return out;
}

Terminal::Terminal(std::string name) : prefix_(std::move(name)) {}

struct Terminal::Frame {
    RawInput raw;
    InlinePanel panel;
    using Clock = std::chrono::steady_clock;
    Clock::time_point started = Clock::now(), repaint{};
    bool running = false, streaming = false;
    std::string partial;

    std::string progress(int cols) const {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        static constexpr const char* dots[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
        std::string s = panel.color ? dots[(ms / 120) % 10] : "·";
        s += streaming ? " 正在回复  " : " 正在思考  ";
        s += std::to_string(ms / 1000) + "s";
        if (cols < 35) return "Esc / Ctrl+C 中止";
        return s + "  ·  Esc / Ctrl+C 中止";
    }
};

Terminal::Request::Request(Terminal* owner) : owner_(owner) {
    if (!owner_) return;
    frame_ = std::make_unique<Frame>();
    frame_->running = true;
    poll();
}

Terminal::Request::~Request() { finish(); }

void Terminal::Request::poll() {
    if (!frame_) return;
    auto now = Frame::Clock::now();
    bool due = now >= frame_->repaint;
    if (!due && !g_resized && !g_resumed && !readable(0)) return;
    if (due) frame_->repaint = now + std::chrono::milliseconds(frame_->panel.color ? 120 : 1000);
    std::string unused;
    if (owner_->edit(*frame_, unused, {}) == Input::Exit) {
        interrupted = 1;
        throw Cancelled("interrupted");
    }
}

// Completed lines go to normal scrollback. Only the uncommitted line is
// repainted above the editor, so partial chunks never overwrite a draft.
void Terminal::Request::append(std::string_view text) {
    if (!frame_ || text.empty()) return;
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
    if (!frame_->partial.empty()) std::cout << frame_->partial << "\n" << std::flush;
    frame_->partial.clear();
    frame_->streaming = false;
    frame_->repaint = {};
}

void Terminal::Request::finish() {
    // A signal can arrive between transport polls, without passing through read_key().
    if (frame_ && interrupted) owner_->paste_state_ = {};
    flush();
    frame_.reset();
}

Input Terminal::next(std::string& prompt, const std::function<bool()>& tick) {
    Frame frame;
    return edit(frame, prompt, tick);
}

Input Terminal::edit(Frame& frame, std::string& prompt, const std::function<bool()>& tick) {
    auto& raw = frame.raw;
    auto& panel = frame.panel;
    const bool running = frame.running;
    Menu menu(slash_commands());
    bool help = false, dismissed = running;
    auto& [pasting, overflow, paste_cr, paste_room, paste] = paste_state_;
    std::string status, query;
    auto& text = input_.text;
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
    const Items setup_options{{"/login", "/login", "配置 API Key"},
                              {"/provider", "/provider", "设置提供商"},
                              {"/model", "/model", "切换模型"}};
    Menu setup(setup_options);
    setup.filter("");
    bool onboarding = false;
    auto prefix = [&](int cols) {
        auto label = running ? std::string("  › ") : prefix_ + " › ";
        return width(label) + 4 <= cols ? label : "› ";
    };
    auto draw = [&] {
        Screen size;
        auto label = prefix(size.cols);
        int indent = width(label);
        std::string preview;
        std::string_view view(text);
        auto caret = cursor_;
        if (pasting && !paste.empty() && !overflow) {
            preview = text;
            preview.insert(cursor_, paste);
            caret += paste.size();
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
        const int offset = int(rows.size());
        int padding = size.rows - offset >= 4 && (!(slash() || onboarding || help) || size.rows >= 6) ? 1 : 0;
        int limit = std::clamp(size.rows - offset - 2 * padding - 1, 1, 6);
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
                else if (room >= width("输入任务，或按 / 查看命令")) content += "输入任务，或按 / 查看命令";
                else if (room >= width("输入任务，/ 查看命令")) content += "输入任务，/ 查看命令";
                else content += room >= width("/ 查看命令") ? "/ 查看命令" : "/";
            }
            rows.push_back(std::move(content));
        }
        if (padding) rows.emplace_back();
        int band = int(rows.size()) - offset;
        int available = size.rows - int(rows.size()) - 1;
        int active = -1;
        if (help && available > 0) {
            const char* shortcuts[] = {"快捷键  ·  Esc 收起", "  /model  模型   /provider  提供商",
                                       "  /effort  推理强度   /login  配置 API Key",
                                       "  ↑↓  移动光标或浏览历史   Ctrl+R  搜索历史",
                                       "  Shift+Enter 或 Alt+Enter  换行   Tab  补全",
                                       "  Ctrl+A / E  行首 / 行尾   Ctrl+U / K  剪切至行首 / 行尾",
                                       "  Ctrl+W  剪切上个词   Ctrl+Y  粘回",
                                       "  Ctrl+G  快捷键   Ctrl+C  清空草稿，空行退出"};
            for (auto hint : shortcuts) {
                if (!available--) break;
                rows.emplace_back(hint);
            }
        } else if ((onboarding || slash()) && available > 0) {
            if (onboarding && available >= 5) {
                rows.emplace_back("尚未配置 API Key");
                --available;
            }
            auto& choices = onboarding ? setup : menu;
            active = choices.rows(rows, std::max(1, available - 1), size.cols);
            if (available > 1) {
                if (onboarding) rows.emplace_back("↑↓ 选择 · Enter 确认 · Esc 收起");
                else rows.emplace_back(size.cols >= 38 ? "↑↓ 选择 · Tab 补全 · Esc 收起" : "↑↓ 选择  Tab 补全  Esc");
            }
        }
        if (size.rows > 1) {
            if (overflow) rows.emplace_back("超过 128 KiB，已保留草稿");
            else if (running) rows.push_back(frame.progress(size.cols));
            else {
                auto hint = help ? "Ctrl+C 收起" : view.empty() ? "Ctrl+C 退出" : "Ctrl+C 清空";
                rows.push_back(footer(status, size.cols, hint));
            }
        }
        panel.show(rows, size.cols, row + offset, indent + layout.col, active, band, view.empty(), offset);
    };

    bool dirty = true;
    int budget = 2048; // Never starve the network pump behind a large paste.
    std::chrono::steady_clock::time_point next_tick{};
    for (;;) {
        if (terminating || (running && interrupted)) return Input::Exit;
        if (interrupted) {
            interrupted = 0;
            if (help) {
                help = false;
            } else {
                if (text.empty() && !pasting && !overflow) return Input::Exit;
                reset();
                panel.clear();
                std::cerr << "^C\n";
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
        if (!slash()) query.clear();
        else if (query != text) menu.filter(query = text, true);
        if (dirty) draw();
        dirty = false;
        if (running) {
            if (!budget-- || !readable(0)) return Input::Pending;
        } else if (!readable(60)) continue;
        auto key = read_key();
        if (key == "\033[I" || key == "\033[O") {
            dirty = true;
            continue;
        }
        if (running && (key == "\003" || (!pasting && key == "\033"))) {
            paste_state_ = {};
            return Input::Exit;
        }
        if (key.empty() || (!pasting && !help && key == "\004" && text.empty())) return Input::Exit;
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
            Screen size;
            Wrapped layout(text, input_.blocks, cursor_, size.cols - width(prefix(size.cols)));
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
            bool hidden = login_argument(text);
            prompt = hidden ? "/login ***" : trim(input_.expand(false));
            panel.clear();
            std::cerr << prefix_ << " › " << (hidden ? prompt : printable(input_.expand(true))) << "\n";
            if (!hidden && !prompt.empty() && (history_.empty() || history_.back().expand(false) != prompt)) {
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
