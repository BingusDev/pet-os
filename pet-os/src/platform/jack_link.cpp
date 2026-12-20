/*
 * SPDX-License-Identifier: MIT
 */

#include "platform/jack_link.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef SOCK_CLOEXEC
// macOS (desktop builds): no SOCK_CLOEXEC/SOCK_NONBLOCK flags or accept4().
#define SOCK_CLOEXEC 0x10000000
#define SOCK_NONBLOCK 0x20000000
namespace {
int accept4(int fd, sockaddr* addr, socklen_t* len, int flags) {
    const int client = ::accept(fd, addr, len);
    if (client < 0) return client;
    fcntl(client, F_SETFD, FD_CLOEXEC);
    if (flags & SOCK_NONBLOCK) fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) | O_NONBLOCK);
    return client;
}
int portable_socket(int domain, int type, int protocol) {
    const int fd = ::socket(domain, type & ~(SOCK_CLOEXEC | SOCK_NONBLOCK), protocol);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}
} // namespace
#define socket portable_socket
#endif

namespace platform::jack {
namespace {

void set_nonblocking(int fd, bool on) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, on ? flags | O_NONBLOCK : flags & ~O_NONBLOCK);
    }
}

// Returns a listening socket or -1 (error in `error`).
int open_listener(const std::string& address, int port, std::string& error) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) {
        error = "bad address " + address;
        return -1;
    }
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::strerror(errno);
        return -1;
    }
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 8) != 0) {
        error = address + ":" + std::to_string(port) + ": " + std::strerror(errno);
        ::close(fd);
        return -1;
    }
    set_nonblocking(fd, true);
    return fd;
}

// Waits up to `timeout_ms` (< 0 for infinite) for `fd` to be readable; false on timeout or `stop`.
bool wait_readable(int fd, int timeout_ms, const std::atomic<bool>& stop) {
    const bool infinite = timeout_ms < 0;
    const auto deadline = infinite ? std::chrono::steady_clock::time_point{}
                                   : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!stop) {
        int slice = 100;
        if (!infinite) {
            const int left = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (left <= 0) return false;
            if (left < slice) slice = left;
        }
        pollfd p{fd, POLLIN, 0};
        const int r = ::poll(&p, 1, slice);
        if (r > 0) return !stop;
        if (r < 0 && errno != EINTR) return false;
    }
    return false;
}

bool send_all(int fd, const char* data, size_t size) {
    while (size > 0) {
        const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd p{fd, POLLOUT, 0};
                int r;
                do {
                    r = ::poll(&p, 1, 2000);
                } while (r < 0 && errno == EINTR);
                if (r <= 0) return false;
                continue;
            }
            return false;
        }
        if (n == 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

} // namespace

// --- LineServer --------------------------------------------------------------

LineServer::~LineServer() { close(); }

std::string LineServer::listen(const std::string& address, int port) {
    close();
    std::string error;
    listen_fd_ = open_listener(address, port, error);
    return error;
}

void LineServer::close() {
    drop_client_internal(false);
    if (listen_fd_ >= 0) ::close(listen_fd_);
    listen_fd_ = -1;
}

void LineServer::drop_client() { drop_client_internal(false); }

void LineServer::drop_client_internal(bool notify) {
    const bool had_client = client_fd_ >= 0;
    if (client_fd_ >= 0) {
        ::shutdown(client_fd_, SHUT_RDWR);
        ::close(client_fd_);
    }
    client_fd_ = -1;
    buffer_.clear();
    out_.clear();
    pending_disconnect_ = notify && had_client;
}

