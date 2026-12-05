// Faro — host/container environment detection (systemd-inspired ordering).
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace faro {

struct EnvProbe {
    bool is_pid1 = false;
    std::string pid1_evidence;
    bool in_container = false;
    std::string container_kind;      // "wsl", "docker", "podman", "container" (unidentified), ...
    std::string container_evidence;  // which probe matched
    int cgroup_version = 0;          // 1, 2 or 0 when unknown
    std::string cgroup_evidence;
};

/* True when the kernel release string names a Microsoft/WSL kernel. Kept
 * pure so it can be tested without a WSL host. */
bool looks_like_wsl(const std::string &osrelease);

EnvProbe probe_environment();

}  // namespace faro
