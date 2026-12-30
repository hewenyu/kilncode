#include "assets.hpp"
#include "corps/commander.hpp"
#include "swarm/swarm_board.hpp"
#include <algorithm>
#include <atomic>
#include <deque>
#include <fcntl.h>
#include <httplib.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>

extern char** environ;
namespace kilncode {
namespace {
constexpr int kMaxSseStreams = 16;

void reply(httplib::Response& res, Json data, int status = 200) {
    res.status = status;
    res.set_content(dump(data), "application/json; charset=utf-8");
}

bool constant_time_eq(std::string_view a, std::string_view b) {
    if (a.size() != b.size() || a.empty()) return false;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

struct Spawned {
    pid_t pid = -1;
    fs::path err_log;
};

Spawned resume_process(const fs::path& binary, const std::string& id, const fs::path& home,
                       const fs::path& run_dir) {
    // -C changed cwd after Paths resolved the original relative state directory.
    auto state = "KILNCODE_HOME=" + home.string();
    std::vector<char*> envp;
    for (char** entry = environ; *entry; ++entry)
        if (!std::string_view(*entry).starts_with("KILNCODE_HOME=")) envp.push_back(*entry);
    envp.push_back(state.data());
    envp.push_back(nullptr);
    auto err_log = run_dir / (id + ".stderr.log");
    int raw_fd = open(err_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (raw_fd < 0) system_error("open resume stderr log");
    if (raw_fd < 3) {
        int moved = fcntl(raw_fd, F_DUPFD_CLOEXEC, 3);
        close(raw_fd);
        if (moved < 0) system_error("relocate resume stderr log");
        raw_fd = moved;
    }
    Fd err_fd(raw_fd);
    std::string program = binary.string();
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attr{};
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, err_fd.get(), 2);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    std::vector<char*> args{program.data(), const_cast<char*>("resume"),
                            const_cast<char*>("--headless"), const_cast<char*>("--"),
                            const_cast<char*>(id.c_str()), nullptr};
    pid_t pid = -1;
    auto code = posix_spawn(&pid, program.c_str(), &actions, &attr, args.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (code) throw std::system_error(code, std::generic_category(), "resume commander");
    return {pid, std::move(err_log)};
}

std::string read_stderr_log(const fs::path& file) {
    try {
        return trim(slurp(file, 4096));
    } catch (const std::exception&) {
        return {};
    }
}

struct Subscription {
    Fd socket;
    std::string input;
};

struct PeerBackoff {
    Clock::time_point retry_after{};
    int delay_ms = 250;
};

void seed_common_env_secrets(Settings& cfg) {
    for (const char* env_var : {"KILNCODE_API_KEY", "OPENAI_API_KEY", "ANTHROPIC_API_KEY",
                                "ANTHROPIC_AUTH_TOKEN"}) {
        if (cfg.secrets.contains(env_var) && !cfg.secrets[env_var].empty()) continue;
        if (const char* raw = std::getenv(env_var); raw && *raw) cfg.secrets[env_var] = raw;
    }
    cfg.rebuild_secret_values();
}

void seed_trusted_workspace_secrets(Settings& cfg) {
    if (!cfg.data.contains("trusted_workspaces") || !cfg.data["trusted_workspaces"].is_array())
        return;
    for (const auto& entry : cfg.data["trusted_workspaces"]) {
        if (!entry.is_string()) continue;
        fs::path ws_root(entry.get<std::string>());
        if (!ws_root.is_absolute()) continue;
        std::error_code ec;
        if (!fs::is_directory(ws_root, ec) || ec) continue;
        try {
            Paths p;
            p.home = cfg.paths.home;
            p.root = fs::canonical(ws_root, ec);
            if (ec) continue;
            Settings ws_cfg(std::move(p));
            for (const auto& [k, v] : ws_cfg.secrets) {
                if (!v.empty() && (!cfg.secrets.contains(k) || cfg.secrets[k].empty()))
                    cfg.secrets[k] = v;
            }
        } catch (const std::exception&) {
        }
    }
}

struct DiscoveryCache {
    std::mutex scan_mu;
    std::mutex mu;
    Clock::time_point updated{};
    Json rows = Json::array();

    Json get(const Paths& paths, int ttl_ms = 500) {
        {
            std::lock_guard lock(mu);
            auto now = Clock::now();
            if (updated != Clock::time_point{} &&
                now - updated < std::chrono::milliseconds(ttl_ms)) {
                return rows;
            }
        }
        std::lock_guard scan_lock(scan_mu);
        {
            std::lock_guard lock(mu);
            auto now = Clock::now();
            if (updated != Clock::time_point{} &&
                now - updated < std::chrono::milliseconds(ttl_ms)) {
                return rows;
            }
        }
        auto fresh = discover(paths, true, /*reap=*/false);
        auto now = Clock::now();
        std::lock_guard lock(mu);
        rows = std::move(fresh);
        updated = now;
        return rows;
    }
};

void write_bounded(int fd, std::string_view data, int timeout_ms = 500) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    size_t sent = 0;
    while (sent < data.size()) {
        if (interrupted || terminating) throw Cancelled("interrupted");
        auto n = ::write(fd, data.data() + sent, data.size() - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - Clock::now())
                           .count();
            if (rem <= 0) throw Error("timed out writing to corps socket");
            pollfd pfd{fd, POLLOUT, 0};
            int rc = poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 100)));
            if (rc < 0 && errno == EINTR) continue;
            if (rc <= 0 && Clock::now() >= deadline)
                throw Error("timed out writing to corps socket");
            continue;
        }
        if (n == 0) errno = EIO;
        system_error("write corps subscribe");
    }
}

