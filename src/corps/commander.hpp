#pragma once
#include "corps/uds.hpp"
#include "event/log.hpp"
#include "plugin/registry.hpp"
#include "security/security.hpp"
#include "swarm/wave_scheduler.hpp"
#include "tools/dispatcher.hpp"
#include "tui/app_ui.hpp"
#include <deque>
#include <memory>

namespace kilncode {
struct MailItem {
    Json row;
    uint64_t through = 0;
    bool delivered_inline = false;
};

class Corps {
    friend class ToolDispatcher;
    friend class WaveScheduler;

    Settings cfg_;
    Options opt_;
    Unit unit_;
    RoleKind role_ = RoleKind::Commander;
    std::string actor_;
    Fd ownership_;
    std::unique_ptr<Server> server_;
    std::unique_ptr<Log> log_;
    Harness files_;
    Registry plugins_;
    ApprovalBroker approvals_;
    PermissionGate gate_;
    ToolDispatcher tools_;
    WaveScheduler scheduler_;
    Json meta_;
    std::set<std::string> changes_;
    std::deque<MailItem> inbox_;
    uint64_t board_cursor_ = 0, mail_cursor_ = 0, mail_read_ = 0;
    uint64_t turn_id_ = 0, wave_ = 0, unit_mail_ = 0;
    bool paused_ = false, busy_ = false, watching_ = false, swarmed_ = false, stop_ = false;
    bool interactive_ = false, incomplete_wave_ = false, failed_wave_ = false,
         verified_wave_ = false, turn_started_ = false, resume_reply_dedup_ = false;
    Clock::time_point next_check_{};
    std::string last_mail_error_;
    CorpsState state_ = CorpsState::Idle;

    void refresh(bool notify = true);
    void transition(CorpsState state);
    void emit(const Json& event);
    void pulse();
    void check();
    Json control(const Json& req);
    Json switch_route(const Json& req);
    void record_change(const Json& change);
    void gather_mail();
    void sync_board();
    void receive(bool idle);
    Json send(const std::string& to, const std::string& text, const std::string& priority,
              const std::string& kind, const std::string& parent = {});
    void reply_pending(const std::string& answer);
    void post_board(const std::string& text, const std::string& type = "notice");
    Json authorize(const std::string& name, const Json& args);
    bool decide(const std::string& id, const std::string& decision, const std::string& note);
    void close_pending(const std::string& actor);
    Json turn(std::string user, bool swarm = false, bool continuing = false);
    bool command(const std::string& line);
    void halt(const std::string& reason);
    void finish();

  public:
    Corps(Settings cfg, Options options, Fd ownership, Unit unit = {});
    int run();
};

int start(Settings cfg, Options options);
int run_wave_worker(int fd);
int web(Settings cfg, Options options, const fs::path& binary);
} // namespace kilncode