LineServer::Poll LineServer::poll() {
    Poll out;
    if (listen_fd_ < 0) return out;
    for (;;) {
        const int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) break;
        // Newest wins (the app relaunched elevated, or was reopened).
        drop_client_internal(false);
        client_fd_ = fd;
        const int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        out.connected = true;
    }
    if (client_fd_ < 0) {
        if (pending_disconnect_) {
            pending_disconnect_ = false;
            out.disconnected = true;
        }
        return out;
    }
    const bool connected_was = out.connected;
    if (!out_.empty() && !flush_some()) {
        pending_disconnect_ = false;
        out.disconnected = !connected_was;
        out.connected = false;
        return out;
    }
    auto extract_lines = [&](size_t scan_from) {
        size_t start = 0;
        size_t search = scan_from;
        for (size_t nl; (nl = buffer_.find('\n', search)) != std::string::npos; start = nl + 1, search = start) {
            std::string line = buffer_.substr(start, nl - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) out.lines.push_back(std::move(line));
        }
        if (start > 0) buffer_.erase(0, start);
    };
    char chunk[4096];
    for (;;) {
        const ssize_t n = ::recv(client_fd_, chunk, sizeof(chunk), 0);
        if (n > 0) {
            const size_t prev_size = buffer_.size();
            buffer_.append(chunk, static_cast<size_t>(n));
            extract_lines(prev_size);
            if (buffer_.size() > kMaxLine) {
                drop_client_internal(false);
                out.connected = false;
                out.disconnected = !connected_was;
                return out;
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) {
            extract_lines(0);
        }
        drop_client_internal(false);  // closed or failed
        out.disconnected = !connected_was;
        out.connected = false;
        return out;
    }
    extract_lines(0);
    if (buffer_.size() > kMaxLine) {
        drop_client_internal(false);
        out.connected = false;
        out.disconnected = !connected_was;
    }
    return out;
}

// Never blocks the UI thread: what the socket won't take now waits in `out_` and
// goes out from poll(). A PC that stops reading (a Yes/No box is open there) only
// costs it mirror frames, not the link, until the backlog passes kMaxBacklog.
bool LineServer::send(const std::string& line, bool droppable) {
    if (client_fd_ < 0) return false;
    if (droppable && out_.size() > kDropBacklog) return false;
    out_.append(line);
    out_.push_back('\n');
    if (!flush_some()) return false;
    if (out_.size() > kMaxBacklog) {
        drop_client_internal(true);
        return false;
    }
    return true;
}

