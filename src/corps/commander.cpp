#include "corps/commander.hpp"
#include "swarm/swarm_board.hpp"
#include "tui/screen.hpp"
#include "tui/delivery.hpp"
#include <algorithm>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <pthread.h>
#include <semaphore>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>

namespace kilncode {
// Fork once, before taking any session locks or starting libcurl. The child owns
// the entire session (including a live HTTP transfer). Only the small waiter
// has to exit to give the shell its prompt back.
class Foreground {
    Fd link_;
    std::thread watch_;
    std::binary_semaphore synced_{0};
    struct sigaction interrupt_{}, user_{};

    static char receive(int fd) {
        char c;
        ssize_t n;
        do n = read(fd, &c, 1); while (n < 0 && errno == EINTR);
        return n == 1 ? c : 0;
    }
    static void send(int fd, char c) {
        while (write(fd, &c, 1) < 0 && errno == EINTR) {}
    }
    [[noreturn]] static void wait_for(pid_t child, int fd, const sigset_t& mask) {
        static volatile std::sig_atomic_t target;
        target = child;
        struct sigaction relay{};
        sigemptyset(&relay.sa_mask);
        sigaddset(&relay.sa_mask, SIGCHLD);
        relay.sa_handler = [](int sig) {
            int saved = errno;
            if (target > 0) kill(target, sig == SIGINT ? SIGUSR1 : sig);
            errno = saved;
        };
        for (auto sig : {SIGINT, SIGTERM, SIGHUP, SIGWINCH, SIGTSTP, SIGCONT})
            sigaction(sig, &relay, nullptr);
        // The shell waits on this PID. Let the editor restore the terminal
        // before reporting a stop, for both Ctrl+Z and a direct SIGTSTP.
        struct sigaction stopped{};
        sigfillset(&stopped.sa_mask);
        stopped.sa_handler = [](int) {
            // Darwin's siginfo.si_status can be zero for a tty stop. Inspect
            // the job status directly, without waiting or replaying SIGSTOP.
            int saved = errno, status;
            pid_t pid = target;
            if (pid > 0 && waitpid(pid, &status, WNOHANG | WUNTRACED) == pid) {
                if (!WIFSTOPPED(status))
                    _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
                if (WSTOPSIG(status) == SIGTSTP) kill(getpid(), SIGSTOP);
            }
            errno = saved;
        };
        sigaction(SIGCHLD, &stopped, nullptr);
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
        char request;
        while ((request = receive(fd)) == 'S') send(fd, 'S');
        target = 0;
        if (request) send(fd, 'A');
        if (request == 'B') _exit(0);
        int status;
        while (waitpid(child, &status, 0) < 0)
            if (errno != EINTR) _exit(1);
        _exit(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    }
    void release(char request) {
        send(link_.get(), request);
        watch_.join();
        link_ = Fd();
    }

  public:
    explicit Foreground(const Options& opt) {
        if (opt.headless || !opt.prompt.empty() || !isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
            return;
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return;
        Fd parent(pair[0]), child(pair[1]);
        if (fcntl(child.get(), F_SETFD, FD_CLOEXEC) < 0) return;
        // Block relayed signals until both handlers are installed. The
        // watchdog inherits this mask and never consumes UI signals.
        sigset_t blocked, mask;
        sigemptyset(&blocked);
        for (auto sig : {SIGINT, SIGUSR1, SIGTERM, SIGHUP, SIGWINCH, SIGCONT, SIGTSTP, SIGCHLD})
            sigaddset(&blocked, sig);
        if (pthread_sigmask(SIG_BLOCK, &blocked, &mask) != 0) return;
        pid_t pid = fork();
        if (pid < 0) {
            pthread_sigmask(SIG_SETMASK, &mask, nullptr);
            return; // Foreground execution still works.
        }
        if (pid > 0) {
            child = Fd();
            wait_for(pid, parent.get(), mask);
        }
        parent = Fd();
        link_ = std::move(child);
        // A process-group SIGINT reaches both processes. Only the waiter
        // relays it. A caught (not ignored) signal resets on tool exec.
        struct sigaction skip{};
        sigemptyset(&skip.sa_mask);
        skip.sa_handler = [](int) {};
        sigaction(SIGINT, &skip, &interrupt_);
        sigaction(SIGUSR1, &interrupt_, &user_);
        // Unexpected EOF means the visible CLI was killed. Never leave an
        // unrequested worker running tools after its owner has disappeared.
        watch_ = std::thread([this] {
            char reply;
            while ((reply = receive(link_.get())) == 'S') synced_.release();
            if (reply != 'A') _exit(1);
        });
        pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    }
    ~Foreground() {
        if (link_) release('Q');
    }
    pid_t pid() const { return link_ ? getppid() : getpid(); }
    // A signal already sent to the public PID may still be pending there
    // when the HTTP response arrives. Drain it before committing the result.
    void sync_signals() {
        if (!link_) return;
        send(link_.get(), 'S');
        synced_.acquire();
    }
    void detach(const std::string& id) {
        if (!link_) throw Error("未能创建后台进程");
        Fd sink(open("/dev/null", O_RDWR | O_CLOEXEC));
        if (!sink) system_error("open /dev/null");
        if (setsid() < 0) system_error("detach terminal");
        if (auto* screen = SessionScreen::current()) screen->leave();
        std::cerr << "  后台运行中 · kilncode status " << id
                  << " · 完成后运行 kilncode resume " << id << "\n" << std::flush;
        for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}) {
            while (dup2(sink.get(), fd) < 0)
                if (errno != EINTR) _exit(1);
        }
        release('B');
        sigaction(SIGINT, &interrupt_, nullptr);
        sigaction(SIGUSR1, &user_, nullptr);
    }
};

namespace {
// Only a rejection of the first request can exclude an interactive input.
// A later failure must preserve the goal of any already executed tools.
struct RejectedInput : AuthenticationError {
    using AuthenticationError::AuthenticationError;
};

// Keep individual calls in the protocol and journal. Only the validated work, hooks,
// approval and worker lifetime are shared, exactly as for one explicit units array.
std::vector<Result> dispatch_wave(ToolDispatcher& tools, const Json& calls, const Json& schemas,
                                  size_t limit) {
    const std::string hint = "Send a single spawn_unit with a units array of independent tasks "
                             "within the slot limit, separately from other tools.";
    const auto reject = [&](const std::string& reason) {
        return std::vector<Result>(calls.size(), {reason + ". " + hint, "error"});
    };
    for (const auto& call : calls) {
        const auto& task = call.at("arguments");
        if (call.at("name") != "spawn_unit" || !task.is_object() || task.contains("units"))
            return reject("Mixed or nested calls not started");
    }
    if (calls.size() > limit)
        return reject("max_concurrent_units exceeded, limit " + std::to_string(limit));
    Json units = Json::array();
    std::vector<std::string> ids;
    for (const auto& call : calls) {
        units.push_back(call.at("arguments"));
        ids.push_back(call.at("id"));
    }
    auto result = tools.dispatch({{"name", "spawn_unit"}, {"arguments", {{"units", units}}}},
                                 schemas, std::move(ids));
    auto wave = Json::parse(result.content, nullptr, false);
    if (!wave.contains("wave") || !wave.contains("reports") || !wave.contains("messages") ||
        wave.at("reports").size() != calls.size()) {
        if (result.status == "error" && !result.changed)
            result.content = hint + " " + result.content;
        return std::vector<Result>(calls.size(), result);
    }
    std::vector<Result> results;
    for (const auto& member : wave.at("reports")) {
        Json report = {{"wave", wave.at("wave")}, {"wave_size", calls.size()},
                       {"reports", Json::array({member})}, {"messages", Json::array()}};
        for (const auto& message : wave.at("messages"))
            if (message.contains("from") && message.at("from") == member.at("name"))
                report["messages"].push_back(message);
        if (wave.contains("messages_omitted"))
            report["messages_omitted"] = wave.at("messages_omitted");
        bool changed = !member.value("changes", Json::array()).empty() ||
                       member.value("changes_count", 0) > 0;
        results.push_back(
            {encode_wave_report(report), member.value("ok", false) ? "ok" : "error", changed});
    }
    return results;
}

std::string unit_file(const std::string& actor) {
    auto id = actor.substr(actor.find('/') + 1);
    std::replace(id.begin(), id.end(), '/', '-');
    return id + ".jsonl";
}

// Record the selection made at dispatch, even when a user switches models
// while workers run. An assignment alone is not proof that a worker started.
Json member_state(const Json& row, const std::string& status) {
    Json state = {{"status", status}};
    for (auto field : {"turn_id", "wave_index", "wave_size", "call_id", "actor", "name", "started",
                       "route_source", "profile", "provider", "model", "reasoning_level"})
        state[field] = row.at(field);
    return state;
}

void apply_unit_report(Json& row, const Json& result) {
    row["started"] = result.value("started", true);
    row["status"] = result.value("status", result.value("ok", false) ? "done" : "error");
    row["changes"] = result.value("changes", Json::array());
    row["summary"] = clip(result.value("summary", ""), 400);
}

// A snapshot can include reports that were still in active_units. Recover
// every wave of this task, keeping missing reports distinct from cancellation.
void restore_wave(Json& meta, const Json& events) {
    Json units = Json::array();
    std::map<std::string, size_t> index;
    for (size_t i = meta.value("turn_id", size_t{}); i < events.size(); ++i) {
        const auto& e = events[i];
        const auto& p = e.at("payload");
        if (e.at("type") == "subagent_spawn") {
            index[p.at("actor")] = units.size();
            units.push_back(p);
            units.back()["status"] = "missing";
        } else if (e.at("type") == "subagent_started" || e.at("type") == "subagent_result") {
            auto it = index.find(p.at("actor"));
            if (it == index.end()) continue;
            auto& row = units[it->second];
            if (e.at("type") == "subagent_started") row["started"] = true;
            else apply_unit_report(row, p);
        }
    }
    if (!units.empty()) meta["last_units"] = std::move(units);
}
} // namespace

// A snapshot is an index. A turn can start or finish durably before the next refresh.
void Corps::reconcile_turn(const Json& events) {
    auto& meta = meta_;
    bool restore_members = meta.value("unfinished", false);
    const auto indexed = meta.value("seq", size_t{});
    for (size_t i = 0; i < events.size(); ++i) {
        const auto& event = events[i];
        const auto& type = event.at("type");
        const auto& p = event.at("payload");
        // Inline replies can be ahead of the inbox cursor even in an up-to-date snapshot.
        if (type == "tool_result") remember_inline_reply(p);
        if (i < indexed) {
            if (type == "corps_msg_in" && p.value("delivered_inline", false))
                inline_replies_.erase({p.at("from"), p.at("in_reply_to")});
            continue;
        }
        if (clears_context(event)) {
            reset_conversation();
            restore_members = false;
        } else if (type == "user_input") {
            meta.update({{"turn_id", p.at("turn_id")},
                         {"task", clip(p.at("text").get<std::string>(), 800)},
                         {"label", p.value("label", "")}, {"swarm", p.value("swarm", false)},
                         {"summary", ""}, {"last_error", ""}, {"unfinished", true},
                         {"changes", Json::array()}, {"last_units", Json::array()}});
        } else if (type == "subagent_spawn" && p.contains("wave_index")) {
            meta["wave"] = p.at("wave_index");
            restore_members = true;
        } else if (type == "file_mutation" && p.contains("path") && p.at("path").is_string()) {
            if (!meta.contains("changes") || !meta.at("changes").is_array())
                meta["changes"] = Json::array();
            auto path = p.at("path").get<std::string>();
            bool exists = false;
            for (const auto& c : meta.at("changes"))
                if (c.is_string() && c.get<std::string>() == path) {
                    exists = true;
                    break;
                }
            if (!exists) meta["changes"].push_back(std::move(path));
        } else if (type == "subagent_result") {
            if (p.contains("changes") && p.at("changes").is_array()) {
                if (!meta.contains("changes") || !meta.at("changes").is_array())
                    meta["changes"] = Json::array();
                for (const auto& c : p.at("changes")) {
                    if (!c.is_string()) continue;
                    auto path = c.get<std::string>();
                    bool exists = false;
                    for (const auto& cur : meta.at("changes"))
                        if (cur.is_string() && cur.get<std::string>() == path) {
                            exists = true;
                            break;
                        }
                    if (!exists) meta["changes"].push_back(std::move(path));
                }
            }
            restore_members = true;
        } else if (type == "corps_halted") {
            meta.update({{"last_error", clip(p.value("reason", ""), 600)},
                         {"tool", ""},
                         {"status", "halted"}});
        } else if (type == "corps_msg_in" && p.contains("through")) {
            // Rejections and replies already embedded in a tool result need no
            // further projection. All other mail commits with its matching text.
            bool committed = p.contains("decision") || p.value("delivered_inline", false);
            if (!committed && i + 1 < events.size()) {
                const auto& next = events[i + 1];
                const auto& body = next.at("payload");
                if (p.contains("turn_id"))
                    committed = next.at("type") == "user_input" && body.at("turn_id") == p.at("turn_id");
                else
                    committed = next.at("type") == "context_note" && body.value("source", "") == "inbox" &&
                                (!body.contains("message_id") || body.at("message_id") == p.at("id"));
            }
            if (committed) commit_mail(p, p.value("turn_id", meta.value("turn_id", uint64_t{})));
        } else if (type == "context_note" && p.value("source", "") == "blackboard" &&
                   p.contains("through")) {
            meta["board_cursor"] =
                std::max(meta.value("board_cursor", uint64_t{}), p.at("through").get<uint64_t>());
        } else if (type == "corps_msg_out" && p.contains("in_reply_to") &&
                   meta.contains("reply_pending")) {
            auto& pending = meta.at("reply_pending");
            for (auto it = pending.begin(); it != pending.end(); ++it)
                if (it->at("id") == p.at("in_reply_to")) {
                    pending.erase(it);
                    break;
                }
            if (pending.empty()) meta.erase("reply_pending");
        } else if (type == "assistant_output") {
            // Older logs stored tool calls directly after their assistant event.
            bool followed_by_call = i + 1 < events.size() && events[i + 1].at("type") == "tool_call";
            if (!p.value("final", !followed_by_call && !p.value("text", "").empty())) continue;
            meta.update({{"summary", clip(p.value("text", ""), 2400)}, {"last_error", ""},
                         {"tool", ""}, {"unfinished", false}});
        } else if (type == "turn_error") {
            meta.update({{"last_error", clip(p.value("reason", ""), 600)},
                         {"tool", ""}, {"unfinished", false}});
        }
    }
    if (restore_members) restore_wave(meta, events);
}

Corps::Corps(Settings cfg, Options opt, Fd ownership, Unit unit, Foreground* foreground)
    : cfg_(std::move(cfg)), opt_(std::move(opt)), unit_(std::move(unit)),
      foreground_(foreground),
      role_(unit_.active() ? RoleKind::Executor : RoleKind::Commander),
      actor_(unit_.active() ? unit_.actor : opt_.id), ownership_(std::move(ownership)),
      files_(cfg_, actor_, opt_.session_id), plugins_(cfg_, unit_.channel),
      approvals_(cfg_, opt_.id, actor_, unit_.channel, terminal_approval_hooks(opt_.headless),
                 unit_.policy_dir.empty() ? cfg_.paths.run : unit_.policy_dir),
      gate_(cfg_, files_, plugins_, opt_.id, actor_, approvals_,
            unit_.policy_dir.empty() ? cfg_.paths.run : unit_.policy_dir),
      scheduler_(*this, files_, plugins_, approvals_), tools_(*this, files_, plugins_, scheduler_) {
    interactive_ = !unit_.active() && !opt_.headless && opt_.prompt.empty() && isatty(STDIN_FILENO);
    auto& p = cfg_.paths;
    auto path = unit_.active() ? p.sessions / (opt_.id + ".sub") / unit_file(actor_)
                               : p.sessions / (opt_.id + ".jsonl");
    if (opt_.resume) {
        meta_ = load_json(p.meta(opt_.id));
        if (meta_.empty()) meta_ = find_corps(p, opt_.id, true);
        if (meta_.empty() || meta_.value("session_id", "") != opt_.session_id)
            throw Error("session changed before resume: " + opt_.id);
        // Legacy sessions have no trusted key for old journal rows.
        if (opt_.session_id.empty()) files_.session_id = opt_.session_id = new_id();
    } else
        meta_ = Json::object();
    plugins_.reload();
    log_ = std::make_unique<Log>(cfg_, opt_.id, actor_, path, opt_.resume, role_);
    files_.pump = [this] { check(); };
    files_.mutation = [this](const Json& change) { record_change(change); };
    if (!unit_.active()) {
        resume_reply_dedup_ = opt_.resume;
        server_ = std::make_unique<Server>(p.socket(opt_.id));
        mail_cursor_ = meta_.value("mail_cursor", uint64_t{});
        if (opt_.resume) reconcile_turn(log_->events());
        wave_ = meta_.value("wave", uint64_t{});
        board_cursor_ = meta_.value("board_cursor", uint64_t{});
        mail_read_ = mail_cursor_;
        for (const auto& file : meta_.value("changes", Json::array()))
            changes_.insert(file.get<std::string>());
        meta_.update(
            {{"pid", foreground_ ? foreground_->pid() : getpid()},
             {"online", true},
             {"corps_id", opt_.id},
             {"session_id", opt_.session_id},
             {"root", p.root.string()},
             {"socket", p.socket(opt_.id).string()},
             {"permission_mode", cfg_.mode()},
             {"max_concurrent_units", cfg_.slots},
             {"headless", opt_.headless},
             {"active_units", Json::array()},
             {"pending_approvals", Json::array()},
             {"candidates",
              {{"commander", cfg_.choices("commander")}, {"executor", cfg_.choices("executor")}}}});
        if (!meta_.contains("last_units")) meta_["last_units"] = Json::array();
        if (!meta_.contains("territory")) meta_["territory"] = Json::array();
        if (!meta_.contains("label")) meta_["label"] = "";
    }
    log_->publish = [this](const Json& e) { emit(e); };
    if (opt_.resume) log_->repair();
    log_->append("session_meta", {{"kind", opt_.resume ? "resume" : "open"},
                                  {"schema", 1},
                                  {"session_id", opt_.session_id},
                                  {"root", p.root.string()},
                                  {"permission_mode", cfg_.mode()},
                                  {"role", unit_.active() ? "executor" : "commander"},
                                  {"label", meta_.value("label", "")},
                                  {"routing", cfg_.routing()}});
    refresh(false);
}

void Corps::hook_note(const std::string& text) {
    log_->append("context_note", {{"source", "tool_hook"}, {"text", text}});
}

void Corps::worker_event(const Json& event) {
    if (event.at("type") == "file_mutation")
        changes_.insert(event.at("payload").at("path").get<std::string>());
    emit(event);
}

void Corps::begin_wave() {
    ++wave_;
    meta_["active_units"] = Json::array();
}

void Corps::assign_unit(const Json& row, const ModelProfile& route) {
    log_->append("subagent_spawn", row, nullptr, &route);
    active_units().push_back(row);
}

void Corps::start_unit(Json& row, const ModelProfile& route) {
    row["started"] = true;
    auto start = member_state(row, "running");
    log_->append("subagent_started", start, nullptr, &route);
    if (auto* view = SessionScreen::current()) {
        row["status"] = "running";
        view->refresh(true);
    } else if (!opt_.headless) render_unit(start);
}

void Corps::complete_unit(Json& row, Json& report, const ModelProfile& route) {
    const char* status = !row.at("started").get<bool>() ? "not_started"
                         : report.value("interrupted", false) ? "interrupted"
                         : report.value("ok", false) ? "done" : "error";
    row["finished_ms"] = now_ms();
    report.update(member_state(row, status));
    log_->append("subagent_result", report, nullptr, &route);
    apply_unit_report(row, report);
    if (auto* view = SessionScreen::current()) view->refresh(true);
    else if (!opt_.headless) render_unit(row);
    refresh();
}

void Corps::finish_wave() {
    // Only the settled rows belong in scrollback. Updates stayed in the pinned panel.
    if (SessionScreen::current() && !active_units().empty()) {
        std::cerr << "蜂群 · 第 " << wave_ << " 波  ·  " << unit_route(active_units().front()) << "\n";
        for (const auto& row : active_units()) render_unit(row);
    }
    for (auto& row : active_units()) meta_["last_units"].push_back(std::move(row));
    meta_["active_units"] = Json::array();
    if (!opt_.headless) render_wave_totals(meta_.at("last_units"));
    refresh();
}

Json Corps::turn(std::string user, bool swarm, bool continuing, const Json* inbound) {
    if (!cfg_.configured()) throw Error("请先用 /provider 配置模型。");
    if (paused_) throw Error("paused; use /resume first");
    if (user.size() > 128 * 1024) throw Error("task exceeds 128 KiB");
    busy_ = true;
    outcome_ = WaveOutcome::Required;
    opt_.swarm = swarm;
    std::map<std::string, std::string> blocked;
    struct PendingWave {
        uint64_t response = 0;
        bool partial = false;
        size_t succeeded = 0;
    };
    std::map<std::string, PendingWave> unverified;
    uint64_t response = 0;
    TurnDelivery delivery;
    auto track = [&](const std::string& name, const Json& args, const std::string& status,
                     const std::string& id, const Json& details) {
        if (interactive_) delivery.record(name, args, status, details);
        auto path = args.is_object() && args.contains("path") ? dump(args.at("path")) : "";
        // Only a retry of the same plugin action or shell command resolves its failure.
        // Don't expose arbitrary arguments in the report; point to the failing call in the log.
        bool plugin = plugins_.find(name) != nullptr;
        std::string key;
        if (name == "shell") {
            auto cmd = args.is_object() && args.contains("command") && args.at("command").is_string()
                           ? trim(args.at("command").get<std::string>())
                           : dump(args);
            key = "shell " + one_line(cmd, 80) + " [" + sha256(cmd).substr(0, 12) + "]";
        } else {
            key = name + " " + (plugin ? dump(args) : path);
        }
        if (status == "ok")
            blocked.erase(key);
        else if (plugin || status == "denied" || name == "edit_file" || name == "shell")
            blocked[key] = plugin ? name + " (" + id + "): " + status
                           : name == "shell" ? "shell (" + id + "): " + status + " [" +
                                                   sha256(args.is_object() && args.contains("command") &&
                                                                  args.at("command").is_string()
                                                              ? trim(args.at("command").get<std::string>())
                                                              : dump(args))
                                                       .substr(0, 12) +
                                                   "]"
                                             : key;
        if (!opt_.swarm || outcome_ == WaveOutcome::Succeeded) return;
        if (name == "spawn_unit") {
            auto report = Json::parse(details.value("content", ""), nullptr, false);
            if (!report.is_object() || !report.contains("wave") || !report.contains("reports"))
                return; // Validation or transport errors supply no results to verify.
            const auto& members = report.at("reports");
            auto& pending = unverified[report.at("wave").get<std::string>()];
            pending.response = response;
            // A successful sibling cannot satisfy /swarm for a partially failed or missing wave.
            if (status == "ok") {
                if (++pending.succeeded == report.value("wave_size", size_t{1}))
                    outcome_ = WaveOutcome::Succeeded;
            } else if (status == "unknown") {
                outcome_ = WaveOutcome::Incomplete;
            } else if (status == "error" && !members.empty()) {
                if (outcome_ != WaveOutcome::Incomplete) outcome_ = WaveOutcome::Failed;
            } else {
                return;
            }
            pending.partial |= std::any_of(members.begin(), members.end(),
                                           [](const Json& row) { return row.value("ok", false); });
        } else if (!unverified.empty() && status == "ok" &&
                   ((name == "read_file" && details.value("read_file", false)) ||
                    (name == "shell" && details.value("check_output", false)))) {
            auto wave = unverified.find(args.value("verify_wave", ""));
            // Older clients verified a single partial wave by inspecting a file.
            if (!args.contains("verify_wave") && name == "read_file" && unverified.size() == 1 &&
                unverified.begin()->second.partial)
                wave = unverified.begin();
            // A check issued alongside dispatch cannot have considered its result.
            if (wave != unverified.end() && wave->second.response != response) {
                unverified.erase(wave);
                if (unverified.empty()) outcome_ = WaveOutcome::Verified;
            }
        }
    };
    struct Done {
        bool& value;
        ~Done() {
            value = false;
            if (auto* view = SessionScreen::current()) view->end_turn();
        }
    } done{busy_};
    user = cfg_.clean(trim(user));
    if (!continuing) {
        if (user.empty()) throw Error("empty task");
        changes_.clear();
        turn_id_ = unit_.active() ? unit_.turn_id : log_->seq() + 1;
        meta_.update({{"task", clip(user, 800)},
                      {"summary", ""},
                      {"last_error", ""},
                      {"turn_id", turn_id_},
                      {"last_units", Json::array()},
                      {"unfinished", true},
                      {"swarm", swarm}});
        if (meta_.value("label", "").empty()) meta_["label"] = short_label(user);
        log_->append("user_input", {{"text", user},
                                    {"turn_id", turn_id_},
                                    {"label", meta_.at("label")},
                                    {"swarm", swarm}});
        if (inbound) {
            commit_mail(*inbound, turn_id_);
            inbox_.pop_front();
        }
        turn_started_ = true;
    } else {
        meta_["unfinished"] = true;
        turn_started_ = true;
        turn_id_ = meta_.value("turn_id", log_->seq());
        // Reconstruct completed work from the log, even across compaction or a stale snapshot.
        std::map<std::string, const Json*> args;
        for (const auto& e : log_->events()) {
            if (e.at("seq") < turn_id_) continue;
            const auto& p = e.at("payload");
            if (e.at("type") == "assistant_output") response = e.at("seq");
            if (e.at("type") == "tool_call") args[p.at("call_id")] = &p.at("arguments");
            if (e.at("type") == "tool_result" && args.contains(p.at("call_id").get<std::string>()))
                track(p.at("name"), *args.at(p.at("call_id")), p.at("status"), p.at("call_id"), p);
        }
    }
    if (auto* view = SessionScreen::current()) view->begin_turn();
    files_.turn_id = turn_id_;
    transition(CorpsState::Thinking);
    if (auto* view = SessionScreen::current(); view && opt_.swarm) view->refresh(true);
    if (!unit_.active())
        while (!inbox_.empty()) {
            check();
            receive(false);
        }
    for (int step = 0; step < opt_.steps; ++step) {
        check();
        sync_board();
        auto note = tools_.hooks("pre_turn", {{"task", meta_.value("task", "")}, {"step", step + 1}});
        if (!note.empty()) log_->append("context_note", {{"source", "pre_turn"}, {"text", note}});
        // Every call in this response must match the definitions sent in this step.
        const auto schemas = tools_.schemas();
        log_->setup(tools_.instructions(), schemas);
        if (log_->compact(false, true) && !unit_.active())
            std::cerr << "  上下文已压缩，原始记录保留。\n";
        meta_["tool"] = "";
        transition(CorpsState::Thinking);
        // A live model switch is for the next inference. Keep this response on its actual route.
        auto used = cfg_.active(role_);
        auto body = log_->request();
        const bool live = interactive_ && !opt_.swarm && isatty(STDOUT_FILENO);
        Terminal::Request waiting(live ? &*terminal_ : nullptr, [this](TaskAction action) {
            if (action == TaskAction::Exit) {
                stop_ = true;
                return;
            }
            if (!foreground_) throw Error("没有可分离的终端");
            meta_["headless"] = true;
            meta_["pid"] = getpid();
            try {
                refresh();
                foreground_->detach(opt_.id);
            } catch (...) {
                meta_["headless"] = false;
                meta_["pid"] = foreground_->pid();
                refresh();
                throw;
            }
            interactive_ = false;
            opt_.headless = true; // Keep RPC approvals and shutdown available.
        });
        int attempt = 1;
        bool output = false;
        auto delta = [&](std::string_view part) {
            if (live) {
                waiting.append(part);
                output = true;
            }
            if (!unit_.active())
                emit({{"type", "text_delta"}, {"actor", actor_}, {"turn_id", turn_id_},
                      {"attempt", attempt}, {"text", std::string(part)}});
        };
        auto before_commit = [&] {
            if (!live) return;
            // Paint the final packet before the signal handshake without
            // reading keys that belong to the next idle prompt.
            if (auto* screen = SessionScreen::current()) screen->refresh(true);
            if (foreground_) foreground_->sync_signals();
            // No more keyboard reads here. Enter after the last response
            // packet belongs to the next prompt, not the busy editor.
            check();
        };
        auto retry = [&](const Json& data) {
            before_commit();
            waiting.flush();
            log_->append("upstream_retry", data, nullptr, &used);
            ++attempt;
            if (output) std::cerr << "\n  本次输出未完成，以上草稿已作废。";
            output = false;
            if (!unit_.active())
                std::cerr << "\n  " << used.name << " · " << data.at("attempt") << "/"
                          << cfg_.attempts << "  " << one_line(data.value("reason", "")) << "\n";
        };
        auto pump = [&] {
            waiting.poll();
            check();
        };
        Json reply;
        try {
            reply = exchange_model(cfg_, used, body, pump, delta, retry);
        } catch (const AuthenticationError& e) {
            if (interactive_ && !step && !continuing && !inbound) throw RejectedInput(e.what());
            throw;
        }
        before_commit();
        waiting.finish();
        auto msg = reply.value("text", "");
        auto& calls = reply.at("calls");
        const bool swarm_ok =
            !opt_.swarm || outcome_ == WaveOutcome::Succeeded || outcome_ == WaveOutcome::Verified;
        const bool swarm_rejected = calls.empty() && !swarm_ok;
        log_->append("assistant_output",
                     {{"text", msg},
                      {"usage", reply.at("usage")},
                      {"final", calls.empty() && !swarm_rejected}},
                     reply.value("provider_opaque", Json(nullptr)), &used);
        response = log_->seq();
        if (interactive_) {
            cache_profile_ = used.name;
            cache_rate_.clear();
            // Use the journal's normalized totals. Messages counts cache reads
            // separately, while Responses includes them in input_tokens.
            const auto& usage = log_->events().back().at("token_usage");
            const auto total = usage.at("input").get<int64_t>();
            const auto hits = usage.at("cached").get<int64_t>();
            const auto& raw = reply.at("usage");
            if (total > 0 && hits <= total && raw.contains("input_tokens") &&
                raw.contains("cache_read_input_tokens") && raw["cache_read_input_tokens"] >= 0)
                cache_rate_ = std::to_string((hits * 100 + total / 2) / total) + "%";
        }
        if (calls.empty()) {
            if (swarm_rejected)
                throw Error(outcome_ == WaveOutcome::Incomplete ? "incomplete wave; verify missing reports"
                                             : "swarm did not complete a successful wave");
            // A pipe cannot retract failed attempts or intermediate tool progress.
            if (!live && !unit_.active() && !opt_.headless)
                std::cout << printable(msg) << "\n" << std::flush;
            meta_["summary"] = clip(msg, 2400);
            meta_["last_error"] = "";
            meta_["tool"] = "";
            if (log_->compact(false) && !unit_.active())
                std::cerr << "  上下文已压缩，原始记录保留。\n";
            reply_pending(msg);
            meta_["unfinished"] = false;
            transition(CorpsState::Idle);
            if (interactive_) std::cerr << delivery.render(cfg_, changes_, cache_rate_);
            Json risks = Json::array();
            for (auto& [key, risk] : blocked) risks.push_back(risk);
            return {{"actor", actor_},     {"ok", blocked.empty()}, {"summary", clip(msg, 4000)},
                    {"changes", changes_}, {"risks", risks},         {"turn_id", turn_id_},
                    {"session", actor_}};
        }
        const auto spawns = std::count_if(calls.begin(), calls.end(), [](const Json& call) {
            return call.at("name") == "spawn_unit";
        });
        const bool batch = !unit_.active() && spawns > 1;
        for (size_t i = 0; i < calls.size(); ++i) {
            const auto& call = calls.at(i);
            Json row = {{"call_id", call.at("id")}, {"name", call.at("name")},
                        {"arguments", call.at("arguments")}};
            if (batch && call.at("name") == "spawn_unit") row["wave_member"] = i + 1;
            log_->append("tool_call", std::move(row), nullptr, &used);
        }
        for (size_t i = 0; i < calls.size();) {
            check();
            const auto& call = calls.at(i);
            auto name = batch ? "spawn_unit" : call.value("name", "");
            const auto& args = call.at("arguments");
            meta_["tool"] = name;
            if (unit_.active())
                meta_["tool_path"] = args.contains("path") && args.at("path").is_string()
                                         ? args.at("path").get<std::string>() : "";
            transition(CorpsState::ToolRunning);
            auto* view = SessionScreen::current();
            std::string target;
            if (!unit_.active()) {
                for (auto field : {"path", "command", "to", "corps_id"})
                    if (!batch && args.contains(field) && args.at(field).is_string()) {
                        target = cfg_.clean(args.at(field).get<std::string>());
                        break;
                    }
                if (view) view->start_tool(name, target);
                else std::cerr << "  → " << printable(name)
                               << (target.empty() ? "" : " " + one_line(dump(target))) << "\n";
            }
            auto start = Clock::now();
            std::vector<Result> results;
            if (batch)
                results = dispatch_wave(tools_, calls, schemas, cfg_.slots);
            else
                results.push_back(tools_.dispatch(call, schemas));
            auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
            for (auto& result : results) {
                const auto& item = calls.at(i++);
                result.content = clip(cfg_.clean(result.content));
                result.details.update({{"call_id", item.at("id")},
                                       {"name", item.at("name")},
                                       {"status", result.status},
                                       {"content", result.content},
                                       {"duration_ms", elapsed},
                                       {"changed", result.changed}});
                log_->append("tool_result", result.details, nullptr, &used);
                remember_inline_reply(result.details);
                track(item.at("name"), item.at("arguments"), result.status, item.at("id"),
                      result.details);
                if (view) {
                    view->finish_tool(item.at("name"), target, result.details);
                    continue;
                }
                if (result.status == "ok" || unit_.active()) continue;
                if (batch && i > 1 && result.content == results.front().content) continue;
                // The terminal already rendered each member and the totals. Keep machine
                // reports in the journal and provider reply, but still show validation errors.
                if (!opt_.headless && name == "spawn_unit" &&
                    Json::parse(result.content, nullptr, false).contains("reports"))
                    continue;
                std::cerr << "    " << result.status << "  "
                          << printable(clip(result.content, 600)) << "\n";
            }
            // Commit every result of the completed wave before delivering cancellation.
            check();
        }
        if (!unit_.active()) {
            gather_mail();
            while (!inbox_.empty()) {
                check();
                receive(false);
            }
        }
    }
    throw Error("max_turns reached; check the recorded results before continuing");
}

void Corps::halt(const std::string& reason) {
    close_pending(actor_);
    approvals_.clear_console();
    meta_["last_error"] = reason;
    meta_["tool"] = "";
    if (!unit_.active()) {
        log_->append("corps_halted", {{"reason", reason}, {"attempts", cfg_.attempts}});
        transition(CorpsState::Halted);
        std::cerr << "\n\033[1;31m  HALTED  " << actor_ << "  " << printable(reason) << "\033[0m\n"
                  << "  kilncode resume " << actor_ << "\n";
    }
}

int Corps::run() {
    if (unit_.active()) {
        Json result;
        try {
            result = turn(unit_.task);
        } catch (const std::exception& e) {
            auto reason = cfg_.clean(e.what());
            try {
                log_->append("unit_error", {{"reason", reason}});
            } catch (...) {
            }
            result = {{"actor", actor_},
                      {"ok", false},
                      {"summary", reason},
                      {"changes", changes_},
                      {"risks", Json::array({reason})},
                      {"upstream_failed", dynamic_cast<const Halted*>(&e) != nullptr}};
        }
        auto route = cfg_.active(RoleKind::Executor);
        result["name"] = unit_.name;
        result["profile"] = route.name;
        result["reasoning_level"] = route.level();
        try {
            log_->append("subagent_result", result);
        } catch (...) {
            return 1;
        }
        // The report carries task success. Exit status signals delivery failure.
        return 0;
    }
    SessionScreen screen(meta_, interactive_);
    if (interactive_) {
        terminal_.emplace(opt_.id);
        terminal_->set_mentions(cfg_.paths.root, [this] {
            std::vector<std::string> peers;
            for (const auto& row : discover(cfg_.paths, true, /*reap=*/false))
                if (row.value("online", false) && row.at("corps_id") != opt_.id)
                    peers.push_back(row.at("corps_id").get<std::string>());
            return peers;
        });
        terminal_->set_route([this] { return dump(cfg_.routing()) + cfg_.mode(); });
        terminal_->set_status([this] {
            if (!cfg_.configured()) return std::string("/ 帮助  │  ? 快捷键");
            const auto& m = cfg_.profiles.at(cfg_.commander);
            auto used = std::min<uint64_t>(log_->tokens(), m.context_limit);
            auto percent = 100 * (m.context_limit - used) / m.context_limit;
            auto folder = cfg_.paths.root.filename().string();
            return printable(m.model) + (cfg_.commander_effort.empty() ? "" : " · " + cfg_.commander_effort) +
                   "  │  " + printable(folder.empty() ? "/" : folder) + "  │  上下文剩余 " +
                   std::to_string(percent) + "%  │  缓存 " +
                   (cache_profile_ == m.name && !cache_rate_.empty() ? cache_rate_ : "--") +
                   "  │  ? 快捷键";
        });
        terminal_->set_onboarding([this] {
            return !cfg_.configured() || !cfg_.missing_key(cfg_.profiles.at(cfg_.commander)).empty();
        });
        if (!SessionScreen::current()) render_welcome(meta_);
    } else {
        std::cerr << "  @" << opt_.id << "  " << cfg_.mode();
        if (cfg_.permission == PermissionMode::Full)
            std::cerr << " · 自动运行命令与写入文件，无系统沙箱";
        std::cerr << "\n";
    }
    bool first = true;
    bool retry = opt_.resume && meta_.value("unfinished", false);
    int code = 0;
    for (;;) {
        // A detached interactive session serves the current turn only.
        if (terminating || stop_ || (terminal_ && !interactive_)) break;
        turn_started_ = false;
        try {
            interrupted = 0;
            std::string input;
            bool swarm = false, continuing = false;
            if (first) {
                first = false;
                input = opt_.prompt;
                swarm = opt_.swarm;
                if (retry && input.empty()) {
                    continuing = true;
                    swarm = meta_.value("swarm", false);
                }
                if (opt_.resume) {
                    if (!continuing) {
                        reply_pending(retry || !meta_.value("last_error", "").empty()
                                          ? "原协作任务已中断。" : meta_.value("summary", ""));
                        if (!meta_.contains("reply_pending")) resume_reply_dedup_ = false;
                    } else if (!meta_.contains("reply_pending")) {
                        resume_reply_dedup_ = false;
                    }
                    sync_board();
                    gather_mail();
                }
            }
            if (input.empty() && !continuing) {
                pulse();
                if (terminal_ && (paused_ || !inbox_.empty())) terminal_->pause_queue();
                if (cfg_.configured() && !paused_ && !inbox_.empty()) {
                    receive(true);
                    if (!interactive_ && !opt_.headless && inbox_.empty()) break;
                    continue;
                }
                if (opt_.headless) {
                    if (interrupted || terminating) break;
                    poll(nullptr, 0, 40);
                    continue;
                }
                if (!interactive_) break;
                if (!cfg_.configured() || !cfg_.missing_key(cfg_.active(role_)).empty())
                    terminal_->pause_queue();
                if (!terminal_->take_queued(input)) {
                    auto state = terminal_->next(input, [this] {
                        pulse();
                        return terminating || stop_ || (cfg_.configured() && !paused_ && !inbox_.empty());
                    });
                    if (state == Input::Exit) break;
                    if (state == Input::Mail || input.empty()) continue;
                    if (input == "/quit" || input == "/exit" || input == "quit" ||
                        input == "exit" || input == "quit()" || input == "exit()")
                        break;
                    if (input == "/swarm" || (input.starts_with("/swarm") &&
                                              std::isspace(static_cast<unsigned char>(input[6])))) {
                        auto goal = trim(input.substr(6));
                        if (goal.empty()) {
                            std::cerr << "kilncode: swarm requires a goal\n";
                            continue;
                        }
                        input = goal;
                        swarm = true;
                    } else {
                        try {
                            if (command(input)) continue;
                        } catch (const std::exception& e) {
                            std::cerr << "kilncode: " << printable(cfg_.clean(e.what())) << "\n";
                            continue;
                        }
                    }
                }
                if (!cfg_.configured()) {
                    std::cerr << "  尚未发送 · 按 Enter 配置提供商，↑ 找回输入\n";
                    continue;
                }
                // A local setup failure must not consume context or create a resumable turn.
                auto missing = cfg_.missing_key(cfg_.profiles.at(cfg_.commander));
                if (!missing.empty()) {
                    std::cerr << "  尚未发送 · 未设置 " << one_line(missing)
                              << "\n  /provider 配置密钥或切换提供商 · ↑ 找回输入\n";
                    continue;
                }
            }
            auto result = turn(input, swarm, continuing);
            if (!result.at("ok").get<bool>()) {
                if (terminal_) terminal_->pause_queue();
                if (!interactive_) code = 1;
            }
            if (!interactive_ && !opt_.headless) break;
            if (interactive_) std::cerr << "\n";
        } catch (const Halted& e) {
            screen.leave();
            halt(cfg_.clean(e.what()));
            code = 3;
            break;
        } catch (const std::exception& e) {
            if (terminal_) terminal_->pause_queue();
            auto message = cfg_.clean(e.what());
            bool cancelled = interrupted || terminating;
            if (interactive_ && cancelled && !terminating && message == "interrupted")
                std::cerr << (stop_ ? "  任务已中止\n" : "  已中止 · 可以继续编辑下一条消息\n");
            else
                std::cerr << "kilncode: " << printable(message) << "\n";
            const bool rejected = dynamic_cast<const RejectedInput*>(&e);
            if (rejected)
                std::cerr << "  访问被拒绝 · /provider 更新密钥或更换提供商。"
                             "用 Ctrl+R 找回任务后再发送。\n";
            if (turn_started_) {
                close_pending(actor_);
                meta_["last_error"] = clip(message, 600);
                meta_["tool"] = "";
                meta_["unfinished"] = false;
                try {
                    log_->repair();
                    reply_pending("未完成。" + message);
                    refresh(false);
                    Json failure = {{"reason", message}, {"cancelled", cancelled}};
                    if (rejected) failure["input_rejected"] = true;
                    log_->append("turn_error", std::move(failure));
                } catch (...) {
                }
                transition(CorpsState::Idle);
            } else {
                close_pending(actor_);
                if (interactive_ || opt_.headless) poll(nullptr, 0, 200);
            }
            if (!interactive_ && !opt_.headless) {
                code = cancelled ? 130 : 1;
                break;
            }
        }
    }
    finish();
    screen.leave();
    if (interactive_ && !terminating && !code)
        std::cerr << "  已退出 · 继续会话请运行\n  kilncode resume " << opt_.id << "\n";
    return code;
}

int start(Settings cfg, Options options) {
    Foreground foreground(options);
    cfg.paths.init();
    auto guard = lock_file(cfg.paths.home / "workspaces" / ".names.lock", LOCK_EX);
    if (options.id.empty()) options.id = next_id(cfg.paths);
    check_id(options.id);
    if (!options.resume) {
        options.session_id = new_id();
        for (auto& row : discover(cfg.paths)) {
            if (row.at("corps_id") == options.id)
                throw Error("corps ID already assigned; use kilncode resume " + options.id);
        }
        for (const auto& row : discover_swarms(cfg.paths, true, false)) {
            if (row.value("name", "") == options.id || row.value("session_id", "") == options.id)
                throw Error("corps ID already assigned to a swarm board: " + options.id);
        }
    }
    Fd ownership;
    for (int attempt = 0; attempt < 5; ++attempt) {
        ownership = lock_file(cfg.paths.run / (options.id + ".lock"), LOCK_EX | LOCK_NB);
        if (ownership) break;
        poll(nullptr, 0, 15);
    }
    if (!ownership) throw Error("corps already online: " + options.id);
    Corps leader(std::move(cfg), std::move(options), std::move(ownership), {}, &foreground);
    guard = Fd();
    return leader.run();
}
}
