#include "ipc/uds.hpp"
#include "swarm/swarm_board.hpp"
#include "web/server_internal.hpp"
#include <algorithm>
#include <deque>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <set>
#include <thread>

namespace kilncode {
namespace {
using namespace web_detail;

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
        if (!check_local_request(req, res, host, port, address, token,
                                 "local overview authorization required"))
            return httplib::Server::HandlerResponse::Handled;
        // Capability-level read-only enforcement: reject every non-GET/HEAD method with 405.
        if (req.method != "GET" && req.method != "HEAD") {
            res.set_header("Allow", "GET, HEAD");
            reply(res, {{"error", "read-only overview forbids mutations"}}, 405);
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    server.Get("/", [](const Req&, Res& res) {
        res.set_content(assets::overview_html(), "text/html; charset=utf-8");
    });
    server.Get("/overview.css", [](const Req&, Res& res) {
        res.set_content(assets::overview_css(), "text/css; charset=utf-8");
    });
    server.Get("/overview.js", [](const Req&, Res& res) {
        res.set_content(assets::overview_js(), "text/javascript; charset=utf-8");
    });
    server.Get("/api/overview", [&](const Req&, Res& res) {
        try {
            reply(res, build_overview_snapshot(cfg, overview_cache));
        } catch (const std::exception& e) {
            reply(res, {{"error", cfg.clean(e.what())}}, 409);
        }
    });
    server.Get("/api/overview/events", [&](const Req&, Res& res) {
        if (!acquire_sse_slot(active_sse, res)) return;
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

} // namespace kilncode
