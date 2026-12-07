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

bool Manager::has_live_hard_dependent(int idx) const
{
    for (size_t j = 0; j < units_.size(); j++) {
        const Unit &other = units_[j];

        if (static_cast<int>(j) == idx || other.svc.state == FARO_STOPPED) {
            continue;
        }
        bool depends_on_us =
            std::find(other.reqs.begin(), other.reqs.end(), idx) != other.reqs.end();

        if (!depends_on_us) {
            continue;
        }
        if (other.stop_deferred &&
            std::find(units_[idx].reqs.begin(), units_[idx].reqs.end(),
                      static_cast<int>(j)) != units_[idx].reqs.end()) {
            /* Mutual hard dependency: break the cycle instead of waiting on
             * each other forever. */
            continue;
        }
        return true;
    }
    return false;
}

bool Manager::has_pinned_started_hard_dependent(int idx) const
{
    std::vector<int> queue{idx};
    std::vector<bool> seen(units_.size(), false);

    if (idx >= 0 && idx < static_cast<int>(units_.size())) {
        seen[static_cast<size_t>(idx)] = true;
    }
    for (size_t p = 0; p < queue.size(); p++) {
        int parent = queue[p];

        for (size_t j = 0; j < units_.size(); j++) {
            if (static_cast<int>(j) == parent || seen[j]) {
                continue;
            }
            const Unit &other = units_[j];

            if (std::find(other.reqs.begin(), other.reqs.end(), parent) ==
                other.reqs.end()) {
                continue;
            }
            seen[j] = true;
            if (is_start_pinned(other) && other.svc.state != FARO_STOPPED) {
                return true;
            }
            queue.push_back(static_cast<int>(j));
        }
    }
    return false;
}

void Manager::resume_deferred_stops()
{
    for (size_t i = 0; i < units_.size(); i++) {
        if (!units_[i].stop_deferred) {
            continue;
        }
        if (!has_live_hard_dependent(static_cast<int>(i))) {
            stop_unit(static_cast<int>(i));
        }
    }
}

