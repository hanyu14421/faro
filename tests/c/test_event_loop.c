/* Faro test suite — event loop and child reaping tests.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "faro/loop.h"
#include "faro/reap.h"

#if defined(__GNUC__) && !defined(__clang__)
/* CHECK() returns early on failure, so -fanalyzer sees every not-yet-closed
 * descriptor on those failure paths as leaked.  The test exits immediately. */
#pragma GCC diagnostic ignored "-Wanalyzer-file-leak"
#if __GNUC__ >= 13
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
#endif

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

struct fd_result {
    int calls;
    unsigned events;
    char byte;
};

static void read_ready(int fd, unsigned events, void *user)
{
    struct fd_result *result = user;

    result->calls++;
    result->events = events;
    ssize_t nread = read(fd, &result->byte, 1);

    (void)nread;
}

struct timer_result {
    int calls;
    int order[4];
};

struct timer_arg {
    struct timer_result *result;
    int value;
};

static void record_timer(void *user)
{
    struct timer_arg *arg = user;
    struct timer_result *result = arg->result;

    result->order[result->calls++] = arg->value;
}

struct work_result {
    int calls;
    int values[FARO_DEFER_MAX];
};

struct work_arg {
    struct work_result *result;
    int value;
};

static void record_work(void *user)
{
    struct work_arg *arg = user;
    struct work_result *result = arg->result;

    result->values[result->calls++] = arg->value;
}

struct child_result {
    pid_t pid;
    int status;
    int calls;
};

static void record_child(pid_t pid, int status, void *user)
{
    struct child_result *result = user;

    result->pid = pid;
    result->status = status;
    result->calls++;
}

static void sleep_one_ms(void)
{
    struct timespec ts = {0, 1000000L};

    (void)nanosleep(&ts, NULL);
}

static int test_fd_dispatch(void)
{
    struct faro_loop loop;
    struct fd_result result = {0, 0, '\0'};
    int pipefd[2];

    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    CHECK(faro_loop_add_fd(&loop, -1, FARO_EV_READ, read_ready, &result) == -EINVAL);
    CHECK(faro_loop_del_fd(&loop, -1) == -EINVAL);
    CHECK(faro_loop_del_fd(&loop, 999) == -ENOENT);
    CHECK(pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) == 0);

    CHECK(faro_loop_add_fd(&loop, pipefd[0], FARO_EV_READ, read_ready, &result) >= 0);
    CHECK(write(pipefd[1], "x", 1) == 1);
    CHECK(faro_loop_run_once(&loop, 8) >= 1);
    CHECK(result.calls == 1);
    CHECK((result.events & FARO_EV_READ) != 0u);
    CHECK(result.byte == 'x');

    CHECK(faro_loop_del_fd(&loop, pipefd[0]) == 0);
    CHECK(faro_loop_del_fd(&loop, pipefd[0]) == -ENOENT);
    (void)close(pipefd[0]);
    (void)close(pipefd[1]);
    faro_loop_fini(&loop);
    return 0;
}

static int test_timers(void)
{
    struct faro_loop loop;
    struct timer_result result = {0, {0, 0, 0, 0}};
    struct timer_arg later = {&result, 2};
    struct timer_arg earlier = {&result, 1};
    int canceled_token = 7;
    int first;
    int second;
    int canceled;
    uint64_t now;

    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    now = faro_now_ns();
    first = faro_loop_add_timer(&loop, now + 3000000ull, record_timer, &later);
    second = faro_loop_add_timer(&loop, now + 1000000ull, record_timer, &earlier);
    CHECK(first >= 0);
    CHECK(second >= 0);

    for (int i = 0; i < 4 && result.calls < 2; i++) {
        CHECK(faro_loop_run_once(&loop, 8) >= 0);
    }
    CHECK(result.calls == 2);
    CHECK(result.order[0] == 1);
    CHECK(result.order[1] == 2);

    canceled = faro_loop_add_timer(&loop, faro_now_ns() + 60000000000ull,
                                   record_timer, &canceled_token);
    CHECK(canceled >= 0);
    CHECK(faro_loop_cancel_timer(&loop, canceled) == &canceled_token);
    CHECK(faro_loop_cancel_timer(&loop, canceled) == NULL);
    CHECK(faro_loop_cancel_timer(&loop, -1) == NULL);
    CHECK(faro_loop_cancel_timer(&loop, FARO_MAX_TIMERS) == NULL);
    faro_loop_fini(&loop);
    return 0;
}

