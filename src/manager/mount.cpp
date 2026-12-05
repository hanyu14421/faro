// Faro — mount units and /etc/fstab import.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <signal.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "faro/loop.h"
#include "faro/spawn.h"
#include "manager/device.hpp"

namespace faro {
namespace {

bool is_mount_point(const std::string &where)
{
    std::ifstream in("/proc/self/mounts");
    std::string line;

    if (!in) {
        return false;
    }
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string dev;
        std::string point;

        if (!(ss >> dev >> point)) {
            continue;
        }
        /* /proc/self/mounts escapes space and tab as octal sequences. */
        std::string decoded;
        for (size_t i = 0; i < point.size(); i++) {
            if (point[i] == '\\' && i + 3 < point.size()) {
                int v = 0;
                bool ok = true;
                for (size_t k = 1; k <= 3; k++) {
                    char c = point[i + k];
                    if (c < '0' || c > '7') {
                        ok = false;
                        break;
                    }
                    v = v * 8 + (c - '0');
                }
                if (ok) {
                    decoded.push_back(static_cast<char>(v));
                    i += 3;
                    continue;
                }
            }
            decoded.push_back(point[i]);
        }
        if (decoded == where) {
            return true;
        }
    }
    return false;
}

int mkdir_p(const std::string &path)
{
    if (path.empty() || path == "/") {
        return 0;
    }
    size_t slash = path.find('/', 1);

    while (slash != std::string::npos) {
        std::string part = path.substr(0, slash);

        if (mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) {
            return -1;
        }
        slash = path.find('/', slash + 1);
    }
    if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

std::vector<std::string> split_commas(const std::string &s)
{
    std::vector<std::string> out;
    std::string cur;

    for (char c : s) {
        if (c == ',') {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        out.push_back(cur);
    }
    return out;
}

bool starts_with(const std::string &s, const char *p)
{
    return s.compare(0, std::strlen(p), p) == 0;
}

bool has_option(const std::string &options, const char *name)
{
    for (const std::string &opt : split_commas(options)) {
        if (opt == name) {
            return true;
        }
    }
    return false;
}

/* Filesystem types that cannot be mounted before the network is up.  This is
 * the localmount/netmount split from the dinit/OpenRC boot graph. */
bool is_network_fstype(const std::string &fstype)
{
    static const char *const k_network_fs[] = {
        "9p", "afs", "ceph", "cifs", "davfs", "glusterfs", "ncpfs",
        "nfs", "nfs4", "smb3", "smbfs", "fuse.sshfs",
    };

    for (size_t i = 0; i < sizeof(k_network_fs) / sizeof(k_network_fs[0]); i++) {
        if (fstype == k_network_fs[i]) {
            return true;
        }
    }
    return false;
}

/* Options that change mount flags/data.  Boot policy words are ignored so a
 * root entry of just "defaults" does not cause a pointless remount. */
bool has_remount_options(const std::string &options)
{
    for (const std::string &opt : split_commas(options)) {
        if (opt.empty() || opt == "defaults" || opt == "auto" || opt == "noauto" ||
            opt == "nofail" || opt == "user" || opt == "nouser" || opt == "owner" ||
            opt == "group" || opt == "users" || opt == "_netdev" ||
            starts_with(opt, "faro-mount-critical") ||
            starts_with(opt, "faro-mount-failure") || starts_with(opt, "x-systemd.")) {
            continue;
        }
        return true;
    }
    return false;
}

struct MountArgs {
    unsigned long flags = 0;
    std::string data;
};

bool parse_mount_options(const std::string &options, MountArgs &args)
{
    for (const std::string &opt : split_commas(options)) {
        if (opt.empty()) {
            continue;
        }
        if (opt == "defaults" || opt == "auto" || opt == "noauto" || opt == "nofail" ||
            opt == "user" || opt == "nouser" || opt == "owner" || opt == "group" ||
            opt == "users" || opt == "_netdev" || starts_with(opt, "faro-mount-critical") ||
            starts_with(opt, "faro-mount-failure") || starts_with(opt, "x-systemd.")) {
            continue;
        }
        if (opt == "ro") {
            args.flags |= MS_RDONLY;
        } else if (opt == "rw") {
            args.flags &= ~static_cast<unsigned long>(MS_RDONLY);
        } else if (opt == "suid") {
            args.flags &= ~static_cast<unsigned long>(MS_NOSUID);
        } else if (opt == "nosuid") {
            args.flags |= MS_NOSUID;
        } else if (opt == "dev") {
            args.flags &= ~static_cast<unsigned long>(MS_NODEV);
        } else if (opt == "nodev") {
            args.flags |= MS_NODEV;
        } else if (opt == "exec") {
            args.flags &= ~static_cast<unsigned long>(MS_NOEXEC);
        } else if (opt == "noexec") {
            args.flags |= MS_NOEXEC;
        } else if (opt == "sync") {
            args.flags |= MS_SYNCHRONOUS;
        } else if (opt == "async") {
            args.flags &= ~static_cast<unsigned long>(MS_SYNCHRONOUS);
        } else if (opt == "dirsync") {
            args.flags |= MS_DIRSYNC;
        } else if (opt == "remount") {
            args.flags |= MS_REMOUNT;
        } else if (opt == "mand") {
            args.flags |= MS_MANDLOCK;
        } else if (opt == "nomand") {
            args.flags &= ~static_cast<unsigned long>(MS_MANDLOCK);
        } else if (opt == "atime") {
            args.flags &= ~(static_cast<unsigned long>(MS_NOATIME) |
                            static_cast<unsigned long>(MS_NODIRATIME));
        } else if (opt == "noatime") {
            args.flags |= MS_NOATIME;
        } else if (opt == "nodiratime") {
            args.flags |= MS_NODIRATIME;
        } else if (opt == "relatime") {
            args.flags |= MS_RELATIME;
        } else if (opt == "strictatime") {
            args.flags |= MS_STRICTATIME;
        } else if (opt == "lazytime") {
            args.flags |= MS_LAZYTIME;
        } else if (opt == "bind") {
            args.flags |= MS_BIND;
        } else if (opt == "rbind") {
            args.flags |= MS_BIND | MS_REC;
        } else if (opt == "rec") {
            args.flags |= MS_REC;
        } else if (opt == "silent") {
            args.flags |= MS_SILENT;
        } else if (opt == "move") {
            args.flags |= MS_MOVE;
        } else {
            if (!args.data.empty()) {
                args.data.push_back(',');
            }
            args.data += opt;
        }
    }
    return true;
}

int do_mount(const MountSpec &spec)
{
    std::string source;
    std::string error;
    int attempts = spec.device_wait_sec > 0 ? spec.device_wait_sec * 10 : 0;
    int rc;

    for (;;) {
        rc = resolve_device_spec(spec.what, source, error);
        if (rc == 0 || rc != ENOENT || attempts <= 0) {
            break;
        }
        attempts--;
        struct timespec pause{0, 100 * 1000 * 1000};

        (void)nanosleep(&pause, nullptr);
    }
    if (rc != 0) {
        return rc;
    }
    if (is_mount_point(spec.where)) {
        return 0;
    }
    if (mkdir_p(spec.where) != 0) {
        return errno;
    }
    MountArgs args;

    parse_mount_options(spec.options, args);
    const char *fstype = spec.fstype.empty() ? nullptr : spec.fstype.c_str();
    const char *data = args.data.empty() ? nullptr : args.data.c_str();
    const char *what = source.c_str();

    if (mount(what, spec.where.c_str(), fstype, args.flags, data) != 0) {
        return errno;
    }
    return 0;
}

/* systemd-style escaping: /mnt/data -> mnt-data.mount, /mnt/my-data ->
 * mnt-my\x2ddata.mount.  This keeps generated names stable and collision-free. */
std::string escape_mount_name(const std::string &where)
{
    std::string out;

    size_t i = (where.size() > 1 && where[0] == '/') ? 1 : 0;

    for (; i < where.size(); i++) {
        unsigned char c = static_cast<unsigned char>(where[i]);

        if (c == '/') {
            out.push_back('-');
        } else if (c == '-' || c == '\\') {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02x", c);
            out += buf;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02x", c);
            out += buf;
        }
    }
    if (out.empty()) {
        out = "-";
    }
    return out;
}

std::string decode_fstab_field(const std::string &s)
{
    std::string out;

    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 3 < s.size()) {
            int v = 0;
            bool ok = true;
            for (size_t k = 1; k <= 3; k++) {
                char c = s[i + k];
                if (c < '0' || c > '7') {
                    ok = false;
                    break;
                }
                v = v * 8 + (c - '0');
            }
            if (ok) {
                out.push_back(static_cast<char>(v));
                i += 3;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

/* Split an fstab line on unescaped whitespace. */
std::vector<std::string> fstab_fields(const std::string &line)
{
    std::vector<std::string> out;
    std::string cur;
    bool escaped = false;

    for (char c : line) {
        if (escaped) {
            cur.push_back('\\');
            cur.push_back(c);
            escaped = false;
            continue;
        }
        if (c == '\\') {
            escaped = true;
            continue;
        }
        if (c == ' ' || c == '\t') {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        out.push_back(cur);
    }
    return out;
}

}  // namespace

/* Apply the fstab root entry after S5 has made / writable.  The kernel already
 * mounted /, so this is a remount: source is ignored, and only flags/data
 * options matter.  Non-PID1 supervisors skip this to avoid touching a host
 * filesystem when --fstab is used explicitly. */
void Manager::remount_root()
{
    if (root_remount_attempted_ || !root_fstab_valid_) {
        return;
    }
    root_remount_attempted_ = true;
    if (!root_fstab_.auto_start) {
        note("INFO", "root fstab entry skipped: noauto");
        return;
    }
    if (!has_remount_options(root_fstab_.options)) {
        note("INFO", "root fstab entry has no remount options");
        return;
    }
    if (getpid() != 1) {
        note("WARN", "root fstab options ignored: not PID 1");
        return;
    }
    MountArgs args;

    parse_mount_options(root_fstab_.options, args);
    args.flags |= MS_REMOUNT;
    const char *data = args.data.empty() ? nullptr : args.data.c_str();

    if (mount(nullptr, "/", nullptr, args.flags, data) != 0) {
        int rc = errno;

        note("ERR", "root remount with fstab options failed: " + std::string(std::strerror(rc)));
        return;
    }
    note("INFO", "root remounted with fstab options: " + root_fstab_.options);
}

namespace detail {

struct MountTag {
    Manager *mgr = nullptr;
    uint64_t unit_id = 0;
};

void mount_status_cb(int fd, unsigned revents, void *user)
{
    MountTag *tag = static_cast<MountTag *>(user);
    int rc = EIO;
    int value = 0;
    ssize_t n;

    (void)revents;
    do {
        n = read(fd, &value, sizeof(value));
    } while (n < 0 && errno == EINTR);
    if (n == static_cast<ssize_t>(sizeof(value))) {
        rc = value;
    }
    if (tag != nullptr && tag->mgr != nullptr) {
        tag->mgr->handle_mount_result(tag->unit_id, rc);
    }
    delete tag;
}

void mount_timeout_cb(void *user)
{
    MountTag *tag = static_cast<MountTag *>(user);

    if (tag != nullptr && tag->mgr != nullptr) {
        tag->mgr->handle_mount_timeout(tag->unit_id);
    }
    delete tag;
}

}  // namespace detail

int Manager::start_mount(int idx)
{
    Unit &u = units_[idx];

    if (u.svc.state != FARO_STOPPED) {
        return 0;
    }
    if (u.mount_pid > 0 || u.mount_orphan) {
        note("WARN", "unit " + std::string(u.svc.name) +
                         ": previous mount helper is still being reaped");
        return -1;
    }
    u.svc.state = FARO_STARTING;
    u.svc.target = FARO_STARTED;
    u.svc.failed = 0;
    u.stage = Stage::None;
    if (is_mount_point(u.file.mount.where)) {
        u.svc.state = FARO_STARTED;
        u.svc.pid = 0;
        return 0;
    }
    int pfd[2];

    if (pipe2(pfd, O_CLOEXEC) != 0) {
        fail_start(idx, "cannot create mount status pipe: " + std::string(std::strerror(errno)));
        return -1;
    }
    pid_t pid = fork();

    if (pid == 0) {
        int rc;

        close(pfd[0]);
        sigset_t none;
        sigemptyset(&none);
        (void)sigprocmask(SIG_SETMASK, &none, nullptr);
        rc = do_mount(u.file.mount);
        do {
            ssize_t n = write(pfd[1], &rc, sizeof(rc));
            if (n >= 0) {
                break;
            }
            if (errno != EINTR) {
                break;
            }
        } while (true);
        _exit(0);
    }
    close(pfd[1]);
    if (pid < 0) {
        int rc = errno;

        close(pfd[0]);
        fail_start(idx, "cannot fork mount helper: " + std::string(std::strerror(rc)));
        return -1;
    }
    u.mount_fd = pfd[0];
    u.mount_pid = pid;
    detail::MountTag *fd_tag = new detail::MountTag{this, u.id};

    if (faro_loop_add_fd(loop_, u.mount_fd, FARO_EV_READ, detail::mount_status_cb, fd_tag) < 0) {
        delete fd_tag;
        cancel_mount_helper(idx);
        fail_start(idx, "cannot watch mount helper");
        return -1;
    }
    if (u.file.mount.timeout_sec > 0) {
        detail::MountTag *timer_tag = new detail::MountTag{this, u.id};
        uint64_t delay = static_cast<uint64_t>(u.file.mount.timeout_sec) * 1000000000ull;

        u.mount_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay,
                                           detail::mount_timeout_cb, timer_tag);
        if (u.mount_timer < 0) {
            delete timer_tag;
        }
    }
    return 0;
}

void Manager::cancel_mount_helper(int idx)
{
    Unit &u = units_[idx];

    if (u.mount_fd >= 0) {
        (void)faro_loop_del_fd(loop_, u.mount_fd);
        close(u.mount_fd);
        u.mount_fd = -1;
    }
    if (u.mount_timer >= 0) {
        detail::MountTag *tag =
            static_cast<detail::MountTag *>(faro_loop_cancel_timer(loop_, u.mount_timer));

        delete tag;
        u.mount_timer = -1;
    }
    if (u.mount_pid > 0) {
        /* SIGKILL does not abort an uninterruptible mount(2).  Keep the pid
         * and reopen cleanup when the child is finally reaped. */
        (void)kill(u.mount_pid, SIGKILL);
        u.mount_orphan = true;
    }
}

void Manager::handle_mount_result(uint64_t unit_id, int rc)
{
    int idx = index_of_id(unit_id);

    if (idx < 0) {
        return;
    }
    Unit &u = units_[idx];

    u.mount_pid = 0;
    if (u.mount_fd >= 0) {
        (void)faro_loop_del_fd(loop_, u.mount_fd);
        close(u.mount_fd);
        u.mount_fd = -1;
    }
    if (u.mount_timer >= 0) {
        detail::MountTag *tag =
            static_cast<detail::MountTag *>(faro_loop_cancel_timer(loop_, u.mount_timer));

        delete tag;
        u.mount_timer = -1;
    }
    if (rc == 0) {
        if (u.svc.target == FARO_STOPPED) {
            /* The mount succeeded after stop was requested.  Reuse the normal
             * stop path so umount2 failures are not hidden. */
            u.svc.state = FARO_STARTED;
            u.svc.failed = 0;
            stop_mount(idx);
            return;
        }
        u.svc.state = FARO_STARTED;
        u.svc.failed = 0;
        u.svc.pid = 0;
        return;
    }
    fail_start(idx, "mount failed: " + std::string(std::strerror(rc)));
}

void Manager::handle_mount_timeout(uint64_t unit_id)
{
    int idx = index_of_id(unit_id);

    if (idx < 0) {
        return;
    }
    Unit &u = units_[idx];

    /* This callback owns the timer tag; stop cancel_mount_helper() from
     * deleting it a second time.  The timer slot has already fired. */
    u.mount_timer = -1;

    /* Keep the helper pid: after SIGKILL it may still return from mount(2)
     * and leave a mounted filesystem behind.  cleanup_mount_orphan() will
     * unmount it when the child is reaped. */
    cancel_mount_helper(idx);
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 1;
    u.svc.target = FARO_STOPPED;
    u.svc.last_status = 1;
    note("ERR", "unit " + std::string(u.svc.name) + " mount timed out");
}

void Manager::cleanup_mount_orphan(int idx)
{
    Unit &u = units_[idx];

    u.mount_pid = 0;
    if (!u.mount_orphan) {
        return;
    }
    u.mount_orphan = false;
    if (is_mount_point(u.file.mount.where)) {
        int flags = u.file.mount.lazy ? MNT_DETACH : 0;
        int rc = umount2(u.file.mount.where.c_str(), flags);

        if (rc != 0) {
            rc = errno;
            if (rc == EINVAL) {
                rc = 0;
            } else if (shutting_down_ && rc == EBUSY &&
                       umount2(u.file.mount.where.c_str(), MNT_DETACH) == 0) {
                rc = 0;
            }
        }
        if (rc != 0) {
            note("ERR", "late mount " + std::string(u.svc.name) +
                            " could not be removed: " + std::strerror(rc));
            u.svc.state = FARO_STARTED;
            u.svc.failed = 1;
            u.svc.target = FARO_STOPPED;
            return;
        }
        note("INFO", "late mount " + std::string(u.svc.name) + " removed");
    }
    if (u.svc.state != FARO_STOPPED) {
        u.svc.state = FARO_STOPPED;
    }
    release_dependencies(idx);
}

void Manager::stop_mount(int idx)
{
    Unit &u = units_[idx];

    u.svc.target = FARO_STOPPED;
    if (u.svc.state == FARO_STOPPED) {
        /* A mount that was only pulled in and never actually mounted still
         * owns its implicit parent dependency; release it here. */
        release_dependencies(idx);
        return;
    }
    if (u.svc.state == FARO_STARTING) {
        if (u.mount_pid > 0) {
            cancel_mount_helper(idx);
            u.svc.state = FARO_STOPPING;
            return;
        }
        u.svc.state = FARO_STOPPED;
        u.svc.failed = 0;
        release_dependencies(idx);
        return;
    }
    int flags = u.file.mount.lazy ? MNT_DETACH : 0;

    if (!is_mount_point(u.file.mount.where)) {
        /* Raced with another unmount: the target is already gone. */
        u.svc.state = FARO_STOPPED;
        u.svc.failed = 0;
        u.svc.pid = 0;
        u.stage = Stage::None;
        release_dependencies(idx);
        return;
    }
    if (umount2(u.file.mount.where.c_str(), flags) != 0) {
        int rc = errno;

        if (rc == EINVAL) {
            /* Not a mount point (any more). */
            rc = 0;
        } else if (shutting_down_ && rc == EBUSY) {
            /* During shutdown an occupied mount must not block the machine
             * forever.  Lazy detach is safe: the mount lives until the last
             * user closes it, but the namespace no longer pins it at this
             * path.  Respect the result: a failed detach means the mount is
             * still there. */
            if (umount2(u.file.mount.where.c_str(), MNT_DETACH) == 0) {
                note("INFO", "unit " + std::string(u.svc.name) +
                                 ": lazily detached during shutdown");
                rc = 0;
            } else {
                rc = errno;
            }
        }
        if (rc != 0) {
            note("ERR", "umount " + std::string(u.svc.name) + " failed: " +
                            std::strerror(rc));
            if (shutting_down_) {
                /* Explicit shutdown policy: after a normal unmount and a lazy
                 * detach both fail, keep the kernel object but do not wedge
                 * PID 1 forever.  The final reboot unmounts the namespace; the
                 * unit is marked failed so this is not reported as clean. */
                note("ERR", "unit " + std::string(u.svc.name) +
                                ": leaving mount for kernel shutdown");
                shutdown_failures_++;
                u.svc.state = FARO_STOPPED;
                u.svc.failed = 1;
                u.svc.last_status = 1;
                release_dependencies(idx);
                return;
            }
            /* Normal stop: keep STARTED (and therefore keep dependents alive)
             * rather than pretending the filesystem disappeared.  target stays
             * STOPPED so a retry is possible; failed records the kernel
             * failure. */
            u.svc.state = FARO_STARTED;
            u.svc.failed = 1;
            u.svc.last_status = 1;
            return;
        }
    }
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 0;
    u.svc.pid = 0;
    u.stage = Stage::None;
    release_dependencies(idx);
}

namespace {

std::string normalized_mount_path(const std::string &path)
{
    std::vector<std::string> parts;
    std::string cur;

    if (path.empty() || path[0] != '/') {
        return path;
    }
    for (size_t i = 0; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            if (!cur.empty()) {
                if (cur == "..") {
                    if (!parts.empty()) {
                        parts.pop_back();
                    }
                } else if (cur != ".") {
                    parts.push_back(cur);
                }
                cur.clear();
            }
            continue;
        }
        cur.push_back(path[i]);
    }
    std::string out;

    for (const std::string &part : parts) {
        out.push_back('/');
        out += part;
    }
    return out.empty() ? "/" : out;
}

}  // namespace

void Manager::canonicalize_unit_paths()
{
    for (Unit &u : units_) {
        if (u.file.kind == UnitKind::Mount && !u.file.mount.where.empty()) {
            u.file.mount.where = normalized_mount_path(u.file.mount.where);
        }
        /* Swap what= is an actual source path and may contain "//" or symlink
         * components.  Do not rewrite it; dependency matching normalizes a
         * copy separately. */
    }
}

/* A mount target nested below another mount point needs its parent mounted
 * first.  systemd adds this implicit Requires/After between mount units; do
 * the same here, otherwise fstab entries such as /var/lib/data may race with
 * /var. */
void Manager::link_mount_parents()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind != UnitKind::Mount) {
            continue;
        }
        std::string where = normalized_mount_path(u.file.mount.where);
        int best = -1;
        size_t best_len = 0;

        for (size_t j = 0; j < units_.size(); j++) {
            if (i == j || units_[j].file.kind != UnitKind::Mount) {
                continue;
            }
            std::string parent = normalized_mount_path(units_[j].file.mount.where);

            if (parent == "/" || where.size() <= parent.size() ||
                where.compare(0, parent.size(), parent) != 0 ||
                where[parent.size()] != '/') {
                continue;
            }
            if (parent.size() > best_len) {
                best_len = parent.size();
                best = static_cast<int>(j);
            }
        }
        if (best < 0) {
            continue;
        }
        std::string dep = units_[static_cast<size_t>(best)].key;

        if (std::find(u.file.spec.requires_names.begin(), u.file.spec.requires_names.end(),
                      dep) == u.file.spec.requires_names.end()) {
            u.file.spec.requires_names.push_back(dep);
        }
    }
}

