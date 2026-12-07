// Faro — faro-ctl client.
// SPDX-License-Identifier: MIT
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ipc/json.hpp"

namespace {

std::string g_socket = "/run/faro/control.sock";

int connect_socket()
{
    struct sockaddr_un addr;
    int fd;

    if (g_socket.size() + 1 >= sizeof(addr.sun_path)) {
        std::fprintf(stderr, "faro-ctl: socket path too long\n");
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        std::perror("faro-ctl: socket");
        return -1;
    }
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, g_socket.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        std::fprintf(stderr, "faro-ctl: cannot connect to %s: %s\n", g_socket.c_str(),
                     std::strerror(errno));
        (void)close(fd);
        return -1;
    }
    return fd;
}

bool query(const std::string &request, faro::Fields &out)
{
    int fd = connect_socket();
    std::string buf;

    if (fd < 0) {
        return false;
    }
    {
        std::string line = request + "\n";

        if (write(fd, line.data(), line.size()) != static_cast<ssize_t>(line.size())) {
            std::fprintf(stderr, "faro-ctl: write failed\n");
            (void)close(fd);
            return false;
        }
    }
    for (;;) {
        char chunk[512];
        ssize_t n = read(fd, chunk, sizeof(chunk));

        if (n <= 0) {
            break;
        }
        buf.append(chunk, static_cast<size_t>(n));
        if (buf.find('\n') != std::string::npos) {
            break;
        }
        if (buf.size() > 65536) {
            break;
        }
    }
    (void)close(fd);
    size_t nl = buf.find('\n');
    if (nl != std::string::npos) {
        buf.resize(nl);
    }
    if (!faro::parse_object(buf, out)) {
        std::fprintf(stderr, "faro-ctl: malformed reply\n");
        return false;
    }
    return true;
}

std::string build_request(const std::string &cmd, const std::string &unit, bool force,
                          bool pin, bool templates)
{
    std::string body = "{\"req\":\"1\",\"cmd\":" + faro::quote(cmd);

    if (!unit.empty()) {
        body += ",\"name\":" + faro::quote(unit);
    }
    if (force) {
        body += ",\"force\":\"true\"";
    }
    if (pin) {
        body += ",\"pin\":\"true\"";
    }
    if (templates) {
        body += ",\"templates\":\"true\"";
    }
    body += "}";
    return body;
}

int report(faro::Fields &f, int ok_exit)
{
    if (f.count("ok") != 0 && f.at("ok") == "true") {
        return ok_exit;
    }
    std::fprintf(stderr, "%s: %s\n",
                 (f.count("code") != 0 ? f.at("code") : "FARO.E.IPC.OPERATION").c_str(),
                 (f.count("message") != 0 ? f.at("message") : "unknown error").c_str());
    return 1;
}

std::vector<std::string> array_items(const std::string &text)
{
    std::vector<std::string> out;
    std::string cur;
    bool in_str = false;
    bool escape = false;

    for (char c : text) {
        if (escape) {
            cur.push_back(c);
            escape = false;
            continue;
        }
        if (in_str) {
            if (c == '\\') {
                escape = true;
            } else if (c == '"') {
                out.push_back(cur);
                cur.clear();
                in_str = false;
            } else {
                cur.push_back(c);
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
            cur.clear();
        }
    }
    return out;
}

std::string get(const faro::Fields &f, const char *key)
{
    return (f.count(key) != 0) ? f.at(key) : std::string();
}

}  // namespace

