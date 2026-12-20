/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "app.h"
#include "platform/jack_link.h"

#include <cstdlib>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--proxy-connect") == 0) {
        std::string phost;
        int pport = 0;
        if (!platform::jack::parse_proxy_host_port(argv[2], phost, pport)) return 2;
        return platform::jack::proxy_connect_stdio(phost, pport, argv[3], std::atoi(argv[4]));
    }
    app::Application application;
    return application.run();
}
