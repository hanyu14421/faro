// Faro — process lifecycle: spawn chains, exit handling, stop/restart.
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <pwd.h>
#include <grp.h>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/spawn.h"
#include "manager/cgroup.hpp"
#include "manager/manager_internal.hpp"
#include "manager/manager.hpp"
#include "manager/spawn_internal.hpp"

namespace faro {

int Manager::start_unit(int idx)
{
    Unit &u = units_[idx];

    if (!u.missing_reqs.empty()) {
        std::string missing;
        for (const auto &dep : u.missing_reqs) {
            if (!missing.empty()) {
                missing += ", ";
            }
            missing += dep;
        }
        fail_start(idx, "required dependency not found: " + missing, false);
        return -1;
    }
    /* dinit: a stop-pinned service is never marked active, including when a
     * hard dependent pulls it in.  The dependent then stays blocked instead
     * of starting on top of a service the operator pinned down. */
    if (u.svc.pinned == FARO_PIN_STOPPED) {
        return 0;
    }
    /* An explicit start supersedes a delayed automatic retry. */
    cancel_restart_timer(idx);
    u.completed_one_shot = false;
    u.failure_propagated = false;
    u.stop_propagated = false;
    u.stop_deferred = false;
    u.keep_failed_after_stop = false;
    u.restart_hold = false;
    if (u.file.kind == UnitKind::Target) {
        u.svc.target = FARO_STARTED;
        u.svc.failed = 0;
        u.stage = Stage::None;
        if (u.file.spec.type == SvcType::Triggered && !u.triggered) {
            u.svc.state = FARO_STARTING;
        } else {
            u.svc.state = FARO_STARTED;
        }
        if (u.svc.state == FARO_STARTED &&
            (u.key == "network.target" || u.key == "network-online.target")) {
            start_fstab_network_mounts();
        }
        return 0;
    }
    if (u.file.kind == UnitKind::Timer) {
        return start_timer(idx);
    }
    if (u.file.kind == UnitKind::Socket) {
        return start_socket(idx);
    }
    if (u.file.kind == UnitKind::Mount) {
        return start_mount(idx);
    }
    if (u.file.kind == UnitKind::Swap) {
        return start_swap(idx);
    }
    if (u.svc.state != FARO_STOPPED &&
        !(u.smooth_restarting && u.svc.state == FARO_STARTING)) {
        return 0;
    }
    std::string cycle;

    if (!hard_dependency_cycle(cycle)) {
        note("ERR", cycle);
        u.svc.state = FARO_STOPPED;
        u.svc.target = FARO_STOPPED;
        u.svc.failed = 1;
        return -1;
    }
    close_notify(idx);
        close_ready(idx);
    cancel_bg_poll(idx);
    u.smooth_restarting = false;
    u.start_times.push_back(faro_now_ns());
    u.start_attempt_recorded = true;
    u.svc.state = FARO_STARTING;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    u.stage = Stage::Pre;
    u.step = 0;
    arm_start_timer(idx);
    spawn_next(idx);
    /* ExecStartPost is still part of the start attempt.  Keep the start
     * timeout armed until the hook has completed (spawn_post cancels it when
     * there is no hook, and the Post exit path cancels it on completion). */
    if (u.svc.state == FARO_STARTED && u.stage != Stage::Post) {
        cancel_start_timer(idx);
    }
    return (u.svc.state == FARO_STOPPED) ? -1 : 0;
}

void Manager::arm_start_timer(int idx)
{
    Unit &u = units_[idx];

    if (u.file.spec.start_timeout_sec <= 0 || u.start_timer >= 0) {
        return;
    }
    detail::TimerTag *tag = new detail::TimerTag{this, u.id, false};
    uint64_t timeout_ns =
        static_cast<uint64_t>(u.file.spec.start_timeout_sec) * k_ns_per_sec;
    uint64_t deadline = faro_now_ns() + timeout_ns;

    u.start_deadline_ns = deadline;
    u.start_timer = faro_loop_add_timer(loop_, deadline, detail::start_timer_cb, tag);
    if (u.start_timer < 0) {
        delete tag;
        note("ERR", "unit " + std::string(u.svc.name) +
                         ": no timer slot for start timeout; "
                         "manager tick will enforce the deadline");
    }
}

void Manager::cancel_start_timer(int idx)
{
    Unit &u = units_[idx];

    u.start_deadline_ns = 0;
    if (u.start_timer < 0) {
        return;
    }
    detail::TimerTag *tag =
        static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.start_timer));

    delete tag;
    u.start_timer = -1;
}

