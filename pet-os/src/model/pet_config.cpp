/*
 * SPDX-License-Identifier: MIT
 */

#include "model/pet_config.h"

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace model {
namespace {

std::string trim(const std::string& value) {
    size_t begin = 0;
    size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

std::string lowercase(std::string value) {
    for (char& c : value) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return value;
}

bool parse_bool(const std::string& value, bool fallback) {
    const std::string v = lowercase(value);
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return fallback;
}

int to_int(const std::string& value, int fallback) {
    if (value.empty()) return fallback;
    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (errno == ERANGE || !end || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX) {
        return fallback;
    }
    return static_cast<int>(parsed);
}

int to_port(const std::string& value, int fallback, int max_port = 65535) {
    const int parsed = to_int(value, -1);
    return (parsed >= 1 && parsed <= max_port) ? parsed : fallback;
}

// "<name>|<address>|<probe>"
bool parse_host(const std::string& value, HostConfig& host) {
    const size_t first = value.find('|');
    const size_t second = first == std::string::npos ? std::string::npos : value.find('|', first + 1);
    if (second == std::string::npos) {
        return false;
    }
    host.name = trim(value.substr(0, first));
    host.address = trim(value.substr(first + 1, second - first - 1));
    const std::string probe = lowercase(trim(value.substr(second + 1)));
    if (host.name.empty() || host.address.empty()) {
        return false;
    }
    if (probe == "ps5") {
        host.probe = ProbeKind::Ps5;
        host.port = 9302;
        return true;
    }
    if (probe.rfind("tcp:", 0) == 0) {
        host.probe = ProbeKind::Tcp;
        host.port = to_port(probe.substr(4), -1);
        return host.port > 0;
    }
    return false;
}

// "<label>|<ssh target>|<note>[|<port>]"
bool parse_bookmark(const std::string& value, SshBookmark& out) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        const size_t bar = value.find('|', start);
        parts.push_back(trim(value.substr(start, bar == std::string::npos ? std::string::npos : bar - start)));
        if (bar == std::string::npos) break;
        start = bar + 1;
    }
    if (parts.size() < 2 || parts[0].empty() || parts[1].empty()) {
        return false;
    }
    out.label = parts[0];
    out.target = parts[1];
    out.note = parts.size() > 2 ? parts[2] : "";
    if (parts.size() > 3 && !parts[3].empty()) {
        const int port = to_port(parts[3], -1);
        if (port < 1) return false;
        out.port = port;
    } else {
        out.port = 0;
    }
    return true;
}

void parse_pet_config_into(const std::string& text,
                           PetConfig& config,
                           bool& operator_set,
                           std::vector<std::string>* warnings) {
    std::istringstream input(text);
    std::string section;
    std::string line;
    int line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        line = trim(line);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            section = lowercase(trim(line.substr(1, line.size() - 2)));
            continue;
        }
        const size_t separator = line.find('=');
        if (separator == std::string::npos) {
            continue;
        }
        const std::string key = lowercase(trim(line.substr(0, separator)));
        const std::string value = trim(line.substr(separator + 1));

        if (section == "navi") {
            if (key == "name" && !value.empty()) config.navi_name = value;
            else if (key == "owner") config.navi_owner = value;
            else if (key == "picture") config.navi_picture = value;
        } else if (section == "bridge") {
            if (key == "url") {
                config.bridge_url = value;
            } else if (key == "token") {
                config.bridge_token = value;
            } else if (key == "timeout_s") {
                config.bridge_timeout_s = to_int(value, config.bridge_timeout_s);
            }
        } else if (section == "netscan") {
            if (key == "timeout_ms") {
                config.netscan_timeout_ms = to_int(value, config.netscan_timeout_ms);
            } else if (key == "host") {
                HostConfig host;
                if (parse_host(value, host)) {
                    config.hosts.push_back(std::move(host));
                } else if (warnings) {
                    warnings->push_back("bad host line " + std::to_string(line_number) + ": " + value);
                }
            }
        } else if (section == "power") {
            if (key == "sleep_after_s") config.sleep_after_s = to_int(value, config.sleep_after_s);
            else if (key == "backlight") config.backlight = value;
            else if (key == "dim_after_s") config.dim_after_s = to_int(value, config.dim_after_s);
            else if (key == "dim_percent") config.dim_percent = to_int(value, config.dim_percent);
            else if (key == "profiles") config.power_profiles = parse_bool(value, config.power_profiles);
        } else if (section == "voice") {
            if (key == "record_cmd") config.voice_record_cmd = value;
            else if (key == "max_s") config.voice_max_s = to_int(value, config.voice_max_s);
            else if (key == "tts_cmd") config.voice_tts_cmd = value;
            else if (key == "desktop_wav") config.voice_desktop_wav = value;
        } else if (section == "terminal") {
            if (key == "ssh_cmd") {
                config.ssh_cmd = value;
            } else if (key == "ssh_config_import") {
                config.ssh_config_import = value;
            } else if (key == "host") {
                SshBookmark bookmark;
                if (parse_bookmark(value, bookmark)) {
                    config.bookmarks.push_back(std::move(bookmark));
                } else if (warnings) {
                    warnings->push_back("bad terminal host line " + std::to_string(line_number) + ": " + value);
                }
            }
        } else if (section == "jellyfin") {
            if (key == "url") config.jellyfin_url = value;
            else if (key == "api_key") config.jellyfin_api_key = value;
            else if (key == "user") config.jellyfin_user = value;
            else if (key == "player") config.jellyfin_player = value;
            else if (key == "max_bitrate") config.jellyfin_max_bitrate = to_int(value, config.jellyfin_max_bitrate);
            else if (key == "width") config.jellyfin_width = to_int(value, config.jellyfin_width);
            else if (key == "pc_user") config.jellyfin_pc_user = value;
            else if (key == "pc_password") config.jellyfin_pc_password = value;
            else if (key == "pc_direct") config.jellyfin_pc_direct = parse_bool(value, config.jellyfin_pc_direct);
        } else if (section == "clock") {
            if (key == "set") config.clock_set = value;
        } else if (section == "romm") {
            if (key == "url") config.romm_url = value;
            else if (key == "token") config.romm_token = value;
        } else if (section == "retro") {
            if (key == "player") config.retro_player = value;
            else if (key == "dir") config.retro_dir = value;
            else if (key == "sync_saves") config.retro_sync_saves = parse_bool(value, config.retro_sync_saves);
            else if (key == "systems") {
                // RomM platform slugs, in tab order (comma or space separated).
                config.retro_systems.clear();
                std::string slug;
                for (const char c : value + ",") {
                    if (c == ',' || c == ' ' || c == '\t') {
                        if (!slug.empty()) config.retro_systems.push_back(lowercase(slug));
                        slug.clear();
                    } else {
                        slug += c;
                    }
                }
            }
            else if (key.rfind("core_", 0) == 0 && key.size() > 5) config.retro_cores[key.substr(5)] = value;
        } else if (section == "remote") {
            if (key == "send_device") config.ir_send_device = value;
            else if (key == "recv_device") config.ir_recv_device = value;
            else if (key == "dir") config.remote_dir = value;
        } else if (section == "lantech") {
            if (key == "interface") config.lan_interface = value;
            else if (key == "speed_test") config.lan_speed_test = parse_bool(value, config.lan_speed_test);
            else if (key == "speed_down_url") config.lan_speed_down_url = value;
            else if (key == "speed_up_url") config.lan_speed_up_url = value;
            else if (key == "report_dir") config.lan_report_dir = value;
            else if (key == "known_dir") config.lan_known_dir = value;
            else if (key == "static") {
                // The first static= line replaces the built-in guesses.
                if (!config.lan_static_from_config) config.lan_static.clear();
                config.lan_static_from_config = true;
                config.lan_static.push_back(value);
            }
        } else if (section == "jackin") {
            const auto set_port = [&](int& field, int max_port) {
                const int port = to_port(value, -1, max_port);
                if (port > 0) {
                    field = port;
                } else if (warnings) {
                    warnings->push_back("bad jackin " + key + " line " + std::to_string(line_number) + ": " + value);
                }
            };
            if (key == "listen") config.jack_listen = value;
            else if (key == "port") set_port(config.jack_port, 65535);
            else if (key == "tunnel_port") set_port(config.jack_tunnel_port, 65535);
            else if (key == "media_port") set_port(config.jack_media_port, 65534);
            else if (key == "proxy_port") set_port(config.jack_proxy_port, 65535);
            else if (key == "gadget_up") config.jack_gadget_up = value;
            else if (key == "gadget_down") config.jack_gadget_down = value;
            else if ((key == "operator" || key == "owner") && !value.empty()) {
                config.jack_operator = value;
                operator_set = true;
            }
            else if (key == "state_dir" && !value.empty()) config.jack_state_dir = value;
            else if (key == "reports") config.jack_reports = parse_bool(value, config.jack_reports);
            else if (key == "file_port") {
                const int p = to_int(value, -1);
                if (p == 0 || (p >= 1 && p <= 65535)) config.jack_file_port = p;
                else if (warnings) warnings->push_back("bad jackin file_port line " + std::to_string(line_number) + ": " + value);
            } else if (key == "web_hud") config.jack_web_hud = parse_bool(value, config.jack_web_hud);
            else if (key == "web_port") {
                const int p = to_int(value, -1);
                if (p == 0 || (p >= 1 && p <= 65535)) config.jack_web_port = p;
                else if (warnings) warnings->push_back("bad jackin web_port line " + std::to_string(line_number) + ": " + value);
            } else if (key == "lan_listen") config.jack_lan_listen = value;
            else if (key == "lan_port") set_port(config.jack_lan_port, 65535);
            else if (key == "ask_on_pet") config.jack_pc_ask = parse_bool(value, config.jack_pc_ask);
            else if (key == "pc_control") {}  // rev27/rev28 key: [K] is no longer asked for unless ask_on_pet=on
        }
    }
}

} // namespace

