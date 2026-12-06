// Faro — early boot: precheck → execute → verify → record, for S0..S8.
// SPDX-License-Identifier: MIT
#include "boot/boot.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define STAGE_FILE "/run/faro/boot-stage"
#define FAIL_FILE "/run/faro/boot-failure.log"
#if defined(__GNUC__) && !defined(__clang__)
/* GCC -fanalyzer reports the intentional dup2() targets (and the source fd
 * closed immediately afterwards) as leaked descriptors.  Those fds become
 * the child's stdin/stdout/stderr and must stay open across exec.  GCC 13
 * renamed the warning from analyzer-file-leak to analyzer-fd-leak. */
#pragma GCC diagnostic ignored "-Wanalyzer-file-leak"
#if __GNUC__ >= 13
#pragma GCC diagnostic ignored "-Wanalyzer-fd-leak"
#endif
#endif

static char g_err[256];
static char g_early_stage_log[256];

static void fail(const char *stage, const char *reason)
{
    snprintf(g_err, sizeof(g_err), "%s: %s: %s", stage, reason, strerror(errno));
}

/* Compare one /proc/mounts escaped field with an unescaped target. */
static int mount_field_matches(const char *field, const char *target)
{
    size_t i = 0, j = 0;

    while (field[i] != '\0' && !isspace((unsigned char)field[i])) {
        int value = (unsigned char)field[i];

        if (field[i] == '\\' && field[i + 1] != '\0' &&
            field[i + 2] != '\0' && field[i + 3] != '\0' &&
            field[i + 1] >= '0' && field[i + 1] <= '7' &&
            field[i + 2] >= '0' && field[i + 2] <= '7' &&
            field[i + 3] >= '0' && field[i + 3] <= '7') {
            value = (field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8 +
                    (field[i + 3] - '0');
            i += 4;
        } else {
            i++;
        }
        if (target[j] != (char)value) {
            return 0;
        }
        j++;
    }
    return target[j] == '\0';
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
        const char *p = line;

        while (*p != '\0' && !isspace((unsigned char)*p)) {
            p++;
        }
        while (isspace((unsigned char)*p)) {
            p++;
        }
        if (mount_field_matches(p, target)) {
            fclose(f);
            return 1;
        }
    }
    fclose(f);
    return 0;
}
static int mkdir_p(const char *path, mode_t mode)
{
    if (mkdir(path, mode) == 0) {
        return 0;
    }
    if (errno != EEXIST) {
        return -1;
    }
    struct stat st;

    if (stat(path, &st) != 0) {
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

// One stage of "mount and prove it works".
typedef int (*stage_fn)(void);

static void append_stage_record(const char *stage)
{
    size_t used = strlen(g_early_stage_log);
    if (used < sizeof(g_early_stage_log)) {
        snprintf(g_early_stage_log + used,
                 sizeof(g_early_stage_log) - used, "%s COMPLETE\n", stage);
    }
}

/* Write the pending records.  Keep them in memory unless the whole write
 * succeeds, so a failed boot-stage update can be retried by a later record. */
static int flush_stage_records(void)
{
    if (mkdir_p("/run/faro", 0755) != 0) {
        return -1;
    }
    FILE *f = fopen(STAGE_FILE, "ae");
    if (f == NULL) {
        return -1;
    }
    int ok = fputs(g_early_stage_log, f) >= 0;
    if (fclose(f) != 0) {
        ok = 0;
    }
    if (!ok) {
        return -1;
    }
    g_early_stage_log[0] = '\0';
    return 0;
}

static void record(const char *stage)
{
    append_stage_record(stage);
    if (!is_mounted("/run")) {
        /* S0-S3 run before the runtime directory exists.  Keep their records
         * in memory and flush them once /run is available, so the on-disk
         * record really covers every completed stage. */
        return;
    }
    (void)flush_stage_records();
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
        if (fd > 2) {
            close(fd);
        }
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

static int read_root_mount(char *dev, size_t devlen, char *fstype, size_t fstypelen)
{
    FILE *f = fopen("/proc/self/mounts", "re");
    char line[512];

    if (f == NULL) {
        return -1;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char d[256] = {0};
        char mnt[256] = {0};
        char t[64] = {0};

        if (sscanf(line, "%255s %255s %63s %*s %*s %*s", d, mnt, t) != 3) {
            continue;
        }
        if (strcmp(mnt, "/") != 0) {
            continue;
        }
        snprintf(dev, devlen, "%s", d);
        snprintf(fstype, fstypelen, "%s", t);
        fclose(f);
        return 0;
    }
    fclose(f);
    return -1;
}

static int root_fstype_is_meta(const char *fstype)
{
    return strcmp(fstype, "overlay") == 0 || strcmp(fstype, "squashfs") == 0;
}

static int root_fstab_passno(void)
{
    FILE *f = fopen("/etc/fstab", "re");
    char line[512];

    if (f == NULL) {
        return 1;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char dev[256] = {0};
        char mnt[256] = {0};
        char type[64] = {0};
        char opts[256] = {0};
        int dump = 0;
        int passno = 0;
        int n;

        if (line[0] == '#') {
            continue;
        }
        n = sscanf(line, "%255s %255s %63s %255s %d %d",
                   dev, mnt, type, opts, &dump, &passno);
        if (n >= 2 && strcmp(mnt, "/") == 0) {
            fclose(f);
            return n >= 6 && passno == 0 ? 0 : 1;
        }
    }
    fclose(f);
    return 1;
}

/* 0 = run fsck, 1 = skip by kernel command line, -1 = read error. */
static int fsck_settings(int *force, const char **repair)
{
    FILE *f = fopen("/proc/cmdline", "re");
    char buf[512] = {0};

    *force = 0;
    *repair = "-a";
    if (f == NULL) {
        return -1;
    }
    if (fgets(buf, sizeof(buf), f) == NULL) {
        fclose(f);
        return 0;
    }
    fclose(f);

    char *save = NULL;
    for (char *tok = strtok_r(buf, " \t\n", &save); tok != NULL;
         tok = strtok_r(NULL, " \t\n", &save)) {
        if (strcmp(tok, "fastboot") == 0 || strcmp(tok, "fsck.mode=skip") == 0) {
            return 1;
        }
        if (strcmp(tok, "forcefsck") == 0 || strcmp(tok, "fsck.mode=force") == 0) {
            *force = 1;
        } else if (strcmp(tok, "fsckfix") == 0 || strcmp(tok, "fsck.repair=yes") == 0) {
            *repair = "-y";
        } else if (strcmp(tok, "fsck.repair=no") == 0) {
            *repair = "-n";
        }
    }
    return 0;
}

static int run_root_fsck(const char *dev, const char *fstype, int force, const char *repair)
{
    char fsck[64] = {0};
    char checker[64];
    char arg_c[] = "-C";
    char arg_f[] = "-f";
    char arg_t[] = "-t";
    char repair_buf[3];
    char type_buf[64];
    char dev_buf[256];
    int checker_ok;

    if (access("/sbin/fsck", X_OK) == 0) {
        snprintf(fsck, sizeof(fsck), "%s", "/sbin/fsck");
    } else if (access("/usr/sbin/fsck", X_OK) == 0) {
        snprintf(fsck, sizeof(fsck), "%s", "/usr/sbin/fsck");
    } else {
        return 0;
    }
    snprintf(checker, sizeof(checker), "/sbin/fsck.%s", fstype);
    checker_ok = access(checker, X_OK) == 0;
    if (!checker_ok) {
        snprintf(checker, sizeof(checker), "/usr/sbin/fsck.%s", fstype);
        checker_ok = access(checker, X_OK) == 0;
    }
    if (!checker_ok) {
        return 0;
    }
    snprintf(repair_buf, sizeof(repair_buf), "%s", repair);
    snprintf(type_buf, sizeof(type_buf), "%s", fstype);
    snprintf(dev_buf, sizeof(dev_buf), "%s", dev);

    char *argv[10];
    int n = 0;
    argv[n++] = fsck;
    argv[n++] = arg_c;
    if (force) {
        argv[n++] = arg_f;
    }
    argv[n++] = repair_buf;
    argv[n++] = arg_t;
    argv[n++] = type_buf;
    argv[n++] = dev_buf;
    argv[n] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execv(fsck, argv);
        _exit(127);
    }

    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        errno = EIO;
        return -1;
    }
    if (!WIFEXITED(status)) {
        fprintf(stderr, "faro: root fsck terminated abnormally\n");
        errno = EIO;
        return -1;
    }
    int code = WEXITSTATUS(status);
    if (code == 0) {
        return 0;
    }
    if (code == 1) {
        fprintf(stderr, "faro: root fsck repaired filesystem, continuing\n");
        return 0;
    }
    if (code == 2) {
        fprintf(stderr, "faro: root fsck requires a reboot (status 2)\n");
        errno = EIO;
        return -1;
    }
    if (code == 4) {
        fprintf(stderr, "faro: root fsck could not repair the filesystem (status 4)\n");
        errno = EIO;
        return -1;
    }
    if (code == 127) {
        errno = ENOENT;
        return -1;
    }
    /* 8=operational error, 16=usage, 32=cancelled, 128=shared-library
     * failure, and any future fsck exit code: do not treat an unknown
     * failure as a clean root. */
    fprintf(stderr, "faro: root fsck failed with status %d\n", code);
    errno = EIO;
    return -1;
}

static int stage_s5_root_ro(void)
{
    char dev[256] = {0};
    char fstype[64] = {0};
    struct statvfs vfs;

    if (read_root_mount(dev, sizeof(dev), fstype, sizeof(fstype)) != 0) {
        return -1;
    }
    if (root_fstype_is_meta(fstype)) {
        return 0;
    }
    if (strcmp(fstype, "rootfs") != 0) {
        if (statvfs("/", &vfs) != 0) {
            return -1;
        }
        if ((vfs.f_flag & ST_RDONLY) == 0) {
            if (mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) != 0) {
                return -1;
            }
            if (statvfs("/", &vfs) != 0 || (vfs.f_flag & ST_RDONLY) == 0) {
                errno = EBUSY;
                return -1;
            }
        }
    }
    return make_root_rshared();
}

