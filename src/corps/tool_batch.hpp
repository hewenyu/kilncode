#pragma once
#include "core/types.hpp"
#include "harness/files.hpp"
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace kilncode {
class ToolDispatcher;

using ToolTrackFn = std::function<void(const std::string&, const Json&, const std::string&,
                                       const std::string&, const Json&)>;

constexpr size_t kMaxParallelReadCalls = 8;

bool is_parallel_read_only_tool(std::string_view name);
std::string finalize_tool_content(const Settings& cfg, std::string content);
std::vector<Result> dispatch_wave(ToolDispatcher& tools, const Json& calls, const Json& schemas,
                                  size_t limit);
} // namespace kilncode
