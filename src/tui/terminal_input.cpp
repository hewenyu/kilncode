#include "tui/terminal_internal.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <iostream>
#include <poll.h>

namespace kilncode {
namespace tui_detail {

volatile std::sig_atomic_t g_resumed = 0;
volatile std::sig_atomic_t g_resized = 0;
volatile std::sig_atomic_t g_raw_active = 0;

namespace {
termios g_saved_term{};
int pending_byte = -1;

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
} // namespace

void RawInput::apply_raw() const {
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

void RawInput::install_tstp() const {
    struct sigaction st{};
    st.sa_handler = handle_sigtstp;
    st.sa_flags = SA_RESTART;
    sigemptyset(&st.sa_mask);
    sigaction(SIGTSTP, &st, nullptr);
}

RawInput::RawInput() {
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

RawInput::~RawInput() {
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

size_t word_prev(const std::string& s, size_t pos) {
    while (pos > 0 && std::isspace(static_cast<unsigned char>(s[pos - 1]))) pos = previous(s, pos);
    while (pos > 0 && !std::isspace(static_cast<unsigned char>(s[pos - 1]))) pos = previous(s, pos);
    return pos;
}

size_t word_next(const std::string& s, size_t pos) {
    while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) pos = following(s, pos);
    while (pos < s.size() && !std::isspace(static_cast<unsigned char>(s[pos]))) pos = following(s, pos);
    return pos;
}

std::string lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// Read one UTF-8 character or one terminal escape sequence. A lone Esc closes
// the active view. Bracketed paste delimiters never enter the draft.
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
            if (ch == '\r' || ch == '\n' || ch == 'b' || ch == 'B' || ch == 'f' || ch == 'F' ||
                ch == 'd' || ch == 'D' || ch == '\177' || ch == '\b')
                break;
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
bool mouse_report(std::string_view key, Menu* picker) {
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

bool local_input(std::string_view value) {
    return value.starts_with('/') || value.starts_with('@') || value == "exit" || value == "exit()" ||
           value == "quit" || value == "quit()" || value == "clear";
}

Wrapped::Wrapped(std::string_view text, const std::vector<std::string>& blocks, size_t cursor, int room) {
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
        auto& row_line = rows.back();
        if (i == cursor) {
            row = int(rows.size()) - 1;
            col = int(row_line.positions.size());
        }
        if (i == text.size() || glyph == "\n") {
            row_line.positions.push_back(i);
            if (i == text.size()) break;
            rows.emplace_back();
        } else {
            row_line.text += glyph;
            row_line.positions.insert(row_line.positions.end(), w, i);
        }
        i = next;
    }
}

size_t Wrapped::position(int target) const {
    const auto& offsets = rows[target].positions;
    return offsets[std::min(size_t(col), offsets.size() - 1)];
}

void Mentions::collect(const fs::path& root, const std::function<std::vector<std::string>()>& peers) {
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

void Mentions::filter() {
    menu.selected = 0;
    menu.matches.clear();
    auto key = lower(query);
    for (size_t i = 0; i < items.size(); ++i) {
        bool peer = items[i].value.starts_with('@');
        if ((scope == 1 && peer) || (scope == 2 && !peer)) continue;
        if (lower(items[i].label).find(key) != key.npos) menu.matches.push_back(i);
    }
}

void Mentions::update(const std::string& text, size_t cursor, const fs::path& root,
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

int Mentions::draw(std::vector<std::string>& rows, int available, int cols) const {
    if (available >= 3) {
        static const char* tabs[] = {"[全部]   文件   协作者", " 全部   [文件]  协作者",
                                     " 全部    文件  [协作者]"};
        rows.push_back(tabs[scope]);
        --available;
    }
    int active = menu.rows(rows, std::max(1, available - 1), cols);
    if (available > 1) rows.push_back("Enter/Tab 插入 · ↑↓ 选择 · Shift+Tab 分类 · Esc 收起");
    return active;
}

} // namespace tui_detail

size_t Terminal::Draft::bytes() const {
    size_t count = text.size();
    for (const auto& block : blocks) count += block.size() - 1;
    return count;
}

void Terminal::Draft::erase(size_t pos, size_t n) {
    if (!blocks.empty() && n) {
        auto first = text.begin() + pos;
        auto index = std::count(text.begin(), first, tui_detail::paste_mark);
        auto count = std::count(first, first + n, tui_detail::paste_mark);
        blocks.erase(blocks.begin() + index, blocks.begin() + index + count);
    }
    text.erase(pos, n);
}

void Terminal::Draft::insert(size_t pos, const Draft& source) {
    auto index = std::count(text.begin(), text.begin() + pos, tui_detail::paste_mark);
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
    auto index = std::count(text.begin(), text.begin() + pos, tui_detail::paste_mark);
    blocks.insert(blocks.begin() + index, value);
    text.insert(pos, 1, tui_detail::paste_mark);
    return 1;
}

std::string Terminal::Draft::expand(bool labels) const {
    std::string out;
    size_t index = 0;
    for (char c : text) {
        if (c != tui_detail::paste_mark) out += c;
        else {
            const auto& block = blocks[index++];
            out += labels ? tui_detail::paste_label(block) : block;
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

bool Terminal::has_pending_steer() const {
    if (queue_paused_ || queued_.empty()) return false;
    const bool any_steer = std::any_of(queued_.begin(), queued_.end(), [](const QueuedItem& item) {
        return item.kind == QueueKind::Steer;
    });
    if (!any_steer) return false;
    return route_ && route_() == queue_route_;
}

std::optional<std::string> Terminal::take_queued(bool steer_only, bool echo_prompt) {
    if (!has_queued() || queue_paused_) return std::nullopt;
    if (!route_ || route_() != queue_route_) {
        pause_queue();
        return std::nullopt;
    }
    auto it = queued_.begin();
    if (steer_only) {
        it = std::find_if(queued_.begin(), queued_.end(), [](const QueuedItem& item) {
            return item.kind == QueueKind::Steer;
        });
        if (it == queued_.end()) return std::nullopt;
    }
    auto item = std::move(*it);
    queued_.erase(it);
    auto prompt = trim(item.draft.expand(false));
    if (echo_prompt) std::cerr << prefix_ << " › " << printable(item.draft.expand(true)) << "\n";
    remember(std::move(item.draft), prompt);
    return prompt;
}

bool Terminal::take_queued(std::string& prompt, bool steer_only, bool echo_prompt) {
    auto taken = take_queued(steer_only, echo_prompt);
    if (!taken) return false;
    prompt = std::move(*taken);
    return true;
}

bool Terminal::apply_typeahead_edit(Draft& cand, size_t& cursor, const std::string& tok) const {
    using namespace tui_detail;
    if (tok == "\177" || tok == "\b") {
        size_t p = previous(cand.text, cursor);
        cand.erase(p, cursor - p);
        cursor = p;
    } else if (tok == "\027" || tok == "\033\177" || tok == "\033\b") {
        size_t p = word_prev(cand.text, cursor);
        cand.erase(p, cursor - p);
        cursor = p;
    } else if (tok == "\025") {
        size_t p = line_start(cand.text, cursor);
        cand.erase(p, cursor - p);
        cursor = p;
    } else if (tok == "\013") {
        auto end = line_end(cand.text, cursor);
        size_t stop = (end == cursor && end < cand.text.size()) ? end + 1 : end;
        cand.erase(cursor, stop - cursor);
    } else if (tok == "\033d" || tok == "\033D") {
        cand.erase(cursor, word_next(cand.text, cursor) - cursor);
    } else if (tok == "\033[3~") {
        cand.erase(cursor, following(cand.text, cursor) - cursor);
    } else if (tok == "\n" || tok == "\033\r" || tok == "\033\n" || tok == "\033[13;2u" ||
               tok == "\033[27;2;13~" || tok == "\033[13;3u") {
        if (cand.bytes() >= input_limit) return false;
        cand.text.insert(cursor++, 1, '\n');
    } else if (tok == "\033[D") {
        cursor = previous(cand.text, cursor);
    } else if (tok == "\033[C") {
        cursor = following(cand.text, cursor);
    } else if (tok == "\033b" || tok == "\033B" || tok == "\033[1;3D" || tok == "\033[1;5D") {
        cursor = word_prev(cand.text, cursor);
    } else if (tok == "\033f" || tok == "\033F" || tok == "\033[1;3C" || tok == "\033[1;5C") {
        cursor = word_next(cand.text, cursor);
    } else if (tok == "\001" || tok == "\033[H" || tok == "\033OH" || tok == "\033[1~" ||
               tok == "\033[7~") {
        cursor = line_start(cand.text, cursor);
    } else if (tok == "\005" || tok == "\033[F" || tok == "\033OF" || tok == "\033[4~" ||
               tok == "\033[8~") {
        cursor = line_end(cand.text, cursor);
    } else if (tok == "\033[A" || tok == "\033[B" || tok == "\033[I" || tok == "\033[O") {
        return true;
    } else if (text_key(tok)) {
        if (cand.bytes() + tok.size() > input_limit) return false;
        cand.text.insert(cursor, tok);
        cursor += tok.size();
    } else {
        return false;
    }
    return true;
}

void Terminal::sync_tool_composer() {
    using namespace tui_detail;
    auto* screen = SessionScreen::current();
    if (!screen || screen->in_overlay() || screen->details_open() || screen->editing()) return;

    const size_t ta_sz = screen->typeahead.size();
    const size_t ta_front = ta_sz ? screen->typeahead.front().size() : 0;
    const size_t ta_back = ta_sz ? screen->typeahead.back().size() : 0;
    if (composer_sig_.valid && composer_sig_.gen == typeahead_gen_ && composer_sig_.ta == ta_sz &&
        composer_sig_.ta_front == ta_front && composer_sig_.ta_back == ta_back &&
        composer_sig_.in == input_.text.size() && composer_sig_.cur == cursor_ &&
        composer_sig_.q == queued_.size() && composer_sig_.paused == queue_paused_) {
        return;
    }
    composer_sig_ = {typeahead_gen_, ta_sz,        ta_front,     ta_back,
                     input_.text.size(), cursor_, queued_.size(), queue_paused_, true};

    ToolComposerState state;
    state.queue_paused = queue_paused_;
    for (const auto& item : queued_) {
        auto label = item.draft.expand(true);
        if (login_argument(label)) label = "/login ***";
        state.pending.push_back({std::move(label), item.kind == QueueKind::Steer});
    }

    // Non-destructively simulate input_ + screen->typeahead so live typing during tools
    // is immediately visible while keeping typeahead / saved_typeahead_ intact for approvals.
    Draft cand = input_;
    size_t cursor = std::min(cursor_, cand.text.size());
    bool in_paste = paste_state_.pasting;
    bool paste_cr = paste_state_.paste_cr;
    std::string paste_buf = in_paste ? paste_state_.paste : std::string{};
    bool overflowed = paste_state_.overflow;

    for (const auto& tok : screen->typeahead) {
        if (in_paste) {
            if (tok == "\033[201~") {
                in_paste = false;
                if (!overflowed && cand.bytes() + paste_buf.size() <= input_limit)
                    cursor += cand.paste(cursor, paste_buf);
                paste_buf.clear();
                overflowed = false;
            } else if (!overflowed && paste_text(tok)) {
                for (char c : tok) {
                    if (c != '\n' || !paste_cr) paste_buf += c == '\r' ? '\n' : c;
                    paste_cr = c == '\r';
                }
                if (cand.bytes() + paste_buf.size() > input_limit) overflowed = true;
            } else {
                break;
            }
            continue;
        }
        if (tok == "\033[200~") {
            in_paste = true;
            paste_cr = false;
            paste_buf.clear();
            overflowed = false;
            continue;
        }
        if (tok == "\r" || tok == "\t") {
            auto expanded = cand.expand(false);
            auto value = trim(expanded);
            if (value.empty() || local_input(value) || login_argument(expanded)) break;
            if (state.pending.size() < 8) {
                state.pending.push_back({cand.expand(true), tok == "\r"});
                cand = {};
                cursor = 0;
            }
            continue;
        }
        if (!apply_typeahead_edit(cand, cursor, tok)) break;
    }

    if (in_paste && !paste_buf.empty() && !overflowed) {
        const std::string_view pview =
            paste_buf.size() > 256 ? "[粘贴中…]" : std::string_view(paste_buf);
        cand.text.insert(std::min(cursor, cand.text.size()), pview);
    }
    state.draft = cand.expand(true);
    if (login_argument(state.draft)) state.draft = "/login ***";
    state.has_draft = !state.draft.empty();
    screen->set_tool_composer(std::move(state));
}

// Full-screen approval owns a line until Enter. The ordinary (canonical)
// fallback in app_ui.cpp remains available when no screen owns the TTY.
bool SessionScreen::read_approval(std::string& line) {
    for (int n = 0; n < 128 && tui_detail::device_readable(0); ++n) {
        auto key = tui_detail::read_device_key();
        if (key.empty()) return true; // default reject
        if (tui_detail::mouse_report(key) || tui_detail::paste_packet(key, approval_paste_)) continue;
        if (key == "\004") return true;
        if (key == "\r" || key == "\n") {
            line.swap(approval_line_);
            return true;
        }
        if (key == "\177" || key == "\b" || key == "\025") {
            size_t pos = key == "\025" ? 0 : tui_detail::previous(approval_line_, approval_line_.size());
            for (int i = cells(approval_line_.substr(pos)); i > 0; --i) display() << "\b \b";
            approval_line_.resize(pos);
        } else if (tui_detail::text_key(key) && approval_line_.size() + key.size() <= 2048) {
            approval_line_ += key;
            display() << key;
        }
    }
    display().flush();
    return false;
}

} // namespace kilncode
