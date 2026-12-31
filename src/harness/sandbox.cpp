#include "harness/sandbox.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace kilncode {
namespace {

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return out;
}

enum class EnvSandboxPolicy { Default, Off, Strict };

EnvSandboxPolicy env_sandbox_policy() {
    const char* raw = std::getenv("KILNCODE_SANDBOX");
    if (!raw || !*raw) return EnvSandboxPolicy::Default;
    auto val = lower_ascii(trim(raw));
    if (val == "off" || val == "0" || val == "false" || val == "disabled" || val == "none")
        return EnvSandboxPolicy::Off;
    if (val == "strict") return EnvSandboxPolicy::Strict;
    return EnvSandboxPolicy::Default;
}

bool is_path_equal_or_under(const fs::path& candidate, const fs::path& base) {
    auto nc = candidate.lexically_normal();
    auto nb = base.lexically_normal();
    auto it_c = nc.begin();
    auto it_b = nb.begin();
    for (; it_b != nb.end(); ++it_b, ++it_c) {
        if (it_b->empty()) continue;
        while (it_c != nc.end() && it_c->empty())
            ++it_c;
        if (it_c == nc.end() || *it_c != *it_b) return false;
    }
    return true;
}

// Resolve symlinks up to max_hops with cycle detection (matching Codex protected_targets).
std::optional<fs::path> resolve_symlink_chain(const fs::path& start, int max_hops = 40) {
    fs::path cur = start;
    std::set<std::string> seen;
    for (int hop = 0; hop < max_hops; ++hop) {
        std::error_code ec;
        auto st = fs::symlink_status(cur, ec);
        if (ec) {
            if (hop > 0 && ec == std::errc::no_such_file_or_directory)
                return cur.lexically_normal();
            return std::nullopt;
        }
        if (!fs::is_symlink(st)) return cur.lexically_normal();
        auto key = cur.lexically_normal().string();
        if (!seen.insert(key).second) return std::nullopt; // cycle
        auto target = fs::read_symlink(cur, ec);
        if (ec) return std::nullopt;
        cur = target.is_absolute() ? target : (cur.parent_path() / target);
        cur = cur.lexically_normal();
    }
    return std::nullopt;
}

// If .git is a gitdir pointer file (worktree/submodule), resolve its target path.
std::optional<fs::path> resolve_gitdir_pointer(const fs::path& workspace_root,
                                               const fs::path& dot_git_file) {
    std::ifstream in(dot_git_file, std::ios::binary);
    if (!in) return std::nullopt;
    std::string line;
    if (!std::getline(in, line)) return std::nullopt;
    auto trimmed = trim(line);
    constexpr std::string_view kPrefix = "gitdir:";
    if (trimmed.size() <= kPrefix.size() || lower_ascii(trimmed.substr(0, kPrefix.size())) != kPrefix)
        return std::nullopt;
    auto raw_target = trim(trimmed.substr(kPrefix.size()));
    if (raw_target.empty()) return std::nullopt;
    fs::path target(raw_target);
    if (target.is_relative()) target = workspace_root / target;
    target = target.lexically_normal();
    if (auto resolved = resolve_symlink_chain(target)) return resolved;
    return target;
}

std::vector<std::string> protected_metadata_names(bool allow_git_write) {
    std::vector<std::string> names = {".kilncode", ".agents", ".aws"};
    if (!allow_git_write) names.push_back(".git");
    return names;
}

#ifdef __linux__

std::mutex g_placeholder_mu;
std::map<std::string, int> g_placeholder_refs;

struct PlaceholderHold final : SandboxHold {
    std::vector<std::string> paths;
    ~PlaceholderHold() override {
        std::lock_guard<std::mutex> lock(g_placeholder_mu);
        for (const auto& p : paths) {
            auto it = g_placeholder_refs.find(p);
            if (it == g_placeholder_refs.end()) continue;
            if (--(it->second) <= 0) {
                g_placeholder_refs.erase(it);
                ::rmdir(p.c_str()); // removes ONLY if empty
            }
        }
    }
};

enum class PlaceholderCheck { Reused, Created, ExistsReal, Failed };

