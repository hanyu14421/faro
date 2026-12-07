/* Faro — service state machine.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <string.h>
#include <sys/wait.h>

#include "faro/service.h"

static void copy_name(char *dst, size_t dst_size, const char *src)
{
    size_t n = 0;

    if (src == NULL) {
        src = "";
    }
    while (src[n] != '\0' && n + 1 < dst_size) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
}

void faro_service_init(struct faro_service *svc, const char *name,
                       enum faro_type type)
{
    memset(svc, 0, sizeof(*svc));
    copy_name(svc->name, sizeof(svc->name), name);
    svc->type = type;
    svc->state = FARO_STOPPED;
    svc->target = FARO_STOPPED;
    svc->last_status = 0;
    svc->pid = 0;
    svc->generation = 1;
}

const char *faro_state_name(enum faro_state state)
{
    switch (state) {
    case FARO_STOPPED:
        return "STOPPED";
    case FARO_STARTING:
        return "STARTING";
    case FARO_STARTED:
        return "STARTED";
    case FARO_STOPPING:
        return "STOPPING";
    }
    return "UNKNOWN";
}

int faro_service_request_start(struct faro_service *svc)
{
    if (svc == NULL) {
        return -EINVAL;
    }
    if (svc->pinned == FARO_PIN_STOPPED) {
        return -EPERM;
    }

    switch (svc->state) {
    case FARO_STARTED:
        svc->target = FARO_STARTED;
        return 1;
    case FARO_STARTING:
        svc->target = FARO_STARTED;
        return 2;
    case FARO_STOPPING:
        svc->target = FARO_STARTED;
        return 3;
    case FARO_STOPPED:
    default:
        svc->state = FARO_STARTING;
        svc->target = FARO_STARTED;
        svc->failed = 0;
        svc->generation++;
        return 0;
    }
}

int faro_service_request_stop(struct faro_service *svc)
{
    if (svc == NULL) {
        return -EINVAL;
    }
    if (svc->pinned == FARO_PIN_STARTED) {
        return -EPERM;
    }

    switch (svc->state) {
    case FARO_STOPPED:
        svc->target = FARO_STOPPED;
        return 1;
    case FARO_STARTING:
        /* Keep STARTING until the start completes, then stop (dinit's
         * "[   <<{ }]" display). The manager checks target after spawn. */
        svc->target = FARO_STOPPED;
        return 3;
    case FARO_STARTED:
        svc->state = FARO_STOPPING;
        svc->target = FARO_STOPPED;
        svc->generation++;
        return 0;
    case FARO_STOPPING:
        svc->target = FARO_STOPPED;
        return 2;
    }
    return -EINVAL;
}

void faro_service_on_spawned(struct faro_service *svc, pid_t pid)
{
    if (svc == NULL) {
        return;
    }
    svc->pid = pid;
    if (svc->type == FARO_TYPE_PROCESS && svc->state == FARO_STARTING) {
        svc->state = FARO_STARTED;
    }
    /* scripted services stay STARTING until their command completes */
}

void faro_service_on_exit(struct faro_service *svc, int status)
{
    int signaled;
    int signo;
    int code;

    if (svc == NULL) {
        return;
    }

    svc->pid = 0;
    svc->last_status = status;
    signaled = WIFSIGNALED(status) ? 1 : 0;
    signo = signaled ? WTERMSIG(status) : 0;
    code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    if (svc->state == FARO_STARTING) {
        /* Scripted start finished: success means STARTED, failure means the
         * start failed (failed flag, STOPPED). */
        if (!signaled && code == 0) {
            svc->state = FARO_STARTED;
            /* Do not overwrite a stop requested while the scripted start was
             * still running.  The caller sees state=STARTED, target=STOPPED
             * and has to tear the instance down instead of marking it started. */
            if (svc->target != FARO_STOPPED) {
                svc->target = FARO_STARTED;
            }
            svc->failed = 0;
        } else {
            svc->state = FARO_STOPPED;
            svc->failed = 1;
        }
        return;
    }

    svc->state = FARO_STOPPED;

    if (svc->target == FARO_STOPPED) {
        /* Intentional stop: not a failure. */
        svc->failed = 0;
        return;
    }

    if (signaled != 0) {
        /* SIGHUP/INT/TERM/USR1/USR2 count as deliberate. */
        if (signo == SIGHUP || signo == SIGINT || signo == SIGTERM ||
            signo == SIGUSR1 || signo == SIGUSR2) {
            svc->failed = 0;
        } else {
            svc->failed = 1;
        }
    } else {
        svc->failed = (code != 0) ? 1 : 0;
    }
}

int faro_service_is_active(const struct faro_service *svc)
{
    if (svc == NULL) {
        return 0;
    }
    return (svc->state == FARO_STARTED) ? 1 : 0;
}
