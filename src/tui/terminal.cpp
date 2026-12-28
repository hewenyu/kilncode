#include "tui/terminal.hpp"
#include <algorithm>
#include <cctype>
#include <clocale>
#include <csignal>
#include <cwchar>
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

size_t following(const std::string& s, size_t pos) {
    if (pos < s.size()) ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xc0) == 0x80)
        ++pos;
    return pos;
}

int width(std::string_view s) {
    std::mbstate_t state{};
    int result = 0;
    while (!s.empty()) {
        wchar_t ch{};
        auto n = std::mbrtowc(&ch, s.data(), s.size(), &state);
        if (!n || n > s.size()) break;
        result += std::max(0, wcwidth(ch));
        s.remove_prefix(n);
    }
    return result;
}

std::string escape_sequence() {
    std::string seq;
    while (seq.size() < 32) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (poll(&fd, 1, 30) <= 0) break;
        char ch;
        if (::read(STDIN_FILENO, &ch, 1) != 1) break;
        seq += ch;
        if (seq.size() == 1) {
            if (ch == '\r' || ch == '\n') return "\n";
            if (ch != '[' && ch != 'O') break;
        } else if (seq[0] == 'O') {
            break;
        } else if (seq[0] == '[' && ch >= '@' && ch <= '~') {
            break;
        }
    }
    return seq;
}
} // namespace

Terminal::Terminal(std::string name) : prefix_(std::move(name)) {
    std::setlocale(LC_CTYPE, "");
    color_ = !std::getenv("NO_COLOR");
}

void Terminal::draw() const {
    winsize ws{};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &ws);
    int available = std::max(8, (ws.ws_col ? ws.ws_col : 80) - int(prefix_.size()) - 5);
    auto text = buffer_;
    std::replace(text.begin(), text.end(), '\n', ' ');
    std::replace(text.begin(), text.end(), '\t', ' ');
    size_t begin = cursor_, end = cursor_;
    int left = 0, right = 0;
    while (begin > 0) {
        size_t p = previous(text, begin);
        int n = width(std::string_view(text).substr(p, begin - p));
        if (left + n > available) break;
        left += n;
        begin = p;
    }
    while (end < text.size()) {
        size_t p = following(text, end);
        int n = width(std::string_view(text).substr(end, p - end));
        if (left + right + n > available) break;
        right += n;
        end = p;
    }
    std::cerr << "\r\033[2K" << (color_ ? "\033[1;36m" : "") << prefix_ << " › "
              << (color_ ? "\033[0m" : "") << text.substr(begin, end - begin);
    if (right) std::cerr << "\033[" << right << "D";
    std::cerr << std::flush;
}

