#include "event/log.hpp"
#include <algorithm>

namespace kilncode {

Json session_files(const Paths& paths) {
    Json result = Json::array();
    std::error_code ec;
    if (!fs::exists(paths.sessions, ec) || ec) return result;
    for (fs::recursive_directory_iterator it(
             paths.sessions, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code st_ec;
        const auto& f = *it;
        if (f.is_symlink(st_ec) || st_ec || !f.is_regular_file(st_ec) || st_ec ||
            f.path().extension() != ".jsonl")
            continue;
        try {
            uint64_t offset = 0;
            auto headers = lines(f.path(), offset, 1, LineLock::Session);
            if (headers.empty()) continue;
            auto& row = headers[0];
            if (!row.contains("actor") || !row.contains("corps_id") || !row.contains("ts_ms"))
                continue;
            auto mt = f.last_write_time(st_ec);
            if (st_ec) continue;
            result.push_back({{"actor", row.at("actor")},
                              {"corps_id", row.at("corps_id")},
                              {"start", row.at("ts_ms")},
                              {"file", f.path().string()},
                              {"mtime", mt.time_since_epoch().count()}});
        } catch (const std::exception&) {
            continue;
        }
    }
    std::sort(result.begin(), result.end(),
              [](auto& a, auto& b) { return a.at("mtime") > b.at("mtime"); });
    return result;
}

Json resolve_session(const Paths& p, const std::string& actor) {
    if (actor != "last" && identifier(actor)) {
        std::error_code ec;
        auto direct = p.sessions / (actor + ".jsonl");
        auto st = fs::symlink_status(direct, ec);
        if (!ec && fs::is_regular_file(st)) {
            auto rows = lines(direct, LineLock::Session);
            if (!rows.empty() && rows[0].value("actor", "") == actor) return rows;
        }
    }
    auto files = session_files(p);
    for (const auto& file : files) {
        if (file.at("actor") == actor)
            return lines(file.at("file").get<std::string>(), LineLock::Session);
    }
    if (actor == "last") {
        std::string board_fallback;
        for (const auto& file : files) {
            if (file.at("actor") != file.at("corps_id")) continue;
            const auto path = file.at("file").get<std::string>();
            bool is_board = false;
            try {
                uint64_t offset = 0;
                auto headers = lines(path, offset, 1, LineLock::Session);
                if (!headers.empty() && headers[0].contains("payload") &&
                    headers[0]["payload"].is_object() &&
                    headers[0]["payload"].value("mode", "") == "swarm_board") {
                    is_board = true;
                }
            } catch (const std::exception&) {
                continue;
            }
            if (!is_board) return lines(path, LineLock::Session);
            if (board_fallback.empty()) board_fallback = path;
        }
        if (!board_fallback.empty()) return lines(board_fallback, LineLock::Session);
    }
    throw Error("session not found in this workspace: " + actor);
}

} // namespace kilncode
