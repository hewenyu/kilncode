#include "tui/screen.hpp"
#include "core/types.hpp"
#include <algorithm>
#include <cstdlib>
#include <ftxui/screen/string.hpp>
#include <iostream>
#include <sys/ioctl.h>
#include <termios.h>

namespace kilncode {
namespace {
SessionScreen* active = nullptr;
volatile std::sig_atomic_t owned = 0, suspended = 0, invalidated = 0;
// Button tracking is sufficient for wheel events. Avoid enabling motion or
// drag tracking, which flood slow PTYs. Restore the shell on every handoff.
constexpr char enter[] = "\033[?1049h\033[?2004h\033[?1000h\033[?1006h\033[2J\033[H";
constexpr char leave_alt[] = "\033[?2004l\033[?1000l\033[?1006l\033[0m\033[?25h\033[?1049l";
termios shell_mode{}, session_mode{};
void pause_between_prompts(int) {
    suspend_screen();
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
}
void resume_between_prompts(int) {
    resume_screen();
    signal(SIGTSTP, pause_between_prompts);
}

std::string rule(int n) {
    std::string out;
    while (n-- > 0) out += "─";
    return out;
}

std::string directory(const Json& meta) {
    auto dir = one_line(meta.value("root", ""), 4096);
    if (auto home = std::getenv("HOME"); home && *home && dir.starts_with(std::string(home) + "/"))
        dir.replace(0, std::string_view(home).size(), "~");
    return dir;
}

// Keep terminal positioning and color out of the transcript. Provider text
// already passes through printable() before reaching either output stream.
std::string plain(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\033' && s.substr(i, 2) == "\033[") {
            i += 2;
            while (i < s.size() && (s[i] < '@' || s[i] > '~')) ++i;
        } else if (s[i] == '\t') out += "    ";
        else if (s[i] != '\r') out += s[i];
    }
    return printable(out);
}
} // namespace

void suspend_screen() {
    if (!owned || suspended) return;
    suspended = 1;
    tcsetattr(STDIN_FILENO, TCSANOW, &shell_mode);
    auto n = ::write(STDERR_FILENO, leave_alt, sizeof(leave_alt) - 1);
    (void)n;
}

void resume_screen() {
    if (!owned || !suspended) return;
    suspended = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &session_mode);
    invalidated = 1;
    auto n = ::write(STDERR_FILENO, enter, sizeof(enter) - 1);
    (void)n;
}

TerminalSize::TerminalSize() {
    winsize ws{};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &ws);
    width = ws.ws_col ? ws.ws_col : 80;
    height = ws.ws_row ? ws.ws_row : 24;
    framed = active && width >= 32 && height >= 10;
    // Borderless full-width transcript: no │ side walls corrupting copy-paste.
    cols = std::max(1, width - (framed ? 2 : 1));
    rows = height - (framed ? 2 : 0);
}

int cells(std::string_view s) {
    return ftxui::string_width(std::string(s));
}
size_t fit(std::string_view s, int columns) {
    if (columns <= 0) return 0;
    size_t pos = 0;
    while (pos < s.size()) {
        auto next = pos + 1;
        while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xc0) == 0x80) ++next;
        columns -= next == pos + 1 ? 1 : cells(s.substr(pos, next - pos));
        if (columns < 0) break;
        pos = next;
    }
    return pos;
}

std::string line(std::string_view s, int cols) {
    if (cols <= 0) return {};
    auto text = printable(s);
    for (auto& c : text)
        if (c == '\n' || c == '\t') c = ' ';
    if (fit(text, cols) == text.size()) return text;
    return text.substr(0, fit(text, cols - 1)) + "…";
}

bool light_background() {
    const char* colors = std::getenv("COLORFGBG");
    if (!colors) return false;
    std::string_view value(colors);
    auto bg = value.substr(value.rfind(';') + 1);
    return bg == "7" || bg == "15" || bg == "255";
}

SessionScreen::SessionScreen(const Json& meta, bool interactive)
    : meta_(meta), tty_(std::cerr.rdbuf()), color_(!std::getenv("NO_COLOR")),
      light_(light_background()), md_(color_, light_) {
    const auto term = std::getenv("TERM");
    if (!interactive || !isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || !isatty(STDERR_FILENO) ||
        (term && std::string_view(term) == "dumb")) return;
    // Wheel reports arrive even between model requests. Keep them out of
    // canonical input and echo, while leaving Ctrl+C as a signal during tools.
    if (tcgetattr(STDIN_FILENO, &shell_mode)) return;
    session_mode = shell_mode;
    session_mode.c_lflag &= ~(ICANON | ECHO | IEXTEN);
    session_mode.c_iflag &= ~ICRNL;
#ifdef VSTATUS
    session_mode.c_cc[VSTATUS] = _POSIX_VDISABLE;
#endif
    session_mode.c_cc[VMIN] = 1;
    session_mode.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &session_mode)) return;
    std::cout.flush();
    std::cerr.flush();
    struct sigaction action{};
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    action.sa_handler = pause_between_prompts;
    sigaction(SIGTSTP, &action, &tstp_);
    action.sa_handler = resume_between_prompts;
    sigaction(SIGCONT, &action, &cont_);
    active = this;
    owned = 1;
    tty_ << enter << std::flush;
    out_ = std::cout.rdbuf(this);
    err_ = std::cerr.rdbuf(&err_buf_);
    if (!color_ || std::getenv("REDUCE_MOTION")) phase_ = 6;
}

