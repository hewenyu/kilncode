#pragma once
#include "core/types.hpp"

namespace kilncode {
class Corps;
class WaveScheduler {
    Corps& corps_;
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
    explicit WaveScheduler(Corps& corps) : corps_(corps) {}
    Result spawn(const Json& args, const std::string& call_id);
};
} // namespace kilncode
