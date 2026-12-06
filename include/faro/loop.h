/* Faro — PID 1 init and service supervisor.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_LOOP_H
#define FARO_LOOP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include "faro/attrs.h"

#define FARO_MAX_FDS    128
#define FARO_MAX_TIMERS 64
#define FARO_DEFER_MAX  128

/* Bit values used for fd interest/revent masks. */
#define FARO_EV_READ  0x1u
#define FARO_EV_WRITE 0x2u
#define FARO_EV_ERROR 0x4u
#define FARO_EV_HUP   0x8u

typedef void (*faro_fd_cb)(int fd, unsigned revents, void *user);
typedef void (*faro_timer_cb)(void *user);
typedef void (*faro_work_cb)(void *user);
typedef void (*faro_signal_cb)(int signo, void *user);

struct faro_fd_slot {
    int fd;
    unsigned events;
    faro_fd_cb cb;
    void *user;
    int used;
    uint32_t generation; /* distinguishes stale epoll events after slot reuse */
};

struct faro_timer_slot {
    uint64_t deadline_ns;
    faro_timer_cb cb;
    void *user;
    int used;
};

struct faro_work_slot {
    faro_work_cb cb;
    void *user;
};

/* Single-threaded event loop. All callbacks run on the loop thread and must
 * never block: no blocking read, no waitpid, no sleep. */
struct faro_loop {
    int epfd;
    int sigfd;
    int stop;
    struct faro_fd_slot fds[FARO_MAX_FDS];
    struct faro_timer_slot timers[FARO_MAX_TIMERS];
    struct faro_work_slot work[FARO_DEFER_MAX];
    int work_head;
    int work_tail;
    int work_count;
    faro_signal_cb sig_cb;
    void *sig_user;
};

/* Blocks SIGCHLD/TERM/INT/HUP/USR1/USR2/QUIT for the calling process and its
 * future children unless the child resets the mask (faro_spawn does). */
int faro_loop_init(struct faro_loop *l, faro_signal_cb cb, void *user);
void faro_loop_fini(struct faro_loop *l);

FARO_NODISCARD int faro_loop_add_fd(struct faro_loop *l, int fd, unsigned events,
                                   faro_fd_cb cb, void *user);
int faro_loop_del_fd(struct faro_loop *l, int fd);

/* One-shot timer. Returns a slot token, or -1 when the table is full. */
FARO_NODISCARD int faro_loop_add_timer(struct faro_loop *l, uint64_t deadline_ns,
                                      faro_timer_cb cb, void *user);
/* Cancels a timer and returns the user pointer it held (NULL when absent),
 * so the owner can release its tag. A fired one-shot slot is already absent,
 * so cancelling it afterwards also returns NULL. */
void *faro_loop_cancel_timer(struct faro_loop *l, int slot);

FARO_NODISCARD int faro_loop_defer(struct faro_loop *l, faro_work_cb cb, void *user);

/* Runs one iteration: wait (bounded), dispatch fd events, fire due timers in
 * deadline order, then run a bounded batch of deferred work.
 * Returns the number of events handled, or a negative errno. */
int faro_loop_run_once(struct faro_loop *l, int max_events);

uint64_t faro_now_ns(void);

#ifdef __cplusplus
}
#endif

#endif /* FARO_LOOP_H */
