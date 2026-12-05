/* Faro — PID 1 init and service supervisor.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_REAP_H
#define FARO_REAP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

typedef void (*faro_child_cb)(pid_t pid, int status, void *user);

/* Reaps every terminated child, including orphans reparented to PID 1. The
 * callback runs for each child; unmatched pids are reported as orphans by the
 * caller. Never blocks. */
void faro_reap_children(faro_child_cb cb, void *user);

#ifdef __cplusplus
}
#endif

#endif /* FARO_REAP_H */
