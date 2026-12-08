/*
 * SPDX-License-Identifier: MIT
 */

#include "platform/media_relay.h"
#include "platform/jack_link.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

namespace platform::jack {
namespace {

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

int make_pipe(int fds[2]) {
#ifdef __linux__
    return ::pipe2(fds, O_CLOEXEC);
#else
    if (::pipe(fds) != 0) return -1;
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
#endif
}

int make_socketpair(int fds[2]) {
#ifdef __linux__
    return ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds);
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
#endif
}

void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int accept_cloexec(int fd) {
#ifdef __linux__
    return ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
    const int c = ::accept(fd, nullptr, nullptr);
    if (c >= 0) ::fcntl(c, F_SETFD, FD_CLOEXEC);
    return c;
#endif
}

constexpr size_t kMaxHead = 32 * 1024;
constexpr size_t kMaxBody = 16 * 1024 * 1024;
constexpr int kMaxActive = 32;
constexpr const char* kCookie = "pet-os_relay";

std::string lower(std::string v) {
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v;
}

std::string trim(const std::string& v) {
    const auto a = v.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    return v.substr(a, v.find_last_not_of(" \t\r") - a + 1);
}

std::string random_token() {
    unsigned char bytes[16] = {};
    bool ok = false;
    if (FILE* f = std::fopen("/dev/urandom", "rb")) {
        ok = std::fread(bytes, 1, sizeof(bytes), f) == sizeof(bytes);
        std::fclose(f);
    }
    if (!ok) return "";
    static const char* kHex = "0123456789abcdef";
    std::string out;
    for (unsigned char b : bytes) {
        out += kHex[b >> 4];
        out += kHex[b & 15];
    }
    return out;
}

std::string url_decode(const std::string& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '%' && i + 2 < v.size() && std::isxdigit(static_cast<unsigned char>(v[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(v[i + 2]))) {
            out += static_cast<char>(std::stoi(v.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += v[i] == '+' ? ' ' : v[i];
        }
    }
    return out;
}

std::string url_encode(const std::string& v) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : v) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 15];
        }
    }
    return out;
}

bool send_all(int fd, const char* data, size_t size) {
    while (size > 0) {
        const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<size_t>(n);
    }
    return true;
}

void send_status(int fd, int code, const char* reason, const std::string& extra = "") {
    const std::string body = std::to_string(code) + " " + reason + "\n";
    const std::string head = "HTTP/1.1 " + std::to_string(code) + " " + reason +
                             "\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
                             extra + "Connection: close\r\n\r\n";
    send_all(fd, head.data(), head.size());
    send_all(fd, body.data(), body.size());
}

