#include "harness/harness.hpp"
#include <algorithm>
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
        std::string line;
        while (std::getline(input, line))
            out += mark + line + "\n";
    };
    add(a.text, '-');
    add(b.text, '+');
    return out;
}
void keep(const fs::path& dir, const Version& v) {
    if (!v.stored || !v.present()) return;
    Fd fd(open((dir / v.hash).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd) {
        if (errno == EEXIST) return;
        system_error("archive file version");
    }
    write_all(fd.get(), v.text);
}
bool belongs(const Json& row, const std::string& owner) {
    auto actor = row.value("actor", "");
    return owner.empty() || actor == owner || actor.starts_with(owner + "/");
}
}

Harness::Harness(const Settings& cfg, std::string actor)
    : cfg_(cfg), files_(cfg.paths.root, cfg.paths.home), actor_(std::move(actor)) {}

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
    auto path = checked(args.at("path").get<std::string>());
    auto v = snapshot(path, true);
    if (!v.present()) {
        seen_[path] = v;
        throw Error("file not found: " + path);
    }
    auto text = Files::numbered(v.text, args);
    if (!snapshot(path, true).same(v)) throw Error("file changed while reading; retry read_file");
    if (seen_.size() >= 64) seen_.erase(seen_.begin());
    seen_[path] = std::move(v);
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
                      const std::string& via) {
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
    cfg_.scrub(row);
    append_line(cfg_.paths.space / "file_journal.jsonl", row);
    if (mutation) mutation(row);
}

Result Harness::replace(const std::string& path, const Version& before, const Version& after,
                        const std::string& via) {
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
        seen_[path] = current;
    else
        seen_.erase(path);
    journal(path, before, current, via);
    return {std::string(current.present() ? "Updated " : "Deleted ") + path, "ok", true};
}

Result Harness::edit(const Json& args) {
    auto path = checked(args.at("path").get<std::string>());
    auto shared = lock_file(cfg_.paths.run / "leases" / "mutations.lock", LOCK_SH, pump);
    auto guard = lock_file(cfg_.paths.run / "leases" / (sha256(path) + ".lock"), LOCK_EX, pump);
    auto before = snapshot(path, true);
    auto it = seen_.find(path);
    if (it != seen_.end() && !it->second.same(before))
        throw Error(conflict(path, it->second, before));
    if (before.present() && it == seen_.end())
        throw Error("read_file required before editing " + path);
    if (args.value("delete", false)) {
        if (!before.present()) throw Error("file not found: " + path);
        return replace(path, before, {}, "edit_file");
    }
    std::string old = args.value("old_str", "");
    if (!args.contains("new_str")) throw Error("new_str is required unless deleting a file");
    auto& value = args.at("new_str");
    auto text = value.get<std::string>();
    if (!before.present()) {
        if (!old.empty()) throw Error("file not found: " + path);
    } else if (!old.empty()) {
        auto pos = before.text.find(old);
        if (pos == old.npos || before.text.find(old, pos + 1) != old.npos)
            throw Error("old_str must match exactly once");
        text = std::string(before.text).replace(pos, old.size(), text);
    } else if (!before.text.empty() && !args.value("replace_all", false))
        throw Error("existing file requires unique old_str or replace_all=true");
    Version after;
    after.text = std::move(text);
    after.hash = sha256(after.text);
    after.mode = before.mode;
    return replace(path, before, after, "edit_file");
}

Changes Harness::scan() const {
    Changes changes;
    auto& root = cfg_.paths.root;
    size_t stored = 0;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied),
         end;
         it != end; ++it) {
        auto rel = it->path().lexically_relative(root).string();
        auto name = it->path().filename().string();
        if (name == ".git" || name == ".kilncode" || name == ".ssh" || name == ".gnupg" ||
            name == "node_modules" || name == "__pycache__" || name == ".venv" || name == "build" ||
            name.starts_with("build-") || name == ".env" || name.starts_with(".env.") ||
            it->path() == cfg_.paths.home || it->is_symlink()) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file()) continue;
        try {
            auto v = snapshot(rel, false);
            stored += v.text.size();
            if (stored > 64 * 1024 * 1024) {
                v.stored = false;
                v.text.clear();
            }
            if (v.present()) changes.emplace(rel, std::move(v));
        } catch (const std::exception&) {
            continue;
        }
    }
    return changes;
}

Result Harness::track(const std::string& name, const std::function<Result()>& invoke) {
    // Serialise only the measured mutation interval, never network calls or user approval.
    auto guard = lock_file(cfg_.paths.run / "leases" / "mutations.lock", LOCK_EX, pump);
    auto before = scan();
    Result result;
    std::exception_ptr failure;
    try {
        result = invoke();
    } catch (...) {
        failure = std::current_exception();
    }
    auto after = scan();
    for (auto& [key, old] : before) {
        auto it = after.find(key);
        if (it == after.end())
            journal(key, old, {}, name);
        else if (!old.same(it->second) || old.mode != it->second.mode)
            journal(key, old, it->second, name);
    }
    for (auto& [key, now] : after)
        if (!before.contains(key)) journal(key, {}, now, name);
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
    auto guard = lock_file(cfg_.paths.run / "leases" / "mutations.lock", LOCK_EX, pump);
    auto rows = journal_view(cfg_.paths, owner, SIZE_MAX);
    if (rows.empty()) throw Error("no journal entries for " + owner);
    if (!turn) turn = rows.back().at("turn_id");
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
            if (sha256(version.text) != version.hash) throw Error("damaged archive: " + path);
        }
        targets[path] = std::move(version);
    }
    if (targets.empty()) throw Error("turn not found in file journal");
    for (auto& [path, v] : targets)
        replace(path, original.at(path), v, "rollback");
    return {"rolled back " + std::to_string(targets.size()) + " files", "ok", true};
}
std::string Harness::territory(const std::string& path) const {
    std::string warning;
    for (auto& f : fs::directory_iterator(cfg_.paths.run)) {
        if (!f.path().string().ends_with(".meta.json")) continue;
        auto meta = load_json(f.path());
        auto id = meta.value("corps_id", "");
        if (id.empty() || id == actor_ || actor_.starts_with(id + "/") ||
            !meta.value("online", false))
            continue;
        for (auto& claim : meta.value("territory", Json::array())) {
            if (fnmatch(claim.get<std::string>().c_str(), path.c_str(), 0) == 0) {
                warning += "Territory: " + path + " belongs to " + id +
                           ". Coordinate before further changes.\n";
                break;
            }
        }
    }
    return warning;
}
}
