#include "harness/harness.hpp"
#include <algorithm>
#include <atomic>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <sys/file.h>
#include <time.h>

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
int64_t wall_now_ns() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return now_ms() * 1000000LL;
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return out;
}
Fd lock_file_uninterruptible(const fs::path& path) {
    Fd fd(open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!fd) system_error("open lock " + path.string());
    while (flock(fd.get(), LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        system_error("lock " + path.string());
    }
    return fd;
}
struct PreserveSignals {
    sig_atomic_t saved_int = 0;
    sig_atomic_t saved_term = 0;
    PreserveSignals() {
        saved_int = interrupted;
        saved_term = terminating;
        interrupted = 0;
        terminating = 0;
    }
    ~PreserveSignals() {
        if (saved_int) interrupted = saved_int;
        if (saved_term) terminating = saved_term;
    }
};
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
    fs::path tmp;
    Fd fd;
    for (int attempt = 0; attempt < 32; ++attempt) {
        tmp = dir / (v.hash + "." + std::to_string(getpid()) + "." + std::to_string(++seq) + "." +
                     std::to_string(std::random_device{}()) + ".tmp");
        fd = Fd(open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (fd) break;
        if (errno != EEXIST) system_error("archive file version");
    }
    if (!fd) system_error("archive file version");
    try {
        write_all(fd.get(), v.text);
#ifdef __APPLE__
        if (fsync(fd.get()) < 0) system_error("sync archived version");
#else
        if (fdatasync(fd.get()) < 0) system_error("sync archived version");
#endif
        if (::rename(tmp.c_str(), target.c_str()) != 0) system_error("commit archived file version");
        sync_parent(target);
    } catch (...) {
        unlink(tmp.c_str());
        throw;
    }
}
std::pair<std::string, std::string> resolve_owner_session(const Paths& paths,
                                                          const std::string& owner) {
    const auto slash = owner.find('/');
    const auto id = owner.substr(0, slash);
    check_id(id);
    auto direct_sid = [](const fs::path& file) -> std::string {
        try {
            auto meta = load_json(file);
            if (meta.is_object() && meta.contains("session_id") && meta.at("session_id").is_string())
                return meta.at("session_id").get<std::string>();
        } catch (const std::exception&) {
        }
        return {};
    };
    if (auto sid = direct_sid(paths.meta(id)); !sid.empty()) return {owner, std::move(sid)};
    if (auto sid = direct_sid(paths.swarm_meta(id)); !sid.empty()) return {owner, std::move(sid)};
    std::error_code ec;
    if (fs::is_directory(paths.swarms, ec) && !ec) {
        std::string matched_sid;
        bool ambiguous = false;
        for (fs::directory_iterator it(paths.swarms, fs::directory_options::skip_permission_denied,
                                       ec);
             !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code st_ec;
            if (!it->path().string().ends_with(".meta.json") || it->is_symlink(st_ec) || st_ec)
                continue;
            try {
                auto meta = load_json(it->path());
                if (!meta.is_object() || !meta.contains("kind") || !meta.at("kind").is_string() ||
                    meta.at("kind").get<std::string>() != "swarm_board" ||
                    !meta.contains("name") || !meta.at("name").is_string() ||
                    !meta.contains("session_id") || !meta.at("session_id").is_string())
                    continue;
                const auto sid = meta.at("session_id").get<std::string>();
                if (sid.empty() || sid != it->path().stem().stem().string()) continue;
                if (meta.at("name").get<std::string>() == id) {
                    if (!matched_sid.empty() && matched_sid != sid) {
                        ambiguous = true;
                        break;
                    }
                    matched_sid = sid;
                }
            } catch (const std::exception&) {
                continue;
            }
        }
        if (ambiguous) throw Error("ambiguous swarm board name; specify session_id: " + id);
        if (!matched_sid.empty()) {
            auto canonical_owner =
                slash == std::string::npos ? matched_sid : matched_sid + owner.substr(slash);
            return {std::move(canonical_owner), std::move(matched_sid)};
        }
    }
    return {owner, {}};
}
bool belongs(const Json& row, const std::string& owner, const std::string& session) {
    if (owner.empty()) return true;
    if (row.value("session_id", "") != session) return false;
    auto actor = row.value("actor", "");
    return actor == owner || actor.starts_with(owner + "/");
}

// Read-only classification. A pending managed intent can represent either
// side of an atomic replacement, and must never replay the filesystem write.
bool pending_applied(const Paths& paths, const Json& row) {
    Files files(paths.root, paths.home);
    auto path = files.checked(row.at("path").get<std::string>());
    std::string hash;
    unsigned mode = 0644;
    struct stat st{};
    try {
        auto text = files.load(path, &st);
        hash = sha256(text);
        mode = st.st_mode & 0777;
    } catch (const std::system_error& e) {
        if (e.code().value() == ENOENT) {
            // Absent file.
        } else if (e.code().value() == ELOOP || e.code().value() == EISDIR) {
            hash = "non-regular";
        } else {
            throw;
        }
    } catch (const Error& e) {
        if (std::string_view(e.what()) == "expected a regular file")
            hash = "non-regular";
        else
            throw;
    }
    if (row.at("after_hash") == hash && row.at("after_mode") == mode) return true;
    if (row.at("before_hash") == hash && row.at("before_mode") == mode) return false;
    throw Error("pending change conflicts with current file: " + path.string());
}

// Caller holds journal.lock. Skip any committed prefix after a crash in repair.
void recover_pending(const Paths& paths) {
    const auto pending = paths.space / "file_journal.pending";
    if (!fs::exists(pending)) return;
    auto intent = load_json(pending);
    auto offset = intent.at("offset").get<uint64_t>();
    const auto journal = paths.space / "file_journal.jsonl";
    if (complete_lines_size(journal) < offset) throw Error("pending journal prefix is missing");
    const auto staged = paths.space / "file_journal.pending.objects";
    const auto batch = paths.space / "file_journal.pending.jsonl";
    std::set<std::string> staged_hashes;
    if (intent.contains("scan_count")) {
        // Scans record observations of completed writes, never unexecuted intents.
        // Read bounded batches so neither the JSON object cap nor memory usage
        // depends on the total number of scanned changes.
        auto remaining = intent.at("scan_count").get<size_t>();
        uint64_t cursor = 0;
        bool appending = false;
        while (remaining) {
            auto changes = lines(batch, cursor, std::min<size_t>(remaining, 64));
            if (changes.empty()) throw Error("pending scan is incomplete");
            auto committed = appending ? Json::array() : lines(journal, offset, changes.size());
            for (size_t i = 0; i < changes.size(); ++i) {
                auto& row = changes[i];
                if (row.erase("staged_objects")) {
                    for (auto key : {"before_hash", "after_hash"}) {
                        auto hash = row.at(key).get<std::string>();
                        if (hash.empty() || !staged_hashes.insert(hash).second) continue;
                        if (hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != hash.npos)
                            throw Error("invalid pending archive hash");
                        Version v{hash, slurp(staged / hash)};
                        if (sha256(v.text) != hash) throw Error("damaged pending archive");
                        keep(paths.space / "objects", v);
                    }
                }
                if (i < committed.size()) {
                    if (committed[i] != row) throw Error("pending scan prefix mismatch");
                } else {
                    appending = true;
                    append_line(journal, row, true);
                }
            }
            remaining -= changes.size();
        }
    } else {
        auto& row = intent.at("change");
        auto committed = lines(journal, offset, 1);
        if (!committed.empty()) {
            if (committed.front() != row) throw Error("pending journal offset has another record");
        } else if (pending_applied(paths, row)) {
            append_line(journal, row, true);
        }
    }
    fs::remove(pending);
    if (intent.contains("scan_count")) {
        sync_parent(pending);
        std::error_code ec;
        fs::remove(batch, ec);
        for (const auto& hash : staged_hashes) fs::remove(staged / hash, ec);
        fs::remove(staged, ec);
    }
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
    constexpr size_t kSeenTextCap = 8 * 1024 * 1024;
    if (v.stored && !v.text.empty() &&
        (v.text.size() > kSeenTextCap || cfg_.clean(v.text) != v.text)) {
        v.stored = false;
        std::string().swap(v.text);
    }
    auto pos = seen_pos_.find(path);
    if (pos != seen_pos_.end()) {
        seen_order_.erase(pos->second);
        seen_pos_.erase(pos);
    }
    if (auto existing = seen_.find(path); existing != seen_.end()) {
        seen_text_bytes_ -= existing->second.text.size();
    }
    seen_order_.push_back(path);
    seen_pos_[path] = std::prev(seen_order_.end());
    seen_text_bytes_ += v.text.size();
    seen_[path] = std::move(v);
    while (seen_order_.size() > kSeenCap) {
        auto oldest = seen_order_.front();
        seen_order_.pop_front();
        seen_pos_.erase(oldest);
        if (auto it = seen_.find(oldest); it != seen_.end()) {
            seen_text_bytes_ -= it->second.text.size();
            seen_.erase(it);
        }
    }
    for (auto it = seen_order_.begin(); seen_text_bytes_ > kSeenTextCap && it != seen_order_.end();
         ++it) {
        auto sit = seen_.find(*it);
        if (sit != seen_.end() && !sit->second.text.empty()) {
            seen_text_bytes_ -= sit->second.text.size();
            sit->second.stored = false;
            std::string().swap(sit->second.text);
        }
    }
}

void Harness::forget_seen(const std::string& path) {
    auto pos = seen_pos_.find(path);
    if (pos != seen_pos_.end()) {
        seen_order_.erase(pos->second);
        seen_pos_.erase(pos);
    }
    if (auto it = seen_.find(path); it != seen_.end()) {
        seen_text_bytes_ -= it->second.text.size();
        seen_.erase(it);
    }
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
    struct stat st{};
    Version v;
    try {
        if (text_only) {
            v.text = files_.load(path, &st);
            v.hash = sha256(v.text);
        } else {
            // Hash all bytes, but never retain binary/oversized buffers in the scan maps.
            v.hash = sha256_chunks([&](const TextSink& digest) {
                auto consume = [&](std::string_view chunk) {
                    digest(chunk);
                    if (!v.stored) return;
                    if (st.st_size > 1024 * 1024 || v.text.size() + chunk.size() > 1024 * 1024 ||
                        chunk.find('\0') != chunk.npos) {
                        v.stored = false;
                        std::string().swap(v.text);
                    } else {
                        v.text += chunk;
                    }
                };
                files_.read_chunks(path, 64 * 1024 * 1024, consume, &st);
            });
            if (v.stored && cfg_.clean(v.text) != v.text) {
                v.stored = false;
                std::string().swap(v.text);
            }
        }
    } catch (const std::system_error& e) {
        if (e.code().value() == ENOENT) return {};
        throw;
    }
    v.mode = st.st_mode & 0777;
    v.mtime = mtime(st);
    v.ctime = ctime_ns(st);
    v.ino = static_cast<uint64_t>(st.st_ino);
    v.size = static_cast<uint64_t>(st.st_size);
    return v;
}

Result Harness::read(const Json& args) {
    auto raw = args.at("path").get<std::string>();
    if (raw.find_first_of("\r\n") != raw.npos) throw Error("expected a relative file path");
    auto rel_path = files_.checked(raw);
    auto full = cfg_.paths.root / rel_path;
    struct stat st{};
    if (lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        auto dir_fd = files_.open_dir(rel_path);
        int duped = fcntl(dir_fd.get(), F_DUPFD_CLOEXEC, 3);
        if (duped < 0) system_error("dup directory fd");
        struct DirCloser {
            void operator()(DIR* d) const noexcept { closedir(d); }
        };
        std::unique_ptr<DIR, DirCloser> dp(fdopendir(duped));
        if (!dp) {
            close(duped);
            system_error("open directory stream");
        }
        std::vector<std::string> dirs, items;
        for (;;) {
            errno = 0;
            auto* entry = readdir(dp.get());
            if (!entry) break;
            std::string name(entry->d_name);
            if (name == "." || name == "..") continue;
            if (is_private_name(name) || same_host_path(full / name, cfg_.paths.home)) continue;
            struct stat est{};
            if (fstatat(dir_fd.get(), name.c_str(), &est, AT_SYMLINK_NOFOLLOW) != 0) continue;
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
        return {listing.empty() ? "(empty directory)" : Files::numbered(listing, args)};
    }
    auto path = rel_path.string();
    if (path == ".") throw Error("expected a relative file path");
    auto v = snapshot(path, true);
    if (!v.present()) {
        forget_seen(path);
        throw Error("file not found: " + path);
    }
    auto text = Files::numbered(v.text, args);
    auto parent = files_.open_dir(rel_path.parent_path());
    struct stat after_st{};
    if (fstatat(parent.get(), rel_path.filename().c_str(), &after_st, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(after_st.st_mode) || mtime(after_st) != v.mtime ||
        ctime_ns(after_st) != v.ctime || static_cast<uint64_t>(after_st.st_ino) != v.ino ||
        static_cast<uint64_t>(after_st.st_size) != v.size)
        throw Error("file changed while reading; retry read_file");
    remember_seen(path, std::move(v));
    return {std::move(text), "ok", false, {{"read_file", true}}};
}

std::string Harness::conflict(const std::string& path, const Version& a, const Version& b) const {
    auto history = lines(cfg_.paths.space / "file_journal.jsonl");
    std::string who = "external/unknown";
    for (auto it = history.rbegin(); it != history.rend(); ++it) {
        if (it->at("path") != path || it->contains("precedes_offset")) continue;
        if (it->at("after_hash") == b.hash) who = it->at("actor");
        break;
    }
    auto clean = [this](std::string s) { return cfg_.clean(std::move(s)); };
    const Version* base = &a;
    Version archived;
    if (!a.stored && a.present()) {
        try {
            archived = load_archived_version(cfg_.paths, a.hash, a.mode);
            base = &archived;
        } catch (const std::exception&) {
        }
    }
    return "CAS conflict: " + path + "; last_actor=" + who + "; re-read before editing\n" +
           cfg_.clean(patch(path, *base, b, clean));
}

Json Harness::prepare(const std::string& path, const Version& a, const Version& b,
                      const std::string& via) const {
    const bool can_undo =
        a.stored && b.stored && cfg_.clean(a.text) == a.text && cfg_.clean(b.text) == b.text;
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

Result Harness::replace(const std::string& path, const Version& before, const Version& after,
                        const std::string& via, Json* committed_row, uint64_t rolled_back_turn,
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
    if (row.at("reversible").get<bool>()) {
        keep(cfg_.paths.space / "objects", before);
        keep(cfg_.paths.space / "objects", target);
    }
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
            cleanup = files_.remove_checked(path, before.text);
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
    if (committed_row) *committed_row = std::move(row);
    if (cleanup)
        return {"Created " + path + ", temporary link cleanup failed: " + cleanup.message(),
                "error", true};
    return {std::string(target.present() ? "Updated " : "Deleted ") + path, "ok", true};
}

Result Harness::edit(const Json& args) {
    auto path = checked(args.at("path").get<std::string>());
    Json committed_row;
    Result result;
    {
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
            result = replace(path, before, {}, "edit_file", &committed_row);
        } else {
            std::string old = args.value("old_str", "");
            if (!args.contains("new_str"))
                throw Error("new_str is required unless deleting a file");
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
                size_t pos = old.npos;
                if (is_crlf && old.find("\r\n") == old.npos && old.find('\n') != old.npos) {
                    auto old_crlf = to_crlf(old);
                    pos = before.text.find(old_crlf);
                    if (pos != before.text.npos &&
                        before.text.find(old_crlf, pos + 1) == before.text.npos) {
                        old = std::move(old_crlf);
                    } else {
                        pos = old.npos;
                    }
                }
                if (pos == old.npos) pos = before.text.find(old);
                if (pos == old.npos || before.text.find(old, pos + 1) != old.npos)
                    throw Error("old_str must match exactly once");
                if (is_crlf && text.find("\r\n") == text.npos && text.find('\n') != text.npos)
                    text = to_crlf(text);
                text = std::string(before.text).replace(pos, old.size(), text);
            } else if (!before.text.empty() && !args.value("replace_all", false))
                throw Error("existing file requires unique old_str or replace_all=true");
            if (text.size() > 1024 * 1024 || text.find('\0') != text.npos)
                throw Error("expected text up to 1 MiB");
            Version after;
            after.text = std::move(text);
            after.hash = sha256(after.text);
            after.size = after.text.size();
            after.mode = before.mode;
            auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
            recover_pending(cfg_.paths);
            result = replace(path, before, after, "edit_file", &committed_row);
        }
    }
    if (!committed_row.is_null() && mutation) {
        try {
            mutation(committed_row);
        } catch (const Cancelled&) {
            throw;
        } catch (const std::exception& e) {
            return {"File journaled, session update failed for " + path + ": " + e.what(),
                    "error", true};
        }
    }
    return result;
}

Changes Harness::scan(std::map<fs::path, bool>& nonfiles, const Changes* prev,
                      int64_t prev_scan_wall_ns) const {
    constexpr size_t kStoreCap = 64 * 1024 * 1024;
    constexpr int64_t kRacyMarginNs = 1000000000LL;
    auto& root = cfg_.paths.root;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int64_t now_ns = wall_now_ns();
        const int64_t safe_cutoff_ns =
            prev_scan_wall_ns > 0 ? std::min(prev_scan_wall_ns, now_ns) - kRacyMarginNs
                                  : now_ns - kRacyMarginNs;
        Changes changes;
        auto attempt_nonfiles = nonfiles;
        size_t stored = 0;
        std::error_code ec;
        if (access(root.c_str(), R_OK | X_OK) != 0) ec = {errno, std::generic_category()};
        for (fs::recursive_directory_iterator it =
                 ec ? fs::recursive_directory_iterator()
                    : fs::recursive_directory_iterator(
                          root, fs::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            const auto entry_path = it->path();
            auto rel = entry_path.lexically_relative(root).string();
            auto name = entry_path.filename().string();
            if (skip_dir_or_file(name) || same_host_path(entry_path, cfg_.paths.home)) {
                it.disable_recursion_pending();
                continue;
            }
            std::error_code st_ec;
            auto fst = fs::symlink_status(entry_path, st_ec);
            if (st_ec) continue;
            if (fs::is_symlink(fst) || !fs::is_regular_file(fst)) {
                // Every non-file occupies its own path. Opaque entries also hide
                // descendants. Keep that information even if the second scan can enter.
                if (fs::is_symlink(fst) || !fs::is_directory(fst) ||
                    access(entry_path.c_str(), R_OK | X_OK) != 0) {
                    attempt_nonfiles[rel] = true;
                    it.disable_recursion_pending();
                } else
                    attempt_nonfiles.try_emplace(rel, false);
                continue;
            }
            struct stat st{};
            const bool known = lstat(entry_path.c_str(), &st) == 0;
            if (known && !S_ISREG(st.st_mode)) continue;
            Version v;
            bool unchanged_from_prev = false;
            if (prev && known) {
                auto found = prev->find(rel);
                const int64_t mt = mtime(st);
                const int64_t ct = ctime_ns(st);
                if (found != prev->end() && found->second.mtime == mt &&
                    found->second.ctime == ct &&
                    found->second.ino == static_cast<uint64_t>(st.st_ino) &&
                    found->second.size == static_cast<uint64_t>(st.st_size) &&
                    found->second.mode == (st.st_mode & 0777) && mt < safe_cutoff_ns &&
                    ct < safe_cutoff_ns) {
                    const auto& old = found->second;
                    v = {old.hash, {}, mt, ct, old.ino, old.size, old.mode, false};
                    unchanged_from_prev = true;
                }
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
            if (prev && !unchanged_from_prev) {
                auto found = prev->find(rel);
                if (found != prev->end() && found->second.hash == v.hash &&
                    found->second.mode == v.mode && found->second.size == v.size) {
                    v.stored = false;
                    std::string().swap(v.text);
                    unchanged_from_prev = true;
                }
            }
            if (!unchanged_from_prev) {
                if (stored + v.text.size() <= kStoreCap)
                    stored += v.text.size();
                else {
                    v.stored = false;
                    std::string().swap(v.text);
                }
            }
            changes.emplace(rel, std::move(v));
        }
        if (!ec) {
            nonfiles = std::move(attempt_nonfiles);
            return changes;
        }
        if (attempt == 0 && ec == std::errc::no_such_file_or_directory) continue;
        throw Error("workspace scan incomplete: " + ec.message());
    }
    throw Error("workspace scan incomplete");
}

Result Harness::track(const std::string& name, const std::function<Result()>& invoke) {
    // Overlapping scans cannot identify which process wrote a path. Serialize
    // scan-based tools only. Managed edits still journal while invoke() runs.
    std::vector<Json> emitted;
    Result result;
    std::exception_ptr failure;
    {
        auto scan_lock = lock_file(cfg_.paths.run / "leases" / "scan.lock", LOCK_EX, pump);
        const auto journal_path = cfg_.paths.space / "file_journal.jsonl";
        uint64_t journal_offset = 0;
        int64_t prev_scan_wall_ns = 0;
        Changes before;
        std::map<fs::path, bool> nonfiles;
        {
            auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
            recover_pending(cfg_.paths);
            journal_offset = complete_lines_size(journal_path);
            prev_scan_wall_ns = wall_now_ns();
            before = scan(nonfiles);
        }
        try {
            result = invoke();
        } catch (...) {
            failure = std::current_exception();
        }
        try {
            const auto lock_path = cfg_.paths.run / "leases" / "journal.lock";
            Fd jlock;
            // Even a successful invoke may be cancelled during the following lock
            // wait. Keep servicing control until cancelled, then finish attribution.
            if (!failure) {
                try {
                    jlock = lock_file(lock_path, LOCK_EX, pump);
                } catch (const Cancelled&) {
                    failure = std::current_exception();
                }
            }
            if (!jlock) jlock = lock_file_uninterruptible(lock_path);
            PreserveSignals preserve;
            recover_pending(cfg_.paths);
            auto concurrent_rows = lines_with_offsets(journal_path, journal_offset);
            Fd pending;
            uint64_t pending_start = 0;
            size_t deferred = 0;
            auto record = [&](const std::string& path, const Version& a, const Version& b,
                              uint64_t precedes = 0) {
                if (a.hash != "unknown" && a.hash == b.hash && a.mode == b.mode) return;
                auto row = prepare(path, a, b, name);
                if (precedes) row["precedes_offset"] = precedes;
                bool archived = false;
                try {
                    if (row.at("reversible").get<bool>()) {
                        keep(cfg_.paths.space / "objects", a);
                        keep(cfg_.paths.space / "objects", b);
                    }
                    archived = true;
                    if (!pending) {
                        append_line(journal_path, row);
                        emitted.push_back(std::move(row));
                        return;
                    }
                } catch (const std::exception& e) {
                    if (!pending) {
                        result = {"Files changed, journal pending at " + path + ": " + e.what() +
                                  ". Inspect changes and run kilncode journal --repair; do not repeat.",
                                  "error", true};
                        pending_start = complete_lines_size(journal_path);
                        auto batch = cfg_.paths.space / "file_journal.pending.jsonl";
                        pending = Fd(open(batch.c_str(), O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC |
                                                            O_WRONLY, 0600));
                        if (!pending) system_error("stage pending changes");
                    }
                }
                // A failed append must not reorder the rest of the batch. Save
                // clean text only for versions whose archive write actually failed.
                if (!archived) {
                    const auto staged = cfg_.paths.space / "file_journal.pending.objects";
                    private_dir(staged);
                    keep(staged, a);
                    keep(staged, b);
                    row["staged_objects"] = true;
                }
                write_all(pending.get(), dump(row) + "\n");
                ++deferred;
            };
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
            // Each managed change splits the scan interval. Account for a
            // preceding external write before advancing to the managed after-image.
            using State = std::pair<std::string, unsigned>;
            std::map<std::string, State> concurrent;
            auto archived = [&](const State& v) {
                return load_archived_version(cfg_.paths, v.first, v.second);
            };
            for (const auto& [row, through] : concurrent_rows) {
                if (row.value("unchanged", false)) continue;
                auto key = row.at("path").get<std::string>();
                if (has_skipped_component(key)) continue;
                State prior{row.at("before_hash"), row.at("before_mode")};
                auto prev = concurrent.find(key);
                if (prev != concurrent.end()) {
                    if (prev->second != prior)
                        record(key, archived(prev->second), archived(prior), through);
                } else {
                    auto first = before.extract(key);
                    const auto& old = first.empty() ? missing(key) : std::move(first.mapped());
                    if (old.hash != prior.first || old.mode != prior.second)
                        record(key, old, archived(prior), through);
                }
                concurrent[key] = {row.at("after_hash"), row.at("after_mode")};
            }
            auto after = scan(nonfiles, &before, prev_scan_wall_ns);
            for (const auto& [key, old] : before) {
                auto it = after.find(key);
                if (it == after.end()) {
                    record(key, old, missing(key));
                } else if (!old.same(it->second) || old.mode != it->second.mode ||
                           old.size != it->second.size) {
                    record(key, old, it->second);
                }
            }
            for (const auto& [key, now] : after) {
                auto cit = concurrent.find(key);
                if (cit != concurrent.end()) {
                    if (cit->second.first != now.hash || cit->second.second != now.mode)
                        record(key, archived(cit->second), now);
                } else if (!before.contains(key)) {
                    record(key, missing(key), now);
                }
            }
            for (const auto& [key, state] : concurrent)
                if (!state.first.empty() && !after.contains(key))
                    record(key, archived(state), missing(key));
            if (pending) {
                if (fsync(pending.get()) < 0) system_error("sync pending changes");
                atomic_json(cfg_.paths.space / "file_journal.pending",
                            {{"offset", pending_start}, {"scan_count", deferred}}, true);
            }
        } catch (const std::exception& e) {
            // The external operation ran. A failed post-scan cannot certify zero
            // writes. Still publish the committed prefix after releasing both locks.
            result = {std::string("External operation ran; changes need manual review: ") + e.what(),
                      "error", true, {{"attribution", "unknown"}}};
        }
    }
    if (mutation) {
        for (const auto& row : emitted) {
            if (failure) {
                try {
                    mutation(row);
                } catch (...) {
                }
            } else {
                mutation(row);
            }
        }
    }
    if (failure) {
        try {
            std::rethrow_exception(failure);
        } catch (const Cancelled&) {
            throw;
        } catch (const std::exception& e) {
            // A malformed plugin reply can coincide with a failed first archive.
            // Without a committed prefix the dispatcher cannot infer that write.
            if (!result.changed) throw;
            result.content += "\nTool error: " + std::string(e.what());
        }
    }
    return result;
}

void repair_journal(const Paths& p) {
    if (!fs::exists(p.space / "file_journal.pending")) return;
    auto lock = lock_file(p.run / "leases" / "journal.lock", LOCK_EX);
    recover_pending(p);
}

Json journal_view(const Paths& p, const std::string& owner, size_t limit) {
    std::string canonical_owner = owner;
    std::string session;
    if (!owner.empty()) std::tie(canonical_owner, session) = resolve_owner_session(p, owner);
    auto rows = lines(p.space / "file_journal.jsonl", LineLock::TryShared);
    // Only CLI journal needs disk triage. Never wait for a lock or repair from a query.
    if (limit == SIZE_MAX && fs::exists(p.space / "file_journal.pending")) {
        try {
            auto intent = load_json(p.space / "file_journal.pending");
            if (intent.contains("change") && (rows.empty() || rows.back() != intent["change"]))
                pending_applied(p, intent.at("change"));
            if (!intent.empty())
                std::cerr << "kilncode: journal pending; run kilncode journal --repair\n";
        } catch (const std::exception& e) {
            std::cerr << "kilncode: warning: pending journal conflict (" << printable(e.what())
                      << "); showing committed entries\n";
        }
    }
    Json filtered = Json::array();
    for (auto it = rows.rbegin(); it != rows.rend() && filtered.size() < limit; ++it)
        if (belongs(*it, canonical_owner, session)) filtered.push_back(*it);
    std::reverse(filtered.begin(), filtered.end());
    return filtered;
}

Result Harness::rollback(const std::string& owner, uint64_t turn) {
    struct RestoreTurn {
        uint64_t& ref;
        uint64_t prev;
        ~RestoreTurn() { ref = prev; }
    } restore_turn{turn_id, turn_id};
    turn_id = static_cast<uint64_t>(now_ms());

    std::vector<Json> committed;
    size_t changed = 0;
    size_t target_count = 0;
    std::exception_ptr failure;
    {
        auto jlock = lock_file(cfg_.paths.run / "leases" / "journal.lock", LOCK_EX, pump);
        recover_pending(cfg_.paths);
        auto [canonical_owner, session] = resolve_owner_session(cfg_.paths, owner);
        if (session.empty() || (!session_id.empty() && session_id != session))
            throw Error("cannot verify session for " + owner + "; inspect kilncode journal --json");
        session_id = session;
        uint64_t offset = 0;
        auto rows = lines_with_offsets(cfg_.paths.space / "file_journal.jsonl", offset);
        // Walk backwards so a marker covers only *earlier* writes by its own
        // owner (and descendants). A worker never consumes its parent's edits.
        std::map<std::pair<uint64_t, std::string>, std::set<std::string>> undone;
        bool already_undone = false;
        std::vector<std::pair<uint64_t, const Json*>> targets;
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
            const auto& [row, through] = *it;
            if (row.value("session_id", "") != session) continue;
            auto raw_path = row.at("path").get<std::string>();
            if (row.contains("rolled_back_turn")) {
                auto target = row.at("rolled_back_turn").get<uint64_t>();
                undone[{target, raw_path}].insert(row.at("rolled_back_owner").get<std::string>());
                continue;
            }
            if (!belongs(row, canonical_owner, session)) continue;
            auto candidate = row.at("turn_id").get<uint64_t>();
            if (!candidate || (turn && candidate != turn)) continue;
            auto done = undone.find({candidate, raw_path});
            if (done != undone.end() &&
                std::any_of(done->second.begin(), done->second.end(),
                            [&](const auto& who) { return belongs(row, who, session); })) {
                already_undone = true;
                continue;
            }
            if (!turn) turn = candidate;
            // End offsets are unique. A late scan gap must replay immediately
            // before the managed write whose before-image revealed that gap.
            targets.emplace_back(row.value("precedes_offset", through + 1), &row);
        }
        std::sort(targets.begin(), targets.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });
        struct Entry {
            std::string path;
            Version original;
            Version target;
        };
        std::map<std::string, Entry> entries;
        for (const auto& [position, row] : targets) {
            auto path = checked(row->at("path").get<std::string>());
            if (!row->at("reversible").get<bool>()) throw Error("entry is not reversible: " + path);
            auto entry_it = entries.find(path);
            if (entry_it == entries.end()) {
                auto snap = snapshot(path, true);
                entry_it = entries.emplace(path, Entry{path, snap, snap}).first;
            }
            auto& current = entry_it->second.target;
            if (row->at("after_hash") != current.hash || row->at("after_mode") != current.mode)
                throw Error("rollback CAS conflict: " + path + " was changed by another operation");
            Version version;
            version.hash = row->at("before_hash");
            version.mode = row->at("before_mode");
            if (version.present()) {
                if (version.hash.size() != 64 ||
                    version.hash.find_first_not_of("0123456789abcdef") != version.hash.npos)
                    throw Error("invalid journal hash");
                version.text = slurp(cfg_.paths.space / "objects" / version.hash);
                version.size = version.text.size();
                if (sha256(version.text) != version.hash) throw Error("damaged archive: " + path);
            }
            entry_it->second.target = std::move(version);
        }
        if (!turn) throw Error("no reversible turns remaining for " + owner);
        if (entries.empty()) {
            if (already_undone) throw Error("turn already rolled back");
            throw Error("turn not found in file journal");
        }
        target_count = entries.size();
        for (auto& [key, entry] : entries) {
            try {
                Json row;
                auto result = replace(entry.path, entry.original, entry.target, "rollback", &row,
                                      turn, canonical_owner);
                if (!row.is_null()) committed.push_back(std::move(row));
                if (result.status != "ok") throw Error(result.content);
                if (result.changed) ++changed;
            } catch (const Cancelled&) {
                failure = std::current_exception();
                break;
            } catch (const std::exception& e) {
                failure = std::make_exception_ptr(
                    Error("rollback incomplete at " + entry.path + ". Retry turn " +
                          std::to_string(turn) + " after resolving: " + e.what()));
                break;
            }
        }
    }
    if (mutation) {
        for (const auto& row : committed) {
            if (failure) {
                try {
                    mutation(row);
                } catch (...) {
                }
            } else {
                mutation(row);
            }
        }
    }
    if (failure) std::rethrow_exception(failure);
    auto count = "rolled back " + std::to_string(changed) + " files";
    if (changed < target_count)
        count += " (" + std::to_string(target_count - changed) + " unchanged)";
    return {count, "ok", changed != 0};
}

std::string Harness::territory(const std::string& path) const {
    std::string warning;
    std::error_code ec;
    for (fs::directory_iterator it(cfg_.paths.run, ec), end; !ec && it != end; it.increment(ec)) {
        try {
            std::error_code st_ec;
            auto st = fs::symlink_status(it->path(), st_ec);
            if (st_ec || fs::is_symlink(st) || !fs::is_regular_file(st)) continue;
            if (!it->path().filename().string().ends_with(".meta.json")) continue;
            auto meta = load_json(it->path());
            if (!meta.is_object()) continue;
            auto id = meta.value("corps_id", std::string{});
            auto pid = meta.value("pid", 0);
            if (!identifier(id) || id == actor_ || actor_.starts_with(id + "/") ||
                !meta.value("online", false))
                continue;
            auto probe = lock_file(cfg_.paths.run / (id + ".lock"), LOCK_SH | LOCK_NB);
            if (probe || pid <= 0 || (kill(pid, 0) != 0 && errno != EPERM)) continue;
            const auto claims = meta.value("territory", Json::array());
            if (!claims.is_array()) continue;
            for (const auto& claim : claims) {
                if (!claim.is_string()) continue;
                auto pat = normalize_glob(claim.get<std::string>());
                if (pat.empty()) continue;
                if (match_path_glob(pat, path)) {
                    warning += "Territory: " + path + " belongs to " + id +
                               ". Coordinate before further changes.\n";
                    break;
                }
            }
        } catch (const std::exception&) {
            continue;
        }
    }
    return warning;
}
} // namespace kilncode