Input Terminal::next(std::string& prompt, const std::function<bool()>& tick) {
    constexpr size_t kMaxInputBytes = 128 * 1024;
    RawInput raw;
    bool paste = false;
    bool paste_cr = false;
    auto can_insert_byte = [&](unsigned char u) -> bool {
        if (u < 0x80) return buffer_.size() + 1 <= kMaxInputBytes;
        if ((u & 0xC0) == 0x80) {
            if (buffer_.size() >= kMaxInputBytes || cursor_ == 0) return false;
            size_t start = cursor_;
            while (start > 0 && (static_cast<unsigned char>(buffer_[start - 1]) & 0xC0) == 0x80)
                --start;
            if (start == 0) return false;
            unsigned char lead = static_cast<unsigned char>(buffer_[start - 1]);
            size_t expected = (lead & 0xE0) == 0xC0   ? 2
                              : (lead & 0xF0) == 0xE0 ? 3
                              : (lead & 0xF8) == 0xF0 ? 4
                                                      : 0;
            size_t have = cursor_ - (start - 1);
            return expected > 1 && have < expected;
        }
        size_t need = (u & 0xE0) == 0xC0   ? 2
                      : (u & 0xF0) == 0xE0 ? 3
                      : (u & 0xF8) == 0xF0 ? 4
                                           : 0;
        return need > 0 && buffer_.size() + need <= kMaxInputBytes;
    };
    auto reset = [&] {
        paste = false;
        paste_cr = false;
        buffer_.clear();
        draft_.clear();
        cursor_ = 0;
        position_ = history_.size();
    };
    draw();
    for (;;) {
        if (g_resumed) {
            g_resumed = 0;
            g_resized = 0;
            raw.install_tstp();
            raw.apply_raw();
            draw();
        }
        if (g_resized) {
            g_resized = 0;
            draw();
        }
        if (terminating) return Input::Exit;
        if (interrupted) {
            interrupted = 0;
            reset();
            std::cerr << "\r\033[2K^C\n";
            draw();
        }
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (tick && tick() && !paste) {
            std::cerr << "\r\033[2K";
            return Input::Mail;
        }
        int ready = poll(&fd, 1, tick ? 60 : 300);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) system_error("terminal poll");
        if (!ready) continue;
        char ch;
        if (::read(STDIN_FILENO, &ch, 1) != 1 || (!paste && ch == 4 && buffer_.empty())) {
            std::cerr << "\r\033[2K\n";
            return Input::Exit;
        }
        if (paste) {
            if (ch == 27) {
                paste_cr = false;
                auto seq = escape_sequence();
                if (seq == "[201~") paste = false;
            } else if (ch == '\r') {
                paste_cr = true;
                if (buffer_.size() < kMaxInputBytes) buffer_.insert(cursor_++, 1, '\n');
            } else if (ch == '\n') {
                if (!paste_cr && buffer_.size() < kMaxInputBytes) buffer_.insert(cursor_++, 1, '\n');
                paste_cr = false;
            } else {
                paste_cr = false;
                auto uch = static_cast<unsigned char>(ch);
                if (((uch >= 32 && uch != 127) || ch == '\t') && can_insert_byte(uch)) {
                    buffer_.insert(cursor_++, 1, ch);
                }
            }
            if (!paste && poll(&fd, 1, 0) == 0) draw();
            continue;
        }
        if (ch == 27) {
            auto seq = escape_sequence();
            if (seq == "\n") {
                if (buffer_.size() < kMaxInputBytes) buffer_.insert(cursor_++, 1, '\n');
            } else if (seq == "[200~") {
                paste = true;
                paste_cr = false;
            } else if (seq == "[201~") {
                paste = false;
                paste_cr = false;
            } else if (seq.starts_with("[<") || (seq.size() == 2 && seq[0] == 'O' && seq[1] >= 'P' &&
                                               seq[1] <= 'S')) {
                // Ignore SGR mouse and function keys cleanly.
            } else if (seq == "[D")
                cursor_ = previous(buffer_, cursor_);
            else if (seq == "[C")
                cursor_ = following(buffer_, cursor_);
            else if (seq == "[H" || seq == "OH" || seq == "[1~" || seq == "[7~")
                cursor_ = 0;
            else if (seq == "[F" || seq == "OF" || seq == "[4~" || seq == "[8~")
                cursor_ = buffer_.size();
            else if (seq == "[3~")
                buffer_.erase(cursor_, following(buffer_, cursor_) - cursor_);
            else if (seq == "[A" || seq == "[B") {
                if (seq == "[A" && position_ > 0) {
                    if (position_ == history_.size()) draft_ = buffer_;
                    --position_;
                    buffer_ = history_[position_];
                    cursor_ = buffer_.size();
                } else if (seq == "[B" && position_ < history_.size()) {
                    ++position_;
                    buffer_ = position_ == history_.size() ? draft_ : history_[position_];
                    cursor_ = buffer_.size();
                }
            }
        } else if (ch == '\n' || ch == '\r') {
            if (cursor_ == buffer_.size() && !buffer_.empty() && buffer_.back() == '\\') {
                buffer_.back() = '\n';
            } else {
                prompt = trim(buffer_);
                if (!prompt.empty() && (history_.empty() || history_.back() != prompt)) {
                    if (history_.size() == 100) history_.erase(history_.begin());
                    history_.push_back(prompt);
                }
                reset();
                std::cerr << "\r\033[2K" << prefix_ << " › " << printable(prompt) << "\n";
                return Input::Line;
            }
        } else if (ch == 127 || ch == 8) {
            auto p = previous(buffer_, cursor_);
            buffer_.erase(p, cursor_ - p);
            cursor_ = p;
        } else if (ch == 1)
            cursor_ = 0;
        else if (ch == 5)
            cursor_ = buffer_.size();
        else if (ch == 11)
            buffer_.erase(cursor_);
        else if (ch == 21) {
            buffer_.erase(0, cursor_);
            cursor_ = 0;
        } else if (ch == 23) {
            size_t p = cursor_;
            while (p > 0 && std::isspace(static_cast<unsigned char>(buffer_[p - 1])))
                --p;
            while (p > 0 && !std::isspace(static_cast<unsigned char>(buffer_[p - 1])))
                --p;
            buffer_.erase(p, cursor_ - p);
            cursor_ = p;
        } else {
            auto uch = static_cast<unsigned char>(ch);
            if (((uch >= 32 && uch != 127) || ch == '\t') && can_insert_byte(uch)) {
                buffer_.insert(cursor_++, 1, ch);
            }
        }
        if (poll(&fd, 1, 0) == 0) draw();
    }
}
} // namespace kilncode