// Atomically checks if `p` is an active synthetic placeholder (bumping its refcount),
// exists as a real host entry, or is missing (creating & refcounting an empty placeholder dir).
PlaceholderCheck inspect_or_acquire_placeholder(const fs::path& p, PlaceholderHold& hold) {
    const std::string key = p.lexically_normal().string();
    std::lock_guard<std::mutex> lock(g_placeholder_mu);
    auto it = g_placeholder_refs.find(key);
    if (it != g_placeholder_refs.end()) {
        struct stat st{};
        if (::lstat(key.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            ++(it->second);
            hold.paths.push_back(key);
            return PlaceholderCheck::Reused;
        }
        g_placeholder_refs.erase(it);
    }
    struct stat st{};
    if (::lstat(key.c_str(), &st) == 0) return PlaceholderCheck::ExistsReal;
    if (errno != ENOENT) return PlaceholderCheck::Failed;
    if (::mkdir(key.c_str(), 0700) == 0) {
        g_placeholder_refs[key] = 1;
        hold.paths.push_back(key);
        return PlaceholderCheck::Created;
    }
    if (errno == EEXIST) return PlaceholderCheck::ExistsReal;
    return PlaceholderCheck::Failed;
}

struct MountInfoEntry {
    std::string mount_point;
    unsigned long preserve_flags = 0;
    bool read_only = false;
};

std::string unescape_mountinfo_path(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size() && raw[i + 1] >= '0' && raw[i + 1] <= '7' &&
            raw[i + 2] >= '0' && raw[i + 2] <= '7' && raw[i + 3] >= '0' && raw[i + 3] <= '7') {
            int val = (raw[i + 1] - '0') * 64 + (raw[i + 2] - '0') * 8 + (raw[i + 3] - '0');
            out.push_back(static_cast<char>(val));
            i += 3;
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

void parse_mount_opts(std::string_view opts, unsigned long& flags, bool& ro) {
    size_t pos = 0;
    while (pos < opts.size()) {
        auto comma = opts.find(',', pos);
        auto tok = comma == opts.npos ? opts.substr(pos) : opts.substr(pos, comma - pos);
        if (tok == "ro") ro = true;
        else if (tok == "nosuid") flags |= MS_NOSUID;
        else if (tok == "nodev") flags |= MS_NODEV;
        else if (tok == "noexec") flags |= MS_NOEXEC;
        else if (tok == "noatime") flags |= MS_NOATIME;
        else if (tok == "nodiratime") flags |= MS_NODIRATIME;
        else if (tok == "relatime") flags |= MS_RELATIME;
        else if (tok == "strictatime") flags |= MS_STRICTATIME;
        if (comma == opts.npos) break;
        pos = comma + 1;
    }
}

std::vector<MountInfoEntry> read_mountinfo() {
    std::vector<MountInfoEntry> out;
    std::ifstream in("/proc/self/mountinfo");
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream iss(line);
        std::string id, parent_id, dev, root, mnt, opts;
        if (!(iss >> id >> parent_id >> dev >> root >> mnt >> opts)) continue;
        MountInfoEntry e;
        e.mount_point = unescape_mountinfo_path(mnt);
        parse_mount_opts(opts, e.preserve_flags, e.read_only);
        out.push_back(std::move(e));
    }
    return out;
}

unsigned long preserve_flags_for(const std::vector<MountInfoEntry>& mounts, const fs::path& target) {
    size_t best_len = 0;
    unsigned long best_flags = 0;
    const std::string t = target.lexically_normal().string();
    for (const auto& m : mounts) {
        if (m.mount_point.empty()) continue;
        bool match = false;
        if (m.mount_point == "/") {
            match = !t.empty() && t.front() == '/';
        } else if (t == m.mount_point ||
                   (t.size() > m.mount_point.size() && t.starts_with(m.mount_point) &&
                    t[m.mount_point.size()] == '/')) {
            match = true;
        }
        if (match && m.mount_point.size() >= best_len) {
            best_len = m.mount_point.size();
            best_flags = m.preserve_flags;
        }
    }
    return best_flags;
}

std::string pick_stage_dir(const fs::path& workspace_root) {
    static constexpr const char* kCandidates[] = {
        "/var/tmp", "/media", "/srv", "/mnt", "/opt", "/tmp", "/run",
    };
    for (const char* cand : kCandidates) {
        fs::path p(cand);
        std::error_code ec;
        auto st = fs::symlink_status(p, ec);
        if (ec || fs::is_symlink(st) || !fs::is_directory(st)) continue;
        if (is_path_equal_or_under(workspace_root, p) || is_path_equal_or_under(p, workspace_root))
            continue;
        return p.string();
    }
    return {};
}

// Async-signal-safe write of a precomputed string to /proc/self/*.
int write_proc_raw(const char* path, const char* data, size_t len) noexcept {
    int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = ::write(fd, data, len);
    int saved = errno;
    ::close(fd);
    errno = saved;
    return (n == static_cast<ssize_t>(len)) ? 0 : -1;
}

bool probe_linux_sandbox_once() {
    std::string stage = pick_stage_dir(fs::path("/"));
    // Pick any existing dir for a minimal probe (no workspace bind needed).
    if (stage.empty()) {
        for (const char* cand : {"/var/tmp", "/media", "/srv", "/mnt", "/tmp"}) {
            struct stat st{};
            if (::lstat(cand, &st) == 0 && S_ISDIR(st.st_mode)) {
                stage = cand;
                break;
            }
        }
    }
    if (stage.empty()) return false;

    const uid_t uid = ::getuid();
    const gid_t gid = ::getgid();
    const std::string uid_map = std::to_string(uid) + " " + std::to_string(uid) + " 1\n";
    const std::string gid_map = std::to_string(gid) + " " + std::to_string(gid) + " 1\n";
    const std::string newroot = stage + "/root";
    const std::string newroot_stage = newroot + stage;
    const auto mounts = read_mountinfo();
    const unsigned long root_flags = preserve_flags_for(mounts, "/");

    pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) ::_exit(10);
        (void)write_proc_raw("/proc/self/setgroups", "deny", 4);
        if (write_proc_raw("/proc/self/uid_map", uid_map.data(), uid_map.size()) != 0) ::_exit(11);
        if (write_proc_raw("/proc/self/gid_map", gid_map.data(), gid_map.size()) != 0) ::_exit(12);
        if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) ::_exit(13);
        if (::mount("tmpfs", stage.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "size=4m") != 0)
            ::_exit(14);
        if (::mkdir(newroot.c_str(), 0755) != 0) ::_exit(15);
        if (::mount("/", newroot.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) ::_exit(16);
        (void)::umount2(newroot_stage.c_str(), MNT_DETACH);
        if (::mount(nullptr, newroot.c_str(), nullptr,
                    MS_BIND | MS_REMOUNT | MS_RDONLY | root_flags, nullptr) != 0)
            ::_exit(17);
        if (::chdir(newroot.c_str()) != 0) ::_exit(18);
        if (::syscall(SYS_pivot_root, ".", ".") != 0) ::_exit(19);
        if (::umount2(".", MNT_DETACH) != 0) ::_exit(20);
        if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) ::_exit(21);
        ::_exit(0);
    }
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

