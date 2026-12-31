#include "harness/file_harness_internal.hpp"
#include <algorithm>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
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
} // namespace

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

Result Harness::read(const Json& args, ReadCommit* deferred_commit) {
    auto raw = args.at("path").get<std::string>();
    if (raw.find_first_of("\r\n") != raw.npos) throw Error("expected a relative file path");
    auto rel_path = files_.checked(raw, /*allow_skill_read=*/true);
    auto full = cfg_.paths.root / rel_path;
    struct stat st{};
    if (lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        if (is_workspace_skill_relpath(rel_path.generic_string()))
            throw Error("expected a regular file");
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
        if (deferred_commit) {
            deferred_commit->path = path;
            deferred_commit->version.reset();
        } else {
            forget_seen(path);
        }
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
    if (deferred_commit) {
        deferred_commit->path = path;
        deferred_commit->version = std::move(v);
    } else {
        remember_seen(path, std::move(v));
    }
    return {std::move(text), "ok", false, {{"read_file", true}}};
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
            file_harness_detail::recover_pending(cfg_.paths);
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
            file_harness_detail::recover_pending(cfg_.paths);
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
                        file_harness_detail::keep(cfg_.paths.space / "objects", a);
                        file_harness_detail::keep(cfg_.paths.space / "objects", b);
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
                    file_harness_detail::keep(staged, a);
                    file_harness_detail::keep(staged, b);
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
                return file_harness_detail::load_archived_version(cfg_.paths, v.first, v.second);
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
} // namespace kilncode