void Manager::handle_start_timer(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.start_timer = -1;
    u.start_deadline_ns = 0;
    if (u.svc.state != FARO_STARTING && !(u.svc.state == FARO_STARTED && u.stage == Stage::Post)) {
        return;
    }
    if (u.main_pid > 0) {
        (void)signal_main(u, SIGKILL, !u.file.spec.signal_process_only);
    }
    if (u.aux_pid > 0) {
        (void)faro_signal_service(u.aux_pid, SIGKILL);
    }
    if (u.svc.pid > 0 && u.svc.pid != u.main_pid) {
        (void)faro_signal_service(u.svc.pid, SIGKILL);
    }
    fail_start(idx, "start timed out");
}

void Manager::chain_after_exit(int idx)
{
    Unit &u = units_[idx];

    if (u.file.spec.chain_to.empty() || u.svc.target == FARO_STOPPED) {
        return;
    }
    int ci = index_of(u.file.spec.chain_to);

    if (ci < 0 || ci == idx) {
        note("WARN", "unit " + std::string(u.svc.name) + ": chain-to target not found: " +
                         u.file.spec.chain_to);
        return;
    }
    units_[static_cast<size_t>(ci)].svc.target = FARO_STARTED;
    units_[static_cast<size_t>(ci)].svc.failed = 0;
    (void)start_unit(ci);
    advance();
}

void Manager::finalize_scripted(int idx)
{
    Unit &u = units_[idx];
    bool failed = detail::exit_is_failure(u.file.spec, u.main_status);
    bool retry = detail::restart_wanted(u.file.spec, failed, u.main_status);

    u.stage = Stage::None;
    cancel_start_timer(idx);
    u.svc.last_status = u.main_status;
    u.svc.state = FARO_STOPPED;
    u.svc.failed = failed ? 1 : 0;

    if (!failed && u.file.spec.remain_after_exit) {
        u.svc.state = FARO_STARTED;
        u.svc.target = FARO_STARTED;
        return;
    }
    if (u.svc.target == FARO_STARTED && retry && restart_allowed(idx)) {
        if (!u.file.spec.smooth_recovery) {
            hold_restart_subtree(idx);
            stop_dependents_for_restart(idx);
        }
        u.restart_count++;
        u.svc.target = FARO_STARTED;
        note("INFO", "unit " + std::string(u.svc.name) + ": restarting scripted unit");
        arm_restart(idx);
        return;
    }
    if (u.svc.target == FARO_STARTED && retry) {
        note("ERR", "unit " + std::string(u.svc.name) + ": restart limit reached");
    }
    if (failed) {
        note("ERR", "unit " + std::string(u.svc.name) + ": script exited with status " +
                        std::to_string(u.main_status));
        if (u.file.spec.always_chain && u.svc.target == FARO_STARTED) {
            chain_after_exit(idx);
        }
        u.svc.target = FARO_STOPPED;
        release_dependencies(idx);
        return;
    }
    u.completed_one_shot = (u.svc.target == FARO_STARTED);
    if (u.completed_one_shot) {
        chain_after_exit(idx);
    }
    u.svc.target = FARO_STOPPED;
    release_dependencies(idx);
    if (u.completed_one_shot) {
        /* Let a waiter blocked only on this one-shot continue. */
        advance();
    }
}

