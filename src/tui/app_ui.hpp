#pragma once
#include "core/types.hpp"

namespace kilncode {
void render_status(const Json& meta, bool welcome = false);
void render_approval(const Json& req);
void render_units(const Json& active);
void show_status(const Json& rows, bool json);

struct ApprovalConsoleHooks {
    std::function<bool()> interactive;
    std::function<void(const Json&)> show;
    std::function<void(const std::string&, const std::string&)> clear;
    std::function<bool(std::string&, std::string&)> poll_input;
};

ApprovalConsoleHooks terminal_approval_hooks(bool headless);
void leave_approval_screen();
} // namespace kilncode
