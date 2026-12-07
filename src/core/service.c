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

int faro_service_is_active(const struct faro_service *svc)
{
    if (svc == NULL) {
        return 0;
    }
    return (svc->state == FARO_STARTED) ? 1 : 0;
}
