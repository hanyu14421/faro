/* Faro test suite — spawn and child lifecycle.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "faro/loop.h"
#include "faro/reap.h"
#include "faro/service.h"
#include "faro/spawn.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

#define CHILD_MAX 8

struct child_records {
    pid_t pids[CHILD_MAX];
    int statuses[CHILD_MAX];
    int count;
};

static void record_child(pid_t pid, int status, void *user)
{
    struct child_records *records = user;

    if (records->count < CHILD_MAX) {
        records->pids[records->count] = pid;
        records->statuses[records->count] = status;
    }
    records->count++;
}

static void sleep_one_ms(void)
{
    struct timespec ts = {0, 1000000L};

    (void)nanosleep(&ts, NULL);
}

static int reap_until(struct child_records *records, int expected)
{
    for (int i = 0; i < 2000 && records->count < expected; i++) {
        faro_reap_children(record_child, records);
        if (records->count < expected) {
            sleep_one_ms();
        }
    }
    faro_reap_children(record_child, records);
    return records->count == expected ? 0 : -1;
}

static int find_child(const struct child_records *records, pid_t pid)
{
    for (int i = 0; i < records->count && i < CHILD_MAX; i++) {
        if (records->pids[i] == pid) {
            return i;
        }
    }
    return -1;
}

static void init_spawn_spec(struct faro_spawn_spec *spec, char *const argv[])
{
    memset(spec, 0, sizeof(*spec));
    spec->argv = argv;
    spec->log_mode = -1;
    spec->log_uid = -1;
    spec->log_gid = -1;
    spec->uid = -1;
    spec->gid = -1;
    spec->umask_value = -1;
    spec->nice_value = 999;
    spec->ready_pipe_fd = -1;
    spec->ready_pipe_read_fd = -1;
    spec->ready_pipe_write_fd = -1;
}


/* The production state machine lives in Manager.  These local helpers give the
 * spawn tests the same pre/post conditions without exposing a second lifecycle
 * entry point from faro_service. */
static int test_service_start(struct faro_service *svc)
{
    svc->state = FARO_STARTING;
    svc->target = FARO_STARTED;
    svc->failed = 0;
    svc->generation++;
    return 0;
}

static void test_service_spawned(struct faro_service *svc, pid_t pid)
{
    svc->pid = pid;
    if (svc->type == FARO_TYPE_PROCESS && svc->state == FARO_STARTING) {
        svc->state = FARO_STARTED;
    }
}

static void test_service_exit(struct faro_service *svc, int status)
{
    int signaled = WIFSIGNALED(status) ? 1 : 0;
    int signo = signaled ? WTERMSIG(status) : 0;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    svc->pid = 0;
    svc->last_status = status;
    svc->state = FARO_STOPPED;
    if (svc->target == FARO_STOPPED) {
        svc->failed = 0;
    } else if (signaled != 0) {
        svc->failed = !(signo == SIGHUP || signo == SIGINT || signo == SIGTERM ||
                        signo == SIGUSR1 || signo == SIGUSR2);
    } else {
        svc->failed = code != 0 ? 1 : 0;
    }
}

static int test_spawn_argument_validation(void)
{
    struct faro_service svc;
    struct faro_spawn_spec spec;
    pid_t pid = 123;
    char true_arg[] = "/bin/true";
    char *argv[] = {true_arg, NULL};

    faro_service_init(&svc, "spawn-validation", FARO_TYPE_PROCESS);
    init_spawn_spec(&spec, argv);
    CHECK(faro_spawn(NULL, &spec, &pid) == -EINVAL);
    CHECK(faro_spawn(&svc, NULL, &pid) == -EINVAL);
    spec.argv = NULL;
    CHECK(faro_spawn(&svc, &spec, &pid) == -EINVAL);
    spec.argv = argv;
    spec.listen_fd_count = FARO_MAX_LISTEN_FDS + 1;
    CHECK(faro_spawn(&svc, &spec, &pid) == -EINVAL);
    spec.listen_fd_count = 0;
    spec.ready_pipe_fd = 3;
    spec.listen_fd_count = 1;
    CHECK(faro_spawn(&svc, &spec, &pid) == -EINVAL);
    CHECK(svc.pid == 0);
    return 0;
}