SessionScreen::~SessionScreen() { leave(); }
SessionScreen* SessionScreen::current() { return active; }
std::ostream& SessionScreen::display() { return active ? active->tty_ : std::cerr; }

void SessionScreen::leave() {
    if (active != this) return;
    std::cout.rdbuf(out_);
    std::cerr.rdbuf(err_);
    active = nullptr;
    owned = 0;
    if (!suspended) {
        tty_ << leave_alt << std::flush;
        tcsetattr(STDIN_FILENO, TCSANOW, &shell_mode);
    }
    suspended = 0;
    sigaction(SIGTSTP, &tstp_, nullptr);
    sigaction(SIGCONT, &cont_, nullptr);
}

void SessionScreen::overlay(bool showing) {
    overlay_ = showing;
    if (showing) {
        approval_paste_ = false;
        if (!typeahead.empty()) {
            for (auto& tok : typeahead) {
                if (saved_typeahead_.size() >= 4096) break;
                saved_typeahead_.push_back(std::move(tok));
            }
            typeahead.clear();
        }
    } else {
        typeahead.clear();
        while (!saved_typeahead_.empty() && typeahead.size() < 4096) {
            typeahead.push_back(std::move(saved_typeahead_.front()));
            saved_typeahead_.pop_front();
        }
        saved_typeahead_.clear();
    }
    approval_line_.clear();
    invalidated = 1;
    tty_ << "\033[?25h\033[H\033[2J" << std::flush;
}

void SessionScreen::update_tool_preview(std::string_view chunk) {
    if (chunk.empty()) return;
    if (chunk.size() > 8192) {
        size_t start = chunk.size() - 8192;
        while (start < chunk.size() &&
               (static_cast<unsigned char>(chunk[start]) & 0xc0) == 0x80)
            ++start;
        chunk.remove_prefix(start);
    }
    std::string candidate;
    size_t pos = 0;
    while (pos <= chunk.size()) {
        auto nl = chunk.find('\n', pos);
        auto line_seg = chunk.substr(pos, nl == chunk.npos ? chunk.size() - pos : nl - pos);
        size_t rpos = 0;
        std::string folded;
        while (rpos <= line_seg.size()) {
            auto cr = line_seg.find('\r', rpos);
            auto part = line_seg.substr(rpos, cr == line_seg.npos ? line_seg.size() - rpos : cr - rpos);
            auto cleaned = trim(plain(part));
            if (!cleaned.empty()) folded = std::move(cleaned);
            if (cr == line_seg.npos) break;
            rpos = cr + 1;
        }
        if (!folded.empty()) candidate = std::move(folded);
        if (nl == chunk.npos) break;
        pos = nl + 1;
    }
    if (candidate.empty()) return;
    if (candidate.size() > 256) {
        size_t n = 256;
        while (n > 0 && (static_cast<unsigned char>(candidate[n]) & 0xc0) == 0x80) --n;
        candidate.resize(n);
    }
    if (candidate != tool_preview_) {
        tool_preview_ = std::move(candidate);
        dirty_ = true;
    }
}

void SessionScreen::record_step_timing(const StepTiming& timing) {
    last_timing_ = timing;
    dirty_ = true;
}

void SessionScreen::record_reasoning_summary(std::string_view delta, bool section_break) {
    std::string cleaned = plain(delta);
    bool changed = false;
    if (section_break && !reasoning_summary_.empty()) {
        if (!reasoning_summary_.ends_with("\n\n")) {
            reasoning_summary_ += reasoning_summary_.ends_with('\n') ? "\n" : "\n\n";
            changed = true;
        }
    }
    if (!cleaned.empty()) {
        if (section_break && trim(cleaned).empty()) {
            cleaned.clear();
        } else if (reasoning_summary_.empty()) {
            size_t first = cleaned.find_first_not_of('\n');
            if (first == std::string::npos) cleaned.clear();
            else if (first > 0) cleaned.erase(0, first);
        } else if (cleaned == "\n\n" && reasoning_summary_.ends_with("\n\n")) {
            cleaned.clear();
        }
    }
    if (!cleaned.empty()) {
        reasoning_summary_ += cleaned;
        changed = true;
    }
    if (!changed) return;
    if (reasoning_summary_.size() > 2048) {
        size_t drop = reasoning_summary_.size() - 2048;
        while (drop < reasoning_summary_.size() &&
               (static_cast<unsigned char>(reasoning_summary_[drop]) & 0xc0) == 0x80)
            ++drop;
        reasoning_summary_.erase(0, drop);
    }
    dirty_ = true;
    pulse_dirty_ = true;
}

