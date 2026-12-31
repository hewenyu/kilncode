#pragma once
#include "core/types.hpp"
#include "harness/harness.hpp"
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kilncode {
class ToolDispatcher;

using ToolTrackFn = std::function<void(const std::string&, const Json&, const std::string&,
                                       const std::string&, const Json&)>;

constexpr size_t kMaxParallelReadCalls = 8;

struct ParallelToolExecResult {
    Result result;
    Harness::ReadCommit read_commit;
    int64_t duration_ms = 0;
    bool cancelled = false;
    std::string cancel_reason;
};

class ReadPrefetchMap {
    struct Entry {
        std::string name;
        Json arguments;
        std::future<ParallelToolExecResult> future;
    };

    mutable std::mutex mu_;
    std::unordered_map<std::string, Entry> entries_;

  public:
    static constexpr size_t kMaxEntries = kMaxParallelReadCalls;

    ReadPrefetchMap() = default;
    ReadPrefetchMap(const ReadPrefetchMap&) = delete;
    ReadPrefetchMap& operator=(const ReadPrefetchMap&) = delete;
    ~ReadPrefetchMap() { drain_and_clear(); }

    bool try_emplace(std::string call_id, std::string name, Json arguments,
                     std::function<ParallelToolExecResult()> task);
    std::optional<std::future<ParallelToolExecResult>>
    take(const std::string& call_id, const std::string& name, const Json& arguments);
    void drain_and_clear();
};

bool is_parallel_read_only_tool(std::string_view name);
std::string finalize_tool_content(const Settings& cfg, std::string content);
std::vector<Result> dispatch_wave(ToolDispatcher& tools, const Json& calls, const Json& schemas,
                                  size_t limit);
} // namespace kilncode
