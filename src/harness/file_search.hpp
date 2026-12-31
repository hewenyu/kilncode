#pragma once
#include "core/common.hpp"
#include <string>

namespace kilncode {

struct SearchRequest {
    std::string pattern{};        // regex or substring content search (optional if glob provided)
    std::string glob{};           // filename/path glob filter (e.g. "*.cpp", "src/**/*.py")
    std::string path = ".";       // relative subdir inside workspace
    bool case_insensitive = false;
    int max_results = 100;        // clamped 1..500
};

} // namespace kilncode
