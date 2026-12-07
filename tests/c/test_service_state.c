/* Faro test suite — service descriptor and pure state helpers.
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "faro/service.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

static int test_descriptor_and_predicates(void)
{
    struct faro_service svc;
    char long_name[96];

    CHECK(faro_service_is_active(NULL) == 0);
    faro_service_init(&svc, "web", FARO_TYPE_PROCESS);
    CHECK(strcmp(svc.name, "web") == 0);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.target == FARO_STOPPED);
    CHECK(svc.generation == 1u);
    CHECK(faro_service_is_active(&svc) == 0);

    svc.state = FARO_STARTED;
    CHECK(faro_service_is_active(&svc) == 1);
    svc.state = FARO_STARTING;
    CHECK(faro_service_is_active(&svc) == 0);
    svc.state = FARO_STOPPING;
    CHECK(faro_service_is_active(&svc) == 0);

    memset(long_name, 'x', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = '\0';
    faro_service_init(&svc, long_name, FARO_TYPE_SCRIPTED);
    CHECK(strlen(svc.name) == sizeof(svc.name) - 1);
    CHECK(svc.name[sizeof(svc.name) - 1] == '\0');
    CHECK(svc.type == FARO_TYPE_SCRIPTED);
    return 0;
}

static int test_state_names(void)
{
    CHECK(strcmp(faro_state_name(FARO_STOPPED), "STOPPED") == 0);
    CHECK(strcmp(faro_state_name(FARO_STARTING), "STARTING") == 0);
    CHECK(strcmp(faro_state_name(FARO_STARTED), "STARTED") == 0);
    CHECK(strcmp(faro_state_name(FARO_STOPPING), "STOPPING") == 0);
    CHECK(strcmp(faro_state_name((enum faro_state)99), "UNKNOWN") == 0);
    return 0;
}

int main(void)
{
    if (test_descriptor_and_predicates() != 0 || test_state_names() != 0) {
        return 1;
    }
    puts("service descriptor tests: PASS");
    return 0;
}