static int stage_s5_fsck_root(void)
{
    char dev[256] = {0};
    char fstype[64] = {0};
    const char *repair = "-a";
    int force = 0;

    if (read_root_mount(dev, sizeof(dev), fstype, sizeof(fstype)) != 0) {
        return -1;
    }
    if (root_fstype_is_meta(fstype) || strcmp(fstype, "rootfs") == 0) {
        return 0;
    }
    if (root_fstab_passno() == 0) {
        return 0;
    }
    if (strncmp(dev, "/dev/", 5) != 0) {
        return 0;
    }
    struct stat st;
    if (stat(dev, &st) != 0 || !S_ISBLK(st.st_mode)) {
        return 0;
    }
    int skip = fsck_settings(&force, &repair);
    if (skip == 1) {
        return 0;
    }
    if (skip < 0) {
        return -1;
    }
    return run_root_fsck(dev, fstype, force, repair);
}

static int stage_s5_root_rw(void)
{
    char dev[256] = {0};
    char fstype[64] = {0};
    struct statvfs vfs;

    if (read_root_mount(dev, sizeof(dev), fstype, sizeof(fstype)) != 0) {
        return -1;
    }
    if (root_fstype_is_meta(fstype) || strcmp(fstype, "rootfs") == 0) {
        return 0;
    }
    if (statvfs("/", &vfs) != 0) {
        return -1;
    }
    if ((vfs.f_flag & ST_RDONLY) != 0) {
        if (mount(NULL, "/", NULL, MS_REMOUNT, NULL) != 0) {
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
    {"S5", "root-ro", stage_s5_root_ro, 1},
    {"S5.1", "fsck-root", stage_s5_fsck_root, 1},
    {"S5.2", "root-rw", stage_s5_root_rw, 1},
    {"S6", "machine-id", stage_s6_machine_id, 0},
    {"S7", "random-seed", stage_s7_random_seed, 0},
    {"S8", "hostname", stage_s8_hostname, 1},
};


int faro_boot_run(bool in_container, char *err, size_t errlen)
{
    size_t n = sizeof(k_stages) / sizeof(k_stages[0]);

    /* One boot run owns one set of stage records.  Do not let a previous
     * invocation (tests, or a future re-exec) leak stale stage lines. */
    g_early_stage_log[0] = '\0';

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
