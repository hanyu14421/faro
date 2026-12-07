/* Faro — event loop.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>

#include "faro/loop.h"

static const int k_signals[] = {
    SIGCHLD, SIGTERM, SIGINT, SIGHUP, SIGUSR1, SIGUSR2, SIGQUIT,
#ifdef SIGPWR
    SIGPWR,
#endif
};

uint64_t faro_now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned to_epoll(unsigned events)
{
    unsigned out = 0;

    if ((events & FARO_EV_READ) != 0u) {
        out |= EPOLLIN;
    }
    if ((events & FARO_EV_WRITE) != 0u) {
        out |= EPOLLOUT;
    }
    return out;
}

static unsigned from_epoll(unsigned events)
{
    unsigned out = 0;

    if ((events & EPOLLIN) != 0u) {
        out |= FARO_EV_READ;
    }
    if ((events & EPOLLOUT) != 0u) {
        out |= FARO_EV_WRITE;
    }
    if ((events & EPOLLERR) != 0u) {
        out |= FARO_EV_ERROR;
    }
    if ((events & EPOLLHUP) != 0u) {
        out |= FARO_EV_HUP;
    }
    return out;
}

static void signal_ready(int fd, unsigned revents, void *user)
{
    struct faro_loop *l = user;

    (void)revents;
    for (;;) {
        struct signalfd_siginfo si;
        ssize_t n = read(fd, &si, sizeof(si));

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (n != (ssize_t)sizeof(si)) {
            return;
        }
        if (l->sig_cb != NULL) {
            l->sig_cb((int)si.ssi_signo, l->sig_user);
        }
    }
}

int faro_loop_add_fd(struct faro_loop *l, int fd, unsigned events,
                     faro_fd_cb cb, void *user)
{
    struct epoll_event ev;
    int slot = -1;

    if (l == NULL || fd < 0 || cb == NULL) {
        return -EINVAL;
    }
    for (int i = 0; i < FARO_MAX_FDS; i++) {
        if (l->fds[i].used == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return -ENOSPC;
    }

    memset(&ev, 0, sizeof(ev));
    ev.events = to_epoll(events) | EPOLLRDHUP;
    l->fds[slot].generation++;
    if (l->fds[slot].generation == 0u) {
        l->fds[slot].generation = 1u;
    }
    ev.data.u64 = ((uint64_t)l->fds[slot].generation << 32) | (uint32_t)slot;
    if (epoll_ctl(l->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
        return -errno;
    }

    l->fds[slot].fd = fd;
    l->fds[slot].events = events;
    l->fds[slot].cb = cb;
    l->fds[slot].user = user;
    l->fds[slot].used = 1;
    return slot;
}

int faro_loop_del_fd(struct faro_loop *l, int fd)
{
    if (l == NULL || fd < 0) {
        return -EINVAL;
    }
    for (int i = 0; i < FARO_MAX_FDS; i++) {
        if (l->fds[i].used != 0 && l->fds[i].fd == fd) {
            (void)epoll_ctl(l->epfd, EPOLL_CTL_DEL, fd, NULL);
            {
                uint32_t generation = l->fds[i].generation;

                memset(&l->fds[i], 0, sizeof(l->fds[i]));
                l->fds[i].generation = generation;
            }
            return 0;
        }
    }
    return -ENOENT;
}

int faro_loop_add_timer(struct faro_loop *l, uint64_t deadline_ns,
                        faro_timer_cb cb, void *user)
{
    if (l == NULL || cb == NULL) {
        return -EINVAL;
    }
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        if (l->timers[i].used == 0) {
            l->timers[i].deadline_ns = deadline_ns;
            l->timers[i].cb = cb;
            l->timers[i].user = user;
            l->timers[i].used = 1;
            return i;
        }
    }
    return -1;
}

void *faro_loop_cancel_timer(struct faro_loop *l, int slot)
{
    void *user;

    if (l == NULL || slot < 0 || slot >= FARO_MAX_TIMERS) {
        return NULL;
    }
    if (l->timers[slot].used == 0) {
        return NULL;
    }
    user = l->timers[slot].user;
    memset(&l->timers[slot], 0, sizeof(l->timers[slot]));
    return user;
}

int faro_loop_defer(struct faro_loop *l, faro_work_cb cb, void *user)
{
    int next;

    if (l == NULL || cb == NULL) {
        return -EINVAL;
    }
    if (l->work_count >= FARO_DEFER_MAX) {
        return -ENOSPC;
    }
    next = (l->work_tail + 1) % FARO_DEFER_MAX;
    l->work[l->work_tail].cb = cb;
    l->work[l->work_tail].user = user;
    l->work_tail = next;
    l->work_count++;
    return 0;
}

int faro_loop_init(struct faro_loop *l, faro_signal_cb cb, void *user)
{
    sigset_t mask;
    sigset_t old;
    int saved;

    memset(l, 0, sizeof(*l));
    l->epfd = -1;
    l->sigfd = -1;

    sigemptyset(&mask);
    for (size_t i = 0; i < sizeof(k_signals) / sizeof(k_signals[0]); i++) {
        sigaddset(&mask, k_signals[i]);
    }
    if (sigprocmask(SIG_BLOCK, &mask, &old) != 0) {
        return -errno;
    }

    l->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (l->epfd < 0) {
        saved = errno;
        (void)sigprocmask(SIG_SETMASK, &old, NULL);
        return -saved;
    }
    l->sigfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (l->sigfd < 0) {
        saved = errno;
        (void)close(l->epfd);
        l->epfd = -1;
        (void)sigprocmask(SIG_SETMASK, &old, NULL);
        return -saved;
    }

    l->sig_cb = cb;
    l->sig_user = user;

    {
        int rc = faro_loop_add_fd(l, l->sigfd, FARO_EV_READ, signal_ready, l);

        if (rc < 0) {
            saved = -rc;
            (void)close(l->sigfd);
            (void)close(l->epfd);
            l->sigfd = -1;
            l->epfd = -1;
            (void)sigprocmask(SIG_SETMASK, &old, NULL);
            return (saved != 0) ? -saved : -EIO;
        }
    }
    return 0;
}

void faro_loop_fini(struct faro_loop *l)
{
    if (l == NULL) {
        return;
    }
    if (l->sigfd >= 0) {
        (void)close(l->sigfd);
        l->sigfd = -1;
    }
    if (l->epfd >= 0) {
        (void)close(l->epfd);
        l->epfd = -1;
    }
}

static int next_timeout_ms(const struct faro_loop *l, uint64_t now)
{
    uint64_t nearest = UINT64_MAX;
    uint64_t delta;
    uint64_t ms;

    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        if (l->timers[i].used == 0) {
            continue;
        }
        if (l->timers[i].deadline_ns <= now) {
            return 0;
        }
        if (l->timers[i].deadline_ns < nearest) {
            nearest = l->timers[i].deadline_ns;
        }
    }
    if (nearest == UINT64_MAX) {
        return -1;
    }
    delta = nearest - now;
    ms = (delta + 999999ull) / 1000000ull;
    if (ms > 3600000ull) {
        ms = 3600000ull;   /* wake at least hourly to re-evaluate */
    }
    return (int)ms;
}

