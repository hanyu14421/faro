/* Faro — PID 1 init and service supervisor.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_SERVICE_H
#define FARO_SERVICE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <sys/types.h>

/* Lifecycle follows dinit: four states only, "failed" is a flag and a reason,
 * never a fifth state. Target state and pin are orthogonal. */
enum faro_state {
    FARO_STOPPED = 0,
    FARO_STARTING,
    FARO_STARTED,
    FARO_STOPPING
};

enum faro_type {
    FARO_TYPE_PROCESS = 0,
    FARO_TYPE_SCRIPTED,
    FARO_TYPE_BGPROCESS,
    FARO_TYPE_TRIGGERED
};

/* Pins are orthogonal to target state, as in dinit: a service may be pinned
 * stopped, pinned started, or unpinned. */
enum faro_pin {
    FARO_PIN_NONE = 0,
    FARO_PIN_STOPPED = 1,
    FARO_PIN_STARTED = 2
};

struct faro_service {
    char name[64];
    enum faro_type type;
    enum faro_state state;
    enum faro_state target;
    int failed;          /* 0/1 */
    int pinned;          /* enum faro_pin */
    int last_status;     /* raw wait(2) status of the last exit */
    int restart_count;
    pid_t pid;
    uint64_t start_ns;
    unsigned generation;
};

void faro_service_init(struct faro_service *svc, const char *name,
                       enum faro_type type);

/* Return codes: 0 started/stopped now, 1 already in that state,
 * 2 in progress, 3 target changed, negative errno on refusal. */
int faro_service_request_start(struct faro_service *svc);
int faro_service_request_stop(struct faro_service *svc);

/* Called by the manager right after a successful fork/exec. */
void faro_service_on_spawned(struct faro_service *svc, pid_t pid);

/* Called on child exit. Fills *want_restart when the policy layer should
 * schedule a restart (the manager still applies its own policy and limits). */
void faro_service_on_exit(struct faro_service *svc, int status);

int faro_service_is_active(const struct faro_service *svc);

const char *faro_state_name(enum faro_state state);

#ifdef __cplusplus
}
#endif

#endif /* FARO_SERVICE_H */
