/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "app.h"
#include "platform/jack_link.h"
#include "platform/priv_helper.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--proxy-connect") == 0) {
        std::string phost;
        int pport = 0;
        if (!platform::jack::parse_proxy_host_port(argv[2], phost, pport)) return 2;
        return platform::jack::proxy_connect_stdio(phost, pport, argv[3], std::atoi(argv[4]));
    }
    if (argc == 2 && std::strcmp(argv[1], "--helper-serve") == 0) {
        return platform::helper::serve_fd(STDIN_FILENO);
    }
    if (argc == 4 && std::strcmp(argv[1], "--helper") == 0) {
        std::string out;
        int rc = 1;
        const std::string req = std::string(argv[2]) + " " + argv[3];
        if (!platform::helper::call_helper(platform::helper::kDefaultSocketPath, req, out, rc)) {
            std::fprintf(stderr, "pet-os helper socket unavailable (%s)\n", platform::helper::kDefaultSocketPath);
            return 1;
        }
        if (!out.empty()) std::fwrite(out.data(), 1, out.size(), stdout);
        return rc;
    }
    app::Application application;
    return application.run();
}
