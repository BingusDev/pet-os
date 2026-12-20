/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <functional>
#include <string>
#include <vector>

namespace platform::helper {

// Default root-owned systemd-activated Unix socket shared across bwrap sandboxes via /run.
constexpr const char* kDefaultSocketPath = "/run/pet-os/helper.sock";

// Maps an argv (with or without leading `sudo -n`) for usb-gadget.sh or set-clock.sh
// into a canonical allowlisted helper request string ("gadget up|down|status" or
// "clock <10-digit-epoch>"). Returns "" if argv is not an allowlisted helper action.
std::string argv_to_request(const std::vector<std::string>& argv);

// Validates a raw request line and maps it to the exact host root argv to execute.
// Returns an empty vector if the request is malformed or not allowlisted.
std::vector<std::string> request_to_host_argv(const std::string& request);

// Calls the helper socket with a single request line. Returns true if the helper socket
// handled the request (populating `exit_code` and `output`); returns false if the socket
// is unavailable so the caller can fall back to direct execution (e.g. sudo).
bool call_helper(const std::string& socket_path, const std::string& request, std::string& output, int& exit_code,
                 int timeout_ms = 45000);

// Runs a privileged command (`usb-gadget.sh` or `set-clock.sh`): tries the root helper
// socket first (works inside bwrap --unshare-user where NoNewPrivs blocks sudo), and
// falls back to platform::proc::run_capture(argv, output, timeout_ms) if unavailable.
int run_privileged(const std::vector<std::string>& argv, std::string& output, int timeout_ms,
                   const std::string& socket_path = kDefaultSocketPath);

// Server handler for one accepted Unix socket fd (invoked by `pet-os --helper-serve`
// under systemd socket activation with StandardInput=socket). Verifies SO_PEERCRED,
// validates the request against the strict allowlist, executes it via `runner`, and
// writes "EXIT <code>\n<output>" back on `fd`.
using Runner = std::function<int(const std::vector<std::string>& argv, std::string& output, int timeout_ms)>;
int serve_fd(int fd, Runner runner = {});

} // namespace platform::helper
