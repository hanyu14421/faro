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

namespace faro {
namespace detail {

bool read_pid_start_ticks(pid_t pid, uint64_t &out)
{
    return faro_read_pid_start_ticks(pid, &out) == 0;
}

}  // namespace detail

bool Manager::main_pid_current(const Unit &u) const
{
    if (u.main_pid <= 0) {
        return false;
    }
    if (u.main_pidfd < 0 && u.main_start_ticks == 0) {
        /* A directly spawned child is protected by parent-child
         * relationship until it is reaped. */
        return true;
    }
    const struct faro_pidref ref = {u.main_pid, u.main_start_ticks, u.main_pidfd};

    return faro_pidref_current(&ref) == 0;
}

int Manager::signal_main(const Unit &u, int signo, bool group) const
{
    if (!main_pid_current(u)) {
        return -ESRCH;
    }
    const struct faro_pidref ref = {u.main_pid, u.main_start_ticks, u.main_pidfd};

    if (!group) {
        int rc = faro_pidref_signal(&ref, signo);

        if (rc != -ENOSYS) {
            return rc;
        }
        return kill(u.main_pid, signo) == 0 ? 0 : -errno;
    }
    /* Linux has no pidfd equivalent for process groups.  Keep the group
     * semantics, but only after the leader identity was pinned. */
    if (u.main_pidfd >= 0 && faro_pidref_signal(&ref, signo) < 0) {
        return -ESRCH;
    }
    return kill(-u.main_pid, signo) == 0 ? 0 : -errno;
}

void Manager::clear_main_identity(Unit &u)
{
    struct faro_pidref ref = {u.main_pid, u.main_start_ticks, u.main_pidfd};

    faro_pidref_close(&ref);
    u.main_pid = 0;
    u.main_pidfd = -1;
    u.main_start_ticks = 0;
}

void Manager::on_sigchld()
{
    faro_reap_children(detail::child_cb, this);
}

int Manager::start(const std::string &name, std::string &err,
                   bool explicit_activation)
{
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0 && name.find('@') != std::string::npos) {
        if (instantiate(name, err) != 0) {
            return -1;
        }
        idx = index_of(name);
    }
    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not found: " + name, err);
    }
    Unit &u = units_[idx];

    if (!u.file.ok()) {
        err = "unit has load errors: " + name;
        return -1;
    }
    if (!u.missing_reqs.empty()) {
        std::string missing;
        for (const auto &dep : u.missing_reqs) {
            if (!missing.empty()) {
                missing += ", ";
            }
            missing += dep;
        }
        fail_start(idx, "required dependency not found: " + missing, false);
        return fail(OperationError::NotFound,
                    "unit " + name + " has missing required dependency: " +
                        missing, err);
    }
    if (u.svc.pinned == FARO_PIN_STOPPED) {
        return fail(OperationError::PinnedStopped,
                    "unit is pinned-stopped: " + name, err);
    }
    /* dinit's service_record::start only bails for pinned_stopped.  A
     * start-pinned unit that is not running can still be started; a running
     * one falls through as a no-op. */
    if (u.svc.state == FARO_STOPPING) {
        /* dinit keeps a pending STARTED target through STOPPING: finish the
         * old instance, then start a fresh one.  A plain target assignment
         * would be discarded when the old main process exits. */
        if (explicit_activation) {
            u.auto_pulled = false;
        }
        u.svc.target = FARO_STARTED;
        u.restart_after_stop = true;
        return 0;
    }
    if (u.svc.state == FARO_STARTED || u.svc.state == FARO_STARTING) {
        /* An explicit start promotes a unit that was only pulled in as a
         * dependency.  Without this it would be released when its old
         * dependent stops, despite the operator asking for it directly. */
        if (explicit_activation) {
            u.auto_pulled = false;
        }
        if (u.stop_deferred) {
            /* The process has not been signalled yet.  An explicit start can
             * still cancel the pending stop and keep the unit running. */
            u.stop_deferred = false;
            u.stop_propagated = false;
            /* Cancelling the pending stop also cancels the restart it was
             * deferred for; otherwise a later ordinary stop would see a
             * stale restart intent and resurrect the service. */
            u.restart_after_stop = false;
            u.svc.target = FARO_STARTED;
        }
        /* Otherwise this is a no-op.  Resetting the failure counters here
         * would let a caller clear the start-limit history without ever
         * stopping the service. */
        return 0;
    }
    std::string cycle;

    if (!hard_dependency_cycle(cycle)) {
        err = cycle;
        return -1;
    }
    u.svc.target = FARO_STARTED;
    u.auto_pulled = !explicit_activation;
    /* An explicit start supersedes any restart that was held waiting for
     * preparation units to stop. */
    u.restart_after_stop = false;
    u.restart_waiting_prepared = false;
    u.restart_prepared_pending.clear();
    u.svc.failed = 0;
    u.restart_count = 0;
    u.start_times.clear();
    u.start_attempt_recorded = false;
    advance();
    if (u.svc.failed != 0) {
        err = "unit did not start: " + name;
        return -1;
    }
    return 0;
}

