// Faro — bgprocess pid tracking and launcher finalization.
// SPDX-License-Identifier: MIT
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <string>
#include <signal.h>
#include <unistd.h>

#include "faro/spawn.h"
#include "manager/manager.hpp"
#include "manager/manager_internal.hpp"
#include "manager/spawn_internal.hpp"

namespace faro {

bool Manager::bg_pid_stale(const Unit &u) const
{
    if (u.svc.type != FARO_TYPE_BGPROCESS || u.svc.pid <= 0 || u.bg_start_ticks == 0) {
        return false;
    }
    uint64_t ticks = 0;

    /* If stat is gone or unreadable we cannot prove identity; refusing to
     * signal is the safe choice, and the bg poll will finish the unit. */
    if (!detail::read_pid_start_ticks(u.svc.pid, ticks)) {
        return true;
    }
    return ticks != u.bg_start_ticks;
}

void Manager::arm_bg_poll(int idx)
{
    Unit &u = units_[idx];

    if (u.bg_poll_timer >= 0 || u.svc.pid <= 0) {
        return;
    }
    detail::PollTag *tag = new detail::PollTag{this, u.id};

    u.bg_poll_timer = faro_loop_add_timer(loop_, faro_now_ns() + 2ull * k_ns_per_sec,
                                          detail::bg_poll_cb, tag);
    if (u.bg_poll_timer < 0) {
        delete tag;
    }
}

void Manager::cancel_bg_poll(int idx)
{
    Unit &u = units_[idx];

    if (u.bg_poll_timer < 0) {
        return;
    }
    detail::PollTag *tag =
        static_cast<detail::PollTag *>(faro_loop_cancel_timer(loop_, u.bg_poll_timer));

    delete tag;
    u.bg_poll_timer = -1;
}

void Manager::handle_bg_poll(uint64_t unit_id)
{
    int idx = index_of_id(unit_id);

    if (idx < 0) {
        return;
    }
    Unit &u = units_[idx];

    u.bg_poll_timer = -1;
    if (u.svc.pid <= 0 || (u.svc.state != FARO_STARTED && u.svc.state != FARO_STOPPING)) {
        return;
    }
    uint64_t ticks = 0;

    if (u.bg_start_ticks != 0) {
        bool readable = detail::read_pid_start_ticks(u.svc.pid, ticks);

        if (readable && ticks == u.bg_start_ticks) {
            arm_bg_poll(idx);
            return;
        }
        /* The pid either no longer exists or its kernel start time changed.
         * If /proc is temporarily unreadable we still cannot prove this is
         * the daemon, so do not fall back to kill(pid, 0): that could keep
         * an unrelated recycled pid alive as a phantom service forever. */
        note("WARN", "bgprocess " + u.key +
                         (readable ? " pid reused before poll; treating daemon as exited"
                                   : " pid is unverifiable; treating daemon as exited"));
    } else {
        errno = 0;
        if (kill(u.svc.pid, 0) == 0 || errno == EPERM) {
            arm_bg_poll(idx);
            return;
        }
    }
    clear_main_identity(u);
    u.svc.pid = 0;
    u.bg_start_ticks = 0;
    if (u.svc.target == FARO_STOPPED) {
        /* The daemon disappeared because this unit was stopped.  Do not turn
         * a requested stop into a failure, and above all do not let Restart=
         * revive a unit the user asked to stop. */
        release_stopped(idx, 0);
        return;
    }
    /* A daemon is not our child, so its real exit status is unavailable.
     * Disappearing while the unit is still wanted is necessarily an
     * unexpected exit; treating it as success would silently defeat
     * Restart=on-failure and hide the failure from status output. */
    u.svc.last_status = 1;
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 1;
    bool want_restart = detail::restart_wanted(u.file.spec, true, 1);
    if (u.restart_hold) {
        release_stopped(idx, 0);
        return;
    }
    if (want_restart && restart_allowed(idx)) {
        if (!u.file.spec.smooth_recovery) {
            hold_restart_subtree(idx);
            stop_dependents_for_restart(idx);
        }
        u.restart_count++;
        u.svc.target = FARO_STARTED;
        arm_restart(idx);
        return;
    }
    if (want_restart) {
        note("ERR", "unit " + std::string(u.svc.name) + ": restart limit reached");
    }
    chain_after_exit(idx);
    u.svc.target = FARO_STOPPED;
    release_dependencies(idx);
}

void Manager::finalize_bgprocess(int idx, int status)
{
    Unit &u = units_[idx];
    pid_t daemon = 0;
    std::ifstream in;

    u.main_status = status;
    cancel_start_timer(idx);
    close_notify(idx);
    close_ready(idx);

    /* A pid-file is supplied by the service, not by the manager.  Make sure
     * it does not name a process the manager already owns elsewhere; that
     * would let one unit stop another unit's main process. */
    auto belongs_to_other_unit = [&](pid_t p) {
        for (size_t i = 0; i < units_.size(); i++) {
            if (static_cast<int>(i) == idx) {
                continue;
            }
            const Unit &other = units_[i];

            if (other.main_pid == p || other.svc.pid == p || other.aux_pid == p) {
                return true;
            }
        }
        return children_.find(p) != children_.end();
    };

    if (u.svc.target == FARO_STOPPED) {
        pid_t stopped_daemon = 0;
        uint64_t stopped_ticks = 0;
        std::ifstream pid_in(u.file.spec.pid_file);

        /* Only signal a pid whose kernel start time we can verify.  A stale
         * pid file is otherwise indistinguishable from a recycled pid. */
        if (pid_in && (pid_in >> stopped_daemon) && stopped_daemon > 1 &&
            stopped_daemon != getpid() && !belongs_to_other_unit(stopped_daemon) &&
            detail::read_pid_start_ticks(stopped_daemon, stopped_ticks)) {
            int sig = stop_signal_of(u);

            struct faro_pidref ref = {0, 0, -1};

            if (faro_pidref_open(&ref, stopped_daemon) != 0) {
                release_stopped(idx, status);
                return;
            }
            int sig_rc = faro_pidref_signal(&ref, sig);

            if (sig_rc == -ENOSYS) {
                sig_rc = kill(stopped_daemon, sig) == 0 ? 0 : -errno;
            }
            if (sig_rc != 0) {
                faro_pidref_close(&ref);
                release_stopped(idx, status);
                return;
            }
            u.main_pid = stopped_daemon;
            u.main_pidfd = ref.fd;
            u.main_start_ticks = ref.start_ticks;
            u.svc.pid = stopped_daemon;
            u.bg_start_ticks = ref.start_ticks;
            u.svc.state = FARO_STOPPING;
            u.stage = Stage::None;
            arm_bg_poll(idx);
            return;
        }
        release_stopped(idx, status);
        return;
    }
    if (!detail::success_status(status)) {
        fail_start(idx, "bgprocess launcher exited with status " + std::to_string(status));
        return;
    }
    in.open(u.file.spec.pid_file);
    if (!in) {
        fail_start(idx, "cannot read pid-file: " + u.file.spec.pid_file);
        return;
    }
    std::string extra;
    if (!(in >> daemon) || daemon <= 1 || daemon == getpid() ||
        belongs_to_other_unit(daemon) || (in >> extra)) {
        fail_start(idx, "invalid pid in pid-file: " + u.file.spec.pid_file);
        return;
    }
    struct faro_pidref ref = {0, 0, -1};

    if (faro_pidref_open(&ref, daemon) != 0) {
        /* Without a stable identity bg_pid_stale() cannot tell a live daemon
         * from an unrelated process that later inherited the same pid. */
        fail_start(idx, "cannot verify started pid " + std::to_string(daemon));
        return;
    }
    u.main_pid = daemon;
    u.main_pidfd = ref.fd;
    u.main_start_ticks = ref.start_ticks;
    u.bg_start_ticks = ref.start_ticks;
    u.svc.pid = daemon;
    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STARTED;
    u.svc.failed = 0;
    u.stage = Stage::None;
    /* The daemon is not the launcher we just reaped.  It may be reparented
     * to PID 1 and reaped by handle_child later, but its lifecycle belongs
     * to the poll timer (and its exit status is not a launcher status).
     * Registering it as Stage::Main would make finalize_bgprocess() re-read
     * the pid file and treat the daemon's own exit as a fresh start. */
    arm_bg_poll(idx);
    spawn_post(idx);
}

namespace detail {
void bg_poll_cb(void *user)
{
    PollTag *tag = static_cast<PollTag *>(user);

    if (tag != nullptr && tag->mgr != nullptr) {
        tag->mgr->handle_bg_poll(tag->unit_id);
    }
    delete tag;
}
}  // namespace detail

}  // namespace faro
