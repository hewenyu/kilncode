#include "assets.hpp"
#include "corps/commander.hpp"
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <httplib.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>

extern char** environ;
namespace kilncode {
namespace {
void reply(httplib::Response& res, Json data, int status = 200) {
    res.status = status;
    res.set_content(dump(data), "application/json; charset=utf-8");
}
void resume_process(const fs::path& binary, const std::string& id) {
    std::string program = binary.string();
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attr{};
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    for (int fd = 0; fd <= 2; fd++)
        posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", fd == 0 ? O_RDONLY : O_WRONLY,
                                         0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    std::vector<char*> args{program.data(), const_cast<char*>("resume"),
                            const_cast<char*>(id.c_str()), const_cast<char*>("--headless"),
                            nullptr};
    pid_t pid = -1;
    auto code = posix_spawn(&pid, program.c_str(), &actions, &attr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (code) throw std::system_error(code, std::generic_category(), "resume commander");
    std::thread([pid] {
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
    }).detach();
}
struct Subscription {
    Fd socket;
    std::string input;
};
bool stream_events(const Paths& paths, httplib::DataSink& sink) {
    std::map<std::string, Subscription> peers;
    auto refresh = Clock::time_point{};
    auto heartbeat = Clock::time_point{};
    const auto end = Clock::now() + std::chrono::seconds(30);
    try {
        if (!sink.write(": connected\n\n", 13)) return false;
        while (!interrupted && Clock::now() < end) {
            if (Clock::now() >= refresh) {
                auto rows = discover(paths);
                for (auto& row : rows) {
                    auto id = row.value("corps_id", "");
                    if (!row.at("online")) {
                        peers.erase(id);
                        continue;
                    }
                    if (peers.contains(id)) continue;
                    try {
                        auto sock = connect_socket(row.at("socket").get<std::string>());
                        write_all(sock.get(), "{\"op\":\"subscribe\"}\n");
                        peers.emplace(id, Subscription{std::move(sock), {}});
                    } catch (const std::exception&) {
                        continue;
                    }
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
            poll(nullptr, 0, 80);
        }
        sink.done();
        return true;
    } catch (...) {
        return false;
    }
}
}

int web(Settings cfg, Options options, const fs::path& program) {
    httplib::Server server;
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
    using Req = httplib::Request;
    using Res = httplib::Response;
    server.set_pre_routing_handler([&](const Req& req, Res& res) {
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_header("Content-Security-Policy",
                       "default-src 'self'; img-src 'self' data:; base-uri 'none'; frame-ancestors "
                       "'none'; object-src 'none'; style-src 'self' 'unsafe-inline'");
        res.set_header("Referrer-Policy", "no-referrer");
        if (req.get_header_value("Host") != address ||
            (req.has_header("Origin") && req.get_header_value("Origin") != "http://" + address) ||
            (req.path.starts_with("/api/") && req.get_header_value("X-Kiln-Token") != token)) {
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
    server.Get("/api/corps", [&](const Req&, Res& res) {
        try {
            reply(res, {{"root", cfg.paths.root.string()}, {"corps", discover(cfg.paths)}});
        } catch (const std::exception& e) {
            reply(res, {{"error", cfg.clean(e.what())}}, 409);
        }
    });
    server.Get("/api/events", [&](const Req&, Res& res) {
        res.set_chunked_content_provider("text/event-stream", [&](size_t, httplib::DataSink& sink) {
            return stream_events(cfg.paths, sink);
        });
    });
    std::mutex resume_mutex;
    server.Post(R"(/api/corps/([a-zA-Z0-9_-]+))", [&](const Req& req, Res& res) {
        try {
            std::string id = req.matches[1].str();
            auto op = Json::parse(req.body);
            auto name = op.at("op").get<std::string>();
            if (name == "resume") {
                std::lock_guard guard(resume_mutex);
                if (find_corps(cfg.paths, id).at("online")) throw Error("corps already online");
                resume_process(program, id);
                for (int i = 0; i < 60; ++i) {
                    auto row = find_corps(cfg.paths, id);
                    if (row.at("online")) {
                        reply(res, row);
                        return;
                    }
                    poll(nullptr, 0, 40);
                }
                throw Error("resume did not start; check configuration with kilncode resume " + id);
            }
            auto row = find_corps(cfg.paths, id);
            fs::path sock = row.at("socket").get<std::string>();
            if (name == "journal") {
                auto p = Paths(row.at("root").get<std::string>());
                reply(res, {{"changes", journal_view(p, id, 50)}});
                return;
            }
            if (name == "board") {
                auto entries = lines(sock.parent_path().parent_path() / "blackboard.jsonl");
                if (entries.size() > 50) entries.erase(entries.begin(), entries.end() - 50);
                reply(res, {{"entries", entries}});
                return;
            }
            if (!row.at("online")) {
                if (name == "tail_turns") {
                    auto path = sock.parent_path().parent_path() / "sessions" / (id + ".jsonl");
                    reply(res, {{"turns", tail_turns(lines(path), 5)}});
                    return;
                }
                throw Error("corps offline");
            }
            if (name == "subscribe") throw Error("use /api/events");
            if (name == "send_msg") op["from"] = "operator";
            reply(res, rpc(sock, op));
        } catch (const std::exception& e) {
            reply(res, {{"error", cfg.clean(e.what())}}, 409);
        }
    });
    std::cout << "kilncode · 本机控制台\nhttp://" << address << "/#" << token << std::endl;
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
