#pragma once
#include "core/types.hpp"

namespace kilncode {
inline std::string format_context(uint64_t tokens) {
    if (tokens && tokens % 1000000 == 0) return std::to_string(tokens / 1000000) + "M";
    if (tokens && tokens % 1000 == 0) return std::to_string(tokens / 1000) + "K";
    return std::to_string(tokens);
}

std::string format_compact_threshold(uint64_t limit, double ratio);
void render_welcome(const Json& meta);
void render_status(const Json& meta);

std::string unit_phase(const Json& row);
std::string unit_route(const Json& row);
void render_units(const Json& active);
void render_unit(const Json& unit);
void render_wave_totals(const Json& units);
void show_status(const Json& rows, bool json);

struct ApprovalConsoleHooks {
    std::function<bool()> interactive;
    std::function<void(const Json&)> show;
    std::function<void(const std::string&, const std::string&)> clear;
    std::function<bool(std::string&, std::string&)> poll_input;
};

ApprovalConsoleHooks terminal_approval_hooks(bool headless);
} // namespace kilncode