int Manager::stop(const std::string &name, std::string &err, bool force)
{
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not found: " + name, err);
    }
    Unit &u = units_[idx];

    if (is_start_pinned(u) && u.svc.state != FARO_STOPPED) {
        /* Upstream dinit control rejects this with PINNEDSTARTED before it
         * touches activation; release is the path that drops activation. */
        return fail(OperationError::PinnedStarted,
                    "unit is pinned-started: " + name, err);
    }
    if (!force && has_live_hard_dependent(idx)) {
        return fail(OperationError::Dependents,
                    "unit has active hard dependents; use --force: " + name, err);
    }
    if (force && has_pinned_started_hard_dependent(idx)) {
        return fail(OperationError::Dependents,
                    "unit has a pinned-started hard dependent: " + name, err);
    }
    /* dinit's stop also drops explicit activation. */
    u.auto_pulled = true;
    stop_unit(idx);
    /* A stop that lands while the target is held at STOPPED for preparation
     * units must cancel that restart rather than resume it later. */
    if (units_[idx].svc.state == FARO_STOPPED && units_[idx].restart_waiting_prepared) {
        units_[idx].restart_waiting_prepared = false;
        units_[idx].restart_prepared_pending.clear();
    }
    if (units_[idx].svc.state == FARO_STARTED && units_[idx].svc.failed != 0) {
        err = std::string(units_[idx].svc.name) + " is still active after stop";
        return -1;
    }
    return 0;
}

int Manager::trigger_unit(const std::string &name, bool on, std::string &err)
{
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not found: " + name, err);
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
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not found: " + name, err);
    }
    Unit &u = units_[idx];

    /* Dropping the explicit activation does not stop a unit that another
     * active unit still depends on.  It does make the unit releasable when
     * that last dependent goes away. */
    u.auto_pulled = true;
    if (u.svc.pinned != FARO_PIN_NONE) {
        return 0;
    }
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

int Manager::restart_service(const std::string &name, std::string &err, bool force)
{
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not found: " + name, err);
    }
    Unit &u = units_[idx];

    if (is_start_pinned(u)) {
        return fail(OperationError::PinnedStarted,
                    "unit is pinned-started: " + name, err);
    }
    if (u.svc.pinned != FARO_PIN_NONE) {
        return fail(u.svc.pinned == FARO_PIN_STOPPED ? OperationError::PinnedStopped
                                                     : OperationError::PinnedStarted,
                    "unit is pinned: " + name, err);
    }
    if (u.svc.state != FARO_STARTED) {
        /* dinit service_record::restart only accepts STARTED; do not turn a
         * restart request into an implicit start or a transition rewrite. */
        err = "unit is not started: " + name;
        return -1;
    }
    if (!force && has_live_hard_dependent(idx)) {
        return fail(OperationError::Dependents,
                    "unit has active hard dependents; use --force: " + name, err);
    }
    if (force && has_pinned_started_hard_dependent(idx)) {
        return fail(OperationError::Dependents,
                    "unit has a pinned-started hard dependent: " + name, err);
    }
    u.restart_after_stop = true;
    /* dinit restart does not alter explicit activation ownership.  A manual
     * --force restart must cascade even when the service itself would use
     * smooth recovery for an automatic process death. */
    if (force) {
        hold_restart_subtree(idx);
        stop_dependents_for_restart(idx);
    }
    if (has_live_hard_dependent(idx)) {
        /* The dependents have been asked to stop, not necessarily reaped.
         * Keep the dependency running until they actually leave, then let
         * resume_deferred_stops() finish the restart. */
        u.stop_deferred = true;
        u.svc.target = FARO_STOPPED;
        return 0;
    }
    stop_unit(idx);
    if (units_[idx].svc.state == FARO_STOPPED) {
        begin_restart_after_stop(idx);
        advance();
    }
    return 0;
}

