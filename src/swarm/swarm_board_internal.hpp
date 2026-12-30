#pragma once
#include "corps/uds.hpp"
#include "event/log.hpp"
#include "harness/harness.hpp"
#include "plugin/registry.hpp"
#include "security/security.hpp"
#include "swarm/swarm_board.hpp"
#include "swarm/wave_scheduler.hpp"
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace kilncode {

constexpr int kDefaultApprovalTimeoutSec = 60;
constexpr size_t kMaxStoredReports = 200;
constexpr size_t kMaxStoredChanges = 500;
constexpr size_t kMaxBoardRowChanges = 200;

struct PreparedResume {
    std::string sid;
    Fd lock;
    Json meta;
    Settings cfg;
};

uint64_t meta_start_us(const Json& obj);
bool matches_board_process(pid_t pid, uint64_t expected_start_us);
const ModelProfile& log_profile_or_empty(const Settings& cfg, const ModelProfile& empty,
                                         ModelProfile& scratch);
Json board_routing(const Settings& cfg, const std::string& mode);
void restore_saved_executor(Settings& cfg, const Json& saved, const std::string& cli_executor,
                            const std::string& cli_executor_effort);
Json compact_report(const Json& report, const Settings& cfg);
std::set<uint64_t> reconcile_board_workers(Json& meta, Log& log, const Settings& cfg,
                                           const ModelProfile& used);
std::unique_ptr<Settings> make_scrubber(const Paths& base_paths, const std::string& root);
PreparedResume prepare_resume(const Paths& base_paths, const std::string& id_or_name,
                              const std::string& cli_permission, const std::string& cli_executor,
                              const std::string& cli_executor_effort, int slots,
                              std::set<std::string>& seen);
Json apply_resume(PreparedResume& plan, const std::string& task);

Paths discovered_board_paths(const Paths& base, const Json& row);
Paths require_board_workspace(const Paths& base_paths, const Json& found);
void signal_shutdown_if_online(const Paths& base_paths, const Json& row);
Json stop_and_close_one(const Paths& base_paths, const Json& initial_row);

class SwarmBoardRunner final : public WaveHost {
    Settings cfg_;
    std::string session_id_, name_;
    Fd lock_;
    int approval_timeout_sec_;
    Json meta_;
    std::set<std::string> changes_;
    std::set<std::string> overflow_changes_;
    size_t changes_count_ = 0;
    std::unique_ptr<Log> log_;
    std::unique_ptr<Server> server_;
    Harness files_;
    Registry plugins_;
    ApprovalBroker approvals_;
    WaveScheduler scheduler_;
    uint64_t turn_id_ = 0;
    uint64_t wave_ = 0;
    Clock::time_point next_reap_{};
    bool watching_ = false;
    bool stop_ = false;
    bool close_on_exit_ = false;
    bool wave_started_ = false;
    std::string pending_controller_, pending_lease_hash_, pending_task_, pending_label_;

    void emit(const Json& event);
    void record_change(const std::string& path);
    Json control(const Json& req);

  public:
    SwarmBoardRunner(Settings cfg, Json meta, Fd lock, int approval_timeout_sec);

    const Settings& settings() const override { return cfg_; }
    const std::string& host_id() const override { return session_id_; }
    const std::string& session_id() const override { return session_id_; }
    const std::string& actor() const override { return session_id_; }
    bool is_unit() const override { return false; }
    bool is_headless() const override { return true; }
    uint64_t turn_id() const override { return turn_id_; }
    uint64_t wave() const override { return wave_; }
    bool cancelled() const override { return interrupted || terminating || stop_; }
    bool paused() const override { return false; }
    fs::path wave_parent_dir() const override { return cfg_.paths.swarms; }
    fs::path policy_dir() const override { return cfg_.paths.swarms; }
    Json& active_units() override { return meta_.at("active_units"); }
    bool closed_by_stop() const { return close_on_exit_; }
    const Json& meta() const { return meta_; }

    void begin_wave() override;
    void assign_unit(const Json& row, const ModelProfile& route) override;
    void start_unit(Json& row, const ModelProfile& route) override;
    void complete_unit(Json& row, Json& report, const ModelProfile& route) override;
    void finish_wave() override;
    void refresh(bool notify = true) override;
    void pulse(const std::function<void()>& before_snapshot = {}) override;
    void check() override;
    void worker_event(const Json& event) override;
    void close_pending(const std::string& actor) override;

    Result execute_wave(const Json& units, bool keep_open, std::string controller,
                        std::string lease_hash, std::string task, std::string label);
};

} // namespace kilncode
