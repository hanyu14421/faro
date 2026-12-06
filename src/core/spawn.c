/* Faro — spawn and signalling.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <grp.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <linux/capability.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#include "faro/loop.h"
#include "faro/spawn.h"

/* Resolve argv[0] using the service's own PATH, not the manager's environ.
 * execvpe(3) consults the calling process environment, which is wrong when a
 * unit overrides PATH. */
#if defined(__GNUC__) && !defined(__clang__)
/* GCC -fanalyzer reports the intentional dup2() targets (and the source fd
 * closed immediately afterwards) as leaked descriptors.  Those fds become
 * the child's stdin/stdout/stderr and must stay open across exec.  GCC 13
 * renamed the warning from analyzer-file-leak to analyzer-fd-leak. */
#pragma GCC diagnostic ignored "-Wanalyzer-file-leak"
#if __GNUC__ >= 13
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
#endif

static int exec_with_path(char *const *argv, char *const *envp)
{
    const char *path = FARO_DEFAULT_PATH;
    char candidate[1024];

    for (char *const *e = envp; e != NULL && *e != NULL; e++) {
        if (strncmp(*e, "PATH=", 5) == 0) {
            path = *e + 5;
            break;
        }
    }

    const char *part = path;
    int saved = ENOENT;
    int denied = 0;

    for (;;) {
        const char *end = strchr(part, ':');
        size_t len = end != NULL ? (size_t)(end - part) : strlen(part);

        if (len == 0) {
            (void)snprintf(candidate, sizeof(candidate), "%s", argv[0]);
        } else if (len + strlen(argv[0]) + 2 <= sizeof(candidate)) {
            (void)snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)len, part, argv[0]);
        } else {
            candidate[0] = '\0';
        }
        if (candidate[0] != '\0' && access(candidate, X_OK) == 0) {
            execve(candidate, argv, envp);
            if (errno == EACCES) {
                denied = 1;
            } else if (saved == ENOENT && errno != ENOENT) {
                saved = errno;
            }
        } else if (errno == EACCES) {
            denied = 1;
        }
        if (end == NULL) {
            break;
        }
        part = end + 1;
    }
    return denied ? EACCES : saved;
}

static _Noreturn void child_fail(int status_fd, int code, int error)
{
    unsigned char byte = (unsigned char)(error != 0 ? error : EIO);

    if (status_fd >= 0) {
        ssize_t n;

        do {
            n = write(status_fd, &byte, 1);
        } while (n < 0 && errno == EINTR);
    }
    _exit(code);
}

static int apply_capability_iab(const struct faro_spawn_spec *spec)
{
    struct __user_cap_header_struct hdr;
    struct __user_cap_data_struct data[2] = {{0, 0, 0}, {0, 0, 0}};
    unsigned int cap;

    hdr.version = _LINUX_CAPABILITY_VERSION_3;
    hdr.pid = 0;
    if (syscall(SYS_capget, &hdr, data) != 0) {
        return -1;
    }
    /* The IAB ambient vector is constrained to the inheritable and
     * permitted sets.  Clear any inherited ambient caps before changing I. */
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
        return -1;
    }
    data[0].inheritable = (unsigned int)spec->cap_inheritable;
    data[1].inheritable = (unsigned int)(spec->cap_inheritable >> 32);
    if (syscall(SYS_capset, &hdr, data) != 0) {
        return -1;
    }
    for (cap = 0; cap < 64; cap++) {
        if ((spec->cap_ambient & (1ull << cap)) != 0 &&
            prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, (unsigned long)cap, 0, 0) != 0) {
            return -1;
        }
    }
    for (cap = 0; cap < 64; cap++) {
        if ((spec->cap_blocked & (1ull << cap)) != 0 &&
            prctl(PR_CAPBSET_DROP, (unsigned long)cap, 0, 0, 0) != 0) {
            return -1;
        }
    }
    return 0;
}