bool stream_events(const Settings& cfg, DiscoveryCache& cache, httplib::DataSink& sink) {
    std::map<std::string, Subscription> peers;
    std::map<std::string, PeerBackoff> backoff;
    auto refresh = Clock::time_point{};
    auto heartbeat = Clock::time_point{};
    const auto end = Clock::now() + std::chrono::seconds(300);
    try {
        if (!sink.write(": connected\n\n", 13)) return false;
        while (!interrupted && !terminating && Clock::now() < end) {
            const auto now = Clock::now();
            if (now >= refresh) {
                try {
                    auto rows = cache.get(cfg.paths);
                    std::set<std::string> live_ids;
                    for (auto& row : rows) {
                        auto id = row.value("corps_id", "");
                        if (!row.at("online")) {
                            peers.erase(id);
                            backoff.erase(id);
                            continue;
                        }
                        live_ids.insert(id);
                        if (peers.contains(id)) continue;
                        if (auto bo = backoff.find(id);
                            bo != backoff.end() && Clock::now() < bo->second.retry_after)
                            continue;
                        try {
                            auto sock =
                                connect_socket(row.at("socket").get<std::string>(), nullptr, 200);
                            write_bounded(sock.get(), "{\"op\":\"subscribe\"}\n", 200);
                            peers.emplace(id, Subscription{std::move(sock), {}});
                            backoff.erase(id);
                        } catch (const std::exception&) {
                            if (interrupted || terminating) break;
                            auto& b = backoff[id];
                            b.retry_after = Clock::now() + std::chrono::milliseconds(b.delay_ms);
                            b.delay_ms = std::min(b.delay_ms * 2, 5000);
                            continue;
                        }
                    }
                    std::erase_if(peers, [&](const auto& kv) { return !live_ids.contains(kv.first); });
                    std::erase_if(backoff, [&](const auto& kv) { return !live_ids.contains(kv.first); });
                } catch (const std::exception&) {
                    // Keep SSE stream alive across transient discovery I/O errors.
                }
                refresh = Clock::now() + std::chrono::seconds(1);
            }
            for (auto it = peers.begin(); it != peers.end();) {
                try {
                    for (int n = 0; n < 64; ++n) {
                        auto msg = read_frame(it->second.socket.get(), it->second.input);
                        if (msg.empty()) break;
                        auto payload = Json::parse(msg);
                        payload["corps_id"] = it->first;
                        cfg.scrub(payload);
                        auto out = "data: " + dump(payload) + "\n\n";
                        if (!sink.write(out.data(), out.size())) return false;
                    }
                    ++it;
                } catch (const std::exception&) {
                    it = peers.erase(it);
                }
            }
            if (Clock::now() >= heartbeat) {
                if (!sink.write(": ping\n\n", 8)) return false;
                heartbeat = Clock::now() + std::chrono::seconds(2);
            }
            std::vector<pollfd> fds;
            fds.reserve(peers.size());
            for (const auto& [id, sub] : peers) {
                (void)id;
                fds.push_back({sub.socket.get(), POLLIN, 0});
            }
            if (fds.empty())
                poll(nullptr, 0, 200);
            else
                poll(fds.data(), fds.size(), 200);
        }
        sink.done();
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace

int web(Settings cfg, Options options, const fs::path& program) {
    seed_trusted_workspace_secrets(cfg);
    seed_common_env_secrets(cfg);
    httplib::Server server;
    server.new_task_queue = [] { return new httplib::ThreadPool(32); };
    server.set_payload_max_length(128 * 1024);
    const std::string host = "127.0.0.1";
    int port = options.port;
    if (port == 0)
        port = server.bind_to_any_port(host);
    else if (!server.bind_to_port(host, port))
        port = -1;
    if (port <= 0) throw Error("cannot bind local dashboard port");
    auto address = host + ":" + std::to_string(port);
    auto token = sha256(new_id() + new_id() + new_id() + new_id());
    std::atomic<int> active_sse{0};
    DiscoveryCache sse_discovery_cache;
    std::mutex reap_mutex;
    std::vector<pid_t> reap_pids;
    auto enqueue_reap = [&](pid_t pid) {
        std::lock_guard lock(reap_mutex);
        reap_pids.push_back(pid);
    };
    using Req = httplib::Request;
    using Res = httplib::Response;
    server.set_pre_routing_handler([&](const Req& req, Res& res) {
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_header("Content-Security-Policy",
                       "default-src 'self'; img-src 'self' data:; base-uri 'none'; frame-ancestors "
                       "'none'; object-src 'none'; style-src 'self' 'unsafe-inline'");
        res.set_header("Referrer-Policy", "no-referrer");
        const bool host_count_ok = req.get_header_value_count("Host") == 1;
        const auto host_hdr = req.get_header_value("Host");
        const bool host_ok = host_count_ok && (host_hdr == address || (port == 80 && host_hdr == host));
        const bool origin_ok =
            !req.has_header("Origin") || req.get_header_value("Origin") == "http://" + address ||
            (port == 80 && req.get_header_value("Origin") == "http://" + host);
        const auto fetch_site = req.get_header_value("Sec-Fetch-Site");
        const bool fetch_ok =
            fetch_site.empty() || fetch_site == "same-origin" || fetch_site == "none";
        const bool auth_ok = !req.path.starts_with("/api/") ||
                             constant_time_eq(req.get_header_value("X-Kiln-Token"), token);
        if (!host_ok || !origin_ok || !fetch_ok || !auth_ok) {
            reply(res, {{"error", "local dashboard authorization required"}}, 403);
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });
    server.Get("/", [](const Req&, Res& res) {
        res.set_content(assets::html, "text/html; charset=utf-8");
    });
    server.Get("/app.js", [](const Req&, Res& res) {
        res.set_content(assets::js, "text/javascript; charset=utf-8");
    });
    server.Get("/style.css", [](const Req&, Res& res) {
        res.set_content(assets::css, "text/css; charset=utf-8");
    });
    auto scrubbed_reply = [&](Res& res, Json data, int status = 200) {
        cfg.scrub(data);
        reply(res, std::move(data), status);
    };
    server.Get("/api/corps", [&](const Req&, Res& res) {
        try {
            scrubbed_reply(res, {{"root", cfg.paths.root.string()},
                                 {"corps", discover(cfg.paths, true, /*reap=*/false)}});
        } catch (const std::exception& e) {
            reply(res, {{"error", cfg.clean(e.what())}}, 409);
        }
    });
    server.Get("/api/events", [&](const Req&, Res& res) {
        int cur = active_sse.load();
        for (;;) {
            if (cur >= kMaxSseStreams) {
                reply(res, {{"error", "too many concurrent event streams"}}, 429);
                return;
            }
            if (active_sse.compare_exchange_weak(cur, cur + 1)) break;
        }
        auto guard = std::make_shared<std::atomic<bool>>(false);
        auto release = [&, guard] {
            if (!guard->exchange(true)) active_sse.fetch_sub(1);
        };
        res.set_chunked_content_provider(
            "text/event-stream",
            [&, release](size_t, httplib::DataSink& sink) {
                return stream_events(cfg, sse_discovery_cache, sink);
            },
            [release](bool) { release(); });
    });
    std::mutex resume_mutex;
    server.Post(R"(/api/corps/([a-zA-Z0-9_-]+))", [&](const Req& req, Res& res) {
        try {
            std::string id = req.matches[1].str();
            auto op = Json::parse(req.body);
            auto name = op.at("op").get<std::string>();
            auto check_target = [&](const Json& row) {
                if (op.contains("target_session_id") &&
                    op.at("target_session_id") != row.value("session_id", ""))
                    throw Error("session changed: " + id);
            };
            if (name == "resume") {
                std::lock_guard guard(resume_mutex);
                auto existing = find_corps(cfg.paths, id, true);
                check_target(existing);
                if (existing.value("online", false)) throw Error("corps already online");
                fs::path sock_dir =
                    (existing.contains("socket") && existing.at("socket").is_string() &&
                     !existing.at("socket").get<std::string>().empty())
                        ? fs::path(existing.at("socket").get<std::string>()).parent_path()
                        : cfg.paths.run;
                auto spawned = resume_process(program, id, cfg.paths.home, sock_dir);
                struct ChildGuard {
                    pid_t pid;
                    const std::function<void(pid_t)>& enqueue;
                    ~ChildGuard() {
                        if (pid <= 0) return;
                        kill(-pid, SIGTERM);
                        for (int i = 0; i < 10; ++i) {
                            if (waitpid(pid, nullptr, WNOHANG) == pid) return;
                            poll(nullptr, 0, 15);
                        }
                        kill(-pid, SIGKILL);
                        enqueue(pid);
                    }
                    pid_t release() {
                        pid_t out = pid;
                        pid = -1;
                        return out;
                    }
                };
                std::function<void(pid_t)> enqueue_fn = enqueue_reap;
                ChildGuard child_guard{spawned.pid, enqueue_fn};
                for (int i = 0; i < 60; ++i) {
                    int status = 0;
                    if (waitpid(spawned.pid, &status, WNOHANG) == spawned.pid) {
                        child_guard.release();
                        auto msg = cfg.clean(read_stderr_log(spawned.err_log));
                        throw Error(msg.empty() ? ("resume failed for " + id) : msg);
                    }
                    try {
                        auto row = find_corps(cfg.paths, id);
                        if (row.value("online", false)) {
                            enqueue_reap(child_guard.release());
                            scrubbed_reply(res, std::move(row));
                            return;
                        }
                    } catch (const std::exception&) {
                        // Startup-only sessions lack .meta.json until the child publishes it.
                    }
                    poll(nullptr, 0, 40);
                }
                auto msg = cfg.clean(read_stderr_log(spawned.err_log));
                throw Error(msg.empty()
                                ? ("resume did not start; check configuration with kilncode resume " + id)
                                : msg);
            }
            auto row = find_corps(cfg.paths, id);
            check_target(row);
            fs::path sock = row.at("socket").get<std::string>();
            if (name == "journal") {
                auto p = Paths::from_space(cfg.paths.home, sock.parent_path().parent_path(),
                                           row.value("root", std::string{}));
                scrubbed_reply(res, {{"changes", journal_view(p, id, 50)}});
                return;
            }
            if (name == "board") {
                auto entries = lines(sock.parent_path().parent_path() / "blackboard.jsonl");
                if (entries.size() > 50) entries.erase(entries.begin(), entries.end() - 50);
                scrubbed_reply(res, {{"entries", entries}});
                return;
            }
            if (!row.at("online")) {
                if (name == "tail_turns") {
                    auto path = sock.parent_path().parent_path() / "sessions" / (id + ".jsonl");
                    int limit = std::clamp(op.value("limit", 5), 1, 50);
                    scrubbed_reply(res, {{"turns", tail_turns(lines(path, LineLock::Session), limit)}});
                    return;
                }
                throw Error("corps offline");
            }
            if (name == "subscribe") throw Error("use /api/events");
            static const std::set<std::string> kAllowedOps = {
                "snapshot",      "tail_turns",       "changes",  "switch_model",
                "set_reasoning", "resolve_approval", "send_msg", "control",
            };
            if (!kAllowedOps.contains(name)) throw Error("unsupported control operation: " + name);
            if (name == "send_msg") {
                op["from"] = "operator";
                op["sender_kind"] = "operator";
            }
            // The name can be reassigned between discovery and the socket call.
            op["target_session_id"] = row.value("session_id", "");
            scrubbed_reply(res, rpc(sock, op));
        } catch (const std::exception& e) {
            reply(res, {{"error", cfg.clean(e.what())}}, 409);
        }
    });
    std::cout << "kilncode · 本机控制台\nhttp://" << address << "/#" << token << std::endl;
    std::atomic_bool done{false};
    std::thread shutdown([&] {
        auto reap_all = [&] {
            std::lock_guard lock(reap_mutex);
            for (auto it = reap_pids.begin(); it != reap_pids.end();) {
                auto rc = waitpid(*it, nullptr, WNOHANG);
                if (rc == *it || (rc < 0 && errno == ECHILD))
                    it = reap_pids.erase(it);
                else
                    ++it;
            }
        };
        while (!done && !interrupted) {
            reap_all();
            poll(nullptr, 0, 100);
        }
        if (interrupted) server.stop();
        reap_all();
    });
    auto ok = server.listen_after_bind();
    done = true;
    shutdown.join();
    return ok || interrupted ? 0 : 1;
}

namespace {
std::string overview_fingerprint(const Json& corps, const Json& swarms, size_t omitted) {
    // A repaired row may have the same revision and timestamp. Hash the records without
    // assuming field types or keeping the unsanitized contents in the revision tracker.
    return sha256_chunks([&](const TextSink& append) {
        append(std::to_string(omitted));
        for (const auto* rows : {&corps, &swarms}) {
            append("[");
            for (const auto& row : *rows) append(dump(row));
            append("]");
        }
    });
}

struct OverviewDiscoveryCache {
    struct Entry {
        Json corps = Json::array();
        Json swarms = Json::array();
        size_t omitted = 0;
        uint64_t revision = 1;
        int64_t generated_ms = 0;
    };
    std::mutex scan_mu;
    std::mutex mu;
    Clock::time_point updated{};
    std::string last_fingerprint;
    uint64_t revision = 1;
    uint64_t invalid_gen = 0;
    Entry cached;

    Entry scan_or_get(int ttl_ms,
                      const std::function<void(Json&, Json&, size_t&)>& do_discover) {
        if (ttl_ms > 0) {
            std::lock_guard lock(mu);
            auto now = Clock::now();
            if (updated != Clock::time_point{} &&
                now - updated < std::chrono::milliseconds(ttl_ms)) {
                return cached;
            }
        }
        std::lock_guard scan_lock(scan_mu);
        uint64_t start_invalid = 0;
        {
            std::lock_guard lock(mu);
            auto now = Clock::now();
            if (ttl_ms > 0 && updated != Clock::time_point{} &&
                now - updated < std::chrono::milliseconds(ttl_ms)) {
                return cached;
            }
            start_invalid = invalid_gen;
        }
        Json corps = Json::array();
        Json swarms = Json::array();
        size_t omitted = 0;
        do_discover(corps, swarms, omitted);
        const auto fp = overview_fingerprint(corps, swarms, omitted);
        const auto ts = now_ms();
        const auto finished = Clock::now();

        std::lock_guard lock(mu);
        if (last_fingerprint.empty()) {
            last_fingerprint = fp;
        } else if (fp != last_fingerprint) {
            last_fingerprint = fp;
            ++revision;
        }
        cached = Entry{std::move(corps), std::move(swarms), omitted, revision, ts};
        updated = (invalid_gen == start_invalid) ? finished : Clock::time_point{};
        return cached;
    }

    void invalidate() {
        std::lock_guard lock(mu);
        ++invalid_gen;
        updated = Clock::time_point{};
    }

    uint64_t current_revision() {
        std::lock_guard lock(mu);
        return revision;
    }
};

Json sanitize_corps_unit(const Json& u, const Settings& cfg, bool active) {
    return {{"unit_id", cfg.clean(u.value("actor", ""))},
            {"wave_index", u.value("wave_index", uint64_t{})},
            {"active", active},
            {"name", cfg.clean(u.value("name", ""))},
            {"status", u.value("status", "assigned")},
            {"started", u.value("started", false)},
            {"model", cfg.clean(u.value("model", u.value("profile", "")))},
            {"tool", cfg.clean(u.value("tool", ""))},
            {"path", one_line(cfg.clean(u.value("path", "")), 256)},
            {"task", one_line(cfg.clean(u.value("task", "")), 240)},
            {"summary", clip(cfg.clean(u.value("summary", "")), 400)}};
}

Json sanitize_corps_public(const Json& row, const Settings& cfg, size_t& active_workers_out) {
    const bool online = row.value("online", false);
    const std::string raw_status = row.value("status", "idle");
    const std::string status = (!online && raw_status != "halted") ? "offline" : raw_status;
    const std::string root = row.value("root", "");

    std::string commander_model;
    std::string executor_model;
    if (row.contains("routing") && row.at("routing").is_object()) {
        const auto& routing = row.at("routing");
        if (routing.contains("commander") && routing.at("commander").is_object()) {
            const auto& r = routing.at("commander");
            commander_model = cfg.clean(r.value("model", r.value("profile", "")));
        }
        if (routing.contains("executor") && routing.at("executor").is_object()) {
            const auto& r = routing.at("executor");
            executor_model = cfg.clean(r.value("model", r.value("profile", "")));
        }
    }

    // Preserve every outstanding assignment, even when the whole wave exceeds
    // the usual 20-row preview. Only retain the newest history that still fits.
    size_t active_workers = 0, units_omitted = 0;
    Json units = Json::array();
    std::deque<const Json*> history;
    auto push_units = [&](const char* key, bool current) {
        if (!row.contains(key) || !row.at(key).is_array()) return;
        for (const auto& u : row.at(key)) {
            if (!u.is_object()) continue;
            if (current && online && !unit_finished(u.value("status", ""))) {
                const bool active = u.value("started", false);
                if (active) ++active_workers;
                units.push_back(sanitize_corps_unit(u, cfg, active));
            } else {
                history.push_back(&u);
            }
            if (!history.empty() && units.size() + history.size() > 20) {
                history.pop_front();
                ++units_omitted;
            }
        }
    };
    push_units("last_units", false);
    push_units("active_units", true);
    for (const auto* u : history) units.push_back(sanitize_corps_unit(*u, cfg, false));
    active_workers_out = active_workers;

    Json territory = Json::array();
    if (row.contains("territory") && row.at("territory").is_array()) {
        for (const auto& t : row.at("territory")) {
            if (!t.is_string() || territory.size() >= 20) continue;
            territory.push_back(one_line(cfg.clean(t.get<std::string>()), 120));
        }
    }

    const size_t changes_count =
        row.contains("changes") && row.at("changes").is_array() ? row.at("changes").size() : 0;
    const size_t pending_count =
        online && row.contains("pending_approvals") && row.at("pending_approvals").is_array()
            ? row.at("pending_approvals").size()
            : 0;

    Json out = {{"corps_id", cfg.clean(row.value("corps_id", ""))},
                {"session_id", row.value("session_id", "")},
                {"label", clip(cfg.clean(row.value("label", "")), 120)},
                {"root", cfg.clean(root)},
                {"online", online},
                {"status", status},
                {"permission_mode", row.value("permission_mode", "full")},
                {"commander_model", std::move(commander_model)},
                {"executor_model", std::move(executor_model)},
                {"task", clip(cfg.clean(row.value("task", "")), 300)},
                {"summary", clip(cfg.clean(row.value("summary", "")), 400)},
                {"tool", cfg.clean(row.value("tool", ""))},
                {"last_error", clip(cfg.clean(row.value("last_error", "")), 300)},
                {"wave", row.value("wave", uint64_t{})},
                {"max_concurrent_units", row.value("max_concurrent_units", 4)},
                {"active_workers", active_workers},
                {"changes_count", changes_count},
                {"pending_approvals_count", pending_count},
                {"territory", std::move(territory)},
                {"units_omitted", units_omitted},
                {"units", std::move(units)},
                {"revision", row.value("revision", uint64_t{})},
                {"updated_ms", row.value("updated_ms", int64_t{})}};
    cfg.scrub(out);
    return out;
}

Json build_overview_snapshot(const Settings& cfg, OverviewDiscoveryCache& cache) {
    // Strict zero-disk-write discovery across all workspaces.
    auto snap = cache.scan_or_get(/*ttl_ms=*/0, [&](Json& corps_out, Json& swarms_out, size_t& omitted) {
        corps_out = discover(cfg.paths, true, /*reap=*/false, &omitted);
        swarms_out = discover_swarms(cfg.paths, true, /*reap=*/false, &omitted);
    });
    const auto& corps_rows = snap.corps;
    const auto& swarm_rows = snap.swarms;
    size_t omitted = snap.omitted;
    const auto revision = snap.revision;

    // Count only rows that can be displayed. Compare original roots before redaction.
    Json corps = Json::array();
    size_t active_corps = 0, active_corps_workers = 0;
    std::set<std::string> active_corps_roots;
    std::vector<std::string> corps_roots;
    for (const auto& c : corps_rows) {
        try {
            size_t workers = 0;
            auto pub = sanitize_corps_public(c, cfg, workers);
            auto root = c.value("root", "");
            if (c.value("online", false)) {
                ++active_corps;
                if (!root.empty()) active_corps_roots.insert(root);
            }
            active_corps_workers += workers;
            corps_roots.push_back(std::move(root));
            corps.push_back(std::move(pub));
        } catch (const Json::exception&) {
            ++omitted;
        }
    }

    size_t running_swarms = 0;
    size_t open_swarms = 0;
    size_t stopped_swarms = 0;
    size_t closed_swarms = 0;
    size_t active_swarm_workers = 0;
    std::set<std::string> active_swarm_roots;

    Json swarms = Json::array();
    for (const auto& s : swarm_rows) {
        Json pub;
        try {
            pub = sanitize_swarm_public(s, &cfg, /*report_limit=*/20,
                                         /*include_pending_ids=*/false);
        } catch (const Json::exception&) {
            ++omitted;
            continue;
        }
        const auto st = pub.value("state", "closed");
        if (st == "running")
            ++running_swarms;
        else if (st == "open")
            ++open_swarms;
        else if (st == "stopped")
            ++stopped_swarms;
        else
            ++closed_swarms;
        const bool is_active = pub.value("active", false);
        const auto raw_root = s.value("root", "");
        if (is_active && !raw_root.empty()) active_swarm_roots.insert(raw_root);
        pub["coexisting"] = is_active && !raw_root.empty() && active_corps_roots.contains(raw_root);
        active_swarm_workers += pub.value("active_workers", size_t{});
        swarms.push_back(std::move(pub));
    }

    for (size_t i = 0; i < corps.size(); ++i) {
        const bool online = corps[i].at("online");
        corps[i]["multi_corps"] = online && active_corps >= 2;
        corps[i]["coexisting"] = online && active_swarm_roots.contains(corps_roots[i]);
    }

    std::set<std::string> active_projects = active_corps_roots;
    active_projects.insert(active_swarm_roots.begin(), active_swarm_roots.end());
    size_t coexisting_projects = 0;
    for (const auto& r : active_corps_roots) {
        if (active_swarm_roots.contains(r)) ++coexisting_projects;
    }
    const size_t active_swarms = running_swarms + open_swarms;

    Json out = {{"generated_ms", snap.generated_ms},
                {"revision", revision},
                {"summary",
                 {{"omitted_records", omitted},
                  {"active_corps", active_corps},
                  {"total_corps", corps.size()},
                  {"active_swarms", active_swarms},
                  {"running_swarms", running_swarms},
                  {"open_swarms", open_swarms},
                  {"stopped_swarms", stopped_swarms},
                  {"closed_swarms", closed_swarms},
                  {"total_swarms", swarms.size()},
                  {"active_corps_workers", active_corps_workers},
                  {"active_swarm_workers", active_swarm_workers},
                  {"active_projects", active_projects.size()},
                  {"coexisting_projects", coexisting_projects},
                  {"modes",
                   {{"corps_active", active_corps >= 1},
                    {"multi_corps_active", active_corps >= 2},
                    {"commanderless_swarm_active", active_swarms >= 1}}}}},
                {"corps", std::move(corps)},
                {"swarms", std::move(swarms)}};
    cfg.scrub(out);
    return out;
}

bool stream_overview_events(const Paths& paths, OverviewDiscoveryCache& cache,
                            httplib::DataSink& sink) {
    std::map<std::string, Subscription> peers;
    std::map<std::string, PeerBackoff> backoff;
    auto refresh_at = Clock::time_point{};
    auto heartbeat_at = Clock::time_point{};
    auto last_push_at = Clock::time_point{};
    uint64_t last_sent_rev = 0;
    bool pending_uds_push = false;
    const auto end = Clock::now() + std::chrono::seconds(300);

    auto scan = [&](int ttl_ms) {
        return cache.scan_or_get(ttl_ms, [&](Json& corps_out, Json& swarms_out, size_t& omitted) {
            corps_out = discover(paths, true, /*reap=*/false, &omitted);
            swarms_out = discover_swarms(paths, true, /*reap=*/false, &omitted);
        });
    };

    auto sync_peers = [&](const Json& rows, const char* prefix, const char* id_key) {
        std::set<std::string> live_keys;
        for (const auto& row : rows) {
            if (!row.is_object() || !row.value("online", false)) continue;
            const auto id = row.value(id_key, "");
            const auto sock_path = row.value("socket", "");
            if (id.empty() || sock_path.empty()) continue;
            const std::string key = std::string(prefix) + id;
            live_keys.insert(key);
            if (peers.contains(key)) continue;
            if (auto bo = backoff.find(key);
                bo != backoff.end() && Clock::now() < bo->second.retry_after)
                continue;
            try {
                auto sock = connect_socket(sock_path, nullptr, 200);
                write_bounded(sock.get(), "{\"op\":\"subscribe\"}\n", 200);
                peers.emplace(key, Subscription{std::move(sock), {}});
                backoff.erase(key);
            } catch (const std::exception&) {
                if (interrupted || terminating) break;
                auto& b = backoff[key];
                b.retry_after = Clock::now() + std::chrono::milliseconds(b.delay_ms);
                b.delay_ms = std::min(b.delay_ms * 2, 5000);
                continue;
            }
        }
        for (auto it = peers.begin(); it != peers.end();) {
            if (it->first.starts_with(prefix) && !live_keys.contains(it->first))
                it = peers.erase(it);
            else
                ++it;
        }
        for (auto it = backoff.begin(); it != backoff.end();) {
            if (it->first.starts_with(prefix) && !live_keys.contains(it->first))
                it = backoff.erase(it);
            else
                ++it;
        }
    };

    try {
        if (!sink.write(": connected\n\n", 13)) return false;
        try {
            auto initial = scan(400);
            last_sent_rev = initial.revision;
            sync_peers(initial.corps, "corps:", "corps_id");
            sync_peers(initial.swarms, "swarm:", "session_id");
            refresh_at = Clock::now() + std::chrono::milliseconds(400);
        } catch (const std::exception&) {
            last_sent_rev = cache.current_revision();
            refresh_at = Clock::now() + std::chrono::milliseconds(400);
        }

        while (!interrupted && !terminating && Clock::now() < end) {
            const auto now = Clock::now();
            if (now >= refresh_at) {
                try {
                    auto snap = scan(400);
                    sync_peers(snap.corps, "corps:", "corps_id");
                    sync_peers(snap.swarms, "swarm:", "session_id");
                    if (snap.revision != last_sent_rev) {
                        last_sent_rev = snap.revision;
                        pending_uds_push = false;
                        last_push_at = now;
                        Json payload = {{"type", "overview_update"},
                                        {"revision", snap.revision},
                                        {"ts_ms", now_ms()}};
                        auto out = "data: " + dump(payload) + "\n\n";
                        if (!sink.write(out.data(), out.size())) return false;
                    }
                } catch (const std::exception&) {
                    // Keep SSE stream alive across transient discovery I/O errors.
                }
                refresh_at = now + std::chrono::milliseconds(400);
            }

            for (auto it = peers.begin(); it != peers.end();) {
                try {
                    bool saw_eof = false;
                    for (int n = 0; n < 64; ++n) {
                        auto msg = read_frame(it->second.socket.get(), it->second.input, &saw_eof);
                        if (msg.empty()) break;
                        auto parsed = Json::parse(msg);
                        const auto type = parsed.value("type", "");
                        if (type != "text_delta" && type != "subscribed") pending_uds_push = true;
                    }
                    if (saw_eof) {
                        pending_uds_push = true;
                        it = peers.erase(it);
                    } else {
                        ++it;
                    }
                } catch (const std::exception&) {
                    pending_uds_push = true;
                    it = peers.erase(it);
                }
            }

            if (pending_uds_push && (last_push_at == Clock::time_point{} ||
                                     Clock::now() - last_push_at >= std::chrono::milliseconds(100))) {
                pending_uds_push = false;
                cache.invalidate();
                uint64_t push_rev = last_sent_rev;
                try {
                    auto snap = scan(0);
                    sync_peers(snap.corps, "corps:", "corps_id");
                    sync_peers(snap.swarms, "swarm:", "session_id");
                    push_rev = snap.revision;
                    last_sent_rev = snap.revision;
                    refresh_at = Clock::now() + std::chrono::milliseconds(400);
                } catch (const std::exception&) {
                    push_rev = cache.current_revision();
                }
                last_push_at = Clock::now();
                Json payload = {{"type", "overview_update"},
                                {"revision", push_rev},
                                {"ts_ms", now_ms()}};
                auto out = "data: " + dump(payload) + "\n\n";
                if (!sink.write(out.data(), out.size())) return false;
            }

            if (Clock::now() >= heartbeat_at) {
                if (!sink.write(": ping\n\n", 8)) return false;
                heartbeat_at = Clock::now() + std::chrono::seconds(2);
            }

            std::vector<pollfd> fds;
            fds.reserve(peers.size());
            for (const auto& [id, sub] : peers) {
                (void)id;
                fds.push_back({sub.socket.get(), POLLIN, 0});
            }
            if (fds.empty())
                poll(nullptr, 0, 150);
            else
                poll(fds.data(), fds.size(), 150);
        }
        sink.done();
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace

int web_overview(Settings cfg, Options options) {
    // Also scrub env secrets from trusted workspaces and common env API keys.
    seed_trusted_workspace_secrets(cfg);
    seed_common_env_secrets(cfg);

    httplib::Server server;
    server.new_task_queue = [] { return new httplib::ThreadPool(32); };
    server.set_payload_max_length(16 * 1024);
    const std::string host = "127.0.0.1";
    int port = options.port;
    if (port == 0)
        port = server.bind_to_any_port(host);
    else if (!server.bind_to_port(host, port))
        port = -1;
    if (port <= 0) throw Error("cannot bind local overview port");
    const auto address = host + ":" + std::to_string(port);
    const auto token = sha256(new_id() + new_id() + new_id() + new_id());
    std::atomic<int> active_sse{0};
    OverviewDiscoveryCache overview_cache;

    using Req = httplib::Request;
    using Res = httplib::Response;
    server.set_pre_routing_handler([&](const Req& req, Res& res) {
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_header("Content-Security-Policy",
                       "default-src 'self'; img-src 'self' data:; base-uri 'none'; frame-ancestors "
                       "'none'; object-src 'none'; style-src 'self' 'unsafe-inline'");
        res.set_header("Referrer-Policy", "no-referrer");
        const bool host_count_ok = req.get_header_value_count("Host") == 1;
        const auto host_hdr = req.get_header_value("Host");
        const bool host_ok = host_count_ok && (host_hdr == address || (port == 80 && host_hdr == host));
        const bool origin_ok =
            !req.has_header("Origin") || req.get_header_value("Origin") == "http://" + address ||
            (port == 80 && req.get_header_value("Origin") == "http://" + host);
        const auto fetch_site = req.get_header_value("Sec-Fetch-Site");
        const bool fetch_ok =
            fetch_site.empty() || fetch_site == "same-origin" || fetch_site == "none";
        const bool auth_ok = !req.path.starts_with("/api/") ||
                             constant_time_eq(req.get_header_value("X-Kiln-Token"), token);
        if (!host_ok || !origin_ok || !fetch_ok || !auth_ok) {
            reply(res, {{"error", "local overview authorization required"}}, 403);
            return httplib::Server::HandlerResponse::Handled;
        }
        // Capability-level read-only enforcement: reject every non-GET/HEAD method with 405.
        if (req.method != "GET" && req.method != "HEAD") {
            res.set_header("Allow", "GET, HEAD");
            reply(res, {{"error", "read-only overview forbids mutations"}}, 405);
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    server.Get("/", [](const Req&, Res& res) {
        res.set_content(assets::overview_html, "text/html; charset=utf-8");
    });
    server.Get("/overview.css", [](const Req&, Res& res) {
        res.set_content(assets::overview_css, "text/css; charset=utf-8");
    });
    server.Get("/overview.js", [](const Req&, Res& res) {
        res.set_content(assets::overview_js, "text/javascript; charset=utf-8");
    });
    server.Get("/api/overview", [&](const Req&, Res& res) {
        try {
            reply(res, build_overview_snapshot(cfg, overview_cache));
        } catch (const std::exception& e) {
            reply(res, {{"error", cfg.clean(e.what())}}, 409);
        }
    });
    server.Get("/api/overview/events", [&](const Req&, Res& res) {
        int cur = active_sse.load();
        for (;;) {
            if (cur >= kMaxSseStreams) {
                reply(res, {{"error", "too many concurrent event streams"}}, 429);
                return;
            }
            if (active_sse.compare_exchange_weak(cur, cur + 1)) break;
        }
        auto guard = std::make_shared<std::atomic<bool>>(false);
        auto release = [&, guard] {
            if (!guard->exchange(true)) active_sse.fetch_sub(1);
        };
        res.set_chunked_content_provider(
            "text/event-stream",
            [&, release](size_t, httplib::DataSink& sink) {
                return stream_overview_events(cfg.paths, overview_cache, sink);
            },
            [release](bool) { release(); });
    });

    std::cout << "kilncode · 全局只读态势总览\nhttp://" << address << "/#" << token << std::endl;
    std::atomic_bool done{false};
    std::thread shutdown([&] {
        while (!done && !interrupted)
            poll(nullptr, 0, 100);
        if (interrupted) server.stop();
    });
    auto ok = server.listen_after_bind();
    done = true;
    shutdown.join();
    return ok || interrupted ? 0 : 1;
}
}
