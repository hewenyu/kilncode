#include "core/types.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <memory>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#endif
#include <poll.h>
#include <random>
#include <sys/file.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#elif defined(__FreeBSD__)
#include <sys/sysctl.h>
#endif

namespace kilncode {
int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

fs::path program_path() {
#ifdef __APPLE__
    uint32_t length = 0;
    _NSGetExecutablePath(nullptr, &length);
    std::string name(length, '\0');
    if (_NSGetExecutablePath(name.data(), &length)) throw Error("cannot find executable");
    return fs::canonical(name.c_str());
#elif defined(__FreeBSD__)
    int mib[4]{CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    size_t len = 0;
    if (sysctl(mib, 4, nullptr, &len, nullptr, 0) == 0 && len > 0) {
        std::string buf(len, '\0');
        if (sysctl(mib, 4, buf.data(), &len, nullptr, 0) == 0) return fs::canonical(buf.c_str());
    }
    std::error_code ec;
    auto cur = fs::canonical("/proc/curproc/file", ec);
    if (!ec) return cur;
    throw Error("cannot locate executable: " + ec.message());
#else
    std::error_code ec;
    auto self = fs::canonical("/proc/self/exe", ec);
    if (!ec) return self;
    std::error_code ec2;
    auto cur = fs::canonical("/proc/curproc/file", ec2);
    if (!ec2) return cur;
    throw Error("cannot locate executable: " + ec.message());
#endif
}

std::string env(const std::string& key, std::string fallback) {
    auto p = std::getenv(key.c_str());
    return p && *p ? p : fallback;
}

std::string sha256(std::string_view text) {
    return sha256_chunks([&](const TextSink& consume) { consume(text); });
}

std::string sha256_chunks(const std::function<void(const TextSink&)>& read) {
#ifdef __APPLE__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    read([&](std::string_view text) {
        while (!text.empty()) {
            auto chunk = static_cast<CC_LONG>(std::min<size_t>(text.size(), 0x40000000ULL));
            CC_SHA256_Update(&ctx, text.data(), chunk);
            text.remove_prefix(chunk);
        }
    });
    unsigned char bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(bytes, &ctx);
#pragma clang diagnostic pop
    constexpr unsigned n = CC_SHA256_DIGEST_LENGTH;
#else
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
        throw Error("SHA-256 init failed");
    read([&](std::string_view text) {
        if (EVP_DigestUpdate(ctx.get(), text.data(), text.size()) != 1)
            throw Error("SHA-256 update failed");
    });
    unsigned char bytes[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    if (EVP_DigestFinal_ex(ctx.get(), bytes, &n) != 1) throw Error("SHA-256 failed");
#endif
    constexpr char digits[] = "0123456789abcdef";
    std::string hash;
    for (unsigned i = 0; i < n; ++i) {
        hash += digits[bytes[i] >> 4];
        hash += digits[bytes[i] & 15];
    }
    return hash;
}

Paths::Paths(const fs::path& dir) {
    root = fs::canonical(dir);
    if (!fs::is_directory(root)) throw Error("expected a project directory");
    for (auto p = root;; p = p.parent_path()) {
        std::error_code git_ec;
        if (fs::exists(p / ".git", git_ec) && !git_ec) {
            root = p;
            break;
        }
        if (p == p.root_path()) break;
    }
    auto base = env("KILNCODE_HOME");
    if (base.empty()) {
        if (env("HOME").empty()) throw Error("set HOME or KILNCODE_HOME");
        base = env("HOME") + "/.kilncode";
    }
    home = fs::weakly_canonical(fs::absolute(base)).lexically_normal();
    if (home.filename().empty() && home != home.root_path()) home = home.parent_path();
    auto is_inside = [](const std::string& h, const std::string& r) {
        if (h == r) return true;
        if (h == "/") return r.starts_with("/");
        return r.starts_with(h + "/");
    };
    bool inside_home = is_inside(home.string(), root.string());
#ifdef __APPLE__
    auto fold = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        });
        return s;
    };
    inside_home = inside_home || is_inside(fold(home.string()), fold(root.string()));
