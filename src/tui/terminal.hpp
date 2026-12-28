#pragma once
#include "core/common.hpp"
#include <memory>

namespace kilncode {
struct MenuItem {
    std::string value, label, description;
};
const std::vector<MenuItem>& slash_commands();
int pick_option(const std::string& title, const std::vector<MenuItem>& items, size_t current,
                const std::function<void()>& tick, bool mark_current = true,
                const std::vector<std::string>& previous = {}, bool tab_advances = false);
std::string read_field(const std::string& title, const std::function<void()>& tick,
                       bool masked = false, std::string initial = {}, bool* back = nullptr,
                       const std::vector<std::string>& previous = {});

enum class Input { Line, Mail, Exit, Pending };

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
    struct Frame;
    Input edit(Frame& frame, std::string& prompt, const std::function<bool()>& tick);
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
    std::function<std::string()> status_;
    std::function<bool()> needs_key_;

  public:
    // Scoped to one exchange. Release the TTY before tool approvals or dispatch.
    class Request {
        Terminal* owner_;
        std::unique_ptr<Frame> frame_;

      public:
        explicit Request(Terminal* owner);
        ~Request();
        void poll();
        void append(std::string_view text);
        void flush();
        void finish();
    };
    explicit Terminal(std::string name);
    void set_status(std::function<std::string()> status) { status_ = std::move(status); }
    void set_onboarding(std::function<bool()> needs_key) { needs_key_ = std::move(needs_key); }
    Input next(std::string& prompt, const std::function<bool()>& tick = {});
};
} // namespace kilncode
