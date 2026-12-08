/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
 
#include "logger.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#ifdef _WIN32
#  include <io.h>
#  include <process.h>
#else
#  include <fcntl.h>
#  include <unistd.h>
#endif


#ifdef _WIN32
#  ifndef STDOUT_FILENO
#    define STDOUT_FILENO 1
#  endif

#  ifndef isatty
#    define isatty _isatty
#  endif
#endif

namespace logger {

constexpr const char* RESET   = "\033[0m";
constexpr const char* GRAY    = "\033[90m";
constexpr const char* CYAN    = "\033[36m";
constexpr const char* GREEN   = "\033[32m";
constexpr const char* YELLOW  = "\033[33m";
constexpr const char* RED     = "\033[31m";
constexpr const char* MAGENTA = "\033[35m";

const char* level_to_color(LogLevel level) {
    switch (level){
        case LogLevel::TRACE: return GRAY;
        case LogLevel::DEBUG: return CYAN;
        case LogLevel::INFO : return GREEN;
        case LogLevel::WARN : return YELLOW;
        case LogLevel::ERROR: return RED;
        case LogLevel::FATAL: return MAGENTA;
        default             : return RESET;
    }
}

const char* level_to_string(LogLevel level) {
    switch (level) {
        case LogLevel::TRACE: return "T";
        case LogLevel::DEBUG: return "D";
        case LogLevel::INFO : return "I";
        case LogLevel::WARN : return "W";
        case LogLevel::ERROR: return "E";
        case LogLevel::FATAL: return "F";
        default             : return "?";
    }
}

bool term_supports_color() {
    const char* term = getenv("TERM");
    if (!term) return false;

    return
        strstr(term, "xterm") ||
        strstr(term, "color") ||
        strstr(term, "ansi")  ||
        strstr(term, "screen")||
        strstr(term, "tmux")  ||
        strstr(term, "rxvt");
}

bool detect_auto_color() {
    if (getenv("NO_COLOR")) return false;
    // must be a tty
    if (isatty(STDOUT_FILENO) == 0) return false;
    return term_supports_color();
}

bool cached_auto_color() {
    static const bool supported = detect_auto_color();
    return supported;
}

const char* base_name(const char* path) {
    if (!path || path[0] == '\0') {
        return nullptr;
    }

    const char* slash = strrchr(path, '/');
    const char* backslash = strrchr(path, '\\');
    const char* sep = slash;
    if (backslash && (!sep || backslash > sep)) {
        sep = backslash;
    }
    return sep ? sep + 1 : path;
}

std::string current_timestamp() {
    std::time_t now = std::time(nullptr);
    std::tm tm_now{};
#ifdef _WIN32
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif


    char buffer[64];
    std::snprintf(buffer,
                  sizeof(buffer),
                  "%d-%d-%d %02d:%02d:%02d",
                  tm_now.tm_year + 1900,
                  tm_now.tm_mon + 1,
                  tm_now.tm_mday,
                  tm_now.tm_hour,
                  tm_now.tm_min,
                  tm_now.tm_sec);
    return buffer;
}

std::string make_prefix(LogLevel level,
                        const std::string& tag,
                        bool timestamp_enabled,
                        const char* file,
                        int line) {
    std::string prefix;
    if (!tag.empty()) {
        prefix += fmt::format("[{}]", tag);
    }

    prefix += fmt::format("[{}]", level_to_string(level));

    if (timestamp_enabled) {
        prefix += fmt::format("[{}]", current_timestamp());
    }

    const char* name = base_name(file);
    if (name && line > 0) {
        prefix += fmt::format("[{}:{}]", name, line);
    }

    return prefix;
}

void Logger::init(){
    (void)cached_auto_color();
}

void Logger::set_level(LogLevel level) {
    level_ = level;
}

LogLevel Logger::level() {
    return level_;
}

void Logger::set_tag(const char* tag) {
    tag_ = tag ? tag : "";
}

const char* Logger::tag() {
    return tag_.c_str();
}

void Logger::set_color_mode(ColorMode mode) {
    color_mode_ = mode;
}

void Logger::set_timestamp_enabled(bool enabled) {
    timestamp_enabled_ = enabled;
}

bool Logger::timestamp_enabled() {
    return timestamp_enabled_;
}

// conditional log
bool Logger::should_log(LogLevel level) {
    return level >= level_ && level_ != LogLevel::OFF;
}

bool Logger::should_use_color() {
    switch (color_mode_) {
        case ColorMode::DISABLE: return false;
        case ColorMode::ENABLE:  return true;
        case ColorMode::AUTO:
        default:
            return cached_auto_color();
    }
}

namespace {
struct LogFileState {
    std::mutex mutex;
    std::string path;
    long max_bytes{0};
    FILE* fp{nullptr};
    long bytes{0};

    ~LogFileState() { close_locked(); }

    void close_locked() {
        if (fp) {
            std::fclose(fp);
            fp = nullptr;
        }
        bytes = 0;
    }

    bool open_locked() {
        if (path.empty()) return false;
        fp = std::fopen(path.c_str(), "a");
        if (!fp) {
            bytes = 0;
            return false;
        }
#ifndef _WIN32
        ::fcntl(fileno(fp), F_SETFD, FD_CLOEXEC);
#endif
        if (std::fseek(fp, 0, SEEK_END) == 0) {
            const long pos = std::ftell(fp);
            bytes = pos >= 0 ? pos : 0;
        } else {
            bytes = 0;
        }
        return true;
    }
};

LogFileState g_file;
} // namespace

void Logger::set_file(const std::string& path, long max_bytes) {
    std::lock_guard<std::mutex> lock(g_file.mutex);
    g_file.close_locked();
    g_file.path = path;
    g_file.max_bytes = max_bytes;
    if (!g_file.path.empty()) {
        g_file.open_locked();
    }
}

static void append_to_file(const std::string& prefix, const std::string& msg) {
    std::lock_guard<std::mutex> lock(g_file.mutex);
    if (g_file.path.empty()) return;
    if (!g_file.fp && !g_file.open_locked()) return;
    if (g_file.max_bytes > 0 && g_file.bytes > g_file.max_bytes) {
        g_file.close_locked();
        std::rename(g_file.path.c_str(), (g_file.path + ".1").c_str());
        if (!g_file.open_locked()) return;
    }
    const std::time_t now = std::time(nullptr);
    std::tm tm_now{};
#ifdef _WIN32
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    char when[32];
    std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm_now);
    const int written = std::fprintf(g_file.fp, "%s %s %s\n", when, prefix.c_str(), msg.c_str());
    if (written > 0) g_file.bytes += written;
    std::fflush(g_file.fp);
}

void Logger::log(LogLevel level,
                 const std::string& msg,
                 const char* file,
                 int line) {
    if (!should_log(level)) return;

    std::string prefix = make_prefix(level, tag_, timestamp_enabled_, file, line);
    
    if (should_use_color()) {
        printf("%s%s %s%s\n",
               level_to_color(level),
               prefix.c_str(),
               msg.c_str(),
               RESET);
    } else {
        printf("%s %s\n",
               prefix.c_str(),
               msg.c_str());
    }
    // stdout is a socket to APPLaunch on the PET (block-buffered, not readable):
    // flush it, and keep a copy in the log file when one is set.
    std::fflush(stdout);
    append_to_file(prefix, msg);
}

} // namespace logger
