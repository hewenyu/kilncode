#include "corps/uds.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

namespace kilncode {
namespace {
void cloexec(int fd) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) system_error("set close-on-exec");
}
Fd new_socket() {
    Fd sock(socket(AF_UNIX, SOCK_STREAM, 0));
    if (!sock) system_error("create local socket");
    cloexec(sock.get());
    return sock;
}

// On Linux a descriptor path also supports home directories longer than sun_path.
void address(int fd, const fs::path& file, bool bind_socket) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    auto path = file.string();
#ifdef __linux__
    Fd parent;
    if (path.size() >= sizeof(addr.sun_path)) {
        parent = Fd(open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!parent) system_error("open socket directory");
        path = "/proc/self/fd/" + std::to_string(parent.get()) + "/" + file.filename().string();
    }
#else
    // Use a private short alias for bind/connect without changing another thread's cwd.
    struct Alias {
        std::string dir;
        ~Alias() {
            if (dir.empty()) return;
            unlink((dir + "/d").c_str());
            rmdir(dir.c_str());
        }
    } alias;
    if (path.size() >= sizeof(addr.sun_path)) {
        char dir[] = "/tmp/kc-XXXXXX";
        if (!mkdtemp(dir)) system_error("create private socket alias");
        alias.dir = dir;
        auto link = alias.dir + "/d";
        if (symlink(file.parent_path().c_str(), link.c_str()) < 0)
            system_error("shorten socket address");
        path = link + "/" + file.filename().string();
    }
#endif
    if (path.size() >= sizeof(addr.sun_path))
        throw Error("UDS path too long; set a shorter KILNCODE_HOME");
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    auto a = reinterpret_cast<sockaddr*>(&addr);
    if ((bind_socket ? bind(fd, a, sizeof(addr)) : connect(fd, a, sizeof(addr))) < 0)
        system_error(bind_socket ? "bind corps socket" : "connect corps socket");
}
bool alive(Json& row, const fs::path& run) {
    auto id = row.at("corps_id").get<std::string>();
    check_id(id);
    auto pid = row.value("pid", 0);
    if (!row.value("online", false) && pid <= 0) return false;
    auto shared = lock_file(run / (id + ".lock"), LOCK_SH | LOCK_NB);
    if (!shared && pid > 0 && (kill(pid, 0) == 0 || errno == EPERM)) return true;
    if (shared && row.value("online", false)) {
        shared = Fd();
        auto owned = lock_file(run / (id + ".lock"), LOCK_EX | LOCK_NB);
        if (!owned && pid > 0 && (kill(pid, 0) == 0 || errno == EPERM)) return true;
        if (!owned) return false;
        auto file = run / (id + ".meta.json");
        auto latest = load_json(file);
        if (latest.value("pid", 0) == pid && latest.value("online", false)) {
            unlink((run / (id + ".sock")).c_str());
            latest["revision"] = latest.value("revision", uint64_t{}) + 1;
            latest["online"] = false;
            latest["pid"] = 0;
            latest["pending_approvals"] = Json::array();
            latest["active_units"] = Json::array();
            if (latest.value("status", "") != "halted") latest["status"] = "offline";
            atomic_json(file, latest);
            row = std::move(latest);
        }
    }
    return false;
}
}

void nonblocking(int fd) {
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) system_error("set nonblocking IO");
    cloexec(fd);
}
Json discover(const Paths& paths, bool all) {
    Json rows = Json::array();
    auto root = paths.home / "workspaces";
    if (!fs::exists(root)) return rows;
    for (auto& work : fs::directory_iterator(root)) {
        auto run = work.path() / "run";
        if ((!all && work.path() != paths.space) || work.is_symlink() || !fs::is_directory(run))
            continue;
        for (auto& file : fs::directory_iterator(run)) {
            if (!file.path().string().ends_with(".meta.json") || file.is_symlink()) continue;
            auto row = load_json(file.path());
            if (row.empty() || row.value("corps_id", "") != file.path().stem().stem().string())
                continue;
            row["online"] = alive(row, run);
            row["socket"] = (run / (row.value("corps_id", "") + ".sock")).string();
            rows.push_back(std::move(row));
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const Json& a, const Json& b) { return a.at("corps_id") < b.at("corps_id"); });
    return rows;
}
Json find_corps(const Paths& paths, const std::string& id, bool for_resume) {
    check_id(id);
    for (auto& row : discover(paths))
        if (row.at("corps_id") == id) return row;
    if (for_resume) {
        // A failed initial snapshot can leave just the startup header(s). Rebuild
        // only on explicit resume in this workspace, never guess later progress.
        auto history = lines(paths.sessions / (id + ".jsonl"));
        if (!history.empty()) {
            auto header = history.front().at("payload");
            bool startup = header.value("root", "") == paths.root.string() &&
                           header.value("role", "") == "commander" &&
                           !header.value("session_id", "").empty();
            for (const auto& e : history)
                startup = startup && e.at("type") == "session_meta" && e.at("actor") == id &&
                          e.at("payload").value("kind", "") == (e.at("seq") == 1 ? "open" : "resume") &&
                          e.at("payload").at("session_id") == header.at("session_id");
            if (startup) {
                header["online"] = false;
                return header;
            }
        }
    }
    throw Error("unknown corps: " + id);
}