#elif defined(__APPLE__)

std::string escape_sbpl_regex(std::string_view text) {
    std::string out;
    out.reserve(text.size() * 2);
    for (char c : text) {
        switch (c) {
        case '\\':
        case '^':
        case '$':
        case '.':
        case '|':
        case '?':
        case '*':
        case '+':
        case '(':
        case ')':
        case '[':
        case ']':
        case '{':
        case '}':
            out.push_back('\\');
            out.push_back(c);
            break;
        case '"':
            out += "\\\"";
            break;
        default:
            out.push_back(c);
            break;
        }
    }
    return out;
}

void build_macos_seatbelt_plan(SandboxPlan& plan, const SandboxSpec& spec, const fs::path& ws) {
    std::string root = ws.string();
    while (root.size() > 1 && root.ends_with('/'))
        root.pop_back();

    std::ostringstream sb;
    sb << "(version 1)\n"
       << "(deny default)\n"
       << "(allow process-exec)\n"
       << "(allow process-fork)\n"
       << "(allow signal (target same-sandbox))\n"
       << "(allow process-info* (target same-sandbox))\n"
       << "(allow file-read*)\n"
       << "(allow sysctl-read)\n"
       << "(allow mach-lookup)\n"
       << "(allow ipc-posix-sem)\n"
       << "(allow file-write-data\n"
       << "  (require-all (path \"/dev/null\") (vnode-type CHARACTER-DEVICE)))\n"
       << "(allow pseudo-tty)\n"
       << "(allow file-read* file-write* file-ioctl (literal \"/dev/ptmx\"))\n"
       << "(allow file-read* file-write* file-ioctl (regex #\"^/dev/ttys[0-9]+$\"))\n";

    if (!spec.isolate_network) {
        sb << "(allow network*)\n"
           << "(allow system-socket)\n";
    } else {
        sb << "(allow system-socket (socket-domain AF_UNIX))\n"
           << "(allow network-bind (local unix-socket))\n"
           << "(allow network-outbound (remote unix-socket))\n";
    }

    plan.seatbelt_params.push_back("WRITABLE_ROOT_0=" + root);
    std::vector<std::string> excludes;
    const auto protected_names = protected_metadata_names(spec.allow_git_write);
    size_t ex_idx = 0;

    auto add_excluded = [&](const fs::path& p) {
        const std::string param_name = "WRITABLE_ROOT_0_EXCLUDED_" + std::to_string(ex_idx++);
        plan.seatbelt_params.push_back(param_name + "=" + p.lexically_normal().string());
        excludes.push_back("(require-not (literal (param \"" + param_name + "\")))");
        excludes.push_back("(require-not (subpath (param \"" + param_name + "\")))");
    };

    const std::string escaped_root = escape_sbpl_regex(root);
    for (const auto& name : protected_names) {
        const fs::path candidate = ws / name;
        add_excluded(candidate);
        std::error_code ec;
        auto st = fs::symlink_status(candidate, ec);
        if (!ec && fs::is_symlink(st)) {
            if (auto resolved = resolve_symlink_chain(candidate)) {
                if (is_path_equal_or_under(*resolved, ws)) add_excluded(*resolved);
            }
        } else if (!ec && name == ".git" && fs::is_regular_file(st)) {
            if (auto gitdir = resolve_gitdir_pointer(ws, candidate)) {
                if (is_path_equal_or_under(*gitdir, ws)) add_excluded(*gitdir);
            }
        }
        const std::string escaped_name = escape_sbpl_regex(name);
        excludes.push_back("(require-not (regex #\"^" + escaped_root + "/" + escaped_name +
                           "(/.*)?$\"))");
    }

    sb << "(allow file-write*\n  (require-all (subpath (param \"WRITABLE_ROOT_0\"))";
    for (const auto& ex : excludes)
        sb << "\n    " << ex;
    sb << "))\n";

    // Allow /private/tmp only when workspace is not located under /private/tmp or /tmp.
    const fs::path priv_tmp("/private/tmp");
    const fs::path plain_tmp("/tmp");
    if (!is_path_equal_or_under(ws, priv_tmp) && !is_path_equal_or_under(ws, plain_tmp)) {
        sb << "(allow file-write* (subpath \"/private/tmp\") (subpath \"/private/var/tmp\"))\n";
    }

    // Prevent unlinking/renaming workspace root directory itself or abusing fcntl/TIOCSTI.
    sb << "(deny file-write-unlink (require-all (literal (param \"WRITABLE_ROOT_0\")) "
          "(vnode-type DIRECTORY)))\n"
       << "(deny system-fcntl (fcntl-command 80 110))\n";

    plan.seatbelt_profile = sb.str();
}

