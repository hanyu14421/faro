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
        struct stat st {};

        if (stat(part.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            errno = ENOTDIR;
            return -1;
        }
        slash = path.find('/', slash + 1);
    }
    if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    struct stat st {};

    if (stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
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
    if (escaped) {
        cur.push_back('\\');
    }
    if (!cur.empty()) {
        out.push_back(cur);
    }
    return out;
}


/* Apply the fstab root entry after S5 has made / writable.  The kernel already
 * mounted /, so this is a remount: source is ignored, and only flags/data
 * options matter.  Non-PID1 supervisors skip this to avoid touching a host
 * filesystem when --fstab is used explicitly. */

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


}  // namespace faro