void SessionScreen::record_reasoning_tokens(std::int64_t tokens) {
    if (tokens < 0 || tokens == reasoning_tokens_) return;
    reasoning_tokens_ = tokens;
    mark_pulse_dirty();
}

void SessionScreen::update_pulse() {
    pulse_dirty_ = true;
    dirty_ = true;
    if (!editing_) refresh_impl(false, false);
}

void SessionScreen::open_approval_pane(const std::vector<std::string>& card_rows) {
    overlay_ = true;
    approval_paste_ = false;
    if (!typeahead.empty()) {
        for (auto& tok : typeahead) {
            if (saved_typeahead_.size() >= 4096) break;
            saved_typeahead_.push_back(std::move(tok));
        }
        typeahead.clear();
    }
    approval_line_.clear();
    invalidated = 1;
    if (suspended) return;

    const TerminalSize size;
    const int w = size.width, h = size.height, cols = size.cols;
    wrap(cols);
    std::vector<std::string> live;
    for (const auto& ml : md_.preview_lines(cols)) {
        auto clean_ml = ml.styled ? strip_ansi(ml.text) : ml.text;
        for (std::string_view rest(clean_ml); !rest.empty();) {
            auto n = fit(rest, cols);
            if (!n) break;
            live.emplace_back(rest.substr(0, n));
            rest.remove_prefix(n);
        }
    }
    auto tail = plain(partial_);
    for (std::string_view rest(tail); !rest.empty();) {
        auto n = fit(rest, cols);
        if (!n) break;
        live.emplace_back(rest.substr(0, n));
        rest.remove_prefix(n);
    }
    const int total = int(wrapped_.size() + live.size());
    const auto edge = style(66, 66), accent = style(215, 166, true), muted = style(247, 240);
    const std::string reset = color_ ? "\033[0m" : "";
    auto card_style = [&](std::string_view r, bool last) -> std::string {
        if (!color_) return {};
        if (last) return accent;
        if (r.starts_with("  + ")) return light_ ? "\033[38;5;22;48;5;194m" : "\033[38;5;157;48;5;22m";
        if (r.starts_with("  - ")) return light_ ? "\033[38;5;124;48;5;224m" : "\033[38;5;217;48;5;52m";
        if (r.starts_with("  [删除文件]") || r.starts_with("  [包含删除文件]"))
            return style(210, 124, true);
        if (r.starts_with("  [新增文件]") || r.starts_with("  [修改文件]") ||
            r.starts_with("  [移动至]") || r.starts_with("  [整文件替换]"))
            return style(80, 30, true);
        if (r.starts_with("  ⋮ ") || r.starts_with("  … ")) return muted;
        return {};
    };

    // If the approval card itself exceeds viewport height (e.g. a multi-KB shell command),
    // stream every card line sequentially so no executable argument is ever hidden.
    if (int(card_rows.size()) + 1 > h) {
        std::string out = "\033[?25l\033[H\033[2J";
        std::string title = "需要裁决";
        int gap = std::max(1, w - cells(title) - 5);
        out += edge + "── " + accent + title + reset + edge + " " + rule(gap) + reset + "\n";
        for (size_t i = 0; i < card_rows.size(); ++i) {
            bool last = (i + 1 == card_rows.size());
            out += card_style(card_rows[i], last) + card_rows[i] + reset + (last ? "" : "\n");
        }
        out += "\033[?25h";
        tty_ << out << std::flush;
        return;
    }

    // Reserve room for the approval card while keeping up to 12 recent transcript lines visible.
    const int card_h = int(card_rows.size());
    const int context_h = std::min({12, total, std::max(0, h - card_h - 1)});

    std::string out = "\033[?25l\033[H\033[2J";
    int y = 0;
    const int start = std::max(0, total - context_h);
    for (int i = 0; i < context_h && y < h - 1; ++i, ++y) {
        const int idx = start + i;
        std::string text;
        if (idx < int(wrapped_.size())) {
            const auto& entry = wrapped_[size_t(idx)];
            text = entry.styled ? strip_ansi(entry.text) : entry.text;
        } else {
            text = live[size_t(idx - int(wrapped_.size()))];
        }
        out += "\033[" + std::to_string(y + 1) + ";1H" + muted + line(text, w - 1) + reset + "\033[K";
    }
    if (y < h - 1) {
        std::string title = "需要裁决";
        int gap = std::max(1, w - cells(title) - 5);
        out += "\033[" + std::to_string(y + 1) + ";1H" + edge + "── " + accent + title + reset +
               edge + " " + rule(gap) + reset + "\033[K";
        ++y;
    }
    for (size_t i = 0; i < card_rows.size() && y < h; ++i, ++y) {
        bool last = (i + 1 == card_rows.size());
        auto rendered = line(card_rows[i], w - 1);
        out += "\033[" + std::to_string(y + 1) + ";1H" + card_style(card_rows[i], last) +
               rendered + reset + "\033[K";
        if (last) {
            out += "\033[" + std::to_string(y + 1) + ";" +
                   std::to_string(std::clamp(cells(rendered) + 1, 1, w)) + "H";
        }
    }
    out += "\033[?25h";
    tty_ << out << std::flush;
}

