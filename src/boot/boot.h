// Faro — early boot stages S0–S8 (S9 is handled by the manager).
// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Runs stages S0..S8 as PID 1. Prechecks make already-satisfied stages
// no-ops (containers usually satisfy everything). Returns 0 when every stage
// reached COMPLETE, 1 on FATAL (err/errlen carry "stage: reason").
int faro_boot_run(bool in_container, char *err, size_t errlen);

// True when this process is PID 1 and /proc/1/comm names faro.
bool faro_boot_is_pid1(bool *verified);

#ifdef __cplusplus
}
#endif
