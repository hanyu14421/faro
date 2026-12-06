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
            (void)fchmod(fd, (mode_t)spec->log_mode);
        }
        if (spec->log_uid >= 0 || spec->log_gid >= 0) {
            (void)fchown(fd, (uid_t)spec->log_uid, (gid_t)spec->log_gid);
        }
        if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
            child_fail(status_fd, 126, errno);
        }
        if (fd > STDERR_FILENO) {
            (void)close(fd);
        }
    }

    if (spec->ioprio_value > 0) {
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
        if (adjfd >= 0) {
            if (n > 0) {
                (void)write(adjfd, adjbuf, (size_t)n);
            }
            close(adjfd);
        }
    }

    if (spec->no_new_privs != 0) {
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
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
        int env_n = 0;

        if (spec->ready_pipe_read_fd >= 0) {
            (void)close(spec->ready_pipe_read_fd);
        }
        if (spec->ready_pipe_write_fd >= 0) {
            ready_fd = spec->ready_pipe_write_fd;

            if (spec->ready_pipe_fd >= 0) {
                if (ready_fd != spec->ready_pipe_fd &&
                    dup2(ready_fd, spec->ready_pipe_fd) < 0) {
                    child_fail(status_fd, 126, errno);
                }
                ready_fd = spec->ready_pipe_fd;
            } else {
                int flags = fcntl(ready_fd, F_GETFD);

                if (flags < 0 || fcntl(ready_fd, F_SETFD, flags & ~FD_CLOEXEC) < 0) {
                    child_fail(status_fd, 126, errno);
                }
            }
        }

        for (int i = 0; i < spec->listen_fd_count; i++) {
            int target = 3 + i;

            if (spec->listen_fds[i] < 0) {
                child_fail(status_fd, 126, EBADF);
            }
            if (spec->listen_fds[i] != target) {
                if (dup2(spec->listen_fds[i], target) < 0) {
                    child_fail(status_fd, 126, errno);
                }
                (void)close(spec->listen_fds[i]);
            }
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
