// Faro — early boot: precheck → execute → verify → record, for S0..S8.
// SPDX-License-Identifier: MIT
#include "boot/boot.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define STAGE_FILE "/run/faro/boot-stage"
#define FAIL_FILE "/run/faro/boot-failure.log"

static char g_err[256];

static void fail(const char *stage, const char *reason)
{
    snprintf(g_err, sizeof(g_err), "%s: %s: %s", stage, reason, strerror(errno));
}

// Reads /proc/self/mounts and reports whether `target` is a mount point.
static int is_mounted(const char *target)
{
    FILE *f = fopen("/proc/self/mounts", "re");
    if (f == NULL) {
        return 0;
    }
    char line[512];

    while (fgets(line, sizeof(line), f) != NULL) {
        char dev[256] = {0};
        char mnt[256] = {0};

        if (sscanf(line, "%255s %255s", dev, mnt) == 2 && strcmp(mnt, target) == 0) {
            fclose(f);
            return 1;
        }
    }
    fclose(f);
    return 0;
}

static int mkdir_p(const char *path, mode_t mode)
{
    if (mkdir(path, mode) == 0 || errno == EEXIST) {
        return 0;
    }
    return -1;
}

// One stage of "mount and prove it works".
typedef int (*stage_fn)(void);

static void record(const char *stage)
{
    if (access("/run", F_OK) != 0) {
        return;
    }
    (void)mkdir_p("/run/faro", 0755);
    FILE *f = fopen(STAGE_FILE, "ae");
    if (f == NULL) {
        return;
    }
    fprintf(f, "%s COMPLETE\n", stage);
    fclose(f);
}

static int stage_s0_console(void)
{
    int fd = open("/dev/console", O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (fd < 0 && errno == ENOENT) {
        return 0;  // no console device (container): nothing to do
    }
    if (fd < 0) {
        return -1;
    }
    if (dup2(fd, 0) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
        return -1;
    }
    if (fd > 2) {
        close(fd);
    }
    return 0;
}

static int stage_s1_proc(void)
{
    if (is_mounted("/proc")) {
        return access("/proc/self/stat", R_OK) == 0 ? 0 : -1;
    }
    if (mkdir_p("/proc", 0555) != 0) {
        return -1;
    }
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0) {
        return -1;
    }
    return access("/proc/self/stat", R_OK) == 0 ? 0 : -1;
}

static int stage_s2_sys(void)
{
    if (is_mounted("/sys")) {
        return access("/sys/kernel", R_OK) == 0 ? 0 : -1;
    }
    if (mkdir_p("/sys", 0555) != 0) {
        return -1;
    }
    if (mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0) {
        return -1;
    }
    return access("/sys/kernel", R_OK) == 0 ? 0 : -1;
}

static int stage_s3_dev(void)
{
    if (access("/dev/null", R_OK | W_OK) == 0) {
        return 0;
    }
    if (is_mounted("/dev")) {
        return -1;  // mounted but useless: report rather than remount over it
    }
    if (mkdir_p("/dev", 0755) != 0) {
        return -1;
    }
    if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, NULL) != 0) {
        return -1;
    }
    return access("/dev/null", R_OK | W_OK) == 0 ? 0 : -1;
}

static int stage_s4_run(void)
{
    if (!is_mounted("/run")) {
        if (mkdir_p("/run", 0755) != 0) {
            return -1;
        }
        if (mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=10%") != 0) {
            return -1;
        }
    }
    if (mkdir_p("/run/lock", 01777) != 0 || mkdir_p("/run/faro", 0755) != 0) {
        return -1;
    }
    return access("/run/faro", W_OK) == 0 ? 0 : -1;
}

static int make_root_rshared(void)
{
    if (mount(NULL, "/", NULL, MS_REC | MS_SHARED, NULL) == 0) {
        return 0;
    }
    /* A container or a restricted environment may refuse propagation
     * changes.  Root is still usable, so report it and continue. */
    fprintf(stderr, "faro: root rshared skipped: %s\n", strerror(errno));
    return 0;
}

static int stage_s5_root_rw(void)
{
    struct statvfs vfs;

    if (statvfs("/", &vfs) != 0) {
        return -1;
    }
    if ((vfs.f_flag & ST_RDONLY) != 0) {
        if (mount("/", "/", NULL, MS_REMOUNT, NULL) != 0) {
            return -1;
        }
        if (statvfs("/", &vfs) != 0 || (vfs.f_flag & ST_RDONLY) != 0) {
            errno = EROFS;
            return -1;
        }
    }
    return make_root_rshared();
}

