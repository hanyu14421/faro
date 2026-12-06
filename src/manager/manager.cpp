// Faro — supervisor implementation.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"
#include "manager/timer.hpp"

#include "manager/manager_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/reap.h"
#include "faro/spawn.h"

extern char **environ;

namespace faro {


Manager::Manager(faro_loop *loop, std::string units_dir, std::string log_dir,
                 std::string state_dir)
    : loop_(loop), units_dir_(std::move(units_dir)), log_dir_(std::move(log_dir)),
      state_dir_(std::move(state_dir)), boot_ns_(faro_now_ns())
{
    for (char **e = environ; e != nullptr && *e != nullptr; e++) {
        std::string item = *e;
        size_t eq = item.find('=');

        if (eq != std::string::npos) {
            detail::env_set(env_, item.substr(0, eq), item.substr(eq + 1));
        }
    }
    bool has_path = false;

    for (const auto &kv : env_) {
        if (kv.first == "PATH") {
            has_path = true;
            break;
        }
    }
    if (!has_path) {
        env_.emplace_back("PATH", FARO_DEFAULT_PATH);
    }
}

Manager::~Manager() = default;

void Manager::note(const char *level, const std::string &msg)
{
    (void)level;
    (void)fprintf(stderr, "faro: %s\n", msg.c_str());
}


namespace {

bool timer_file_ok(const UnitFile &file, std::string &err)
{
    if (file.kind != UnitKind::Timer) {
        return true;
    }
    for (const std::string &cal : file.timer.on_calendar) {
        if (!timer_calendar_valid(cal, err)) {
            return false;
        }
    }
    return true;
}

}  // namespace

int Manager::index_of_id(uint64_t id) const
{
    if (id == 0) {
        return -1;
    }
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int Manager::index_of(const std::string &name) const
{
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].key == name) {
            return static_cast<int>(i);
        }
    }
    std::string norm = strip_unit_suffix(name);
    bool want_timer = name.size() > 6 && name.compare(name.size() - 6, 6, ".timer") == 0;
    bool want_socket = name.size() > 7 && name.compare(name.size() - 7, 7, ".socket") == 0;
    bool want_service = name.size() > 8 && name.compare(name.size() - 8, 8, ".service") == 0;
    bool want_target = name.size() > 7 && name.compare(name.size() - 7, 7, ".target") == 0;
    bool want_mount = name.size() > 6 && name.compare(name.size() - 6, 6, ".mount") == 0;
    bool want_swap = name.size() > 5 && name.compare(name.size() - 5, 5, ".swap") == 0;
    int service = -1;
    int timer = -1;
    int sock = -1;
    int target = -1;
    int mount = -1;
    int swap = -1;

    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].file.name != norm) {
            continue;
        }
        if (units_[i].file.kind == UnitKind::Swap) {
            if (want_swap) {
                return static_cast<int>(i);
            }
            if (swap < 0) {
                swap = static_cast<int>(i);
            }
        } else if (units_[i].file.kind == UnitKind::Mount) {
            if (want_mount) {
                return static_cast<int>(i);
            }
            if (mount < 0) {
                mount = static_cast<int>(i);
            }
        } else if (units_[i].file.kind == UnitKind::Timer) {
            if (want_timer) {
                return static_cast<int>(i);
            }
            if (timer < 0) {
                timer = static_cast<int>(i);
            }
        } else if (units_[i].file.kind == UnitKind::Socket) {
            if (want_socket) {
                return static_cast<int>(i);
            }
            if (sock < 0) {
                sock = static_cast<int>(i);
            }
        } else if (units_[i].file.kind == UnitKind::Target) {
            if (want_target) {
                return static_cast<int>(i);
            }
            if (target < 0) {
                target = static_cast<int>(i);
            }
        } else if (service < 0) {
            service = static_cast<int>(i);
        }
    }
    if (want_swap && swap >= 0) {
        return swap;
    }
    if (want_mount && mount >= 0) {
        return mount;
    }
    if (want_target && target >= 0) {
        return target;
    }
    if (want_service && service >= 0) {
        return service;
    }
    if (service >= 0) {
        return service;
    }
    if (sock >= 0) {
        return sock;
    }
    if (target >= 0) {
        return target;
    }
    if (mount >= 0) {
        return mount;
    }
    if (swap >= 0) {
        return swap;
    }
    return timer;
}

