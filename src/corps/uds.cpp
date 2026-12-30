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
void address(int fd, const fs::path& file, bool bind_socket, bool* in_progress = nullptr) {
    if (in_progress) *in_progress = false;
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
        std::string base = "/tmp";
        if (const char* td = std::getenv("TMPDIR"); td && *td) {
            std::string candidate(td);
            while (candidate.size() > 1 && candidate.back() == '/') candidate.pop_back();
            std::error_code ec;
            if (!candidate.empty() && candidate.front() == '/' &&
                candidate.size() + sizeof("/kc-XXXXXX/d/") + file.filename().string().size() <
                    sizeof(addr.sun_path) &&
                fs::is_directory(candidate, ec) && !ec) {
                base = std::move(candidate);
            }
        }
        std::string tmpl = base + "/kc-XXXXXX";
        if (!mkdtemp(tmpl.data())) system_error("create private socket alias");
        alias.dir = std::move(tmpl);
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
    if ((bind_socket ? bind(fd, a, sizeof(addr)) : connect(fd, a, sizeof(addr))) < 0) {
        if (!bind_socket && (errno == EINPROGRESS || errno == EAGAIN)) {
            if (in_progress) {
                *in_progress = true;
                return;
            }
        }
        system_error(bind_socket ? "bind corps socket" : "connect corps socket");
    }
}
bool alive(Json& row, const fs::path& run, bool reap) {
    auto id = row.at("corps_id").get<std::string>();
    check_id(id);
    auto pid = row.value("pid", 0);
    if (!row.value("online", false) && pid <= 0) return false;
    if (!reap) {
        auto lock_path = run / (id + ".lock");
        Fd fd(open(lock_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        if (!fd) return false;
        if (flock(fd.get(), LOCK_SH | LOCK_NB) == 0) return false;
        return (errno == EWOULDBLOCK || errno == EAGAIN) && pid > 0 &&
               (kill(pid, 0) == 0 || errno == EPERM);
    }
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
            atomic_json(file, latest, true);
            row = std::move(latest);
        }
    }
    return false;
}
}

void nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        system_error("set nonblocking IO");
    cloexec(fd);
}
Json discover(const Paths& paths, bool all, bool reap, size_t* omitted) {
    Json rows = Json::array();
    auto root = paths.home / "workspaces";
    std::error_code ec;
    if (!fs::exists(root, ec) || ec) return rows;
    fs::directory_iterator work_it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) return rows;
    for (; work_it != fs::directory_iterator(); work_it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        try {
            const auto& work = *work_it;
            std::error_code item_ec;
            if ((!all && work.path() != paths.space) || work.is_symlink(item_ec) || item_ec)
                continue;
            auto run = work.path() / "run";
            if (!fs::is_directory(run, item_ec) || item_ec) continue;
            fs::directory_iterator file_it(run, fs::directory_options::skip_permission_denied,
                                           item_ec);
            if (item_ec) continue;
            for (; file_it != fs::directory_iterator(); file_it.increment(item_ec)) {
                if (item_ec) {
                    item_ec.clear();
                    continue;
                }
                try {
                    const auto& file = *file_it;
                    std::error_code file_ec;
                    if (!file.path().string().ends_with(".meta.json") ||
                        file.is_symlink(file_ec) || file_ec)
                        continue;
                    auto row = load_json(file.path());
                    if (row.empty() || !row.is_object() || !row.contains("corps_id") ||
                        !row.at("corps_id").is_string() ||
                        row.at("corps_id").get<std::string>() !=
                            file.path().stem().stem().string()) {
                        if (omitted) ++*omitted;
                        continue;
                    }
                    row["online"] = alive(row, run, reap);
                    if (!reap && !row.at("online").get<bool>()) {
                        row["pid"] = 0;
                        row["pending_approvals"] = Json::array();
                        row["active_units"] = Json::array();
                        if (row.value("status", "") != "halted") row["status"] = "offline";
                    }
                    row["socket"] =
                        (run / (row.at("corps_id").get<std::string>() + ".sock")).string();
                    rows.push_back(std::move(row));
                } catch (const std::exception&) {
                    if (omitted) ++*omitted;
                    continue;
                }
            }
        } catch (const std::exception&) {
            continue;
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const Json& a, const Json& b) { return a.at("corps_id") < b.at("corps_id"); });
    return rows;
}
Json find_corps(const Paths& paths, const std::string& id, bool for_resume, bool reap) {
    check_id(id);
    for (auto& row : discover(paths, true, reap))
        if (row.at("corps_id") == id) return row;
    if (for_resume) {
        // A failed initial snapshot can leave just the startup header(s). Rebuild
        // only on explicit resume in this workspace, never guess later progress.
        auto history = lines(paths.sessions / (id + ".jsonl"), LineLock::Session);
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
                header["corps_id"] = id;
                header["socket"] = paths.socket(id).string();
                header["online"] = false;
                return header;
            }
        }
    }
    throw UnknownCorps("unknown corps: " + id);
}

