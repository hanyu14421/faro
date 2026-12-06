/* Faro — stable process identity for supervised main processes.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_PIDREF_H
#define FARO_PIDREF_H

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A pid alone is not an identity: the kernel may recycle it immediately.
 * The pidfd pins the process, and the /proc starttime is a fallback for
 * kernels without pidfd support. */
struct faro_pidref {
    pid_t pid;
    uint64_t start_ticks;
    int fd;
};

/* Capture the process identity.  Returns 0 on success, -errno on failure.
 * On kernels without pidfd_open(2), fd is -1 and starttime is used as the
 * fallback identity. */
int faro_pidref_open(struct faro_pidref *ref, pid_t pid);

/* Returns 0 if the captured process is still the one at ref->pid, -ESTALE
 * if the pid now belongs to a different process, and -ESRCH if it is gone. */
int faro_pidref_current(const struct faro_pidref *ref);

/* Atomically signal the pinned process.  Returns 0, -errno, or -ENOSYS when
 * no pidfd is available (callers must then use a fingerprinted fallback). */
int faro_pidref_signal(const struct faro_pidref *ref, int signo);

/* Close the pidfd and clear the descriptor. */
void faro_pidref_close(struct faro_pidref *ref);

/* Read /proc/<pid>/stat field 22 (starttime), in clock ticks since boot. */
int faro_read_pid_start_ticks(pid_t pid, uint64_t *out);

#ifdef __cplusplus
}
#endif

#endif