bool Manager::load(std::string &err)
{
    std::error_code ec;
    std::vector<std::string> paths = detail::collect_units(units_dir_, ec);

    if (ec) {
        err = "cannot read units directory " + units_dir_ + ": " + ec.message();
        return false;
    }

    for (const auto &path : paths) {
        if (is_masked(base_name(path))) {
            note("INFO", "unit masked, not loading: " + base_name(path));
            continue;
        }
        UnitFile file = parse_unit_file(path);

        for (const auto &d : file.diags) {
            std::string text = std::string(severity_name(d.sev)) + " " + d.code;

            if (d.line > 0) {
                text += " (" + base_name(path) + ":" + std::to_string(d.line) + ")";
            }
            if (!d.key.empty()) {
                text += " [" + d.key + "]";
            }
            text += ": " + d.message;
            note(d.sev == Severity::Error ? "ERR" : "WARN", text);
        }
        if (!file.ok()) {
            note("ERR", "skipping invalid unit " + base_name(path));
            continue;
        }
        std::string timer_err;

        if (!timer_file_ok(file, timer_err)) {
            note("ERR", "skipping invalid timer " + base_name(path) + ": " + timer_err);
            continue;
        }

        std::string key = file.name + kind_suffix(file.kind);
        bool dup = false;

        for (const auto &existing : units_) {
            if (existing.key == key) {
                dup = true;
            }
        }
        if (dup) {
            note("ERR", "duplicate unit definition: " + key);
            continue;
        }
        Unit u;
        u.id = next_id_++;
        u.key = key;
        u.file = std::move(file);
        faro_service_init(&u.svc, u.file.name.c_str(),
                          u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                          : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                          : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                   : FARO_TYPE_PROCESS);
        u.log_path = u.file.spec.logfile.empty()
                        ? log_dir_ + "/" +
                              (u.file.kind == UnitKind::Timer ? u.key : u.file.name) + ".log"
                        : u.file.spec.logfile;
        units_.push_back(std::move(u));
    }

    resolve_deps(err);
    resolve_log_targets();
    return true;
}

bool Manager::boot_transaction_failed(std::string &reason) const
{
    if (boot_failure_.empty()) {
        return false;
    }
    reason = boot_failure_;
    return true;
}

