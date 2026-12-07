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

/* Faro has exactly one state-machine owner: Manager.  This C module only
 * describes service state and exposes pure predicates/names used by both the
 * manager and the control plane.  Do not add start/stop transitions here. */

int faro_service_is_active(const struct faro_service *svc);

const char *faro_state_name(enum faro_state state);

#ifdef __cplusplus
}
#endif

#endif /* FARO_SERVICE_H */
