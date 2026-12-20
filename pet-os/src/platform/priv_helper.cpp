/*
 * SPDX-License-Identifier: MIT
 */

#include "platform/priv_helper.h"
#include "platform/process.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace platform::helper {
namespace {

constexpr const char* kGadgetScript = "/usr/libexec/pet-os/usb-gadget.sh";
constexpr const char* kClockScript = "/usr/libexec/pet-os/set-clock.sh";
constexpr size_t kMaxRequestBytes = 128;
constexpr size_t kMaxResponseBytes = 64 * 1024;

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

std::string trim(const std::string& v) {
    const auto a = v.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return v.substr(a, v.find_last_not_of(" \t\r\n") - a + 1);
}

bool is_ten_digits(const std::string& s) {
    if (s.size() != 10) return false;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
    }
    return true;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool write_all(int fd, const char* data, size_t len) {
    while (len > 0) {
        const ssize_t n = ::write(fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool read_line_timeout(int fd, std::string& line, int timeout_ms) {
    line.clear();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char ch = 0;
    while (line.size() < kMaxRequestBytes) {
        const int left = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        if (left <= 0) return false;
        pollfd p{fd, POLLIN, 0};
        const int pr = ::poll(&p, 1, left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return false;
        const ssize_t n = ::read(fd, &ch, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return !line.empty();
        if (ch == '\n') return true;
        if (ch != '\r') line.push_back(ch);
    }
    return false;
}

bool peer_allowed(int fd) {
#ifdef SO_PEERCRED
    ucred cred{};
    socklen_t len = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) return false;
    // Allow root and non-nobody human UIDs (inside bwrap --unshare-user, host kernel
    // translates the caller's UID back to their real host UID, e.g. 1000).
    return cred.uid == 0 || (cred.uid >= 1000 && cred.uid != 65534);
#else
    (void)fd;
    return false;
#endif
}

} // namespace

std::string argv_to_request(const std::vector<std::string>& argv) {
    size_t i = 0;
    if (i < argv.size() && (argv[i] == "sudo" || ends_with(argv[i], "/sudo"))) {
        ++i;
        while (i < argv.size() && !argv[i].empty() && argv[i][0] == '-') ++i;
    }
    if (i + 2 != argv.size()) return "";
    const std::string& bin = argv[i];
    const std::string& arg = argv[i + 1];
    if (bin == kGadgetScript) {
        if (arg == "up" || arg == "down" || arg == "status") return "gadget " + arg;
        return "";
    }
    if (bin == kClockScript && is_ten_digits(arg)) {
        return "clock " + arg;
    }
    return "";
}

std::vector<std::string> request_to_host_argv(const std::string& raw) {
    const std::string req = trim(raw);
    if (req == "gadget up") return {kGadgetScript, "up"};
    if (req == "gadget down") return {kGadgetScript, "down"};
    if (req == "gadget status") return {kGadgetScript, "status"};
    if (req.rfind("clock ", 0) == 0) {
        const std::string ts = req.substr(6);
        if (is_ten_digits(ts)) return {kClockScript, ts};
    }
    return {};
}

bool call_helper(const std::string& socket_path, const std::string& request, std::string& output, int& exit_code,
                 int timeout_ms) {
    output.clear();
    exit_code = -1;
    if (socket_path.empty() || socket_path.size() >= sizeof(sockaddr_un{}.sun_path)) return false;
    if (request_to_host_argv(request).empty()) return false;

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    const std::string line = request + "\n";
    if (!write_all(fd, line.data(), line.size())) {
        ::close(fd);
        return false;
    }
    ::shutdown(fd, SHUT_WR);

    std::string resp;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[2048];
    while (resp.size() < kMaxResponseBytes) {
        const int left = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        if (left <= 0) break;
        pollfd p{fd, POLLIN, 0};
        const int pr = ::poll(&p, 1, left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) break;
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        const size_t room = kMaxResponseBytes - resp.size();
        resp.append(buf, std::min(room, static_cast<size_t>(n)));
    }
    ::close(fd);

    const size_t nl = resp.find('\n');
    if (nl == std::string::npos || resp.rfind("EXIT ", 0) != 0) {
        output = "helper returned invalid response";
        exit_code = 1;
        return true;
    }
    exit_code = std::atoi(resp.substr(5, nl - 5).c_str());
    output = resp.substr(nl + 1);
    return true;
}

int run_privileged(const std::vector<std::string>& argv, std::string& output, int timeout_ms,
                   const std::string& socket_path) {
    const std::string req = argv_to_request(argv);
    if (!req.empty()) {
        int rc = -1;
        if (call_helper(socket_path, req, output, rc, timeout_ms)) return rc;
    }
    return proc::run_capture(argv, output, timeout_ms);
}

int serve_fd(int fd, Runner runner) {
    if (!peer_allowed(fd)) {
        const std::string msg = "EXIT 1\nhelper: unauthorized peer\n";
        (void)write_all(fd, msg.data(), msg.size());
        return 1;
    }
    std::string req;
    if (!read_line_timeout(fd, req, 2000)) {
        const std::string msg = "EXIT 1\nhelper: request timeout\n";
        (void)write_all(fd, msg.data(), msg.size());
        return 1;
    }
    const auto argv = request_to_host_argv(req);
    if (argv.empty()) {
        const std::string msg = "EXIT 2\nhelper: disallowed request\n";
        (void)write_all(fd, msg.data(), msg.size());
        return 2;
    }
    std::string out;
    const int rc = runner ? runner(argv, out, 40000) : proc::run_capture(argv, out, 40000);
    const std::string reply = "EXIT " + std::to_string(rc) + "\n" + out;
    (void)write_all(fd, reply.data(), reply.size());
    return rc;
}

} // namespace platform::helper