bool Manager::reload(std::string &err)
{
    std::error_code ec;
    std::vector<std::string> paths = detail::collect_units(units_dir_, ec);

    if (ec) {
        err = "cannot read units directory " + units_dir_ + ": " + ec.message();
        return false;
    }

    std::vector<Unit> old = std::move(units_);
    std::vector<std::string> old_names;
    for (auto &u : old) {
        old_names.push_back(u.svc.name);
    }
    units_.clear();

    for (const auto &path : paths) {
        if (is_masked(base_name(path))) {
            note("INFO", "unit masked, not loading: " + base_name(path));
            continue;
        }
        UnitFile file = parse_unit_file(path);

        for (const auto &d : file.diags) {
            if (d.sev == Severity::Error) {
                note("ERR", std::string(d.code) + ": " + d.message + " (" + base_name(path) + ")");
            }
        }
        if (!file.ok()) {
            note("ERR", "skipping invalid unit " + base_name(path));
            continue;
        }
        std::string timer_err;

        if (!timer_file_ok(file, timer_err)) {
            note("ERR", "skipping invalid timer " + base_name(path) + ": " + timer_err);
            continue;
        }

        Unit u;
        u.key = file.name + kind_suffix(file.kind);
        auto it = std::find_if(old.begin(), old.end(), [&](const Unit &o) {
            return o.key == file.name + kind_suffix(file.kind);
        });
        std::string previous_type;

        if (it != old.end()) {
            u = *it;
            previous_type = type_name(it->file.spec.type);
            SvcType old_type = it->file.spec.type;
            bool type_changed = old_type != file.spec.type;

            if (u.svc.state != FARO_STOPPED && type_changed) {
                note("WARN", "unit " + file.name + ": Type= change ignored while running");
                file.spec.type = old_type;
                type_changed = false;
            }
            u.file = std::move(file);
            if (type_changed) {
                /* A stopped unit may switch type.  The runtime type and the
                 * one-shot completion marker belong to the old definition;
                 * carrying either across would misclassify the new service. */
                u.svc.type = u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                            : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                            : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                     : FARO_TYPE_PROCESS;
                u.completed_one_shot = false;
                u.triggered = false;
            }
        } else {
            u.file = std::move(file);
            u.id = next_id_++;
            faro_service_init(&u.svc, u.file.name.c_str(),
                              u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                              : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                              : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                       : FARO_TYPE_PROCESS);
        }
        if (u.completed_one_shot &&
            (u.file.spec.type != SvcType::Scripted || u.file.spec.remain_after_exit)) {
            u.completed_one_shot = false;
        }
        (void)previous_type;
        u.log_path = u.file.spec.logfile.empty()
                        ? log_dir_ + "/" +
                              (u.file.kind == UnitKind::Timer ? u.key : u.file.name) + ".log"
                        : u.file.spec.logfile;
        units_.push_back(std::move(u));
    }

    for (auto &o : old) {
        /* A timed-out mount can be STOPPED while its helper is still alive
         * (mount_orphan).  Dropping that unit would orphan the helper and the
         * late mount cleanup path.  Keep any unit with an in-flight helper. */
        if ((o.svc.state != FARO_STOPPED || o.mount_pid > 0 || o.mount_orphan ||
             o.generated) &&
            index_of(o.key) < 0) {
            note("WARN", "unit " + o.key +
                             ": unit file disappeared while active, keeping state");
            units_.push_back(std::move(o));
        }
    }

    /* Children and timers reference unit indices; remap or drop them. */
    for (auto it = children_.begin(); it != children_.end();) {
        if (it->second.unit >= 0 && it->second.unit < static_cast<int>(old_names.size())) {
            int idx = index_of(old_names[static_cast<size_t>(it->second.unit)]);

            if (idx >= 0) {
                it->second.unit = idx;
                ++it;
                continue;
            }
        }
        it = children_.erase(it);
    }
    for (auto &u : units_) {
        if (u.restart_timer >= 0) {
            detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.restart_timer));

            delete tag;
            u.restart_timer = -1;
        }
        if (u.stop_timer >= 0) {
            detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.stop_timer));

            delete tag;
            u.stop_timer = -1;
        }
    }

    resolve_deps(err);
    resolve_log_targets();
    if (!fstab_path_.empty()) {
        reloading_ = true;
        (void)load_fstab(fstab_path_, err);
        reloading_ = false;
    }
    note("INFO", "reload complete: " + std::to_string(units_.size()) +
                     " unit(s); new fstab mounts are loaded but not started");
    return true;
}

bool Manager::load_environment(const std::string &path, std::string &err)
{
    std::ifstream in(path);
    std::string line;

    if (!in) {
        note("INFO", "no environment file at " + path + ", using inherited environment");
        return true;
    }

    int line_no = 0;
    while (std::getline(in, line)) {
        line_no++;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line == "!clear") {
            env_.clear();
            continue;
        }
        if (line == "!import") {
            for (char **e = environ; e != nullptr && *e != nullptr; e++) {
                std::string item = *e;
                size_t eq = item.find('=');

                if (eq != std::string::npos) {
                    set_env(item.substr(0, eq), item.substr(eq + 1));
                }
            }
            continue;
        }
        if (line.compare(0, 7, "!unset ") == 0) {
            unset_env(line.substr(7));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            err = path + ":" + std::to_string(line_no) + ": expected NAME=value";
            return false;
        }
        set_env(line.substr(0, eq), line.substr(eq + 1));
    }
    return true;
}