void SessionScreen::clear(const std::string& notice) {
    notice_ = notice;
    events_.clear();
    tool_preview_.clear();
    last_timing_.reset();
    reasoning_summary_.clear();
    reasoning_tokens_ = 0;
    pulse_dirty_ = false;
    partial_from_err_ = false;
    md_.reset();
    tool_composer_ = {};
    read_count_ = search_count_ = 0;
    explore_seen_.clear();
    detail_top_ = 0;
    dock_focus_ = -1;
    report_ = std::string::npos;
    history_.clear();
    wrapped_.clear();
    partial_.clear();
    bytes_ = pending_ = offset_ = total_ = 0;
    invalidated = 1;
}

void SessionScreen::follow(std::string_view prompt) {
    offset_ = 0;
    notice_.clear();
    auto command = prompt.substr(0, prompt.find(' '));
    // Start long reference pages at their heading. Normal conversation
    // always follows the latest response.
    report_ = command == "/help" || command == "/context" || command == "/models" ||
              command == "/corps" || command == "/boards" || command == "/plugins"
                  ? history_.size()
                  : std::string::npos;
}

void SessionScreen::restore_session_input() const {
    if (!suspended) tcsetattr(STDIN_FILENO, TCSANOW, &session_mode);
}

void SessionScreen::toggle_details() {
    details_ = !details_;
    // The reader can span a tool, a model request and the next prompt.
    // Ctrl+C belongs to it even between the editor's raw-input scopes.
    session_mode.c_cc[VINTR] = details_ ? _POSIX_VDISABLE : shell_mode.c_cc[VINTR];
    if (details_) detail_top_ = 0;
    dirty_ = true;
    invalidated = 1;
}

void SessionScreen::wheel(int direction) {
    if (details_) {
        detail_top_ = std::clamp(detail_top_ + 3 * direction, 0, detail_max_);
        dirty_ = true;
        return;
    }
    // Clamp each notch, even when a trackpad sends a whole burst at once.
    int next = std::clamp(offset_ - 3 * direction, 0, std::max(0, total_ - page_));
    // The editor coalesces buffered events into one paint. During tools
    // the control pump must request its own repaint.
    if (!editing_ && offset_ != next) dirty_ = true;
    offset_ = next;
}

bool SessionScreen::scroll(const std::string& key) {
    if (details_) {
        int step = std::max(1, TerminalSize{}.rows - 2);
        if (key == "\033[5~") detail_top_ -= step;
        else if (key == "\033[6~") detail_top_ += step;
        else if (key == "\033[A" || key == "\033OA") --detail_top_;
        else if (key == "\033[B" || key == "\033OB") ++detail_top_;
        else if (key == "\033[H" || key == "\033OH" || key == "\033[1~") detail_top_ = 0;
        else if (key == "\033[F" || key == "\033OF" || key == "\033[4~") detail_top_ = detail_max_;
        else return false;
        detail_top_ = std::clamp(detail_top_, 0, detail_max_);
        dirty_ = true;
        return true;
    }
    if (key == "\033[5~") offset_ += std::max(1, page_ - 2);
    else if (key == "\033[6~") offset_ = std::max(0, offset_ - std::max(1, page_ - 2));
    else if (offset_ && (key == "\033[F" || key == "\033OF" || key == "\033[4~" || key == "\033")) offset_ = 0;
    else return false;
    return true;
}

SessionScreen::int_type SessionScreen::ErrBuf::overflow(int_type ch) {
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
        auto c = traits_type::to_char_type(ch);
        owner->write_stream(&c, 1, true);
    }
    return traits_type::not_eof(ch);
}

std::streamsize SessionScreen::ErrBuf::xsputn(const char* data, std::streamsize count) {
    return owner->write_stream(data, count, true);
}

void SessionScreen::push_history(MarkdownLine entry) {
    constexpr size_t limit = 512 * 1024;
    if (!entry.text.empty() || (!history_.empty() && !history_.back().text.empty())) {
        bytes_ += entry.text.size();
        history_.push_back(std::move(entry));
    }
    while (history_.size() > 1 && (history_.size() > 2048 || bytes_ > limit)) {
        bytes_ -= history_.front().text.size();
        history_.pop_front();
        if (report_ && report_ != std::string::npos) --report_;
        pending_ = 0;
    }
    dirty_ = true;
}

void SessionScreen::flush_partial_line() {
    if (partial_.empty()) return;
    auto content = plain(partial_);
    partial_.clear();
    push_history({std::move(content), false});
}

void SessionScreen::append_assistant(std::string_view text) {
    if (text.empty()) return;
    flush_partial_line();
    read_count_ = search_count_ = 0;
    explore_seen_.clear();
    for (auto& ml : md_.feed(text)) push_history(std::move(ml));
    dirty_ = true;
}

void SessionScreen::finish_assistant() {
    for (auto& ml : md_.flush()) push_history(std::move(ml));
    dirty_ = true;
}

void SessionScreen::retract_assistant() {
    md_.reset();
    discard_partial();
    dirty_ = true;
}

