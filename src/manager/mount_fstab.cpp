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
#include "manager/mount_internal.hpp"

namespace faro {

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