#endif
    if (inside_home) throw Error("choose a workspace outside KILNCODE_HOME");
    space = home / "workspaces" / sha256(root.string()).substr(0, 16);
    run = space / "run";
    swarms = space / "swarms";
    sessions = space / "sessions";
}
Paths Paths::from_space(const fs::path& home, const fs::path& space, const fs::path& root_hint) {
    Paths p;
    p.home = home;
    p.space = space;
    p.run = space / "run";
    p.swarms = space / "swarms";
    p.sessions = space / "sessions";
    p.root = root_hint.empty() ? space : root_hint;
    return p;
}
void Paths::init() const {
    // A pre-existing home may contain public configuration. Keep all runtime data private.
    std::error_code home_ec;
    if (!fs::exists(home, home_ec)) private_dir(home);
    for (const auto& p :
         {home / "workspaces", space, run, swarms, sessions, run / "leases", space / "objects"})
        private_dir(p);
}

bool identifier(std::string_view id) {
    return !id.empty() && id.size() <= 64 &&
           std::isalnum(static_cast<unsigned char>(id.front())) &&
           id.find_first_not_of(
               "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == id.npos;
}
void check_id(std::string_view id) {
    if (!identifier(id)) throw Error("invalid corps ID");
}

std::string state_name(CorpsState state) {
    static const char* names[] = {
        "idle", "thinking", "tool_running", "auditing", "awaiting_approval", "halted"};
    return names[static_cast<unsigned>(state)];
}

std::string one_line(std::string_view value, size_t limit) {
    auto s = printable(clip(trim(value), limit));
    std::replace(s.begin(), s.end(), '\n', ' ');
    std::replace(s.begin(), s.end(), '\t', ' ');
    return s;
}

std::string short_label(std::string_view text) {
    // Derive the label locally. Keep Chinese phrases intact instead of splitting by byte count.
    if (text.starts_with("From @")) {
        auto pos = text.find("): ");
        if (pos != text.npos) text.remove_prefix(pos + 3);
    }
    for (std::string_view prefix : {"请帮我", "请为我", "帮我", "请"}) {
        if (text.starts_with(prefix)) {
            text.remove_prefix(prefix.size());
            break;
        }
    }
    std::string label, word;
    int count = 0, cjk = 0;
    auto flush = [&] {
        if (!word.empty() && count < 4) {
            if (count) label += '-';
            label += word;
            ++count;
        }
        word.clear();
    };
    for (size_t i = 0; i < text.size() && count < 4;) {
        unsigned char c = text[i];
        if (c >= 128) {
            auto end = i + 1;
            while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
                ++end;
            auto rune = text.substr(i, end - i);
            if (std::string_view("，。；：、？！（）「」【】《》…").find(rune) != text.npos) {
                if (!word.empty() || !label.empty()) break;
            } else {
                if (++cjk > 12) break;
                word += rune;
            }
            i = end;
        } else {
            if (std::isalnum(c)) {
                if (word.size() < 32) word += static_cast<char>(std::tolower(c));
            } else if (c == '\n' && (!word.empty() || !label.empty()))
                break;
            else
                flush();
            ++i;
        }
    }
    flush();
    if (label.empty()) return "new-task";
    if (count == 1 && !cjk) label += "-task";
    return label;
}

void nap(int ms, const Pump& pump) {
    auto until = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < until) {
        if (pump) pump();
        if (interrupted) throw Cancelled("interrupted");
        auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
        if (left >= 0) poll(nullptr, 0, static_cast<int>(std::min<int64_t>(40, left + 1)));
    }
}

Fd lock_file(const fs::path& path, int mode, const Pump& pump) {
    Fd fd(open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!fd) system_error("open lock " + path.string());
    for (;;) {
        if (flock(fd.get(), mode | LOCK_NB) == 0) return fd;
        if (errno == EINTR) continue;
        if (errno != EWOULDBLOCK && errno != EAGAIN) system_error("lock " + path.string());
        if (mode & LOCK_NB) return Fd();
        if (pump) pump();
        if (interrupted) throw Cancelled("cancelled while waiting for lease");
        poll(nullptr, 0, 25);
    }
}