void SessionScreen::set_tool_composer(ToolComposerState state) {
    if (state == tool_composer_) return;
    tool_composer_ = std::move(state);
    dirty_ = true;
}

void SessionScreen::discard_partial() {
    if (partial_.empty() || partial_from_err_) return;
    partial_.clear();
    dirty_ = true;
}

SessionScreen::int_type SessionScreen::overflow(int_type ch) {
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
        auto c = traits_type::to_char_type(ch);
        write_stream(&c, 1, false);
    }
    return traits_type::not_eof(ch);
}

std::streamsize SessionScreen::xsputn(const char* data, std::streamsize count) {
    return write_stream(data, count, false);
}

std::streamsize SessionScreen::write_stream(const char* data, std::streamsize count, bool is_err) {
    // Keep only the live scrollback in memory. The session journal remains complete.
    constexpr size_t limit = 512 * 1024;
    if (count <= 0) return count;
    std::string_view text(data, size_t(count));
    // Flush uncommitted partial_ before switching between stdout (model text)
    // and stderr (orthogonal status/activity lines) to prevent mid-line splicing.
    if (!partial_.empty() && partial_from_err_ != is_err) flush_partial_line();
    partial_from_err_ = is_err;
    while (!text.empty()) {
        auto n = text.find_first_of("\r\n");
        partial_.append(text.substr(0, n));
        if (partial_.size() > limit) {
            size_t drop = partial_.size() - limit;
            // Advance past any UTF-8 continuation bytes so we never split a codepoint.
            while (drop < partial_.size() &&
                   (static_cast<unsigned char>(partial_[drop]) & 0xc0) == 0x80)
                ++drop;
            partial_.erase(0, drop);
        }
        if (n == text.npos) break;
        if (text[n] == '\r') {
            // Progress replaces the pending line with CR + EL. CRLF is a
            // single line ending even when split across two writes.
            if (text.substr(n + 1).starts_with("\033[")) partial_.clear();
        } else {
            auto content = plain(partial_);
            partial_.clear();
            push_history({std::move(content), false});
        }
        text.remove_prefix(n + 1);
    }
    dirty_ = true;
    return count;
}

void SessionScreen::wrap(int cols) {
    if (!pending_ || columns_ != cols) {
        wrapped_.clear();
        columns_ = cols;
        pending_ = 0;
    }
    while (pending_ < history_.size()) {
        if (pending_ == report_) first_row_ = int(wrapped_.size());
        const auto& entry = history_[pending_++];
        if (entry.styled) {
            for (auto& row : ansi_wrap(entry.text, cols))
                wrapped_.push_back({std::move(row), true});
            continue;
        }
        std::string_view rest(entry.text);
        do {
            auto n = fit(rest, cols);
            if (!n && !rest.empty()) break;
            wrapped_.push_back({std::string(rest.substr(0, n)), false});
            rest.remove_prefix(n);
        } while (!rest.empty());
    }
}

std::string SessionScreen::style(int dark, int light, bool bold) const {
    if (!color_) return {};
    return std::string(bold ? "\033[1;38;5;" : "\033[38;5;") + std::to_string(light_ ? light : dark) + "m";
}

std::vector<std::string> SessionScreen::home(int rows, int cols) const {
    const auto& routes = meta_.at("routing");
    const auto reset = color_ ? "\033[0m" : "";
    const bool full = meta_.at("permission_mode") == "full";
    std::vector<std::string> details;
    auto add = [&](const std::string& name, std::string value) {
        int room = cols - cells(name) - 2;
        if (cells(value) > room && value.rfind('/') != value.npos)
            value = "…" + value.substr(value.rfind('/'));
        details.push_back(name + "  " + line(value, room));
    };
    add("目录", directory(meta_));
    add("权限", full ? (cols >= 51 ? "full · 自动运行命令与写入文件，无系统沙箱"
                                      : "full · 无系统沙箱") : "auto · 按策略审批工具调用");
    if (!routes.empty()) {
        for (auto role : {"commander", "executor", "auditor"}) {
            if (role == std::string_view("auditor") && full) continue;
            const auto& model = routes.at(role);
            auto value = one_line(model.value("model", ""));
            if (model.at("reasoning_level").is_string())
                value += " · " + one_line(model.at("reasoning_level").get<std::string>());
            std::string label = role == std::string_view("commander") ? "主力" :
                                role == std::string_view("executor") ? "执行" : "审批";
            add(cols >= 48 ? label + "模型" : label, value);
        }
    }
    if (notice_.empty() && !meta_.value("label", "").empty())
        add("继续", one_line(meta_.value("label", ""), 120));

    std::vector<std::string> out;
    if (rows >= int(details.size()) + 7 && cols >= 51) {
        // A single sweep on entry, never a blocking intro or an idle animation.
        static constexpr const char* logo[] = {
            "█   █  █  █      █   █    ▄▀▀▀  ▄▀▀▀▄  █▀▀▀▄  █▀▀▀▀",
            "█  █   █  █      ██  █    █     █   █  █   █  █    ",
            "██▀    █  █      █ █ █    █     █   █  █   █  █▀▀▀ ",
            "█  █   █  █      █  ██    █     █   █  █   █  █    ",
            "█   █  █  █▄▄▄▄  █   █    ▀▄▄▄  ▀▄▄▄▀  █▄▄▄▀  █▄▄▄▄"};
        for (auto row : logo) {
            std::string_view text(row);
            const auto split = fit(text, 22);
            const bool sweep = phase_ == int(out.size()) + 1;
            out.push_back(std::string(std::max(0, (cols - cells(row)) / 2), ' ') +
                          style(sweep ? 222 : 215, sweep ? 208 : 166, true) + std::string(text.substr(0, split)) +
                          style(sweep ? 159 : 79, sweep ? 37 : 30, true) + std::string(text.substr(split)) + reset);
        }
        out.emplace_back();
    }
    int longest = 0;
    for (const auto& s : details) longest = std::max(longest, cells(s));
    auto pad = std::string(std::max(0, (cols - longest) / 2), ' ');
    for (const auto& s : details) {
        if (int(out.size()) == rows) break;
        out.push_back(pad + s);
    }
    if (!routes.empty() && rows >= int(out.size()) + 2 && cols >= 54) {
        constexpr std::string_view hint =
            "提示  运行中直接输入并 Enter 中途纠偏 · /rollback 撤销 · /candidates 提炼插件";
        auto hint_pad = cells(pad) + cells(hint) <= cols
                            ? pad
                            : std::string(std::max(0, (cols - std::min(cols, cells(hint))) / 2), ' ');
        out.emplace_back();
        out.push_back(hint_pad + line(hint, std::max(1, cols - cells(hint_pad))));
    }
    return out;
}