#endif

} // namespace

bool sandbox_available() {
    if (env_sandbox_policy() == EnvSandboxPolicy::Off) return false;
#ifdef __linux__
    static const bool supported = probe_linux_sandbox_once();
    return supported;
#elif defined(__APPLE__)
    static const bool supported = (::access("/usr/bin/sandbox-exec", X_OK) == 0);
    return supported;
#else
    return false;
#endif
}

SandboxPlan prepare_sandbox_plan(const SandboxSpec& spec) {
    SandboxPlan plan;
    plan.mode = spec.mode;
    plan.isolate_network = spec.isolate_network;

    const auto env_policy = env_sandbox_policy();
    if (env_policy == EnvSandboxPolicy::Off) return plan;
    plan.strict = (env_policy == EnvSandboxPolicy::Strict);
    if (spec.mode != SandboxMode::WorkspaceWrite) return plan;

    if (!sandbox_available()) {
        if (plan.strict) throw Error("OS sandbox requested in strict mode but unavailable");
        return plan;
    }

    fs::path ws_input = spec.workspace_root;
    if (ws_input.empty()) {
        std::error_code ec;
        ws_input = fs::current_path(ec);
    }
    std::error_code ec;
    fs::path ws = fs::canonical(ws_input, ec);
    if (ec || !fs::is_directory(ws)) {
        if (plan.strict) throw Error("cannot resolve sandbox workspace root: " + ws_input.string());
        return plan;
    }

    fs::path chdir_target = ws;
    if (!spec.chdir_path.empty()) {
        std::error_code cec;
        fs::path resolved_cd = fs::canonical(spec.chdir_path, cec);
        if (!cec && fs::is_directory(resolved_cd) && is_path_equal_or_under(resolved_cd, ws))
            chdir_target = resolved_cd;
    }

    plan.workspace_root = ws.string();
    plan.chdir_path = chdir_target.string();

#ifdef __linux__
    std::string stage = pick_stage_dir(ws);
    if (stage.empty()) {
        if (plan.strict) throw Error("no staging mountpoint available for Linux sandbox");
        return plan;
    }

    const uid_t uid = ::getuid();
    const gid_t gid = ::getgid();
    plan.uid_map = std::to_string(uid) + " " + std::to_string(uid) + " 1\n";
    plan.gid_map = std::to_string(gid) + " " + std::to_string(gid) + " 1\n";
    plan.stage_dir = stage;
    plan.newroot_dir = stage + "/root";
    plan.newroot_stage_dir = plan.newroot_dir + stage;
    plan.newroot_workspace = plan.newroot_dir + plan.workspace_root;
    plan.newroot_tmp = plan.newroot_dir + "/tmp";
    plan.newroot_var_tmp = plan.newroot_dir + "/var/tmp";

    const auto mounts = read_mountinfo();
    plan.root_preserve_flags = preserve_flags_for(mounts, "/");

    const fs::path tmp_root("/tmp");
    const bool ws_in_tmp = (ws != tmp_root) && is_path_equal_or_under(ws, tmp_root);
    const bool ws_direct_child_of_tmp = ws_in_tmp && (ws.parent_path() == tmp_root);

    if (ws_direct_child_of_tmp) {
        // Parent `..` IS `/tmp`: keep `/tmp` read-only so `../escape` returns EROFS,
        // and provide a sandbox-private writable `/var/tmp` via TMPDIR.
        plan.mount_private_tmp = false;
        plan.mount_private_var_tmp = true;
        plan.env_overrides.push_back("TMPDIR=/var/tmp");
    } else {
        // Mount a fresh sandbox-private tmpfs on `/tmp`. If workspace is `/tmp/a/.../repo`,
        // recreate intermediate dirs and seal every parent dir RO before binding workspace RW.
        plan.mount_private_tmp = true;
        plan.mount_private_var_tmp = false;
        plan.env_overrides.push_back("TMPDIR=/tmp");
        if (ws_in_tmp) {
            fs::path rel = ws.lexically_relative(tmp_root);
            fs::path cur = fs::path(plan.newroot_tmp);
            std::vector<std::string> chain;
            for (const auto& part : rel) {
                if (part.empty() || part == ".") continue;
                cur /= part;
                chain.push_back(cur.string());
            }
            plan.tmp_mkdir_chain = chain;
            // Every intermediate directory strictly above workspace becomes RO (outer-to-inner).
            if (chain.size() > 1) {
                plan.tmp_parent_ro.assign(chain.begin(), chain.end() - 1);
            }
        }
    }

    // Collect non-pseudo host submounts to remount RO under newroot (handles separate /home, /var, etc.).
    std::set<std::string> seen_sub;
    for (const auto& m : mounts) {
        if (m.mount_point.empty() || m.mount_point == "/" || m.read_only) continue;
        const fs::path mp(m.mount_point);
        if (is_path_equal_or_under(mp, "/dev") || is_path_equal_or_under(mp, "/proc") ||
            is_path_equal_or_under(mp, "/sys") || is_path_equal_or_under(mp, stage))
            continue;
        if (plan.mount_private_tmp && is_path_equal_or_under(mp, "/tmp")) continue;
        if (plan.mount_private_var_tmp && is_path_equal_or_under(mp, "/var/tmp")) continue;
        if (mp != ws && is_path_equal_or_under(mp, ws)) continue;
        if (!seen_sub.insert(m.mount_point).second) continue;

        SandboxSubmountRo sub;
        sub.newroot_target = plan.newroot_dir + m.mount_point;
        sub.preserve_flags = m.preserve_flags;
        sub.required = is_path_equal_or_under(ws, mp);
        plan.extra_ro_submounts.push_back(std::move(sub));
    }
    std::sort(plan.extra_ro_submounts.begin(), plan.extra_ro_submounts.end(),
              [](const SandboxSubmountRo& a, const SandboxSubmountRo& b) {
                  return a.newroot_target.size() < b.newroot_target.size();
              });

    auto hold = std::make_shared<PlaceholderHold>();
    std::set<std::string> seen_masks;
    auto add_existing_mask = [&](const fs::path& p, bool is_dir) {
        std::string key = p.lexically_normal().string();
        if (!seen_masks.insert(key).second) return;
        SandboxRoMask mask;
        mask.host_source = key;
        mask.newroot_target = plan.newroot_dir + key;
        mask.use_ro_tmpfs = false;
        mask.is_dir = is_dir;
        mask.preserve_flags = preserve_flags_for(mounts, p);
        plan.ro_masks.push_back(std::move(mask));
    };
    auto add_tmpfs_mask = [&](const fs::path& p) {
        std::string key = p.lexically_normal().string();
        if (!seen_masks.insert(key).second) return;
        SandboxRoMask mask;
        mask.newroot_target = plan.newroot_dir + key;
        mask.use_ro_tmpfs = true;
        mask.is_dir = true;
        plan.ro_masks.push_back(std::move(mask));
    };

    for (const auto& name : protected_metadata_names(spec.allow_git_write)) {
        const fs::path candidate = ws / name;
        const auto ph = inspect_or_acquire_placeholder(candidate, *hold);
        if (ph == PlaceholderCheck::Reused || ph == PlaceholderCheck::Created) {
            add_tmpfs_mask(candidate);
            continue;
        }
        if (ph == PlaceholderCheck::Failed) continue;

        std::error_code sec;
        auto st = fs::symlink_status(candidate, sec);
        if (!sec && fs::is_symlink(st)) {
            if (auto resolved = resolve_symlink_chain(candidate)) {
                if (is_path_equal_or_under(*resolved, ws) && *resolved != ws) {
                    const auto rph = inspect_or_acquire_placeholder(*resolved, *hold);
                    if (rph == PlaceholderCheck::Reused || rph == PlaceholderCheck::Created) {
                        add_tmpfs_mask(*resolved);
                    } else if (rph == PlaceholderCheck::ExistsReal) {
                        std::error_code tec;
                        auto tst = fs::symlink_status(*resolved, tec);
                        if (!tec && (fs::is_directory(tst) || fs::is_regular_file(tst)))
                            add_existing_mask(*resolved, fs::is_directory(tst));
                    }
                }
            }
        } else if (!sec && fs::is_directory(st)) {
            add_existing_mask(candidate, true);
        } else if (!sec && fs::is_regular_file(st)) {
            add_existing_mask(candidate, false);
            if (name == ".git") {
                if (auto gitdir = resolve_gitdir_pointer(ws, candidate)) {
                    if (is_path_equal_or_under(*gitdir, ws) && *gitdir != ws) {
                        std::error_code gec;
                        auto gst = fs::symlink_status(*gitdir, gec);
                        if (!gec && (fs::is_directory(gst) || fs::is_regular_file(gst))) {
                            add_existing_mask(*gitdir, fs::is_directory(gst));
                        }
                    }
                }
            }
        }
    }

    std::sort(plan.ro_masks.begin(), plan.ro_masks.end(),
              [](const SandboxRoMask& a, const SandboxRoMask& b) {
                  return a.newroot_target.size() < b.newroot_target.size();
              });

    if (!hold->paths.empty()) plan.hold = std::move(hold);
    plan.enabled = true;
#elif defined(__APPLE__)
    build_macos_seatbelt_plan(plan, spec, ws);
    plan.enabled = !plan.seatbelt_profile.empty();
#endif

    return plan;
}

