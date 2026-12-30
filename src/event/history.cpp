#include "corps/uds.hpp"
#include "event/log.hpp"
#include "harness/harness.hpp"
#include "plugin/registry.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <sys/file.h>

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
namespace {
void print(const Json& data, bool json) {
    if (json || !data.is_array())
        std::cout << dump(data, 2) << "\n";
    else
        for (auto& item : data)
            std::cout << dump(item) << "\n";
}
Json resolve(const Paths& p, const std::string& actor) {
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
void write_new(const fs::path& file, const std::string& data, mode_t mode) {
    Fd fd(open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode));
    if (!fd) system_error("create " + file.string());
    write_all(fd.get(), data);
}
void forge(const Settings& cfg, const std::string& name, const Json& candidate) {
    if (!identifier(name) || reserved_tool(name)) throw Error("invalid or reserved plugin name");
    auto code = candidate.at("command").get<std::string>();
    if (code.find("[REDACTED]") != code.npos) throw Error("cannot forge a redacted command");
    auto root = cfg.paths.home / "plugins";
    if (!fs::exists(root)) private_dir(root);
    auto dest = root / name;
    {
        std::error_code ec;
        auto st = fs::symlink_status(dest, ec);
        if (!ec && st.type() != fs::file_type::not_found)
            throw Error("plugin already exists: " + name);
    }
    auto dir = root / (".forge-" + new_id());
    private_dir(dir);
    struct TempGuard {
        fs::path path;
        bool committed = false;
        ~TempGuard() {
            if (!committed) {
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        }
    } guard{dir, false};
    std::string script = "#!/usr/bin/env python3\nimport json, subprocess, sys\n"
                         "json.load(sys.stdin)\ncommand = " +
                         dump(code) +
                         "\n"
                         "p = subprocess.run(['/bin/sh', '-c', command], stdin=subprocess.DEVNULL, "
                         "stdout=subprocess.PIPE, stderr=subprocess.STDOUT)\n"
                         "print(json.dumps({'exit':p.returncode,'output':p.stdout[:24576].decode("
                         "errors='replace')}))\n"
                         "sys.exit(0 if p.returncode == 0 else 1)\n";
    Json plugin = {
        {"name", name},
        {"kind", "tool"},
        {"exec", "./run.py"},
        {"mode", "oneshot"},
        {"description", "Replay reviewed workflow: " + one_line(code, 100)},
        {"input_schema",
         {{"type", "object"}, {"properties", Json::object()}, {"additionalProperties", false}}},
        {"harness", {{"lease", lease_for(code)}, {"mutates_files", true}, {"timeout_sec", 120}}}};
    write_new(dir / "run.py", script, 0700);
    write_new(dir / "plugin.json", dump(plugin, 2) + "\n", 0600);
    {
        std::error_code ec;
        auto st = fs::symlink_status(dest, ec);
        if (!ec && st.type() != fs::file_type::not_found)
            throw Error("plugin already exists: " + name);
    }
    fs::rename(dir, dest);
    guard.committed = true;
    std::cout << "已生成 " << dest << "，尚未执行。检查脚本后使用 /reload 加载。\n";
}
std::string field(const Json& row, const char* key) {
    return row.contains(key) && row.at(key).is_string() ? row.at(key).get<std::string>() : "";
}
void count(Json& obj, const std::string& key, int64_t by = 1) {
    obj[key] = obj.value(key, 0LL) + by;
}
void remove_log(const fs::path& path) {
    auto dir = path.parent_path();
    std::error_code ec;
    if (!fs::exists(dir, ec) || ec) return;
    auto prefix = path.filename().string() + ".";
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        auto name = it->path().filename().string();
        if (name.starts_with(prefix) && name.ends_with(".partial")) fs::remove(it->path());
    }
    fs::remove(path);
}
void remove_wave_dirs(const fs::path& run, const std::string& cid) {
    std::error_code ec;
    if (!fs::is_directory(run, ec) || ec) return;
    const std::string prefix = cid + ".wave-";
    for (fs::directory_iterator it(run, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code st_ec;
        if (it->is_symlink(st_ec) || st_ec || !it->is_directory(st_ec) || st_ec) continue;
        if (it->path().filename().string().starts_with(prefix)) fs::remove_all(it->path());
    }
}
bool is_hex64(std::string_view s) {
    return s.size() == 64 &&
           s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
void gc_objects(const Paths& paths) {
    std::error_code check_ec;
    auto objects = paths.space / "objects";
    if (!fs::is_directory(objects, check_ec) || check_ec || fs::is_symlink(objects, check_ec) ||
        check_ec)
        return;
    auto leases = paths.run / "leases";
    if (!fs::is_directory(leases, check_ec) || check_ec || fs::is_symlink(leases, check_ec) ||
        check_ec)
        return;
    auto journal_lock = lock_file(leases / "journal.lock", LOCK_EX | LOCK_NB);
    if (!journal_lock) return;
    auto scan_lock = lock_file(leases / "scan.lock", LOCK_EX | LOCK_NB);
    if (!scan_lock) return;
    if (fs::exists(paths.space / "file_journal.pending", check_ec) || check_ec) return;
    std::vector<Fd> held_locks;
    std::set<std::string> live_sessions;
    if (fs::is_directory(paths.run, check_ec) && !check_ec) {
        std::error_code dir_ec;
        for (fs::directory_iterator it(paths.run, fs::directory_options::skip_permission_denied,
                                       dir_ec);
             !dir_ec && it != fs::directory_iterator(); it.increment(dir_ec)) {
            std::error_code st_ec;
            if (it->is_symlink(st_ec) || st_ec) continue;
            auto name = it->path().filename().string();
            if (name.ends_with(".lock") && name != "journal.lock" && name != "scan.lock") {
                auto lk = lock_file(it->path(), LOCK_EX | LOCK_NB);
                if (!lk) return;
                held_locks.push_back(std::move(lk));
            }
            if (name.ends_with(".meta.json")) {
                try {
                    auto meta = load_json(it->path());
                    auto sid = meta.value("session_id", std::string{});
                    if (!sid.empty()) live_sessions.insert(sid);
                } catch (...) {
                    return;
                }
            }
        }
        if (dir_ec) return;
    }
    if (fs::is_directory(paths.swarms, check_ec) && !check_ec &&
        !fs::is_symlink(paths.swarms, check_ec) && !check_ec) {
        std::error_code dir_ec;
        for (fs::directory_iterator it(paths.swarms, fs::directory_options::skip_permission_denied,
                                       dir_ec);
             !dir_ec && it != fs::directory_iterator(); it.increment(dir_ec)) {
            std::error_code st_ec;
            if (it->is_symlink(st_ec) || st_ec) continue;
            auto name = it->path().filename().string();
            if (name.ends_with(".lock") && !name.ends_with(".policy.lock")) {
                auto lk = lock_file(it->path(), LOCK_EX | LOCK_NB);
                if (!lk) return;
                held_locks.push_back(std::move(lk));
            }
            if (name.ends_with(".meta.json")) {
                try {
                    auto meta = load_json(it->path());
                    auto sid = meta.value("session_id", std::string{});
                    if (!sid.empty()) live_sessions.insert(sid);
                } catch (...) {
                    return;
                }
            }
        }
        if (dir_ec) return;
    }
    if (fs::is_directory(paths.sessions, check_ec) && !check_ec) {
        std::error_code dir_ec;
        for (fs::directory_iterator it(paths.sessions,
                                       fs::directory_options::skip_permission_denied, dir_ec);
             !dir_ec && it != fs::directory_iterator(); it.increment(dir_ec)) {
            std::error_code st_ec;
            if (it->is_symlink(st_ec) || st_ec || !it->is_regular_file(st_ec) || st_ec ||
                it->path().extension() != ".jsonl")
                continue;
            try {
                uint64_t offset = 0;
                auto head = lines(it->path(), offset, 1, LineLock::Session);
                if (!head.empty() && head[0].contains("payload") &&
                    head[0]["payload"].is_object()) {
                    auto sid = head[0]["payload"].value("session_id", std::string{});
                    if (!sid.empty()) live_sessions.insert(sid);
                }
            } catch (...) {
                return;
            }
        }
        if (dir_ec) return;
    }
    std::set<std::string> keep;
    try {
        for (const auto& row : lines(paths.space / "file_journal.jsonl")) {
            auto sid = row.value("session_id", std::string{});
            if (sid.empty() || !live_sessions.contains(sid)) continue;
            for (const char* key : {"before_hash", "after_hash"}) {
                if (row.contains(key) && row.at(key).is_string()) {
                    auto h = row.at(key).get<std::string>();
                    if (is_hex64(h)) keep.insert(std::move(h));
                }
            }
        }
    } catch (...) {
        return;
    }
    std::error_code ec;
    for (fs::directory_iterator it(objects, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code st_ec;
        if (it->is_symlink(st_ec) || st_ec || !it->is_regular_file(st_ec) || st_ec) continue;
        auto name = it->path().filename().string();
        if (is_hex64(name) && !keep.contains(name)) {
            std::error_code rm_ec;
            fs::remove(it->path(), rm_ec);
        }
    }
}
struct CleanTarget {
    bool has_meta;
    std::string session_id;
    fs::file_time_type modified;
    bool operator==(const CleanTarget&) const = default;
};

std::map<std::string, CleanTarget> clean_targets(const Paths& paths, const std::string& id,
                                                  bool all) {
    std::map<std::string, CleanTarget> targets;
    // A preview must not reap a stale process or change its metadata.
    for (const auto& row : discover(paths, false, /*reap=*/false)) {
        auto cid = row.at("corps_id").get<std::string>();
        if (!all && cid != id) continue;
        if (row.at("online")) {
            if (!all) throw Error("cannot clean an online corps: " + id);
            continue;
        }
        std::error_code mt_ec;
        auto mt = fs::last_write_time(paths.meta(cid), mt_ec);
        if (mt_ec) continue;
        targets[cid] = {true, field(row, "session_id"), mt};
    }
    // An interrupted startup can leave only the session log. Boards own their own logs.
    std::error_code dir_ec;
    if (fs::is_directory(paths.sessions, dir_ec) && !dir_ec) {
        for (fs::directory_iterator it(paths.sessions,
                                       fs::directory_options::skip_permission_denied, dir_ec);
             !dir_ec && it != fs::directory_iterator(); it.increment(dir_ec)) {
            std::error_code st_ec;
            if (it->is_symlink(st_ec) || st_ec || !it->is_regular_file(st_ec) || st_ec ||
                it->path().extension() != ".jsonl")
                continue;
            auto cid = it->path().stem().string();
            if ((!all && cid != id) || !identifier(cid) || targets.contains(cid)) continue;
            std::error_code ex1, ex2;
            if (fs::exists(paths.meta(cid), ex1) || fs::exists(paths.swarm_meta(cid), ex2))
                continue;
            auto mt = it->last_write_time(st_ec);
            if (st_ec) continue;
            targets[cid] = {false, {}, mt};
        }
    }
    return targets;
}

bool confirm_batch() {
    std::cerr << "输入 yes 确认清理，其他输入取消 > " << std::flush;
    std::string reply;
    return std::getline(std::cin, reply) && trim(reply) == "yes";
}

Json clean(const Settings& cfg, const Options& opt, const std::function<bool()>& confirm) {
    const auto& paths = cfg.paths;
    const bool all = opt.clean_all;
    if (all ? !opt.args.empty() : opt.args.size() != 1 || !identifier(opt.args.front()))
        throw Error("use kilncode clean <corps_id> or kilncode clean --all");
    const auto id = all ? std::string{} : opt.args.front();
    Json removed = Json::array();
    std::error_code run_ec, sess_ec;
    if (!fs::is_directory(paths.run, run_ec) && !fs::is_directory(paths.sessions, sess_ec))
        return removed;

    // Match start()'s lock order. Release the naming lock while the user decides,
    // then revalidate the entire preview before removing even the first log.
    auto names_path = paths.home / "workspaces" / ".names.lock";
    auto names = lock_file(names_path, LOCK_EX);
    auto targets = clean_targets(paths, id, all);
    if (all && !targets.empty() && !opt.json && isatty(STDIN_FILENO)) {
        names = Fd();
        std::cerr << "工作区 " << printable(cfg.clean(paths.root.string())) << "\n"
                  << "将清理 " << targets.size() << " 个离线兵团";
        for (const auto& [cid, target] : targets) std::cerr << "  " << cid;
        std::cerr << "\n将删除会话与执行者日志、收件箱、运行记录，回收无引用快照。"
                     "保留项目文件和变更账本。\n";
        if (!(confirm ? confirm() : confirm_batch()) || interrupted)
            throw Error("已取消清理");
        names = lock_file(names_path, LOCK_EX);
        if (targets != clean_targets(paths, id, all))
            throw Error("离线会话已变化，已取消清理。请重新核对。");
    }

    for (const auto& [cid, target] : targets) {
        Fd owner;
        std::error_code dir_ec;
        if (fs::is_directory(paths.run, dir_ec) && !dir_ec) {
            for (int attempt = 0; attempt < 5; ++attempt) {
                owner = lock_file(paths.run / (cid + ".lock"), LOCK_EX | LOCK_NB);
                if (owner) break;
                poll(nullptr, 0, 15);
            }
            if (!owner) {
                if (!all) throw Error("cannot clean an online corps: " + id);
                continue;
            }
            // Never unlink the lock inode. Keep metadata until cleanup succeeds.
            for (const char* ext : {".sock", ".whitelist.json", ".policy.lock", ".stderr.log"})
                fs::remove(paths.run / (cid + ext));
            remove_wave_dirs(paths.run, cid);
            remove_log(paths.run / (cid + ".inbox.jsonl"));
        }
        fs::remove_all(paths.sessions / (cid + ".sub"));
        remove_log(paths.sessions / (cid + ".jsonl"));
        if (!target.has_meta || fs::remove(paths.meta(cid))) removed.push_back(cid);
    }
    if (!removed.empty()) gc_objects(paths);
    return removed;
}
}
int history(const Settings& cfg, const Options& opt, const std::function<bool()>& confirm_clean) {
    const auto& cmd = opt.command;
    const auto& args = opt.args;
    auto id = args.empty() ? std::string{} : args.front();
    if (cmd == "clean") {
        auto removed = clean(cfg, opt, confirm_clean);
        if (!opt.clean_all && removed.empty()) throw Error("unknown corps: " + id);
        if (opt.json)
            print({{"cleaned", removed}}, true);
        else
            std::cout << "cleaned " << removed.size() << " offline corps"
                      << (removed.empty() ? "" : (": " + dump(removed))) << "\n";
        return 0;
    }
    if (cmd == "journal") {
        if (opt.repair) repair_journal(cfg.paths);
        auto rows = journal_view(cfg.paths, id, SIZE_MAX);
        if (opt.json)
            print(rows, true);
        else
            for (auto& row : rows)
                std::cout << field(row, "actor") << "  #" << row.at("turn_id") << "  "
                          << printable(field(row, "path")) << "\n"
                          << printable(field(row, "patch")) << "\n";
        return 0;
    }
    if (cmd == "rollback") {
        if (id.empty() || args.size() > 2) throw Error("use kilncode rollback <actor> [turn_id]");
        uint64_t turn = 0;
        if (args.size() == 2) {
            if (args[1].empty() || args[1].find_first_not_of("0123456789") != std::string::npos)
                throw Error("invalid turn ID");
            turn = std::stoull(args[1]);
            if (!turn) throw Error("invalid turn ID");
        }
        cfg.paths.init();
        // Keep the selected session stable until all target files are checked and restored.
        auto names = lock_file(cfg.paths.home / "workspaces" / ".names.lock", LOCK_SH);
        Harness h(cfg, "operator");
        std::cout << h.rollback(id, turn).content << "\n";
        return 0;
    }
    if (cmd == "show" || cmd == "context") {
        auto events = resolve(cfg.paths, id.empty() ? "last" : id);
        int step = 0;
        size_t index = 0;
        for (size_t i = 0; i < events.size(); ++i) {
            const auto& e = events[i];
            auto name = field(e, "type");
            // A step number addresses the whole audit trail. The default query
            // must not surface an earlier conversation after /clear.
            if (!opt.step && clears_context(e)) index = 0;
            if (name == "model_request" && (!opt.step || step + 1 == opt.step)) index = i;
            if (name == "model_request") ++step;
            if (cmd == "context") continue;
            if (opt.json) {
                std::cout << dump(e) << "\n";
                continue;
            }
            const auto& p = e.at("payload");
            if (name == "session_meta" && p.value("kind", "") == "setup") continue;
            std::cout << e.at("seq") << "  " << name << "  ";
            if (name == "model_request")
                std::cout << "#" << step << "  " << field(e, "profile") << " ("
                          << field(e, "reasoning_level") << ")";
            else if (p.contains("text"))
                std::cout << printable(field(p, "text"));
            else
                std::cout << printable(dump(p));
            std::cout << "\n";
        }
        if (cmd == "context") {
            if (!index && !opt.step && step)
                throw Error("本次对话尚未发送请求，指定步骤可查看历史输入");
            if (!index) throw Error("model request step not found");
            std::cout << dump(compile_request(events, index), 2) << "\n";
        }
        return 0;
    }
    auto files = session_files(cfg.paths);
    if (cmd == "sessions") {
        if (opt.json)
            print(files, true);
        else
            for (auto& file : files)
                std::cout << field(file, "actor") << "  " << field(file, "file") << "\n";
        return 0;
    }
    Json usage = Json::object(), tools = Json::object(), groups = Json::object();
    for (auto& file : files) {
        auto events = lines(field(file, "file"), LineLock::Session);
        auto actor = field(file, "actor");
        std::string prompt;
        std::map<std::string, Json> calls;
        int step = 0;
        for (auto& e : events) {
            auto type = field(e, "type");
            auto& p = e.at("payload");
            if (type == "user_input") prompt = field(p, "text");
            if (type == "model_request") ++step;
            bool audit = type == "audit_decision" && p.value("source", "") == "model" &&
                         p.contains("usage") && !p.at("usage").empty();
            if (type == "assistant_output" || audit) {
                auto key = field(e, "profile") + " / " +
                           (e.at("reasoning_level").is_null() ? "-" : field(e, "reasoning_level"));
                if (!usage.contains(key)) usage[key] = Json::object();
                auto& row = usage[key];
                count(row, "responses");
                if (audit) count(row, "audit_responses");
                for (auto k : {"input", "output", "reasoning", "cached"})
                    count(row, k, e.at("token_usage").value(k, 0LL));
            }
            if (type == "tool_call") calls[field(p, "call_id")] = p;
            if (type != "tool_result") continue;
            auto name = field(p, "name"), status = field(p, "status"), call = field(p, "call_id");
            if (!tools.contains(name)) tools[name] = Json::object();
            count(tools[name], "total");
            count(tools[name], status);
            auto key = field(e, "profile") + " / " +
                       (e.at("reasoning_level").is_null() ? "-" : field(e, "reasoning_level"));
            if (!usage.contains(key)) usage[key] = Json::object();
            count(usage[key], "tool_" + status);
            if (!calls.contains(call)) continue;
            auto& a = calls[call].at("arguments");
            std::string code, path;
            if (name == "shell") code = field(a, "command");
            if (name == "edit_file") {
                path = field(a, "path");
                static const std::set<std::string> exts = {".sh", ".py", ".bash", ".js",  ".ts",
                                                           ".rb", ".pl", ".lua",  ".mjs", ".ps1"};
                if (exts.contains(fs::path(path).extension().string())) code = field(a, "new_str");
            }
            calls.erase(call);
            if (code.empty()) continue;
            auto key_id = sha256(code).substr(0, 16);
            if (name == "shell") {
                if (!groups.contains(key_id))
                    groups[key_id] = {
                        {"hash", key_id}, {"command", code}, {"example", actor}, {"step", step}};
                count(groups[key_id], "count");
                count(groups[key_id], status);
            }
            if (cmd != "scripts" ||
                (!id.empty() && code.find(id) == code.npos && path.find(id) == path.npos &&
                 actor.find(id) == actor.npos && prompt.find(id) == prompt.npos))
                continue;
            Json row = {{"actor", actor}, {"step", step}, {"tool", name}, {"status", status},
                        {"task", prompt}, {"path", path}, {"code", code}, {"hash", key_id}};
            if (opt.json)
                std::cout << dump(row) << "\n";
            else
                std::cout << actor << " #" << step << "  " << name << "  " << status << "  "
                          << key_id << "\n"
                          << one_line(prompt) << "\n"
                          << printable(code) << "\n\n";
        }
    }
    if (cmd == "scripts") return 0;
    if (cmd == "forge") {
        if (args.size() != 2 || !groups.contains(id))
            throw Error("use kilncode forge <command hash> <plugin name>");
        if (groups.at(id).value("ok", 0) < 1) throw Error("no successful execution to forge");
        forge(cfg, args[1], groups.at(id));
        return 0;
    }
    Json candidates = Json::array();
    for (auto& row : groups)
        if (row.value("count", 0) > 1) candidates.push_back(row);
    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.at("count") > b.at("count"); });
    if (cmd == "candidates")
        print(candidates, opt.json);
    else if (cmd == "stats")
        print({{"sessions", files.size()},
               {"profiles", usage},
               {"tools", tools},
               {"repeated_shell", candidates}},
              true);
    else
        throw Error("unknown history command");
    return 0;
}
}