void SessionScreen::draw(const TerminalSize& size, const std::vector<std::string>& panel,
                         int row, int col, int active_row, int band, bool placeholder, int offset,
                         const std::string& title, bool body_only) {
    if (overlay_ || suspended) return;
    const int w = size.width, h = size.height, cols = size.cols;
    const int left = size.framed ? 1 : 0;
    const int count = std::min(size.rows, int(panel.size()));
    const int space = body_only ? page_ : size.rows - count;
    if (body_only && !details_ && (invalidated || height_ != h || columns_ != cols || space > size.rows)) return;
    const bool fresh = invalidated || height_ != h || columns_ != cols;
    if (fresh) {
        painted_.assign(h, {});
        height_ = h;
        invalidated = 0;
    }
    wrap(cols);
    if (!details_) page_ = space;
    std::vector<MarkdownLine> live;
    for (const auto& ml : md_.preview_lines(cols)) {
        if (ml.styled) {
            for (auto& r : ansi_wrap(ml.text, cols)) live.push_back({std::move(r), true});
        } else {
            for (std::string_view rest(ml.text); !rest.empty();) {
                auto n = fit(rest, cols);
                if (!n) break;
                live.push_back({std::string(rest.substr(0, n)), false});
                rest.remove_prefix(n);
            }
        }
    }
    auto tail = plain(partial_);
    for (std::string_view rest(tail); !rest.empty();) {
        auto n = fit(rest, cols);
        if (!n) break;
        live.push_back({std::string(rest.substr(0, n)), false});
        rest.remove_prefix(n);
    }
    const int total = int(wrapped_.size() + live.size());
    // Pin the reader to the same rows as the streaming line grows or is
    // committed. Counting just completed rows makes the view jump on newline.
    if (offset_ && !fresh) offset_ += total - total_;
    total_ = total;
    panel_top_ = space + (size.framed ? 3 : 1);
    if (!details_ && report_ != std::string::npos && editing_ && !body_only) {
        offset_ = total - space - first_row_;
        report_ = std::string::npos;
    }
    offset_ = std::clamp(offset_, 0, std::max(0, total - page_));
    const auto edge = style(240, 248), accent = style(80, 30, true), muted = style(247, 240);
    const std::string reset = color_ ? "\033[0m" : "";
    std::string out;
    int last = -2;
    auto paint = [&](int y, std::string content, bool always = false) {
        if (y < 0 || y >= h || (!always && content == painted_[y])) return;
        if (y == last + 1) out += "\n";
        else out += "\033[" + std::to_string(y + 1) + ";1H";
        out += content;
        last = y;
        painted_[y] = std::move(content);
    };
    // Borderless content rows: no │ vertical side walls so copy-paste stays clean.
    auto inside = [&](std::string text) {
        if (left) text = " " + text;
        text += "\033[K" + reset;
        return text;
    };
    auto rail = [&](int y, const std::string& label, std::string hint) {
        auto name = line(label, w - 6);
        int gap = std::max(1, w - cells(name) - 4);
        if (cells(hint) + 3 > gap) hint.clear();
        if (!hint.empty()) hint = " " + hint + " ";
        paint(y, edge + "─ " + accent + name + reset + edge + " " +
                 rule(std::max(1, gap - cells(hint))) + reset + muted + hint + reset + "\033[K");
    };

    if (details_) {
        auto rows = detail_rows(cols);
        int room = std::max(0, h - 2);
        detail_max_ = std::max(0, int(rows.size()) - room);
        detail_top_ = std::min(detail_top_, detail_max_);
        auto position = std::to_string(detail_top_ + 1) + " / " + std::to_string(rows.size());
        if (size.framed) rail(0, "执行详情", position);
        else paint(0, line("执行详情  " + position, cols) + "\033[K");
        for (int i = 0; i < room; ++i) {
            auto at = detail_top_ + i;
            std::string text;
            if (at < int(rows.size())) {
                const auto& s = rows[at];
                text = (s.starts_with("第 ") || s.starts_with("主力") ? accent :
                        s.starts_with("×") ? style(210, 124) : "") + s + reset;
            }
            paint(i + 1, inside(text));
        }
        if (h > 1)
            paint(h - 1, muted + line(" Esc / Ctrl+O 返回   ↑↓ 滚动   PgUp / PgDn 翻页   End 末尾", w - 1) +
                         reset + "\033[K");
        dirty_ = false;
        if (!out.empty()) tty_ << "\033[?25l" << out << std::flush;
        return;
    }
    const bool empty = !total;
    const int stage = static_cast<int>(setup);
    static constexpr const char* steps[] = {"", "连接服务", "主力模型", "执行模型", "上下文", "核对保存"};
    static constexpr const char* tips[] = {
        "", "选择服务预设或填写地址；若已配置环境变量可直接回车复用。",
        "主力负责与你对话、规划任务和汇总结果。",
        "执行模型处理并行任务。暂时不确定时，可直接跟随主力。",
        "按服务实际支持的窗口选择。接近阈值时会自动压缩对话。",
        "核对两种角色和密钥保存方式，确认后生效。"};
    if (size.framed && !body_only) {
        auto id = "@" + one_line(meta_.value("corps_id", ""));
        auto location = fs::path(directory(meta_)).filename().string();
        auto mode = meta_.value("permission_mode", "");
        if (!empty && cells(id + location + mode) + 33 <= w)
            id = location + "  ·  " + mode + "  ·  " + id;
        rail(0, w >= 43 ? "KilnCode  v" KILNCODE_VERSION : "KilnCode", id);
    }
    std::vector<std::string> welcome;
    if (empty) welcome = home(space, cols);
    if (!notice_.empty() && space) {
        if (int(welcome.size()) >= space) welcome.resize(space - 1);
        if (int(welcome.size()) + 2 <= space) welcome.emplace_back();
        auto clipped = line(notice_, cols);
        welcome.push_back(std::string(std::max(0, (cols - cells(clipped)) / 2), ' ') + accent + clipped + reset);
    }
    int first = std::max(0, (space - int(welcome.size())) / 2);
    auto begin = std::max(0, total - space - offset_);
    for (int i = 0; i < space; ++i) {
        std::string content;
        if (empty) {
            if (i >= first && i - first < int(welcome.size())) content = welcome[i - first];
        } else if (begin + i < int(wrapped_.size())) {
            const auto& entry = wrapped_[begin + i];
            const auto& text = entry.text;
            if (entry.styled) content = text + reset;
            else if (text.starts_with(meta_.value("corps_id", "") + " › ")) content = accent + text + reset;
            else if (text.starts_with("  本轮交付") || text.starts_with("蜂群 ·") ||
                     text.starts_with("  ↳ 已注入")) content = accent + text + reset;
            else if (text.starts_with("  ✓") || text.starts_with("  • 已探索"))
                content = style(108, 28) + text + reset;
            else if (text.starts_with("  ×") || text.starts_with("kilncode:"))
                content = style(210, 124) + text + reset;
            else if (text.starts_with("  · 思考") || text.starts_with("  ↷") ||
                     text.starts_with("    └ ") || text.starts_with("      "))
                content = muted + text + reset;
            else content = text;
        } else if (begin + i < total) {
            const auto& entry = live[begin + i - int(wrapped_.size())];
            content = entry.styled ? (entry.text + reset) : entry.text;
        }
        if (stage && !offset_ && space - total >= 5 && cols >= 42) {
            const int middle = (space + total) / 2;
            if (i == middle - 1) {
                std::string track;
                const char* labels[] = {"连接", "模型", "执行", "窗口", "保存"};
                for (int n = 1; n <= 5; ++n) {
                    if (n > 1) track += "   ";
                    track += (n == stage ? accent : muted) + (n < stage ? "✓ " : n == stage ? "› " : "· ") +
                             labels[n - 1] + reset;
                }
                content = std::string((cols - 42) / 2, ' ') + track;
            } else if (i == middle + 1 && cells(tips[stage]) <= cols) {
                content = std::string((cols - cells(tips[stage])) / 2, ' ') + tips[stage];
            }
        }
        paint(i + int(size.framed), inside(content));
    }
    if (!body_only) {
        if (size.framed) {
            std::string hint;
            if (offset_) hint = w >= 55 ? "PgUp / PgDn 翻页  ·  End 回到底部" : "PgDn  End";
            else if (total > space) hint = w >= 55 ? "滚轮 / PgUp 回看" : "PgUp 回看";
            auto heading = stage ? std::to_string(stage) + "/5 " + steps[stage] : title;
            if (offset_) heading = "回看 ↑" + std::to_string(offset_);
            rail(1 + space, heading, hint);
        }
        const int base = space + (size.framed ? 2 : 0);
        const auto steer_sgr = style(215, 166, true);
        const auto italic_muted = color_ ? (muted + "\033[3m") : "";
        for (int i = 0; i < count; ++i) {
            std::string s;
            if (color_) {
                const auto& item = panel[i];
                if (title == "蜂群" || title == "执行") {
                    if (band > 0 && i >= offset && i < band + offset)
                        s = light_ ? "\033[48;5;255;38;5;234m" : "\033[48;5;236;38;5;255m";
                    else if (item.starts_with("⚡ ")) s = steer_sgr;
                    else if (item.starts_with("⏳ ") || item.starts_with("队列已暂停")) s = muted;
                    else if (item.starts_with("  ↳ ") || item.starts_with("    ")) s = italic_muted;
                    else s = item.starts_with("✓") || item.starts_with("  ✓") ? style(108, 28) :
                             item.starts_with("×") || item.starts_with("  ×") ? style(210, 124) :
                             item.starts_with("● ") || item.starts_with("⠋") || item.starts_with("⠙") ||
                             item.starts_with("⠹") || item.starts_with("⠸") || item.starts_with("⠼") ||
                             item.starts_with("⠴") || item.starts_with("⠦") || item.starts_with("⠧") ||
                             item.starts_with("⠇") || item.starts_with("⠏") || item.starts_with("+ ") ? accent :
                             i == count - 1 ? muted : "";
                } else if (i == active_row) s = light_ ? "\033[48;5;152;38;5;23m" : "\033[48;5;23;38;5;159m";
                else if (i >= offset && i < band + offset)
                    s = light_ ? (placeholder ? "\033[48;5;255;38;5;240m" : "\033[48;5;255;38;5;234m")
                               : (placeholder ? "\033[48;5;236;38;5;250m" : "\033[48;5;236;38;5;255m");
                else if (item.starts_with("⚡ ")) s = steer_sgr;
                else if (item.starts_with("⏳ ") || item.starts_with("队列已暂停")) s = muted;
                else if (i < offset && (item.starts_with("  ↳ ") || item.starts_with("    "))) s = italic_muted;
                else if (item.starts_with("● ")) s = accent;
                else if (item.starts_with("  ✓")) s = style(108, 28);
                else if (item.starts_with("  ×")) s = style(210, 124);
                else if (item.starts_with("▸▸ ") || item.starts_with("  + ") || i == count - 1) s = muted;
                else if (!band && i == row - 1) s = accent;
            }
            paint(base + i, inside(s + line(panel[i], cols)), editing_);
        }
        out += "\033[" + std::to_string(std::clamp(base + row + 1, 1, h)) + ";" +
               std::to_string(std::clamp(left + col + 1, 1, w)) + "H";
    }
    dirty_ = false;
    if (out.empty()) return;
    // Repaint from the origin on resize without touching shell scrollback.
    if (fresh) out.insert(0, "\033[2J\033[H");
    if (body_only) out = "\0337" + out + "\0338";
    tty_ << ("\033[?25l" + out + "\033[?25h") << std::flush;
}

