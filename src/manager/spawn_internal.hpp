// Faro — shared spawn lifecycle constants and helpers.
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

#include "manager/manager.hpp"
#include "manager/manager_internal.hpp"

namespace faro {

constexpr uint64_t k_ns_per_sec = 1000000000ull;
constexpr uint64_t k_cgroup_poll_ns = 50000000ull;       // 50 ms
constexpr uint64_t k_cgroup_kill_grace_ns = 500000000ull; // 500 ms after SIGKILL

inline bool cgroup_stop_wait(const Unit &u)
{
    return u.file.spec.kill_mode == KillMode::ControlGroup &&
           !u.file.spec.cgroup_path.empty();
}

}  // namespace faro