bool Manager::restart_allowed(int idx)
{
    Unit &u = units_[idx];
    int burst = u.file.spec.start_limit_burst > 0 ? u.file.spec.start_limit_burst
                                                  : u.file.spec.restart_limit;

    if (u.file.spec.start_limit_interval_sec <= 0.0) {
        return u.restart_count < burst;
    }

    /* Values near 2^64 nanoseconds are centuries long in practice; clamp
     * instead of invoking undefined behaviour in the double-to-integer cast.
     * The comparison also catches NaN and infinity. */
    constexpr double k_max_window_sec = 1.8e10;
    double interval = u.file.spec.start_limit_interval_sec;
    uint64_t window = !(interval < k_max_window_sec)
                          ? UINT64_MAX
                          : static_cast<uint64_t>(interval * 1e9);
    uint64_t now = faro_now_ns();
    size_t keep = 0;

    for (size_t i = 0; i < u.start_times.size(); i++) {
        if (now - u.start_times[i] <= window) {
            u.start_times[keep++] = u.start_times[i];
        }
    }
    u.start_times.resize(keep);
    return static_cast<int>(u.start_times.size()) < burst;
}

void Manager::fail_start(int idx, const std::string &why, bool allow_restart)
{
    Unit &u = units_[idx];

    /* Several paths can report the same failed attempt (advance sees the
     * broken dependency, then sweep_failures propagates it).  A retry that is
     * already scheduled or a restart already waiting for the old process must
     * not be replaced by a second one, or the limit is consumed twice and two
     * restart timers are created. */
    if (u.restart_pending || u.restart_after_stop) {
        if (u.main_pid > 0 || u.svc.pid > 0 || u.aux_pid > 0) {
            u.svc.target = FARO_STOPPED;
            stop_unit(idx);
        }
        return;
    }
    bool pin_cleared = false;

    if (u.svc.pinned == FARO_PIN_STARTED) {
        /* dinit clears a start pin when the pinned service fails to start,
         * whichever path detected the failure. */
        u.svc.pinned = FARO_PIN_NONE;
        refresh_pin_propagation();
        pin_cleared = true;
        note("INFO", "unit " + std::string(u.svc.name) +
                         ": pin removed after failed start");
    }
    bool wanted = u.svc.target == FARO_STARTED;
    bool retry = allow_restart &&
                 (u.file.spec.restart == RestartPolicy::Always ||
                  u.file.spec.restart == RestartPolicy::OnFailure ||
                  u.file.spec.restart == RestartPolicy::OnAbnormal);
    if (pin_cleared && retry) {
        /* The pin used to protect this unit and its dependency subtree from
         * stopping.  Once it is gone, an automatic restart racing the
         * dependent teardown can stop and start the same subtree repeatedly.
         * Do not retry in the failure stack that removed the pin: leave the
         * unit stopped so a later explicit start (or dependency activation)
         * can make a clean decision. */
        note("INFO", "unit " + std::string(u.svc.name) +
                         ": automatic restart suppressed after pin removal");
        retry = false;
    }
    bool running = u.main_pid > 0 || u.svc.pid > 0 || u.aux_pid > 0;

    if (!u.start_attempt_recorded && u.svc.target == FARO_STARTED) {
        /* A unit can fail before spawning because a dependency failed.  That
         * attempt never reached start_unit's accounting, but it still counts
         * against restart-limit-count; otherwise dependency failures retry
         * forever while start_times stays empty. */
        u.start_times.push_back(faro_now_ns());
        u.start_attempt_recorded = true;
    }
    u.svc.failed = 1;
    u.svc.last_status = 1;
    u.failure_propagated = false;
    u.stage = Stage::None;
    cancel_bg_poll(idx);
    cancel_restart_timer(idx);
    cancel_start_timer(idx);
    cancel_stop_timer(idx);
    close_notify(idx);
    close_ready(idx);
    note("ERR", "unit " + std::string(u.svc.name) + " failed to start: " + why);
    if (boot_failure_.empty()) {
        if (u.file.kind == UnitKind::Mount && mount_is_emergency(u.file.mount)) {
            boot_failure_ = "required mount " + u.key + " failed: " + why;
        } else if (u.key == "local-fs.target") {
            boot_failure_ = "local-fs.target failed: " + why;
        }
    }

    if (running) {
        /* The main process is still alive (for example ExecStartPost failed,
         * or readiness was withdrawn).  Stop it before deciding the final
         * state; otherwise a restart would race with the old process. */
        if (wanted && retry && restart_allowed(idx)) {
            if (!u.file.spec.smooth_recovery) {
                hold_restart_subtree(idx);
                stop_dependents_for_restart(idx);
            }
            u.restart_count++;
            u.restart_after_stop = true;
            u.svc.target = FARO_STOPPED;
            note("INFO", "unit " + std::string(u.svc.name) +
                             ": restarting after failed start");
        } else {
            if (wanted && retry) {
                note("ERR", "unit " + std::string(u.svc.name) +
                                 ": restart limit reached");
            }
            u.keep_failed_after_stop = true;
            u.svc.target = FARO_STOPPED;
        }
        stop_unit(idx);
        return;
    }

    u.svc.state = FARO_STOPPED;
    if (wanted && retry && restart_allowed(idx)) {
        if (!u.file.spec.smooth_recovery) {
            hold_restart_subtree(idx);
            stop_dependents_for_restart(idx);
        }
        u.restart_count++;
        u.svc.target = FARO_STARTED;
        arm_restart(idx);
    } else {
        if (wanted && retry) {
            note("ERR", "unit " + std::string(u.svc.name) + ": restart limit reached");
        }
        u.svc.target = FARO_STOPPED;
        release_dependencies(idx);
    }
}

