// Faro test suite — pidfd-backed main-process identity.
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/pidref.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

static pid_t spawn_sleeper(void)
{
    pid_t pid = fork();

    if (pid == 0) {
        for (;;) {
            pause();
        }
        _exit(0);
    }
    return pid;
}

static void reap(pid_t pid)
{
    int status = 0;

    (void)waitpid(pid, &status, 0);
}

/* A live process must be pinned by pidfd, signalled atomically, and rejected
 * once it has been reaped. */
static int test_live_and_exited(void)
{
    pid_t pid = spawn_sleeper();

    CHECK(pid > 0);
    struct faro_pidref ref;
    CHECK(faro_pidref_open(&ref, pid) == 0);
    CHECK(ref.pid == pid);
    CHECK(ref.start_ticks > 0);
    for (int i = 0; i < 200; i++) {
        CHECK(faro_pidref_current(&ref) == 0);
    }
    if (ref.fd >= 0) {
        CHECK(faro_pidref_signal(&ref, SIGTERM) == 0);
    } else {
        CHECK(faro_pidref_signal(&ref, SIGTERM) == -ENOSYS);
        CHECK(kill(pid, SIGTERM) == 0);
    }
    reap(pid);
    /* The pidfd may still be open, but it can never deliver a signal to a
     * recycled pid. */
    CHECK(faro_pidref_current(&ref) != 0);
    CHECK(faro_pidref_signal(&ref, SIGKILL) != 0);
    faro_pidref_close(&ref);
    CHECK(ref.fd == -1);
    return 0;
}

/* Kernels without pidfd fall back to starttime.  The signal API must say so
 * instead of silently killing by number. */
static int test_starttime_fallback(void)
{
    pid_t pid = spawn_sleeper();

    CHECK(pid > 0);
    uint64_t ticks = 0;
    CHECK(faro_read_pid_start_ticks(pid, &ticks) == 0);
    struct faro_pidref ref = {pid, ticks, -1};

    CHECK(faro_pidref_current(&ref) == 0);
    CHECK(faro_pidref_signal(&ref, SIGTERM) == -ENOSYS);
    CHECK(kill(pid, SIGTERM) == 0);
    reap(pid);
    CHECK(faro_pidref_current(&ref) != 0);
    return 0;
}

/* A zombie still has a /proc entry; pidfd readiness must mark it dead so an
 * adopted process that nobody reaps is not signalled forever. */
static int test_zombie_is_not_alive(void)
{
    pid_t pid = fork();

    CHECK(pid > 0);
    if (pid == 0) {
        _exit(0);
    }
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0);
    CHECK(info.si_pid == pid);

    struct faro_pidref ref;
    CHECK(faro_pidref_open(&ref, pid) != 0);
    reap(pid);
    return 0;
}

/* Missing /proc entries and invalid pids must fail closed. */
static int test_unreadable(void)
{
    struct faro_pidref ref = {999999999, 0, -1};

    CHECK(faro_pidref_current(&ref) != 0);
    struct faro_pidref opened;

    CHECK(faro_pidref_open(&opened, 999999999) != 0);
    CHECK(faro_pidref_open(&opened, 0) != 0);
    uint64_t ticks = 123;

    CHECK(faro_read_pid_start_ticks(999999999, &ticks) != 0);
    return 0;
}

int main(void)
{
    if (test_live_and_exited() != 0 || test_starttime_fallback() != 0 ||
        test_zombie_is_not_alive() != 0 || test_unreadable() != 0) {
        return 1;
    }
    return 0;
}
