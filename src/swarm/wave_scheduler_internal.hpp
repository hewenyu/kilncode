#pragma once
#include "harness/files.hpp"
#include "swarm/wave_scheduler.hpp"
#include <chrono>
#include <map>
#include <string>
#include <vector>

namespace kilncode {

constexpr size_t kMaxWorkerGroups = 64;
constexpr size_t kMaxWorkerOutBuf = 1024 * 1024;
constexpr size_t kMaxRowChanges = 200;
constexpr auto kWorkerOutStallTimeout = std::chrono::seconds(10);

void wipe_string(std::string& s);
void wipe_json_secrets(Json& value);
bool is_descendant(pid_t ancestor, pid_t target, const ProcInfo& first);
bool verified_group_target(pid_t worker_pid, pid_t group, uint64_t expected_start);

struct WaveJob {
    Unit unit;
    std::string brief;
    int steps = 0;
    pid_t pid = -1;
    Fd link;
    std::string pending, out_buf, stop_reason;
    Clock::time_point out_stall_since{};
    Json result;
    bool has_result = false;
    Clock::time_point deadline{};
    bool stopping = false;
    std::map<pid_t, uint64_t> groups;

    void kill_groups();
    void cancel(const std::string& reason);
    void check_timeout();
    bool flush_outbound() noexcept;
    bool enqueue_decision(const Json& data) noexcept;
};

struct WaveSpawnEnv {
    std::string exe;
    std::string state_env;
    std::vector<char*> envp;
    Json secrets_json;
    Json cleared_json;

    explicit WaveSpawnEnv(const Settings& cfg);
    ~WaveSpawnEnv();
    WaveSpawnEnv(const WaveSpawnEnv&) = delete;
    WaveSpawnEnv& operator=(const WaveSpawnEnv&) = delete;
};

void spawn_wave_job(WaveHost& host, WaveJob& job, const WaveSpawnEnv& env);

} // namespace kilncode
