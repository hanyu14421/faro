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

void Manager::handle_restart_timer(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.restart_timer = -1;
    u.restart_deadline_ns = 0;
    u.restart_pending = false;
    if (shutting_down_ || u.svc.target != FARO_STARTED ||
        (u.svc.state != FARO_STOPPED && !(u.smooth_restarting && u.svc.state == FARO_STARTING))) {
        return;
    }
    /* Do not call start_unit directly: that would bypass the dependency gate.
     * A retry whose hard dependency is still failed must fail through
     * advance()/fail_start() and consume the next start-limit slot, not spawn
     * anyway. */
    u.start_attempt_recorded = false;
    u.svc.failed = 0;
    u.failure_propagated = false;
    advance();
}

void Manager::handle_stop_timer(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.stop_timer = -1;
    if (u.svc.target != FARO_STOPPED) {
        u.stop_deadline_ns = 0;
        u.stop_final_sent = false;
        return;
    }
    uint64_t now = faro_now_ns();
    bool cg_wait = cgroup_stop_wait(u);
    int cg_procs = cg_wait
                       ? faro_cgroup_has_procs(u.file.spec.cgroup_path.c_str())
                       : -1;
    bool tracked = u.svc.pid > 0 || u.aux_pid > 0 || u.main_pid > 0;

    for (const auto &child : children_) {
        if (child.second.unit == idx && child.second.stage == Stage::Retired) {
            tracked = true;
            break;
        }
    }
    bool cg_alive = cg_procs > 0;
    bool cg_unknown = cg_wait && cg_procs < 0;
    bool alive = tracked || cg_alive || cg_unknown;

    auto rearm = [&](uint64_t delay_ns) {
        arm_stop_timer(idx, delay_ns);
    };

    /* A zombie is already dead; tracked pids still present after SIGKILL
     * mean the signal has not been observed yet.  Give the kernel a short
     * grace period instead of leaving STOPPING without any timer. */
    if (u.stop_final_sent) {
        if (alive && now < u.stop_deadline_ns) {
            rearm(std::min(u.stop_deadline_ns - now, k_cgroup_poll_ns));
            return;
        }
        if (cg_alive) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " cgroup still has processes after final signal");
        }
        if (cg_unknown) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " cannot verify cgroup cleanup after final signal: " +
                             std::strerror(-cg_procs));
        }
        if (tracked) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " still has tracked pids after final signal");
        }
        if ((u.stage == Stage::Stop || u.stage == Stage::StopPost) && u.aux_pid > 0) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " stop hook still running after final signal; skipping remaining hooks");
            u.stage = Stage::None;
            u.aux_pid = 0;
            release_stopped(idx, u.main_status);
            return;
        }
        stop_post(idx);
        return;
    }

    if (alive && now < u.stop_deadline_ns) {
        rearm(std::min(u.stop_deadline_ns - now, k_cgroup_poll_ns));
        return;
    }
    if (!alive) {
        stop_post(idx);
        return;
    }

    if (!u.file.spec.send_sigkill) {
        note("WARN", "unit " + std::string(u.svc.name) +
                         " did not stop in time; SendSIGKILL=no, leaving it");
        if ((u.stage == Stage::Stop || u.stage == Stage::StopPost) && u.aux_pid > 0) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " stop hook still running after timeout; skipping remaining hooks");
            u.stage = Stage::None;
            u.aux_pid = 0;
            release_stopped(idx, u.main_status);
            return;
        }
        stop_post(idx);
        return;
    }

    int sig = detail::signal_number(u.file.spec.final_kill_signal, SIGKILL);

    note("WARN", "unit " + std::string(u.svc.name) + " did not stop in time, killing");
    pid_t pids[3] = {u.main_pid, u.svc.pid, u.aux_pid};
    bool cgroup_signalled = false;
    bool stale_bg = bg_pid_stale(u);
    bool stale_main = u.main_pid > 0 && !main_pid_current(u);

    if (u.file.spec.kill_mode == KillMode::ControlGroup &&
        !u.file.spec.cgroup_path.empty()) {
        cgroup_signalled =
            faro_signal_cgroup(u.file.spec.cgroup_path.c_str(), sig) == 0;
    }
    for (pid_t p : pids) {
        if (p <= 0) {
            continue;
        }
        /* The final kill can happen seconds after stop began; a bgprocess
         * daemon is not our child, so its pid may already belong to someone
         * else. */
        if ((stale_bg || stale_main) &&
            (p == u.svc.pid || p == u.main_pid)) {
            continue;
        }
        if (p == u.main_pid) {
            (void)signal_main(u, sig,
                              u.file.spec.kill_mode != KillMode::Process);
        } else if (u.file.spec.kill_mode == KillMode::Process) {
            (void)kill(p, sig);
        } else {
            /* The cgroup signal covers every member; the process-group
             * signal below also reaches any process that outlived its
             * cgroup placement or was never placed in it. */
            if (!cgroup_signalled || p != u.svc.pid) {
                (void)faro_signal_service(p, sig);
            }
        }
    }
    signal_retired_children(idx, sig, u.file.spec.kill_mode != KillMode::Process);
    u.stop_final_sent = true;
    u.stop_deadline_ns = now + k_cgroup_kill_grace_ns;
    rearm(k_cgroup_poll_ns);
}

