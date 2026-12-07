/* Faro test suite — C service state machine tests.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "faro/service.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

static int test_process_lifecycle(void)
{
    struct faro_service svc;

    CHECK(faro_service_request_start(NULL) == -EINVAL);
    CHECK(faro_service_request_stop(NULL) == -EINVAL);
    CHECK(faro_service_is_active(NULL) == 0);

    faro_service_init(&svc, "web", FARO_TYPE_PROCESS);
    CHECK(strcmp(svc.name, "web") == 0);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.target == FARO_STOPPED);
    CHECK(svc.generation == 1u);
    CHECK(faro_service_is_active(&svc) == 0);

    CHECK(faro_service_request_start(&svc) == 0);
    CHECK(svc.state == FARO_STARTING);
    CHECK(svc.target == FARO_STARTED);
    CHECK(svc.generation == 2u);

    faro_service_on_spawned(&svc, 1234);
    CHECK(svc.pid == 1234);
    CHECK(svc.state == FARO_STARTED);
    CHECK(faro_service_is_active(&svc) == 1);
    CHECK(faro_service_request_start(&svc) == 1);

    CHECK(faro_service_request_stop(&svc) == 0);
    CHECK(svc.state == FARO_STOPPING);
    CHECK(svc.target == FARO_STOPPED);
    CHECK(svc.generation == 3u);

    faro_service_on_exit(&svc, 0);
    CHECK(svc.pid == 0);
    CHECK(svc.last_status == 0);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.failed == 0);
    CHECK(faro_service_is_active(&svc) == 0);
    return 0;
}

static int test_scripted_lifecycle(void)
{
    struct faro_service svc;

    faro_service_init(&svc, "setup", FARO_TYPE_SCRIPTED);
    CHECK(faro_service_request_start(&svc) == 0);
    faro_service_on_spawned(&svc, 222);
    CHECK(svc.state == FARO_STARTING);

    faro_service_on_exit(&svc, 0);
    CHECK(svc.pid == 0);
    CHECK(svc.state == FARO_STARTED);
    CHECK(svc.target == FARO_STARTED);
    CHECK(svc.failed == 0);

    /* A stop request issued while the start script is still running must
     * survive its successful exit. */
    faro_service_init(&svc, "setup-stop", FARO_TYPE_SCRIPTED);
    CHECK(faro_service_request_start(&svc) == 0);
    faro_service_on_spawned(&svc, 224);
    CHECK(faro_service_request_stop(&svc) == 3);
    CHECK(svc.target == FARO_STOPPED);
    faro_service_on_exit(&svc, 0);
    CHECK(svc.state == FARO_STARTED);
    CHECK(svc.target == FARO_STOPPED);
    CHECK(svc.failed == 0);

    faro_service_init(&svc, "setup-fails", FARO_TYPE_SCRIPTED);
    CHECK(faro_service_request_start(&svc) == 0);
    faro_service_on_spawned(&svc, 223);
    faro_service_on_exit(&svc, 7 << 8);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.failed == 1);
    CHECK(svc.last_status == (7 << 8));
    return 0;
}

static int test_target_changes_and_failure_classification(void)
{
    struct faro_service svc;

    faro_service_init(&svc, "worker", FARO_TYPE_PROCESS);
    CHECK(faro_service_request_start(&svc) == 0);
    CHECK(faro_service_request_stop(&svc) == 3);
    CHECK(svc.state == FARO_STARTING);
    CHECK(svc.target == FARO_STOPPED);

    faro_service_on_spawned(&svc, 300);
    CHECK(svc.state == FARO_STARTED);
    faro_service_on_exit(&svc, 0);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.failed == 0);

    CHECK(faro_service_request_start(&svc) == 0);
    faro_service_on_spawned(&svc, 301);
    faro_service_on_exit(&svc, SIGTERM);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.failed == 0);

    CHECK(faro_service_request_start(&svc) == 0);
    faro_service_on_spawned(&svc, 302);
    faro_service_on_exit(&svc, SIGKILL);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.failed == 1);

    CHECK(faro_service_request_start(&svc) == 0);
    CHECK(svc.failed == 0);

    /* A SIGKILL that completes an explicit stop is not a failure.  The
     * target distinguishes an operator stop from an OOM kill. */
    faro_service_on_spawned(&svc, 303);
    CHECK(faro_service_request_stop(&svc) == 0);
    faro_service_on_exit(&svc, SIGKILL);
    CHECK(svc.state == FARO_STOPPED);
    CHECK(svc.target == FARO_STOPPED);
    CHECK(svc.failed == 0);
    return 0;
}

static int test_pinning_and_names(void)
{
    struct faro_service svc;
    char long_name[96];

    memset(long_name, 'x', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = '\0';

    faro_service_init(&svc, long_name, FARO_TYPE_PROCESS);
    CHECK(strlen(svc.name) == sizeof(svc.name) - 1);
    CHECK(svc.name[sizeof(svc.name) - 1] == '\0');

    svc.pinned = FARO_PIN_STOPPED;
    CHECK(faro_service_request_start(&svc) == -EPERM);
    CHECK(svc.state == FARO_STOPPED);

    svc.pinned = FARO_PIN_STARTED;
    CHECK(faro_service_request_start(&svc) == 0);
    CHECK(faro_service_request_stop(&svc) == -EPERM);
    CHECK(strcmp(faro_state_name(FARO_STOPPED), "STOPPED") == 0);
    CHECK(strcmp(faro_state_name(FARO_STARTING), "STARTING") == 0);
    CHECK(strcmp(faro_state_name(FARO_STARTED), "STARTED") == 0);
    CHECK(strcmp(faro_state_name(FARO_STOPPING), "STOPPING") == 0);
    CHECK(strcmp(faro_state_name((enum faro_state)99), "UNKNOWN") == 0);
    return 0;
}

int main(void)
{
    if (test_process_lifecycle() != 0 ||
        test_scripted_lifecycle() != 0 ||
        test_target_changes_and_failure_classification() != 0 ||
        test_pinning_and_names() != 0) {
        return 1;
    }
    puts("service state tests: PASS");
    return 0;
}