static int test_exec_and_child_setup_failures(void)
{
    struct faro_service svc;
    struct faro_spawn_spec spec;
    struct child_records records = {{0}, {0}, 0};
    pid_t pid = 123;
    char missing_arg[] = "/definitely/not/a/faro-test-program";
    char true_arg[] = "/bin/true";
    char *missing_argv[] = {missing_arg, NULL};
    char *valid_argv[] = {true_arg, NULL};

    faro_service_init(&svc, "spawn-failure", FARO_TYPE_PROCESS);
    init_spawn_spec(&spec, missing_argv);
    CHECK(faro_spawn(&svc, &spec, &pid) == -ENOENT);
    CHECK(pid == 0);
    CHECK(svc.pid == 0);
    CHECK(reap_until(&records, 0) == 0);

    init_spawn_spec(&spec, valid_argv);
    spec.cwd = "/definitely/not/a/faro-test-directory";
    pid = 123;
    CHECK(faro_spawn(&svc, &spec, &pid) == -ENOENT);
    CHECK(pid == 0);
    CHECK(svc.pid == 0);
    CHECK(reap_until(&records, 0) == 0);
    return 0;
}

static int test_spawn_exit_statuses(void)
{
    struct faro_service svc;
    struct faro_spawn_spec spec;
    struct child_records records = {{0}, {0}, 0};
    pid_t pid;
    int index;
    char sh_arg[] = "/bin/sh";
    char dash_c_arg[] = "-c";
    char ok_cmd[] = "exit 0";
    char bad_cmd[] = "exit 23";
    char *ok_argv[] = {sh_arg, dash_c_arg, ok_cmd, NULL};
    char *bad_argv[] = {sh_arg, dash_c_arg, bad_cmd, NULL};

    faro_service_init(&svc, "spawn-exit", FARO_TYPE_PROCESS);
    CHECK(test_service_start(&svc) == 0);
    init_spawn_spec(&spec, ok_argv);
    CHECK(faro_spawn(&svc, &spec, &pid) == 0);
    CHECK(pid > 1);
    CHECK(svc.pid == pid);
    test_service_spawned(&svc, pid);
    CHECK(svc.state == FARO_STARTED);
    CHECK(reap_until(&records, 1) == 0);
    index = find_child(&records, pid);
    CHECK(index >= 0);
    CHECK(WIFEXITED(records.statuses[index]));
    CHECK(WEXITSTATUS(records.statuses[index]) == 0);
    test_service_exit(&svc, records.statuses[index]);
    CHECK(svc.pid == 0);
    CHECK(svc.last_status == records.statuses[index]);
    CHECK(svc.failed == 0);
    CHECK(waitpid(pid, NULL, WNOHANG) == -1);
    CHECK(errno == ECHILD);

    faro_service_init(&svc, "spawn-nonzero", FARO_TYPE_PROCESS);
    CHECK(test_service_start(&svc) == 0);
    init_spawn_spec(&spec, bad_argv);
    CHECK(faro_spawn(&svc, &spec, &pid) == 0);
    test_service_spawned(&svc, pid);
    CHECK(reap_until(&records, 2) == 0);
    index = find_child(&records, pid);
    CHECK(index >= 0);
    CHECK(WIFEXITED(records.statuses[index]));
    CHECK(WEXITSTATUS(records.statuses[index]) == 23);
    test_service_exit(&svc, records.statuses[index]);
    CHECK(svc.pid == 0);
    CHECK(svc.failed == 1);
    return 0;
}