// A curl config value: quoted, with backslashes and quotes escaped.
std::string config_line(const char* name, const std::string& value) {
    std::string out = std::string(name) + " = \"";
    for (char c : value) {
        if (c == '\r' || c == '\n' || c == '\0') continue;
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out + "\"\n";
}

struct Request {
    std::string method;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;  // name as sent, value
    std::string body;

    std::string header(const std::string& name) const {
        for (const auto& h : headers) {
            if (lower(h.first) == name) return h.second;
        }
        return "";
    }
};

// Reads one request head (and a Content-Length body). False on a bad or slow request.
bool read_request(int fd, Request& req, std::string& rest) {
    std::string buf;
    char chunk[4096];
    size_t end = std::string::npos;
    while ((end = buf.find("\r\n\r\n")) == std::string::npos) {
        if (buf.size() > kMaxHead) return false;
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        buf.append(chunk, static_cast<size_t>(n));
    }
    std::istringstream lines(buf.substr(0, end));
    std::string line;
    if (!std::getline(lines, line)) return false;
    std::istringstream first(line);
    std::string version;
    first >> req.method >> req.target >> version;
    if (req.method.empty() || req.target.empty() || req.target[0] != '/') return false;
    while (std::getline(lines, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        req.headers.emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
    }
    rest = buf.substr(end + 4);
    if (!req.header("transfer-encoding").empty()) return false;  // chunked uploads: not needed
    const std::string length = req.header("content-length");
    if (!length.empty()) {
        const long long want = std::atoll(length.c_str());
        if (want < 0 || static_cast<size_t>(want) > kMaxBody) return false;
        req.body = rest.substr(0, static_cast<size_t>(want));
        while (req.body.size() < static_cast<size_t>(want)) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            req.body.append(chunk, static_cast<size_t>(n));
        }
        req.body.resize(static_cast<size_t>(want));
    }
    return true;
}

std::string filter_site_cookies(const std::string& cookie_header) {
    std::string kept;
    std::istringstream parts(cookie_header);
    std::string part;
    while (std::getline(parts, part, ';')) {
        part = trim(part);
        if (part.empty() || part.rfind(std::string(kCookie) + "=", 0) == 0) continue;
        kept += (kept.empty() ? "" : "; ") + part;
    }
    return kept;
}

bool parse_origin(const std::string& origin, bool& tls, std::string& host, int& port, std::string& host_header) {
    int default_port = 80;
    std::string rest;
    if (origin.rfind("https://", 0) == 0) {
        tls = true;
        default_port = 443;
        rest = origin.substr(8);
    } else if (origin.rfind("http://", 0) == 0) {
        tls = false;
        default_port = 80;
        rest = origin.substr(7);
    } else {
        return false;
    }
    const auto slash = rest.find('/');
    if (slash != std::string::npos) rest = rest.substr(0, slash);
    if (rest.empty() || rest.find_first_of(" \t\r\n") != std::string::npos) return false;
    port = default_port;
    if (rest[0] == '[') {
        const auto rb = rest.find(']');
        if (rb == std::string::npos) return false;
        host = rest.substr(1, rb - 1);
        if (rb + 1 < rest.size()) {
            if (rest[rb + 1] != ':') return false;
            port = std::atoi(rest.substr(rb + 2).c_str());
        }
    } else {
        const auto colon = rest.rfind(':');
        if (colon != std::string::npos) {
            host = rest.substr(0, colon);
            port = std::atoi(rest.substr(colon + 1).c_str());
        } else {
            host = rest;
        }
    }
    if (host.empty() || port <= 0 || port > 65535) return false;
    const std::string bracketed = host.find(':') != std::string::npos ? ("[" + host + "]") : host;
    host_header = (port == default_port) ? bracketed : (bracketed + ":" + std::to_string(port));
    return true;
}

bool host_bypasses_proxy(const std::string& host) {
    const std::string h = lower(host);
    if (h == "localhost" || h == "127.0.0.1" || h == "::1" || h == "10.55.0.1") return true;
    if (h.size() > 7 && h.compare(h.size() - 7, 7, ".ts.net") == 0) return true;
    in_addr v4{};
    if (::inet_pton(AF_INET, h.c_str(), &v4) == 1) {
        const uint32_t ip = ntohl(v4.s_addr);
        if ((ip & 0xFF000000u) == 0x7F000000u) return true;  // 127.0.0.0/8
        if ((ip & 0xFF000000u) == 0x0A000000u) return true;  // 10.0.0.0/8
        if ((ip & 0xFFF00000u) == 0xAC100000u) return true;  // 172.16.0.0/12
        if ((ip & 0xFFFF0000u) == 0xC0A80000u) return true;  // 192.168.0.0/16
        if ((ip & 0xFFC00000u) == 0x64400000u) return true;  // 100.64.0.0/10 (Tailscale CGNAT)
    }
    return false;
}

int connect_tcp_timeout(const std::string& host, int port, int timeout_ms) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    addrinfo* res = nullptr;
    const std::string port_s = std::to_string(port);
    if (::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) return -1;
    int fd = -1;
    for (addrinfo* p = res; p; p = p->ai_next) {
        int s = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
        if (s < 0) continue;
        set_nonblocking(s);
        int rc = ::connect(s, p->ai_addr, p->ai_addrlen);
        if (rc == 0) {
            fd = s;
            break;
        }
        if (errno == EINPROGRESS) {
            pollfd pfd{s, POLLOUT, 0};
            const int pr = ::poll(&pfd, 1, timeout_ms);
            if (pr > 0) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    fd = s;
                    break;
                }
            }
        }
        ::close(s);
    }
    ::freeaddrinfo(res);
    if (fd >= 0) {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    return fd;
}

