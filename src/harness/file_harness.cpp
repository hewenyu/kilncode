#include "harness/harness.hpp"
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <fnmatch.h>
#include <sstream>
#include <sys/file.h>

namespace kilncode {
namespace {
int64_t mtime(const struct stat& st) {
#ifdef __APPLE__
    auto t = st.st_mtimespec;
#else
    auto t = st.st_mtim;
#endif
    return int64_t(t.tv_sec) * 1000000000LL + t.tv_nsec;
}
int64_t ctime_ns(const struct stat& st) {
#ifdef __APPLE__
    auto t = st.st_ctimespec;
#else
    auto t = st.st_ctim;
#endif
    return int64_t(t.tv_sec) * 1000000000LL + t.tv_nsec;
}
mode_t probe_create_mode(const fs::path& run_dir) {
    auto probe = run_dir / (".kiln-mode-" + new_id());
    Fd fd(open(probe.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0644));
    if (!fd) return 0644;
    struct stat st{};
    mode_t mode = 0644;
    if (fstat(fd.get(), &st) == 0) mode = st.st_mode & 0777;
    unlink(probe.c_str());
    return mode;
}
std::string patch(const std::string& name, const Version& a, const Version& b,
                  const std::function<std::string(std::string)>& clean = {}) {
    std::string out = "--- " + (a.present() ? "a/" + name : "/dev/null") + "\n+++ " +
                      (b.present() ? "b/" + name : "/dev/null") + "\n";
    if (a.hash == "unknown" || b.hash == "unknown") return out + "[file version unavailable]";
    if (!a.stored || !b.stored) return out + "[binary or oversized change]";
    size_t start = 0;
    while (start < std::min(a.text.size(), b.text.size()) && a.text[start] == b.text[start])
        ++start;
    while (start > 0 && a.text[start - 1] != '\n')
        --start;
    auto line = 1 + std::count(a.text.begin(), a.text.begin() + start, '\n');
    out += "@@ -" + std::to_string(line) + " +" + std::to_string(line) + " @@\n";
    size_t suffix = 0;
    while (suffix < std::min(a.text.size(), b.text.size()) - start &&
           a.text[a.text.size() - suffix - 1] == b.text[b.text.size() - suffix - 1])
        ++suffix;
    while (suffix && ((suffix < a.text.size() && a.text[a.text.size() - suffix - 1] != '\n') ||
                      (suffix < b.text.size() && b.text[b.text.size() - suffix - 1] != '\n')))
        --suffix;
    auto add = [&](const std::string& s, char mark) {
        std::string slice = s.substr(start, s.size() - start - suffix);
        if (clean) slice = clean(std::move(slice));
        std::istringstream input(clip(slice, 3500));
        std::string l;
        while (std::getline(input, l))
            out += mark + l + "\n";
    };
    add(a.text, '-');
    add(b.text, '+');
    return out;
}
void keep(const fs::path& dir, const Version& v) {
    if (!v.stored || !v.present()) return;
    const auto target = dir / v.hash;
    if (fs::exists(target)) {
        if (slurp(target) != v.text) throw Error("damaged archive: " + v.hash);
        return;
    }
    static std::atomic<uint64_t> seq{0};
    const auto tmp =
        dir / (v.hash + "." + std::to_string(getpid()) + "." + std::to_string(++seq) + ".tmp");
    Fd fd(open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd) system_error("archive file version");
    try {
        write_all(fd.get(), v.text);
#ifdef __APPLE__
        if (fsync(fd.get()) < 0) system_error("sync archived version");
#else
        if (fdatasync(fd.get()) < 0) system_error("sync archived version");
#endif
        if (::rename(tmp.c_str(), target.c_str()) != 0) {
            if (errno == EEXIST) {
                unlink(tmp.c_str());
                return;
            }
            system_error("commit archived file version");
        }
        sync_parent(target);
    } catch (...) {
        unlink(tmp.c_str());
        throw;
    }
}
std::string current_session(const Paths& paths, const std::string& owner) {
    auto id = owner.substr(0, owner.find('/'));
    check_id(id);
    return load_json(paths.meta(id)).value("session_id", "");
}
bool belongs(const Json& row, const std::string& owner, const std::string& session) {
    if (owner.empty()) return true;
    if (row.value("session_id", "") != session) return false;
    auto actor = row.value("actor", "");
    return actor == owner || actor.starts_with(owner + "/");
}

// journal.lock serializes managed replacements. One pending row suffices even
// when many actors share the workspace. Recovery never writes workspace files.
void recover_pending(const Paths& paths) {
    const auto pending = paths.space / "file_journal.pending";
    if (!fs::exists(pending)) return;
    auto intent = load_json(pending);
    auto& row = intent.at("change");
    auto offset = intent.at("offset").get<uint64_t>();
    const auto journal = paths.space / "file_journal.jsonl";
    if (complete_lines_size(journal) < offset) throw Error("pending journal prefix is missing");
    auto committed = lines(journal, offset, 1);
    if (!committed.empty()) {
        if (committed.front() != row) throw Error("pending journal offset has another record");
    } else {
        Files files(paths.root, paths.home);
        auto path = files.checked(row.at("path").get<std::string>());
        std::string hash;
        unsigned mode = 0644;
        struct stat st{};
        if (lstat((paths.root / path).c_str(), &st) == 0) {
            if (!S_ISREG(st.st_mode))
                hash = "non-regular";
            else {
                hash = sha256(files.load(path));
                mode = st.st_mode & 0777;
            }
        } else if (errno != ENOENT)
            system_error("inspect pending edit");
        if (row.at("after_hash") == hash && row.at("after_mode") == mode)
            append_line(journal, row, true);
        else if (row.at("before_hash") != hash || row.at("before_mode") != mode)
            throw Error("pending change conflicts with current file: " + path.string());
    }
    fs::remove(pending);
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return out;
}

bool skip_dir_or_file(std::string_view name) {
    if (is_private_name(name)) return true;
    auto lower = lower_ascii(name);
    return lower == ".ds_store" || lower == "node_modules" || lower == "__pycache__" ||
           lower == ".venv" || lower == "build" || lower.starts_with("build-") ||
           lower == "target" || lower == "vendor" || lower == "dist" || lower == "out" ||
           lower == ".next" || lower == ".gradle" || lower == ".cache";
}
bool has_skipped_component(const fs::path& rel) {
    for (const auto& part : rel)
        if (skip_dir_or_file(part.string())) return true;
    return false;
}
Version load_archived_version(const Paths& paths, const std::string& hash, unsigned mode) {
    Version v;
    v.hash = hash;
    v.mode = mode;
    if (hash.empty()) return v;
    auto obj = paths.space / "objects" / hash;
    if (hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos &&
        fs::exists(obj)) {
        v.text = slurp(obj, 1024 * 1024);
        v.size = v.text.size();
        v.stored = (sha256(v.text) == hash);
        if (!v.stored) v.text.clear();
    } else {
        v.stored = false;
    }
    return v;
}
} // namespace

Harness::Harness(const Settings& cfg, std::string actor, std::string session)
    : cfg_(cfg), files_(cfg.paths.root, cfg.paths.home), actor_(std::move(actor)),
      session_id(std::move(session)) {}

void Harness::remember_seen(const std::string& path, Version v) {
    constexpr size_t kSeenCap = 256;
    auto pos = seen_pos_.find(path);
    if (pos != seen_pos_.end()) {
        seen_order_.erase(pos->second);
        seen_pos_.erase(pos);
    }
    seen_order_.push_back(path);
    seen_pos_[path] = std::prev(seen_order_.end());
    seen_[path] = std::move(v);
    while (seen_order_.size() > kSeenCap) {
        auto oldest = seen_order_.front();
        seen_order_.pop_front();
        seen_pos_.erase(oldest);
        seen_.erase(oldest);
    }
}

void Harness::forget_seen(const std::string& path) {
    auto pos = seen_pos_.find(path);
    if (pos != seen_pos_.end()) {
        seen_order_.erase(pos->second);
        seen_pos_.erase(pos);
    }
    seen_.erase(path);
}

std::string Harness::checked(const std::string& path) const {
    auto rel = files_.checked(path).string();
    if (rel == "." || rel.find_first_of("\r\n") != rel.npos)
        throw Error("expected a relative file path");
    return rel;
}

fs::path Harness::checked_read_target(const Json& raw) const {
    if (!raw.is_string()) throw Error("expected a relative file path");
    auto s = raw.get<std::string>();
    if (s.find_first_of("\r\n") != s.npos) throw Error("expected a relative file path");
    return files_.checked(s);
}

Version Harness::snapshot(const std::string& path, bool text_only) const {
    auto file = cfg_.paths.root / path;
    struct stat st{};
    if (lstat(file.c_str(), &st) != 0) {
        if (errno == ENOENT) return {};
        system_error("stat " + path);
    }
    if (!S_ISREG(st.st_mode)) throw Error("expected a regular file");
    Version v;
    v.mode = st.st_mode & 0777;
    v.mtime = mtime(st);
    v.ctime = ctime_ns(st);
    v.ino = static_cast<uint64_t>(st.st_ino);
    v.size = static_cast<uint64_t>(st.st_size);
    if (text_only)
        v.text = files_.load(path);
    else {
        v.text = files_.load_raw(path, 64 * 1024 * 1024);
        v.stored = v.text.size() <= 1024 * 1024 && v.text.find('\0') == v.text.npos &&
                   cfg_.clean(v.text) == v.text;
    }
    v.hash = sha256(v.text);
    if (!v.stored) v.text.clear();
    return v;
}

std::string Harness::read(const Json& args) {
    auto raw = args.at("path").get<std::string>();
    if (raw.find_first_of("\r\n") != raw.npos) throw Error("expected a relative file path");
    auto rel_path = files_.checked(raw);
    auto rel = rel_path.string();
    auto full = cfg_.paths.root / rel_path;
    struct stat st{};
    if (lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        std::vector<std::string> dirs, items;
        for (const auto& entry : fs::directory_iterator(full)) {
            auto name = entry.path().filename().string();
            if (is_private_name(name) || entry.path() == cfg_.paths.home) continue;
            struct stat est{};
            if (lstat(entry.path().c_str(), &est) != 0) continue;
            if (S_ISDIR(est.st_mode))
                dirs.push_back(name + "/");
            else if (S_ISLNK(est.st_mode))
                items.push_back(name + "@");
            else if (S_ISREG(est.st_mode))
                items.push_back(name + " (" + std::to_string(est.st_size) + " B)");
            else
                items.push_back(name);
        }
        std::sort(dirs.begin(), dirs.end());
        std::sort(items.begin(), items.end());
        std::string listing;
        for (const auto& d : dirs)
            listing += d + "\n";
        for (const auto& f : items)
            listing += f + "\n";
        return listing.empty() ? "(empty directory)" : Files::numbered(listing, args);
    }
    auto path = checked(raw);
    auto v = snapshot(path, true);
    if (!v.present()) {
        forget_seen(path);
        throw Error("file not found: " + path);
    }
    auto text = Files::numbered(v.text, args);
    if (!snapshot(path, true).same(v)) throw Error("file changed while reading; retry read_file");
    remember_seen(path, std::move(v));
    return text;
}

std::string Harness::conflict(const std::string& path, const Version& a, const Version& b) const {
    auto history = lines(cfg_.paths.space / "file_journal.jsonl");
    std::string who = "external/unknown";
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        if (it->at("path") != path) continue;
        if (it->at("after_hash") == b.hash) who = it->at("actor");
        break;
    }
    auto clean = [this](std::string s) { return cfg_.clean(std::move(s)); };
    return "CAS conflict: " + path + "; last_actor=" + who + "; re-read before editing\n" +
           cfg_.clean(patch(path, a, b, clean));
}

