/* Faro — child reaping.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/reap.h"

void faro_reap_children(faro_child_cb cb, void *user)
{
    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);

        if (pid > 0) {
            if (cb != NULL) {
                cb(pid, status, user);
            }
            continue;
        }
        if (pid == 0) {
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        return;
    }
}
