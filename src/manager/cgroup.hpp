// Faro — cgroup placement validation (join only, never create or limit).
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace faro {

// Returns true when `path` is an existing cgroup-v2 leaf directory with
// cgroup.procs. Never creates or modifies anything.
bool cgroup_path_valid(const std::string &path, std::string &err);

}  // namespace faro