Json Harness::prepare(const std::string& path, const Version& a, const Version& b,
                      const std::string& via) const {
    const bool can_undo =
        a.stored && b.stored && cfg_.clean(a.text) == a.text && cfg_.clean(b.text) == b.text;
    if (can_undo) {
        keep(cfg_.paths.space / "objects", a);
        keep(cfg_.paths.space / "objects", b);
    }
    auto clean = [this](std::string s) { return cfg_.clean(std::move(s)); };
    Json row = {{"actor", actor_},
                {"session_id", session_id},
                {"turn_id", turn_id},
                {"ts_ms", now_ms()},
                {"path", path},
                {"via", via},
                {"before_hash", a.hash},
                {"after_hash", b.hash},
                {"before_mode", a.mode},
                {"after_mode", b.mode},
                {"patch", cfg_.clean(patch(path, a, b, clean))},
                {"reversible", can_undo}};
    cfg_.scrub(row);
    return row;
}

void Harness::journal(const std::string& path, const Version& a, const Version& b,
                      const std::string& via) {
    if (a.hash != "unknown" && a.hash == b.hash && a.mode == b.mode) return;
    auto row = prepare(path, a, b, via);
    append_line(cfg_.paths.space / "file_journal.jsonl", row);
    if (mutation) mutation(row);
}

