/* Faro — PID 1 init and service supervisor.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_SPAWN_H
#define FARO_SPAWN_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <sys/resource.h>
#include <sys/types.h>

#include "faro/service.h"

/* Sane PATH for PID 1, which usually inherits an empty environment. */
#define FARO_DEFAULT_PATH "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
#define FARO_MAX_LISTEN_FDS 16

struct faro_rlimit_spec {
    int resource;      /* RLIMIT_* */
    rlim_t soft;
    rlim_t hard;
};

struct faro_spawn_spec {
    char *const *argv;         /* NULL-terminated, argv[0] required */
    const char *cwd;           /* NULL = inherit */
    const char *log_path;      /* NULL = inherit stdout/stderr */
    int log_mode;              /* -1 = default 0640 */
    int log_uid;               /* -1 = unchanged */
    int log_gid;               /* -1 = unchanged */
    int no_new_privs;          /* 1 = set PR_SET_NO_NEW_PRIVS */
    int capabilities_set;      /* 1 = apply the three IAB vectors below */
    uint64_t cap_inheritable;
    uint64_t cap_ambient;
    uint64_t cap_blocked;
    unsigned long securebits;  /* 0 = leave unchanged */
    int oom_score_adj;         /* 0 = leave unchanged */
    int ioprio_set;            /* 1 = call ioprio_set even for class none (0) */
    int ioprio_value;          /* raw ioprio value when ioprio_set is 1 */
    int log_discard;           /* 1 = send stdout/stderr to /dev/null */
    const char *cgroup_path;   /* NULL = no placement (M0: unused) */
    char *const *envp;         /* NULL = inherit environ */
    int uid;                   /* -1 = unchanged */
    int gid;                   /* -1 = unchanged */
    int umask_value;           /* -1 = unchanged */
    int nice_value;            /* 999 = unchanged, otherwise -20..19 */
    const struct faro_rlimit_spec *rlimits;  /* NULL = no limits to apply */
    int rlimit_count;
    /* Socket activation: fds are dup2'ed to 3.. and LISTEN_PID is set in the
     * child. The caller supplies LISTEN_FDS / LISTEN_FDNAMES. */
    int listen_fd_count;
    int listen_fds[FARO_MAX_LISTEN_FDS];
    /* Dinit ready-notification: the child writes one byte to this pipe when
     * it is ready.  pipefd >= 0 selects the child fd number; pipevar names an
     * environment variable that receives an arbitrarily chosen fd. */
    int ready_pipe_fd;
    int ready_pipe_read_fd;
    int ready_pipe_write_fd;
    const char *ready_pipe_var;
};

/* Forks and execs the service. The child gets its own process group, resets
 * the signal mask inherited from the loop, and exits 126/127 on setup/exec
 * failure. Returns 0 and fills *out_pid on success. */
int faro_spawn(struct faro_service *svc, const struct faro_spawn_spec *spec,
               pid_t *out_pid);

/* Sends the stop signal to the service process group. */
int faro_signal_service(pid_t pid, int signo);
int faro_signal_service_mode(pid_t pid, int signo, int group);

/* Signals every process in an existing cgroup-v2 leaf. With SIGKILL this uses
 * cgroup.kill when available, so processes forked during teardown are covered.
 * Returns 0 if at least one signal was delivered, -ESRCH if the cgroup is empty. */
int faro_signal_cgroup(const char *cgroup_path, int signo);

/* Returns 1 when cgroup.procs still lists a process, 0 when empty, or a
 * negative errno on lookup failure. */
int faro_cgroup_has_procs(const char *cgroup_path);

#ifdef __cplusplus
}
#endif

#endif /* FARO_SPAWN_H */