bool tunnel_via_http_proxy(int fd, const std::string& host, int port, int timeout_ms) {
    const std::string target = (host.find(':') != std::string::npos ? ("[" + host + "]") : host) + ":" + std::to_string(port);
    const std::string req = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    size_t off = 0;
    while (off < req.size()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        pollfd pfd{fd, POLLOUT, 0};
        if (::poll(&pfd, 1, static_cast<int>(left)) <= 0) return false;
        const ssize_t n = ::send(fd, req.data() + off, req.size() - off, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    std::string reply;
    char buf[1024];
    while (reply.find("\r\n\r\n") == std::string::npos) {
        if (reply.size() > 8192) return false;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) return false;
        pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, static_cast<int>(left)) <= 0) return false;
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return false;
        reply.append(buf, static_cast<size_t>(n));
    }
    const auto crlf = reply.find("\r\n");
    const std::string status = crlf == std::string::npos ? reply : reply.substr(0, crlf);
    return status.find(" 200") != std::string::npos;
}

std::string rewrite_head_impl(const std::string& head, const std::string& origin, bool websocket) {
    std::istringstream lines(head);
    std::string line;
    std::string out;
    bool first = true;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (first) {
            out += line + "\r\n";
            first = false;
            continue;
        }
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string name = lower(trim(line.substr(0, colon)));
        std::string value = trim(line.substr(colon + 1));
        if (name == "strict-transport-security" || name == "alt-svc" || name == "content-security-policy") {
            continue;
        }
        if (!websocket && (name == "connection" || name == "keep-alive")) {
            continue;
        }
        if (name == "location" && !origin.empty() && value.rfind(origin, 0) == 0 &&
            (value.size() == origin.size() || value[origin.size()] == '/' || value[origin.size()] == '?' ||
             value[origin.size()] == '#')) {
            value = value.substr(origin.size());
            if (value.empty() || value[0] != '/') value = "/" + value;
        }
        if (name == "set-cookie") {
            // The PC talks plain http to the PET: Secure cookies would be dropped.
            std::string kept;
            std::istringstream attrs(value);
            std::string attr;
            bool first_attr = true;
            while (std::getline(attrs, attr, ';')) {
                attr = trim(attr);
                const std::string l = lower(attr);
                if (!first_attr && (l == "secure" || l == "partitioned" || l.rfind("domain=", 0) == 0)) continue;
                if (!first_attr && l == "samesite=none") attr = "SameSite=Lax";
                kept += (first_attr ? "" : "; ") + attr;
                first_attr = false;
            }
            value = kept;
        }
        out += line.substr(0, colon) + ": " + value + "\r\n";
    }
    return websocket ? (out + "\r\n") : (out + "Connection: close\r\n\r\n");
}

bool is_ip_literal(const std::string& host) {
    in_addr v4{};
    in6_addr v6{};
    return ::inet_pton(AF_INET, host.c_str(), &v4) == 1 || ::inet_pton(AF_INET6, host.c_str(), &v6) == 1;
}

std::string strip_crlf(const std::string& v) {
    std::string out;
    out.reserve(v.size());
    for (char c : v) {
        if (c != '\r' && c != '\n' && c != '\0') out += c;
    }
    return out;
}

void reap_child(pid_t pid) {
    ::kill(pid, SIGTERM);
    int status = 0;
    bool reaped = false;
    const auto kill_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < kill_deadline) {
        const pid_t wr = ::waitpid(pid, &status, WNOHANG);
        if (wr == pid || (wr < 0 && errno != EINTR)) {
            reaped = true;
            break;
        }
        if (wr == 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!reaped) {
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
}

} // namespace

struct MediaRelay::State {
    struct File {
        std::string url;
        std::vector<std::string> headers;
    };
    std::mutex mutex;
    std::map<std::string, File> files;
    std::deque<std::string> file_order;
    std::set<int> client_fds;
    std::string site_origin;
    std::vector<std::string> site_headers;
    std::string site_token;
    std::atomic<bool> stopping{false};
    std::atomic<int> active{0};
    int listen_fd{-1};
    int port{0};
    std::thread thread;

    static void serve(std::shared_ptr<State> self);
    void handle(int fd);
    void forward(int fd, const Request& req, const std::string& url, const std::vector<std::string>& extra,
                 bool site, const std::string& origin);
    void forward_websocket(int fd, const Request& req, const std::string& rest, const std::string& origin,
                           const std::vector<std::string>& extra);
};

MediaRelay::MediaRelay() : state_(std::make_shared<State>()) {}