Result Harness::replace(const std::string& path, const Version& before, const Version& after,
                        const std::string& via, uint64_t rolled_back_turn,
                        const std::string& rolled_back_owner) {
    const bool unchanged = after.hash == before.hash && after.mode == before.mode;
    if (unchanged && !rolled_back_turn) return {"unchanged: " + path};
    const auto pending = cfg_.paths.space / "file_journal.pending";
    const auto journal = cfg_.paths.space / "file_journal.jsonl";
    auto verified = snapshot(path, true);
    if (!before.same(verified) || before.mode != verified.mode)
        throw Error(conflict(path, before, verified));

    // Compute exact final mode before archiving pending WAL intent to avoid umask mismatch or fchmod windows.
    Version target = after;
    std::optional<mode_t> write_mode;
    if (after.present()) {
        mode_t mode = (!before.present() && via != "rollback") ? probe_create_mode(cfg_.paths.run)
                                                               : static_cast<mode_t>(after.mode);
        target.mode = mode;
        write_mode = mode;
    }
    // Archive and persist the intended change before touching the working file.
    auto row = prepare(path, before, target, via);
    if (rolled_back_turn) {
        row["rolled_back_turn"] = rolled_back_turn;
        row["rolled_back_owner"] = rolled_back_owner;
        if (unchanged) {
            // A create/delete pair still completes this path in the target turn.
            row["unchanged"] = true;
            append_line(journal, row, true);
            return {"unchanged: " + path};
        }
    }
    auto offset = complete_lines_size(journal);
    atomic_json(pending, {{"offset", offset}, {"change", row}}, true);
    std::error_code cleanup;
    try {
        if (target.present())
            cleanup = files_.write_checked(path, before.present() ? &before.text : nullptr,
                                           target.text, write_mode);
        else
            files_.remove_checked(path, before.text);
    } catch (...) {
        fs::remove(pending);
        throw;
    }
    try {
        auto current = snapshot(path, true);
        if (current.hash != target.hash) throw Error("file changed during replacement");
        if (current.present())
            remember_seen(path, current);
        else
            forget_seen(path);
        if (current.mode != target.mode) {
            row["after_mode"] = current.mode;
            atomic_json(pending, {{"offset", offset}, {"change", row}}, true);
        }
        append_line(journal, row, true);
        fs::remove(pending);
    } catch (const std::exception& e) {
        return {"File changed, journal pending for " + path + ": " + e.what(), "error", true};
    }
    try {
        if (mutation) mutation(row);
    } catch (const Cancelled&) {
        throw;
    } catch (const std::exception& e) {
        return {"File journaled, session update failed for " + path + ": " + e.what(),
                "error", true};
    }
    if (cleanup)
        return {"Created " + path + ", temporary link cleanup failed: " + cleanup.message(),
                "error", true};
    return {std::string(target.present() ? "Updated " : "Deleted ") + path, "ok", true};
}

