#include "web/server_internal.hpp"
#include "event/log.hpp"
#include "harness/harness.hpp"
#include "ipc/uds.hpp"
#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>

extern char** environ;

namespace kilncode {
namespace web_detail {

void reply(httplib::Response& res, Json data, int status) {
    res.status = status;
    res.set_content(dump(data), "application/json; charset=utf-8");
}

bool constant_time_eq(std::string_view a, std::string_view b) {
    if (a.size() != b.size() || a.empty()) return false;
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char acc = diff;
        diff = static_cast<unsigned char>(
            acc | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
}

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

void write_bounded(int fd, std::string_view data, int timeout_ms) {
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

bool check_local_request(const httplib::Request& req, httplib::Response& res,
                         const std::string& host, int port, const std::string& address,
                         const std::string& token, const char* auth_error) {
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
        reply(res, {{"error", auth_error}}, 403);
        return false;
    }
    return true;
}

bool acquire_sse_slot(std::atomic<int>& active_sse, httplib::Response& res) {
    int cur = active_sse.load();
    for (;;) {
        if (cur >= kMaxSseStreams) {
            reply(res, {{"error", "too many concurrent event streams"}}, 429);
            return false;
        }
        if (active_sse.compare_exchange_weak(cur, cur + 1)) return true;
    }
}

} // namespace web_detail

namespace {
using namespace web_detail;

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
        if (!check_local_request(req, res, host, port, address, token,
                                 "local dashboard authorization required"))
            return httplib::Server::HandlerResponse::Handled;
        return httplib::Server::HandlerResponse::Unhandled;
    });
    server.Get("/", [](const Req&, Res& res) {
        res.set_content(assets::html(), "text/html; charset=utf-8");
    });
    server.Get("/app.js", [](const Req&, Res& res) {
        res.set_content(assets::js(), "text/javascript; charset=utf-8");
    });
    server.Get("/style.css", [](const Req&, Res& res) {
        res.set_content(assets::css(), "text/css; charset=utf-8");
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
        if (!acquire_sse_slot(active_sse, res)) return;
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

} // namespace kilncode