void Manager::resolve_log_targets()
{
    for (size_t i = 0; i < units_.size(); ++i) {
        Unit &u = units_[i];

        if (u.file.spec.log_to.empty()) {
            continue;
        }

        std::string name = u.file.spec.log_to;
        int target = index_of(name);
        size_t hops = 0;

        while (target >= 0 && !units_[static_cast<size_t>(target)].file.spec.log_to.empty() &&
               hops++ < units_.size()) {
            name = units_[static_cast<size_t>(target)].file.spec.log_to;
            target = index_of(name);
        }

        if (target >= 0 && target != static_cast<int>(i) &&
            hops <= units_.size()) {
            u.log_path = units_[static_cast<size_t>(target)].log_path;
        } else {
            note("W", "faro-log-to: cannot resolve " + u.file.spec.log_to +
                          " for " + u.file.name + "; keeping own log");
        }
    }
}

void Manager::resolve_deps(std::string &err)
{
    (void)err;
    canonicalize_unit_paths();
    link_mount_parents();
    link_service_mounts_for();
    link_swap_file_mounts();
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        u.reqs.clear();
        u.wants.clear();
        u.milestones.clear();
        u.after.clear();

        auto resolve = [&](const std::vector<std::string> &names, std::vector<int> &out) {
            for (const auto &n : names) {
                int idx = index_of(n);

                if (idx < 0) {
                    note("ERR", "unit " + std::string(u.svc.name) + ": dependency not found: " + n);
                } else if (idx != static_cast<int>(i)) {
                    out.push_back(idx);
                }
            }
        };

        resolve(u.file.spec.requires_names, u.reqs);
        resolve(u.file.spec.wants_names, u.wants);
        resolve(u.file.spec.milestones_names, u.milestones);
        resolve(u.file.spec.after_names, u.after);
    }

    /* Before= is the reverse of After=: no start dependency, only ordering. */
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        for (const std::string &n : u.file.spec.before_names) {
            int idx = index_of(n);

            if (idx < 0) {
                note("WARN", "unit " + u.key + ": Before= target not found: " + n);
                continue;
            }
            if (idx == static_cast<int>(i)) {
                continue;
            }
            Unit &target = units_[static_cast<size_t>(idx)];

            if (std::find(target.after.begin(), target.after.end(), static_cast<int>(i)) ==
                target.after.end()) {
                target.after.push_back(static_cast<int>(i));
            }
        }
    }
}

void Manager::on_sigchld()
{
    faro_reap_children(detail::child_cb, this);
}

int Manager::start(const std::string &name, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not found: " + name;
        return -1;
    }
    Unit &u = units_[idx];

    if (!u.file.ok()) {
        err = "unit has load errors: " + name;
        return -1;
    }
    if (u.svc.pinned != 0) {
        err = "unit is pinned: " + name;
        return -1;
    }
    u.svc.target = FARO_STARTED;
    u.auto_pulled = false;
    u.svc.failed = 0;
    u.restart_count = 0;
    u.start_times.clear();
    advance();
    if (u.svc.failed != 0) {
        err = "unit did not start: " + name;
        return -1;
    }
    return 0;
}

int Manager::stop(const std::string &name, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not found: " + name;
        return -1;
    }
    for (size_t i = 0; i < units_.size(); i++) {
        if (i == static_cast<size_t>(idx)) {
            continue;
        }
        Unit &other = units_[i];

        if (!other.reqs.empty() &&
            std::find(other.reqs.begin(), other.reqs.end(), idx) != other.reqs.end() &&
            other.svc.state != FARO_STOPPED) {
            other.svc.target = FARO_STOPPED;
            stop_unit(static_cast<int>(i));
        }
    }
    stop_unit(idx);
    if (units_[idx].svc.state == FARO_STARTED && units_[idx].svc.failed != 0) {
        err = std::string(units_[idx].svc.name) + " is still active after stop";
        return -1;
    }
    return 0;
}