void Manager::stop_unit(int idx)
{
    Unit &u = units_[idx];

    if (is_start_pinned(u)) {
        /* A start-pinned service ignores stop cascades and explicit stops. */
        u.stop_deferred = false;
        u.stop_propagated = false;
        u.svc.target = FARO_STARTED;
        return;
    }
    if (u.stop_deferred) {
        u.stop_deferred = false;
        if (has_live_hard_dependent(idx)) {
            u.stop_deferred = true;
            u.svc.target = FARO_STOPPED;
            return;
        }
    }
    if (!u.stop_propagated) {
        u.stop_propagated = true;
        if (!u.restart_after_stop && !u.keep_failed_after_stop) {
            propagate_hard_stop(idx);
            if (has_live_hard_dependent(idx)) {
                /* dinit stops hard dependents before the dependency itself.
                 * Leave our process running until every dependent that is
                 * still alive has actually reached STOPPED. */
                u.svc.target = FARO_STOPPED;
                u.stop_deferred = true;
                return;
            }
        }
    }
    if (u.file.kind == UnitKind::Target) {
        bool keep_failed = u.keep_failed_after_stop;

        u.keep_failed_after_stop = false;
        u.svc.target = FARO_STOPPED;
        u.svc.state = FARO_STOPPED;
        u.svc.failed = keep_failed ? 1 : 0;
        u.stage = Stage::None;
        /* A stopped triggered target must wait for a new trigger.  Clearing
         * the latch here covers explicit stop, release and dependency
         * cascade, not just faro-ctl untrigger. */
        if (u.file.spec.type == SvcType::Triggered) {
            u.triggered = false;
        }
        release_dependencies(idx);
        resume_deferred_stops();
        return;
    }
    if (u.file.kind == UnitKind::Timer) {
        stop_timer(idx);
        return;
    }
    if (u.file.kind == UnitKind::Socket) {
        stop_socket(idx);
        return;
    }
    if (u.file.kind == UnitKind::Mount) {
        stop_mount(idx);
        return;
    }
    if (u.file.kind == UnitKind::Swap) {
        stop_swap(idx);
        return;
    }
    cancel_start_timer(idx);
    cancel_restart_timer(idx);
    u.smooth_restarting = false;
    if (bg_pid_stale(u)) {
        /* A bgprocess daemon is not our child and may have been reaped and
         * replaced by an unrelated process.  Never signal a recycled pid. */
        note("WARN", "unit " + std::string(u.svc.name) +
                         ": bgprocess pid was reused; treating daemon as gone");
        u.svc.target = FARO_STOPPED;
        release_stopped(idx, 0);
        return;
    }
    if (u.svc.state == FARO_STOPPED) {
        u.svc.target = FARO_STOPPED;
        /* A superseded main can outlive the unit's final state.  stop was
         * explicitly requested, so do not leave that retired process behind
         * merely because the unit is already marked STOPPED. */
        if (has_retired_children(idx)) {
            signal_retired_children(idx, SIGKILL,
                                    u.file.spec.kill_mode != KillMode::Process);
        }
        release_dependencies(idx);
        return;
    }
    if (u.svc.state == FARO_STOPPING) {
        /* Repeated stop requests must not restart the timeout, re-signal a
         * process that is already dying, or signal the ExecStop hook itself. */
        u.svc.target = FARO_STOPPED;
        if (u.stage != Stage::StopPost && u.stop_timer < 0) {
            uint64_t now = faro_now_ns();

            arm_stop_timer(idx, u.stop_deadline_ns > now
                                  ? u.stop_deadline_ns - now
                                  : 0);
        }
        return;
    }
    u.svc.target = FARO_STOPPED;
    u.stop_deadline_ns =
        faro_now_ns() +
        static_cast<uint64_t>(std::max(0, u.file.spec.stop_timeout_sec)) * k_ns_per_sec;
    u.stop_final_sent = false;
    if (u.svc.state == FARO_STARTING) {
        int sig = u.file.spec.start_interruptible ? SIGINT : stop_signal_of(u);
        int group = u.file.spec.signal_process_only ? 0 : 1;

        if (u.file.spec.kill_mode == KillMode::ControlGroup && group != 0 &&
            !u.file.spec.cgroup_path.empty()) {
            (void)faro_signal_cgroup(u.file.spec.cgroup_path.c_str(), sig);
        }
        if (u.main_pid > 0 && u.svc.pid == u.main_pid) {
            (void)signal_main(u, sig, group != 0);
        } else if (u.svc.pid > 0) {
            (void)faro_signal_service_mode(u.svc.pid, sig, group);
        }
        if (u.aux_pid > 0) {
            (void)faro_signal_service_mode(u.aux_pid, sig, group);
        }
        u.svc.state = FARO_STOPPING;
    } else if (u.svc.state == FARO_STARTED) {
        u.svc.state = FARO_STOPPING;
    }

    if (u.svc.type == FARO_TYPE_SCRIPTED && u.svc.pid == 0 && u.aux_pid == 0 &&
        !u.file.spec.exec_stop.empty()) {
        u.stage = Stage::Stop;
        if (spawn_command(idx, u.file.spec.exec_stop, Stage::Stop, nullptr) < 0) {
            /* A stop hook that cannot run must not abort the stop path. */
            note("WARN", "unit " + std::string(u.svc.name) +
                             ": cannot run ExecStop, continuing stop");
            if (u.stage == Stage::Stop) {
                u.stage = Stage::None;
            }
            stop_post(idx);
            return;
        }
    } else if (u.svc.pid > 0 || u.aux_pid > 0) {
        int sig = stop_signal_of(u);
        pid_t pids[2] = {u.svc.pid, u.aux_pid};
        bool main_ok = u.main_pid > 0 && main_pid_current(u);
        bool cgroup_signalled = false;

        if (u.file.spec.kill_mode == KillMode::ControlGroup &&
            !u.file.spec.cgroup_path.empty()) {
            cgroup_signalled =
                faro_signal_cgroup(u.file.spec.cgroup_path.c_str(), sig) == 0;
        }
        for (pid_t p : pids) {
            if (p <= 0 || p == u.main_pid) {
                continue;
            }
            if (u.file.spec.kill_mode == KillMode::ControlGroup) {
                if (!cgroup_signalled || p != u.svc.pid) {
                    (void)faro_signal_service(p, sig);
                }
            } else {
                (void)kill(p, sig);
            }
        }
        if (u.main_pid > 0 && main_ok) {
            if (u.file.spec.kill_mode == KillMode::ControlGroup) {
                if (!cgroup_signalled || u.main_pid != u.svc.pid) {
                    (void)signal_main(u, sig, true);
                }
            } else {
                (void)signal_main(u, sig, false);
            }
        }
    } else {
        stop_post(idx);
        return;
    }

    if (u.svc.state == FARO_STOPPING || u.svc.state == FARO_STARTED) {
        signal_retired_children(idx, stop_signal_of(u),
                                u.file.spec.kill_mode != KillMode::Process);
    }
    if (u.stop_timer < 0) {
        uint64_t timeout_ns =
            static_cast<uint64_t>(std::max(0, u.file.spec.stop_timeout_sec)) * k_ns_per_sec;
        uint64_t delay_ns = timeout_ns;

        if (cgroup_stop_wait(u) && delay_ns > k_cgroup_poll_ns) {
            delay_ns = k_cgroup_poll_ns;
        }
        arm_stop_timer(idx, delay_ns);
    }
}

