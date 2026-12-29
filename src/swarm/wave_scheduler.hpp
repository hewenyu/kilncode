#pragma once
#include "core/types.hpp"

namespace kilncode {
class Corps;
class Registry;
class Harness;
class ApprovalBroker;
class WaveScheduler {
    Corps& corps_;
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
    WaveScheduler(Corps& corps, const Harness& files, const Registry& plugins,
                  ApprovalBroker& approvals)
        : corps_(corps), files_(files), plugins_(plugins), approvals_(approvals) {}
    Result spawn(const Json& args, const std::vector<std::string>& call_ids);
};
} // namespace kilncode