int Manager::trigger_unit(const std::string &name, bool on, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not found: " + name;
        return -1;
    }
    Unit &u = units_[idx];

    if (u.file.spec.type != SvcType::Triggered) {
        err = "unit is not triggered: " + name;
        return -1;
    }
    u.triggered = on;
    if (on) {
        u.auto_pulled = false;
        if (u.svc.state == FARO_STARTING) {
            u.svc.state = FARO_STARTED;
        }
        u.svc.target = FARO_STARTED;
        u.svc.failed = 0;
    } else if (u.svc.state != FARO_STOPPED) {
        stop_unit(idx);
    }
    advance();
    return 0;
}

int Manager::release_unit(const std::string &name, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not found: " + name;
        return -1;
    }
    Unit &u = units_[idx];

    /* Dropping the explicit activation does not stop a unit that another
     * active unit still depends on.  It does make the unit releasable when
     * that last dependent goes away. */
    u.auto_pulled = true;
    if (u.svc.state != FARO_STOPPED && !has_active_dependent(idx)) {
        u.svc.target = FARO_STOPPED;
        stop_unit(idx);
        if (u.svc.state == FARO_STARTED && u.svc.failed != 0) {
            err = std::string(u.svc.name) + " is still active after release";
            return -1;
        }
    }
    return 0;
}

int Manager::restart_service(const std::string &name, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not found: " + name;
        return -1;
    }
    if (units_[idx].svc.pinned != 0) {
        err = "unit is pinned: " + name;
        return -1;
    }
    units_[idx].restart_after_stop = true;
    units_[idx].auto_pulled = false;
    /* dinit prepared-by: restarting the dependent also restarts its
     * preparation service.  Stopping it here makes the activation pass that
     * follows restart it before the dependent comes back. */
    for (const auto &prep_name : units_[idx].file.spec.prepared_names) {
        int prep = index_of(prep_name);

        if (prep >= 0 && prep != idx) {
            stop_unit(prep);
        }
    }
    stop_unit(idx);
    if (units_[idx].svc.state == FARO_STOPPED) {
        units_[idx].restart_after_stop = false;
        for (const auto &prep_name : units_[idx].file.spec.prepared_names) {
            int prep = index_of(prep_name);

            if (prep < 0 || prep == idx) {
                continue;
            }
            Unit &p = units_[static_cast<size_t>(prep)];

            if (p.svc.state == FARO_STOPPED) {
                p.completed_one_shot = false;
                p.svc.target = FARO_STARTED;
                (void)start_unit(prep);
            }
        }
        units_[idx].svc.target = FARO_STARTED;
        (void)start_unit(idx);
        advance();
    }
    return 0;
}

int Manager::signal_unit(const std::string &name, int signo, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not found: " + name;
        return -1;
    }
    if (units_[idx].svc.pid <= 0) {
        err = "unit is not running: " + name;
        return -1;
    }
    if (faro_signal_service_mode(units_[idx].svc.pid, signo,
                                 units_[idx].file.spec.signal_process_only ? 0 : 1) < 0) {
        err = "cannot signal unit: " + name;
        return -1;
    }
    return 0;
}