static _Noreturn void child_run(const struct faro_spawn_spec *spec, int status_fd)
{
    sigset_t empty;

    sigemptyset(&empty);
    (void)sigprocmask(SIG_SETMASK, &empty, NULL);
    (void)setpgid(0, 0);
    if (spec->umask_value >= 0) {
        (void)umask((mode_t)spec->umask_value);
    }
    if (spec->nice_value != 999) {
        (void)setpriority(PRIO_PROCESS, 0, spec->nice_value);
    }

    if (spec->log_path == NULL && spec->log_discard != 0) {
        int nullfd = open("/dev/null", O_WRONLY | O_CLOEXEC);

        if (nullfd >= 0) {
            (void)dup2(nullfd, STDOUT_FILENO);
            (void)dup2(nullfd, STDERR_FILENO);
            close(nullfd);
        }
    }
    if (spec->log_path != NULL) {
        int fd = open(spec->log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);

        if (fd < 0) {
            child_fail(status_fd, 126, errno);
        }
        if (spec->log_mode >= 0) {
            if (fchmod(fd, (mode_t)spec->log_mode) != 0) {
                child_fail(status_fd, 126, errno);
            }
        }
        if (spec->log_uid >= 0 || spec->log_gid >= 0) {
            if (fchown(fd, (uid_t)spec->log_uid, (gid_t)spec->log_gid) != 0) {
                child_fail(status_fd, 126, errno);
            }
        }
        if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
            child_fail(status_fd, 126, errno);
        }
        if (fd > STDERR_FILENO) {
            (void)close(fd);
        }
    }

    if (spec->ioprio_set) {
        if (syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0,
                    spec->ioprio_value) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }

    if (spec->oom_score_adj != 0) {
        char adjbuf[32];
        int adjfd;
        int n = snprintf(adjbuf, sizeof(adjbuf), "%d", spec->oom_score_adj);

        adjfd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
        if (adjfd < 0) {
            child_fail(status_fd, 126, errno);
        }
        if (n <= 0 || write(adjfd, adjbuf, (size_t)n) != n) {
            int saved = errno;
            close(adjfd);
            child_fail(status_fd, 126, saved != 0 ? saved : EIO);
        }
        if (close(adjfd) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }

    if (spec->cgroup_path != NULL) {
        char procs[512];
        char pidbuf[32];
        int cgfd;
        int len;

        if (snprintf(procs, sizeof(procs), "%s/cgroup.procs", spec->cgroup_path) >= (int)sizeof(procs)) {
            child_fail(status_fd, 126, ENAMETOOLONG);
        }
        cgfd = open(procs, O_WRONLY | O_CLOEXEC);
        if (cgfd < 0) {
            child_fail(status_fd, 126, errno);
        }
        len = snprintf(pidbuf, sizeof(pidbuf), "%ld", (long)getpid());
        if (len <= 0 || write(cgfd, pidbuf, (size_t)len) != (ssize_t)len) {
            child_fail(status_fd, 126, errno);
        }
        (void)close(cgfd);
    }

    if (spec->cwd != NULL && chdir(spec->cwd) != 0) {
        child_fail(status_fd, 126, errno);
    }
    if (spec->gid >= 0 && setgid((gid_t)spec->gid) != 0) {
        child_fail(status_fd, 126, errno);
    }
    if (spec->uid >= 0) {
        if (geteuid() == 0) {
            (void)setgroups(0, NULL);
        }
        if (setuid((uid_t)spec->uid) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }
    if (spec->capabilities_set != 0) {
        if (apply_capability_iab(spec) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }
    if (spec->securebits != 0) {
        if (prctl(PR_SET_SECUREBITS, spec->securebits, 0, 0, 0) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }
    if (spec->no_new_privs != 0) {
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }

    for (int i = 0; i < spec->rlimit_count; i++) {
        const struct faro_rlimit_spec *rl = &spec->rlimits[i];
        struct rlimit value = {rl->soft, rl->hard};

        /* Apply after dropping privileges: a user service must not be able to
         * raise a limit above the hard limit its target user is allowed. */
        if (setrlimit(rl->resource, &value) != 0) {
            child_fail(status_fd, 126, errno);
        }
    }

    {
        char *const *argv = spec->argv;
        char *const *envp = (spec->envp != NULL) ? spec->envp : environ;
        char *env_buf[260];
        char listen_pid[64];
        char ready_env[160];
        int ready_fd = -1;
        int ready_src = -1;
        int listen_src[FARO_MAX_LISTEN_FDS];
        int listen_park[FARO_MAX_LISTEN_FDS];
        int listen_n = spec->listen_fd_count;
        int listen_end = 3 + listen_n;
        int ready_target = spec->ready_pipe_fd;
        int park_base = listen_end;
        int env_n = 0;

        if (listen_n < 0 || listen_n > FARO_MAX_LISTEN_FDS) {
            child_fail(status_fd, 126, EINVAL);
        }
        /* Socket activation owns fds 3..3+N-1. An explicitly requested
         * readiness fd inside that range would be overwritten by the mapping
         * below, so reject the configuration instead of silently losing it. */
        if (ready_target >= 0 && (ready_target < 3 || ready_target < listen_end)) {
            child_fail(status_fd, 126, EINVAL);
        }
        if (ready_target >= park_base) {
            park_base = ready_target + 1;
        }

        /* Park every listen fd above the target range before any dup2. This
         * also handles sources that are themselves in the 3.. range or in an
         * order where one mapping would clobber the next source. */
        for (int i = 0; i < listen_n; i++) {
            int src = spec->listen_fds[i];

            if (src < 0) {
                child_fail(status_fd, 126, EBADF);
            }
            listen_src[i] = src;
            listen_park[i] = fcntl(src, F_DUPFD_CLOEXEC, park_base);
            if (listen_park[i] < 0) {
                child_fail(status_fd, 126, errno);
            }
        }

        if (spec->ready_pipe_read_fd >= 0) {
            (void)close(spec->ready_pipe_read_fd);
        }
        if (spec->ready_pipe_write_fd >= 0) {
            ready_src = spec->ready_pipe_write_fd;
            ready_fd = ready_src;

            if (ready_target >= 0) {
                if (ready_fd != ready_target &&
                    dup2(ready_fd, ready_target) < 0) {
                    child_fail(status_fd, 126, errno);
                }
                ready_fd = ready_target;
                if (ready_src != ready_target) {
                    (void)close(ready_src);
                }
            } else if (ready_fd >= 3 && ready_fd < listen_end) {
                int parked = fcntl(ready_fd, F_DUPFD_CLOEXEC,
                                   park_base + listen_n);

                if (parked < 0) {
                    child_fail(status_fd, 126, errno);
                }
                (void)close(ready_fd);
                ready_fd = parked;
            }

            /* dup2 clears CLOEXEC, but keep this for the case where the pipe
             * write end already sits on the requested target fd. */
            int flags = fcntl(ready_fd, F_GETFD);

            if (flags < 0 || fcntl(ready_fd, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
                child_fail(status_fd, 126, errno);
            }
        }

        for (int i = 0; i < listen_n; i++) {
            int target = 3 + i;

            if (dup2(listen_park[i], target) < 0) {
                child_fail(status_fd, 126, errno);
            }
            (void)close(listen_park[i]);
        }
        for (int i = 0; i < listen_n; i++) {
            int src = listen_src[i];

            if ((src >= 3 && src < listen_end) || src == ready_fd) {
                continue;
            }
            (void)close(src);
        }
        if (spec->listen_fd_count > 0 || (ready_fd >= 0 && spec->ready_pipe_var != NULL &&
                                          spec->ready_pipe_var[0] != '\0')) {
            while (envp[env_n] != NULL && env_n < 255) {
                env_buf[env_n] = envp[env_n];
                env_n++;
            }
            if (spec->listen_fd_count > 0) {
                (void)snprintf(listen_pid, sizeof(listen_pid), "LISTEN_PID=%ld",
                               (long)getpid());
                env_buf[env_n++] = listen_pid;
            }
            if (ready_fd >= 0 && spec->ready_pipe_var != NULL &&
                spec->ready_pipe_var[0] != '\0') {
                (void)snprintf(ready_env, sizeof(ready_env), "%s=%d",
                               spec->ready_pipe_var, ready_fd);
                env_buf[env_n++] = ready_env;
            }
            env_buf[env_n] = NULL;
            envp = env_buf;
        }
        if (strchr(argv[0], '/') != NULL) {
            execve(argv[0], argv, envp);
            child_fail(status_fd, 127, errno);
        } else {
            int e = exec_with_path(argv, envp);

            child_fail(status_fd, 127, e);
        }
    }
}

int faro_spawn(struct faro_service *svc, const struct faro_spawn_spec *spec,
               pid_t *out_pid)
{
    pid_t pid;
    int pfd[2];
    int exec_err = 0;

    if (svc == NULL || spec == NULL || spec->argv == NULL ||
        spec->argv[0] == NULL || out_pid == NULL) {
        return -EINVAL;
    }
    if (spec->listen_fd_count < 0 || spec->listen_fd_count > FARO_MAX_LISTEN_FDS) {
        return -EINVAL;
    }
    if (spec->ready_pipe_fd >= 0 &&
        (spec->ready_pipe_fd < 3 ||
         spec->ready_pipe_fd < 3 + spec->listen_fd_count)) {
        return -EINVAL;
    }
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        return -errno;
    }

    pid = fork();
    if (pid < 0) {
        int e = errno;

        (void)close(pfd[0]);
        (void)close(pfd[1]);
        return -e;
    }
    if (pid == 0) {
        (void)close(pfd[0]);
        child_run(spec, pfd[1]);
    }

    (void)close(pfd[1]);
    for (;;) {
        unsigned char byte;
        ssize_t n = read(pfd[0], &byte, 1);

        if (n == 0) {
            break;
        }
        if (n > 0) {
            exec_err = byte;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        exec_err = errno;
        break;
    }
    (void)close(pfd[0]);

    if (exec_err != 0) {
        int status;

        (void)waitpid(pid, &status, 0);
        *out_pid = 0;
        return -exec_err;
    }
    svc->pid = pid;
    svc->start_ns = faro_now_ns();
    *out_pid = pid;
    return 0;
}

int faro_signal_service(pid_t pid, int signo)
{
    return faro_signal_service_mode(pid, signo, 1);
}

int faro_signal_service_mode(pid_t pid, int signo, int group)
{
    if (pid <= 0) {
        return -EINVAL;
    }
    /* The child leads its own process group; signal the group by default. */
    if (group != 0 && kill(-pid, signo) == 0) {
        return 0;
    }
    if (kill(pid, signo) == 0) {
        return 0;
    }
    return -errno;
}

int faro_signal_cgroup(const char *cgroup_path, int signo)
{
    char procs[512];
    char kpath[512];
    FILE *f;
    int sent = 0;
    int last_error = 0;

    if (cgroup_path == NULL || cgroup_path[0] == '\0') {
        return -EINVAL;
    }

    /* cgroup.kill is atomic and also catches processes forked while the
     * teardown is in progress. It is only defined for SIGKILL. */
    if (signo == SIGKILL) {
        int fd;

        if (snprintf(kpath, sizeof(kpath), "%s/cgroup.kill", cgroup_path) <
            (int)sizeof(kpath)) {
            fd = open(kpath, O_WRONLY | O_CLOEXEC);
            if (fd >= 0) {
                ssize_t n = write(fd, "1", 1);

                (void)close(fd);
                if (n == 1) {
                    return 0;
                }
            }
        }
    }

    if (snprintf(procs, sizeof(procs), "%s/cgroup.procs", cgroup_path) >=
        (int)sizeof(procs)) {
        return -ENAMETOOLONG;
    }
    f = fopen(procs, "r");
    if (f == NULL) {
        return -errno;
    }
    while (fgets(kpath, sizeof(kpath), f) != NULL) {
        char *end = NULL;
        long pid = strtol(kpath, &end, 10);

        if (end == kpath || pid <= 1) {
            continue;
        }
        if (kill((pid_t)pid, signo) == 0) {
            sent++;
        } else if (errno != ESRCH) {
            last_error = errno;
        }
    }
    int read_error = ferror(f) ? -EIO : 0;

    (void)fclose(f);
    if (read_error != 0) {
        return read_error;
    }
    if (sent > 0) {
        return 0;
    }
    return last_error != 0 ? -last_error : -ESRCH;
}

int faro_cgroup_has_procs(const char *cgroup_path)
{
    char procs[512];
    FILE *f;

    if (cgroup_path == NULL || cgroup_path[0] == '\0') {
        return -EINVAL;
    }
    if (snprintf(procs, sizeof(procs), "%s/cgroup.procs", cgroup_path) >=
        (int)sizeof(procs)) {
        return -ENAMETOOLONG;
    }
    f = fopen(procs, "r");
    if (f == NULL) {
        /* A removed cgroup cannot contain anything this unit must clean up. */
        return errno == ENOENT ? 0 : -errno;
    }
    while (fgets(procs, sizeof(procs), f) != NULL) {
        char *end = NULL;
        long pid = strtol(procs, &end, 10);

        if (end != procs && pid > 1) {
            (void)fclose(f);
            return 1;
        }
    }
    if (ferror(f)) {
        /* A read error is not proof that the cgroup is empty. */
        (void)fclose(f);
        return -EIO;
    }
    (void)fclose(f);
    return 0;
}
