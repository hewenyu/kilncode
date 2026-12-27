#pragma once
#include "corps/uds.hpp"
#include "event/log.hpp"
#include "plugin/registry.hpp"
#include <deque>
#include <memory>

namespace kilncode {
class Corps {
    Settings cfg_;
    Options opt_;
    Unit unit_;
    Fd ownership_;
    std::unique_ptr<Server> server_;
    std::unique_ptr<Log> log_;
    Harness files_;
    Registry plugins_;
    Json meta_, pending_ = Json::object(), decisions_ = Json::object();
    std::string console_approval_, child_input_;
    std::set<std::string> changes_, blocked_;
    std::deque<Json> inbox_;
    uint64_t board_cursor_ = 0, mail_cursor_ = 0, mail_read_ = 0;
    uint64_t turn_id_ = 0, wave_ = 0, unit_mail_ = 0;
    bool paused_ = false, busy_ = false, watching_ = false, swarmed_ = false, stop_ = false;
    bool interactive_ = false;
    std::string actor_;
    Clock::time_point next_check_{};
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
    std::string hooks(const std::string& point, Json data);
    bool whitelisted(const std::string& name, const Json& args);
    Json authorize(const std::string& name, const Json& args);
    Json approve(const Json& request);
    bool decide(const std::string& id, const std::string& decision, const std::string& note);
    void poll_approvals();
    void close_pending(const std::string& actor);
    Json schemas() const;
    std::string instructions() const;
    Result invoke(const std::string& name, const Json& args);
    Result tool(const Json& call);
    Result spawn(const Json& args);
    Json turn(std::string user, bool swarm = false, bool continuing = false);
    bool command(const std::string& line);
    void halt(const std::string& reason);
    void finish();

  public:
    Corps(Settings cfg, Options options, Fd ownership, Unit unit = {});
    int run();
};

int start(Settings cfg, Options options);
int web(Settings cfg, Options options, const fs::path& binary);
void render_status(const Json& meta, bool welcome = false);
void render_approval(const Json& req);
void render_units(const Json& active);
void show_status(const Json& rows, bool json);
}
