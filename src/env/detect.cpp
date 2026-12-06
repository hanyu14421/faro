// Faro — host/container environment detection.
// SPDX-License-Identifier: MIT
#include "env/detect.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace faro {
namespace {

bool read_first_line(const std::string &path, std::string &out)
{
    std::ifstream in(path);

    if (!in) {
        return false;
    }
    std::getline(in, out);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return true;
}

bool path_exists(const std::string &path)
{
    std::ifstream in(path);

    return static_cast<bool>(in);
}

std::string trim_copy(const std::string &s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    size_t e = s.find_last_not_of(" \t\r\n");

    if (b == std::string::npos) {
        return "";
    }
    return s.substr(b, e - b + 1);
}

EnvProbe probe_container(EnvProbe p)
{
    /* WSL first, like systemd: the Microsoft-patched kernel is authoritative
     * even when the distribution also ships a $container or /run/systemd/
     * container hint. See Microsoft/WSL#423 — the osrelease string is the
     * officially supported detection method. */
    std::string osrelease;

    if (read_first_line("/proc/sys/kernel/osrelease", osrelease) && looks_like_wsl(osrelease)) {
        p.in_container = true;
        p.container_kind = "wsl";
        p.container_evidence = "/proc/sys/kernel/osrelease";
        return p;
    }

    const char *env_container = std::getenv("container");

    if (env_container != nullptr && env_container[0] != '\0') {
        p.in_container = true;
        p.container_kind = env_container;
        p.container_evidence = "$container";
        return p;
    }

    std::string text;

    if (read_first_line("/run/systemd/container", text) && !text.empty()) {
        p.in_container = true;
        p.container_kind = text;
        p.container_evidence = "/run/systemd/container";
        return p;
    }
    if (path_exists("/run/.containerenv")) {
        p.in_container = true;
        p.container_kind = "podman";
        p.container_evidence = "/run/.containerenv";
        return p;
    }
    if (path_exists("/.dockerenv")) {
        p.in_container = true;
        p.container_kind = "docker";
        p.container_evidence = "/.dockerenv";
        return p;
    }

    /* /proc/1/cgroup: any non-root hierarchy means we are namespaced. */
    std::ifstream cg("/proc/1/cgroup");
    if (cg) {
        std::string line;

        while (std::getline(cg, line)) {
            size_t last = line.find_last_of(':');

            if (last != std::string::npos) {
                std::string path = trim_copy(line.substr(last + 1));

                if (!path.empty() && path != "/") {
                    p.in_container = true;
                    p.container_kind = "container"; /* identity unknown, being contained is enough */
                    p.container_evidence = "/proc/1/cgroup";
                    return p;
                }
            }
        }
    }
    return p;
}

int probe_cgroup_version(std::string &evidence)
{
    if (path_exists("/sys/fs/cgroup/cgroup.controllers")) {
        evidence = "/sys/fs/cgroup/cgroup.controllers";
        return 2;
    }
    if (path_exists("/sys/fs/cgroup/memory") || path_exists("/sys/fs/cgroup/cgroup.procs")) {
        evidence = "/sys/fs/cgroup";
        return 1;
    }
    return 0;
}

}  // namespace

bool looks_like_wsl(const std::string &osrelease)
{
#if defined(__cpp_lib_string_contains) && __cpp_lib_string_contains >= 202110L
    return osrelease.contains("Microsoft") || osrelease.contains("WSL");
#else
    return osrelease.find("Microsoft") != std::string::npos ||
           osrelease.find("WSL") != std::string::npos;
#endif
}

EnvProbe probe_environment()
{
    EnvProbe p;

    if (getpid() == 1) {
        std::string comm;

        if (read_first_line("/proc/1/comm", comm) && comm == "faro") {
            p.is_pid1 = true;
            p.pid1_evidence = "/proc/1/comm=faro";
        } else {
            p.pid1_evidence = "getpid()==1, /proc/1/comm mismatch";
        }
    } else {
        p.pid1_evidence = "pid " + std::to_string(getpid()) + " != 1";
    }

    p = probe_container(p);
    p.cgroup_version = probe_cgroup_version(p.cgroup_evidence);
    return p;
}

}  // namespace faro
