#pragma once
#include "core/types.hpp"

namespace kilncode {
class Registry;
class Harness;
class ApprovalBroker;

struct ProcInfo {
    pid_t ppid = 0;
    pid_t pgid = 0;
    uint64_t start_us = 0;
    bool zombie = false;
};

bool read_proc_info(pid_t pid, ProcInfo& out);

struct WaveHost {
    virtual ~WaveHost() = default;
    virtual const Settings& settings() const = 0;
    virtual const std::string& host_id() const = 0;
    virtual const std::string& session_id() const = 0;
    virtual const std::string& actor() const = 0;
    virtual bool is_unit() const = 0;
    virtual bool is_headless() const = 0;
    virtual uint64_t turn_id() const = 0;
    virtual uint64_t wave() const = 0;
    virtual bool cancelled() const = 0;
    virtual bool paused() const = 0;
    virtual fs::path wave_parent_dir() const = 0;
    virtual fs::path policy_dir() const = 0;
    virtual Json& active_units() = 0;
    virtual void begin_wave() = 0;
    virtual void assign_unit(const Json& row, const ModelProfile& route) = 0;
    virtual void start_unit(Json& row, const ModelProfile& route) = 0;
    virtual void complete_unit(Json& row, Json& report, const ModelProfile& route) = 0;
    virtual void finish_wave() = 0;
    virtual void refresh(bool notify = true) = 0;
    virtual void pulse(const std::function<void()>& before_snapshot = {}) = 0;
    virtual void check() = 0;
    virtual void worker_event(const Json& event) = 0;
    virtual void close_pending(const std::string& actor) = 0;
    virtual void render_progress() {}
};

class WaveScheduler {
    WaveHost& host_;
    const Harness& files_;
    const Registry& plugins_;
    ApprovalBroker& approvals_;
    struct Job;
    struct WaveContext;

    bool validate_wave_units(const Json& args, WaveContext& ctx, Result& early_result);
    void spawn_wave_jobs(WaveContext& ctx);
    void consume_job_frames(Job& job, Json& row, std::set<std::string>& seen_approvals,
                            bool cleanup = false);
    void drive_wave_loop(WaveContext& ctx);
    void cleanup_wave_dir(const WaveContext& ctx);
    void cleanup_aborted_wave(WaveContext& ctx);
    Result finalize_wave_report(WaveContext& ctx);

  public:
    WaveScheduler(WaveHost& host, const Harness& files, const Registry& plugins,
                  ApprovalBroker& approvals)
        : host_(host), files_(files), plugins_(plugins), approvals_(approvals) {}
    Result spawn(const Json& args, const std::vector<std::string>& call_ids);
};
} // namespace kilncode
