/*
 * SPDX-License-Identifier: MIT
 */

#include "platform/file_drop.h"
#include "platform/net.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

namespace platform::jack {
namespace {

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

constexpr size_t kMaxHead = 16 * 1024;
constexpr int kMaxActive = 16;

int accept_cloexec(int fd) {
#ifdef __linux__
    return ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
    const int c = ::accept(fd, nullptr, nullptr);
    if (c >= 0) ::fcntl(c, F_SETFD, FD_CLOEXEC);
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

std::string random_hex_token() {
    unsigned char bytes[16] = {};
    bool ok = false;
    if (FILE* f = std::fopen("/dev/urandom", "rb")) {
        ok = std::fread(bytes, 1, sizeof(bytes), f) == sizeof(bytes);
        std::fclose(f);
    }
    if (!ok) return "";
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (unsigned char b : bytes) {
        out += kHex[b >> 4];
        out += kHex[b & 15];
    }
    return out;
}

bool ct_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

std::string url_decode(const std::string& v) {
    std::string out;
    out.reserve(v.size());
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

std::string cors_headers(const std::string& origin) {
    if (origin.empty()) return "";
    // Allow local Web HUD / loopback origins only.
    if (origin.rfind("http://10.55.0.1", 0) == 0 || origin.rfind("http://127.0.0.1", 0) == 0 ||
        origin.rfind("http://localhost", 0) == 0) {
        return "Access-Control-Allow-Origin: " + origin +
               "\r\nAccess-Control-Allow-Headers: X-Pet-Token, Content-Type\r\n"
               "Access-Control-Allow-Methods: GET, PUT, POST, DELETE, OPTIONS\r\nVary: Origin\r\n";
    }
    return "";
}

void send_response(int fd, int code, const char* reason, const std::string& content_type, const std::string& body,
                   const std::string& extra = "") {
    const std::string head = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\nContent-Type: " + content_type +
                             "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra +
                             "Connection: close\r\n\r\n";
    send_all(fd, head.data(), head.size());
    if (!body.empty()) send_all(fd, body.data(), body.size());
}

std::string query_param(const std::string& query, const std::string& key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        const std::string part = query.substr(pos, amp - pos);
        const size_t eq = part.find('=');
        const std::string k = eq == std::string::npos ? part : part.substr(0, eq);
        if (k == key) return eq == std::string::npos ? "" : url_decode(part.substr(eq + 1));
        pos = amp + 1;
    }
    return "";
}

std::string guess_mime(const std::string& name) {
    const auto dot = name.rfind('.');
    if (dot == std::string::npos) return "application/octet-stream";
    const std::string ext = lower(name.substr(dot + 1));
    if (ext == "txt" || ext == "log" || ext == "md" || ext == "conf") return "text/plain; charset=utf-8";
    if (ext == "json") return "application/json";
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "html" || ext == "htm") return "text/html; charset=utf-8";
    return "application/octet-stream";
}

} // namespace

struct FileDropServer::State {
    std::atomic<bool> stop{false};
    int listen_fd{-1};
    int port{0};
    std::string token;
    std::map<std::string, Bucket> buckets;
    std::thread accept_thread;
    std::mutex mutex;
    std::set<int> fds;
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

FileDropServer::FileDropServer() = default;
FileDropServer::~FileDropServer() { stop(); }

bool FileDropServer::is_safe_bucket(const std::string& bucket) {
    if (bucket.empty() || bucket.size() > 32) return false;
    for (unsigned char c : bucket) {
        if (!(std::islower(c) || std::isdigit(c) || c == '-' || c == '_')) return false;
    }
    return true;
}

bool FileDropServer::is_safe_filename(const std::string& name) {
    if (name.empty() || name.size() > 200) return false;
    if (name == "." || name == ".." || name.front() == '.') return false;
    if (name.find("..") != std::string::npos) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') return false;
    }
    return true;
}

std::string FileDropServer::start(const std::string& address, int port, std::map<std::string, Bucket> buckets) {
    stop();
    const std::string tok = random_hex_token();
    if (tok.empty()) return "could not generate file drop token";

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) return "bad address " + address;

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return std::strerror(errno);
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 8) != 0) {
        const std::string err = address + ":" + std::to_string(port) + ": " + std::strerror(errno);
        ::close(fd);
        return err;
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
        port = ntohs(bound.sin_port);
    }

    auto state = std::make_shared<State>();
    state->listen_fd = fd;
    state->port = port;
    state->token = tok;
    state->buckets = std::move(buckets);
    state_ = state;

    State* s = state.get();
    std::weak_ptr<State> weak = state;
    state->accept_thread = std::thread([s, weak]() {
        while (!s->stop) {
            pollfd p{s->listen_fd, POLLIN, 0};
            const int r = ::poll(&p, 1, 200);
            if (r < 0 && errno != EINTR) break;
            if (r <= 0) continue;
            const int client = accept_cloexec(s->listen_fd);
            if (client < 0) continue;
            auto owned = weak.lock();
            if (!owned || s->stop) {
                ::close(client);
                break;
            }
            if (owned->active.load() >= kMaxActive) {
                send_response(client, 503, "Service Unavailable", "text/plain", "busy\n");
                ::close(client);
                continue;
            }
            ++owned->active;
            std::thread([st = std::move(owned), client]() {
                st->track(client);
                timeval tv{15, 0};
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

                std::string buf;
                char chunk[4096];
                size_t head_end = std::string::npos;
                while ((head_end = buf.find("\r\n\r\n")) == std::string::npos) {
                    if (buf.size() > kMaxHead || st->stop) break;
                    const ssize_t n = ::recv(client, chunk, sizeof(chunk), 0);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) break;
                    buf.append(chunk, static_cast<size_t>(n));
                }

                if (head_end != std::string::npos && !st->stop) {
                    std::istringstream lines(buf.substr(0, head_end));
                    std::string req_line;
                    std::getline(lines, req_line);
                    std::istringstream first(req_line);
                    std::string method, target;
                    first >> method >> target;

                    std::string token_hdr;
                    std::string origin_hdr;
                    long long content_len = -1;
                    std::string hline;
                    while (std::getline(lines, hline)) {
                        const size_t colon = hline.find(':');
                        if (colon == std::string::npos) continue;
                        const std::string k = lower(trim(hline.substr(0, colon)));
                        const std::string v = trim(hline.substr(colon + 1));
                        if (k == "x-pet-token") token_hdr = v;
                        else if (k == "origin") origin_hdr = v;
                        else if (k == "content-length") content_len = std::atoll(v.c_str());
                    }

                    const std::string cors = cors_headers(origin_hdr);
                    std::string path = target;
                    std::string query;
                    const size_t qm = target.find('?');
                    if (qm != std::string::npos) {
                        path = target.substr(0, qm);
                        query = target.substr(qm + 1);
                    }
                    const std::string provided = !token_hdr.empty() ? token_hdr : query_param(query, "token");

                    if (method == "OPTIONS") {
                        send_response(client, 204, "No Content", "text/plain", "", cors);
                    } else if (!ct_equal(provided, st->token)) {
                        send_response(client, 401, "Unauthorized", "application/json", R"({"ok":false,"error":"unauthorized"})", cors);
                    } else if (path == "/api/files" && method == "GET") {
                        const std::string bname = query_param(query, "bucket");
                        if (bname.empty()) {
                            std::string json = "{\"ok\":true,\"buckets\":[";
                            bool first_b = true;
                            for (const auto& [name, b] : st->buckets) {
                                if (!first_b) json += ',';
                                first_b = false;
                                json += "{\"name\":\"" + platform::net::json_escape(name) + "\",\"writable\":" +
                                        (b.writable ? "true" : "false") + "}";
                            }
                            json += "]}";
                            send_response(client, 200, "OK", "application/json", json, cors);
                        } else {
                            auto it = st->buckets.find(bname);
                            if (it == st->buckets.end()) {
                                send_response(client, 404, "Not Found", "application/json", R"({"ok":false,"error":"unknown bucket"})", cors);
                            } else {
                                std::error_code ec;
                                std::filesystem::create_directories(it->second.dir, ec);
                                struct Entry {
                                    std::string name;
                                    uintmax_t size{0};
                                    long long mtime{0};
                                };
                                std::vector<Entry> entries;
                                for (const auto& de : std::filesystem::directory_iterator(it->second.dir, ec)) {
                                    if (!de.is_regular_file(ec)) continue;
                                    const std::string fn = de.path().filename().string();
                                    if (!is_safe_filename(fn)) continue;
                                    Entry e;
                                    e.name = fn;
                                    e.size = de.file_size(ec);
                                    const auto ft = de.last_write_time(ec);
                                    if (!ec) {
                                        const auto sctp = std::chrono::time_point_cast<std::chrono::seconds>(
                                            ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
                                        e.mtime = static_cast<long long>(sctp.time_since_epoch().count());
                                    }
                                    entries.push_back(std::move(e));
                                }
                                std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
                                    return a.mtime != b.mtime ? a.mtime > b.mtime : a.name < b.name;
                                });
                                std::string json = "{\"ok\":true,\"bucket\":\"" + platform::net::json_escape(bname) +
                                                   "\",\"writable\":" + (it->second.writable ? "true" : "false") +
                                                   ",\"files\":[";
                                for (size_t i = 0; i < entries.size(); ++i) {
                                    if (i > 0) json += ',';
                                    json += "{\"name\":\"" + platform::net::json_escape(entries[i].name) +
                                            "\",\"size\":" + std::to_string(entries[i].size) +
                                            ",\"mtime\":" + std::to_string(entries[i].mtime) + "}";
                                }
                                json += "]}";
                                send_response(client, 200, "OK", "application/json", json, cors);
                            }
                        }
                    } else if (path.rfind("/api/files/", 0) == 0) {
                        const std::string rest = path.substr(11);
                        const size_t slash = rest.find('/');
                        const std::string bname = slash == std::string::npos ? "" : rest.substr(0, slash);
                        const std::string fname = slash == std::string::npos ? "" : url_decode(rest.substr(slash + 1));
                        auto it = st->buckets.find(bname);
                        if (!is_safe_bucket(bname) || it == st->buckets.end() || !is_safe_filename(fname)) {
                            send_response(client, 400, "Bad Request", "application/json", R"({"ok":false,"error":"invalid bucket or filename"})", cors);
                        } else if (method == "GET") {
                            const std::filesystem::path full = it->second.dir / fname;
                            std::error_code ec;
                            if (!std::filesystem::is_regular_file(full, ec)) {
                                send_response(client, 404, "Not Found", "application/json", R"({"ok":false,"error":"not found"})", cors);
                            } else {
                                const auto fsize = std::filesystem::file_size(full, ec);
                                std::ifstream in(full, std::ios::binary);
                                if (!in || ec) {
                                    send_response(client, 500, "Internal Server Error", "application/json", R"({"ok":false,"error":"read error"})", cors);
                                } else {
                                    const std::string head =
                                        "HTTP/1.1 200 OK\r\nContent-Type: " + guess_mime(fname) +
                                        "\r\nContent-Length: " + std::to_string(fsize) +
                                        "\r\nContent-Disposition: attachment; filename=\"" + fname + "\"\r\n" + cors +
                                        "Connection: close\r\n\r\n";
                                    if (send_all(client, head.data(), head.size())) {
                                        char io_buf[16384];
                                        while (in && !st->stop) {
                                            in.read(io_buf, sizeof(io_buf));
                                            const auto got = in.gcount();
                                            if (got <= 0) break;
                                            if (!send_all(client, io_buf, static_cast<size_t>(got))) break;
                                        }
                                    }
                                }
                            }
                        } else if (method == "PUT" || method == "POST") {
                            if (!it->second.writable) {
                                send_response(client, 403, "Forbidden", "application/json", R"({"ok":false,"error":"bucket is read-only"})", cors);
                            } else if (content_len < 0 || static_cast<size_t>(content_len) > kMaxUploadBytes) {
                                send_response(client, 413, "Payload Too Large", "application/json", R"({"ok":false,"error":"missing or oversized Content-Length"})", cors);
                            } else {
                                std::error_code ec;
                                std::filesystem::create_directories(it->second.dir, ec);
                                const std::filesystem::path target_path = it->second.dir / fname;
                                const std::filesystem::path tmp_path = it->second.dir / (".tmp-" + random_hex_token());
                                std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
                                bool ok = static_cast<bool>(out);
                                size_t remaining = static_cast<size_t>(content_len);
                                const std::string already = buf.substr(head_end + 4);
                                if (ok && !already.empty()) {
                                    const size_t take = std::min(remaining, already.size());
                                    out.write(already.data(), static_cast<std::streamsize>(take));
                                    remaining -= take;
                                    ok = static_cast<bool>(out);
                                }
                                char io_buf[16384];
                                while (ok && remaining > 0 && !st->stop) {
                                    const size_t want = std::min(sizeof(io_buf), remaining);
                                    const ssize_t n = ::recv(client, io_buf, want, 0);
                                    if (n < 0 && errno == EINTR) continue;
                                    if (n <= 0) {
                                        ok = false;
                                        break;
                                    }
                                    out.write(io_buf, n);
                                    remaining -= static_cast<size_t>(n);
                                    ok = static_cast<bool>(out);
                                }
                                out.close();
                                if (ok && remaining == 0) {
                                    std::filesystem::rename(tmp_path, target_path, ec);
                                    if (ec) {
                                        std::filesystem::remove(tmp_path, ec);
                                        send_response(client, 500, "Internal Server Error", "application/json", R"({"ok":false,"error":"rename failed"})", cors);
                                    } else {
                                        send_response(client, 200, "OK", "application/json",
                                                      "{\"ok\":true,\"name\":\"" + platform::net::json_escape(fname) +
                                                          "\",\"size\":" + std::to_string(content_len) + "}",
                                                      cors);
                                    }
                                } else {
                                    std::filesystem::remove(tmp_path, ec);
                                    send_response(client, 400, "Bad Request", "application/json", R"({"ok":false,"error":"incomplete upload"})", cors);
                                }
                            }
                        } else if (method == "DELETE") {
                            if (!it->second.writable) {
                                send_response(client, 403, "Forbidden", "application/json", R"({"ok":false,"error":"bucket is read-only"})", cors);
                            } else {
                                std::error_code ec;
                                const bool removed = std::filesystem::remove(it->second.dir / fname, ec);
                                if (!removed || ec) {
                                    send_response(client, 404, "Not Found", "application/json", R"({"ok":false,"error":"not found"})", cors);
                                } else {
                                    send_response(client, 200, "OK", "application/json", R"({"ok":true})", cors);
                                }
                            }
                        } else {
                            send_response(client, 405, "Method Not Allowed", "application/json", R"({"ok":false,"error":"method not allowed"})", cors);
                        }
                    } else {
                        send_response(client, 404, "Not Found", "application/json", R"({"ok":false,"error":"not found"})", cors);
                    }
                }

                st->untrack_close(client);
                --st->active;
            }).detach();
        }
    });

    return "";
}

void FileDropServer::stop() {
    if (!state_) return;
    auto state = std::move(state_);
    state->stop = true;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        for (int fd : state->fds) ::shutdown(fd, SHUT_RDWR);
    }
    if (state->listen_fd >= 0) ::shutdown(state->listen_fd, SHUT_RDWR);
    if (state->accept_thread.joinable()) state->accept_thread.join();
    if (state->listen_fd >= 0) {
        ::close(state->listen_fd);
        state->listen_fd = -1;
    }
}

bool FileDropServer::running() const { return state_ != nullptr; }
int FileDropServer::port() const { return state_ ? state_->port : 0; }
std::string FileDropServer::token() const { return state_ ? state_->token : ""; }

} // namespace platform::jack
