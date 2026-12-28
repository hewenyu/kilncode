#pragma once
#include "core/common.hpp"

namespace kilncode {
struct MenuItem {
    std::string value, label, description;
};
const std::vector<MenuItem>& slash_commands();
int pick_option(const std::string& title, const std::vector<MenuItem>& items, size_t current,
                const std::function<void()>& tick, bool mark_current = true);
std::string read_field(const std::string& title, const std::function<void()>& tick);

enum class Input { Line, Mail, Exit };

class Terminal {
    struct Draft {
        std::string text;
        std::vector<std::string> blocks;
        size_t bytes() const;
        void erase(size_t pos, size_t count);
        size_t paste(size_t pos, const std::string& value);
        std::string expand(bool labels, size_t end = std::string::npos) const;
    };
    std::string prefix_;
    Draft input_, draft_;
    std::vector<Draft> history_;
    size_t cursor_ = 0, draft_cursor_ = 0, position_ = 0;
    std::function<std::string()> status_;

  public:
    explicit Terminal(std::string name);
    void set_status(std::function<std::string()> status) { status_ = std::move(status); }
    Input next(std::string& prompt, const std::function<bool()>& tick = {});
};
} // namespace kilncode
