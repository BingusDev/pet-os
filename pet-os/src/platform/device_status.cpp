/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "device_status.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#ifndef APP_POWER_SUPPLY_ROOT
#define APP_POWER_SUPPLY_ROOT "/sys/class/power_supply"
#endif

#ifndef APP_NETWORK_CLASS_ROOT
#define APP_NETWORK_CLASS_ROOT "/sys/class/net"
#endif

#ifndef APP_WIRELESS_STATUS_PATH
#define APP_WIRELESS_STATUS_PATH "/proc/net/wireless"
#endif

namespace platform {
namespace {

std::string trim(std::string value) {
    const auto not_space = [](unsigned char ch) { return std::isspace(ch) == 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

bool read_text_file(const std::filesystem::path& path, std::string& value) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    std::getline(file, value);
    value = trim(value);
    return true;
}

int32_t read_int_file(const std::filesystem::path& path, int32_t fallback = -1) {
    std::ifstream file(path);
    int32_t value = fallback;
    return file >> value ? value : fallback;
}

[[maybe_unused]] void read_battery(DeviceStatus& status) {
    const std::filesystem::path root(APP_POWER_SUPPLY_ROOT);
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return;
    }

    std::filesystem::directory_iterator it(root, ec);
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        std::string type;
        if (!read_text_file(entry.path() / "type", type) || type != "Battery") {
            continue;
        }
        std::string scope;
        if (read_text_file(entry.path() / "scope", scope) && scope == "Device") {
            continue;
        }

        const int32_t capacity = read_int_file(entry.path() / "capacity");
        if (capacity < 0) {
            continue;
        }
        status.battery_percent = capacity;
        status.battery_present = true;
        std::string battery_state;
        status.battery_charging = read_text_file(entry.path() / "status", battery_state) &&
                                  battery_state == "Charging";
        return;
    }
}

void read_wifi_strength(DeviceStatus& status, const std::string& interface_name) {
    std::ifstream file(APP_WIRELESS_STATUS_PATH);
    std::string line;
    while (std::getline(file, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        if (trim(line.substr(0, colon)) != interface_name) {
            continue;
        }
        std::istringstream values(line.substr(colon + 1));
        std::string state;
        double quality = -1.0;
        if (values >> state >> quality) {
            status.wifi_strength_percent = std::clamp(static_cast<int32_t>(quality * 100.0 / 70.0), 0, 100);
            return;
        }
    }
}

[[maybe_unused]] void read_network(DeviceStatus& status) {
    const std::filesystem::path root(APP_NETWORK_CLASS_ROOT);
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return;
    }

    std::string connected_wifi_interface;
    std::filesystem::directory_iterator it(root, ec);
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        if (name == "lo") {
            continue;
        }

        std::error_code local_ec;
        const bool wireless = std::filesystem::exists(entry.path() / "wireless", local_ec);
        const bool connected = read_int_file(entry.path() / "carrier", 0) == 1;
        if (wireless) {
            status.wifi_present = true;
            status.wifi_connected |= connected;
            if (connected && connected_wifi_interface.empty()) {
                connected_wifi_interface = name;
            }
        }
        else if (read_int_file(entry.path() / "type") == 1) {
            std::error_code dev_ec;
            const bool has_device = std::filesystem::exists(entry.path() / "device", dev_ec);
            if (!has_device || name == "usb0" || name == "usb1" || name == "br-jack" ||
                name.rfind("docker", 0) == 0 || name.rfind("veth", 0) == 0) {
                continue;
            }
            status.ethernet_present = true;
            status.ethernet_connected |= connected;
        }
    }
    if (!connected_wifi_interface.empty()) {
        read_wifi_strength(status, connected_wifi_interface);
    }
}

} // namespace

DeviceStatus read_device_status() {
#if USE_DESKTOP
    return DeviceStatus{
        true,
        true,
        100,
        true,
        true,
        true,
        true,
        100,
    };
#else
    DeviceStatus status;
    read_network(status);
    read_battery(status);
    return status;
#endif
}

NetRoute net_route(const DeviceStatus& status, bool pc_sharing) {
    if (pc_sharing) return NetRoute::PcNet;
    if (status.ethernet_connected) return NetRoute::Lan;
    if (status.wifi_connected) return NetRoute::WiFi;
    return NetRoute::Offline;
}

const char* net_route_label(NetRoute route) {
    switch (route) {
    case NetRoute::PcNet: return "PC NET";
    case NetRoute::Lan: return "LAN";
    case NetRoute::WiFi: return "WI-FI";
    case NetRoute::Offline: break;
    }
    return "OFFLINE";
}

} // namespace platform
