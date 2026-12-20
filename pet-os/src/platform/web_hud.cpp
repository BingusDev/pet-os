/*
 * SPDX-License-Identifier: MIT
 */

#include "platform/web_hud.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <sstream>

namespace platform::jack {
namespace {

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

constexpr size_t kMaxHttpConns = 8;
constexpr size_t kMaxHttpHead = 16 * 1024;
constexpr int kMaxHttpIdleTicks = 300;  // ~5-10 seconds before dropping stalled HTTP sockets

void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int accept_nonblock(int fd) {
#ifdef __linux__
    return ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
#else
    const int c = ::accept(fd, nullptr, nullptr);
    if (c >= 0) {
        ::fcntl(c, F_SETFD, FD_CLOEXEC);
        set_nonblocking(c);
    }
    return c;
#endif
}

std::string lower(std::string v) {
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return v;
}

std::string trim(const std::string& v) {
    const auto a = v.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return v.substr(a, v.find_last_not_of(" \t\r\n") - a + 1);
}

uint32_t rol32(uint32_t v, int bits) { return (v << bits) | (v >> (32 - bits)); }

// Minimal RFC 3174 SHA-1 used exclusively for the RFC 6455 Sec-WebSocket-Accept handshake.
std::array<uint8_t, 20> sha1_bytes(const std::string& input) {
    std::vector<uint8_t> msg(input.begin(), input.end());
    const uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8;
    msg.push_back(0x80);
    while ((msg.size() % 64) != 56) msg.push_back(0);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xff));

    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol32(b, 30);
            b = a;
            a = tmp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    std::array<uint8_t, 20> out{};
    const uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = static_cast<uint8_t>((hs[i] >> 24) & 0xff);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xff);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xff);
        out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xff);
    }
    return out;
}

std::string base64_bytes(const uint8_t* data, size_t len) {
    static const char* kAlpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < len; i += 3) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8) | data[i + 2];
        out += kAlpha[(v >> 18) & 63];
        out += kAlpha[(v >> 12) & 63];
        out += kAlpha[(v >> 6) & 63];
        out += kAlpha[v & 63];
    }
    if (i + 1 == len) {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out += kAlpha[(v >> 18) & 63];
        out += kAlpha[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == len) {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8);
        out += kAlpha[(v >> 18) & 63];
        out += kAlpha[(v >> 12) & 63];
        out += kAlpha[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

const char* kFallbackHtml =
    "<!doctype html><meta charset=utf-8><title>PET-os Web HUD</title>"
    "<body style='background:#0a1f3c;color:#c8e8ff;font-family:monospace;padding:24px'>"
    "<h2>PET-os Jack In Web HUD</h2>"
    "<p>Missing <code>jackin/web/index.html</code>. WebSocket endpoint is ready at <code>/ws</code>.</p>"
    "</body>";

} // namespace

WebHudServer::~WebHudServer() { close(); }

std::string WebHudServer::websocket_accept(const std::string& client_key) {
    const auto digest = sha1_bytes(trim(client_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    return base64_bytes(digest.data(), digest.size());
}

std::string WebHudServer::encode_ws_frame(uint8_t opcode, const std::string& payload) {
    std::string frame;
    frame.reserve(payload.size() + 10);
    frame.push_back(static_cast<char>(0x80u | (opcode & 0x0fu)));
    const size_t n = payload.size();
    if (n <= 125) {
        frame.push_back(static_cast<char>(n));
    } else if (n <= 65535) {
        frame.push_back(static_cast<char>(126));
        frame.push_back(static_cast<char>((n >> 8) & 0xff));
        frame.push_back(static_cast<char>(n & 0xff));
    } else {
        frame.push_back(static_cast<char>(127));
        const uint64_t len64 = static_cast<uint64_t>(n);
        for (int i = 7; i >= 0; --i) frame.push_back(static_cast<char>((len64 >> (i * 8)) & 0xff));
    }
    frame.append(payload);
    return frame;
}

std::string WebHudServer::listen(const std::string& address, int port) {
    close();
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) return "bad address " + address;

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return std::strerror(errno);
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 8) != 0) {
        const std::string err = address + ":" + std::to_string(port) + ": " + std::strerror(errno);
        ::close(fd);
        return err;
    }
    set_nonblocking(fd);
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
        port_ = ntohs(bound.sin_port);
    } else {
        port_ = port;
    }
    listen_fd_ = fd;
    return "";
}

void WebHudServer::close() {
    drop_ws_internal(false);
    for (auto& c : http_conns_) {
        if (c.fd >= 0) ::close(c.fd);
    }
    http_conns_.clear();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    listen_fd_ = -1;
    port_ = 0;
}

