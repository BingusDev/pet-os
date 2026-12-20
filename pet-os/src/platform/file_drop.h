/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <string>

namespace platform::jack {

// Sandboxed, token-authenticated HTTP file transfer server on the Jack In USB link
// (10.55.0.1 only). Exposes named buckets (e.g. "drop", "roms", "reports", "snaps")
// so a linked PC or Web HUD can push/pull files without touching the read-only
// mass-storage drive or exposing arbitrary filesystem paths.
//
// Endpoints (all require token via "X-Pet-Token" header or "?token=" query param):
//   GET    /api/files?bucket=<name>        -> JSON listing of files in bucket
//   GET    /api/files/<bucket>/<filename>  -> download file (streamed)
//   PUT    /api/files/<bucket>/<filename>  -> upload file (streamed to disk, atomic rename)
//   POST   /api/files/<bucket>/<filename>  -> upload file (same as PUT)
//   DELETE /api/files/<bucket>/<filename>  -> delete file (only in writable buckets)
class FileDropServer {
public:
    struct Bucket {
        std::filesystem::path dir;
        bool writable{true};
    };

    FileDropServer();
    ~FileDropServer();
    FileDropServer(const FileDropServer&) = delete;
    FileDropServer& operator=(const FileDropServer&) = delete;

    // Starts listening on address:port with the given named buckets.
    // Generates a fresh 128-bit random token. Returns "" or an error string.
    std::string start(const std::string& address, int port, std::map<std::string, Bucket> buckets);
    void stop();

    bool running() const;
    int port() const;
    std::string token() const;

    // Validates a single-segment filename (no slashes, "..", leading '.', or control chars).
    static bool is_safe_filename(const std::string& name);
    // Validates a bucket name (lowercase letters, digits, '-' or '_').
    static bool is_safe_bucket(const std::string& bucket);

    static constexpr size_t kMaxUploadBytes = 64 * 1024 * 1024;  // 64 MB

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace platform::jack
