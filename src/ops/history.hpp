#pragma once
#include "core/types.hpp"
#include <functional>

namespace kilncode {
int history(const Settings& cfg, const Options& opt, const std::function<bool()>& confirm_clean = {});
} // namespace kilncode
