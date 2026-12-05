// Faro — mount units and /etc/fstab import.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "faro/spawn.h"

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
            opt == "users" || starts_with(opt, "x-systemd.")) {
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
    const char *what = spec.what.c_str();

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

    for (size_t i = 1; i < where.size(); i++) {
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

int Manager::start_mount(int idx)
{
    Unit &u = units_[idx];

    if (u.svc.state != FARO_STOPPED) {
        return 0;
    }
    u.svc.state = FARO_STARTING;
    u.svc.target = FARO_STARTED;
    u.svc.failed = 0;
    u.stage = Stage::None;
    int rc = do_mount(u.file.mount);

    if (rc != 0) {
        note("ERR", "mount " + std::string(u.svc.name) + " failed: " + std::strerror(rc));
        u.svc.state = FARO_STOPPED;
        u.svc.target = FARO_STOPPED;
        u.svc.failed = 1;
        return -1;
    }
    u.svc.state = FARO_STARTED;
    u.svc.pid = 0;
    return 0;
}

void Manager::stop_mount(int idx)
{
    Unit &u = units_[idx];

    u.svc.target = FARO_STOPPED;
    if (u.svc.state == FARO_STOPPED) {
        return;
    }
    int flags = u.file.mount.lazy ? MNT_DETACH : 0;

    if (is_mount_point(u.file.mount.where)) {
        if (umount2(u.file.mount.where.c_str(), flags) != 0) {
            int rc = errno;

            /* During shutdown an occupied mount must not block the machine
             * forever.  Fall back to a lazy detach, which is safe because the
             * mount point lives until the last user closes it. */
            if (shutting_down_ && rc == EBUSY) {
                (void)umount2(u.file.mount.where.c_str(), MNT_DETACH);
                rc = 0;
            }
            if (rc != 0) {
                note("ERR", "umount " + std::string(u.svc.name) + " failed: " +
                                std::strerror(rc));
                u.svc.state = FARO_STOPPED;
                u.svc.failed = 1;
                u.svc.last_status = 1;
                return;
            }
        }
    }
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 0;
    u.svc.pid = 0;
    u.stage = Stage::None;
    release_dependencies(idx);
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

        if (where.empty() || where[0] != '/') {
            note("WARN", path + ":" + std::to_string(line_no) +
                            ": ignoring entry with non-absolute mount point: " + where);
            continue;
        }
        if (where == "/") {
            note("INFO", "fstab root entry ignored; the kernel mounts / before faro starts");
            continue;
        }
        if (fstype == "swap") {
            note("INFO", "fstab swap entry ignored; swap units are not implemented yet");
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
            note("INFO", "fstab entry " + where + " skipped: " + key + " already loaded");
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
        u.file.mount.auto_start = options.find("noauto") == std::string::npos;
        u.file.spec.description = "generated from " + path;
        u.log_path = log_dir_ + "/" + name + ".log";
        faro_service_init(&u.svc, name.c_str(), FARO_TYPE_PROCESS);
        units_.push_back(std::move(u));
    }
    resolve_deps(err);
    return true;
}

/* fstab entries that are not noauto are mounted as part of boot. */
void Manager::start_fstab_mounts()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind == UnitKind::Mount && u.file.mount.auto_start &&
            u.svc.state == FARO_STOPPED && u.svc.failed == 0) {
            u.svc.target = FARO_STARTED;
            u.auto_pulled = false;
        }
    }
}

}  // namespace faro
