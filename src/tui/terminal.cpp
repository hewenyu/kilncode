#include "tui/terminal.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include "tui/screen.hpp"
#include <iostream>
#include <optional>
#include <sstream>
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
    suspend_screen();
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
}

void handle_sigcont(int) {
    resume_screen();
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
#ifdef VSTATUS
        // Ctrl+T is the status character on BSD terminals.
        raw.c_cc[VSTATUS] = _POSIX_VDISABLE;
#endif
        raw.c_iflag &= ~ICRNL;
        // Handle Ctrl+C as an editor key even on PTYs without a foreground
        // group. Keep job control enabled and restore VINTR outside the editor.
        raw.c_cc[VINTR] = _POSIX_VDISABLE;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) system_error("set terminal mode");
        if (!SessionScreen::current()) SessionScreen::display() << "\033[?2004h" << std::flush;
    }
    void install_tstp() const {
        struct sigaction st{};
        st.sa_handler = handle_sigtstp;
        st.sa_flags = SA_RESTART;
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
        // Restart blocked terminal writes. An EINTR would leave std::cerr
        // in a failed state and suppress every subsequent redraw.
        st.sa_flags = sc.sa_flags = sw.sa_flags = SA_RESTART;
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
        if (auto* screen = SessionScreen::current()) {
            screen->restore_session_input();
        } else {
            tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
            SessionScreen::display() << "\033[?2004l" << std::flush;
        }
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

// Repaint only the rows belonging to this prompt. Leave transcript scrollback
// and the approval screen alone. Coordinates are display cells, not bytes.
struct Panel {
    std::string title = "输入";
    int above = -1, previous_cols = 0, previous_rows = 0;
    bool color = !std::getenv("NO_COLOR"), light = light_background();
    std::vector<std::string> previous;

    std::string erase(TerminalSize size) const {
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
    void clear() {
        if (auto* view = SessionScreen::current()) view->editing(false);
        if (above >= 0) std::cerr << erase(TerminalSize{});
        above = -1;
    }
    ~Panel() { clear(); }

    void show(const std::vector<std::string>& rows, TerminalSize size, int row, int col, int active = -1,
              int band = 0, bool placeholder = false, int offset = 0) {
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
};

std::string lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

size_t visible_start(const std::string& text, size_t begin, size_t caret, int room, int& col);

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

using Items = std::vector<MenuItem>;
struct Menu {
    static constexpr int max_rows = 7;
    const Items& items;
    std::vector<size_t> matches;
    size_t selected = 0;

    explicit Menu(const Items& choices) : items(choices) {}
    void filter(const std::string& query, bool slash = false) {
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
};

// Read one UTF-8 character or one terminal escape sequence. A lone Esc closes
// the active view. Bracketed paste delimiters never enter the draft.
int pending_byte = -1;
std::string read_device_key() {
    char ch{};
    static std::string mouse_fragment;
    std::string key;
    key.swap(mouse_fragment);
    if (key.empty()) {
        if (pending_byte >= 0) {
            ch = static_cast<char>(pending_byte);
            pending_byte = -1;
        } else if (::read(STDIN_FILENO, &ch, 1) != 1) return {};
        key += ch;
    }
    unsigned char u = key.front();
    int limit = u == 27 ? 32 : u < 0xc0 ? 1 : u < 0xe0 ? 2 : u < 0xf0 ? 3 : 4;
    while (int(key.size()) < limit) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        bool mouse = key.starts_with("\033[<") || key.starts_with("\033[M");
        if (poll(&fd, 1, 35) <= 0 || ::read(fd.fd, &ch, 1) != 1) {
            // Unlike lone Escape, an identified mouse packet can wait for
            // its tail without delaying other control or transport work.
            if (mouse) mouse_fragment = key;
            break;
        }
        if (mouse && static_cast<unsigned char>(ch) < ' ') {
            pending_byte = static_cast<unsigned char>(ch);
            break;
        }
        key += ch;
        if (u != 27) continue;
        if (key.size() == 2) {
            if (ch == '\r' || ch == '\n') break;
            if (ch != '[' && ch != 'O') {
                pending_byte = static_cast<unsigned char>(ch);
                return "\033";
            }
        } else if (key.starts_with("\033[M")) {
            // X10-style packets have three more bytes after the CSI final.
            limit = 6;
        } else if (key[1] == 'O' || (ch >= '@' && ch <= '~')) break;
    }
    // Application cursor mode emits SS3 rather than CSI arrows.
    if (key.size() == 3 && key.starts_with("\033O") && key[2] >= 'A' && key[2] <= 'D')
        key[1] = '[';
    return key;
}

// Keys entered before opening details still belong to the composer, even
// if the tool finishes while the reader is open.
bool has_typeahead(SessionScreen* view) {
    return view && !view->details_open() && !view->typeahead.empty();
}

std::string read_key() {
    if (auto* view = SessionScreen::current(); has_typeahead(view)) {
        auto key = std::move(view->typeahead.front());
        view->typeahead.pop_front();
        return key;
    }
    return read_device_key();
}

// Mouse input is never editor text, command history, an approval, or Enter.
bool mouse_report(std::string_view key, Menu* picker = nullptr) {
    auto* view = SessionScreen::current();
    if (!view) return false;
    int button{}, x{}, y{};
    if (key.starts_with("\033[M")) {
        if (key.size() != 6) return true;
        button = static_cast<unsigned char>(key[3]) - 32;
        x = static_cast<unsigned char>(key[4]) - 32;
        y = static_cast<unsigned char>(key[5]) - 32;
    } else if (key.starts_with("\033[<")) {
        if (key.back() != 'M') return true; // SGR release or incomplete report
        auto p = key.data() + 3, end = key.data() + key.size();
        for (int* field : {&button, &x, &y}) {
            auto [next, ec] = std::from_chars(p, end, *field);
            if (ec != std::errc{} || next == end || *next != (field == &y ? 'M' : ';')) return true;
            p = next + 1;
        }
    } else return false;
    button &= ~28; // Strip Shift, Meta and Ctrl, not motion or horizontal wheel.
    if (view->in_overlay() || x < 1 || y < 1 || (button != 64 && button != 65)) return true;
    int direction = button == 65 ? 1 : -1;
    if (!view->details_open() && picker && view->in_panel(y)) {
        if (!picker->matches.empty())
            picker->selected = std::clamp(int(picker->selected) + direction, 0, int(picker->matches.size()) - 1);
    } else view->wheel(direction);
    return true;
}

bool redraw(RawInput& raw) {
    if (!g_resumed && !g_resized)
        return SessionScreen::current() && SessionScreen::current()->changed();
    if (g_resumed) {
        raw.install_tstp();
        raw.apply_raw();
    }
    g_resumed = 0;
    g_resized = 0;
    return true;
}

bool device_readable(int wait) {
    if (pending_byte >= 0) return true;
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    auto ready = poll(&fd, 1, wait);
    if (ready < 0 && errno != EINTR) system_error("terminal poll");
    return ready > 0;
}

bool readable(int wait) {
    return has_typeahead(SessionScreen::current()) || device_readable(wait);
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

bool paste_text(const std::string& key) {
    return text_key(key) || key.starts_with('\t') || key.starts_with('\r') || key.starts_with('\n');
}

// A paste can span multiple polls. Include both delimiters so a modal view
// never treats a pasted key or newline as a shortcut or confirmation.
bool paste_packet(const std::string& key, bool& pasting) {
    if (key == "\033[200~") pasting = true;
    if (!pasting) return false;
    if (key == "\033[201~") pasting = false;
    return true;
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
        int w = cells(std::string_view(text).substr(prev, caret - prev));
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
                  const std::vector<std::string>& completed = {}, bool tab_advances = false,
                  size_t highlight = std::string::npos) {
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
} // namespace

int pick_option(const std::string& title, const std::vector<MenuItem>& items, size_t current,
                const std::function<void()>& tick, bool mark_current,
                const std::vector<std::string>& previous, bool tab_advances, size_t highlight, std::string* filter) {
    if (items.empty()) return -1;
    RawInput raw;
    std::string query = filter ? *filter : "";
    auto update = [&] {
        if (tick) tick();
        return false;
    };
    int choice = inline_prompt(raw, title, items, current, update, mark_current, query,
                               false, false, previous, tab_advances, highlight);
    if (choice >= 0 && filter) *filter = std::move(query);
    return choice;
}

std::string read_field(const std::string& title, const std::function<void()>& tick,
                       bool masked, std::string initial, bool* back,
                       const std::vector<std::string>& previous, bool* submitted) {
    RawInput raw;
    auto update = [&] {
        if (tick) tick();
        return false;
    };
    auto result = inline_prompt(raw, title, {}, 0, update, false, initial, masked, back != nullptr, previous);
    if (back) *back = result == -1;
    if (submitted) *submitted = result == 0;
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
            auto w = cells(glyph);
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

void Terminal::remember(Draft&& draft, const std::string& prompt) {
    if (prompt.empty() || (!history_.empty() && history_.back().expand(false) == prompt)) return;
    if (history_.size() == 100) history_.erase(history_.begin());
    history_.push_back(std::move(draft));
    position_ = history_.size();
}

bool Terminal::take_queued(std::string& prompt) {
    if (!has_queued() || queue_paused_) return false;
    if (!route_ || route_() != queue_route_) {
        pause_queue();
        return false;
    }
    auto& next = queued_.front();
    prompt = trim(next.expand(false));
    std::cerr << prefix_ << " › " << printable(next.expand(true)) << "\n";
    remember(std::move(next), prompt);
    queued_.pop_front();
    return true;
}

namespace {
bool local_input(std::string_view value) {
    return value.starts_with('/') || value.starts_with('@') || value == "exit" || value == "exit()" ||
           value == "quit" || value == "quit()" || value == "clear";
}

// Build a bounded list of names only, once per @ token. Never read file
// contents or follow links from the workspace into other directories.
struct Mentions {
    Items items;
    Menu menu{items};
    size_t start = std::string::npos, end = 0;
    std::string query;
    int scope = 0;
    bool visible = false;

    void collect(const fs::path& root, const std::function<std::vector<std::string>()>& peers) {
        items.clear();
        if (peers)
            for (auto& id : peers()) items.push_back({"@" + id, "@" + id, "协作者"});
        auto first_file = items.size();
        std::error_code ec;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        for (int budget = 4096; budget && !ec && it != fs::recursive_directory_iterator();
             --budget, it.increment(ec)) {
            auto name = it->path().filename().string();
            if (name.starts_with('.') || name == "node_modules" || name == "build" ||
                name == "target" || name == "dist" || name == "__pycache__" ||
                it->is_symlink(ec) || ec) {
                it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            auto path = it->path().lexically_relative(root).generic_string();
            if (path.find_first_of("\r\n\t") != path.npos || printable(path) != path) continue;
            std::string value = local_input(path) ? "./" + path : path;
            if (value.find(' ') != value.npos && value.find('"') == value.npos)
                value = "\"" + value + "\"";
            items.push_back({std::move(value), path, "文件"});
        }
        std::sort(items.begin() + first_file, items.end(),
                  [](const auto& a, const auto& b) { return a.label < b.label; });
    }

    void filter() {
        menu.selected = 0;
        menu.matches.clear();
        auto key = lower(query);
        for (size_t i = 0; i < items.size(); ++i) {
            bool peer = items[i].value.starts_with('@');
            if ((scope == 1 && peer) || (scope == 2 && !peer)) continue;
            if (lower(items[i].label).find(key) != key.npos) menu.matches.push_back(i);
        }
    }

    void update(const std::string& text, size_t cursor, const fs::path& root,
                const std::function<std::vector<std::string>()>& peers) {
        auto pos = cursor ? text.find_last_of(" \t\n\1", cursor - 1) + 1 : 0;
        if (root.empty() || pos == cursor || text[pos] != '@' || text.starts_with('/')) {
            start = std::string::npos;
            visible = false;
            return;
        }
        auto key = text.substr(pos + 1, cursor - pos - 1);
        // Delete can change the suffix while the filter prefix stays the same.
        end = std::min(text.find_first_of(" \t\n\1", cursor), text.size());
        if (start == pos && key == query) return;
        if (start != pos) {
            collect(root, peers);
            scope = 0;
        }
        start = pos;
        query = std::move(key);
        visible = true;
        filter();
    }

    int draw(std::vector<std::string>& rows, int available, int cols) const {
        if (available >= 3) {
            static const char* tabs[] = {"[全部]   文件   协作者", " 全部   [文件]  协作者",
                                         " 全部    文件  [协作者]"};
            rows.push_back(tabs[scope]);
            --available;
        }
        int active = menu.rows(rows, std::max(1, available - 1), cols);
        if (available > 1) rows.push_back("Enter/Tab 插入 · ↑↓ 选择 · ←→ 分类 · Esc 收起");
        return active;
    }
};
} // namespace

struct Terminal::Frame {
    RawInput raw;
    Panel panel;
    using Clock = std::chrono::steady_clock;
    Clock::time_point started = Clock::now(), repaint{};
    bool running = false, streaming = false;
    std::string partial, route, notice;
    Mentions mentions;
    std::optional<Menu> tasks;
    bool menu_paste = false;

    void open_tasks(bool unsent) {
        static const Items all{{"cancel", "1. 取消任务", "停止当前任务，留在会话中"},
                               {"background", "2. 后台运行", "退出终端，任务继续运行"},
                               {"exit", "3. 退出", "停止当前任务并退出"}};
        static const Items local{all.front(), {"exit", "2. 退出并丢弃未发消息", ""}};
        tasks.emplace(unsent ? local : all);
        tasks->filter("");
    }

    std::string progress(int cols, bool draft) const {
        auto* screen = SessionScreen::current();
        auto ms = screen ? screen->elapsed_ms() : -1;
        if (ms < 0)
            ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        static constexpr const char* dots[] = {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
        std::string s = panel.color ? dots[(ms / 120) % 10] : "·";
        auto phase = screen && !streaming ? screen->phase() : std::string{};
        if (phase.empty()) phase = streaming ? "正在回复" : "正在思考";
        s += " " + phase + "  " + std::to_string(ms / 1000) + "s";
        std::string keys = draft ? "Esc / Ctrl+C 中止 · Tab 排队" : "Esc 中止 · Ctrl+C 任务菜单";
        if (screen && cells(s + "  ·  " + keys + " · Ctrl+T 详情") <= cols) keys += " · Ctrl+T 详情";
        if (cells(s + "  ·  " + keys) > cols) return keys;
        return s + "  ·  " + keys;
    }
};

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
    bool due = now >= frame_->repaint;
    if (!due && !g_resized && !g_resumed && !readable(0)) return;
    if (due) frame_->repaint = now + std::chrono::milliseconds(frame_->panel.color ? 120 : 1000);
    std::string unused;
    auto input = owner_->edit(*frame_, unused, {});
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
    if (SessionScreen::current()) {
        if (!frame_->streaming) std::cout << "  • ";
        std::cout << printable(text);
        frame_->streaming = true;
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
    if (frame_->streaming && SessionScreen::current()) std::cout << "\n";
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

// Full-screen approval owns a line until Enter. The ordinary (canonical)
// fallback in app_ui.cpp remains available when no screen owns the TTY.
bool SessionScreen::read_approval(std::string& line) {
    for (int n = 0; n < 128 && device_readable(0); ++n) {
        auto key = read_device_key();
        if (key.empty()) return true; // default reject
        if (mouse_report(key) || paste_packet(key, approval_paste_)) continue;
        if (key == "\004") return true;
        if (key == "\r" || key == "\n") {
            line.swap(approval_line_);
            return true;
        }
        if (key == "\177" || key == "\b" || key == "\025") {
            size_t pos = key == "\025" ? 0 : previous(approval_line_, approval_line_.size());
            for (int i = cells(approval_line_.substr(pos)); i > 0; --i) display() << "\b \b";
            approval_line_.resize(pos);
        } else if (text_key(key) && approval_line_.size() + key.size() <= 2048) {
            approval_line_ += key;
            display() << key;
        }
    }
    display().flush();
    return false;
}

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
            const std::string_view label = paste.size() > 256 ? "[粘贴中…]" : std::string_view(paste);
            preview.insert(cursor_, label);
            caret += label.size();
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
