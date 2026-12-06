// Faro — PID 1 verification probe.
// SPDX-License-Identifier: MIT
#include "boot/boot.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

bool faro_boot_is_pid1(bool *verified)
{
    if (verified != NULL) {
        *verified = false;
    }
    if (getpid() != 1) {
        return false;
    }
    char comm[64] = {0};
    FILE *f = fopen("/proc/1/comm", "re");

    if (f == NULL) {
        return true;
    }
    if (fgets(comm, sizeof(comm), f) != NULL) {
        size_t n = strlen(comm);

        if (n > 0 && comm[n - 1] == '\n') {
            comm[n - 1] = '\0';
        }
        if (verified != NULL) {
            *verified = strcmp(comm, "faro") == 0;
        }
    }
    fclose(f);
    return true;
}
