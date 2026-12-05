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

const char *k_kinds[] = {".service", ".timer", ".target", ".socket", ".mount", ".swap"};

std::string link_name(const std::string &dir, const std::string &unit_file_name)
{
    return dir + "/" + unit_file_name;
}

// Finds the on-disk suffix for a base name that is not loaded.
std::string disk_suffix(const std::string &units_dir, const std::string &norm)
{
    std::error_code ec;

    for (const char *suffix : k_kinds) {
        if (fs::exists(units_dir + "/" + norm + suffix, ec)) {
            return suffix;
        }
    }
    return ".service";
}

std::string link_for(const std::string &dir, const std::string &units_dir,
                     const std::string &norm)
{
    std::error_code ec;

    for (const char *suffix : k_kinds) {
        std::string name = norm + suffix;

        if (fs::exists(link_name(dir, name), ec)) {
            return name;
        }
    }
    return norm + disk_suffix(units_dir, norm);
}

}  // namespace

std::string Manager::boot_link(const std::string &unit_file_name) const
{
    return link_name(units_dir_ + "/boot.d", unit_file_name);
}

std::string Manager::mask_link(const std::string &unit_file_name) const
{
    return link_name(units_dir_ + "/mask.d", unit_file_name);
}

bool Manager::is_masked(const std::string &unit_file_name) const
{
    std::error_code ec;

    return fs::exists(mask_link(unit_file_name), ec);
}

std::string Manager::full_unit_name(const std::string &name) const
{
    std::string norm = strip_unit_suffix(name);
    int idx = index_of(norm);

    if (idx >= 0) {
        const UnitFile &f = units_[static_cast<size_t>(idx)].file;

        return f.name + kind_suffix(f.kind);
    }
    return norm + disk_suffix(units_dir_, norm);
}

int Manager::enabled_state(const std::string &name) const
{
    std::string full = full_unit_name(name);
    std::error_code ec;

    if (is_masked(full)) {
        return -1;
    }
    return fs::exists(boot_link(full), ec) ? 1 : 0;
}

int Manager::enable_unit(const std::string &name, std::string &err)
{
    std::string norm = strip_unit_suffix(name);
    int idx = index_of(norm);

    if (idx < 0) {
        err = "unit not loaded: " + norm;
        return -1;
    }
    std::string full = full_unit_name(norm);

    if (is_masked(full)) {
        err = "unit is masked: " + norm;
        return -1;
    }
    if (!make_directory(units_dir_ + "/boot.d")) {
        err = "cannot create boot.d";
        return -1;
    }

    std::error_code ec;
    std::string link = boot_link(full);

    if (!fs::exists(link, ec)) {
        fs::create_symlink("../" + full, link, ec);
        if (ec) {
            err = "cannot create " + link + ": " + ec.message();
            return -1;
        }
    }
    /* dinit's enable also asks for the unit to be started. */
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
    std::string full = link_for(units_dir_ + "/boot.d", units_dir_, norm);
    std::string link = boot_link(full);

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
    std::string full = full_unit_name(norm);
    std::error_code ec;

    if (!fs::exists(units_dir_ + "/" + full, ec)) {
        err = "unit file not found: " + full;
        return -1;
    }
    if (!make_directory(units_dir_ + "/mask.d")) {
        err = "cannot create mask.d";
        return -1;
    }
    std::string link = mask_link(full);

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
    bool removed = false;

    for (const char *suffix : k_kinds) {
        std::string link = mask_link(norm + suffix);

        if (fs::exists(link, ec)) {
            fs::remove(link, ec);
            removed = true;
        }
    }
    if (!removed) {
        err = "unit is not masked: " + norm;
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

        std::string base = strip_unit_suffix(file);

        if (base != file) {
            names.push_back(base);
        }
    }
    if (ec && ec != std::make_error_code(std::errc::no_such_file_or_directory)) {
        err = "cannot read boot.d: " + ec.message();
        return false;
    }
    std::sort(names.begin(), names.end());
    start_fstab_mounts();
    start_fstab_swaps();

    int local_fs = index_of("local-fs.target");
    if (local_fs >= 0) {
        units_[static_cast<size_t>(local_fs)].svc.target = FARO_STARTED;
        units_[static_cast<size_t>(local_fs)].auto_pulled = false;
    }

    for (const auto &name : names) {
        int idx = index_of(name);

        if (idx < 0) {
            note("WARN", "boot.d refers to unloaded unit " + name);
            continue;
        }
        Unit &u = units_[static_cast<size_t>(idx)];
        u.svc.target = FARO_STARTED;
        u.auto_pulled = false;

        /* Boot units wait for the local-fs barrier.  Mount and swap units
         * are already pulled by the barrier (or handled separately), and
         * adding a reverse edge to them would create a dependency cycle. */
        if (local_fs >= 0 && idx != local_fs && !u.file.spec.before_local_fs &&
            u.file.kind != UnitKind::Mount && u.file.kind != UnitKind::Swap) {
            bool already = false;
            for (int dep : u.reqs) {
                if (dep == local_fs) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                u.reqs.push_back(local_fs);
            }
        }
    }
    advance();
    return true;
}

}  // namespace faro