static int valid_machine_id(const char *s)
{
    size_t n = strlen(s);

    if (n > 0 && s[n - 1] == '\n') {
        n--;
    }
    if (n != 32) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

static int stage_s6_machine_id(void)
{
    char buf[64] = {0};
    FILE *f = fopen("/etc/machine-id", "re");

    if (f != NULL) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        if (valid_machine_id(buf)) {
            return 0;
        }
    }
    unsigned char rnd[16];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    ssize_t got = read(fd, rnd, sizeof(rnd));
    close(fd);
    if (got != (ssize_t)sizeof(rnd)) {
        return -1;
    }
    char id[33];
    for (int i = 0; i < 16; i++) {
        snprintf(id + i * 2, 3, "%02x", rnd[i]);
    }
    FILE *out = fopen("/run/machine-id", "we");
    if (out == NULL) {
        return -1;
    }
    fprintf(out, "%s\n", id);
    if (fclose(out) != 0) {
        return -1;
    }
    return 0;
}

static int stage_s7_random_seed(void)
{
    unsigned char seed[32];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        return -1;
    }
    ssize_t got = read(fd, seed, sizeof(seed));
    close(fd);
    if (got != (ssize_t)sizeof(seed)) {
        return -1;
    }
    int out = open("/run/faro/random-seed", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (out < 0) {
        return -1;
    }
    if (write(out, seed, sizeof(seed)) != (ssize_t)sizeof(seed)) {
        close(out);
        return -1;
    }
    close(out);
    return 0;
}

static int stage_s8_hostname(void)
{
    char want[65] = {0};
    FILE *f = fopen("/etc/faro/hostname", "re");

    if (f == NULL) {
        return 0;  // nothing configured: keep the kernel default
    }
    if (fgets(want, sizeof(want), f) == NULL) {
        fclose(f);
        return 0;
    }
    fclose(f);
    size_t n = strlen(want);
    if (n > 0 && want[n - 1] == '\n') {
        want[n - 1] = '\0';
    }
    if (sethostname(want, strlen(want)) != 0) {
        return -1;
    }
    char got[65] = {0};
    if (gethostname(got, sizeof(got) - 1) != 0 || strcmp(got, want) != 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

struct stage {
    const char *id;
    const char *name;
    stage_fn fn;
    int skip_in_container;
};

static const struct stage k_stages[] = {
    {"S0", "console", stage_s0_console, 0},
    {"S1", "proc", stage_s1_proc, 0},
    {"S2", "sysfs", stage_s2_sys, 0},
    {"S3", "devtmpfs", stage_s3_dev, 0},
    {"S4", "runtime-dir", stage_s4_run, 0},
    {"S5", "root-rw", stage_s5_root_rw, 1},
    {"S6", "machine-id", stage_s6_machine_id, 0},
    {"S7", "random-seed", stage_s7_random_seed, 0},
    {"S8", "hostname", stage_s8_hostname, 1},
};

bool faro_boot_is_pid1(bool *verified)
{
    if (getpid() != 1) {
        return false;
    }
    char comm[64] = {0};
    FILE *f = fopen("/proc/1/comm", "re");

    if (f == NULL) {
        if (verified != NULL) {
            *verified = false;
        }
        return true;
    }
    if (fgets(comm, sizeof(comm), f) != NULL) {
        size_t n = strlen(comm);

        if (n > 0 && comm[n - 1] == '\n') {
            comm[n - 1] = '\0';
        }
        if (verified != NULL) {
            *verified = strcmp(comm, "faro") == 0;
        }
    }
    fclose(f);
    return true;
}

int faro_boot_run(bool in_container, char *err, size_t errlen)
{
    size_t n = sizeof(k_stages) / sizeof(k_stages[0]);

    for (size_t i = 0; i < n; i++) {
        const struct stage *st = &k_stages[i];

        if (in_container && st->skip_in_container) {
            continue;
        }
        if (st->fn() != 0) {
            fail(st->id, st->name);
            if (err != NULL && errlen > 0) {
                snprintf(err, errlen, "%s", g_err);
            }
            // Best-effort failure log, only possible once /run exists.
            FILE *log = fopen(FAIL_FILE, "ae");
            if (log != NULL) {
                fprintf(log, "%s\n", g_err);
                fclose(log);
            }
            fprintf(stderr, "faro: boot stage failed: %s\n", g_err);
            return 1;
        }
        record(st->id);
    }
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    return 0;
}