namespace {
std::string read_regular_fd(int fd, const fs::path& file, size_t cap) {
    struct stat st{};
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
        throw Error("not a regular file: " + file.string());
    if (st.st_size > static_cast<off_t>(cap)) throw Error("file too large: " + file.string());
    std::string out;
    char buf[16384];
    for (;;) {
        auto n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) system_error("read");
        if (!n) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > cap) throw Error("file too large: " + file.string());
    }
    return out;
}

void flock_interruptible(int fd, int mode, const char* action) {
    for (;;) {
        if (flock(fd, mode | LOCK_NB) == 0) return;
        if (errno == EINTR) {
            if (interrupted || terminating) throw Cancelled("interrupted");
            continue;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) system_error(action);
        if (interrupted || terminating) throw Cancelled("interrupted");
        poll(nullptr, 0, 15);
    }
}
} // namespace

std::string slurp(const fs::path& file, size_t cap, bool follow_symlink) {
    int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | (follow_symlink ? 0 : O_NOFOLLOW);
    Fd fd(open(file.c_str(), flags));
    if (!fd) system_error("read " + file.string());
    return read_regular_fd(fd.get(), file, cap);
}

Json load_json(const fs::path& file, Json fallback, bool follow_symlink) {
    int flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | (follow_symlink ? 0 : O_NOFOLLOW);
    Fd fd(open(file.c_str(), flags));
    if (!fd) {
        int saved_errno = errno;
        if (saved_errno == ENOENT) {
            if (follow_symlink) {
                std::error_code ec;
                auto st = fs::symlink_status(file, ec);
                if (!ec && fs::is_symlink(st))
                    throw Error("dangling symlink: " + file.string());
            }
            return fallback;
        }
        errno = saved_errno;
        system_error("read " + file.string());
    }
    auto data = Json::parse(read_regular_fd(fd.get(), file, json_file_limit), nullptr, false);
    if (!data.is_object()) throw Error("invalid JSON object in " + file.string());
    return data;
}

void atomic_json(const fs::path& path, const Json& value, bool sync) {
    atomic_text(path, dump(value) + "\n", sync);
}

void atomic_text(const fs::path& path, const std::string& text, bool sync) {
    static std::atomic<uint64_t> seq{0};
    std::string tmp;
    Fd fd;
    for (int attempt = 0; attempt < 32; ++attempt) {
        tmp = path.string() + "." + std::to_string(getpid()) + "." + std::to_string(++seq) + "." +
              std::to_string(std::random_device{}()) + ".tmp";
        fd = Fd(open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (fd) break;
        if (errno != EEXIST) system_error("write " + tmp);
    }
    if (!fd) system_error("write " + tmp);
    try {
        write_all(fd.get(), text);
        if (sync) {
            while (fsync(fd.get()) < 0) {
                if (errno == EINTR) continue;
                system_error("sync " + tmp);
            }
        }
        fs::rename(tmp, path);
        if (sync) sync_parent(path);
    } catch (...) {
        unlink(tmp.c_str());
        throw;
    }
}

namespace {
off_t journal_size(int fd, const fs::path& path) {
    struct stat st{};
    if (fstat(fd, &st) < 0) system_error("stat " + path.string());
    if (!S_ISREG(st.st_mode)) throw Error("not a regular file: " + path.string());
    return st.st_size;
}

// A newline commits a record. Normally only the last byte needs to be read.
off_t line_boundary(int fd, off_t end) {
    char bytes[8192];
    for (off_t pos = end; pos > 0;) {
        auto count = std::min<off_t>(pos, pos == end ? 1 : sizeof bytes);
        auto got = pread(fd, bytes, count, pos - count);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) system_error("read journal boundary");
        if (got != count) throw Error("short read at journal boundary");
        pos -= count;
        auto newline = std::string_view(bytes, count).rfind('\n');
        if (newline != std::string_view::npos) return pos + static_cast<off_t>(newline) + 1;
    }
    return 0;
}
}