bool Manager::has_retired_children(int idx) const
{
    for (const auto &child : children_) {
        if (child.second.unit == idx && child.second.stage == Stage::Retired &&
            !child.second.ignored) {
            return true;
        }
    }
    return false;
}

void Manager::signal_retired_children(int idx, int signo, bool group)
{
    for (const auto &child : children_) {
        if (child.second.unit != idx || child.second.stage != Stage::Retired) {
            continue;
        }
        pid_t pid = child.first;

        if (pid <= 0) {
            continue;
        }
        if (group) {
            (void)faro_signal_service(pid, signo);
        } else {
            (void)kill(pid, signo);
        }
    }
}


void Manager::transition_main_exit(Unit &u, int status)
{
    int signaled = WIFSIGNALED(status) ? 1 : 0;
    int signo = signaled ? WTERMSIG(status) : 0;
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    u.svc.pid = 0;
    u.svc.last_status = status;

    if (u.svc.state == FARO_STARTING) {
        if (!signaled && code == 0) {
            u.svc.state = FARO_STARTED;
            if (u.svc.target != FARO_STOPPED) {
                u.svc.target = FARO_STARTED;
            }
            u.svc.failed = 0;
        } else {
            u.svc.state = FARO_STOPPED;
            u.svc.failed = 1;
        }
        return;
    }

    u.svc.state = FARO_STOPPED;
    if (u.svc.target == FARO_STOPPED) {
        u.svc.failed = 0;
    } else if (signaled != 0) {
        u.svc.failed = !(signo == SIGHUP || signo == SIGINT || signo == SIGTERM ||
                         signo == SIGUSR1 || signo == SIGUSR2);
    } else {
        u.svc.failed = code != 0 ? 1 : 0;
    }
}

