#pragma once
#include "core/telemetry.hpp"
#include "corps/tool_batch.hpp"
#include "event/log.hpp"
#include "ipc/uds.hpp"
#include "plugin/registry.hpp"
#include "security/security.hpp"
#include "swarm/wave_scheduler.hpp"
#include "tools/dispatcher.hpp"
#include "tui/delivery.hpp"
#include "tui/terminal.hpp"
#include "tui/app_ui.hpp"
#include <deque>
#include <memory>
#include <optional>

namespace kilncode {
struct MailItem {
    Json row;
    uint64_t through = 0;
};

class Foreground;

class Corps : public WaveHost, public ToolHost {
    Settings cfg_;
    Options opt_;
    Unit unit_;
    Foreground* foreground_;
    RoleKind role_ = RoleKind::Commander;
    std::string actor_;
    Fd ownership_;
    std::unique_ptr<Server> server_;
    std::unique_ptr<Log> log_;
    Harness files_;
    Registry plugins_;
    ApprovalBroker approvals_;
    PermissionGate gate_;
    WaveScheduler scheduler_;
    ToolDispatcher tools_;
    std::optional<Terminal> terminal_;
    std::string cache_profile_, cache_rate_;
    Json meta_;
    std::set<std::string> changes_;
    TurnDelivery delivery_;
    std::deque<MailItem> inbox_;
    std::deque<std::string> rpc_steers_;
    std::set<std::pair<std::string, std::string>> inline_replies_;
    uint64_t board_cursor_ = 0, mail_cursor_ = 0, mail_read_ = 0;
    uint64_t turn_id_ = 0, wave_ = 0;
    bool paused_ = false, busy_ = false, watching_ = false, stop_ = false;
    bool interactive_ = false, turn_started_ = false, resume_reply_dedup_ = false;
    bool auto_locked_ = false, halted_turn_ = false;
    WaveOutcome outcome_ = WaveOutcome::Required;
    Clock::time_point next_check_{};
    std::string last_mail_error_;
    CorpsState state_ = CorpsState::Idle;
    LiveTelemetry telemetry_;

    TelemetrySnapshot telemetry_snapshot() const;
    void on_stream_progress(const StreamProgress& p, const ModelProfile& used);
    std::string toggle_permission_mode();

    void shell_output(std::string_view chunk) override;
    bool has_pending_steer() const;
    bool consume_steering(bool before_tools, bool stream_preempt = false);
    void skip_remaining_calls_for_steering(
        const Json& calls, size_t from_index, const ModelProfile& used,
        const std::function<void(const std::string&, const Json&, const std::string&,
                                 const std::string&, const Json&)>& track);
    bool is_parallel_read_only_call(const Json& call, const Json& schemas) const;
    Result invoke_parallel_read_only(const std::string& name, const Json& args,
                                     Harness::ReadCommit& read_commit);
    ParallelToolExecResult run_parallel_read_only(const std::string& name, const Json& args);
    void execute_tool_calls(const Json& calls, const Json& schemas, const ModelProfile& used,
                            bool batch, const ToolTrackFn& track,
                            ReadPrefetchMap* prefetch = nullptr);
    void record_step_metrics(Json& out_payload, int64_t attempt_wall_start_ms);
    void render_interrupted_delivery(const std::string& status_label) const;

    void transition(CorpsState state);
    void emit(const Json& event);
    Json control(const Json& req);
    Json switch_route(const Json& req, bool announce = true);
    void record_change(const Json& change);
    void reconcile_turn(const Json& events);
    void reset_conversation();
    void remember_inline_reply(const Json& result);
    void commit_mail(const Json& row, uint64_t turn);
    void gather_mail();
    void sync_board();
    void receive(bool idle);
    Json send(const std::string& to, const std::string& text, const std::string& priority,
              const std::string& kind, const std::string& parent = {},
              const std::string& target_session = {});
    void reply_pending(std::optional<std::string> answer = std::nullopt);
    bool decide(const std::string& id, const std::string& decision, const std::string& note);
    Json turn(std::string user, bool swarm = false, bool continuing = false,
              const Json* inbound = nullptr);
    void pick_route(const std::string& command, const std::string& target_role = {});
    bool command(const std::string& line);
    void halt(const std::string& reason);
    void finish();

  public:
    Corps(Settings cfg, Options options, Fd ownership, Unit unit = {}, Foreground* foreground = nullptr);
    int run();

    // Shared observations are immutable. Only the commander commits session transitions.
    const Settings& settings() const override { return cfg_; }
    const Options& options() const override { return opt_; }
    const LiveTelemetry& telemetry() const { return telemetry_; }
    const std::string& host_id() const override { return opt_.id; }
    const std::string& session_id() const override { return opt_.session_id; }
    const Unit& unit() const override { return unit_; }
    bool is_unit() const override { return unit_.active(); }
    bool is_headless() const override { return opt_.headless; }
    const std::string& actor() const override { return actor_; }
    const Log& log() const override { return *log_; }
    uint64_t turn_id() const override { return turn_id_; }
    uint64_t wave() const override { return wave_; }
    WaveOutcome outcome() const override { return outcome_; }
    bool cancelled() const override { return interrupted || terminating || paused_ || stop_; }
    bool paused() const override { return paused_; }
    fs::path wave_parent_dir() const override { return cfg_.paths.run; }
    fs::path policy_dir() const override { return cfg_.paths.run; }

    Result send_tool(const Json& args) override;
    void hook_note(const std::string& text) override;
    void worker_event(const Json& event) override;
    Json& active_units() override { return meta_.at("active_units"); }
    void begin_wave() override;
    void assign_unit(const Json& row, const ModelProfile& route) override;
    void start_unit(Json& row, const ModelProfile& route) override;
    void complete_unit(Json& row, Json& report, const ModelProfile& route) override;
    void finish_wave() override;
    void refresh(bool notify = true) override;
    void pulse(const std::function<void()>& before_snapshot = {}) override;
    void check() override;
    void post_board(const std::string& text, const std::string& type = "notice") override;
    Json authorize(const std::string& name, const Json& args) override;
    void close_pending(const std::string& actor) override;
    void render_progress() override;
};

const std::vector<MenuItem>& slash_commands();
int start(Settings cfg, Options options);
int run_wave_worker(int fd);
} // namespace kilncode