void Manager::cancel_restart_timer(int idx)
{
    Unit &u = units_[idx];

    if (u.restart_timer >= 0) {
        detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.restart_timer));

        delete tag;
        u.restart_timer = -1;
    }
    u.restart_pending = false;
    u.restart_deadline_ns = 0;
}

void Manager::cancel_stop_timer(int idx)
{
    Unit &u = units_[idx];

    if (u.stop_timer < 0) {
        return;
    }
    detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.stop_timer));

    delete tag;
    u.stop_timer = -1;
}

void Manager::arm_stop_timer(int idx, uint64_t delay_ns)
{
    Unit &u = units_[idx];

    if (u.stop_timer >= 0) {
        return;
    }
    detail::TimerTag *tag = new detail::TimerTag{this, u.id, true};

    u.stop_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay_ns,
                                       detail::stop_timer_cb, tag);
    if (u.stop_timer < 0) {
        delete tag;
        note("ERR", "unit " + std::string(u.svc.name) +
                         ": no timer slot for stop timeout; "
                         "manager tick will enforce the deadline");
    }
}

void Manager::arm_restart(int idx)
{
    Unit &u = units_[idx];
    uint64_t delay_ns = static_cast<uint64_t>(std::max(0, u.file.spec.restart_sec)) * k_ns_per_sec;

    arm_restart_at(idx, faro_now_ns() + delay_ns);
}

void Manager::arm_restart_at(int idx, uint64_t deadline_ns)
{
    Unit &u = units_[idx];
    detail::TimerTag *tag = new detail::TimerTag{this, u.id, false};

    cancel_restart_timer(idx);
    u.restart_timer = faro_loop_add_timer(loop_, deadline_ns, detail::restart_timer_cb, tag);
    if (u.restart_timer < 0) {
        delete tag;
        note("ERR", "unit " + std::string(u.svc.name) +
                         ": no timer slot for restart; "
                         "manager tick will enforce the deadline");
    }
    u.restart_pending = true;
    u.restart_deadline_ns = deadline_ns;
}

int Manager::reload_unit(const std::string &name, std::string &err)
{
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not loaded: " + name, err);
    }
    Unit &u = units_[idx];

    if (u.file.kind != UnitKind::Service) {
        err = name + " is not a service";
        return -1;
    }
    if (u.file.spec.exec_reload.empty()) {
        err = name + " has no ExecReload=";
        return -1;
    }
    if (u.svc.state != FARO_STARTED) {
        err = name + " is not running";
        return -1;
    }
    if (u.aux_pid > 0 || u.stage == Stage::Post || u.stage == Stage::Stop ||
        u.stage == Stage::StopPost) {
        err = name + " has another lifecycle hook running";
        return -1;
    }
    if (spawn_command(idx, u.file.spec.exec_reload, Stage::Reload, nullptr) < 0) {
        err = "cannot spawn ExecReload for " + name;
        return -1;
    }
    return 0;
}


}  // namespace faro
