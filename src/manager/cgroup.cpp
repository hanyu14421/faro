// Faro — cgroup placement validation.
// SPDX-License-Identifier: MIT
#include "manager/cgroup.hpp"

#include <filesystem>

namespace faro {
namespace {

namespace fs = std::filesystem;

}  // namespace

bool cgroup_path_valid(const std::string &path, std::string &err)
{
    std::error_code ec;

    if (path.empty()) {
        err = "empty cgroup path";
        return false;
    }
    if (!fs::exists(path, ec)) {
        err = "cgroup path does not exist: " + path + " (faro never creates cgroups)";
        return false;
    }
    if (!fs::is_directory(path, ec)) {
        err = "cgroup path is not a directory: " + path;
        return false;
    }
    if (!fs::exists(path + "/cgroup.procs", ec)) {
        err = "not a cgroup v2 directory (missing cgroup.procs): " + path;
        return false;
    }
    fs::directory_iterator it(path, ec);

    if (ec) {
        err = "cannot inspect cgroup directory: " + path + ": " + ec.message();
        return false;
    }
    for (const auto &entry : it) {
        if (entry.is_directory(ec)) {
            err = "cgroup is not a leaf (has child cgroups): " + path;
            return false;
        }
        if (ec) {
            err = "cannot inspect cgroup entry: " + entry.path().string() + ": " + ec.message();
            return false;
        }
    }
    return true;
}

}  // namespace faro
