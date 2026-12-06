/* Faro test suite — event loop and child reaping tests.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "faro/loop.h"
#include "faro/reap.h"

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
    (void)read(fd, &result->byte, 1);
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

static void record_work(void *user)
{
    struct work_result *result = (struct work_result *)((void **)user)[0];
    int value = (int)(intptr_t)((void **)user)[1];

    result->values[result->calls++] = value;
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
    void *args[FARO_DEFER_MAX][2];

    CHECK(faro_loop_init(&loop, NULL, NULL) == 0);
    for (int i = 0; i < FARO_DEFER_MAX; i++) {
        args[i][0] = &result;
        args[i][1] = (void *)(intptr_t)(i + 1);
        CHECK(faro_loop_defer(&loop, record_work, args[i]) == 0);
    }
    CHECK(faro_loop_defer(&loop, record_work, args[0]) == -ENOSPC);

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
        test_deferred_work() != 0 ||
        test_child_reaping() != 0) {
        return 1;
    }
    puts("event loop and reaping tests: PASS");
    return 0;
}