MediaRelay::~MediaRelay() { stop(); }

std::string MediaRelay::start(const std::string& address, int port) {
    if (running()) return "";
    stop();
    state_ = std::make_shared<State>();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (fd < 0) return std::strerror(errno);
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return "bad address " + address;
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 16) != 0) {
        const std::string error = std::strerror(errno);
        ::close(fd);
        return error;
    }
    state_->listen_fd = fd;
    state_->port = port;
    auto state = state_;
    state_->thread = std::thread([state] { State::serve(state); });
    return "";
}

void MediaRelay::stop() {
    auto state = state_;
    if (!state || state->listen_fd < 0) return;
    state->stopping = true;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        for (int cfd : state->client_fds) ::shutdown(cfd, SHUT_RDWR);
        state->files.clear();
        state->file_order.clear();
        state->site_token.clear();
    }
    ::shutdown(state->listen_fd, SHUT_RDWR);
    if (state->thread.joinable()) state->thread.join();
    ::close(state->listen_fd);
    state->listen_fd = -1;
}

bool MediaRelay::running() const { return state_ && state_->listen_fd >= 0 && !state_->stopping; }
int MediaRelay::port() const { return state_ ? state_->port : 0; }
int MediaRelay::active() const { return state_ ? state_->active.load() : 0; }

std::string MediaRelay::add_file(const std::string& upstream_url, const std::vector<std::string>& headers,
                                 const std::string& name) {
    const std::string token = random_token();
    if (token.empty()) return "";
    std::lock_guard<std::mutex> lock(state_->mutex);
    while (state_->file_order.size() >= 64) {
        state_->files.erase(state_->file_order.front());
        state_->file_order.pop_front();
    }
    state_->files[token] = {upstream_url, headers};
    state_->file_order.push_back(token);
    return "/m/" + token + "/" + url_encode(name);
}

std::string MediaRelay::set_site(const std::string& origin, const std::vector<std::string>& headers,
                                 const std::string& path) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->site_token.empty() || state_->site_origin != origin) {
        state_->site_token = random_token();
        if (state_->site_token.empty()) return "";
    }
    state_->site_origin = origin;
    state_->site_headers = headers;
    std::string go;
    for (unsigned char c : path) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.') {
            go += static_cast<char>(c);
        } else {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            go += hex;
        }
    }
    return "/__pet/" + state_->site_token + "?go=" + go;
}

void MediaRelay::State::serve(std::shared_ptr<State> self) {
    const int listen_fd = self->listen_fd;
    while (!self->stopping) {
        pollfd p{listen_fd, POLLIN, 0};
        if (::poll(&p, 1, 300) <= 0) continue;
        if (self->stopping) break;
        const int fd = accept_cloexec(listen_fd);
        if (fd < 0) continue;
        if (self->active.load() >= kMaxActive) {
            timeval reject_tv{1, 0};
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &reject_tv, sizeof(reject_tv));
            send_status(fd, 503, "Service Unavailable");
            ::close(fd);
            continue;
        }
        timeval rcv_tv{20, 0};
        timeval snd_tv{15, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            if (self->stopping) {
                ::close(fd);
                break;
            }
            self->client_fds.insert(fd);
        }
        ++self->active;
        // Each request owns a thread for its whole stream (a video can run for hours).
        std::thread([self, fd] {
            self->handle(fd);
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                self->client_fds.erase(fd);
            }
            ::close(fd);
            --self->active;
        }).detach();
    }
}