static int fire_timers(struct faro_loop *l)
{
    int fired = 0;

    for (;;) {
        int best = -1;
        uint64_t best_deadline = UINT64_MAX;
        uint64_t now = faro_now_ns();

        for (int i = 0; i < FARO_MAX_TIMERS; i++) {
            if (l->timers[i].used == 0) {
                continue;
            }
            if (l->timers[i].deadline_ns <= now && l->timers[i].deadline_ns < best_deadline) {
                best = i;
                best_deadline = l->timers[i].deadline_ns;
            }
        }
        if (best < 0) {
            return fired;
        }

        {
            faro_timer_cb cb = l->timers[best].cb;
            void *user = l->timers[best].user;

            /* A one-shot timer is absent once fired. Clear the payload too,
             * so a later cancel cannot observe a stale user pointer even if
             * the slot is not yet reused. */
            memset(&l->timers[best], 0, sizeof(l->timers[best]));
            cb(user);
        }
        fired++;
        if (fired >= 64) {
            return fired;
        }
    }
}

static int run_deferred(struct faro_loop *l)
{
    int budget = 64;

    while (budget > 0 && l->work_count > 0) {
        struct faro_work_slot w = l->work[l->work_head];

        l->work_head = (l->work_head + 1) % FARO_DEFER_MAX;
        l->work_count--;
        w.cb(w.user);
        budget--;
    }
    return 0;
}

int faro_loop_run_once(struct faro_loop *l, int max_events)
{
    struct epoll_event evs[64];
    int want;
    int n;
    int timeout_ms;

    if (l == NULL) {
        return -EINVAL;
    }
    want = (max_events > 0 && max_events < 64) ? max_events : 64;
    timeout_ms = next_timeout_ms(l, faro_now_ns());
    if (l->work_count > 0 && timeout_ms == 0) {
        /* Deferred work can enqueue more deferred work indefinitely.  Yield
         * one millisecond between batches so a self-feeding callback cannot
         * saturate PID 1's CPU. */
        timeout_ms = 1;
    } else if (timeout_ms < 0 && l->work_count > 0) {
        timeout_ms = 1;
    }

    n = epoll_wait(l->epfd, evs, want, timeout_ms);
    if (n < 0) {
        if (errno == EINTR) {
            n = 0;
        } else {
            return -errno;
        }
    }

    for (int i = 0; i < n; i++) {
        unsigned idx = (unsigned)(evs[i].data.u64 & 0xffffffffu);
        uint32_t generation = (uint32_t)(evs[i].data.u64 >> 32);
        int fd;
        unsigned revents;
        faro_fd_cb cb;
        void *user;

        if (idx >= (unsigned)FARO_MAX_FDS || l->fds[idx].used == 0 ||
            l->fds[idx].generation != generation) {
            continue;
        }
        fd = l->fds[idx].fd;
        revents = from_epoll(evs[i].events);
        cb = l->fds[idx].cb;
        user = l->fds[idx].user;
        cb(fd, revents, user);
    }

    n += fire_timers(l);
    (void)run_deferred(l);
    return n;
}