// Writes as much of the backlog as the socket takes right now. False (and the
// client dropped) when the connection failed.
bool LineServer::flush_some() {
    while (client_fd_ >= 0 && !out_.empty()) {
        const ssize_t n = ::send(client_fd_, out_.data(), out_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            out_.erase(0, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        drop_client_internal(true);
        return false;
    }
    return client_fd_ >= 0;
}

// Best effort before a deliberate close (the jack-out line): waits up to
// `timeout_ms` in total for the backlog to go out.
void LineServer::flush(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (client_fd_ >= 0 && !out_.empty()) {
        if (!flush_some() || out_.empty()) return;
        const int left = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        if (left <= 0) return;
        pollfd p{client_fd_, POLLOUT, 0};
        const int r = ::poll(&p, 1, left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return;
    }
}

// --- Relay -------------------------------------------------------------------

struct Relay::State {
    std::atomic<bool> stop{false};
    int proxy_fd{-1};
    int tunnel_fd{-1};
    std::thread tunnel_thread;
    std::thread proxy_thread;
    OpenFn open;
    std::mutex mutex;
    std::condition_variable cv;
    std::map<int, int> pending;  // id -> tunnel fd (-1 waiting, -2 failed)
    std::set<int> fds;           // every open piped socket, shut down on stop
    int next_id{1};
    std::atomic<int> active{0};

    void track(int fd) {
        std::lock_guard<std::mutex> lock(mutex);
        fds.insert(fd);
    }
    void untrack_close(int fd) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            fds.erase(fd);
        }
        ::close(fd);
    }
};

namespace {

void pipe_both(int a, int b, const std::atomic<bool>& stop) {
    char buf[16384];
    bool open[2] = {true, true};
    while (open[0] || open[1]) {
        if (stop) return;
        pollfd p[2] = {
            {open[0] ? a : -1, POLLIN, 0},
            {open[1] ? b : -1, POLLIN, 0},
        };
        const int r = ::poll(p, 2, 500);
        if (r < 0 && errno != EINTR) return;
        if (r <= 0) continue;
        for (int i = 0; i < 2; ++i) {
            if (!open[i] || !(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            const int from = i == 0 ? a : b;
            const int to = i == 0 ? b : a;
            const ssize_t n = ::recv(from, buf, sizeof(buf), 0);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                return;
            }
            if (n == 0) {
                ::shutdown(to, SHUT_WR);
                open[i] = false;
                continue;
            }
            if (!send_all(to, buf, static_cast<size_t>(n))) return;
        }
    }
}

} // namespace

Relay::Relay() = default;
Relay::~Relay() { stop(); }

bool Relay::parse_request(const std::string& head, std::string& host, int& port, bool& is_connect) {
    const auto line_end = head.find("\r\n");
    const std::string line = head.substr(0, line_end);
    const auto sp1 = line.find(' ');
    const auto sp2 = sp1 == std::string::npos ? std::string::npos : line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return false;
    const std::string method = line.substr(0, sp1);
    std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    is_connect = method == "CONNECT";
    if (!is_connect) {
        if (target.rfind("http://", 0) != 0) return false;  // only absolute http:// URLs
        target = target.substr(7);
        target = target.substr(0, target.find('/'));
    }
    std::string port_text = is_connect ? "" : "80";
    if (!target.empty() && target[0] == '[') {  // [v6]:port
        const auto close = target.find(']');
        if (close == std::string::npos) return false;
        host = target.substr(1, close - 1);
        if (close + 1 < target.size() && target[close + 1] == ':') port_text = target.substr(close + 2);
    } else {
        const auto colon = target.rfind(':');
        host = target.substr(0, colon);
        if (colon != std::string::npos) port_text = target.substr(colon + 1);
    }
    if (host.empty() || port_text.empty() || port_text.find_first_not_of("0123456789") != std::string::npos) return false;
    port = std::atoi(port_text.c_str());
    return port > 0 && port < 65536;
}

std::string Relay::start(const std::string& proxy_address, int proxy_port, const std::string& tunnel_address,
                         int tunnel_port, OpenFn open) {
    stop();
    auto state = std::make_shared<State>();
    std::string error;
    state->proxy_fd = open_listener(proxy_address, proxy_port, error);
    if (state->proxy_fd < 0) return error;
    state->tunnel_fd = open_listener(tunnel_address, tunnel_port, error);
    if (state->tunnel_fd < 0) {
        ::close(state->proxy_fd);
        return error;
    }
    state->open = std::move(open);
    state_ = state;

    // Tunnels dialled back by the PC: "tunnel <id>\n" (or "tunnel <id> fail\n").
    // The raw `s` pointer stays valid because stop() always joins tunnel_thread.
    State* s = state.get();
    std::weak_ptr<State> weak_state = state;
    state->tunnel_thread = std::thread([s, weak_state]() {
        while (wait_readable(s->tunnel_fd, -1, s->stop)) {
            const int fd = accept4(s->tunnel_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) continue;
            auto owned = weak_state.lock();
            if (!owned || s->stop) {
                ::close(fd);
                break;
            }
            // Dispatch the handshake read off the accept thread so a slow peer never blocks accept or stop().
            std::thread([state = std::move(owned), fd]() {
                state->track(fd);
                std::string line;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                char c = 0;
                while (line.size() < 64 && !state->stop) {
                    const int left = static_cast<int>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
                    if (left <= 0 || !wait_readable(fd, left, state->stop)) break;
                    const ssize_t n = ::recv(fd, &c, 1, 0);
                    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                    if (n != 1 || c == '\n') break;
                    line += c;
                }
                int id = 0;
                const bool failed = line.find("fail") != std::string::npos;
                if (line.rfind("tunnel ", 0) == 0) id = std::atoi(line.c_str() + 7);
                bool handed_off = false;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    auto it = state->pending.find(id);
                    if (it == state->pending.end() || it->second != -1 || failed || state->stop) {
                        if (it != state->pending.end() && it->second == -1) it->second = -2;
                    } else {
                        it->second = fd;
                        handed_off = true;
                    }
                    state->cv.notify_all();
                }
                if (!handed_off) state->untrack_close(fd);
            }).detach();
        }
    });

    // Proxy clients on the PET.
    state->proxy_thread = std::thread([s, weak_state]() {
        while (wait_readable(s->proxy_fd, -1, s->stop)) {
            const int client = accept4(s->proxy_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (client < 0) continue;
            auto owned = weak_state.lock();
            if (!owned || s->stop) {
                ::close(client);
                break;
            }
            std::thread([state = std::move(owned), client]() {
                state->track(client);
                std::string head;
                char buf[4096];
                const auto head_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (head.find("\r\n\r\n") == std::string::npos && head.size() < 16384 && !state->stop) {
                    const int left = static_cast<int>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(head_deadline - std::chrono::steady_clock::now()).count());
                    if (left <= 0 || !wait_readable(client, left, state->stop)) break;
                    const ssize_t n = ::recv(client, buf, sizeof(buf), 0);
                    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
                    if (n <= 0) break;
                    head.append(buf, static_cast<size_t>(n));
                }
                std::string host;
                int port = 0;
                bool is_connect = false;
                if (head.find("\r\n\r\n") == std::string::npos || !parse_request(head, host, port, is_connect)) {
                    static const char kBad[] = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
                    send_all(client, kBad, sizeof(kBad) - 1);
                    state->untrack_close(client);
                    return;
                }
                int id;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    id = state->next_id++;
                    state->pending[id] = -1;
                }
                state->open(id, host, port);
                int tunnel = -1;
                {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->cv.wait_for(lock, std::chrono::seconds(15),
                                       [&]() { return state->stop || state->pending[id] != -1; });
                    tunnel = state->pending[id];
                    state->pending.erase(id);
                }
                if (tunnel < 0) {
                    static const char kFail[] = "HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\n\r\nPC could not connect\n";
                    send_all(client, kFail, sizeof(kFail) - 1);
                    state->untrack_close(client);
                    return;
                }
                state->track(tunnel);
                ++state->active;
                bool ok = true;
                if (is_connect) {
                    static const char kOk[] = "HTTP/1.1 200 Connection established\r\n\r\n";
                    const size_t end = head.find("\r\n\r\n") + 4;
                    ok = send_all(client, kOk, sizeof(kOk) - 1) &&
                         (end >= head.size() || send_all(tunnel, head.data() + end, head.size() - end));
                } else {
                    ok = send_all(tunnel, head.data(), head.size());  // absolute-form is valid HTTP/1.1
                }
                if (ok) pipe_both(client, tunnel, state->stop);
                --state->active;
                state->untrack_close(tunnel);
                state->untrack_close(client);
            }).detach();
        }
    });
    return "";
}