Result Harness::edit(const Json& args) {
    auto path = checked(args.at("path").get<std::string>());
    auto guard = lock_file(cfg_.paths.run / "leases" / (sha256(path) + ".lock"), LOCK_EX, pump);
    auto before = snapshot(path, true);
    auto it = seen_.find(path);
    if (it != seen_.end() && !it->second.same(before))
        throw Error(conflict(path, it->second, before));
    if (before.present() && it == seen_.end())
        throw Error("read_file required before editing " + path);
    if (args.value("delete", false)) {
        if (!before.present()) throw Error("file not found: " + path);
        auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
        recover_pending(cfg_.paths);
        return replace(path, before, {}, "edit_file");
    }
    std::string old = args.value("old_str", "");
    if (!args.contains("new_str")) throw Error("new_str is required unless deleting a file");
    auto text = args.at("new_str").get<std::string>();
    if (!before.present()) {
        if (!old.empty()) throw Error("file not found: " + path);
    } else if (!old.empty()) {
        auto to_crlf = [](std::string_view src) {
            std::string out;
            out.reserve(src.size() + 16);
            for (size_t i = 0; i < src.size(); ++i) {
                if (src[i] == '\n' && (i == 0 || src[i - 1] != '\r')) out.push_back('\r');
                out.push_back(src[i]);
            }
            return out;
        };
        const bool is_crlf = before.text.find("\r\n") != before.text.npos;
        auto pos = before.text.find(old);
        if (pos == old.npos && is_crlf && old.find("\r\n") == old.npos) {
            auto old_crlf = to_crlf(old);
            pos = before.text.find(old_crlf);
            if (pos != before.text.npos && before.text.find(old_crlf, pos + 1) == before.text.npos) {
                old = std::move(old_crlf);
            } else {
                pos = old.npos;
            }
        }
        if (pos == old.npos || before.text.find(old, pos + 1) != old.npos)
            throw Error("old_str must match exactly once");
        if (is_crlf && text.find("\r\n") == text.npos && text.find('\n') != text.npos)
            text = to_crlf(text);
        text = std::string(before.text).replace(pos, old.size(), text);
    } else if (!before.text.empty() && !args.value("replace_all", false))
        throw Error("existing file requires unique old_str or replace_all=true");
    Version after;
    after.text = std::move(text);
    after.hash = sha256(after.text);
    after.size = after.text.size();
    after.mode = before.mode;
    auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
    recover_pending(cfg_.paths);
    return replace(path, before, after, "edit_file");
}

