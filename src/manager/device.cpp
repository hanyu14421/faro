// Faro — fstab device identifier resolution.
// SPDX-License-Identifier: MIT
#include "manager/device.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

namespace faro {
namespace {

struct DevicePrefix {
    const char *prefix;
    const char *directory;
};

/* The /dev/disk/by-* links are normally created by udev.  We intentionally
 * avoid libblkid: resolving the symlink is cheap and keeps faro free of
 * third-party runtime dependencies.  A machine without udev can still use
 * explicit device paths in fstab. */
const DevicePrefix k_prefixes[] = {
    {"PARTLABEL=", "/dev/disk/by-partlabel/"},
    {"PARTUUID=", "/dev/disk/by-partuuid/"},
    {"LABEL=", "/dev/disk/by-label/"},
    {"UUID=", "/dev/disk/by-uuid/"},
};

}  // namespace

int resolve_device_spec(const std::string &what, std::string &resolved,
                        std::string &error)
{
    resolved = what;
    error.clear();
    if (what.empty()) {
        error = "empty device specification";
        return EINVAL;
    }
    for (const DevicePrefix &p : k_prefixes) {
        size_t n = std::strlen(p.prefix);

        if (what.compare(0, n, p.prefix) != 0) {
            continue;
        }
        std::string value = what.substr(n);

        if (value.empty()) {
            error = std::string(p.prefix) + " has an empty value";
            return EINVAL;
        }
        /* A slash would escape the by-* directory.  Valid UUIDs, labels and
         * partition labels never contain one; reject rather than normalize. */
        if (value.find('/') != std::string::npos) {
            error = std::string(p.prefix) + " contains '/': " + value;
            return EINVAL;
        }
        std::string path = p.directory + value;
        char *real = realpath(path.c_str(), nullptr);

        if (real == nullptr) {
            int rc = errno;

            error = "cannot resolve " + what + " to " + path + ": " +
                    std::strerror(rc);
            return rc;
        }
        resolved = real;
        std::free(real);
        return 0;
    }
    return 0;
}

}  // namespace faro