static int test_timer_capacity(void)
{
    struct faro_loop loop;
    int tokens[FARO_MAX_TIMERS];
    int slots[FARO_MAX_TIMERS];

    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        tokens[i] = i;
        slots[i] = faro_loop_add_timer(&loop, faro_now_ns() + 60000000000ull,
                                       record_timer, &tokens[i]);
        CHECK(slots[i] >= 0);
    }
    CHECK(faro_loop_add_timer(&loop, faro_now_ns() + 60000000000ull,
                              record_timer, NULL) == -1);
    CHECK(faro_loop_cancel_timer(&loop, slots[17]) == &tokens[17]);
    slots[17] = faro_loop_add_timer(&loop, faro_now_ns() + 60000000000ull,
                                    record_timer, NULL);
    CHECK(slots[17] >= 0);
    for (int i = 0; i < FARO_MAX_TIMERS; i++) {
        CHECK(faro_loop_cancel_timer(&loop, slots[i]) == (i == 17 ? NULL : &tokens[i]));
    }
    faro_loop_fini(&loop);
    return 0;
}

static int test_deferred_work(void)
{
    struct faro_loop loop;
    struct work_result result = {0, {0}};
    struct work_arg args[FARO_DEFER_MAX];

    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    for (int i = 0; i < FARO_DEFER_MAX; i++) {
        args[i].result = &result;
        args[i].value = i + 1;
        CHECK(faro_loop_defer(&loop, record_work, &args[i]) == 0);
    }
    CHECK(faro_loop_defer(&loop, record_work, &args[0]) == -ENOSPC);

    CHECK(faro_loop_run_once(&loop, 8) >= 0);
    CHECK(result.calls == 64);
    CHECK(faro_loop_run_once(&loop, 8) >= 0);
    CHECK(result.calls == FARO_DEFER_MAX);
    for (int i = 0; i < FARO_DEFER_MAX; i++) {
        CHECK(result.values[i] == i + 1);
    }
    faro_loop_fini(&loop);
    return 0;
}


struct fd_reuse_result {
    struct faro_loop *loop;
    int fd_a;
    int fd_b;
    int replacement_fd;
    int slot_a;
    int slot_b;
    int replacement_slot;
    int changed;
    int old_calls;
    int replacement_calls;
    int error;
};

static void replacement_ready(int fd, unsigned events, void *user)
{
    struct fd_reuse_result *result = user;
    char byte;

    (void)events;
    result->replacement_calls++;
    if (read(fd, &byte, 1) != 1 || byte != 'r') {
        result->error = 1;
    }
}

static void mutate_fd_set(int fd, unsigned events, void *user)
{
    struct fd_reuse_result *result = user;
    int peer;
    char byte;

    (void)events;
    result->old_calls++;
    ssize_t nread = read(fd, &byte, 1);

    (void)nread;
    if (result->changed) {
        return;
    }

    result->changed = 1;
    peer = (fd == result->fd_a) ? result->fd_b : result->fd_a;
    if (faro_loop_del_fd(result->loop, peer) != 0) {
        result->error = 1;
        return;
    }
    result->replacement_slot = faro_loop_add_fd(
        result->loop, result->replacement_fd, FARO_EV_READ,
        replacement_ready, result);
    if (result->replacement_slot < 0) {
        result->error = 1;
        return;
    }
    if (result->replacement_slot !=
        ((peer == result->fd_a) ? result->slot_a : result->slot_b)) {
        result->error = 1;
    }
}

