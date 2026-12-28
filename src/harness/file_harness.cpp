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
std::string patch(const std::string& name, const Version& a, const Version& b) {
    std::string out = "--- " + (a.present() ? "a/" + name : "/dev/null") + "\n+++ " +
                      (b.present() ? "b/" + name : "/dev/null") + "\n";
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
    while (suffix && suffix < a.text.size() && a.text[a.text.size() - suffix - 1] != '\n')
        --suffix;
    auto add = [&](const std::string& s, char mark) {
        std::istringstream input(
            clip(std::string_view(s).substr(start, s.size() - start - suffix), 3500));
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
    if (fs::exists(target)) return;
    static std::atomic<uint64_t> seq{0};
    const auto tmp =
        dir / (v.hash + "." + std::to_string(getpid()) + "." + std::to_string(++seq) + ".tmp");
    Fd fd(open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd) system_error("archive file version");
    try {
        write_all(fd.get(), v.text);
#ifdef __APPLE__
        fsync(fd.get());
#else
        fdatasync(fd.get());
#endif
        if (::rename(tmp.c_str(), target.c_str()) != 0) {
            if (errno == EEXIST) {
                unlink(tmp.c_str());
                return;
            }
            system_error("commit archived file version");
        }
    } catch (...) {
        unlink(tmp.c_str());
        throw;
    }
}
bool belongs(const Json& row, const std::string& owner) {
    auto actor = row.value("actor", "");
    return owner.empty() || actor == owner || actor.starts_with(owner + "/");
}
bool skip_dir_or_file(std::string_view name) {
    return name == ".git" || name == ".kilncode" || name == ".ssh" || name == ".gnupg" ||
           name == "node_modules" || name == "__pycache__" || name == ".venv" || name == "build" ||
           name.starts_with("build-") || name == "target" || name == "vendor" || name == "dist" ||
           name == "out" || name == ".next" || name == ".gradle" || name == ".cache" ||
           name == ".env" || name.starts_with(".env.");
}
uint64_t file_size_or_zero(const fs::path& path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    return static_cast<uint64_t>(st.st_size);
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

Harness::Harness(const Settings& cfg, std::string actor)
    : cfg_(cfg), files_(cfg.paths.root, cfg.paths.home), actor_(std::move(actor)) {}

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
    v.size = static_cast<uint64_t>(st.st_size);
    if (text_only)
        v.text = files_.load(path);
    else {
        v.text = slurp(file, 64 * 1024 * 1024);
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
        auto is_private = [](const std::string& n) {
            return n == ".git" || n == ".kilncode" || n == ".ssh" || n == ".gnupg" || n == ".env" ||
                   (n.starts_with(".env.") && n != ".env.example");
        };
        std::vector<std::string> dirs, items;
        for (const auto& entry : fs::directory_iterator(full)) {
            auto name = entry.path().filename().string();
            if (is_private(name) || entry.path() == cfg_.paths.home) continue;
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
    return "CAS conflict: " + path + "; last_actor=" + who + "; re-read before editing\n" +
           cfg_.clean(patch(path, a, b));
}

void Harness::journal(const std::string& path, const Version& a, const Version& b,
                      const std::string& via, uint64_t rolled_back_turn,
                      const std::string& rolled_back_owner) {
    if (a.hash == b.hash && a.mode == b.mode) return;
    const bool can_undo =
        a.stored && b.stored && cfg_.clean(a.text) == a.text && cfg_.clean(b.text) == b.text;
    if (can_undo) {
        keep(cfg_.paths.space / "objects", a);
        keep(cfg_.paths.space / "objects", b);
    }
    Json row = {{"actor", actor_},
                {"turn_id", turn_id},
                {"ts_ms", now_ms()},
                {"path", path},
                {"via", via},
                {"before_hash", a.hash},
                {"after_hash", b.hash},
                {"before_mode", a.mode},
                {"after_mode", b.mode},
                {"patch", cfg_.clean(patch(path, a, b))},
                {"reversible", can_undo}};
    if (rolled_back_turn) row["rolled_back_turn"] = rolled_back_turn;
    if (!rolled_back_owner.empty()) row["rolled_back_owner"] = rolled_back_owner;
    cfg_.scrub(row);
    append_line(cfg_.paths.space / "file_journal.jsonl", row);
    if (mutation) mutation(row);
}

Result Harness::replace(const std::string& path, const Version& before, const Version& after,
                        const std::string& via, uint64_t rolled_back_turn,
                        const std::string& rolled_back_owner) {
    if (after.hash == before.hash && after.mode == before.mode) return {"unchanged: " + path};
    if (after.present()) {
        auto verified = snapshot(path, true);
        if (!before.same(verified)) throw Error(conflict(path, before, verified));
        files_.write_checked(path, before.present() ? &before.text : nullptr, after.text);
        if (via == "rollback" && after.mode != verified.mode) {
            Fd file(open((cfg_.paths.root / path).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
            if (!file || fchmod(file.get(), after.mode) < 0) system_error("restore permissions");
        }
    } else
        files_.remove_checked(path, before.text);
    auto current = snapshot(path, true);
    if (current.present())
        remember_seen(path, current);
    else
        forget_seen(path);
    journal(path, before, current, via, rolled_back_turn, rolled_back_owner);
    return {std::string(current.present() ? "Updated " : "Deleted ") + path, "ok", true};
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
        auto pos = before.text.find(old);
        if (pos == old.npos && before.text.find("\r\n") != before.text.npos &&
            old.find("\r\n") == old.npos) {
            auto old_crlf = to_crlf(old);
            pos = before.text.find(old_crlf);
            if (pos != before.text.npos && before.text.find(old_crlf, pos + 1) == before.text.npos) {
                old = std::move(old_crlf);
                if (text.find("\r\n") == text.npos) text = to_crlf(text);
            } else {
                pos = old.npos;
            }
        }
        if (pos == old.npos || before.text.find(old, pos + 1) != old.npos)
            throw Error("old_str must match exactly once");
        text = std::string(before.text).replace(pos, old.size(), text);
    } else if (!before.text.empty() && !args.value("replace_all", false))
        throw Error("existing file requires unique old_str or replace_all=true");
    Version after;
    after.text = std::move(text);
    after.hash = sha256(after.text);
    after.size = after.text.size();
    after.mode = before.mode;
    auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
    return replace(path, before, after, "edit_file");
}

Changes Harness::scan(const Changes* prev) const {
    constexpr size_t kStoreCap = 64 * 1024 * 1024;
    Changes changes;
    auto& root = cfg_.paths.root;
    size_t stored = 0;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied),
         end;
         it != end; ++it) {
        auto rel = it->path().lexically_relative(root).string();
        auto name = it->path().filename().string();
        if (skip_dir_or_file(name) || it->path() == cfg_.paths.home || it->is_symlink()) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file()) continue;
        try {
            struct stat st{};
            if (lstat(it->path().c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (prev) {
                auto found = prev->find(rel);
                if (found != prev->end() && found->second.mtime == mtime(st) &&
                    found->second.size == static_cast<uint64_t>(st.st_size) &&
                    found->second.mode == (st.st_mode & 0777)) {
                    Version reused = found->second;
                    if (reused.stored) {
                        if (stored + reused.text.size() <= kStoreCap) {
                            stored += reused.text.size();
                        } else {
                            reused.stored = false;
                            reused.text.clear();
                        }
                    }
                    changes.emplace(rel, std::move(reused));
                    continue;
                }
            }
            auto v = snapshot(rel, false);
            if (v.stored) {
                if (stored + v.text.size() <= kStoreCap) {
                    stored += v.text.size();
                } else {
                    v.stored = false;
                    v.text.clear();
                }
            }
            if (v.present()) changes.emplace(rel, std::move(v));
        } catch (const std::exception&) {
            continue;
        }
    }
    return changes;
}

Result Harness::track(const std::string& name, const std::function<Result()>& invoke) {
    // Snapshot and attribute changes under a brief journal lock without blocking concurrent edits.
    const auto journal_path = cfg_.paths.space / "file_journal.jsonl";
    uint64_t journal_offset = 0;
    Changes before;
    {
        auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
        journal_offset = file_size_or_zero(journal_path);
        before = scan();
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
        auto concurrent_rows = lines(journal_path, journal_offset);
        std::map<std::string, std::pair<std::string, unsigned>> concurrent;
        for (const auto& row : concurrent_rows) {
            auto p = row.value("path", std::string{});
            if (p.empty()) continue;
            concurrent[p] = {row.value("after_hash", std::string{}),
                             row.value("after_mode", 0644U)};
            // Do not trust prev metadata cache for paths written concurrently during invoke().
            before.erase(p);
        }
        auto after = scan(&before);
        // Re-populate before for paths that were touched concurrently only if we still need diff.
        auto base_for = [&](const std::string& key, const Version& fallback) -> Version {
            auto cit = concurrent.find(key);
            if (cit == concurrent.end()) return fallback;
            return load_archived_version(cfg_.paths, cit->second.first, cit->second.second);
        };
        for (auto& [key, old] : before) {
            auto it = after.find(key);
            if (it == after.end()) {
                journal(key, old, {}, name);
            } else if (!old.same(it->second) || old.mode != it->second.mode) {
                journal(key, old, it->second, name);
            }
        }
        for (auto& [key, now] : after) {
            auto cit = concurrent.find(key);
            if (cit != concurrent.end()) {
                if (cit->second.first == now.hash && cit->second.second == now.mode) continue;
                journal(key, base_for(key, {}), now, name);
                continue;
            }
            if (!before.contains(key)) journal(key, {}, now, name);
        }
        for (auto& [key, state] : concurrent) {
            if (!state.first.empty() && !after.contains(key)) {
                journal(key, load_archived_version(cfg_.paths, state.first, state.second), {},
                        name);
            }
        }
    }
    if (failure) std::rethrow_exception(failure);
    return result;
}

Json journal_view(const Paths& p, const std::string& owner, size_t limit) {
    auto rows = lines(p.space / "file_journal.jsonl");
    Json filtered = Json::array();
    for (auto it = rows.rbegin(); it != rows.rend() && filtered.size() < limit; ++it)
        if (belongs(*it, owner)) filtered.push_back(*it);
    std::reverse(filtered.begin(), filtered.end());
    return filtered;
}

Result Harness::rollback(const std::string& owner, uint64_t turn) {
    auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
    auto rows = journal_view(cfg_.paths, owner, SIZE_MAX);
    if (rows.empty()) throw Error("no journal entries for " + owner);
    if (!turn) {
        std::set<uint64_t> undone;
        for (const auto& row : lines(cfg_.paths.space / "file_journal.jsonl")) {
            if (row.value("via", "") != "rollback") continue;
            if (row.value("rolled_back_owner", "") == owner) {
                if (row.contains("rolled_back_turn"))
                    undone.insert(row.at("rolled_back_turn").get<uint64_t>());
                undone.insert(row.at("turn_id").get<uint64_t>());
            }
        }
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
            if (it->value("via", "") == "rollback") continue;
            auto candidate = it->at("turn_id").get<uint64_t>();
            if (!undone.contains(candidate)) {
                turn = candidate;
                break;
            }
        }
        if (!turn) throw Error("no reversible turns remaining for " + owner);
    }
    Changes original, targets;
    for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
        if (it->at("turn_id") != turn) continue;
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
    if (targets.empty()) throw Error("turn not found in file journal");
    for (auto& [path, v] : targets)
        replace(path, original.at(path), v, "rollback", turn, owner);
    return {"rolled back " + std::to_string(targets.size()) + " files", "ok", true};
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
        auto probe = lock_file(cfg_.paths.run / (id + ".lock"), LOCK_EX | LOCK_NB);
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