int Manager::add_dep(int idx, const std::string &kind, const std::string &dep, std::string &err)
{
    int dep_idx = index_of(dep);

    if (dep_idx < 0) {
        err = "dependency not found: " + dep;
        return -1;
    }
    if (dep_idx == idx) {
        err = "unit cannot depend on itself";
        return -1;
    }

    std::vector<int> *list = nullptr;
    if (kind == "requires" || kind == "require") {
        list = &units_[static_cast<size_t>(idx)].reqs;
    } else if (kind == "wants" || kind == "want") {
        list = &units_[static_cast<size_t>(idx)].wants;
    } else if (kind == "after") {
        list = &units_[static_cast<size_t>(idx)].after;
    } else {
        err = "unknown dependency kind: " + kind;
        return -1;
    }
    if (std::find(list->begin(), list->end(), dep_idx) == list->end()) {
        list->push_back(dep_idx);
    }
    return 0;
}

int Manager::rm_dep(int idx, const std::string &kind, const std::string &dep, std::string &err)
{
    int dep_idx = index_of(dep);

    if (dep_idx < 0) {
        err = "dependency not found: " + dep;
        return -1;
    }

    std::vector<int> *list = nullptr;
    if (kind == "requires" || kind == "require") {
        list = &units_[static_cast<size_t>(idx)].reqs;
    } else if (kind == "wants" || kind == "want") {
        list = &units_[static_cast<size_t>(idx)].wants;
    } else if (kind == "after") {
        list = &units_[static_cast<size_t>(idx)].after;
    } else {
        err = "unknown dependency kind: " + kind;
        return -1;
    }
    list->erase(std::remove(list->begin(), list->end(), dep_idx), list->end());
    return 0;
}

void Manager::shutdown(ShutdownAction action)
{
    shutdown_action_ = action;
    shutting_down_ = true;
    /* Do not stop everything at once: mounts must stay alive until the
     * services that use them are gone.  advance_shutdown() walks the
     * dependency graph from leaves to roots. */
    advance_shutdown();
}

void Manager::advance_shutdown()
{
    for (int iter = 0; iter < 64; iter++) {
        bool running = false;
        bool progress = false;

        for (size_t i = 0; i < units_.size(); i++) {
            Unit &u = units_[i];

            if (u.svc.state == FARO_STOPPED) {
                continue;
            }
            running = true;
            if (u.svc.target == FARO_STOPPED) {
                /* A failed unmount from a normal stop leaves STARTED with
                 * target STOPPED.  Entering shutdown must retry it, otherwise
                 * it is never scheduled again and finished() never returns. */
                if (u.svc.failed != 0 &&
                    (u.file.kind == UnitKind::Mount || u.file.kind == UnitKind::Swap)) {
                    stop_unit(static_cast<int>(i));
                    progress = true;
                }
                continue;
            }
            bool needed = false;

            for (size_t j = 0; j < units_.size(); j++) {
                if (i == j || units_[j].svc.state == FARO_STOPPED) {
                    continue;
                }
                const Unit &other = units_[j];

                if (std::find(other.reqs.begin(), other.reqs.end(), static_cast<int>(i)) !=
                        other.reqs.end() ||
                    std::find(other.wants.begin(), other.wants.end(), static_cast<int>(i)) !=
                        other.wants.end() ||
                    std::find(other.milestones.begin(), other.milestones.end(),
                              static_cast<int>(i)) != other.milestones.end() ||
                    std::find(other.after.begin(), other.after.end(), static_cast<int>(i)) !=
                        other.after.end()) {
                    needed = true;
                    break;
                }
            }
            if (!needed) {
                u.svc.target = FARO_STOPPED;
                stop_unit(static_cast<int>(i));
                progress = true;
            }
        }
        if (!running) {
            return;
        }
        if (!progress) {
            /* A dependency cycle must not keep PID 1 alive forever.  Stop the
             * remaining units unconditionally; the kernel will clean up any
             * truly unkillable process after PID 1 exits. */
            for (size_t i = 0; i < units_.size(); i++) {
                if (units_[i].svc.state != FARO_STOPPED &&
                    units_[i].svc.target != FARO_STOPPED) {
                    units_[i].svc.target = FARO_STOPPED;
                    stop_unit(static_cast<int>(i));
                }
            }
            return;
        }
    }
}