/* systemd's RequiresMountsFor=: for every path a unit names, require the
 * deepest existing mount unit that contains it.  The mount's own implicit
 * parent dependency then pulls in the rest of the chain. */
void Manager::link_service_mounts_for()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        for (const std::string &raw : u.file.spec.requires_mounts_for) {
            std::string path = normalized_mount_path(raw);
            int best = -1;
            size_t best_len = 0;

            if (path.empty() || path[0] != '/') {
                note("WARN", "unit " + std::string(u.svc.name) +
                                 ": RequiresMountsFor path is not absolute: " + raw);
                continue;
            }
            for (size_t j = 0; j < units_.size(); j++) {
                if (static_cast<int>(j) == static_cast<int>(i) ||
                    units_[j].file.kind != UnitKind::Mount) {
                    continue;
                }
                std::string where = normalized_mount_path(units_[j].file.mount.where);

                if (where == "/" || path.compare(0, where.size(), where) != 0 ||
                    (path.size() > where.size() && path[where.size()] != '/')) {
                    continue;
                }
                if (where.size() > best_len) {
                    best_len = where.size();
                    best = static_cast<int>(j);
                }
            }
            if (best < 0) {
                /* Before fstab is imported there may simply be no unit yet. */
                if (!fstab_path_.empty()) {
                    note("WARN", "unit " + std::string(u.svc.name) +
                                     ": no mount unit for RequiresMountsFor path " + raw);
                }
                continue;
            }
            std::string dep = units_[static_cast<size_t>(best)].key;

            if (std::find(u.file.spec.requires_names.begin(),
                          u.file.spec.requires_names.end(), dep) ==
                u.file.spec.requires_names.end()) {
                u.file.spec.requires_names.push_back(dep);
            }
        }
    }
}

