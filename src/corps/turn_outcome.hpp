#pragma once
#include "core/types.hpp"
#include "tools/prompt_builder.hpp"
#include <cstdint>
#include <map>
#include <set>
#include <string>

namespace kilncode {

class TurnOutcomeTracker {
    struct BlockedEntry {
        std::string risk;
        std::string tool;
        std::string status;
        std::set<std::string> paths;
        bool is_test_runner = false;
        bool process_exit = false;
        uint64_t step_response = 0;
    };

    struct PendingWave {
        uint64_t response = 0;
        bool partial = false;
        size_t succeeded = 0;
    };

    std::map<std::string, BlockedEntry> blocked_;
    std::map<std::string, PendingWave> unverified_;

  public:
    void record(const std::string& name, const Json& args, const std::string& status,
                const std::string& id, const Json& details, bool is_plugin, uint64_t response,
                bool unit_active, bool swarm, WaveOutcome& outcome);

    Json finalize_risks(uint64_t final_response, bool unit_active, bool changes_empty);
};

} // namespace kilncode