void Manager::stop_post(int idx)
{
    Unit &u = units_[idx];

    if (u.stage == Stage::StopPost) {
        return;
    }
    cancel_stop_timer(idx);
    if (u.file.spec.exec_stop_post.empty()) {
        release_stopped(idx, u.main_status);
        return;
    }
    u.stage = Stage::StopPost;
    if (spawn_command(idx, u.file.spec.exec_stop_post, Stage::StopPost, nullptr) < 0) {
        /* spawn_command logged the hook failure; the stop still completes. */
        u.stage = Stage::None;
        release_stopped(idx, u.main_status);
        return;
    }
    /* ExecStopPost is itself bounded: otherwise a hook that never exits
     * leaves the unit in STOPPING forever.  Reuse stop-timeout per hook
     * phase, with a one-second floor so TimeoutStopSec=0 does not kill a
     * normal post hook immediately. */
    int hook_sec = std::max(1, u.file.spec.stop_timeout_sec);
    uint64_t hook_ns = static_cast<uint64_t>(hook_sec) * k_ns_per_sec;

    u.stop_final_sent = false;
    u.stop_deadline_ns = faro_now_ns() + hook_ns;
    arm_stop_timer(idx, hook_ns);
}

void Manager::release_stopped(int idx, int status)
{
    Unit &u = units_[idx];

    bool keep_failed = u.keep_failed_after_stop;

    u.keep_failed_after_stop = false;
    u.restart_hold = false;
    u.stage = Stage::None;
    cancel_start_timer(idx);
    u.stop_deadline_ns = 0;
    u.stop_final_sent = false;
    close_notify(idx);
    close_ready(idx);
    u.svc.state = FARO_STOPPED;
    u.svc.failed = keep_failed ? 1 : 0;
    u.svc.last_status = keep_failed ? 1 : status;
    u.svc.pid = 0;
    u.bg_start_ticks = 0;
    cancel_bg_poll(idx);
    clear_main_identity(u);
    u.aux_pid = 0;
    cancel_stop_timer(idx);
    if (u.restart_after_stop) {
        begin_restart_after_stop(idx);
        return;
    }
    if (u.svc.target == FARO_STOPPED) {
        release_dependencies(idx);
    }
    /* A prepared-by unit may have been the last blocker of a restart. */
    resume_restarts_after_prepared();
    /* A restart-held dependent reaches STOPPED with target STARTED; the
     * dependency it was holding deferred must still be released. */
    resume_deferred_stops();
}

/* The target has actually reached STOPPED.  dinit prepared-by units are
 * rerun as part of the dependent's restart, but they must not be stopped
 * while the target is still alive waiting for hard dependents.  Stop them
 * now and hold the target at STOPPED until their old instances are gone. */
void Manager::begin_restart_after_stop(int idx)
{
    Unit &u = units_[idx];

    u.restart_after_stop = false;
    u.restart_prepared_pending.clear();
    for (const auto &prep_name : u.file.spec.prepared_names) {
        int prep = index_of(prep_name);

        if (prep < 0 || prep == idx) {
            continue;
        }
        Unit &p = units_[static_cast<size_t>(prep)];

        /* A preparation unit shared with another live consumer must keep
         * running; only the exclusive ones are recycled for this restart. */
        if (p.svc.state == FARO_STOPPED || has_active_dependent(prep)) {
            continue;
        }
        p.svc.target = FARO_STOPPED;
        stop_unit(prep);
        if (p.svc.state != FARO_STOPPED) {
            u.restart_prepared_pending.push_back(prep_name);
        }
    }
    if (!u.restart_prepared_pending.empty()) {
        u.restart_waiting_prepared = true;
        return;
    }
    finish_restart_after_stop(idx);
}

void Manager::finish_restart_after_stop(int idx)
{
    Unit &u = units_[idx];

    u.restart_waiting_prepared = false;
    u.restart_prepared_pending.clear();
    for (const auto &prep_name : u.file.spec.prepared_names) {
        int prep = index_of(prep_name);

        if (prep < 0 || prep == idx) {
            continue;
        }
        Unit &p = units_[static_cast<size_t>(prep)];

        if (p.svc.state != FARO_STOPPED) {
            continue;
        }
        p.completed_one_shot = false;
        p.svc.target = FARO_STARTED;
        (void)start_unit(prep);
    }
    u.svc.target = FARO_STARTED;
    (void)start_unit(idx);
    advance();
}

