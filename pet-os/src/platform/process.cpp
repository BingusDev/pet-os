/*
 * SPDX-License-Identifier: MIT
 */

#include "process.h"
#include "platform/jack_link.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

extern char** environ;

namespace platform::proc {
namespace {

// Between fork() and exec() the child of a multithreaded process may only make
// async-signal-safe calls: another thread could have held the malloc lock at fork
// time. So argv, envp and the /dev/null descriptor are all prepared before fork().

int make_pipe_cloexec(int fds[2]) {
#ifdef __linux__
    return ::pipe2(fds, O_CLOEXEC);
#else
    if (::pipe(fds) != 0) return -1;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
#endif
}

std::vector<char*> c_argv(const std::vector<std::string>& argv) {
    std::vector<char*> out;
    for (const auto& arg : argv) out.push_back(const_cast<char*>(arg.c_str()));
    out.push_back(nullptr);
    return out;
}

// Opened once, before any fork; O_CLOEXEC so exec'd programs don't inherit the extra fd.
int null_fd() {
    static const int fd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    return fd;
}

void redirect_to_null(int fd, int target) {
    if (fd >= 0) dup2(fd, target);
}

// A copy of the current environment with `overrides` ("NAME=value") replacing or adding entries.
std::vector<std::string> env_with(const std::vector<std::string>& overrides) {
    std::vector<std::string> out;
    for (char** e = environ; e && *e; ++e) {
        const std::string entry(*e);
        const std::string name = entry.substr(0, entry.find('='));
        bool replaced = false;
        for (const auto& o : overrides) replaced |= o.compare(0, name.size() + 1, name + "=") == 0;
        if (!replaced) out.push_back(entry);
    }
    out.insert(out.end(), overrides.begin(), overrides.end());
    return out;
}

std::vector<std::string> proxy_env_overrides() {
    const std::string proxy = platform::jack::proxy_url();
    if (proxy.empty()) return {};
    return {
        "http_proxy=" + proxy,
        "https_proxy=" + proxy,
        "HTTP_PROXY=" + proxy,
        "HTTPS_PROXY=" + proxy,
        "no_proxy=localhost,127.0.0.1,10.55.0.1,.ts.net,100.64.0.0/10,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16",
    };
}

} // namespace

std::vector<std::string> split_command(const std::string& line) {
    std::vector<std::string> out;
    std::string word;
    bool in_word = false;
    char quote = 0;
    for (const char c : line) {
        if (quote) {
            if (c == quote) quote = 0;
            else word += c;
        } else if (c == '\'' || c == '"') {
            quote = c;
            in_word = true;
        } else if (c == ' ' || c == '\t') {
            if (in_word) out.push_back(word);
            word.clear();
            in_word = false;
        } else {
            word += c;
            in_word = true;
        }
    }
    if (in_word) out.push_back(word);
    return out;
}

std::string expand_home(const std::string& path) {
    if (path.rfind("~/", 0) == 0) {
        const char* home = std::getenv("HOME");
        return std::string(home ? home : "") + path.substr(1);
    }
    return path;
}

pid_t spawn(const std::vector<std::string>& argv, const std::string& stdin_text) {
    if (argv.empty()) return -1;
    auto args = c_argv(argv);
    const auto proxy_overrides = proxy_env_overrides();
    std::vector<std::string> child_env;
    std::vector<char*> child_envp;
    if (!proxy_overrides.empty()) {
        child_env = env_with(proxy_overrides);
        child_envp = c_argv(child_env);
    }
    const int devnull = null_fd();
    int in_pipe[2] = {-1, -1};
    if (!stdin_text.empty() && make_pipe_cloexec(in_pipe) != 0) return -1;
    const pid_t pid = fork();
    if (pid < 0) {
        if (in_pipe[0] >= 0) {
            ::close(in_pipe[0]);
            ::close(in_pipe[1]);
        }
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        if (in_pipe[0] >= 0) {
            dup2(in_pipe[0], 0);
            ::close(in_pipe[0]);
            ::close(in_pipe[1]);
        } else {
            redirect_to_null(devnull, 0);
        }
        redirect_to_null(devnull, 1);
        redirect_to_null(devnull, 2);
        if (!child_envp.empty()) environ = child_envp.data();
        execvp(args[0], args.data());
        _exit(127);
    }
    (void)setpgid(pid, pid);
    if (in_pipe[0] >= 0) {
        ::close(in_pipe[0]);
        const int fl = fcntl(in_pipe[1], F_GETFL, 0);
        if (fl >= 0) fcntl(in_pipe[1], F_SETFL, fl | O_NONBLOCK);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        size_t off = 0;
        while (off < stdin_text.size()) {
            const ssize_t n = ::write(in_pipe[1], stdin_text.data() + off, stdin_text.size() - off);
            if (n > 0) {
                off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
                if (left <= 0) break;
                pollfd pfd{in_pipe[1], POLLOUT, 0};
                const int rc = poll(&pfd, 1, static_cast<int>(left));
                if (rc < 0 && errno == EINTR) continue;
                if (rc <= 0) break;
                continue;
            }
            break;
        }
        ::close(in_pipe[1]);
    }
    return pid;
}

bool alive(pid_t pid, int* exit_status) {
    if (pid <= 0) return false;
    int status = 0;
    pid_t r;
    do {
        r = waitpid(pid, &status, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == 0) return true;
    if (exit_status) *exit_status = r == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return false;
}

int stop(pid_t pid, int sig, int wait_ms) {
    if (pid <= 0) return -1;
    kill(-pid, sig);
    kill(pid, sig);
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, wait_ms));
    for (;;) {
        pid_t r;
        do {
            r = waitpid(pid, &status, WNOHANG);
        } while (r < 0 && errno == EINTR);
        if (r == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (r < 0) return -1;
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return -1;
}

int run_capture(const std::vector<std::string>& argv, std::string& out, int timeout_ms, bool merge_stderr,
                size_t max_bytes) {
    if (argv.empty()) return -1;
    auto args = c_argv(argv);
    const auto proxy_overrides = proxy_env_overrides();
    std::vector<std::string> child_env;
    std::vector<char*> child_envp;
    if (!proxy_overrides.empty()) {
        child_env = env_with(proxy_overrides);
        child_envp = c_argv(child_env);
    }
    const int devnull = null_fd();
    int out_pipe[2];
    if (make_pipe_cloexec(out_pipe) != 0) return -1;
    const pid_t pid = fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        redirect_to_null(devnull, 0);
        dup2(out_pipe[1], 1);
        if (merge_stderr) dup2(out_pipe[1], 2);
        else redirect_to_null(devnull, 2);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        if (!child_envp.empty()) environ = child_envp.data();
        execvp(args[0], args.data());
        _exit(127);
    }
    (void)setpgid(pid, pid);
    ::close(out_pipe[1]);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buffer[4096];
    bool timed_out = false;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) {
            timed_out = true;
            break;
        }
        pollfd pfd{out_pipe[0], POLLIN, 0};
        const int rc = poll(&pfd, 1, static_cast<int>(left));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) {
            timed_out = rc == 0;
            break;
        }
        const ssize_t n = ::read(out_pipe[0], buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        // Keep reading past the cap so the child never blocks on a full pipe.
        if (out.size() < max_bytes) out.append(buffer, std::min(static_cast<size_t>(n), max_bytes - out.size()));
    }
    ::close(out_pipe[0]);
    if (timed_out) {
        stop(pid, SIGKILL, 200);
        return -2;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

PtySession::~PtySession() {
    close();
}

bool PtySession::start(const std::vector<std::string>& argv, int cols, int rows, std::string& error) {
    close();
    if (argv.empty()) {
        error = "no command";
        return false;
    }
    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    auto args = c_argv(argv);
    std::vector<std::string> overrides = {"TERM=vt100", "LANG=C.UTF-8"};
    const auto proxy_overrides = proxy_env_overrides();
    overrides.insert(overrides.end(), proxy_overrides.begin(), proxy_overrides.end());
    const auto env = env_with(overrides);
    auto envp = c_argv(env);
    int master = -1;
    const pid_t pid = forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) {
        error = std::string("forkpty: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0) {
        environ = envp.data();  // a pointer swap, safe after fork; execvp passes it on
        execvp(args[0], args.data());
        _exit(127);
    }
    fcntl(master, F_SETFD, FD_CLOEXEC);
    const int fl = fcntl(master, F_GETFL, 0);
    if (fl >= 0) fcntl(master, F_SETFL, fl | O_NONBLOCK);
    fd_ = master;
    pid_ = pid;
    exit_status_ = -1;
    return true;
}

bool PtySession::read(std::string& out) {
    if (fd_ < 0) return false;
    char buffer[4096];
    while (true) {
        const ssize_t n = ::read(fd_, buffer, sizeof(buffer));
        if (n > 0) {
            out.append(buffer, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        // EOF / EIO: the program exited (Linux reports EIO on the master).
        ::close(fd_);
        fd_ = -1;
        if (pid_ > 0) {
            int status = -1;
            if (!alive(pid_, &status)) {
                exit_status_ = status;
            } else {
                exit_status_ = stop(pid_, SIGHUP, 100);
            }
            pid_ = -1;
        }
        return false;
    }
    if (pid_ > 0) {
        int status = -1;
        if (!alive(pid_, &status)) {
            exit_status_ = status;
            pid_ = -1;
        }
    }
    return true;
}

void PtySession::write(const std::string& data) {
    if (fd_ < 0) return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd_, data.data() + done, data.size() - done);
        if (n > 0) {
            done += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) break;
            pollfd pfd{fd_, POLLOUT, 0};
            const int rc = poll(&pfd, 1, static_cast<int>(left));
            if (rc < 0 && errno == EINTR) continue;
            if (rc <= 0) break;
        } else {
            break;
        }
    }
}

void PtySession::resize(int cols, int rows) {
    if (fd_ < 0) return;
    winsize ws{};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    ioctl(fd_, TIOCSWINSZ, &ws);
}

void PtySession::close() {
    if (pid_ > 0) {
        exit_status_ = stop(pid_, SIGHUP, 300);
        pid_ = -1;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

} // namespace platform::proc
