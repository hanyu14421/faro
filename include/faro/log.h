/* Faro — PID 1 init and service supervisor.
 * SPDX-License-Identifier: MIT
 */
#ifndef FARO_LOG_H
#define FARO_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

/* Minimal text logging for the manager itself and for per-unit output files.
 * The event loop stays single-writer: a unit file has exactly one writer. */

int faro_log_open(const char *path);                 /* O_APPEND fd, or -errno */
int faro_log_line(int fd, const char *level, const char *msg);
int faro_log_close(int fd);

#ifdef __cplusplus
}
#endif

#endif /* FARO_LOG_H */