void Manager::handle_child(pid_t pid, int status)
{
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].mount_pid == pid && units_[i].mount_orphan) {
            cleanup_mount_orphan(static_cast<int>(i));
            return;
        }
    }
    auto it = children_.find(pid);

    if (it == children_.end()) {
        return;   /* orphan or unknown child: reaped and ignored */
    }
    int idx = it->second.unit;
    Stage stage = it->second.stage;

    bool ignored = it->second.ignored;
    children_.erase(it);
    if (ignored) {
        return;
    }
    if (stage == Stage::Retired) {
        return;
    }
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];
    bool ok = detail::success_status(status);

    if (u.svc.pid == pid) {
        u.svc.pid = 0;
    }
    if (u.aux_pid == pid) {
        u.aux_pid = 0;
    }
    bool main_exited = u.main_pid == pid;

    if (main_exited) {
        clear_main_identity(u);
        cancel_bg_poll(idx);
        /* The new main took over this unit's identity; when it exits, an
         * older retired main is no longer needed by anyone.  Kill and reap it
         * instead of letting it survive repeated restarts or a later
         * STOPPED-state stop_unit() fast path. */
        if (has_retired_children(idx)) {
            signal_retired_children(idx, SIGKILL,
                                    u.file.spec.kill_mode != KillMode::Process);
        }
    }

    if (stage == Stage::Reload) {
        if (!ok) {
            note("WARN", "unit " + std::string(u.svc.name) + ": ExecReload failed");
        }
        return;
    }
    if (stage == Stage::Stop) {
        if (!ok) {
            note("WARN", "unit " + std::string(u.svc.name) + ": ExecStop failed");
        }
        if (u.svc.target == FARO_STOPPED && cgroup_stop_wait(u) &&
            faro_cgroup_has_procs(u.file.spec.cgroup_path.c_str()) != 0 &&
            faro_now_ns() < u.stop_deadline_ns) {
            if (u.stop_timer < 0) {
                arm_stop_timer(idx, k_cgroup_poll_ns);
            }
            return;
        }
        stop_post(idx);
        return;
    }
    if (stage == Stage::StopPost) {
        if (!ok) {
            note("WARN", "unit " + std::string(u.svc.name) + ": ExecStopPost failed");
        }
        release_stopped(idx, status);
        return;
    }
    if (u.file.spec.type == SvcType::BgProcess && stage == Stage::Main) {
        /* The launcher may exit after an explicit stop request.  It still
         * has to publish the daemon pid so the stop path can terminate and
         * reap the real daemon instead of dropping it. */
        finalize_bgprocess(idx, status);
        return;
    }
    if (u.restart_after_stop && stage == Stage::Main &&
        u.svc.target == FARO_STARTED) {
        /* A start request arrived while the old instance was STOPPING.
         * Finish the planned stop (including ExecStopPost) and let
         * release_stopped() create the replacement. */
        stop_post(idx);
        return;
    }
    if (u.svc.target == FARO_STOPPED) {
        if (u.svc.state == FARO_STOPPED) {
            // Already finalised (e.g. a start timeout or spawn failure). Reaping
            // the killed child must not clear the recorded failure flag.
            u.stage = Stage::None;
            u.svc.pid = 0;
            cancel_start_timer(idx);
            return;
        }
        if (cgroup_stop_wait(u) &&
            faro_cgroup_has_procs(u.file.spec.cgroup_path.c_str()) != 0 &&
            faro_now_ns() < u.stop_deadline_ns) {
            if (u.stop_timer < 0) {
                arm_stop_timer(idx, k_cgroup_poll_ns);
            }
            return;
        }
        /* ExecStop belongs to a service whose ExecStart actually ran.  A stop
         * requested during ExecStartPre has no service instance to tear down
         * yet, so it must go straight to ExecStopPost.  Stage::Post still owns
         * an ExecStop phase: ExecStart has completed and only a post hook is
         * running. */
        if (u.svc.type == FARO_TYPE_SCRIPTED && !u.file.spec.exec_stop.empty() &&
            (u.stage == Stage::Main || u.stage == Stage::Post)) {
            u.svc.state = FARO_STOPPING;
            u.stage = Stage::Stop;
            if (spawn_command(idx, u.file.spec.exec_stop, Stage::Stop, nullptr) < 0) {
                note("WARN", "unit " + std::string(u.svc.name) +
                                 ": cannot run ExecStop, continuing stop");
                u.stage = Stage::None;
                stop_post(idx);
            }
            return;
        }
        stop_post(idx);
        return;
    }
    if (u.restart_hold && stage == Stage::Main) {
        /* A temporary stop caused by a hard dependency restart.  This is not
         * a failure and it must not invoke this unit's own restart policy. */
        u.main_status = status;
        close_notify(idx);
        close_ready(idx);
        release_stopped(idx, status);
        return;
    }

    if (stage == Stage::Main && u.svc.state == FARO_STARTING &&
        u.file.spec.type != SvcType::BgProcess &&
        (u.file.spec.type == SvcType::Notify || u.file.spec.ready_pipe_fd >= 0 ||
         !u.file.spec.ready_pipe_var.empty())) {
        /* A process that was required to report readiness and exits first
         * has failed the start even when its exit status is zero. */
        close_notify(idx);
        close_ready(idx);
        fail_start(idx, "main exited before readiness");
        return;
    }
    if (stage == Stage::Main) {
        close_notify(idx);
        close_ready(idx);
    }
    if (stage == Stage::Pre) {
        if (u.svc.target == FARO_STOPPED) {
            /* Stop interrupted ExecStartPre before ExecStart ever ran.  This
             * is a normal cancelled start, not a start failure, and there is
             * no service instance that ExecStop could tear down. */
            u.stage = Stage::None;
            stop_post(idx);
            return;
        }
        if (!ok) {
            fail_start(idx, "ExecStartPre failed");
            return;
        }
        spawn_next(idx);
        return;
    }

    if (stage == Stage::Post) {
        u.stage = Stage::None;
        if (u.svc.target == FARO_STOPPED) {
            // The service was asked to stop while ExecStartPost was still
            // running.  Do not finalize it as started; stop the main process.
            stop_unit(idx);
            return;
        }
        if (!ok) {
            fail_start(idx, "ExecStartPost failed");
            return;
        }
        cancel_start_timer(idx);
        if (u.svc.type == FARO_TYPE_SCRIPTED) {
            finalize_scripted(idx);
        }
        return;
    }

    /* Main command finished. */
    u.main_status = status;

    if (u.svc.type == FARO_TYPE_SCRIPTED) {
        if (!u.file.spec.exec_start_post.empty()) {
            u.stage = Stage::Post;
            spawn_post(idx);
        } else {
            finalize_scripted(idx);
        }
        return;
    }

    transition_main_exit(u, status);
    u.svc.failed = detail::exit_is_failure(u.file.spec, status) ? 1 : 0;
    bool want_restart = detail::restart_wanted(u.file.spec, u.svc.failed != 0, status);

    if (u.file.spec.smooth_recovery && u.svc.target == FARO_STARTED && want_restart &&
        restart_allowed(idx)) {
        // dinit smooth-recovery: restart the process without publishing a
        // stopped service, so dependents keep running and new dependents wait
        // instead of treating the unit as failed.
        u.restart_count++;
        u.svc.state = FARO_STARTING;
        u.svc.target = FARO_STARTED;
        u.svc.failed = 0;
        u.stage = Stage::None;
        u.main_status = status;
        u.smooth_restarting = true;
        note("INFO", "unit " + std::string(u.svc.name) +
                        ": smooth recovery, restarting without stopping dependents");
        arm_restart(idx);
        return;
    }

    if (u.svc.target == FARO_STARTED && want_restart && restart_allowed(idx)) {
        if (!u.file.spec.smooth_recovery) {
            hold_restart_subtree(idx);
            stop_dependents_for_restart(idx);
        }
        u.restart_count++;
        u.svc.target = FARO_STARTED;
        arm_restart(idx);
    } else if (u.svc.target == FARO_STARTED && want_restart) {
        note("ERR", "unit " + std::string(u.svc.name) + ": restart limit reached");
        u.svc.target = FARO_STOPPED;
    }
    // A process that simply finished is not meant to run again; leaving the
    // target at STARTED would make advance() respawn it on every tick.
    if (u.restart_timer < 0 && !u.restart_pending) {
        if ((ok || u.file.spec.always_chain) && u.svc.target == FARO_STARTED) {
            chain_after_exit(idx);
        }
        u.svc.target = FARO_STOPPED;
        release_dependencies(idx);
    }
}

}  // namespace faro
