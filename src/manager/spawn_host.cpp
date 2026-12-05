// Faro — process lifecycle: spawn chains, exit handling, stop/restart.
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pwd.h>
#include <grp.h>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/spawn.h"
#include "manager/cgroup.hpp"
#include "manager/manager_internal.hpp"
#include "manager/manager.hpp"

namespace faro {

namespace {

constexpr uint64_t k_ns_per_sec = 1000000000ull;

}  // namespace

namespace detail {

void restart_timer_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    t->mgr->handle_restart_timer(t->idx);
    delete t;
}

void stop_timer_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    t->mgr->handle_stop_timer(t->idx);
    delete t;
}

}  // namespace detail

int Manager::stop_signal_of(const Unit &u) const
{
    int sig = detail::signal_number(u.file.spec.term_signal, 0);

    if (sig == 0) {
        sig = detail::signal_number(u.file.spec.kill_signal, SIGTERM);
    }
    return sig;
}

int Manager::spawn_command(int idx, const std::vector<std::string> &cmd, Stage stage,
                           pid_t *out)
{
    Unit &u = units_[idx];
    const ServiceSpec &spec = u.file.spec;

    if (cmd.empty()) {
        fail_start(idx, "empty command");
        return -1;
    }

    std::vector<std::string> argv_store = cmd;
    std::vector<char *> argv;
    for (auto &s : argv_store) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    std::vector<int> pass_fds;
    std::string pass_names;

    if (stage == Stage::Main) {
        int si = socket_owner_of(idx);

        if (si >= 0) {
            Unit &su = units_[si];

            pass_names = su.file.name;
            if (su.file.socket.accept) {
                if (su.socket_spawn_pending && su.socket_conn_fd >= 0) {
                    pass_fds.push_back(su.socket_conn_fd);
                }
            } else {
                pass_fds = su.socket_fds;
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> env_pairs = env_;
    for (const auto &kv : spec.env) {
        env_pairs.push_back(kv);
    }
    for (const auto &f : spec.env_files) {
        detail::load_env_file(*this, f, env_pairs);
    }
    if (!pass_fds.empty()) {
        env_pairs.erase(std::remove_if(env_pairs.begin(), env_pairs.end(),
                                       [](const std::pair<std::string, std::string> &kv) {
                                           return kv.first == "LISTEN_FDS" ||
                                                  kv.first == "LISTEN_FDNAMES" ||
                                                  kv.first == "LISTEN_PID";
                                       }),
                        env_pairs.end());
        env_pairs.emplace_back("LISTEN_FDS", std::to_string(pass_fds.size()));
        env_pairs.emplace_back("LISTEN_FDNAMES", pass_names);
    }

    std::vector<std::string> env_store;
    std::vector<char *> envp;
    for (auto &kv : env_pairs) {
        env_store.push_back(kv.first + "=" + kv.second);
    }
    for (auto &s : env_store) {
        envp.push_back(s.data());
    }
    envp.push_back(nullptr);

    int uid = -1;
    int gid = -1;
    if (!spec.user.empty()) {
        struct passwd *pw = getpwnam(spec.user.c_str());

        if (pw == nullptr) {
            fail_start(idx, "unknown user: " + spec.user);
            return -1;
        }
        uid = static_cast<int>(pw->pw_uid);
        gid = static_cast<int>(pw->pw_gid);
    }
    if (!spec.group.empty()) {
        struct group *gr = getgrnam(spec.group.c_str());

        if (gr == nullptr) {
            fail_start(idx, "unknown group: " + spec.group);
            return -1;
        }
        gid = static_cast<int>(gr->gr_gid);
    }

    std::string cg = spec.cgroup_path;

    if (cg.empty()) {
        cg = default_cgroup_;
    }
    if (!cg.empty()) {
        std::string cg_err;

        if (!cgroup_path_valid(cg, cg_err)) {
            fail_start(idx, cg_err);
            return -1;
        }
    }

    struct faro_spawn_spec sp;
    pid_t pid = 0;

    std::memset(&sp, 0, sizeof(sp));
    sp.argv = argv.data();
    sp.envp = envp.data();
    sp.log_path = u.log_path.c_str();
    sp.cwd = spec.working_dir.empty() ? nullptr : spec.working_dir.c_str();
    sp.cgroup_path = cg.empty() ? nullptr : cg.c_str();
    sp.uid = uid;
    sp.gid = gid;
    sp.listen_fd_count = static_cast<int>(pass_fds.size());
    for (size_t i = 0; i < pass_fds.size() && i < 4; i++) {
        sp.listen_fds[i] = pass_fds[i];
    }

    int rc = faro_spawn(&u.svc, &sp, &pid);

    if (rc < 0) {
        fail_start(idx, "fork failed: " + std::string(std::strerror(-rc)));
        return rc;
    }
    if (stage == Stage::Main && !pass_fds.empty()) {
        int si = socket_owner_of(idx);

        if (si >= 0) {
            Unit &su = units_[si];

            if (su.file.socket.accept && su.socket_conn_fd >= 0) {
                (void)close(su.socket_conn_fd);
                su.socket_conn_fd = -1;
                su.socket_spawn_pending = false;
            }
        }
    }
    children_[pid] = ChildInfo{idx, stage};
    if (stage == Stage::Main) {
        u.main_pid = pid;
        u.svc.pid = pid;
    }
    if (out != nullptr) {
        *out = pid;
    }
    return 0;
}

void Manager::spawn_next(int idx)
{
    Unit &u = units_[idx];

    if (u.stage == Stage::Pre) {
        if (!u.file.spec.exec_start_pre.empty() && u.step == 0) {
            u.step = 1;
            if (spawn_command(idx, u.file.spec.exec_start_pre, Stage::Pre, nullptr) < 0) {
                return;
            }
            return;
        }
        u.stage = Stage::Main;
        u.step = 0;
    }
    if (u.stage == Stage::Main) {
        if (spawn_command(idx, u.file.spec.exec_start, Stage::Main, nullptr) < 0) {
            return;
        }
        u.stage = Stage::Post;
        u.step = 0;
        if (u.svc.type == FARO_TYPE_PROCESS) {
            u.svc.state = FARO_STARTED;
            spawn_post(idx);
        }
        return;
    }
    if (u.stage == Stage::Post) {
        spawn_post(idx);
    }
}

void Manager::spawn_post(int idx)
{
    Unit &u = units_[idx];

    if (u.file.spec.exec_start_post.empty()) {
        u.stage = Stage::None;
        if (u.svc.type == FARO_TYPE_SCRIPTED) {
            finalize_scripted(idx);
        }
        return;
    }
    if (spawn_command(idx, u.file.spec.exec_start_post, Stage::Post, nullptr) < 0) {
        return;
    }
}

int Manager::start_unit(int idx)
{
    Unit &u = units_[idx];

    if (u.file.kind == UnitKind::Timer) {
        return start_timer(idx);
    }
    if (u.file.kind == UnitKind::Socket) {
        return start_socket(idx);
    }
    if (u.svc.state != FARO_STOPPED) {
        return 0;
    }
    u.svc.state = FARO_STARTING;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    u.stage = Stage::Pre;
    u.step = 0;
    spawn_next(idx);
    return (u.svc.state == FARO_STOPPED) ? -1 : 0;
}

void Manager::finalize_scripted(int idx)
{
    Unit &u = units_[idx];

    u.stage = Stage::None;
    u.svc.last_status = u.main_status;
    if (!detail::exit_is_failure(u.file.spec, u.main_status)) {
        u.svc.failed = 0;
        if (u.file.spec.remain_after_exit) {
            u.svc.state = FARO_STARTED;
            u.svc.target = FARO_STARTED;
        } else {
            u.svc.state = FARO_STOPPED;
            u.svc.target = FARO_STOPPED;
        }
        return;
    }
    u.svc.state = FARO_STOPPED;
    if (!detail::exit_is_failure(u.file.spec, u.main_status)) {
        u.svc.failed = 0;
    } else {
        u.svc.failed = 1;
        u.svc.target = FARO_STOPPED;
        note("ERR", "unit " + std::string(u.svc.name) + ": script exited with status " +
                        std::to_string(u.main_status));
    }
}

void Manager::fail_start(int idx, const std::string &why)
{
    Unit &u = units_[idx];

    u.svc.state = FARO_STOPPED;
    u.svc.failed = 1;
    u.svc.target = FARO_STOPPED;
    u.stage = Stage::None;
    cancel_restart_timer(idx);
    cancel_stop_timer(idx);
    note("ERR", "unit " + std::string(u.svc.name) + " failed to start: " + why);
}

void Manager::cancel_restart_timer(int idx)
{
    Unit &u = units_[idx];

    if (u.restart_timer < 0) {
        return;
    }
    detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.restart_timer));

    delete tag;
    u.restart_timer = -1;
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

void Manager::arm_restart(int idx)
{
    Unit &u = units_[idx];
    detail::TimerTag *tag = new detail::TimerTag{this, idx, false};
    uint64_t delay_ns = static_cast<uint64_t>(std::max(0, u.file.spec.restart_sec)) * k_ns_per_sec;

    cancel_restart_timer(idx);
    u.restart_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay_ns, detail::restart_timer_cb, tag);
    if (u.restart_timer < 0) {
        delete tag;
    }
}

void Manager::handle_timer_unit(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.timer_id = -1;
    if (shutting_down_ || u.svc.target == FARO_STOPPED) {
        return;
    }
    u.timer_last_ns = faro_now_ns();

    std::string target_err;
    int t = index_of(u.file.timer.unit);

    if (t < 0) {
        note("ERR", "timer " + u.file.name + ": target unit not loaded: " + u.file.timer.unit);
    } else if (units_[static_cast<size_t>(t)].svc.state == FARO_STOPPED) {
        units_[static_cast<size_t>(t)].svc.target = FARO_STARTED;
        units_[static_cast<size_t>(t)].svc.failed = 0;
        // advance() runs on the manager tick, never from inside a callback.
    }
    arm_timer(idx);
}

void Manager::handle_restart_timer(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.restart_timer = -1;
    if (shutting_down_ || u.svc.state != FARO_STOPPED || u.svc.target != FARO_STARTED) {
        return;
    }
    (void)start_unit(idx);
    advance();
}

void Manager::handle_stop_timer(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.stop_timer = -1;
    if (u.svc.pid > 0) {
        note("WARN", "unit " + std::string(u.svc.name) + " did not stop in time, killing");
        (void)faro_signal_service(u.svc.pid, SIGKILL);
    } else if (u.svc.state != FARO_STOPPED) {
        release_stopped(idx, u.main_status);
    }
}

void Manager::release_stopped(int idx, int status)
{
    Unit &u = units_[idx];

    u.stage = Stage::None;
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 0;
    u.svc.last_status = status;
    u.svc.pid = 0;
    cancel_stop_timer(idx);
    if (u.restart_after_stop) {
        u.restart_after_stop = false;
        u.svc.target = FARO_STARTED;
        (void)start_unit(idx);
        advance();
    }
}

void Manager::stop_unit(int idx)
{
    Unit &u = units_[idx];

    if (u.file.kind == UnitKind::Timer) {
        stop_timer(idx);
        return;
    }
    if (u.file.kind == UnitKind::Socket) {
        stop_socket(idx);
        return;
    }
    if (u.svc.state == FARO_STOPPED) {
        u.svc.target = FARO_STOPPED;
        return;
    }
    u.svc.target = FARO_STOPPED;

    if (u.svc.type == FARO_TYPE_SCRIPTED && u.svc.pid == 0 && !u.file.spec.exec_stop.empty()) {
        u.stage = Stage::Stop;
        if (spawn_command(idx, u.file.spec.exec_stop, Stage::Stop, nullptr) < 0) {
            return;
        }
    } else if (u.svc.pid > 0) {
        (void)faro_signal_service(u.svc.pid, stop_signal_of(u));
    } else {
        release_stopped(idx, u.main_status);
        return;
    }

    if (u.stop_timer < 0) {
        detail::TimerTag *tag = new detail::TimerTag{this, idx, true};
        uint64_t timeout_ns =
            static_cast<uint64_t>(std::max(0, u.file.spec.stop_timeout_sec)) * k_ns_per_sec;

        u.stop_timer = faro_loop_add_timer(loop_, faro_now_ns() + timeout_ns, detail::stop_timer_cb, tag);
        if (u.stop_timer < 0) {
            delete tag;
        }
    }
}

void Manager::handle_child(pid_t pid, int status)
{
    auto it = children_.find(pid);

    if (it == children_.end()) {
        return;   /* orphan or unknown child: reaped and ignored */
    }
    int idx = it->second.unit;
    Stage stage = it->second.stage;

    children_.erase(it);
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];
    bool ok = detail::success_status(status);

    if (u.svc.pid == pid) {
        u.svc.pid = 0;
    }
    if (u.main_pid == pid) {
        u.main_pid = 0;
    }

    if (stage == Stage::Stop) {
        release_stopped(idx, status);
        return;
    }
    if (u.svc.target == FARO_STOPPED && stage != Stage::Post) {
        release_stopped(idx, status);
        return;
    }

    if (stage == Stage::Pre) {
        if (!ok) {
            fail_start(idx, "ExecStartPre failed");
            return;
        }
        spawn_next(idx);
        return;
    }

    if (stage == Stage::Post) {
        if (!ok) {
            note("ERR", "unit " + std::string(u.svc.name) + ": ExecStartPost failed");
            u.svc.failed = 1;
            stop_unit(idx);
            return;
        }
        u.stage = Stage::None;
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

    faro_service_on_exit(&u.svc, status);
    u.svc.failed = detail::exit_is_failure(u.file.spec, status) ? 1 : 0;
    bool want_restart = (u.file.spec.restart == RestartPolicy::Always) ||
                        (u.file.spec.restart == RestartPolicy::OnFailure && u.svc.failed != 0);

    if (u.svc.target == FARO_STARTED && want_restart &&
        u.restart_count < u.file.spec.restart_limit) {
        u.restart_count++;
        u.svc.target = FARO_STARTED;
        arm_restart(idx);
    } else if (u.svc.target == FARO_STARTED && want_restart) {
        note("ERR", "unit " + std::string(u.svc.name) + ": restart limit reached");
        u.svc.target = FARO_STOPPED;
    }
}


}  // namespace faro
