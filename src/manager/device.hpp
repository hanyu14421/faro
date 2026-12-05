// Faro — fstab device identifier resolution.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace faro {

/* Resolve a mount/swap source such as UUID=, LABEL=, PARTUUID= or
 * PARTLABEL= to the corresponding /dev/disk/by-* path.  Plain paths and
 * pseudo sources such as "none" are returned unchanged.
 * Returns 0 on success, or an errno value with a human-readable reason. */
int resolve_device_spec(const std::string &what, std::string &resolved,
                        std::string &error);

}  // namespace faro