Fd connect_socket(const fs::path& path, bool* in_progress, int timeout_ms) {
    if (interrupted || terminating) throw Cancelled("interrupted");
    auto fd = new_socket();
    nonblocking(fd.get());
    bool connecting = false;
    address(fd.get(), path, false, &connecting);
    if (in_progress) {
        *in_progress = connecting;
        return fd;
    }
    if (connecting) {
        auto deadline = Clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
        for (;;) {
            if (interrupted || terminating) throw Cancelled("interrupted");
            auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            if (left <= 0) throw Error("connect corps socket timed out");
            pollfd pfd{fd.get(), POLLOUT, 0};
            auto rc = poll(&pfd, 1, static_cast<int>(std::min<int64_t>(left, 50)));
            if (rc < 0 && errno == EINTR) continue;
            if (rc < 0) system_error("poll corps socket");
            if (rc == 0) continue;
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &err, &len) < 0)
                system_error("check corps socket");
            if (err != 0) {
                errno = err;
                system_error("connect corps socket");
            }
            break;
        }
    }
    return fd;
}

FrameStatus read_frame_ex(int fd, std::string& bytes, std::string& out) {
    constexpr size_t kMaxFrame = 4 * 1024 * 1024;
    out.clear();
    std::array<char, 8192> buf;
    for (;;) {
        auto end = bytes.find('\n');
        if (end != bytes.npos) {
            if (end > kMaxFrame) {
                bytes.clear();
                return FrameStatus::TooLarge;
            }
            if (end == 0) {
                bytes.erase(0, 1);
                continue;
            }
            out = bytes.substr(0, end);
            bytes.erase(0, end + 1);
            return FrameStatus::Frame;
        }
        if (bytes.size() > kMaxFrame) {
            bytes.clear();
            return FrameStatus::TooLarge;
        }
        auto n = read(fd, buf.data(), buf.size());
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return FrameStatus::WouldBlock;
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) return FrameStatus::Eof;
        if (n < 0) throw Error("local connection closed");
        bytes.append(buf.data(), static_cast<size_t>(n));
    }
}

std::string read_frame(int fd, std::string& bytes, bool* eof) {
    std::string line;
    switch (read_frame_ex(fd, bytes, line)) {
    case FrameStatus::Frame:
        return line;
    case FrameStatus::WouldBlock:
        return {};
    case FrameStatus::Eof:
        if (eof) {
            *eof = true;
            return {};
        }
        throw Error("local connection closed");
    case FrameStatus::TooLarge:
        throw Error("local frame too large");
    }
    return {};
}

