// Faro — enable / disable / mask / unload (dinit-style boot links).
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"
#include "manager/manager.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace faro {
namespace {

namespace fs = std::filesystem;

bool valid_unit_name(const std::string &name)
{
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == std::string::npos &&
           name.find('\0') == std::string::npos;
}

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

    if (fs::exists(units_dir + "/" + norm, ec)) {
        return "";
    }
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

    if (fs::exists(link_name(dir, norm), ec)) {
        return norm;
    }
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
    fs::file_status st = fs::symlink_status(mask_link(unit_file_name), ec);

    if (ec || st.type() != fs::file_type::symlink) {
        return false;
    }
    std::error_code read_ec;

    return fs::read_symlink(mask_link(unit_file_name), read_ec).string() == "/dev/null" &&
           !read_ec;
}

std::string Manager::full_unit_name(const std::string &name) const
{
    std::string norm = strip_unit_suffix(name);
    int idx = index_of(norm);

    if (idx >= 0) {
        const Unit &u = units_[static_cast<size_t>(idx)];
        const UnitFile &f = u.file;

        if (u.generated) {
            return f.name + kind_suffix(f.kind);
        }
        /* Use the on-disk name: dinit service files may have no suffix.
         * A template instance is backed by the template file, so its key
         * name is the authoritative link name. */
        std::string disk = base_name(f.path);
        if (strip_unit_suffix(disk) != f.name) {
            return f.name + kind_suffix(f.kind);
        }
        return disk;
    }
    std::error_code ec;
    if (fs::exists(units_dir_ + "/" + norm, ec)) {
        return norm;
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
    fs::file_status st = fs::symlink_status(boot_link(full), ec);

    return (!ec && st.type() != fs::file_type::not_found) ? 1 : 0;
}

int Manager::enable_unit(const std::string &name, std::string &err)
{
    operation_error_ = OperationError::Generic;
    std::string norm = strip_unit_suffix(name);

    if (!valid_unit_name(norm)) {
        err = "invalid unit name: " + name;
        return -1;
    }
    int idx = index_of(norm);

    if (idx < 0 && norm.find('@') != std::string::npos) {
        if (ensure_instance(norm, err) != 0) {
            return -1;
        }
        idx = index_of(norm);
    }
    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not loaded: " + norm, err);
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
    fs::file_status st = fs::symlink_status(link, ec);

    if (ec == std::errc::no_such_file_or_directory) {
        ec.clear();
    }
    if (ec) {
        err = "cannot inspect " + link + ": " + ec.message();
        return -1;
    }
    std::string target = full;
    if (idx >= 0) {
        const Unit &u = units_[static_cast<size_t>(idx)];
        std::string disk = base_name(u.file.path);

        if (strip_unit_suffix(disk) != u.file.name) {
            /* An instance link points at its backing template file. */
            target = disk;
        }
    }
    if (st.type() == fs::file_type::not_found) {
        fs::create_symlink("../" + target, link, ec);
        if (ec) {
            err = "cannot create " + link + ": " + ec.message();
            return -1;
        }
    } else if (st.type() != fs::file_type::symlink) {
        err = "boot link is not a symlink: " + link;
        return -1;
    } else {
        std::string link_target = fs::read_symlink(link, ec).string();

        if (ec || link_target != "../" + target) {
            err = "boot link has the wrong target: " + link;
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

    if (!valid_unit_name(norm)) {
        err = "invalid unit name: " + name;
        return -1;
    }
    std::error_code ec;
    std::string full = link_for(units_dir_ + "/boot.d", units_dir_, norm);
    std::string link = boot_link(full);
    fs::file_status st = fs::symlink_status(link, ec);

    if (ec || st.type() == fs::file_type::not_found) {
        err = "unit is not enabled: " + norm;
        return -1;
    }
    if (st.type() != fs::file_type::symlink) {
        err = "boot link is not a symlink: " + link;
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
    operation_error_ = OperationError::Generic;
    std::string norm = strip_unit_suffix(name);

    if (!valid_unit_name(norm)) {
        err = "invalid unit name: " + name;
        return -1;
    }
    int idx = index_of(norm);

    if (idx >= 0 && units_[static_cast<size_t>(idx)].svc.state != FARO_STOPPED) {
        err = "unit is running, stop it before masking: " + norm;
        return -1;
    }
    bool instance = norm.find('@') != std::string::npos;
    std::string full = full_unit_name(norm);
    std::error_code ec;

    if (is_masked(full)) {
        return 0;
    }
    if (instance) {
        /* An instance has no file of its own; its backing template is the
         * file that must exist.  It does not need to be loaded to be masked. */
        UnitFile tmpl;
        if (template_instance_file(norm, tmpl, err) != 0) {
            return -1;
        }
    } else {
        fs::file_status unit_st = fs::status(units_dir_ + "/" + full, ec);

        if (ec || unit_st.type() != fs::file_type::regular) {
            return fail(OperationError::NotFound, "unit file not found: " + full, err);
        }
    }
    if (!make_directory(units_dir_ + "/mask.d")) {
        err = "cannot create mask.d";
        return -1;
    }
    std::string link = mask_link(full);
    fs::file_status st = fs::symlink_status(link, ec);

    if (ec == std::errc::no_such_file_or_directory) {
        ec.clear();
    }
    if (ec) {
        err = "cannot inspect " + link + ": " + ec.message();
        return -1;
    }
    if (st.type() == fs::file_type::not_found) {
        fs::create_symlink("/dev/null", link, ec);
        if (ec) {
            err = "cannot create " + link + ": " + ec.message();
            return -1;
        }
    } else if (st.type() != fs::file_type::symlink ||
               fs::read_symlink(link, ec).string() != "/dev/null") {
        err = "mask link is not a /dev/null symlink: " + link;
        return -1;
    }
    if (idx >= 0) {
        std::string unload_err;

        /* If the stopped unit still owns a live helper or unreaped child,
         * keeping it loaded while masked would leave a startable ghost. */
        if (unload_unit(norm, unload_err) != 0) {
            std::error_code rm_ec;

            fs::remove(link, rm_ec);
            err = "cannot unload while masking: " + unload_err;
            return -1;
        }
    }
    return 0;
}

int Manager::unmask_unit(const std::string &name, std::string &err)
{
    operation_error_ = OperationError::Generic;
    std::string norm = strip_unit_suffix(name);

    if (!valid_unit_name(norm)) {
        err = "invalid unit name: " + name;
        return -1;
    }
    std::error_code ec;
    bool removed = false;
    std::vector<std::string> links = {mask_link(norm)};
    std::vector<std::string> existing;

    for (const char *suffix : k_kinds) {
        links.push_back(mask_link(norm + suffix));
    }
    /* Validate every entry before removing anything, so a non-mask entry
     * cannot leave a half-unmasked unit behind. */
    for (const std::string &link : links) {
        ec.clear();
        fs::file_status st = fs::symlink_status(link, ec);

        if (ec == std::errc::no_such_file_or_directory) {
            continue;
        }
        if (ec) {
            err = "cannot inspect " + link + ": " + ec.message();
            return -1;
        }
        if (st.type() == fs::file_type::not_found) {
            continue;
        }
        if (st.type() != fs::file_type::symlink) {
            err = "refusing to remove non-mask entry: " + link;
            return -1;
        }
        std::error_code read_ec;
        if (fs::read_symlink(link, read_ec).string() != "/dev/null" || read_ec) {
            err = "refusing to remove non-mask entry: " + link;
            return -1;
        }
        existing.push_back(link);
    }
    for (const std::string &link : existing) {
        fs::remove(link, ec);
        if (ec) {
            err = "cannot remove " + link + ": " + ec.message();
            return -1;
        }
        removed = true;
    }
    if (!removed) {
        err = "unit is not masked: " + norm;
        return -1;
    }
    return reload(err) ? 0 : -1;
}

int Manager::unload_unit(const std::string &name, std::string &err)
{
    operation_error_ = OperationError::Generic;
    std::string norm = strip_unit_suffix(name);

    if (!valid_unit_name(norm)) {
        err = "invalid unit name: " + name;
        return -1;
    }
    int idx = index_of(norm);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not loaded: " + norm, err);
    }
    Unit &u = units_[static_cast<size_t>(idx)];

    if (u.svc.state != FARO_STOPPED) {
        err = "unit is not stopped: " + norm;
        return -1;
    }
    /* A timed-out mount can be STOPPED while its helper still exists; the
     * late cleanup path needs that Unit slot.  The same applies to any child
     * record that has not been reaped yet. */
    if (u.mount_pid > 0 || u.mount_orphan) {
        err = "unit still has a live mount helper: " + norm;
        return -1;
    }
    for (const auto &child : children_) {
        if (child.second.unit == idx) {
            err = "unit still has an unreaped child: " + norm;
            return -1;
        }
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
        other.milestones.erase(
            std::remove(other.milestones.begin(), other.milestones.end(), idx),
            other.milestones.end());
    }
    cancel_restart_timer(idx);
    units_.erase(units_.begin() + static_cast<long>(idx));

    /* Child records store unit indices, not stable ids.  Removing a unit
     * shifts every later index, so a live child of another unit would
     * otherwise be delivered to the wrong unit or dropped as out of range. */
    for (auto it = children_.begin(); it != children_.end();) {
        if (it->second.unit == idx) {
            it = children_.erase(it);
            continue;
        }
        if (it->second.unit > idx) {
            --it->second.unit;
        }
        ++it;
    }

    /* Indices shifted; rebuild the graph from the file-level names. */
    std::string ignored;
    resolve_deps(ignored);
    return 0;
}

/* The boot.d list is a waits-for set, not a hard dependency chain.  A single
 * in-memory boot gate holds the local-fs requirement and pulls the boot.d
 * units only after local-fs has succeeded.  Early device managers are
 * started directly and are not part of this wants set. */
int Manager::ensure_boot_target(const std::vector<std::string> &names, int local_fs)
{
    int idx = index_of("faro-boot.target");

    if (idx < 0) {
        Unit u;

        u.id = next_id_++;
        u.key = "faro-boot.target";
        u.file.name = "faro-boot";
        u.file.kind = UnitKind::Target;
        u.file.path = units_dir_ + "/boot.d";
        u.file.spec.description = "generated boot gate";
        u.generated = true;
        u.log_path = log_dir_ + "/faro-boot.target.log";
        faro_service_init(&u.svc, "faro-boot.target", FARO_TYPE_PROCESS);
        units_.push_back(std::move(u));
        idx = index_of("faro-boot.target");
    }

    Unit &gate = units_[static_cast<size_t>(idx)];
    gate.gate_wants = true;
    if (local_fs >= 0) {
        if (std::find(gate.reqs.begin(), gate.reqs.end(), local_fs) == gate.reqs.end()) {
            gate.reqs.push_back(local_fs);
        }
        const std::string local_key = units_[static_cast<size_t>(local_fs)].key;
        bool lr = false;

        for (const auto &n : gate.file.spec.requires_names) {
            if (n == local_key) {
                lr = true;
                break;
            }
        }
        if (!lr) {
            gate.file.spec.requires_names.push_back(local_key);
        }
    }
    for (const auto &name : names) {
        int unit = index_of(name);

        if (unit < 0 || unit == idx || unit == local_fs) {
            continue;
        }
        Unit &u = units_[static_cast<size_t>(unit)];

        if (u.file.kind == UnitKind::Mount || u.file.kind == UnitKind::Swap ||
            u.file.spec.before_local_fs) {
            continue;
        }
        if (std::find(gate.wants.begin(), gate.wants.end(), unit) == gate.wants.end()) {
            gate.wants.push_back(unit);
        }
        const std::string wkey = units_[static_cast<size_t>(unit)].key;
        bool wn = false;

        for (const auto &n : gate.file.spec.wants_names) {
            if (n == wkey) {
                wn = true;
                break;
            }
        }
        if (!wn) {
            gate.file.spec.wants_names.push_back(wkey);
        }
    }
    return idx;
}

bool Manager::start_boot(std::string &err)
{
    std::error_code ec;
    namespace fs = std::filesystem;
    std::vector<std::string> names;

    for (const auto &entry : fs::directory_iterator(units_dir_ + "/boot.d", ec)) {
        if (!entry.is_regular_file(ec)) {
            ec.clear();
            continue;
        }
        std::string file = entry.path().filename().string();

        /* boot.d may contain dinit's extensionless names as well as
         * faro's .service/.target names. */
        names.push_back(strip_unit_suffix(file));
    }
    if (ec && ec != std::make_error_code(std::errc::no_such_file_or_directory)) {
        err = "cannot read boot.d: " + ec.message();
        return false;
    }
    std::sort(names.begin(), names.end());
    start_fstab_mounts();
    start_fstab_swaps();

    /* A boot link may name a template instance.  Its backing file is the
     * template, so resolve the instance before the boot gate is built. */
    for (const auto &name : names) {
        if (index_of(name) < 0 && name.find('@') != std::string::npos) {
            std::string instance_err;

            if (ensure_instance(name, instance_err) != 0) {
                note("WARN", "cannot instantiate boot unit " + name + ": " +
                                 instance_err);
            }
        }
    }

    int local_fs = index_of("local-fs.target");
    if (local_fs >= 0) {
        units_[static_cast<size_t>(local_fs)].svc.target = FARO_STARTED;
        units_[static_cast<size_t>(local_fs)].auto_pulled = false;
    }
    int boot_gate = ensure_boot_target(names, local_fs);
    if (boot_gate >= 0) {
        units_[static_cast<size_t>(boot_gate)].svc.target = FARO_STARTED;
        units_[static_cast<size_t>(boot_gate)].auto_pulled = false;
    }

    for (const auto &name : names) {
        int idx = index_of(name);

        if (idx < 0) {
            note("WARN", "boot.d refers to unloaded unit " + name);
            continue;
        }
        Unit &u = units_[static_cast<size_t>(idx)];

        if (idx == local_fs || idx == boot_gate) {
            continue;
        }
        if (u.file.kind == UnitKind::Mount || u.file.kind == UnitKind::Swap) {
            /* boot.d explicitly activates these; local auto mounts are also
             * pulled by the local-fs barrier, but noauto entries need this. */
            u.svc.target = FARO_STARTED;
            u.auto_pulled = false;
        } else if (u.file.spec.before_local_fs) {
            u.svc.target = FARO_STARTED;
            u.auto_pulled = false;
        }
    }
    advance();
    return true;
}

}  // namespace faro