/* A swap file lives inside a filesystem, so its mount unit must come first.
 * Block devices (/dev/...) and UUID=/LABEL= references do not need this. */
void Manager::link_swap_file_mounts()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind != UnitKind::Swap) {
            continue;
        }
        const std::string &what = u.file.swap.what;

        if (what.empty() || what[0] != '/' || what.compare(0, 5, "/dev/") == 0) {
            continue;
        }
        std::string path = normalized_mount_path(what);
        int best = -1;
        size_t best_len = 0;

        for (size_t j = 0; j < units_.size(); j++) {
            if (static_cast<int>(j) == static_cast<int>(i) ||
                units_[j].file.kind != UnitKind::Mount) {
                continue;
            }
            std::string where = normalized_mount_path(units_[j].file.mount.where);

            if (where == "/" || path.compare(0, where.size(), where) != 0 ||
                (path.size() > where.size() && path[where.size()] != '/')) {
                continue;
            }
            if (where.size() > best_len) {
                best_len = where.size();
                best = static_cast<int>(j);
            }
        }
        if (best < 0) {
            if (!fstab_path_.empty()) {
                note("WARN", "swap " + std::string(u.svc.name) +
                                 ": no mount unit for swap file " + what);
            }
            continue;
        }
        std::string dep = units_[static_cast<size_t>(best)].key;

        if (std::find(u.file.spec.requires_names.begin(), u.file.spec.requires_names.end(),
                      dep) == u.file.spec.requires_names.end()) {
            u.file.spec.requires_names.push_back(dep);
        }
    }
}