uint64_t complete_lines_size(const fs::path& path) {
    Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!fd && errno == ENOENT) return 0;
    if (!fd) system_error("open " + path.string());
    flock_interruptible(fd.get(), LOCK_SH, "lock journal for size");
    return line_boundary(fd.get(), journal_size(fd.get(), path));
}

// Caller holds the writer lock. Preserve even non-UTF-8 fragments before truncating.
void preserve_line_tail(int fd, const fs::path& path, off_t offset) {
    auto partial = path.string() + "." + new_id() + ".partial";
    Fd saved(open(partial.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600));
    if (!saved) system_error("save crash tail");
    try {
        char bytes[16384];
        for (auto pos = offset;;) {
            auto got = pread(fd, bytes, sizeof bytes, pos);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) system_error("read crash tail");
            if (!got) break;
            write_all(saved.get(), std::string_view(bytes, got));
            pos += got;
        }
        if (fsync(saved.get()) < 0) system_error("sync crash tail");
        sync_parent(partial);
    } catch (...) {
        unlink(partial.c_str());
        throw;
    }
    if (ftruncate(fd, offset) < 0) system_error("repair incomplete final record");
}

void append_line(const fs::path& path, const Json& row, bool sync) {
    auto bytes = dump(row) + "\n";
    bool created = false;
    Fd fd;
    for (;;) {
        fd = Fd(open(path.c_str(), O_RDWR | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                     0600));
        if (fd) {
            created = true;
            break;
        }
        if (errno != EEXIST) system_error("append " + path.string());
        fd = Fd(open(path.c_str(), O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (fd) break;
        if (errno == ENOENT) continue;
        system_error("append " + path.string());
    }
    flock_interruptible(fd.get(), LOCK_EX, "lock journal");
    auto end = journal_size(fd.get(), path);
    auto offset = line_boundary(fd.get(), end);
    if (offset < end) preserve_line_tail(fd.get(), path, offset);
    try {
        write_all(fd.get(), bytes);
        if (sync) {
            while (fsync(fd.get()) < 0) {
                if (errno == EINTR) continue;
                system_error("sync journal");
            }
            if (created || offset == 0) sync_parent(path);
        }
    } catch (...) {
        while (ftruncate(fd.get(), offset) < 0 && errno == EINTR) {}
        throw;
    }
}

std::vector<std::pair<Json, uint64_t>> lines_with_offsets(const fs::path& path, uint64_t& from,
                                                          size_t limit, LineLock lock) {
    constexpr size_t kMaxLine = 8 * 1024 * 1024;
    std::vector<std::pair<Json, uint64_t>> rows;
    Fd fd(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!fd) {
        if (errno == ENOENT) return rows;
        if (errno == ELOOP) throw Error("invalid journal path");
        system_error("open " + path.string());
    }
    if (lock == LineLock::Shared) {
        flock_interruptible(fd.get(), LOCK_SH, "lock journal for reading");
    } else if (lock == LineLock::TryShared) {
        while (flock(fd.get(), LOCK_SH | LOCK_NB) < 0) {
            if (errno == EINTR) continue;
            if (errno == EWOULDBLOCK || errno == EAGAIN) throw JournalBusy("journal busy; retry");
            system_error("lock journal for reading");
        }
    }
    const auto end = static_cast<uint64_t>(journal_size(fd.get(), path));
    if (from > end) from = static_cast<uint64_t>(line_boundary(fd.get(), static_cast<off_t>(end)));
    if (limit == 0 || from == end) return rows;
    std::string pending;
    char buf[16384];
    uint64_t pos = from;
    while (rows.size() < limit && pos < end) {
        auto want = static_cast<size_t>(std::min<uint64_t>(sizeof(buf), end - pos));
        auto got = pread(fd.get(), buf, want, static_cast<off_t>(pos));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) system_error("read " + path.string());
        if (got == 0) break;
        pending.append(buf, static_cast<size_t>(got));
        pos += static_cast<uint64_t>(got);
        size_t start = 0;
        while (rows.size() < limit) {
            auto nl = pending.find('\n', start);
            if (nl == std::string::npos) break;
            if (nl - start > kMaxLine)
                throw Error("record too large at byte " + std::to_string(from) + " in " +
                            path.string());
            auto line = std::string_view(pending.data() + start, nl - start);
            auto item = Json::parse(line, nullptr, false);
            if (!item.is_object())
                throw Error("invalid record at byte " + std::to_string(from) + " in " +
                            path.string());
            from += (nl - start) + 1;
            rows.emplace_back(std::move(item), from);
            start = nl + 1;
        }
        pending.erase(0, start);
        if (pending.size() > kMaxLine)
            throw Error("record too large at byte " + std::to_string(from) + " in " +
                        path.string());
    }
    return rows;
}
Json lines(const fs::path& path, uint64_t& from, size_t limit, LineLock lock) {
    Json rows = Json::array();
    for (auto& [item, off] : lines_with_offsets(path, from, limit, lock)) {
        (void)off;
        rows.push_back(std::move(item));
    }
    return rows;
}
Json lines(const fs::path& path, LineLock lock) {
    uint64_t from = 0;
    return lines(path, from, SIZE_MAX, lock);
}

std::string next_id(const Paths& paths) {
    static const std::vector<std::string> colors = {
        "iron", "red",   "amber", "mist",  "blue",  "silver", "black", "snow",
        "jade", "gold",  "lunar", "quiet", "swift", "dawn",   "onyx",  "sun",
        "pine", "stone", "ember", "deep",  "teal",  "polar",  "solar", "north"};
    static const std::vector<std::string> animals = {
        "fox",   "hawk",  "ant",  "owl",   "wolf",   "stag", "otter", "bear",
        "tiger", "tern",  "lynx", "raven", "falcon", "orca", "eagle", "panda",
        "frog",  "crane", "jay",  "swan",  "lion",   "kite", "bee",   "seal"};
    std::set<std::string> used;
    std::error_code ws_ec;
    for (auto it = fs::directory_iterator(paths.home / "workspaces", ws_ec);
         !ws_ec && it != fs::directory_iterator(); it.increment(ws_ec)) {
        auto ws_path = it->path();
        std::error_code dir_ec;
        auto dir = ws_path / "run";
        if (fs::is_directory(dir, dir_ec) && !dir_ec) {
            for (auto fit = fs::directory_iterator(dir, dir_ec);
                 !dir_ec && fit != fs::directory_iterator(); fit.increment(dir_ec)) {
                auto p = fit->path();
                if (p.string().ends_with(".meta.json")) used.insert(p.stem().stem().string());
            }
        }
        std::error_code swdir_ec;
        auto swdir = ws_path / "swarms";
        if (fs::is_directory(swdir, swdir_ec) && !swdir_ec) {
            for (auto fit = fs::directory_iterator(swdir, swdir_ec);
                 !swdir_ec && fit != fs::directory_iterator(); fit.increment(swdir_ec)) {
                auto p = fit->path();
                if (!p.string().ends_with(".meta.json")) continue;
                used.insert(p.stem().stem().string());
                try {
                    auto meta = load_json(p);
                    if (auto name = meta.value("name", std::string{}); !name.empty())
                        used.insert(std::move(name));
                } catch (...) {
                }
            }
        }
        std::error_code sdir_ec;
        auto sdir = ws_path / "sessions";
        if (fs::is_directory(sdir, sdir_ec) && !sdir_ec) {
            for (auto fit = fs::directory_iterator(sdir, sdir_ec);
                 !sdir_ec && fit != fs::directory_iterator(); fit.increment(sdir_ec)) {
                auto p = fit->path();
                if (p.extension() == ".jsonl") used.insert(p.stem().string());
            }
        }
    }
    auto start = std::random_device{}() % (colors.size() * animals.size());
    for (size_t i = 0;; ++i) {
        size_t k = start + i;
        auto id = colors[(k / animals.size()) % colors.size()] + "-" + animals[k % animals.size()];
        if (i >= colors.size() * animals.size())
            id += "-" + std::to_string(i / (colors.size() * animals.size()) + 1);
        if (!used.contains(id)) return id;
    }
}
}