int apply_sandbox_in_child(const SandboxPlan& plan) noexcept {
    if (!plan.enabled) return 0;
#ifdef __linux__
    const int ns_flags = CLONE_NEWUSER | CLONE_NEWNS | (plan.isolate_network ? CLONE_NEWNET : 0);
    if (::unshare(ns_flags) != 0) {
        return -2; // namespace unchanged; caller may fall back if !plan.strict
    }

    (void)write_proc_raw("/proc/self/setgroups", "deny", 4);
    if (write_proc_raw("/proc/self/uid_map", plan.uid_map.data(), plan.uid_map.size()) != 0)
        return -1;
    if (write_proc_raw("/proc/self/gid_map", plan.gid_map.data(), plan.gid_map.size()) != 0)
        return -1;

    if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) return -1;
    if (::mount("tmpfs", plan.stage_dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "size=4m") != 0)
        return -1;
    if (::mkdir(plan.newroot_dir.c_str(), 0755) != 0) return -1;
    if (::mount("/", plan.newroot_dir.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) return -1;
    (void)::umount2(plan.newroot_stage_dir.c_str(), MNT_DETACH);

    for (const auto& sub : plan.extra_ro_submounts) {
        if (::mount(nullptr, sub.newroot_target.c_str(), nullptr,
                    MS_BIND | MS_REMOUNT | MS_RDONLY | sub.preserve_flags, nullptr) != 0 &&
            sub.required) {
            return -1;
        }
    }

    if (plan.mount_private_tmp) {
        if (::mount("tmpfs", plan.newroot_tmp.c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                    "size=128m,mode=1777") != 0)
            return -1;
        for (const auto& dir : plan.tmp_mkdir_chain) {
            if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return -1;
        }
        for (const auto& parent : plan.tmp_parent_ro) {
            if (::mount(parent.c_str(), parent.c_str(), nullptr, MS_BIND, nullptr) != 0) return -1;
            if (::mount(nullptr, parent.c_str(), nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY,
                        nullptr) != 0)
                return -1;
        }
    }
    if (plan.mount_private_var_tmp) {
        if (::mount("tmpfs", plan.newroot_var_tmp.c_str(), "tmpfs", MS_NOSUID | MS_NODEV,
                    "size=128m,mode=1777") != 0)
            return -1;
    }

    // Bind real workspace RW on top of the RO root / RO parent chain.
    if (::mount(plan.workspace_root.c_str(), plan.newroot_workspace.c_str(), nullptr,
                MS_BIND | MS_REC, nullptr) != 0)
        return -1;

    // Seal protected metadata subpaths RO (outer-to-inner).
    for (const auto& mask : plan.ro_masks) {
        if (mask.use_ro_tmpfs) {
            if (::mount("tmpfs", mask.newroot_target.c_str(), "tmpfs",
                        MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=4k,mode=555") != 0)
                return -1;
            if (::mount(nullptr, mask.newroot_target.c_str(), nullptr,
                        MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC,
                        nullptr) != 0)
                return -1;
        } else {
            const unsigned long bind_flags = mask.is_dir ? (MS_BIND | MS_REC) : MS_BIND;
            if (::mount(mask.host_source.c_str(), mask.newroot_target.c_str(), nullptr, bind_flags,
                        nullptr) != 0)
                return -1;
            if (::mount(nullptr, mask.newroot_target.c_str(), nullptr,
                        MS_BIND | MS_REMOUNT | MS_RDONLY | mask.preserve_flags, nullptr) != 0)
                return -1;
        }
    }

    // Remount newroot / itself read-only (non-recursive: preserves RW workspace & /dev/pts).
    if (::mount(nullptr, plan.newroot_dir.c_str(), nullptr,
                MS_BIND | MS_REMOUNT | MS_RDONLY | plan.root_preserve_flags, nullptr) != 0)
        return -1;

    if (::chdir(plan.newroot_dir.c_str()) != 0) return -1;
    if (::syscall(SYS_pivot_root, ".", ".") != 0) return -1;
    if (::umount2(".", MNT_DETACH) != 0) return -1;
    if (::chdir(plan.chdir_path.c_str()) != 0) return -1;
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return -1;
    return 0;
#else
    return 0;
#endif
}

std::vector<std::string> wrap_sandbox_argv(const SandboxPlan& plan,
                                           const std::vector<std::string>& argv) {
    if (!plan.enabled || argv.empty()) return argv;
#ifdef __APPLE__
    std::vector<std::string> wrapped;
    wrapped.reserve(4 + plan.seatbelt_params.size() + argv.size());
    wrapped.push_back("/usr/bin/sandbox-exec");
    wrapped.push_back("-p");
    wrapped.push_back(plan.seatbelt_profile);
    for (const auto& kv : plan.seatbelt_params)
        wrapped.push_back("-D" + kv);
    wrapped.push_back("--");
    wrapped.insert(wrapped.end(), argv.begin(), argv.end());
    return wrapped;
#else
    return argv;
#endif
}

} // namespace kilncode
