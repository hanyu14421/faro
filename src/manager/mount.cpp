// Faro — mount units and /etc/fstab import.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include <algorithm>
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
#include "manager/mount_internal.hpp"

namespace faro {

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
    if (tag != nullptr && tag->mgr != nullptr &&
        tag->mgr->index_of_id(tag->unit_id) >= 0) {
        /* handle_mount_result owns and frees the fd tag stored in the unit. */
        tag->mgr->handle_mount_result(tag->unit_id, rc);
        return;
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
    u.mount_fd_tag = fd_tag;
    if (u.file.mount.timeout_sec > 0) {
        detail::MountTag *timer_tag = new detail::MountTag{this, u.id};
        uint64_t delay = static_cast<uint64_t>(u.file.mount.timeout_sec) * 1000000000ull;

        u.mount_deadline_ns = faro_now_ns() + delay;
        u.mount_timer = faro_loop_add_timer(loop_, u.mount_deadline_ns,
                                           detail::mount_timeout_cb, timer_tag);
        if (u.mount_timer < 0) {
            delete timer_tag;
            note("ERR", "unit " + std::string(u.svc.name) +
                             ": no timer slot for mount timeout; "
                             "manager tick will enforce the deadline");
        }
    }
    return 0;
}

void Manager::cancel_mount_helper(int idx)
{
    Unit &u = units_[idx];

    u.mount_deadline_ns = 0;
    if (u.mount_fd >= 0) {
        (void)faro_loop_del_fd(loop_, u.mount_fd);
        close(u.mount_fd);
        u.mount_fd = -1;
    }
    delete static_cast<detail::MountTag *>(u.mount_fd_tag);
    u.mount_fd_tag = nullptr;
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
    u.mount_orphan = false;
    u.mount_deadline_ns = 0;
    if (u.mount_fd >= 0) {
        (void)faro_loop_del_fd(loop_, u.mount_fd);
        close(u.mount_fd);
        u.mount_fd = -1;
    }
    delete static_cast<detail::MountTag *>(u.mount_fd_tag);
    u.mount_fd_tag = nullptr;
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
    u.mount_deadline_ns = 0;

    /* Keep the helper pid: after SIGKILL it may still return from mount(2)
     * and leave a mounted filesystem behind.  cleanup_mount_orphan() will
     * unmount it when the child is reaped. */
    cancel_mount_helper(idx);
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 1;
    u.svc.target = FARO_STOPPED;
    u.svc.last_status = 1;
    if (boot_failure_.empty()) {
        if (mount_is_emergency(u.file.mount)) {
            boot_failure_ = "required mount " + u.key + " timed out";
        } else if (u.key == "local-fs.target") {
            boot_failure_ = "local-fs.target timed out";
        }
    }
    note("ERR", "unit " + std::string(u.svc.name) + " mount timed out");
    release_dependencies(idx);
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


}  // namespace faro