Changes Harness::scan(std::map<fs::path, bool>& nonfiles, const Changes* prev) const {
    constexpr size_t kStoreCap = 64 * 1024 * 1024;
    Changes changes;
    auto& root = cfg_.paths.root;
    size_t stored = 0;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied),
         end;
         it != end; ++it) {
        auto rel = it->path().lexically_relative(root).string();
        auto name = it->path().filename().string();
        if (skip_dir_or_file(name) || it->path() == cfg_.paths.home) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_symlink() || !it->is_regular_file()) {
            // Every non-file occupies its own path. Opaque entries also hide
            // descendants. Keep that information even if the second scan can enter.
            if (it->is_symlink() || !it->is_directory() ||
                access(it->path().c_str(), R_OK | X_OK) != 0) {
                nonfiles[rel] = true;
                it.disable_recursion_pending();
            } else
                nonfiles.try_emplace(rel, false);
            continue;
        }
        struct stat st{};
        const bool known = lstat(it->path().c_str(), &st) == 0;
        if (known && !S_ISREG(st.st_mode)) continue;
        Version v;
        if (prev && known) {
            auto found = prev->find(rel);
            if (found != prev->end() && found->second.mtime == mtime(st) &&
                found->second.ctime == ctime_ns(st) &&
                found->second.ino == static_cast<uint64_t>(st.st_ino) &&
                found->second.size == static_cast<uint64_t>(st.st_size) &&
                found->second.mode == (st.st_mode & 0777))
                v = found->second;
        }
        if (!v.present()) {
            try {
                v = snapshot(rel, false);
            } catch (const Error&) {
                // An empty hash means absent. Keep unreadable or oversized entries
                // in the diff so a later readable version cannot be undone as a creation.
                v.hash = "unknown";
                v.stored = false;
                v.mtime = mtime(st);
                v.ctime = ctime_ns(st);
                v.ino = static_cast<uint64_t>(st.st_ino);
                v.size = static_cast<uint64_t>(st.st_size);
                v.mode = st.st_mode & 0777;
            }
        }
        if (!v.present()) continue;
        if (stored + v.text.size() <= kStoreCap)
            stored += v.text.size();
        else {
            v.stored = false;
            v.text.clear();
        }
        changes.emplace(rel, std::move(v));
    }
    return changes;
}

