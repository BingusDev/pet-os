/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "platform/jack_link.h"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <vector>

namespace platform::jack {

// Zero-dependency, non-blocking C++ HTTP + RFC 6455 WebSocket server for the
// built-in Jack In Web HUD (default 10.55.0.1:7340). Runs only while the Jack In
// chip is active, requires zero extra threads, and uses < 50 KB RAM while idle.
//
// - GET / or /index.html  -> serves the self-contained MMBN Operator HUD HTML
// - GET /ws               -> upgrades to WebSocket; text frames carry the exact
//                            same JSON messages as the TCP LineServer protocol.
class WebHudServer {
public:
    WebHudServer() = default;
    ~WebHudServer();
    WebHudServer(const WebHudServer&) = delete;
    WebHudServer& operator=(const WebHudServer&) = delete;

    // Optional path to jackin/web/index.html (falls back to embedded HTML if absent).
    void set_html_path(std::filesystem::path path) { html_path_ = std::move(path); }

    // Binds address:port non-blockingly. Returns "" or a short error.
    std::string listen(const std::string& address, int port);
    void close();
    bool listening() const { return listen_fd_ >= 0; }
    bool connected() const { return ws_fd_ >= 0; }
    int port() const { return port_; }

    // Never blocks. Accepts HTTP/WS connections, serves static HUD requests,
    // and pumps WebSocket frames into/out of the active browser session.
    LineServer::Poll poll();

    // Sends one JSON message as an RFC 6455 text frame. Never blocks.
    bool send(const std::string& json, bool droppable = false);
    void flush(int timeout_ms);
    void drop_client();

    // Public helpers for unit tests (RFC 6455 handshake + frame codec).
    static std::string websocket_accept(const std::string& client_key);
    static std::string encode_ws_frame(uint8_t opcode, const std::string& payload);

    static constexpr size_t kDropBacklog = 256 * 1024;
    static constexpr size_t kMaxBacklog = 4 * 1024 * 1024;
    static constexpr size_t kMaxMessage = 2 * 1024 * 1024;

private:
    struct PendingHttp {
        int fd{-1};
        std::string in;
        std::string out;
        bool responding{false};
        int age_ticks{0};
    };

    void drop_ws_internal(bool notify);
    bool flush_ws();
    void handle_http_request(PendingHttp& conn, LineServer::Poll& out_poll);
    std::string load_html() const;

    int listen_fd_{-1};
    int port_{0};
    std::filesystem::path html_path_;
    std::vector<PendingHttp> http_conns_;

    int ws_fd_{-1};
    std::string ws_in_;
    std::string ws_out_;
    bool pending_disconnect_{false};
};

} // namespace platform::jack
