#pragma once
#include "core/common.hpp"
#include "core/telemetry.hpp"
#include <deque>
#include <memory>
#include <optional>

namespace kilncode {
struct MenuItem {
    std::string value, label, description;
};
int pick_option(const std::string& title, const std::vector<MenuItem>& items, size_t current,
                const std::function<void()>& tick, bool mark_current = true,
                const std::vector<std::string>& previous = {}, bool tab_advances = false,
                size_t highlight = std::string::npos, std::string* filter = nullptr);
std::string read_field(const std::string& title, const std::function<void()>& tick,
                       bool masked = false, std::string initial = {}, bool* back = nullptr,
                       const std::vector<std::string>& previous = {}, bool* submitted = nullptr);

enum class Input { Line, Mail, Exit, Pending, Background, QuitTask };
enum class TaskAction { Background, Exit };
enum class QueueKind { Steer, FollowUp };

class Terminal {
    struct Draft {
        std::string text;
        std::vector<std::string> blocks;
        size_t bytes() const;
        void erase(size_t pos, size_t count);
        void insert(size_t pos, const Draft& source);
        size_t paste(size_t pos, const std::string& value);
        std::string expand(bool labels) const;
    };
    struct QueuedItem {
        Draft draft;
        QueueKind kind = QueueKind::FollowUp;
    };
    struct Frame;
    Input edit(Frame& frame, std::string& prompt, const std::function<bool()>& tick);
    bool details_key(const std::string& key, bool pasting);
    void pump_tool_typeahead();
    bool apply_typeahead_edit(Draft& cand, size_t& cursor, const std::string& tok) const;
    void sync_tool_composer();
    bool details_paste_ = false, typeahead_paste_ = false;
    uint64_t typeahead_gen_ = 0;
    struct {
        uint64_t gen = 0;
        size_t ta = 0, ta_front = 0, ta_back = 0, in = 0, cur = 0, q = 0;
        bool paused = false, valid = false;
    } composer_sig_;
    // A bracketed paste may span the final packet of a response.
    struct {
        bool pasting = false, overflow = false, paste_cr = false;
        size_t paste_room = 0;
        std::string paste;
    } paste_state_;
    std::string prefix_;
    Draft input_, draft_, cut_;
    std::vector<Draft> history_;
    size_t cursor_ = 0, draft_cursor_ = 0, position_ = 0;
    fs::path root_;
    std::function<std::vector<std::string>()> peers_;
    std::function<std::string()> route_;
    std::deque<QueuedItem> queued_;
    std::string queue_route_;
    bool queue_paused_ = false;
    Draft displaced_;
    size_t displaced_cursor_ = 0;
    void remember(Draft&& draft, const std::string& prompt);
    std::function<std::string()> status_;
    std::function<bool()> needs_key_;
    std::function<TelemetrySnapshot()> telemetry_;
    std::function<std::string()> mode_toggle_;
    std::vector<MenuItem> commands_;

  public:
    // Scoped to one exchange. Release the TTY before tool approvals or dispatch.
    class Request {
        Terminal* owner_;
        std::unique_ptr<Frame> frame_;
        std::function<void(TaskAction)> action_;

      public:
        Request(Terminal* owner, std::function<void(TaskAction)> action);
        ~Request();
        void poll();
        void append(std::string_view text);
        void flush();
        void retract();
        void finish();
    };
    explicit Terminal(std::string name);
    void set_mentions(fs::path root, std::function<std::vector<std::string>()> peers) {
        root_ = std::move(root);
        peers_ = std::move(peers);
    }
    void set_route(std::function<std::string()> route) { route_ = std::move(route); }
    bool has_queued() const { return !queued_.empty(); }
    bool has_pending_steer() const;
    void pause_queue() { queue_paused_ = has_queued(); }
    std::optional<std::string> take_queued(bool steer_only = false, bool echo_prompt = true);
    bool take_queued(std::string& prompt, bool steer_only = false, bool echo_prompt = true);
    bool drain_tool_typeahead();
    void set_status(std::function<std::string()> status) { status_ = std::move(status); }
    void set_onboarding(std::function<bool()> needs_key) { needs_key_ = std::move(needs_key); }
    void set_telemetry(std::function<TelemetrySnapshot()> telemetry) {
        telemetry_ = std::move(telemetry);
    }
    void set_mode_toggle(std::function<std::string()> toggle) { mode_toggle_ = std::move(toggle); }
    void set_commands(std::vector<MenuItem> commands) { commands_ = std::move(commands); }
    void clear_screen(const std::string& notice);
    void refresh_screen();
    Input next(std::string& prompt, const std::function<bool()>& tick = {});
};
} // namespace kilncode