Result Harness::track(const std::string& name, const std::function<Result()>& invoke) {
    // Overlapping scans cannot identify which process wrote a path. Serialize
    // scan-based tools only. Managed edits still journal while invoke() runs.
    auto scan_lock = lock_file(cfg_.paths.run / "leases" / "scan.lock", LOCK_EX, pump);
    const auto journal_path = cfg_.paths.space / "file_journal.jsonl";
    uint64_t journal_offset = 0;
    Changes before;
    std::map<fs::path, bool> nonfiles;
    {
        auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
        recover_pending(cfg_.paths);
        journal_offset = complete_lines_size(journal_path);
        before = scan(nonfiles);
    }
    Result result;
    std::exception_ptr failure;
    try {
        result = invoke();
    } catch (...) {
        failure = std::current_exception();
    }
    {
        auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
        recover_pending(cfg_.paths);
        auto concurrent_rows = lines(journal_path, journal_offset);
        std::map<std::string, std::pair<std::string, unsigned>> concurrent;
        for (const auto& row : concurrent_rows) {
            if (row.value("unchanged", false)) continue;
            auto p = row.value("path", std::string{});
            if (p.empty()) continue;
            concurrent[p] = {row.value("after_hash", std::string{}),
                             row.value("after_mode", 0644U)};
            // Do not trust prev metadata cache for paths written concurrently during invoke().
            before.erase(p);
        }
        auto after = scan(nonfiles, &before);
        auto missing = [&](const std::string& key) {
            Version v;
            for (fs::path p = key; p.has_filename(); p = p.parent_path()) {
                auto it = nonfiles.find(p);
                if (it != nonfiles.end() && (p == key || it->second)) {
                    v.hash = "unknown";
                    v.stored = false;
                    break;
                }
            }
            return v;
        };
        for (auto& [key, old] : before) {
            auto it = after.find(key);
            if (it == after.end()) {
                journal(key, old, missing(key), name);
            } else if (!old.same(it->second) || old.mode != it->second.mode ||
                       old.size != it->second.size) {
                journal(key, old, it->second, name);
            }
        }
        for (auto& [key, now] : after) {
            auto cit = concurrent.find(key);
            if (cit != concurrent.end()) {
                if (cit->second.first == now.hash && cit->second.second == now.mode) continue;
                const auto& [hash, mode] = cit->second;
                journal(key, load_archived_version(cfg_.paths, hash, mode), now, name);
                continue;
            }
            if (!before.contains(key)) journal(key, missing(key), now, name);
        }
        for (auto& [key, state] : concurrent) {
            if (!state.first.empty() && !after.contains(key)) {
                if (has_skipped_component(key)) continue;
                journal(key, load_archived_version(cfg_.paths, state.first, state.second),
                        missing(key), name);
            }
        }
    }
    if (failure) std::rethrow_exception(failure);
    return result;
}

Json journal_view(const Paths& p, const std::string& owner, size_t limit) {
    if (fs::exists(p.space / "file_journal.pending")) {
        auto jlock = lock_file(p.run / "leases" / "journal.lock", LOCK_EX);
        recover_pending(p);
    }
    auto session = owner.empty() ? std::string{} : current_session(p, owner);
    auto rows = lines(p.space / "file_journal.jsonl");
    Json filtered = Json::array();
    for (auto it = rows.rbegin(); it != rows.rend() && filtered.size() < limit; ++it)
        if (belongs(*it, owner, session)) filtered.push_back(*it);
    std::reverse(filtered.begin(), filtered.end());
    return filtered;
}