static int test_spawn_signal_exit(void)
{
    struct faro_service svc;
    struct faro_spawn_spec spec;
    struct child_records records = {{0}, {0}, 0};
    sigset_t blocked;
    sigset_t old_mask;
    pid_t pid;
    int index;
    char sleep_arg[] = "/bin/sleep";
    char seconds_arg[] = "30";
    char *argv[] = {sleep_arg, seconds_arg, NULL};

    /* Match the manager's blocked-signal environment. The spawned child must
     * clear the inherited mask so service stop signals remain deliverable. */
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    CHECK(sigprocmask(SIG_BLOCK, &blocked, &old_mask) == 0);

    faro_service_init(&svc, "spawn-signal", FARO_TYPE_PROCESS);
    CHECK(test_service_start(&svc) == 0);
    init_spawn_spec(&spec, argv);
    if (faro_spawn(&svc, &spec, &pid) != 0) {
        (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
        fprintf(stderr, "faro_spawn failed in signal test\n");
        return 1;
    }
    test_service_spawned(&svc, pid);
    if (faro_signal_service(pid, SIGTERM) != 0) {
        (void)kill(pid, SIGKILL);
        (void)reap_until(&records, 1);
        (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
        fprintf(stderr, "faro_signal_service failed\n");
        return 1;
    }
    if (reap_until(&records, 1) != 0) {
        (void)kill(pid, SIGKILL);
        (void)reap_until(&records, 1);
        (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
        fprintf(stderr, "child did not receive SIGTERM with inherited mask blocked\n");
        return 1;
    }
    (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);

    index = find_child(&records, pid);
    CHECK(index >= 0);
    CHECK(WIFSIGNALED(records.statuses[index]));
    CHECK(WTERMSIG(records.statuses[index]) == SIGTERM);
    test_service_exit(&svc, records.statuses[index]);
    CHECK(svc.pid == 0);
    CHECK(svc.failed == 0);
    return 0;
}

struct signal_child_context {
    struct child_records records;
    int sigchld_count;
    int timed_out;
};

static void record_loop_signal(int signo, void *user)
{
    struct signal_child_context *context = user;

    if (signo == SIGCHLD) {
        context->sigchld_count++;
        faro_reap_children(record_child, &context->records);
    }
}

static void mark_timeout(void *user)
{
    int *timed_out = user;

    *timed_out = 1;
}

static int test_sigchld_event_reaping(void)
{
    struct faro_loop loop;
    struct signal_child_context context = {{{0}, {0}, 0}, 0, 0};
    sigset_t old_mask;
    pid_t pid;
    int timer;
    int status = 0;

    CHECK(sigprocmask(SIG_SETMASK, NULL, &old_mask) == 0);
    CHECK(faro_loop_init(&loop, record_loop_signal, &context) == 0);
    timer = faro_loop_add_timer(&loop, faro_now_ns() + 2000000000ull,
                                mark_timeout, &context.timed_out);
    CHECK(timer >= 0);

    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        _exit(44);
    }

    CHECK(faro_loop_run_once(&loop, 8) >= 0);
    if (context.records.count != 1) {
        /* Keep a failed test from leaving a child behind. */
        (void)waitpid(pid, &status, WNOHANG);
    }
    CHECK(context.sigchld_count == 1);
    CHECK(context.records.count == 1);
    CHECK(context.records.pids[0] == pid);
    CHECK(WIFEXITED(context.records.statuses[0]));
    CHECK(WEXITSTATUS(context.records.statuses[0]) == 44);
    CHECK(context.timed_out == 0);
    CHECK(faro_loop_cancel_timer(&loop, timer) == &context.timed_out);

    faro_loop_fini(&loop);
    CHECK(sigprocmask(SIG_SETMASK, &old_mask, NULL) == 0);
    return 0;
}

static int test_reap_multiple_children_once(void)
{
    struct child_records records = {{0}, {0}, 0};
    pid_t pids[3];
    const int codes[3] = {11, 22, 33};

    for (int i = 0; i < 3; i++) {
        pids[i] = fork();
        CHECK(pids[i] >= 0);
        if (pids[i] == 0) {
            _exit(codes[i]);
        }
    }
    CHECK(reap_until(&records, 3) == 0);
    CHECK(records.count == 3);
    for (int i = 0; i < 3; i++) {
        int index = find_child(&records, pids[i]);

        CHECK(index >= 0);
        CHECK(WIFEXITED(records.statuses[index]));
        CHECK(WEXITSTATUS(records.statuses[index]) == codes[i]);
        errno = 0;
        CHECK(waitpid(pids[i], NULL, WNOHANG) == -1);
        CHECK(errno == ECHILD);
    }
    faro_reap_children(record_child, &records);
    CHECK(records.count == 3);
    return 0;
}

int main(void)
{
    if (test_spawn_argument_validation() != 0 ||
        test_exec_and_child_setup_failures() != 0 ||
        test_spawn_exit_statuses() != 0 ||
        test_spawn_signal_exit() != 0 ||
        test_sigchld_event_reaping() != 0 ||
        test_reap_multiple_children_once() != 0) {
        return 1;
    }
    puts("spawn and child lifecycle tests: PASS");
    return 0;
}