Fd connect_socket(const fs::path& path) {
    auto fd = new_socket();
    address(fd.get(), path, false);
    nonblocking(fd.get());
    return fd;
}

std::string read_frame(int fd, std::string& bytes, bool* eof) {
    std::array<char, 8192> buf;
    for (;;) {
        auto end = bytes.find('\n');
        if (end != bytes.npos) {
            auto line = bytes.substr(0, end);
            bytes.erase(0, end + 1);
            return line;
        }
        auto n = read(fd, buf.data(), buf.size());
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return {};
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (eof && n == 0) {
                *eof = true;
                return {};
            }
            throw Error("local connection closed");
        }
        bytes.append(buf.data(), size_t(n));
        if (bytes.size() > 4 * 1024 * 1024) throw Error("local frame too large");
    }
}

namespace {
struct RpcRejected : Error {
    using Error::Error;
};
} // namespace

Json rpc(const fs::path& path, const Json& request, int timeout, const Pump& pump) {
    auto sock = connect_socket(path);
    std::string out = dump(request) + "\n", in;
    auto deadline = Clock::now() + std::chrono::milliseconds(timeout);
    for (;;) {
        if (pump) pump();
        if (Clock::now() >= deadline) throw Error("local RPC timed out");
        pollfd fd{sock.get(), static_cast<short>(out.empty() ? POLLIN : POLLOUT), 0};
        if (poll(&fd, 1, 30) <= 0) continue;
        if (!out.empty()) {
            auto n = write(fd.fd, out.data(), out.size());
            if (n < 0 && errno != EINTR && errno != EAGAIN) system_error("write local request");
            if (n > 0) out.erase(0, static_cast<size_t>(n));
        } else {
            auto line = read_frame(fd.fd, in);
            if (line.empty()) continue;
            auto reply = Json::parse(line);
            if (reply.value("ok", true) == false)
                throw RpcRejected(reply.value("error", "local request rejected"));
            return reply;
        }
    }
}

std::string enqueue(const fs::path& run, const std::string& to, const Json& msg) {
    check_id(to);
    auto from = msg.value("from", "");
    check_id(from);
    auto priority = msg.value("priority", "normal");
    if (priority != "urgent" && priority != "normal")
        throw Error("priority must be normal or urgent");
    auto content = msg.at("content").get<std::string>();
    if (trim(content).empty() || content.size() > 32768)
        throw Error("message must be 1..32768 bytes");
    auto kind = msg.value("kind", "instruction");
    if (kind != "instruction" && kind != "reply" && kind != "note")
        throw Error("invalid message kind");
    const bool has_caller_id = msg.contains("id");
    std::string id;
    if (has_caller_id) {
        if (!msg.at("id").is_string() || !identifier(msg.at("id").get<std::string>()))
            throw Error("invalid message ID");
        id = msg.at("id").get<std::string>();
    } else {
        id = new_id();
    }
    Json row = {{"id", id},           {"ts_ms", now_ms()},    {"from", from}, {"to", to},
                {"content", content}, {"priority", priority}, {"kind", kind}};
    if (msg.contains("in_reply_to")) {
        auto parent = msg.at("in_reply_to").get<std::string>();
        if (kind != "reply" || !identifier(parent)) throw Error("invalid reply ID");
        row["in_reply_to"] = parent;
    }
    auto inbox = run / (to + ".inbox.jsonl");
    if (has_caller_id) {
        Fd fd(open(inbox.c_str(), O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!fd) system_error("append " + inbox.string());
        while (flock(fd.get(), LOCK_EX) < 0) {
            if (errno == EINTR) continue;
            system_error("lock journal");
        }
        struct stat st{};
        if (fstat(fd.get(), &st) < 0 || !S_ISREG(st.st_mode))
            throw Error("not a regular file: " + inbox.string());
        std::string buf_all;
        char tmp[8192];
        off_t pos = 0;
        while (pos < st.st_size) {
            auto want = static_cast<size_t>(std::min<off_t>(sizeof(tmp), st.st_size - pos));
            auto got = pread(fd.get(), tmp, want, pos);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) system_error("read inbox");
            if (got == 0) break;
            buf_all.append(tmp, static_cast<size_t>(got));
            pos += got;
        }
        auto last_nl = buf_all.rfind('\n');
        const off_t boundary = (last_nl == std::string::npos) ? 0 : static_cast<off_t>(last_nl + 1);
        size_t start = 0;
        while (start < static_cast<size_t>(boundary)) {
            auto nl = buf_all.find('\n', start);
            if (nl == std::string::npos) break;
            auto item = Json::parse(std::string_view(buf_all.data() + start, nl - start), nullptr,
                                    false);
            if (item.is_object() && item.value("id", "") == id) return id;
            start = nl + 1;
        }
        if (boundary < st.st_size) preserve_line_tail(fd.get(), inbox, boundary);
        auto bytes = dump(row) + "\n";
        try {
            write_all(fd.get(), bytes);
        } catch (...) {
            if (ftruncate(fd.get(), boundary) < 0)
                system_error("rewind failed journal append");
            throw;
        }
        return id;
    }
    append_line(inbox, row);
    return id;
}
Json notify_peer(const Paths& paths, const std::string& to, const Json& message, const Pump& pump) {
    auto row = find_corps(paths, to);
    if (message.at("from") == to) throw Error("cannot send to yourself");
    Json msg = message;
    if (!msg.contains("id")) msg["id"] = new_id();
    auto id = msg.at("id").get<std::string>();
    auto sock = fs::path(row.at("socket").get<std::string>());
    if (row.at("online")) {
        try {
            return rpc(sock, msg, 3000, pump);
        } catch (const Cancelled&) {
            throw;
        } catch (const RpcRejected&) {
            throw;
        } catch (const Error&) {
            // Fall through to idempotent direct inbox enqueue on transport error/timeout.
        }
    }
    id = enqueue(sock.parent_path(), to, msg);
    return {{"ok", true}, {"id", id}, {"to", to}, {"queued", true}, {"online", false}};
}