Result Harness::rollback(const std::string& owner, uint64_t turn) {
    auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
    recover_pending(cfg_.paths);
    const auto session = current_session(cfg_.paths, owner);
    if (session.empty() || (!session_id.empty() && session_id != session))
        throw Error("cannot verify session for " + owner + "; inspect kilncode journal --json");
    session_id = session;
    auto rows = lines(cfg_.paths.space / "file_journal.jsonl");
    // Each committed rollback row completes exactly one path. A retry after
    // an interruption must neither overwrite that path nor skip its siblings.
    std::map<uint64_t, std::set<std::string>> undone;
    for (const auto& row : rows)
        if (row.value("session_id", "") == session && row.value("rolled_back_owner", "") == owner)
            undone[row.at("rolled_back_turn").get<uint64_t>()].insert(row.at("path").get<std::string>());
    Changes original, targets;
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
        if (!belongs(*it, owner, session) || it->contains("rolled_back_turn")) continue;
        auto candidate = it->at("turn_id").get<uint64_t>();
        if (!candidate || (turn && candidate != turn)) continue;
        auto done = undone.find(candidate);
        if (done != undone.end() && done->second.contains(it->at("path").get<std::string>()))
            continue;
        if (!turn) turn = candidate;
        auto path = checked(it->at("path"));
        if (!it->at("reversible").get<bool>()) throw Error("entry is not reversible: " + path);
        if (!original.contains(path)) original[path] = snapshot(path, true);
        auto& current = targets.contains(path) ? targets.at(path) : original.at(path);
        if (it->at("after_hash") != current.hash || it->at("after_mode") != current.mode)
            throw Error("rollback CAS conflict: " + path + " was changed by another operation");
        Version version;
        version.hash = it->at("before_hash");
        version.mode = it->at("before_mode");
        if (version.present()) {
            if (version.hash.size() != 64 ||
                version.hash.find_first_not_of("0123456789abcdef") != version.hash.npos)
                throw Error("invalid journal hash");
            version.text = slurp(cfg_.paths.space / "objects" / version.hash);
            version.size = version.text.size();
            if (sha256(version.text) != version.hash) throw Error("damaged archive: " + path);
        }
        targets[path] = std::move(version);
    }
    if (!turn) throw Error("no reversible turns remaining for " + owner);
    if (targets.empty()) {
        if (undone.contains(turn)) throw Error("turn already rolled back");
        throw Error("turn not found in file journal");
    }
    size_t changed = 0;
    for (auto& [path, v] : targets) {
        try {
            auto result = replace(path, original.at(path), v, "rollback", turn, owner);
            if (result.status != "ok") throw Error(result.content);
            if (result.changed) ++changed;
        } catch (const Cancelled&) {
            throw;
        } catch (const std::exception& e) {
            throw Error("rollback incomplete at " + path + ". Retry turn " + std::to_string(turn) +
                        " after resolving: " + e.what());
        }
    }
    auto count = "rolled back " + std::to_string(changed) + " files";
    if (changed < targets.size())
        count += " (" + std::to_string(targets.size() - changed) + " unchanged)";
    return {count, "ok", changed != 0};
}

std::string Harness::territory(const std::string& path) const {
    std::string warning;
    for (auto& f : fs::directory_iterator(cfg_.paths.run)) {
        if (!f.path().string().ends_with(".meta.json")) continue;
        auto meta = load_json(f.path());
        auto id = meta.value("corps_id", "");
        auto pid = meta.value("pid", 0);
        if (id.empty() || id == actor_ || actor_.starts_with(id + "/") ||
            !meta.value("online", false))
            continue;
        auto probe = lock_file(cfg_.paths.run / (id + ".lock"), LOCK_SH | LOCK_NB);
        if (probe || pid <= 0 || (kill(pid, 0) != 0 && errno != EPERM)) continue;
        for (auto& claim : meta.value("territory", Json::array())) {
            auto pat = claim.get<std::string>();
            if (pat == "." || path == pat || path.starts_with(pat + "/") ||
                fnmatch(pat.c_str(), path.c_str(), 0) == 0) {
                warning += "Territory: " + path + " belongs to " + id +
                           ". Coordinate before further changes.\n";
                break;
            }
        }
    }
    return warning;
}
} // namespace kilncode