void Manager::resume_restarts_after_prepared()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (!u.restart_waiting_prepared) {
            continue;
        }
        auto &pending = u.restart_prepared_pending;

        /* Names, not indices: reload rebuilds and may reorder the unit table
         * while an old preparation instance is still stopping. */
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&](const std::string &name) {
                                         int prep = index_of(name);

                                         return prep < 0 ||
                                                units_[static_cast<size_t>(prep)].svc.state ==
                                                    FARO_STOPPED;
                                     }),
                      pending.end());
        if (!pending.empty()) {
            continue;
        }
        finish_restart_after_stop(static_cast<int>(i));
    }
}

bool Manager::has_active_dependent(int idx) const
{
    for (size_t j = 0; j < units_.size(); j++) {
        /* A unit that is still STOPPING is still a consumer.  Using target
         * here would release a mount as soon as stop was *requested*, not
         * when the process actually exited. */
        if (static_cast<int>(j) == idx || units_[j].svc.state == FARO_STOPPED) {
            continue;
        }
        const Unit &other = units_[j];

        if (std::find(other.reqs.begin(), other.reqs.end(), idx) != other.reqs.end() ||
            std::find(other.wants.begin(), other.wants.end(), idx) != other.wants.end() ||
            std::find(other.milestones.begin(), other.milestones.end(), idx) !=
                other.milestones.end()) {
            return true;
        }
    }
    return false;
}

/* dinit depends-on is bidirectional at runtime: stopping the dependency
 * stops the dependent.  depends-ms is intentionally different and does not
 * propagate a later stop.  The queue lives in the stop path itself; each
 * dependent marks itself so a cycle cannot recurse forever. */
void Manager::propagate_hard_stop(int idx)
{
    if (shutting_down_) {
        return;
    }
    for (size_t j = 0; j < units_.size(); j++) {
        if (static_cast<int>(j) == idx) {
            continue;
        }
        Unit &other = units_[j];

        if (std::find(other.reqs.begin(), other.reqs.end(), idx) == other.reqs.end()) {
            continue;
        }
        if (other.svc.state == FARO_STOPPED) {
            if (other.svc.target == FARO_STARTED && other.restart_hold) {
                continue;
            }
            if (other.svc.target == FARO_STARTED) {
                other.svc.target = FARO_STOPPED;
                other.auto_pulled = false;
                note("INFO", "unit " + std::string(other.svc.name) +
                                 ": dependency " + std::string(units_[idx].svc.name) +
                                 " stopped, cancelling activation");
            }
            continue;
        }
        if (other.svc.state == FARO_STOPPING && other.svc.target == FARO_STOPPED) {
            continue;
        }
        note("INFO", "unit " + std::string(other.svc.name) + ": stopping because dependency " +
                         std::string(units_[idx].svc.name) +
                         (other.restart_hold ? " is restarting" : " stopped"));
        other.svc.target = other.restart_hold ? FARO_STARTED : FARO_STOPPED;
        stop_unit(static_cast<int>(j));
        if (other.restart_hold) {
            other.svc.target = FARO_STARTED;
        }
    }
}

/* A non-smooth restart is a real stop from the graph's point of view.
 * Mark the hard dependent subtree first so the stop cascade knows those
 * units want to come back after the restarted dependency is ready. */
void Manager::hold_restart_subtree(int idx)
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
            Unit &other = units_[j];

            if (std::find(other.reqs.begin(), other.reqs.end(), parent) ==
                other.reqs.end()) {
                continue;
            }
            seen[j] = true;
            if (other.svc.state != FARO_STOPPED || other.svc.target == FARO_STARTED) {
                other.restart_hold = true;
            }
            queue.push_back(static_cast<int>(j));
        }
    }
}

void Manager::stop_dependents_for_restart(int idx)
{
    for (size_t j = 0; j < units_.size(); j++) {
        if (static_cast<int>(j) == idx) {
            continue;
        }
        Unit &other = units_[j];

        if (std::find(other.reqs.begin(), other.reqs.end(), idx) == other.reqs.end()) {
            continue;
        }
        if (other.svc.state == FARO_STOPPED) {
            continue;
        }
        other.svc.target = FARO_STARTED;
        stop_unit(static_cast<int>(j));
        /* stop_unit normally records the requested direction as STOPPED.
         * This stop is temporary; the unit must reactivate after its
         * dependency finishes restarting. */
        if (other.restart_hold) {
            other.svc.target = FARO_STARTED;
        }
    }
}