Server::Server(const fs::path& path) : listener_(new_socket()), path_(path), owner_(getpid()) {
    nonblocking(listener_.get());
    unlink(path.c_str());
    address(listener_.get(), path, true);
    if (chmod(path.c_str(), 0600) < 0 || listen(listener_.get(), 48) < 0)
        system_error("start corps control socket");
}
Server::~Server() {
    if (getpid() == owner_) unlink(path_.c_str());
}
void Server::detach() {
    listener_ = Fd();
    peers_.clear();
}

void Server::flush(Connection& c) {
    while (!c.output.empty() && !c.dead) {
        auto n = write(c.fd.get(), c.output.data(), c.output.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) {
            c.dead = true;
            return;
        }
        c.active_at = Clock::now();
        c.output.erase(0, static_cast<size_t>(n));
    }
}
void Server::publish(const Json& e) {
    auto frame = dump(e) + "\n";
    for (auto& c : peers_)
        if (c.subscribed && !c.dead) {
            if (c.output.size() + frame.size() > 4 * 1024 * 1024) {
                c.dead = true;
                continue;
            }
            c.output += frame;
            flush(c);
        }
}
void Server::tick(const std::function<Json(const Json&)>& handle) {
    for (int n = 0; n < 16; ++n) {
        Fd client(accept(listener_.get(), nullptr, nullptr));
        if (!client) break;
        if (peers_.size() >= 128) continue;
        nonblocking(client.get());
        peers_.push_back({std::move(client), {}, {}, false, false, false, Clock::now()});
    }
    const auto now = Clock::now();
    for (auto& c : peers_) {
        if (c.dead) continue;
        try {
            if (!c.eof_in) {
                for (int n = 0; n < 8; ++n) {
                    auto line = read_frame(c.fd.get(), c.input, &c.eof_in);
                    if (line.empty()) break;
                    c.active_at = now;
                    Json reply;
                    try {
                        auto req = Json::parse(line);
                        if (req.at("op") == "subscribe") {
                            c.subscribed = true;
                            reply = {{"ok", true}, {"type", "subscribed"}};
                        } else {
                            reply = handle(req);
                            if (!reply.contains("ok")) reply["ok"] = true;
                        }
                    } catch (const InvalidEffort& e) {
                        reply = {
                            {"ok", false}, {"error", e.what()}, {"available_levels", e.available}};
                    } catch (const std::exception& e) {
                        reply = {{"ok", false}, {"error", clip(e.what(), 600)}};
                    }
                    c.output += dump(reply) + "\n";
                    flush(c);
                    if (c.output.size() > 4 * 1024 * 1024) {
                        c.dead = true;
                        break;
                    }
                }
            }
            flush(c);
            if (c.eof_in && c.output.empty()) c.dead = true;
            if (!c.subscribed && now - c.active_at > std::chrono::seconds(15)) c.dead = true;
        } catch (const std::exception&) {
            flush(c);
            c.dead = true;
        }
    }
    std::erase_if(peers_, [](auto& c) { return c.dead; });
}
}
