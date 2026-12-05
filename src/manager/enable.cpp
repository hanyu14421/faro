// Faro — enable / disable / mask / unload (dinit-style boot links).
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"
#include "manager/manager.hpp"

#include <algorithm>
#include <filesystem>
#include <string>

namespace faro {
namespace {

namespace fs = std::filesystem;

bool make_directory(const std::string &path)
{
    std::error_code ec;

    fs::create_directories(path, ec);
    return !ec;
}

std::string link_name(const std::string &dir, const std::string &unit)
{
    return dir + "/" + unit + ".service";
}

}  // namespace

std::string Manager::boot_link(const std::string &name) const
{
    return link_name(units_dir_ + "/boot.d", name);
}

std::string Manager::mask_link(const std::string &name) const
{
    return link_name(units_dir_ + "/mask.d", name);
}

bool Manager::is_masked(const std::string &name) const
{
    std::error_code ec;

    return fs::exists(mask_link(name), ec);
}

int Manager::enabled_state(const std::string &name) const
{
    std::error_code ec;

    if (is_masked(name)) {
        return -1;
    }
    return fs::exists(boot_link(name), ec) ? 1 : 0;
}

int Manager::enable_unit(const std::string &name, std::string &err)
{
    std::string norm = strip_unit_suffix(name);

    if (index_of(norm) < 0) {
        err = "unit not loaded: " + norm;
        return -1;
    }
    if (is_masked(norm)) {
        err = "unit is masked: " + norm;
        return -1;
    }
    if (!make_directory(units_dir_ + "/boot.d")) {
        err = "cannot create boot.d";
        return -1;
    }

    std::error_code ec;
    std::string link = boot_link(norm);

    if (!fs::exists(link, ec)) {
        fs::create_symlink("../" + norm + ".service", link, ec);
        if (ec) {
            err = "cannot create " + link + ": " + ec.message();
            return -1;
        }
    }
    /* dinit's enable also asks for the service to be started. */
    std::string start_err;

    if (start(norm, start_err) != 0) {
        err = "enabled, but start failed: " + start_err;
        return -1;
    }
    return 0;
}

int Manager::disable_unit(const std::string &name, std::string &err)
{
    std::string norm = strip_unit_suffix(name);
    std::error_code ec;
    std::string link = boot_link(norm);

    if (!fs::exists(link, ec)) {
        err = "unit is not enabled: " + norm;
        return -1;
    }
    fs::remove(link, ec);
    if (ec) {
        err = "cannot remove " + link + ": " + ec.message();
        return -1;
    }
    return 0;
}

int Manager::mask_unit(const std::string &name, std::string &err)
{
    std::string norm = strip_unit_suffix(name);
    int idx = index_of(norm);

    if (idx >= 0 && units_[static_cast<size_t>(idx)].svc.state != FARO_STOPPED) {
        err = "unit is running, stop it before masking: " + norm;
        return -1;
    }
    if (!fs::exists(units_dir_ + "/" + norm + ".service")) {
        err = "unit file not found: " + norm;
        return -1;
    }
    if (!make_directory(units_dir_ + "/mask.d")) {
        err = "cannot create mask.d";
        return -1;
    }
    std::error_code ec;
    std::string link = mask_link(norm);

    if (!fs::exists(link, ec)) {
        fs::create_symlink("/dev/null", link, ec);
        if (ec) {
            err = "cannot create " + link + ": " + ec.message();
            return -1;
        }
    }
    if (idx >= 0) {
        std::string ignored;

        (void)unload_unit(norm, ignored);
    }
    return 0;
}

int Manager::unmask_unit(const std::string &name, std::string &err)
{
    std::string norm = strip_unit_suffix(name);
    std::error_code ec;
    std::string link = mask_link(norm);

    if (!fs::exists(link, ec)) {
        err = "unit is not masked: " + norm;
        return -1;
    }
    fs::remove(link, ec);
    if (ec) {
        err = "cannot remove " + link + ": " + ec.message();
        return -1;
    }
    return reload(err) ? 0 : -1;
}

int Manager::unload_unit(const std::string &name, std::string &err)
{
    std::string norm = strip_unit_suffix(name);
    int idx = index_of(norm);

    if (idx < 0) {
        err = "unit not loaded: " + norm;
        return -1;
    }
    Unit &u = units_[static_cast<size_t>(idx)];

    if (u.svc.state != FARO_STOPPED) {
        err = "unit is not stopped: " + norm;
        return -1;
    }
    for (auto &other : units_) {
        if (&other == &u) {
            continue;
        }
        other.reqs.erase(std::remove(other.reqs.begin(), other.reqs.end(), idx), other.reqs.end());
        other.wants.erase(std::remove(other.wants.begin(), other.wants.end(), idx),
                          other.wants.end());
        other.after.erase(std::remove(other.after.begin(), other.after.end(), idx),
                          other.after.end());
    }
    units_.erase(units_.begin() + static_cast<long>(idx));

    /* Indices shifted; rebuild the graph from the file-level names. */
    std::string ignored;
    resolve_deps(ignored);
    return 0;
}

bool Manager::start_boot(std::string &err)
{
    std::error_code ec;
    namespace fs = std::filesystem;
    std::vector<std::string> names;

    for (const auto &entry : fs::directory_iterator(units_dir_ + "/boot.d", ec)) {
        std::string file = entry.path().filename().string();

        if (file.size() > 8 && file.compare(file.size() - 8, 8, ".service") == 0) {
            names.push_back(file.substr(0, file.size() - 8));
        }
    }
    if (ec && ec != std::make_error_code(std::errc::no_such_file_or_directory)) {
        err = "cannot read boot.d: " + ec.message();
        return false;
    }
    std::sort(names.begin(), names.end());

    for (const auto &name : names) {
        int idx = index_of(name);

        if (idx < 0) {
            note("WARN", "boot.d refers to unloaded unit " + name);
            continue;
        }
        units_[static_cast<size_t>(idx)].svc.target = FARO_STARTED;
    }
    advance();
    return true;
}

}  // namespace faro