void SessionScreen::show(const TerminalSize& size, const std::vector<std::string>& rows, int row,
                         int col, int active_row, int band, bool placeholder, int offset,
                         const std::string& title) {
    draw(size, rows, row, col, active_row, band, placeholder, offset, title);
}

void SessionScreen::refresh_impl(bool force, bool mark_editing_pulse) {
    if (overlay_ || suspended) return;
    const auto now = Clock::now();
    if (phase_ < 6 && now >= next_) {
        ++phase_;
        next_ = now + std::chrono::milliseconds(55);
        if (page_ && history_.empty() && partial_.empty() && !md_.has_pending())
            draw(TerminalSize{}, {}, 0, 0, -1, 0, false, 0, {}, true);
    }
    if (turn_start_ != Clock::time_point{} && !editing_ && (force || now >= next_beat_ || invalidated)) {
        next_beat_ = now + std::chrono::milliseconds(150);
        dirty_ = true;
    }
    if (editing_ && !force) {
        if (mark_editing_pulse) pulse_dirty_ = true;
        return;
    }
    if (dirty_ && editing_ && force && page_) {
        draw(TerminalSize{}, {}, 0, 0, -1, 0, false, 0, {}, true);
    } else if (dirty_ && !editing_) {
        const TerminalSize size;
        auto prog = progress(size);
        draw(size, prog.rows, prog.row, prog.col, -1, prog.band, false, prog.offset,
             meta_.at("active_units").empty() ? "执行" : "蜂群");
    }
}

void SessionScreen::tick() { refresh_impl(false, false); }

void SessionScreen::refresh(bool force) { refresh_impl(force, !force); }
} // namespace kilncode
