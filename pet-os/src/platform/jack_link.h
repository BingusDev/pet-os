/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

// JACK IN transport on the PET side. The PC app always dials out to the PET
// over the USB network link, so nothing on the PC listens (no firewall prompt,
// nothing to clean up). See pet-os/jackin/PROTOCOL.md.
namespace platform::jack {

// The control line: JSON objects, one per line. One PC at a time; a newer
// connection replaces the old one (the app relaunching itself elevated).
class LineServer {
public:
    LineServer() = default;
    ~LineServer();
    LineServer(const LineServer&) = delete;
    LineServer& operator=(const LineServer&) = delete;

    // Binds address:port. Returns "" or a short error.
    std::string listen(const std::string& address, int port);
    void close();
    bool listening() const { return listen_fd_ >= 0; }
    bool connected() const { return client_fd_ >= 0; }

    struct Poll {
        bool connected{false};     // a PC connected (or replaced the old one)
        bool disconnected{false};  // the PC went away
        std::vector<std::string> lines;
    };
    // Never blocks.
    Poll poll();
    // Adds the newline. Never blocks: bytes the socket won't take yet are queued
    // and written from poll(). A `droppable` line (a mirror frame band) is
    // refused (false) while more than kDropBacklog is waiting; any line that
    // takes the backlog past kMaxBacklog drops the client.
    bool send(const std::string& line, bool droppable = false);
    // Waits up to `timeout_ms` for queued lines to go out (before a deliberate close).
    void flush(int timeout_ms);
    size_t backlog() const { return out_.size(); }
    void drop_client();

    static constexpr size_t kDropBacklog = 256 * 1024;
    static constexpr size_t kMaxBacklog = 4 * 1024 * 1024;

    // A line longer than this drops the connection (a 15 s voice clip is ~650 KB of base64).
    static constexpr size_t kMaxLine = 2 * 1024 * 1024;

private:
    int listen_fd_{-1};
    int client_fd_{-1};
    std::string buffer_;
    std::string out_;  // lines accepted by send() that the socket hasn't taken yet
    bool pending_disconnect_{false};
    void drop_client_internal(bool notify);
    bool flush_some();
};

// "Share PC Internet": an HTTP proxy on the PET (CONNECT and plain http://)
// whose upstream connections are made by the PC. For each proxy request the
// relay asks the PC (through `open`) to dial host:port and then connect back
// to the tunnel port with "tunnel <id>\n"; bytes are piped both ways.
class Relay {
public:
    // Called from relay threads: send {"t":"net_open","id":..,"host":..,"port":..} to the PC.
    using OpenFn = std::function<void(int id, const std::string& host, int port)>;

    Relay();
    ~Relay();
    Relay(const Relay&) = delete;
    Relay& operator=(const Relay&) = delete;

    // proxy_address:proxy_port is what PET programs use (127.0.0.1:3128);
    // tunnel_address:tunnel_port is where the PC dials back. Returns "" or an error.
    std::string start(const std::string& proxy_address, int proxy_port, const std::string& tunnel_address,
                      int tunnel_port, OpenFn open);
    void stop();
    // The PC couldn't reach the host for request `id` (answers 502).
    void fail(int id);
    bool running() const;
    int active() const;  // open tunnels

    // Parses a proxy request head. CONNECT host:port, or an absolute http:// URL
    // (port 80 by default). Public for tests.
    static bool parse_request(const std::string& head, std::string& host, int& port, bool& is_connect);

private:
    struct State;
    std::shared_ptr<State> state_;
};

// Decodes standard base64 (padding optional, whitespace skipped); false on bad input.
bool base64_decode(const std::string& text, std::string& out);

// Sets / clears the Share PC Internet proxy URL (stored thread-safely in-process,
// never mutating the process environment at runtime).
void set_proxy_env(const std::string& proxy_url);
// Current Share PC Internet proxy URL, or "" when inactive.
std::string proxy_url();
// True while set_proxy_env has a proxy set (the status bar shows "PC NET").
bool proxy_active();
// Parses "http://127.0.0.1:3128" into host + port.
bool parse_proxy_host_port(const std::string& url, std::string& host, int& port);
// Opens an HTTP CONNECT tunnel through proxy_host:proxy_port to target_host:target_port
// and bridges STDIN/STDOUT bidirectionally (used by ssh -o ProxyCommand=...). Returns 0 on clean EOF.
int proxy_connect_stdio(const std::string& proxy_host, int proxy_port, const std::string& target_host, int target_port);

} // namespace platform::jack