Json rpc(const fs::path& path, const Json& request, int timeout, const Pump& pump) {
    if (interrupted || terminating) throw Cancelled("interrupted");
    bool connecting = false;
    auto sock = connect_socket(path, &connecting);
    std::string out = dump(request) + "\n", in, line;
    auto deadline = Clock::now() + std::chrono::milliseconds(timeout);
    for (;;) {
        if (interrupted || terminating) throw Cancelled("interrupted");
        if (pump) pump();
        if (Clock::now() >= deadline) throw Error("local RPC timed out");
        short events = (connecting || !out.empty()) ? POLLOUT : POLLIN;
        pollfd fd{sock.get(), events, 0};
        if (poll(&fd, 1, 30) <= 0) continue;
        if (connecting) {
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(fd.fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
                system_error("check corps socket");
            if (err != 0) {
                errno = err;
                system_error("connect corps socket");
            }
            connecting = false;
            continue;
        }
        if (!out.empty()) {
            auto n = write(fd.fd, out.data(), out.size());
            if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                system_error("write local request");
            if (n > 0) out.erase(0, static_cast<size_t>(n));
        } else {
            auto status = read_frame_ex(fd.fd, in, line);
            if (status == FrameStatus::WouldBlock) continue;
            if (status == FrameStatus::Eof) throw Error("local connection closed");
            if (status == FrameStatus::TooLarge) throw Error("local frame too large");
            auto reply = Json::parse(line);
            if (reply.value("ok", true) == false) {
                auto err = reply.contains("error") && reply.at("error").is_string()
                               ? reply.at("error").get<std::string>()
                               : std::string("local request rejected");
                throw RpcRejected(err, reply.contains("available_levels")
                                           ? reply.at("available_levels")
                                           : Json(nullptr));
            }
            return reply;
        }
    }
}

bool operator_message(const Json& message) {
    // Before sender_kind was introduced, "operator" denoted the local user.
    return message.contains("sender_kind") ? message.at("sender_kind") == "operator"
                                            : message.value("from", "") == "operator";
}

std::string enqueue(const fs::path& run, const std::string& to, const Json& msg) {
    check_id(to);
    auto from = msg.value("from", "");
    check_id(from);
    auto sender = msg.value("sender_kind", from == "operator" ? "operator" : "corps");
    if (sender != "corps" && !(sender == "operator" && from == "operator"))
        throw Error("invalid message sender kind");
    if (from == to && sender == "corps") throw Error("cannot send to yourself");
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
    row["sender_kind"] = sender;
    if (sender == "corps" && msg.contains("sender_session_id"))
        row["sender_session_id"] = msg.at("sender_session_id").get<std::string>();
    if (msg.contains("in_reply_to")) {
        auto parent = msg.at("in_reply_to").get<std::string>();
        if (kind != "reply" || !identifier(parent)) throw Error("invalid reply ID");
        row["in_reply_to"] = parent;
    }
    auto inbox = run / (to + ".inbox.jsonl");
    if (has_caller_id) {
        constexpr size_t kMaxLine = 8 * 1024 * 1024;
        Fd fd(open(inbox.c_str(), O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!fd) system_error("append " + inbox.string());
        while (flock(fd.get(), LOCK_EX) < 0) {
            if (errno == EINTR) continue;
            system_error("lock journal");
        }
        struct stat st{};
        if (fstat(fd.get(), &st) < 0 || !S_ISREG(st.st_mode))
            throw Error("not a regular file: " + inbox.string());
        auto sync_inbox = [&](bool first) {
            while (fsync(fd.get()) < 0) {
                if (errno == EINTR) continue;
                system_error("sync inbox");
            }
            if (first) sync_parent(inbox);
        };
        std::string pending;
        char tmp[16384];
        off_t pos = 0;
        off_t line_offset = 0;
        off_t boundary = 0;
        bool line_too_long = false;
        while (pos < st.st_size) {
            auto want = static_cast<size_t>(std::min<off_t>(sizeof(tmp), st.st_size - pos));
            auto got = pread(fd.get(), tmp, want, pos);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) system_error("read inbox");
            if (got == 0) break;
            pos += got;
            std::string_view chunk(tmp, static_cast<size_t>(got));
            if (line_too_long) {
                if (chunk.find('\n') != std::string_view::npos)
                    throw Error("oversized record at byte " + std::to_string(line_offset) +
                                " in " + inbox.string());
                continue;
            }
            pending.append(chunk.data(), chunk.size());
            size_t start = 0;
            for (;;) {
                auto nl = pending.find('\n', start);
                if (nl == std::string::npos) break;
                const size_t len = nl - start;
                if (len > kMaxLine)
                    throw Error("oversized record at byte " + std::to_string(line_offset) +
                                " in " + inbox.string());
                auto item =
                    Json::parse(std::string_view(pending.data() + start, len), nullptr, false);
                if (!item.is_object())
                    throw Error("invalid record at byte " + std::to_string(line_offset) + " in " +
                                inbox.string());
                if (item.value("id", "") == id) {
                    // A writer might have exited between write and sync.
                    sync_inbox(true);
                    return id;
                }
                line_offset += static_cast<off_t>(len + 1);
                boundary = line_offset;
                start = nl + 1;
            }
            pending.erase(0, start);
            if (pending.size() > kMaxLine) {
                line_too_long = true;
                pending.clear();
            }
        }
        if (boundary < st.st_size) preserve_line_tail(fd.get(), inbox, boundary);
        auto bytes = dump(row) + "\n";
        try {
            write_all(fd.get(), bytes);
            sync_inbox(boundary == 0);
        } catch (...) {
            while (ftruncate(fd.get(), boundary) < 0)
                if (errno != EINTR) system_error("rewind failed journal append");
            throw;
        }
        return id;
    }
    append_line(inbox, row, true);
    return id;
}
Json notify_peer(const Paths& paths, const std::string& to, const Json& message, const Pump& pump) {
    auto row = find_corps(paths, to);
    if (message.at("from") == to && !operator_message(message))
        throw Error("cannot send to yourself");
    Json msg = message;
    msg["target_session_id"] = row.value("session_id", "");
    if (!operator_message(msg) && !msg.contains("sender_session_id")) {
        // CLI --name can designate an existing corps or an unregistered sender.
        try {
            msg["sender_session_id"] = find_corps(paths, msg.at("from")).value("session_id", "");
        } catch (const UnknownCorps&) {
        }
    }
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
    // Never wait for a peer while holding the naming lock. Pin the resolved
    // generation only for direct delivery, across validation and append.
    auto names = lock_file(paths.home / "workspaces" / ".names.lock", LOCK_SH, pump);
    auto current = load_json(sock.parent_path() / (to + ".meta.json"));
    if (current.value("corps_id", "") != to ||
        msg.at("target_session_id") != current.value("session_id", ""))
        throw Error("session changed before delivery: " + to);
    id = enqueue(sock.parent_path(), to, msg);
    return {{"ok", true}, {"id", id}, {"to", to}, {"queued", true}, {"online", false}};
}

Server::Server(const fs::path& path) : listener_(new_socket()), path_(path) {
    nonblocking(listener_.get());
    unlink(path.c_str());
    address(listener_.get(), path, true);
    if (chmod(path.c_str(), 0600) < 0 || listen(listener_.get(), 48) < 0) {
        int err = errno;
        unlink(path_.c_str());
        errno = err;
        system_error("start corps control socket");
    }
}
Server::~Server() { unlink(path_.c_str()); }

void Server::flush(Connection& c) {
    while (!c.output.empty() && !c.dead) {
        auto n = write(c.fd.get(), c.output.data(), c.output.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) {
            c.dead = true;
            return;
        }
        c.active_at = c.write_progress_at = Clock::now();
        c.output.erase(0, static_cast<size_t>(n));
    }
}
void Server::publish(const Json& e) {
    auto frame = dump(e) + "\n";
    const auto now = Clock::now();
    for (auto& c : peers_)
        if (c.subscribed && !c.dead) {
            if (c.output.size() + frame.size() > 4 * 1024 * 1024) {
                c.dead = true;
                continue;
            }
            if (c.output.empty()) c.write_progress_at = now;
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
        auto now_accept = Clock::now();
        peers_.push_back({std::move(client), {}, {}, false, false, false, now_accept, now_accept});
    }
    const auto now = Clock::now();
    for (auto& c : peers_) {
        if (c.dead) continue;
        try {
            if (!c.eof_in) {
                std::string line;
                for (int n = 0; n < 8; ++n) {
                    auto status = read_frame_ex(c.fd.get(), c.input, line);
                    if (status == FrameStatus::WouldBlock) break;
                    if (status == FrameStatus::Eof) {
                        c.eof_in = true;
                        break;
                    }
                    if (status == FrameStatus::TooLarge) {
                        c.dead = true;
                        break;
                    }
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
                    if (c.output.empty()) c.write_progress_at = now;
                    c.output += dump(reply) + "\n";
                    flush(c);
                    if (c.output.size() > 4 * 1024 * 1024) {
                        c.dead = true;
                        break;
                    }
                }
            }
            flush(c);
            if (c.subscribed && c.eof_in) {
                // A subscriber may shut down only its write half. Probe the remaining
                // direction without emitting a frame. Darwin does not report a hangup
                // for a poll with no requested events.
                if (::send(c.fd.get(), "", 0, 0) < 0 && errno != EINTR &&
                    errno != EAGAIN && errno != EWOULDBLOCK)
                    c.dead = true;
            }
            if (!c.subscribed && c.eof_in && c.output.empty()) c.dead = true;
            if (!c.subscribed && now - c.active_at > std::chrono::seconds(15)) c.dead = true;
            if (c.subscribed && !c.output.empty() &&
                now - c.write_progress_at > std::chrono::seconds(30))
                c.dead = true;
        } catch (const std::exception&) {
            flush(c);
            c.dead = true;
        }
    }
    std::erase_if(peers_, [](auto& c) { return c.dead; });
}
}
