/* Faro — text logging helpers.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "faro/log.h"

int faro_log_open(const char *path)
{
    int fd;

    if (path == NULL) {
        return -EINVAL;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        return -errno;
    }
    return fd;
}

int faro_log_close(int fd)
{
    if (fd < 0) {
        return 0;
    }
    return (close(fd) == 0) ? 0 : -errno;
}

int faro_log_line(int fd, const char *level, const char *msg)
{
    char buf[1024];
    struct tm tm_now;
    struct timespec ts;
    size_t len;

    if (fd < 0 || level == NULL || msg == NULL) {
        return -EINVAL;
    }
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return -errno;
    }
    if (localtime_r(&ts.tv_sec, &tm_now) == NULL) {
        return -EIO;
    }

    len = strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm_now);
    if (len == 0u) {
        return -EIO;
    }

    {
        int n = snprintf(buf + len, sizeof(buf) - len, ".%03ld [%s] %s\n",
                         ts.tv_nsec / 1000000L, level, msg);

        if (n < 0) {
            return -EIO;
        }
        if ((size_t)n >= sizeof(buf) - len) {
            n = (int)(sizeof(buf) - len - 1);
            buf[len + (size_t)n] = '\0';
        }
        len += (size_t)n;
    }

    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EIO;
        }
        off += (size_t)n;
    }
    return 0;
}