std::string HostConfig::probe_label() const {
    return probe == ProbeKind::Ps5 ? "ps5 discovery" : "tcp:" + std::to_string(port);
}

PetConfig parse_pet_config(const std::string& text, std::vector<std::string>* warnings) {
    PetConfig config;
    bool operator_set = false;
    parse_pet_config_into(text, config, operator_set, warnings);
    if (!operator_set && !config.navi_owner.empty()) config.jack_operator = config.navi_owner;
    return config;
}

bool load_pet_config(const std::string& path, PetConfig& out, std::vector<std::string>* warnings) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    PetConfig config;
    bool operator_set = false;
    std::stringstream main_buf;
    main_buf << file.rdbuf();
    parse_pet_config_into(main_buf.str(), config, operator_set, warnings);
    // Personal settings live next to it in <name>.local.conf (not packaged, not
    // in git): read after the main file in a fresh pass so keys before its first
    // [section] do not inherit the last section of the main file.
    std::ifstream local(local_config_path(path));
    if (local) {
        std::stringstream local_buf;
        local_buf << local.rdbuf();
        parse_pet_config_into(local_buf.str(), config, operator_set, warnings);
    }
    if (!operator_set && !config.navi_owner.empty()) config.jack_operator = config.navi_owner;
    out = std::move(config);
    return true;
}

std::string local_config_path(const std::string& path) {
    const std::string ext = ".conf";
    if (path.size() > ext.size() && path.compare(path.size() - ext.size(), ext.size(), ext) == 0) {
        return path.substr(0, path.size() - ext.size()) + ".local.conf";
    }
    return path + ".local";
}

} // namespace model