static int test_fd_slot_reuse_during_dispatch(void)
{
    struct faro_loop loop;
    struct fd_reuse_result result;
    int a[2];
    int b[2];
    int replacement[2];

    memset(&result, 0, sizeof(result));
    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    result.loop = &loop;
    CHECK(pipe2(a, O_CLOEXEC | O_NONBLOCK) == 0);
    CHECK(pipe2(b, O_CLOEXEC | O_NONBLOCK) == 0);
    CHECK(pipe2(replacement, O_CLOEXEC | O_NONBLOCK) == 0);
    result.fd_a = a[0];
    result.fd_b = b[0];
    result.replacement_fd = replacement[0];
    result.slot_a = faro_loop_add_fd(&loop, a[0], FARO_EV_READ,
                                     mutate_fd_set, &result);
    result.slot_b = faro_loop_add_fd(&loop, b[0], FARO_EV_READ,
                                     mutate_fd_set, &result);
    CHECK(result.slot_a >= 0);
    CHECK(result.slot_b >= 0);
    CHECK(write(a[1], "a", 1) == 1);
    CHECK(write(b[1], "b", 1) == 1);

    CHECK(faro_loop_run_once(&loop, 64) >= 2);
    CHECK(result.changed == 1);
    CHECK(result.error == 0);
    CHECK(result.old_calls == 1);
    /* The second epoll event belongs to the deleted FD. Reusing its slot
     * must not dispatch that stale event to the newly registered FD. */
    CHECK(result.replacement_calls == 0);

    CHECK(write(replacement[1], "r", 1) == 1);
    CHECK(faro_loop_run_once(&loop, 64) >= 1);
    CHECK(result.replacement_calls == 1);
    CHECK(result.error == 0);

    (void)faro_loop_del_fd(&loop, a[0]);
    (void)faro_loop_del_fd(&loop, b[0]);
    (void)faro_loop_del_fd(&loop, replacement[0]);
    (void)close(a[0]);
    (void)close(a[1]);
    (void)close(b[0]);
    (void)close(b[1]);
    (void)close(replacement[0]);
    (void)close(replacement[1]);
    faro_loop_fini(&loop);
    return 0;
}

struct rearm_timer_result {
    struct faro_loop *loop;
    int original_slot;
    int rearmed_slot;
    int calls;
};

static void rearm_timer(void *user)
{
    struct rearm_timer_result *result = user;

    result->calls++;
    if (result->calls == 1) {
        result->rearmed_slot = faro_loop_add_timer(
            result->loop, faro_now_ns(), rearm_timer, result);
    }
}

static int test_timer_rearm_from_callback(void)
{
    struct faro_loop loop;
    struct rearm_timer_result result;
    int slot;

    memset(&result, 0, sizeof(result));
    result.loop = &loop;
    result.rearmed_slot = -2;
    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    slot = faro_loop_add_timer(&loop, faro_now_ns() + 1000000ull,
                               rearm_timer, &result);
    CHECK(slot >= 0);
    result.original_slot = slot;

    for (int i = 0; i < 4 && result.calls < 2; i++) {
        CHECK(faro_loop_run_once(&loop, 8) >= 0);
    }
    CHECK(result.calls == 2);
    CHECK(result.rearmed_slot == result.original_slot);
    faro_loop_fini(&loop);
    return 0;
}

static int test_child_reaping(void)
{
    struct child_result result = {0, 0, 0};
    pid_t pid = fork();

    CHECK(pid >= 0);
    if (pid == 0) {
        _exit(37);
    }

    for (int i = 0; i < 1000 && result.calls == 0; i++) {
        faro_reap_children(record_child, &result);
        if (result.calls == 0) {
            sleep_one_ms();
        }
    }
    CHECK(result.calls == 1);
    CHECK(result.pid == pid);
    CHECK(WIFEXITED(result.status));
    CHECK(WEXITSTATUS(result.status) == 37);
    return 0;
}

int main(void)
{
    if (test_fd_dispatch() != 0 ||
        test_timers() != 0 ||
        test_timer_capacity() != 0 ||
        test_fd_slot_reuse_during_dispatch() != 0 ||
        test_timer_rearm_from_callback() != 0 ||
        test_deferred_work() != 0 ||
        test_child_reaping() != 0) {
        return 1;
    }
    puts("event loop and reaping tests: PASS");
    return 0;
}