void MediaRelay::State::handle(int fd) {
    Request req;
    std::string rest;
    if (!read_request(fd, req, rest)) {
        send_status(fd, 400, "Bad Request");
        return;
    }
    const std::string& target = req.target;
    if (target.rfind("/m/", 0) == 0) {
        const auto slash = target.find('/', 3);
        const std::string token = target.substr(3, slash == std::string::npos ? std::string::npos : slash - 3);
        File file;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = files.find(token);
            if (it == files.end() || token.empty()) {
                send_status(fd, 404, "Not Found");
                return;
            }
            file = it->second;
        }
        if (req.method != "GET" && req.method != "HEAD") {
            send_status(fd, 405, "Method Not Allowed");
            return;
        }
        forward(fd, req, file.url, file.headers, false, "");
        return;
    }
    std::string origin;
    std::string token;
    std::vector<std::string> headers;
    {
        std::lock_guard<std::mutex> lock(mutex);
        origin = site_origin;
        token = site_token;
        headers = site_headers;
    }
    if (token.empty()) {
        send_status(fd, 404, "Not Found");
        return;
    }
    if (target.rfind("/__pet/", 0) == 0) {
        const auto q = target.find('?');
        const std::string given = target.substr(7, q == std::string::npos ? std::string::npos : q - 7);
        std::string go = "/";
        if (q != std::string::npos && target.compare(q, 4, "?go=") == 0) go = url_decode(target.substr(q + 4));
        if (given != token) {
            send_status(fd, 403, "Forbidden");
            return;
        }
        if (go.empty() || go[0] != '/' || (go.size() > 1 && (go[1] == '/' || go[1] == '\\')) ||
            go.find_first_of("\r\n") != std::string::npos) {
            go = "/";
        }
        send_status(fd, 302, "Found",
                    "Location: " + go + "\r\nSet-Cookie: " + kCookie + "=" + token +
                        "; Path=/; HttpOnly; SameSite=Lax\r\nCache-Control: no-store\r\n");
        return;
    }
    if (req.header("cookie").find(std::string(kCookie) + "=" + token) == std::string::npos) {
        send_status(fd, 403, "Forbidden");
        return;
    }
    if (req.method == "GET" && lower(req.header("upgrade")) == "websocket") {
        forward_websocket(fd, req, rest, origin, headers);
        return;
    }
    forward(fd, req, origin + target, headers, true, origin);
}

