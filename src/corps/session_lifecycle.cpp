#include "corps/session_lifecycle.hpp"
#include "swarm/swarm_board.hpp"
#include "tui/screen.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/wait.h>

namespace kilncode {

char Foreground::receive(int fd) {
    char c;
    ssize_t n;
    do n = read(fd, &c, 1); while (n < 0 && errno == EINTR);
    return n == 1 ? c : 0;
}

void Foreground::send(int fd, char c) {
    while (write(fd, &c, 1) < 0 && errno == EINTR) {}
}

[[noreturn]] void Foreground::wait_for(pid_t child, int fd, const sigset_t& mask) {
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

void Foreground::release(char request) {
    send(link_.get(), request);
    watch_.join();
    link_ = Fd();
}

Foreground::Foreground(const Options& opt) {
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

Foreground::~Foreground() {
    if (link_) release('Q');
}

pid_t Foreground::pid() const { return link_ ? getppid() : getpid(); }

void Foreground::sync_signals() {
    if (!link_) return;
    send(link_.get(), 'S');
    synced_.acquire();
}

void Foreground::detach(const std::string& id) {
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

void apply_unit_report(Json& row, const Json& result) {
    row["started"] = result.value("started", true);
    row["status"] = result.value("status", result.value("ok", false) ? "done" : "error");
    row["changes"] = result.value("changes", Json::array());
    row["summary"] = clip(result.value("summary", ""), 400);
}

namespace {

std::string unit_file(const std::string& actor) {
    auto id = actor.substr(actor.find('/') + 1);
    std::replace(id.begin(), id.end(), '/', '-');
    return id + ".jsonl";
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
    auto_locked_ = (cfg_.permission == PermissionMode::Auto);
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

} // namespace kilncode