int Manager::signal_unit(const std::string &name, int signo, std::string &err)
{
    operation_error_ = OperationError::Generic;
    int idx = index_of(name);

    if (idx < 0) {
        return fail(OperationError::NotFound, "unit not found: " + name, err);
    }
    if (units_[idx].svc.pid <= 0) {
        return fail(OperationError::SignalNoPid, "unit is not running: " + name, err);
    }
    if (bg_pid_stale(units_[idx]) ||
        (units_[idx].svc.pid == units_[idx].main_pid &&
         !main_pid_current(units_[idx]))) {
        return fail(OperationError::SignalNoPid,
                    "unit pid was reused; refusing to signal a stale pid: " + name,
                    err);
    }
    const bool group = !units_[idx].file.spec.signal_process_only;
    int rc = units_[idx].svc.pid == units_[idx].main_pid
                 ? signal_main(units_[idx], signo, group)
                 : faro_signal_service_mode(units_[idx].svc.pid, signo,
                                            group ? 1 : 0);

    if (rc < 0) {
        return fail(OperationError::SignalFailed,
                    "cannot signal unit: " + name, err);
    }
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

void Manager::sweep_lifecycle_deadlines()
{
    uint64_t now = faro_now_ns();

    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];
        int idx = static_cast<int>(i);

        /* Every lifecycle path records an absolute deadline before arming
         * its one-shot timer. If the timer table was full, the saved
         * deadline is the fallback: the manager tick enforces it instead of
         * leaving a unit stuck in STOPPING or STARTING forever. */
        if (u.svc.state == FARO_STOPPING && u.stop_timer < 0 &&
            (u.stop_deadline_ns == 0 || now >= u.stop_deadline_ns)) {
            handle_stop_timer(idx);
            continue;
        }
        if ((u.svc.state == FARO_STARTING ||
             (u.svc.state == FARO_STARTED && u.stage == Stage::Post)) &&
            u.start_timer < 0 && u.start_deadline_ns != 0 &&
            now >= u.start_deadline_ns) {
            handle_start_timer(idx);
        }
        if (u.restart_pending && u.restart_timer < 0 &&
            u.restart_deadline_ns != 0 && now >= u.restart_deadline_ns) {
            handle_restart_timer(idx);
        }
        if (u.file.kind == UnitKind::Mount && u.svc.state == FARO_STARTING &&
            u.mount_pid > 0 && u.mount_timer < 0 && u.mount_deadline_ns != 0 &&
            now >= u.mount_deadline_ns) {
            handle_mount_timeout(u.id);
        }
        if (u.watchdog_timer < 0 && u.watchdog_deadline_ns != 0 &&
            now >= u.watchdog_deadline_ns) {
            handle_watchdog(idx);
        }
        if (u.svc.type == FARO_TYPE_BGPROCESS && u.svc.state == FARO_STARTED &&
            u.svc.pid > 0 && u.bg_poll_timer < 0) {
            /* A background daemon is not our child; losing its poll timer
             * would hide its exit forever. Retry allocation on every tick. */
            arm_bg_poll(idx);
        }
    }
}

void Manager::advance_shutdown()
{
    sweep_lifecycle_deadlines();
    /* PID 1 must not wait forever on a superseded main whose unit already
     * reached STOPPED.  The normal stop fast path is skipped for stopped
     * units here, so explicitly reap retired children before deciding that
     * shutdown is complete. */
    for (size_t i = 0; i < units_.size(); i++) {
        if (has_retired_children(static_cast<int>(i))) {
            signal_retired_children(static_cast<int>(i), SIGKILL,
                                    units_[i].file.spec.kill_mode != KillMode::Process);
        }
    }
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
    /* A unit can publish STOPPED while a superseded main is still being
     * killed and reaped.  PID 1 must not exit from under that child. */
    for (const auto &child : children_) {
        if (!child.second.ignored) {
            return false;
        }
    }
    return true;
}

void Manager::advance()
{
    sweep_lifecycle_deadlines();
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
            if (u.svc.failed != 0 || u.svc.pinned == FARO_PIN_STOPPED) {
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
                    if (d.svc.failed != 0 && d.restart_pending) {
                        blocked = true;
                    } else if (d.svc.failed != 0) {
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
                if (d.svc.state != FARO_STARTED &&
                    (d.svc.failed == 0 || d.restart_pending)) {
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
                    if (d.svc.failed != 0 && d.restart_pending) {
                        blocked = true;
                    } else if (d.svc.failed != 0) {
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
                fail_start(static_cast<int>(i), "required dependency failed", true);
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
    sweep_failures();
    advance_sockets();
    advance_timers();
    publish_events();
}

}  // namespace faro
