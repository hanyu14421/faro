// Faro — stable process identity for supervised main processes.
// SPDX-License-Identifier: MIT
#include "faro/pidref.h"

#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

int faro_read_pid_start_ticks(pid_t pid, uint64_t *out)
{
    char path[64];
    char buf[1024];

    if (pid <= 0 || out == NULL) {
        return -EINVAL;
    }
    if (snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid) < 0) {
        return -EINVAL;
    }
    FILE *f = fopen(path, "re");

    if (f == NULL) {
        return -errno;
    }
    bool ok = fgets(buf, sizeof(buf), f) != NULL;

    /* A read-only stream has no buffered data to flush; a close error here
     * must not invalidate bytes that were already read successfully. */
    (void)fclose(f);
    if (!ok) {
        return -EIO;
    }
    char *close_paren = strrchr(buf, ')');

    if (close_paren == NULL) {
        return -EIO;
    }
    char *p = close_paren + 1;
    int field = 3;

    while (field <= 22) {
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0' || *p == '\n') {
            return -EIO;
        }
        char *end = p;

        while (*end != '\0' && *end != ' ' && *end != '\n') {
            end++;
        }
        if (field == 22) {
            errno = 0;
            char *num_end = NULL;
            unsigned long long value = strtoull(p, &num_end, 10);

            if (errno != 0 || num_end == p || num_end != end) {
                return -EIO;
            }
            *out = (uint64_t)value;
            return 0;
        }
        p = end;
        field++;
    }
    return -EIO;
}

int faro_pidref_open(struct faro_pidref *ref, pid_t pid)
{
    uint64_t ticks = 0;
    long fd;

    if (ref == NULL || pid <= 0) {
        return -EINVAL;
    }
    ref->pid = pid;
    ref->start_ticks = 0;
    ref->fd = -1;

    fd = syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0) {
        ref->fd = (int)fd;
    } else if (errno != ENOSYS) {
        return -errno;
    }
    int rc = faro_read_pid_start_ticks(pid, &ticks);

    if (rc != 0) {
        faro_pidref_close(ref);
        return rc;
    }
    ref->start_ticks = ticks;
    /* The pid may have exited between pidfd_open and the /proc read. */
    rc = faro_pidref_current(ref);
    if (rc != 0) {
        faro_pidref_close(ref);
        return rc;
    }
    return 0;
}

int faro_pidref_current(const struct faro_pidref *ref)
{
    uint64_t ticks = 0;

    if (ref == NULL || ref->pid <= 0) {
        return -EINVAL;
    }
    if (ref->fd >= 0) {
        /* A pidfd becomes readable when the process exits, including when it
         * is a zombie whose /proc entry still exists.  signal 0 alone would
         * keep reporting an unreaped adopted process as alive. */
        struct pollfd pfd = {ref->fd, POLLIN, 0};
        int pr = poll(&pfd, 1, 0);

        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            return -ESRCH;
        }
        if (pr < 0 && errno != EINTR) {
            return -errno;
        }
        if (syscall(SYS_pidfd_send_signal, ref->fd, 0, NULL, 0) < 0) {
            return errno == ESRCH ? -ESRCH : -errno;
        }
    }
    int rc = faro_read_pid_start_ticks(ref->pid, &ticks);

    if (rc != 0) {
        return rc;
    }
    if (ref->start_ticks != 0 && ticks != ref->start_ticks) {
        return -ESTALE;
    }
    return 0;
}

int faro_pidref_signal(const struct faro_pidref *ref, int signo)
{
    if (ref == NULL || ref->pid <= 0 || signo <= 0) {
        return -EINVAL;
    }
    if (ref->fd < 0) {
        return -ENOSYS;
    }
    if (syscall(SYS_pidfd_send_signal, ref->fd, signo, NULL, 0) < 0) {
        return -errno;
    }
    return 0;
}

void faro_pidref_close(struct faro_pidref *ref)
{
    if (ref == NULL) {
        return;
    }
    if (ref->fd >= 0) {
        (void)close(ref->fd);
        ref->fd = -1;
    }
}
