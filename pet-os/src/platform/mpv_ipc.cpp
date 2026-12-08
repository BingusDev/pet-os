/*
 * SPDX-License-Identifier: MIT
 */

#include "mpv_ipc.h"

#include "json.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace platform::mpv {
namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t kMaxBuffer = 64 * 1024;

int remaining_ms(Clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

int poll_until(int fd, short events, Clock::time_point deadline) {
    for (;;) {
        const int left = remaining_ms(deadline);
        pollfd pfd{fd, events, 0};
        const int rc = poll(&pfd, 1, left);
        if (rc < 0 && errno == EINTR) {
            if (remaining_ms(deadline) <= 0) return 0;
            continue;
        }
        return rc;
    }
}

} // namespace

bool command(const std::string& socket_path, const std::string& json, std::string* reply, int timeout_ms) {
    sockaddr_un addr{};
    if (socket_path.empty() || socket_path.size() >= sizeof(addr.sun_path)) return false;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);

#ifdef SOCK_CLOEXEC
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    if (fd < 0) return false;

    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    const auto deadline = Clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (errno != EINPROGRESS && errno != EAGAIN) {
            close(fd);
            return false;
        }
        if (poll_until(fd, POLLOUT, deadline) <= 0) {
            close(fd);
            return false;
        }
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0 || so_error != 0) {
            close(fd);
            return false;
        }
    }

    static std::atomic<long long> next_request_id{1};
    long long expected_id = 0;
    std::string line = json;
    if (line.find("\"request_id\"") == std::string::npos) {
        const size_t open_brace = line.find_first_of('{');
        const size_t close_brace = line.find_last_of('}');
        if (open_brace != std::string::npos && close_brace != std::string::npos && close_brace > open_brace) {
            expected_id = next_request_id.fetch_add(1, std::memory_order_relaxed);
            line.insert(close_brace, ",\"request_id\":" + std::to_string(expected_id));
        }
    }
    line.push_back('\n');

#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;  // mpv may have quit: EPIPE, not SIGPIPE
#else
    constexpr int kSendFlags = 0;
#endif
    size_t sent = 0;
    while (sent < line.size()) {
        const ssize_t n = send(fd, line.data() + sent, line.size() - sent, kSendFlags);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (poll_until(fd, POLLOUT, deadline) <= 0) {
                close(fd);
                return false;
            }
            continue;
        }
        close(fd);
        return false;
    }

    std::string buffer;
    bool ok = false;
    while (remaining_ms(deadline) > 0) {
        if (poll_until(fd, POLLIN, deadline) <= 0) break;
        char chunk[1024];
        const ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) break;
        if (buffer.size() + static_cast<size_t>(n) > kMaxBuffer) break;
        buffer.append(chunk, static_cast<size_t>(n));
        // mpv interleaves event lines; match our command reply by JSON "error" (+ "request_id").
        size_t start = 0;
        size_t nl;
        while ((nl = buffer.find('\n', start)) != std::string::npos) {
            std::string candidate = buffer.substr(start, nl - start);
            if (!candidate.empty() && candidate.back() == '\r') candidate.pop_back();
            start = nl + 1;
            json::Value val;
            if (!json::parse(candidate, val) || !val.is_object()) continue;
            if (val["error"].type() != json::Value::Type::String) continue;
            if (expected_id != 0 && val["request_id"].type() == json::Value::Type::Number &&
                val["request_id"].integer() != expected_id) {
                continue;
            }
            if (reply) *reply = candidate;
            ok = val["error"].str() == "success";
            close(fd);
            return ok;
        }
        buffer.erase(0, start);
    }
    close(fd);
    return ok;
}

bool time_pos(const std::string& socket_path, double& seconds) {
    std::string reply;
    if (!command(socket_path, R"({"command":["get_property","time-pos"]})", &reply)) return false;
    json::Value value;
    if (!json::parse(reply, value) || value["data"].type() != json::Value::Type::Number) return false;
    seconds = value["data"].num();
    return true;
}

} // namespace platform::mpv
