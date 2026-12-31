#pragma once

#include "core/common.hpp"
#include "core/telemetry.hpp"
#include "tui/markdown.hpp"
#include <chrono>
#include <deque>
#include <functional>
#include <optional>
#include <ostream>
#include <vector>

namespace kilncode {
// The editor and the viewport use the same budget in display cells.
struct TerminalSize {
    int cols, rows, width, height;
    bool framed;
    TerminalSize();
};

struct PendingPreviewItem {
    std::string text;
    bool steer = false;
    bool operator==(const PendingPreviewItem&) const = default;
};

struct ToolComposerState {
    std::string draft;
    bool has_draft = false;
    bool queue_paused = false;
    std::vector<PendingPreviewItem> pending;
    bool operator==(const ToolComposerState&) const = default;
};

int cells(std::string_view s);
size_t fit(std::string_view s, int columns);
std::string line(std::string_view s, int columns);
bool light_background();

// Codex-style PendingInputPreview: separates immediate Steer (Enter) vs queued FollowUp (Tab)
// with up to 3 wrapped lines per item ("  ↳ " prefix, "    …" overflow).
void append_pending_preview_rows(std::vector<std::string>& rows,
                                 const std::vector<PendingPreviewItem>& items, bool queue_paused,
                                 int cols, int max_rows);

// Only one foreground commander owns the TTY. Ordinary command output goes
// into a bounded, reflowable transcript. Control sequences use display().
class SessionScreen final : private std::streambuf {
    struct ErrBuf final : std::streambuf {
        SessionScreen* owner;
        explicit ErrBuf(SessionScreen* o) : owner(o) {}
        int_type overflow(int_type ch) override;
        std::streamsize xsputn(const char* data, std::streamsize count) override;
    };
    struct ProgressPanel {
        std::vector<std::string> rows;
        int row = 0, col = 0, band = 0, offset = 0;
    };
    const Json& meta_;
    std::ostream tty_;
    std::streambuf *out_ = nullptr, *err_ = nullptr;
    ErrBuf err_buf_{this};
    std::deque<MarkdownLine> history_;
    std::vector<MarkdownLine> wrapped_;
    std::vector<std::string> painted_;
    size_t bytes_ = 0, pending_ = 0, report_ = std::string::npos;
    int first_row_ = 0;
    std::string partial_, notice_, approval_line_;
    int total_ = 0, panel_top_ = 0;
    int columns_ = 0, height_ = 0, offset_ = 0, page_ = 0;
    bool color_, light_, overlay_ = false, dirty_ = false, editing_ = false;
    bool pulse_dirty_ = false, partial_from_err_ = false;
    MarkdownRenderer md_;
    using Clock = std::chrono::steady_clock;
    Clock::time_point next_{};
    int phase_ = 0;
    Clock::time_point turn_start_{}, next_beat_{};
    std::string action_, read_line_, read_names_, tool_preview_;
    std::optional<StepTiming> last_timing_;
    std::string reasoning_summary_;
    std::int64_t reasoning_tokens_ = 0;
    std::deque<std::string> saved_typeahead_;
    int read_count_ = 0, search_count_ = 0;
    int64_t read_ms_ = 0;
    std::vector<std::string> explore_seen_;
    ToolComposerState tool_composer_;
    std::deque<std::string> events_;
    bool details_ = false, approval_paste_ = false;
    int detail_top_ = 0, detail_max_ = 0;
    int dock_focus_ = -1;
    std::function<TelemetrySnapshot()> telemetry_;
    std::vector<std::string> detail_rows(int cols) const;
    ProgressPanel progress(const TerminalSize& size) const;
    struct sigaction tstp_{}, cont_{};

    int_type overflow(int_type ch) override;
    std::streamsize xsputn(const char* data, std::streamsize count) override;
    std::streamsize write_stream(const char* data, std::streamsize count, bool is_err);
    void push_history(MarkdownLine entry);
    void flush_partial_line();
    void refresh_impl(bool force, bool mark_editing_pulse);
    void wrap(int cols);
    std::vector<std::string> home(int rows, int cols) const;
    std::string style(int dark, int light, bool bold = false) const;
    void draw(const TerminalSize& size, const std::vector<std::string>& panel,
              int row, int col, int active, int band, bool placeholder, int offset,
              const std::string& title, bool body_only = false);

  public:
    SessionScreen(const Json& meta, bool interactive);
    ~SessionScreen() override;
    SessionScreen(const SessionScreen&) = delete;
    SessionScreen& operator=(const SessionScreen&) = delete;
    static SessionScreen* current();
    static std::ostream& display();
    void leave();
    enum class Setup { None, Service, Main, Worker, Limits, Confirm };
    Setup setup = Setup::None;
    void set_telemetry(std::function<TelemetrySnapshot()> telemetry) {
        telemetry_ = std::move(telemetry);
    }
    TelemetrySnapshot telemetry() const;
    void record_thinking(int64_t ms);
    void update_tool_preview(std::string_view chunk);
    void record_step_timing(const StepTiming& timing);
    void record_reasoning_summary(std::string_view delta, bool section_break = false);
    void record_reasoning_tokens(std::int64_t tokens);
    void update_pulse();
    void mark_pulse_dirty() { pulse_dirty_ = true; }
    bool pulse_dirty() const { return pulse_dirty_; }
    void clear_pulse_dirty() { pulse_dirty_ = false; }
    void append_assistant(std::string_view text);
    void finish_assistant();
    void retract_assistant();
    void set_tool_composer(ToolComposerState state);
    void discard_partial();
    void overlay(bool active);
    void open_approval_pane(const std::vector<std::string>& card_rows);
    bool in_overlay() const { return overlay_; }
    bool in_panel(int row) const { return row >= panel_top_; }
    bool read_approval(std::string& line);
    std::deque<std::string> typeahead;
    void wheel(int direction);
    void begin_turn();
    void end_turn();
    int64_t elapsed_ms() const;
    std::string phase() const;
    void start_tool(const std::string& name, const std::string& target);
    void finish_tool(const std::string& name, const std::string& target, const Json& result);
    void toggle_details();
    void restore_session_input() const;
    bool details_open() const { return details_; }
    void editing(bool value) { editing_ = value; }
    bool editing() const { return editing_; }
    bool changed() const { return dirty_; }
    void clear(const std::string& notice);
    void follow(std::string_view prompt);
    bool scroll(const std::string& key);
    void tick();
    void refresh(bool force = false);
    void show(const TerminalSize& size, const std::vector<std::string>& rows,
              int row, int col, int active, int band, bool placeholder, int offset,
              const std::string& title);

    // Unified live telemetry pulse, compact mode strip, and Multi-Agent Fleet Dock.
    static std::string format_tokens(int64_t count);
    static std::string format_elapsed(int64_t ms);
    std::string pulse_line(int cols, const TelemetrySnapshot& snap, bool streaming) const;
    std::string mode_strip(int cols, const TelemetrySnapshot& snap, bool running, bool draft) const;
    std::vector<std::string> dock_rows(int cols, int max_rows, const TelemetrySnapshot& snap) const;
    int dock_count() const;
    int dock_focus() const { return dock_focus_; }
    void set_dock_focus(int idx);
    void inspect_focused_unit();
};

// Signal handlers can only change atomic flags and write fixed sequences.
void suspend_screen();
void resume_screen();
} // namespace kilncode