void WebHudServer::drop_client() { drop_ws_internal(false); }

void WebHudServer::drop_ws_internal(bool notify) {
    const bool had = ws_fd_ >= 0;
    if (ws_fd_ >= 0) {
        ::shutdown(ws_fd_, SHUT_RDWR);
        ::close(ws_fd_);
    }
    ws_fd_ = -1;
    ws_in_.clear();
    ws_out_.clear();
    pending_disconnect_ = notify && had;
}

std::string WebHudServer::load_html() const {
    std::vector<std::filesystem::path> candidates;
    if (!html_path_.empty()) candidates.push_back(html_path_);
    candidates.emplace_back("/usr/share/pet-os/jackin/web/index.html");
    candidates.emplace_back("jackin/web/index.html");
    candidates.emplace_back("pet-os/jackin/web/index.html");
    for (const auto& p : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) {
            const std::string content = read_text_file(p);
            if (!content.empty()) return content;
        }
    }
    return kFallbackHtml;
}

void WebHudServer::handle_http_request(PendingHttp& conn, LineServer::Poll& out_poll) {
    const size_t head_end = conn.in.find("\r\n\r\n");
    if (head_end == std::string::npos) return;
    std::istringstream lines(conn.in.substr(0, head_end));
    std::string req_line;
    std::getline(lines, req_line);
    std::istringstream first(req_line);
    std::string method, target;
    first >> method >> target;
    const size_t qm = target.find('?');
    const std::string path = qm == std::string::npos ? target : target.substr(0, qm);

    std::string upgrade;
    std::string ws_key;
    std::string hline;
    while (std::getline(lines, hline)) {
        const size_t colon = hline.find(':');
        if (colon == std::string::npos) continue;
        const std::string k = lower(trim(hline.substr(0, colon)));
        const std::string v = trim(hline.substr(colon + 1));
        if (k == "upgrade") upgrade = lower(v);
        else if (k == "sec-websocket-key") ws_key = v;
    }

    if (method == "GET" && path == "/ws" && upgrade == "websocket" && !ws_key.empty()) {
        const std::string accept = websocket_accept(ws_key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        drop_ws_internal(false);
        ws_fd_ = conn.fd;
        const int one = 1;
        setsockopt(ws_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(ws_fd_, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        ws_in_ = conn.in.substr(head_end + 4);
        ws_out_ = resp;
        conn.fd = -1;  // ownership transferred to ws_fd_
        out_poll.connected = true;
        flush_ws();
        return;
    }

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        const std::string html = load_html();
        conn.out = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
                   "Content-Length: " + std::to_string(html.size()) + "\r\nConnection: close\r\n\r\n" + html;
        conn.responding = true;
        return;
    }

    const std::string body = "Not Found\n";
    conn.out = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
               "\r\nConnection: close\r\n\r\n" + body;
    conn.responding = true;
}

bool WebHudServer::flush_ws() {
    while (ws_fd_ >= 0 && !ws_out_.empty()) {
        const ssize_t n = ::send(ws_fd_, ws_out_.data(), ws_out_.size(), MSG_NOSIGNAL);
        if (n > 0) {
            ws_out_.erase(0, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        drop_ws_internal(true);
        return false;
    }
    return ws_fd_ >= 0;
}

bool WebHudServer::send(const std::string& json, bool droppable) {
    if (ws_fd_ < 0) return false;
    if (droppable && ws_out_.size() > kDropBacklog) return false;
    ws_out_.append(encode_ws_frame(0x1, json));
    if (!flush_ws()) return false;
    if (ws_out_.size() > kMaxBacklog) {
        drop_ws_internal(true);
        return false;
    }
    return true;
}

void WebHudServer::flush(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (ws_fd_ >= 0 && !ws_out_.empty()) {
        if (!flush_ws() || ws_out_.empty()) return;
        const int left = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        if (left <= 0) return;
        pollfd p{ws_fd_, POLLOUT, 0};
        const int r = ::poll(&p, 1, left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return;
    }
}

LineServer::Poll WebHudServer::poll() {
    LineServer::Poll out;
    if (listen_fd_ < 0) return out;

    // 1. Accept new HTTP / WebSocket connections.
    for (;;) {
        const int fd = accept_nonblock(listen_fd_);
        if (fd < 0) break;
        if (http_conns_.size() >= kMaxHttpConns) {
            ::close(fd);
            continue;
        }
        PendingHttp c;
        c.fd = fd;
        http_conns_.push_back(std::move(c));
    }

    // 2. Step pending short-lived HTTP connections (and promote /ws upgrades).
    char buf[4096];
    for (auto it = http_conns_.begin(); it != http_conns_.end();) {
        auto& c = *it;
        ++c.age_ticks;
        bool drop = c.age_ticks > kMaxHttpIdleTicks;
        if (!drop && !c.responding) {
            for (;;) {
                const ssize_t n = ::recv(c.fd, buf, sizeof(buf), 0);
                if (n > 0) {
                    c.in.append(buf, static_cast<size_t>(n));
                    c.age_ticks = 0;
                    if (c.in.find("\r\n\r\n") != std::string::npos) {
                        handle_http_request(c, out);
                        break;
                    }
                    if (c.in.size() > kMaxHttpHead) {
                        drop = true;
                        break;
                    }
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                drop = true;
                break;
            }
        }
        if (c.fd < 0) {
            // Promoted to ws_fd_.
            it = http_conns_.erase(it);
            continue;
        }
        if (!drop && c.responding) {
            while (!c.out.empty()) {
                const ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
                if (n > 0) {
                    c.out.erase(0, static_cast<size_t>(n));
                    c.age_ticks = 0;
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                drop = true;
                break;
            }
            if (c.out.empty()) drop = true;
        }
        if (drop) {
            ::close(c.fd);
            it = http_conns_.erase(it);
        } else {
            ++it;
        }
    }

    // 3. Pump active WebSocket session.
    if (ws_fd_ < 0) {
        if (pending_disconnect_) {
            pending_disconnect_ = false;
            out.disconnected = true;
        }
        return out;
    }

    const bool connected_was = out.connected;
    if (!ws_out_.empty() && !flush_ws()) {
        pending_disconnect_ = false;
        out.disconnected = !connected_was;
        out.connected = false;
        return out;
    }

    bool peer_closed = false;
    for (;;) {
        const ssize_t n = ::recv(ws_fd_, buf, sizeof(buf), 0);
        if (n > 0) {
            ws_in_.append(buf, static_cast<size_t>(n));
            if (ws_in_.size() > kMaxMessage + 16) {
                drop_ws_internal(false);
                out.connected = false;
                out.disconnected = !connected_was;
                return out;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        peer_closed = true;
        break;
    }

    // Decode all complete RFC 6455 frames currently in ws_in_.
    size_t off = 0;
    while (off + 2 <= ws_in_.size()) {
        const uint8_t b0 = static_cast<uint8_t>(ws_in_[off]);
        const uint8_t b1 = static_cast<uint8_t>(ws_in_[off + 1]);
        const uint8_t opcode = b0 & 0x0fu;
        const bool masked = (b1 & 0x80u) != 0;
        uint64_t plen = b1 & 0x7fu;
        size_t hdr = 2;
        if (plen == 126) {
            if (off + 4 > ws_in_.size()) break;
            plen = (static_cast<uint64_t>(static_cast<uint8_t>(ws_in_[off + 2])) << 8) |
                   static_cast<uint64_t>(static_cast<uint8_t>(ws_in_[off + 3]));
            hdr = 4;
        } else if (plen == 127) {
            if (off + 10 > ws_in_.size()) break;
            plen = 0;
            for (int i = 0; i < 8; ++i) {
                plen = (plen << 8) | static_cast<uint64_t>(static_cast<uint8_t>(ws_in_[off + 2 + i]));
            }
            hdr = 10;
        }
        if (plen > kMaxMessage) {
            peer_closed = true;
            break;
        }
        const size_t mask_off = hdr;
        if (masked) hdr += 4;
        if (off + hdr + plen > ws_in_.size()) break;

        std::string payload(ws_in_.data() + off + hdr, static_cast<size_t>(plen));
        if (masked) {
            const uint8_t m[4] = {
                static_cast<uint8_t>(ws_in_[off + mask_off]),
                static_cast<uint8_t>(ws_in_[off + mask_off + 1]),
                static_cast<uint8_t>(ws_in_[off + mask_off + 2]),
                static_cast<uint8_t>(ws_in_[off + mask_off + 3]),
            };
            for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= static_cast<char>(m[i & 3]);
        }
        off += hdr + static_cast<size_t>(plen);

        if (opcode == 0x8) {  // Close
            peer_closed = true;
            break;
        } else if (opcode == 0x9) {  // Ping -> Pong
            ws_out_.append(encode_ws_frame(0xA, payload));
            flush_ws();
        } else if (opcode == 0x1 && !payload.empty()) {  // Text frame
            out.lines.push_back(std::move(payload));
        }
    }
    if (off > 0) ws_in_.erase(0, off);

    if (peer_closed) {
        drop_ws_internal(false);
        out.disconnected = !connected_was;
        out.connected = false;
    }
    return out;
}

} // namespace platform::jack