void MediaRelay::State::forward(int fd, const Request& req, const std::string& url,
                                const std::vector<std::string>& extra, bool site, const std::string& origin) {
    // globoff: [ ] { } in the PC's URL (ROM file names such as "Game [!].zip")
    // are part of the name, not curl ranges ("bad range specification", a 502).
    std::string config = "globoff\n" + config_line("url", url);
    const std::string proxy = platform::jack::proxy_url();
    if (!proxy.empty()) {
        config += config_line("proxy", proxy);
        config += config_line("noproxy",
                              "127.0.0.1,localhost,10.55.0.1,.ts.net,100.64.0.0/10,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16");
    }
    if (req.method != "GET" && req.method != "HEAD") config += config_line("request", req.method);
    for (const auto& h : extra) config += config_line("header", h);
    config += config_line("header", "Expect:");
    static const char* kAlways[] = {"range", "if-range", "accept", "user-agent", "if-none-match", "if-modified-since"};
    static const char* kNever[] = {"host",   "connection",       "keep-alive", "proxy-connection", "upgrade",
                                   "authorization", "origin",   "referer",    "content-length",   "transfer-encoding",
                                   "expect", "te",              "cookie"};
    for (const auto& h : req.headers) {
        const std::string name = lower(h.first);
        bool pass = std::find(std::begin(kAlways), std::end(kAlways), name) != std::end(kAlways);
        if (site && std::find(std::begin(kNever), std::end(kNever), name) == std::end(kNever)) pass = true;
        if (pass) config += config_line("header", h.first + ": " + h.second);
    }
    if (site) {
        // Pass the site's own cookies (CSRF) but never the relay's gate cookie.
        const std::string kept = filter_site_cookies(req.header("cookie"));
        if (!kept.empty()) config += config_line("header", "Cookie: " + kept);
    }

    int cfg[2], out[2], in[2] = {-1, -1};
    if (make_pipe(cfg) != 0) return send_status(fd, 500, "Internal Error");
    if (make_pipe(out) != 0) {
        ::close(cfg[0]);
        ::close(cfg[1]);
        return send_status(fd, 500, "Internal Error");
    }
    const bool has_body = !req.body.empty();
    if (has_body && make_pipe(in) != 0) {
        for (int f : {cfg[0], cfg[1], out[0], out[1]}) ::close(f);
        return send_status(fd, 500, "Internal Error");
    }
    std::vector<std::string> args = {"curl", "-sS", "--http1.1", "-i", "--raw", "--no-buffer",
                                     "--suppress-connect-headers", "--connect-timeout", "10", "-K", "/dev/fd/3"};
    if (req.method == "HEAD") args.push_back("--head");
    if (has_body) {
        args.push_back("--data-binary");
        args.push_back("@-");
    }
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        int in_fd = has_body ? in[0] : -1;
        int out_fd = out[1];
        int cfg_fd = cfg[0];
        auto relocate = [](int& f) {
            if (f >= 0 && f <= 3) {
                const int moved = ::fcntl(f, F_DUPFD_CLOEXEC, 4);
                if (moved >= 0) f = moved;
            }
        };
        relocate(null_fd);
        relocate(in_fd);
        relocate(out_fd);
        relocate(cfg_fd);
        auto install_fd = [](int src, int dst) {
            if (src < 0) return;
            if (src == dst) {
                ::fcntl(dst, F_SETFD, 0);
            } else {
                ::dup2(src, dst);
            }
        };
        install_fd(has_body ? in_fd : null_fd, 0);
        install_fd(out_fd, 1);
        install_fd(null_fd, 2);
        install_fd(cfg_fd, 3);
        ::execvp("curl", argv.data());
        ::_exit(127);
    }
    ::close(cfg[0]);
    ::close(out[1]);
    if (has_body) ::close(in[0]);
    if (pid < 0) {
        ::close(cfg[1]);
        ::close(out[0]);
        if (has_body) ::close(in[1]);
        return send_status(fd, 500, "Internal Error");
    }
    set_nonblocking(cfg[1]);
    set_nonblocking(out[0]);
    if (has_body) set_nonblocking(in[1]);

    int cfg_fd = cfg[1];
    size_t cfg_off = 0;
    int in_fd = has_body ? in[1] : -1;
    size_t in_off = 0;

    std::string head;
    bool head_sent = false;
    char buf[64 * 1024];
    bool client_gone = false;
    while (!stopping && !client_gone) {
        pollfd p[4] = {
            {out[0], POLLIN, 0},
            {fd, POLLIN, 0},
            {cfg_fd, POLLOUT, 0},
            {in_fd, POLLOUT, 0},
        };
        const int r = ::poll(p, 4, 1000);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;
        if (p[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            // The PC never sends more after the request: data or EOF here means it left.
            char probe;
            const ssize_t n = ::recv(fd, &probe, 1, MSG_DONTWAIT);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                client_gone = true;
                break;
            }
        }
        if (cfg_fd >= 0 && (p[2].revents & (POLLOUT | POLLERR | POLLHUP))) {
            while (cfg_off < config.size()) {
                const ssize_t n = ::write(cfg_fd, config.data() + cfg_off, config.size() - cfg_off);
                if (n > 0) {
                    cfg_off += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                ::close(cfg_fd);
                cfg_fd = -1;
                break;
            }
            if (cfg_fd >= 0 && cfg_off >= config.size()) {
                ::close(cfg_fd);
                cfg_fd = -1;
            }
        }
        if (in_fd >= 0 && (p[3].revents & (POLLOUT | POLLERR | POLLHUP))) {
            while (in_off < req.body.size()) {
                const ssize_t n = ::write(in_fd, req.body.data() + in_off, req.body.size() - in_off);
                if (n > 0) {
                    in_off += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                ::close(in_fd);
                in_fd = -1;
                break;
            }
            if (in_fd >= 0 && in_off >= req.body.size()) {
                ::close(in_fd);
                in_fd = -1;
            }
        }
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        const ssize_t n = ::read(out[0], buf, sizeof(buf));
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) break;
        if (head_sent) {
            if (!send_all(fd, buf, static_cast<size_t>(n))) client_gone = true;
            continue;
        }
        head.append(buf, static_cast<size_t>(n));
        const auto end = head.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (head.size() > kMaxHead) break;
            continue;
        }
        const std::string rewritten = MediaRelay::rewrite_response_head(head.substr(0, end + 4), origin);
        head_sent = true;
        if (!send_all(fd, rewritten.data(), rewritten.size()) ||
            !send_all(fd, head.data() + end + 4, head.size() - end - 4)) {
            client_gone = true;
        }
        head.clear();
    }
    if (cfg_fd >= 0) ::close(cfg_fd);
    if (in_fd >= 0) ::close(in_fd);
    ::close(out[0]);
    reap_child(pid);
    if (!head_sent && !client_gone) send_status(fd, 502, "Bad Gateway");
}