bool Manager::finished() const
{
    for (const auto &u : units_) {
        if (u.svc.state != FARO_STOPPED) {
            return false;
        }
    }
    return true;
}

void Manager::advance()
{
    if (shutting_down_) {
        advance_shutdown();
        publish_events();
        return;
    }
    for (int iter = 0; iter < 32; iter++) {
        bool changed = false;

        for (size_t i = 0; i < units_.size(); i++) {
            Unit &u = units_[i];

            if (u.svc.state != FARO_STOPPED || u.svc.target != FARO_STARTED) {
                continue;
            }
            if (u.svc.failed != 0 || u.svc.pinned != 0) {
                continue;
            }

            bool blocked = false;
            bool broken = false;
            bool deps_ready = true;
            for (int dep : u.reqs) {
                Unit &d = units_[static_cast<size_t>(dep)];

                if (d.svc.state != FARO_STARTED && !d.completed_one_shot) {
                    deps_ready = false;
                }
            }
            for (int dep : u.milestones) {
                Unit &d = units_[static_cast<size_t>(dep)];

                if (d.svc.state != FARO_STARTED && !d.completed_one_shot) {
                    deps_ready = false;
                }
            }
            for (int dep : u.reqs) {
                Unit &d = units_[static_cast<size_t>(dep)];

                if (d.completed_one_shot) {
                    continue;
                }
                if (d.svc.state != FARO_STARTED) {
                    if (d.svc.failed != 0) {
                        broken = true;
                    } else {
                        if (d.svc.target != FARO_STARTED) {
                            d.svc.target = FARO_STARTED;
                            d.auto_pulled = true;
                        }
                        blocked = true;
                        changed = true;
                    }
                }
            }
            for (int dep : u.wants) {
                Unit &d = units_[static_cast<size_t>(dep)];

                /* dinit waits-for: pull the unit in and wait until its start
                 * attempt finishes (success or failure); failure does not
                 * block the waiter.  A scripted unit has no long-lived
                 * process: a successful run leaves it STOPPED with a
                 * generation, which is a completed start, not an idle unit
                 * that must be pulled again. */
                if (d.completed_one_shot) {
                    continue;
                }
                if (u.gate_wants && !deps_ready) {
                    break;
                }
                if (d.svc.state == FARO_STOPPED && d.svc.failed == 0) {
                    if (d.svc.target != FARO_STARTED) {
                        d.svc.target = FARO_STARTED;
                        d.auto_pulled = true;
                    }
                    changed = true;
                }
                if (d.svc.state != FARO_STARTED && d.svc.failed == 0) {
                    blocked = true;
                }
            }
            for (int dep : u.milestones) {
                Unit &d = units_[static_cast<size_t>(dep)];

                /* dinit depends-ms: must start successfully before we do. */
                if (d.completed_one_shot) {
                    continue;
                }
                if (d.svc.state != FARO_STARTED) {
                    if (d.svc.failed != 0) {
                        broken = true;
                    } else {
                        if (d.svc.state == FARO_STOPPED) {
                            if (d.svc.target != FARO_STARTED) {
                                d.svc.target = FARO_STARTED;
                                d.auto_pulled = true;
                            }
                        }
                        blocked = true;
                        changed = true;
                    }
                }
            }
            for (int dep : u.after) {
                Unit &d = units_[static_cast<size_t>(dep)];

                /* Ordering only: wait for an activation already in progress,
                 * but do not pull in an inactive unit (that is Requires/Wants). */
                if (d.svc.state == FARO_STARTING ||
                    (d.svc.state == FARO_STOPPED && d.svc.target == FARO_STARTED)) {
                    blocked = true;
                    break;
                }
            }
            if (broken) {
                fail_start(static_cast<int>(i), "required dependency failed");
                changed = true;
                continue;
            }
            if (blocked) {
                continue;
            }
            if (start_unit(static_cast<int>(i)) == 0) {
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }
    advance_sockets();
    advance_timers();
    publish_events();
}

}  // namespace faro