/* A final failed dependency fails its hard dependents, whether they are
 * already running or merely waiting to start.  This runs from advance()
 * rather than from each failure site so mounts, swaps, sockets and services
 * share one propagation rule.  A retrying dependency is not final yet. */
void Manager::sweep_failures()
{
    if (shutting_down_) {
        return;
    }
    bool changed = true;
    int rounds = 0;

    while (changed && rounds++ <= static_cast<int>(units_.size())) {
        changed = false;
        for (size_t i = 0; i < units_.size(); i++) {
            Unit &u = units_[i];

            if (!u.svc.failed || u.svc.state != FARO_STOPPED ||
                u.svc.target != FARO_STOPPED || u.restart_pending ||
                u.failure_propagated) {
                continue;
            }
            u.failure_propagated = true;
            changed = true;
            for (size_t j = 0; j < units_.size(); j++) {
                if (j == i) {
                    continue;
                }
                Unit &other = units_[j];
                /* depends-ms is a start gate, not a permanent hard edge:
                 * once the dependent has reached STARTED, a milestone that
                 * fails later must not stop it.  A dependent still in its
                 * own start phase is cancelled, matching dinit. */
                bool hard = std::find(other.reqs.begin(), other.reqs.end(),
                                      static_cast<int>(i)) != other.reqs.end();
                bool milestone =
                    std::find(other.milestones.begin(), other.milestones.end(),
                              static_cast<int>(i)) != other.milestones.end();

                if (!hard && !milestone) {
                    continue;
                }
                if (!hard) {
                    if (other.svc.state == FARO_STARTING && !other.smooth_restarting) {
                        note("ERR", "unit " + std::string(other.svc.name) +
                                         ": milestone dependency " +
                                         std::string(u.svc.name) + " failed during start");
                        fail_start(static_cast<int>(j), "milestone dependency failed", true);
                    }
                    continue;
                }
                if (other.svc.failed && other.svc.state == FARO_STOPPED &&
                    other.svc.target == FARO_STOPPED) {
                    continue;
                }
                note("ERR", "unit " + std::string(other.svc.name) +
                                 ": required dependency " +
                                 std::string(u.svc.name) + " failed");

                /* dinit allows the dependent's own restart policy to react to a
                 * dependency failure.  fail_start() applies that policy and
                 * respects the per-unit restart limit, so a permanently dead
                 * dependency still terminates the retry loop. */
                fail_start(static_cast<int>(j), "required dependency failed", true);
            }
        }
    }
}

/* Drop units that were activated solely for this unit.  A dependency stays
 * alive if any other active unit still names it in its dependency vectors. */
void Manager::release_dependencies(int idx)
{
    /* Recursive release used to depend on a global guard, which dropped
     * nested calls and could leave a grandchild auto-pulled forever.  Queue
     * every node instead, and only walk the children of a unit once it is
     * really STOPPED.  This deliberately does not special-case unit kinds. */
    release_queue_.push_back(idx);
    if (releasing_) {
        return;
    }
    releasing_ = true;

    for (size_t p = 0; p < release_queue_.size(); p++) {
        int parent = release_queue_[p];

        if (parent < 0 || parent >= static_cast<int>(units_.size())) {
            continue;
        }
        Unit &u = units_[static_cast<size_t>(parent)];

        if (u.svc.state != FARO_STOPPED) {
            /* A service that is still STOPPING will call this again from
             * handle_exit() when it reaches STOPPED. */
            continue;
        }
        std::vector<int> deps = u.reqs;

        deps.insert(deps.end(), u.wants.begin(), u.wants.end());
        deps.insert(deps.end(), u.milestones.begin(), u.milestones.end());
        for (int dep : deps) {
            if (dep < 0 || dep >= static_cast<int>(units_.size()) || dep == parent) {
                continue;
            }
            Unit &d = units_[static_cast<size_t>(dep)];

            if (!d.auto_pulled || d.svc.target != FARO_STARTED) {
                continue;
            }
            if (has_active_dependent(dep)) {
                continue;
            }
            d.auto_pulled = false;
            d.svc.target = FARO_STOPPED;
            note("INFO", "unit " + std::string(u.svc.name) + ": releasing " +
                             std::string(d.svc.name));
            stop_unit(dep);
            /* If the stop failed (for example a busy mount), keep its own
             * dependencies alive; only queue children after real stop. */
            if (d.svc.state == FARO_STOPPED) {
                release_queue_.push_back(dep);
            }
        }
    }
    release_queue_.clear();
    releasing_ = false;
}


}  // namespace faro