bool Manager::load_fstab(const std::string &path, std::string &err)
{
    std::ifstream in(path);

    fstab_path_ = path;
    err.clear();
    if (!in) {
        note("INFO", "no fstab at " + path + ", not importing mounts");
        return true;
    }
    std::string line;
    int line_no = 0;

    while (std::getline(in, line)) {
        line_no++;
        size_t first = line.find_first_not_of(" \t\r");

        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        line = line.substr(first);
        std::vector<std::string> f = fstab_fields(line);

        if (f.size() < 4) {
            note("WARN", path + ":" + std::to_string(line_no) + ": ignoring malformed fstab entry");
            continue;
        }
        std::string what = decode_fstab_field(f[0]);
        std::string where = decode_fstab_field(f[1]);
        std::string fstype = decode_fstab_field(f[2]);
        std::string options = decode_fstab_field(f[3]);

        /* Do not lexically rewrite a source path: "//server/share" and paths
         * crossing symlinks mean something different to the kernel.  Only the
         * mount point is collapsed, and only after rejecting "." and "..". */
        if (!what.empty() && what[0] == '/' && path_has_dot_component(what)) {
            note("WARN", path + ":" + std::to_string(line_no) +
                            ": ignoring entry whose source contains '.' or '..': " + what);
            continue;
        }
        if (!where.empty() && path_has_dot_component(where)) {
            note("WARN", path + ":" + std::to_string(line_no) +
                            ": ignoring entry whose mount point contains '.' or '..': " + where);
            continue;
        }
        if (!where.empty()) {
            where = normalized_mount_path(where);
        }

        if (fstype == "swap") {
            if (what.empty()) {
                note("WARN", path + ":" + std::to_string(line_no) +
                                ": ignoring swap entry without a device");
                continue;
            }
            std::string sname = escape_mount_name(what);
            std::string skey = sname + ".swap";
            bool sexists = false;

            for (const auto &existing : units_) {
                if (existing.key == skey) {
                    sexists = true;
                    break;
                }
            }
            if (sexists) {
                note("INFO", "fstab swap " + what + " skipped: " + skey +
                            " already loaded; existing definition kept");
                continue;
            }
            Unit su;

            su.id = next_id_++;
            su.key = skey;
            su.file.name = sname;
            su.file.kind = UnitKind::Swap;
            su.file.path = path;
            su.file.swap.what = what;
            su.file.swap.options = options;
            su.file.swap.auto_start = !has_option(options, "noauto");
            su.file.spec.description = "generated from " + path;
            su.log_path = log_dir_ + "/" + sname + ".log";
            faro_service_init(&su.svc, sname.c_str(), FARO_TYPE_PROCESS);
            units_.push_back(std::move(su));
            if (reloading_) {
                note("INFO", "new fstab swap " + skey +
                                " loaded but not started; use faro-ctl start " + skey);
            }
            continue;
        }
        if (where.empty() || where[0] != '/') {
            note("WARN", path + ":" + std::to_string(line_no) +
                            ": ignoring entry with non-absolute mount point: " + where);
            continue;
        }
        if (where == "/") {
            if (root_fstab_valid_) {
                note("WARN", path + ":" + std::to_string(line_no) +
                                ": duplicate root entry; using the last one");
            }
            root_fstab_ = MountSpec{};
            root_fstab_.what = what;
            root_fstab_.where = "/";
            root_fstab_.fstype = fstype;
            root_fstab_.options = options;
            root_fstab_.auto_start = !has_option(options, "noauto");
            root_fstab_valid_ = true;
            continue;
        }
        std::string name = escape_mount_name(where);
        std::string key = name + ".mount";
        bool exists = false;

        for (const auto &existing : units_) {
            if (existing.key == key) {
                exists = true;
                break;
            }
        }
        if (exists) {
            note("INFO", "fstab entry " + where + " skipped: " + key +
                            " already loaded; existing definition kept");
            continue;
        }
        Unit u;

        u.id = next_id_++;
        u.key = key;
        u.file.name = name;
        u.file.kind = UnitKind::Mount;
        u.file.path = path;
        u.file.mount.what = what;
        u.file.mount.where = where;
        u.file.mount.fstype = fstype;
        u.file.mount.options = options;
        u.file.mount.network = has_option(options, "_netdev") || is_network_fstype(fstype);
        u.file.mount.critical = has_option(options, "faro-mount-critical") ||
                                has_option(options, "faro-mount-critical=yes");
        for (const std::string &opt : split_commas(options)) {
            if (opt == "faro-mount-failure=emergency") {
                u.file.mount.failure_action = MountFailureAction::Emergency;
            } else if (opt == "faro-mount-failure=continue") {
                u.file.mount.failure_action = MountFailureAction::Continue;
            } else if (starts_with(opt, "faro-mount-failure=")) {
                /* Fail closed: a typo in an emergency policy must not
                 * silently downgrade the mount to "continue". */
                note("ERR", path + ":" + std::to_string(line_no) +
                                ": invalid mount failure action " + opt +
                                "; treating the mount as emergency");
                u.file.mount.failure_action = MountFailureAction::Emergency;
            }
        }
        u.file.mount.auto_start = !has_option(options, "noauto");
        u.file.spec.description = "generated from " + path;
        u.log_path = log_dir_ + "/" + name + ".log";
        faro_service_init(&u.svc, name.c_str(), FARO_TYPE_PROCESS);
        units_.push_back(std::move(u));
        if (reloading_) {
            note("INFO", "new fstab mount " + key +
                            " loaded but not started; use faro-ctl start " + key);
        }
    }
    resolve_deps(err);
    ensure_local_fs_target();
    return true;
}