void MediaRelay::State::forward_websocket(int fd, const Request& req, const std::string& rest,
                                          const std::string& origin, const std::vector<std::string>& extra) {
    bool tls = false;
    std::string host;
    int port = 0;
    std::string host_header;
    if (!parse_origin(origin, tls, host, port, host_header)) {
        send_status(fd, 502, "Bad Gateway");
        return;
    }

    const std::string proxy = platform::jack::proxy_url();
    bool use_proxy = false;
    std::string proxy_host;
    int proxy_port = 0;
    if (!proxy.empty() && !host_bypasses_proxy(host)) {
        bool proxy_tls = false;
        std::string proxy_hh;
        if (parse_origin(proxy, proxy_tls, proxy_host, proxy_port, proxy_hh) && !proxy_tls) {
            use_proxy = true;
        }
    }

    int up_fd = -1;
    pid_t up_pid = -1;
    const std::string target_hp =
        (host.find(':') != std::string::npos ? ("[" + host + "]") : host) + ":" + std::to_string(port);

    if (!tls) {
        if (use_proxy) {
            up_fd = connect_tcp_timeout(proxy_host, proxy_port, 10000);
            if (up_fd >= 0 && !tunnel_via_http_proxy(up_fd, host, port, 10000)) {
                ::close(up_fd);
                up_fd = -1;
            }
        } else {
            up_fd = connect_tcp_timeout(host, port, 10000);
        }
        if (up_fd < 0) {
            send_status(fd, 502, "Bad Gateway");
            return;
        }
    } else {
        int sp[2] = {-1, -1};
        if (make_socketpair(sp) != 0) {
            send_status(fd, 500, "Internal Error");
            return;
        }
        std::vector<std::string> args = {
            "openssl", "s_client", "-quiet", "-no_ign_eof", "-verify_return_error", "-connect", target_hp,
        };
        if (is_ip_literal(host)) {
            args.push_back("-verify_ip");
            args.push_back(host);
        } else {
            args.push_back("-servername");
            args.push_back(host);
            args.push_back("-verify_hostname");
            args.push_back(host);
        }
        if (use_proxy) {
            const std::string proxy_hp =
                (proxy_host.find(':') != std::string::npos ? ("[" + proxy_host + "]") : proxy_host) + ":" +
                std::to_string(proxy_port);
            args.push_back("-proxy");
            args.push_back(proxy_hp);
        }
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        up_pid = ::fork();
        if (up_pid == 0) {
            int null_fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            int io_fd = sp[1];
            if (null_fd >= 0 && null_fd <= 2) {
                const int moved = ::fcntl(null_fd, F_DUPFD_CLOEXEC, 3);
                if (moved >= 0) null_fd = moved;
            }
            if (io_fd >= 0 && io_fd <= 2) {
                const int moved = ::fcntl(io_fd, F_DUPFD_CLOEXEC, 3);
                if (moved >= 0) io_fd = moved;
            }
            ::dup2(io_fd, 0);
            ::dup2(io_fd, 1);
            if (null_fd >= 0) ::dup2(null_fd, 2);
            ::execvp("openssl", argv.data());
            ::_exit(127);
        }
        ::close(sp[1]);
        if (up_pid < 0) {
            ::close(sp[0]);
            send_status(fd, 500, "Internal Error");
            return;
        }
        up_fd = sp[0];
        set_nonblocking(up_fd);
    }

    std::string to_up = "GET " + strip_crlf(req.target) + " HTTP/1.1\r\n";
    to_up += "Host: " + host_header + "\r\n";
    to_up += "Origin: " + strip_crlf(origin) + "\r\n";
    to_up += "Connection: Upgrade\r\n";
    to_up += "Upgrade: websocket\r\n";
    for (const auto& h : extra) to_up += strip_crlf(h) + "\r\n";
    static const char* kWsPass[] = {
        "sec-websocket-key", "sec-websocket-version", "sec-websocket-protocol",
        "sec-websocket-extensions", "user-agent", "accept-language",
    };
    for (const auto& h : req.headers) {
        const std::string name = lower(h.first);
        if (std::find(std::begin(kWsPass), std::end(kWsPass), name) != std::end(kWsPass)) {
            to_up += strip_crlf(h.first) + ": " + strip_crlf(h.second) + "\r\n";
        }
    }
    const std::string kept = filter_site_cookies(req.header("cookie"));
    if (!kept.empty()) to_up += "Cookie: " + strip_crlf(kept) + "\r\n";
    to_up += "\r\n";
    if (!rest.empty()) to_up += rest;

    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    timeval zero_tv{0, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &zero_tv, sizeof(zero_tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &zero_tv, sizeof(zero_tv));
    set_nonblocking(fd);

    constexpr size_t kMaxBuf = 64 * 1024;
    std::string head;
    std::string to_client;
    size_t to_up_off = 0;
    size_t to_client_off = 0;
    bool head_sent = false;
    bool client_eof = false;
    bool up_eof = false;
    bool client_err = false;
    bool up_err = false;
    const auto handshake_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    char buf[16 * 1024];

    while (!stopping && !client_err && !up_err) {
        if (up_eof && to_client_off >= to_client.size()) break;
        if (client_eof && to_up_off >= to_up.size()) break;
        if (!head_sent && std::chrono::steady_clock::now() >= handshake_deadline) break;

        pollfd p[2] = {
            {-1, 0, 0},
            {-1, 0, 0},
        };
        if (!client_eof && (to_up.size() - to_up_off) < kMaxBuf) p[0].events |= POLLIN;
        if (to_client_off < to_client.size()) p[0].events |= POLLOUT;
        if (!up_eof && (to_client.size() - to_client_off) < kMaxBuf) p[1].events |= POLLIN;
        if (!up_eof && to_up_off < to_up.size()) p[1].events |= POLLOUT;
        if (p[0].events != 0) p[0].fd = fd;
        if (p[1].events != 0) p[1].fd = up_fd;
        if (p[0].fd < 0 && p[1].fd < 0) break;

        const int r = ::poll(p, 2, 1000);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;

        if (p[0].revents & POLLOUT) {
            while (to_client_off < to_client.size()) {
                const ssize_t n =
                    ::send(fd, to_client.data() + to_client_off, to_client.size() - to_client_off, MSG_NOSIGNAL);
                if (n > 0) {
                    to_client_off += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                client_err = true;
                break;
            }
            if (to_client_off >= to_client.size()) {
                to_client.clear();
                to_client_off = 0;
            } else if (to_client_off >= 16384) {
                to_client.erase(0, to_client_off);
                to_client_off = 0;
            }
        }

        if (p[1].revents & POLLOUT) {
            while (to_up_off < to_up.size()) {
                const ssize_t n =
                    ::send(up_fd, to_up.data() + to_up_off, to_up.size() - to_up_off, MSG_NOSIGNAL);
                if (n > 0) {
                    to_up_off += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                up_err = true;
                break;
            }
            if (to_up_off >= to_up.size()) {
                to_up.clear();
                to_up_off = 0;
            } else if (to_up_off >= 16384) {
                to_up.erase(0, to_up_off);
                to_up_off = 0;
            }
        }

        if (!client_eof && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                to_up.append(buf, static_cast<size_t>(n));
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                client_eof = true;
            }
        }

        if (!up_eof && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t n = ::recv(up_fd, buf, sizeof(buf), 0);
            if (n > 0) {
                if (head_sent) {
                    to_client.append(buf, static_cast<size_t>(n));
                } else {
                    head.append(buf, static_cast<size_t>(n));
                    const auto end = head.find("\r\n\r\n");
                    if (end != std::string::npos) {
                        const auto crlf = head.find("\r\n");
                        const std::string status = crlf == std::string::npos ? head : head.substr(0, crlf);
                        const bool is_101 = status.find(" 101") != std::string::npos;
                        to_client += rewrite_head_impl(head.substr(0, end + 4), origin, is_101);
                        to_client.append(head, end + 4, head.size() - end - 4);
                        head.clear();
                        head_sent = true;
                    } else if (head.size() > kMaxHead) {
                        up_err = true;
                    }
                }
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                up_eof = true;
            }
        }
    }

    ::close(up_fd);
    if (up_pid > 0) reap_child(up_pid);
    if (!head_sent && !client_eof && !client_err && !stopping) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        timeval snd_tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
        send_status(fd, 502, "Bad Gateway");
    }
}

std::string MediaRelay::rewrite_response_head(const std::string& head, const std::string& origin) {
    return rewrite_head_impl(head, origin, false);
}

} // namespace platform::jack