void Relay::fail(int id) {
    if (!state_) return;
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->pending.find(id);
    if (it != state_->pending.end() && it->second == -1) it->second = -2;
    state_->cv.notify_all();
}

void Relay::stop() {
    if (!state_) return;
    auto state = std::move(state_);
    state->stop = true;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        for (int fd : state->fds) ::shutdown(fd, SHUT_RDWR);
        for (auto& [id, fd] : state->pending) {
            if (fd >= 0) {
                state->fds.erase(fd);
                ::close(fd);
            }
            fd = -2;
        }
        state->cv.notify_all();
    }
    if (state->proxy_fd >= 0) ::shutdown(state->proxy_fd, SHUT_RDWR);
    if (state->tunnel_fd >= 0) ::shutdown(state->tunnel_fd, SHUT_RDWR);
    if (state->tunnel_thread.joinable()) state->tunnel_thread.join();
    if (state->proxy_thread.joinable()) state->proxy_thread.join();
    if (state->proxy_fd >= 0) {
        ::close(state->proxy_fd);
        state->proxy_fd = -1;
    }
    if (state->tunnel_fd >= 0) {
        ::close(state->tunnel_fd);
        state->tunnel_fd = -1;
    }
}

bool Relay::running() const { return state_ != nullptr; }
int Relay::active() const { return state_ ? state_->active.load() : 0; }