int main(int argc, char **argv)
{
    std::string cmd;
    std::string unit;
    std::string extra_key;
    std::string extra_value;
    bool force = false;
    bool pin = false;
    bool templates = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--socket" && i + 1 < argc) {
            g_socket = argv[++i];
        } else if (arg == "--force") {
            force = true;
        } else if (arg == "--pin") {
            pin = true;
        } else if (arg == "--templates") {
            templates = true;
        } else if (arg == "--help" || arg == "-h") {
            std::printf(
                "usage: faro-ctl [--socket PATH] [--force] [--pin] COMMAND [UNIT] [VALUE]\n"
                "commands: start stop restart release pin unpin wake status is-started\n"
                "          reload [UNIT] (re-read unit definitions; no UNIT reloads all)\n"
                "          exec-reload UNIT (run ExecReload without changing state)\n"
                "          query-load-mech UNIT  listenenv  (stream environment changes)\n"
                "          --force  stop/restart even when hard dependents must stop too\n"
                "          --pin    start/stop and pin the requested state\n"
                "          pin UNIT started|stopped\n"
                "          is-failed list [--templates] catlog signal setenv unsetenv getallenv\n"
                "          trigger untrigger settrigger UNIT on|off unsettrigger\n"
                "          shutdown version\n"
                "          catlog UNIT [LINES]  (without LINES: print the log path)\n"
                "          trigger untrigger\n"
                "          shutdown poweroff halt reboot\n"
                "          subscribe  (streams unit/manager events until EOF)\n");
            return 0;
        } else if (cmd.empty()) {
            cmd = arg;
        } else if (unit.empty()) {
            unit = arg;
        } else if (extra_key.empty()) {
            extra_key = arg;
        } else {
            extra_value = arg;
        }
    }
    if (cmd.empty()) {
        std::fprintf(stderr, "faro-ctl: missing command (try --help)\n");
        return 2;
    }

    std::string request = build_request(cmd, unit, force, pin, templates);

    if (cmd == "poweroff" || cmd == "halt" || cmd == "reboot") {
        request = "{\"req\":\"1\",\"cmd\":\"shutdown\",\"action\":" +
                  faro::quote(cmd) + "}";
    }
    if (cmd == "settrigger") {
        std::string value = extra_key.empty() ? "true" : extra_key;
        request = "{\"req\":\"1\",\"cmd\":\"settrigger\",\"name\":" +
                  faro::quote(unit) + ",\"value\":" + faro::quote(value) + "}";
    }
    else if (cmd == "pin") {
        if (extra_key.empty()) {
            std::fprintf(stderr, "faro-ctl: pin needs started or stopped\n");
            return 2;
        }
        std::string inner = "{\"req\":\"1\",\"cmd\":\"pin\",\"name\":" +
                            faro::quote(unit) + ",\"state\":" +
                            faro::quote(extra_key) + "}";
        request = inner;
    } else if (cmd == "catlog" && !extra_key.empty()) {
        request = "{\"req\":\"1\",\"cmd\":\"catlog\",\"name\":" + faro::quote(unit) +
                  ",\"lines\":" + faro::quote(extra_key) + "}";
    } else if (!extra_key.empty()) {
        std::string inner = request.substr(0, request.size() - 1);

        inner += ",\"" + extra_key + "\":" + faro::quote(extra_value) + "}";
        request = inner;
    }
    if ((cmd == "add-dep" || cmd == "rm-dep") && !extra_key.empty()) {
        request = "{\"req\":\"1\",\"cmd\":" + faro::quote(cmd) + ",\"name\":" +
                  faro::quote(unit) + ",\"kind\":" + faro::quote(extra_key) +
                  ",\"dep\":" + faro::quote(extra_value) + "}";
    }
    if (cmd == "setenv" && !extra_key.empty()) {
        std::string inner = "{\"req\":\"1\",\"cmd\":\"setenv\",\"name\":" +
                            faro::quote(extra_key) + ",\"value\":" +
                            faro::quote(extra_value) + "}";

        request = inner;
    }

    if (cmd == "subscribe" || cmd == "listenenv") {
        int fd = connect_socket();

        if (fd < 0) {
            return 1;
        }
        std::string line = request + "\n";

        if (write(fd, line.data(), line.size()) != static_cast<ssize_t>(line.size())) {
            (void)close(fd);
            return 1;
        }
        std::string buf;
        for (;;) {
            char chunk[4096];
            ssize_t n = read(fd, chunk, sizeof(chunk));

            if (n <= 0) {
                break;
            }
            buf.append(chunk, static_cast<size_t>(n));
            size_t nl;

            while ((nl = buf.find('\n')) != std::string::npos) {
                std::printf("%s\n", buf.substr(0, nl).c_str());
                std::fflush(stdout);
                buf.erase(0, nl + 1);
            }
        }
        (void)close(fd);
        return 0;
    }

    faro::Fields f;
    if (!query(request, f)) {
        return 1;
    }

    if (cmd == "getallenv") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            for (const std::string &item : array_items(get(f, "environment"))) {
                std::printf("%s\n", item.c_str());
            }
            return 0;
        }
    }
    if (cmd == "query-load-mech" || cmd == "load-mech") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            std::printf("Service:    %s\n", get(f, "service").c_str());
            std::printf("Path:       %s\n", get(f, "path").c_str());
            std::printf("Mechanism:  %s\n", get(f, "mechanism").c_str());
            std::printf("Template:   %s\n",
                        get(f, "template") == "true" ? "yes" : "no");
            return 0;
        }
    }
    if (cmd == "listenenv") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            for (const std::string &item : array_items(get(f, "environment"))) {
                std::printf("%s\n", item.c_str());
            }
            return 0;
        }
    }
    if (cmd == "status") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            std::printf("Name:        %s\n", get(f, "unit").c_str());
            std::printf("Description: %s\n", get(f, "description").c_str());
            std::printf("Type:        %s\n", get(f, "type").c_str());
            std::printf("Kind:        %s\n", get(f, "kind").c_str());
            std::printf("State:       %s\n", get(f, "state").c_str());
            std::printf("Target:      %s\n", get(f, "target").c_str());
            std::printf("Failed:      %s\n", get(f, "failed").c_str());
            std::printf("Last status: %s\n", get(f, "last_status").c_str());
            std::printf("Pinned:      %s\n", get(f, "pin").c_str());
            std::printf("PID:         %s\n", get(f, "pid").c_str());
            std::printf("Generation:  %s\n", get(f, "generation").c_str());
            std::printf("Restarts:    %s\n", get(f, "restart_count").c_str());
            if (!get(f, "status").empty()) {
                std::printf("Status:      %s\n", get(f, "status").c_str());
            }
            return 0;
        }
    }
    if (cmd == "list") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            for (const std::string &item : array_items(get(f, "units"))) {
                std::printf("%s\n", item.c_str());
            }
            if (templates) {
                for (const std::string &item : array_items(get(f, "templates"))) {
                    std::printf("%s\n", item.c_str());
                }
            }
            return 0;
        }
    }
    if (cmd == "is-enabled") {
        std::string v = get(f, "value");

        if (v.empty()) {
            return report(f, 1);
        }
        std::printf("%s\n", v.c_str());
        return (v == "no") ? 1 : 0;
    }
    if (cmd == "is-started" || cmd == "is-failed") {
        std::string v = get(f, "value");

        if (v.empty()) {
            return report(f, 1);
        }
        std::printf("%s\n", v == "true" ? "yes" : "no");
        return (v == "true") ? 0 : 1;
    }
    if (cmd == "catlog") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            if (f.count("lines") != 0) {
                std::fputs(get(f, "text").c_str(), stdout);
            } else {
                std::printf("%s\n", get(f, "log").c_str());
            }
            return 0;
        }
    }
    if (cmd == "environment") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            std::printf("pid1:      %s (%s)\n", get(f, "pid1").c_str(),
                        get(f, "pid1_evidence").c_str());
            std::printf("container: %s (%s)\n", get(f, "container").c_str(),
                        get(f, "container_evidence").c_str());
            std::printf("cgroup:    v%s (%s)\n", get(f, "cgroup").c_str(),
                        get(f, "cgroup_evidence").c_str());
            return 0;
        }
    }
    if (cmd == "version") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            std::printf("faro %s (proto %s)\n", get(f, "version").c_str(),
                        get(f, "proto").c_str());
            return 0;
        }
    }
    if (cmd == "hello" || cmd == "ping") {
        if (f.count("ok") != 0 && f.at("ok") == "true") {
            std::printf("proto %s\ncapabilities: %s\n", get(f, "proto").c_str(),
                        get(f, "capabilities").c_str());
            return 0;
        }
    }

    if (f.count("ok") != 0 && f.at("ok") == "true") {
        std::printf("%s: ok\n", cmd.c_str());
        return 0;
    }
    return report(f, 1);
}
