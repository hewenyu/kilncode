#include "terminal.hpp"
#include <algorithm>
#include <clocale>
#include <cwchar>
#include <iostream>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>

namespace kiln {
namespace {
class RawInput {
    termios saved_{};

  public:
    RawInput() {
        if (tcgetattr(STDIN_FILENO, &saved_) != 0) system_error("read terminal settings");
        auto raw = saved_;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) system_error("set terminal mode");
        std::cerr << "\033[?2004h";
    }
    ~RawInput() {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
        std::cerr << "\033[?2004l";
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
    while (seq.size() < 8) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (poll(&fd, 1, 30) <= 0) break;
        char ch;
        if (::read(STDIN_FILENO, &ch, 1) != 1) break;
        seq += ch;
        if ((seq.size() == 1 && ch != '[') || (seq.size() > 1 && ch >= '@' && ch <= '~')) break;
    }
    return seq;
}
}

Terminal::Terminal(const Config& config) {
    std::setlocale(LC_CTYPE, "");
    color_ = !std::getenv("NO_COLOR");
    prefix_ = config.name.empty() ? "kiln" : config.name;
    std::cerr << "\n  " << (color_ ? "\033[1;38;5;215m" : "") << "◆ KilnCode " KILNCODE_VERSION
              << (color_ ? "\033[0m" : "") << "    " << printable(config.model) << "  ·  "
              << config.protocol << "\n  " << printable(config.root.string()) << "\n";
    if (!config.name.empty()) {
        std::cerr << "  @" << config.name
                  << "  ·  /agents 查看终端  ·  @名字 提问  ·  /swarm 并行任务\n";
    }
    std::cerr << "  /help 查看命令  ·  Ctrl+D 退出\n\n";
}

void Terminal::draw() const {
    winsize ws{};
    ioctl(STDERR_FILENO, TIOCGWINSZ, &ws);
    int available = std::max(8, (ws.ws_col ? ws.ws_col : 80) - int(prefix_.size()) - 5);
    auto text = buffer_;
    std::replace(text.begin(), text.end(), '\n', ' ');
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
}

Input Terminal::next(std::string& prompt, Mailbox* mailbox) {
    RawInput raw;
    bool paste = false;
    draw();
    for (;;) {
        if (interrupted) {
            interrupted = 0;
            buffer_.clear();
            cursor_ = 0;
            position_ = history_.size();
            std::cerr << "\r\033[2K^C\n";
            draw();
        }
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        int ready = poll(&fd, 1, 300);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) system_error("terminal poll");
        if (!ready) {
            if (!paste && mailbox && mailbox->pending()) {
                std::cerr << "\r\033[2K";
                return Input::Mail;
            }
            continue;
        }
        char ch;
        if (::read(STDIN_FILENO, &ch, 1) != 1 || (ch == 4 && buffer_.empty())) {
            std::cerr << "\r\033[2K\n";
            return Input::Exit;
        }
        if (ch == 27) {
            auto seq = escape_sequence();
            if (seq == "[200~")
                paste = true;
            else if (seq == "[201~")
                paste = false;
            else if (seq == "[D")
                cursor_ = previous(buffer_, cursor_);
            else if (seq == "[C")
                cursor_ = following(buffer_, cursor_);
            else if (seq == "[H")
                cursor_ = 0;
            else if (seq == "[F")
                cursor_ = buffer_.size();
            else if (seq == "[3~")
                buffer_.erase(cursor_, following(buffer_, cursor_) - cursor_);
            else if (seq == "[A" || seq == "[B") {
                if (seq == "[A" && position_ > 0) --position_;
                if (seq == "[B" && position_ < history_.size()) ++position_;
                buffer_ = position_ == history_.size() ? "" : history_[position_];
                cursor_ = buffer_.size();
            }
        } else if ((ch == '\n' || ch == '\r') && !paste) {
            prompt = trim(buffer_);
            if (!prompt.empty() && (history_.empty() || history_.back() != prompt)) {
                if (history_.size() == 100) history_.erase(history_.begin());
                history_.push_back(prompt);
            }
            position_ = history_.size();
            cursor_ = 0;
            buffer_.clear();
            std::cerr << "\r\033[2K" << prefix_ << " › " << printable(prompt) << "\n";
            return Input::Line;
        } else if (ch == 127 || ch == 8) {
            auto p = previous(buffer_, cursor_);
            buffer_.erase(p, cursor_ - p);
            cursor_ = p;
        } else if (ch == 1)
            cursor_ = 0;
        else if (ch == 5)
            cursor_ = buffer_.size();
        else if (ch == 21) {
            buffer_.erase(0, cursor_);
            cursor_ = 0;
        } else if ((static_cast<unsigned char>(ch) >= 32 || (paste && ch == '\n')) &&
                   buffer_.size() < 128 * 1024) {
            buffer_.insert(cursor_++, 1, ch);
        }
        if (!paste && poll(&fd, 1, 0) == 0) draw();
    }
}
}
