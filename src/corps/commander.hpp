#pragma once
#include "corps/uds.hpp"
#include "event/log.hpp"
#include "plugin/registry.hpp"
#include "security/security.hpp"
#include "swarm/wave_scheduler.hpp"
#include "tools/dispatcher.hpp"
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

enum class WaveOutcome { Required, Failed, Incomplete, Verified, Succeeded };

class Foreground;

class Corps : public WaveHost {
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
    std::deque<MailItem> inbox_;
    std::set<std::pair<std::string, std::string>> inline_replies_;
    uint64_t board_cursor_ = 0, mail_cursor_ = 0, mail_read_ = 0;
    uint64_t turn_id_ = 0, wave_ = 0;
    bool paused_ = false, busy_ = false, watching_ = false, stop_ = false;
    bool interactive_ = false, turn_started_ = false, resume_reply_dedup_ = false;
    WaveOutcome outcome_ = WaveOutcome::Required;
    Clock::time_point next_check_{};
    std::string last_mail_error_;
    CorpsState state_ = CorpsState::Idle;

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
    const Options& options() const { return opt_; }
    const std::string& host_id() const override { return opt_.id; }
    const std::string& session_id() const override { return opt_.session_id; }
    const Unit& unit() const { return unit_; }
    bool is_unit() const override { return unit_.active(); }
    bool is_headless() const override { return opt_.headless; }
    const std::string& actor() const override { return actor_; }
    const Log& log() const { return *log_; }
    uint64_t turn_id() const override { return turn_id_; }
    uint64_t wave() const override { return wave_; }
    WaveOutcome outcome() const { return outcome_; }
    bool cancelled() const override { return interrupted || terminating || paused_ || stop_; }
    bool interactive() const { return interactive_; }
    bool paused() const override { return paused_; }
    fs::path wave_parent_dir() const override { return cfg_.paths.run; }
    fs::path policy_dir() const override { return cfg_.paths.run; }

    Result send_tool(const Json& args);
    void hook_note(const std::string& text);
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
    void post_board(const std::string& text, const std::string& type = "notice");
    Json authorize(const std::string& name, const Json& args);
    void close_pending(const std::string& actor) override;
};

int start(Settings cfg, Options options);
int run_wave_worker(int fd);
int web(Settings cfg, Options options, const fs::path& binary);
int web_overview(Settings cfg, Options options);
} // namespace kilncode