bool base64_decode(const std::string& text, std::string& out) {
    out.clear();
    out.reserve(text.size() * 3 / 4);
    unsigned value = 0;
    int bits = 0;
    for (const char ch : text) {
        int d;
        if (ch >= 'A' && ch <= 'Z') d = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') d = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') d = ch - '0' + 52;
        else if (ch == '+') d = 62;
        else if (ch == '/') d = 63;
        else if (ch == '=') break;
        else if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') continue;
        else return false;
        value = (value << 6) | static_cast<unsigned>(d);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += static_cast<char>((value >> bits) & 0xff);
        }
    }
    return true;
}

namespace {
std::mutex g_proxy_mutex;
std::string g_proxy_url;
std::atomic<bool> g_proxy_active{false};
} // namespace

bool proxy_active() { return g_proxy_active.load(); }

std::string proxy_url() {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    return g_proxy_url;
}

void set_proxy_env(const std::string& url) {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    g_proxy_url = url;
    g_proxy_active = !url.empty();
}

bool parse_proxy_host_port(const std::string& url, std::string& host, int& port) {
    std::string rest = url;
    const size_t scheme = rest.find("://");
    if (scheme != std::string::npos) rest = rest.substr(scheme + 3);
    const size_t slash = rest.find('/');
    if (slash != std::string::npos) rest = rest.substr(0, slash);
    if (rest.empty()) return false;
    const size_t colon = rest.rfind(':');
    if (colon == std::string::npos) return false;
    host = rest.substr(0, colon);
    const std::string pstr = rest.substr(colon + 1);
    if (host.empty() || pstr.empty() || pstr.find_first_not_of("0123456789") != std::string::npos) return false;
    port = std::atoi(pstr.c_str());
    return port > 0 && port < 65536;
}

int proxy_connect_stdio(const std::string& proxy_host, int proxy_port, const std::string& target_host, int target_port) {
    if (proxy_host.empty() || target_host.empty() || proxy_port <= 0 || proxy_port > 65535 || target_port <= 0 ||
        target_port > 65535) {
        return 2;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(proxy_port));
    if (inet_pton(AF_INET, proxy_host.c_str(), &addr.sin_addr) != 1) return 2;
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return 1;
    }
    const std::string host_port =
        (target_host.find(':') != std::string::npos && target_host.front() != '[' ? "[" + target_host + "]" : target_host) +
        ":" + std::to_string(target_port);
    const std::string req = "CONNECT " + host_port + " HTTP/1.1\r\nHost: " + host_port + "\r\n\r\n";
    if (!send_all(fd, req.data(), req.size())) {
        ::close(fd);
        return 1;
    }
    std::string resp;
    char ch = 0;
    while (resp.find("\r\n\r\n") == std::string::npos && resp.size() < 4096) {
        const ssize_t n = ::recv(fd, &ch, 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) {
            ::close(fd);
            return 1;
        }
        resp += ch;
    }
    if (resp.find(" 200 ") == std::string::npos) {
        ::close(fd);
        return 1;
    }
    char buf[16384];
    bool stdin_open = true;
    bool sock_open = true;
    while (stdin_open || sock_open) {
        pollfd pfds[2] = {
            {stdin_open ? STDIN_FILENO : -1, POLLIN, 0},
            {sock_open ? fd : -1, POLLIN, 0},
        };
        const int r = ::poll(pfds, 2, 1000);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;
        if (stdin_open && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
            if (n <= 0) {
                stdin_open = false;
                ::shutdown(fd, SHUT_WR);
            } else if (!send_all(fd, buf, static_cast<size_t>(n))) {
                break;
            }
        }
        if (sock_open && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                sock_open = false;
                break;
            }
            size_t off = 0;
            while (off < static_cast<size_t>(n)) {
                const ssize_t w = ::write(STDOUT_FILENO, buf + off, static_cast<size_t>(n) - off);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) {
                    sock_open = false;
                    break;
                }
                off += static_cast<size_t>(w);
            }
        }
    }
    ::close(fd);
    return 0;
}

} // namespace platform::jack