/* Create the local-fs barrier from the fstab graph.  It starts after every
 * local auto mount has finished; a failed critical mount makes the target
 * fail, while a non-critical failure only records the mount unit. */
int Manager::ensure_local_fs_target()
{
    int idx = index_of("local-fs.target");

    if (idx < 0) {
        Unit u;

        u.id = next_id_++;
        u.key = "local-fs.target";
        u.file.name = "local-fs";
        u.file.kind = UnitKind::Target;
        u.file.path = fstab_path_;
        u.file.spec.description = "generated from fstab";
        u.generated = true;
        u.log_path = log_dir_ + "/local-fs.target.log";
        faro_service_init(&u.svc, "local-fs.target", FARO_TYPE_PROCESS);
        units_.push_back(std::move(u));
        idx = index_of("local-fs.target");
    }

    Unit &target = units_[static_cast<size_t>(idx)];
    std::vector<int> early;
    for (size_t i = 0; i < units_.size(); i++) {
        const Unit &u = units_[i];

        if (u.file.spec.before_local_fs && u.file.kind != UnitKind::Mount &&
            u.file.kind != UnitKind::Swap && static_cast<int>(i) != idx) {
            early.push_back(static_cast<int>(i));
        }
    }
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind != UnitKind::Mount || !u.file.mount.auto_start ||
            u.file.mount.network || static_cast<int>(i) == idx) {
            continue;
        }
        bool in_wants = false;
        for (int dep : target.wants) {
            if (dep == static_cast<int>(i)) {
                in_wants = true;
                break;
            }
        }
        if (!in_wants) {
            target.wants.push_back(static_cast<int>(i));
        }
        std::string mkey = u.key;
        bool nw = false;
        for (const auto &n : target.file.spec.wants_names) {
            if (n == mkey) { nw = true; break; }
        }
        if (!nw) {
            target.file.spec.wants_names.push_back(mkey);
        }
        if (mount_is_emergency(u.file.mount)) {
            bool in_ms = false;
            for (int dep : target.milestones) {
                if (dep == static_cast<int>(i)) {
                    in_ms = true;
                    break;
                }
            }
            if (!in_ms) {
                target.milestones.push_back(static_cast<int>(i));
            }
            bool nm = false;
            for (const auto &n : target.file.spec.milestones_names) {
                if (n == mkey) { nm = true; break; }
            }
            if (!nm) {
                target.file.spec.milestones_names.push_back(mkey);
            }
        }
        for (int dep : early) {
            bool in_after = false;
            for (int a : u.after) {
                if (a == dep) {
                    in_after = true;
                    break;
                }
            }
            if (!in_after) {
                u.after.push_back(dep);
            }
            std::string ekey = units_[static_cast<size_t>(dep)].svc.name;
            bool na = false;
            for (const auto &n : u.file.spec.after_names) {
                if (n == ekey) { na = true; break; }
            }
            if (!na) {
                u.file.spec.after_names.push_back(ekey);
            }
        }
    }
    return idx;
}

/* fstab entries that are not noauto are mounted as part of boot.  Network
 * filesystems are deferred until network.target or network-online.target,
 * matching the localmount/netmount split. */
void Manager::start_fstab_mounts()
{
    remount_root();
    ensure_local_fs_target();
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind == UnitKind::Mount && u.file.mount.auto_start &&
            !u.file.mount.network && u.svc.state == FARO_STOPPED && u.svc.failed == 0) {
            u.svc.target = FARO_STARTED;
            u.auto_pulled = false;
        }
    }
}

void Manager::start_fstab_network_mounts()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind == UnitKind::Mount && u.file.mount.auto_start &&
            u.file.mount.network && u.svc.state == FARO_STOPPED && u.svc.failed == 0) {
            u.svc.target = FARO_STARTED;
            u.auto_pulled = false;
        }
    }
}

}  // namespace faro
