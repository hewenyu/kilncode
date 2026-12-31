#pragma once

#include "tui/screen.hpp"
#include "tui/terminal.hpp"
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <termios.h>
#include <vector>

namespace kilncode {
namespace tui_detail {

extern volatile std::sig_atomic_t g_resumed;
extern volatile std::sig_atomic_t g_resized;
extern volatile std::sig_atomic_t g_raw_active;

class RawInput {
    termios saved_{};
    struct sigaction prev_tstp_{};
    struct sigaction prev_cont_{};
    struct sigaction prev_winch_{};

  public:
    void apply_raw() const;
    void install_tstp() const;
    RawInput();
    ~RawInput();
};

size_t previous(const std::string& s, size_t pos);
size_t following(std::string_view s, size_t pos);
size_t word_prev(const std::string& s, size_t pos);
size_t word_next(const std::string& s, size_t pos);
std::string footer(std::string text, int cols, const std::string& action);

// Repaint only the rows belonging to this prompt. Leave transcript scrollback
// and the approval screen alone. Coordinates are display cells, not bytes.
struct Panel {
    std::string title = "输入";
    int above = -1, previous_cols = 0, previous_rows = 0;
    bool color = !std::getenv("NO_COLOR"), light = light_background();
    std::vector<std::string> previous;

    std::string erase(TerminalSize size) const;
    void clear();
    ~Panel();
    void show(const std::vector<std::string>& rows, TerminalSize size, int row, int col,
              int active = -1, int band = 0, bool placeholder = false, int offset = 0);
};

std::string lower(std::string text);
size_t visible_start(const std::string& text, size_t begin, size_t caret, int room, int& col);
std::string menu_text(const std::string& text, int cols);

using Items = std::vector<MenuItem>;
struct Menu {
    static constexpr int max_rows = 7;
    const Items& items;
    std::vector<size_t> matches;
    size_t selected = 0;

    explicit Menu(const Items& choices);
    void filter(const std::string& query, bool slash = false);
    void move(bool down);
    int rows(std::vector<std::string>& out, int budget, int cols,
             size_t current = std::string::npos) const;
};

std::string read_device_key();
bool has_typeahead(SessionScreen* view);
std::string read_key();
bool mouse_report(std::string_view key, Menu* picker = nullptr);
bool redraw(RawInput& raw);
bool device_readable(int wait);
bool readable(int wait);
bool tick_due(bool pasting, std::chrono::steady_clock::time_point& next);
bool text_key(const std::string& key);
bool paste_text(const std::string& key);
bool paste_packet(const std::string& key, bool& pasting);
size_t line_start(const std::string& s, size_t pos);
size_t line_end(const std::string& s, size_t pos);

constexpr int mail_ready = -3;
int inline_prompt(RawInput& raw, const std::string& title, const Items& items, size_t current,
                  const std::function<bool()>& tick, bool mark_current, std::string& query,
                  bool masked = false, bool can_back = false,
                  const std::vector<std::string>& completed = {}, bool tab_advances = false,
                  size_t highlight = std::string::npos);

constexpr char paste_mark = '\1';
constexpr size_t input_limit = 128 * 1024;
std::string paste_label(const std::string& block);
bool login_argument(std::string_view text);
bool local_input(std::string_view value);

// Both drawing and vertical navigation use this cell-to-byte map. A folded
// paste stays one editable atom even if its label spans several columns.
struct Wrapped {
    struct Row {
        std::string text;
        std::vector<size_t> positions;
    };
    std::vector<Row> rows{1};
    int row = 0, col = 0;

    Wrapped(std::string_view text, const std::vector<std::string>& blocks, size_t cursor, int room);
    size_t position(int target) const;
};

// Build a bounded list of names only, once per @ token. Never read file
// contents or follow links from the workspace into other directories.
struct Mentions {
    Items items;
    Menu menu{items};
    size_t start = std::string::npos, end = 0;
    std::string query;
    int scope = 0;
    bool visible = false;

    void collect(const fs::path& root, const std::function<std::vector<std::string>()>& peers);
    void filter();
    void update(const std::string& text, size_t cursor, const fs::path& root,
                const std::function<std::vector<std::string>()>& peers);
    int draw(std::vector<std::string>& rows, int available, int cols) const;
};

} // namespace tui_detail

struct Terminal::Frame {
    tui_detail::RawInput raw;
    tui_detail::Panel panel;
    using Clock = std::chrono::steady_clock;
    Clock::time_point started = Clock::now(), repaint{}, stream_repaint{}, pulse_repaint{};
    bool running = false, streaming = false;
    std::string partial, route, notice;
    tui_detail::Mentions mentions;
    std::optional<tui_detail::Menu> tasks;
    bool menu_paste = false;

    void open_tasks(bool unsent);
    std::string progress(int cols, bool draft) const;
};

} // namespace kilncode
