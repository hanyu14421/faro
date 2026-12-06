// Faro — process lifecycle: spawn chains, exit handling, stop/restart.
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <cerrno>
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

namespace {


std::string env_get(const std::vector<std::pair<std::string, std::string>> &env,
                    const std::string &name)
{
    for (const auto &kv : env) {
        if (kv.first == name) {
            return kv.second;
        }
    }
    return std::string();
}

bool has_env(const std::vector<std::pair<std::string, std::string>> &env,
             const std::string &name);

std::string expand_vars(const std::string &in,
                        const std::vector<std::pair<std::string, std::string>> &env)
{
    std::string out;
    size_t i = 0;

    while (i < in.size()) {
        if (in[i] != '$') {
            out.push_back(in[i++]);
            continue;
        }
        if (i + 1 < in.size() && in[i + 1] == '$') {
            out.push_back('$');
            i += 2;
            continue;
        }
        if (i + 1 < in.size() && in[i + 1] == '{') {
            size_t close = in.find('}', i + 2);

            if (close == std::string::npos) {
                out.push_back('$');
                i++;
                continue;
            }
            std::string expr = in.substr(i + 2, close - i - 2);
            size_t p = 0;

            while (p < expr.size() &&
                   (std::isalnum(static_cast<unsigned char>(expr[p])) || expr[p] == '_')) {
                p++;
            }
            std::string name = expr.substr(0, p);
            std::string word;
            enum { Plain, Unset, UnsetOrEmpty, Set, SetNonEmpty } mode = Plain;

            if (p < expr.size()) {
                if (expr[p] == ':' && p + 1 < expr.size() &&
                    (expr[p + 1] == '-' || expr[p + 1] == '+')) {
                    mode = expr[p + 1] == '-' ? UnsetOrEmpty : SetNonEmpty;
                    word = expr.substr(p + 2);
                } else if (expr[p] == '-' || expr[p] == '+') {
                    mode = expr[p] == '-' ? Unset : Set;
                    word = expr.substr(p + 1);
                }
            }
            bool set = has_env(env, name);
            bool nonempty = set && !env_get(env, name).empty();

            switch (mode) {
            case Unset:
                out += set ? env_get(env, name) : word;
                break;
            case UnsetOrEmpty:
                out += nonempty ? env_get(env, name) : word;
                break;
            case Set:
                out += set ? word : "";
                break;
            case SetNonEmpty:
                out += nonempty ? word : "";
                break;
            case Plain:
            default:
                out += env_get(env, name);
                break;
            }
            i = close + 1;
            continue;
        }
        size_t start = i + 1;

        if (start < in.size() && in[start] == '1') {
            /* dinit's $1 is the service argument; faro has no arguments yet. */
            i = start + 1;
            continue;
        }
        if (start < in.size() &&
            (std::isalpha(static_cast<unsigned char>(in[start])) || in[start] == '_')) {
            size_t end = start + 1;

            while (end < in.size() &&
                   (std::isalnum(static_cast<unsigned char>(in[end])) || in[end] == '_')) {
                end++;
            }
            out += env_get(env, in.substr(start, end - start));
            i = end;
            continue;
        }
        out.push_back('$');
        i++;
    }
    return out;
}

bool has_env(const std::vector<std::pair<std::string, std::string>> &env,
             const std::string &name)
{
    for (const auto &kv : env) {
        if (kv.first == name) {
            return true;
        }
    }
    return false;
}

}  // namespace

namespace detail {

void restart_timer_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->handle_restart_timer(idx);
    }
    delete t;
}

void stop_timer_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->handle_stop_timer(idx);
    }
    delete t;
}

void start_timer_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->handle_start_timer(idx);
    }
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

    std::vector<int> pass_fds;
    std::string pass_names;

    if (stage == Stage::Main) {
        int si = socket_owner_of(idx);

        if (si >= 0) {
            Unit &su = units_[si];

            pass_names = su.file.socket.file_descriptor_name.empty()
                             ? su.file.name
                             : su.file.socket.file_descriptor_name;
            if (su.file.socket.accept) {
                if (su.socket_spawn_pending && su.socket_conn_fd >= 0) {
                    pass_fds.push_back(su.socket_conn_fd);
                }
            } else {
                pass_fds = su.socket_fds;
                for (size_t k = 1; k < pass_fds.size(); k++) {
                    pass_names += ":" + (su.file.socket.file_descriptor_name.empty()
                                             ? su.file.name
                                             : su.file.socket.file_descriptor_name);
                }
            }
        }
    }

    std::vector<std::pair<std::string, std::string>> env_pairs = env_;
    for (const auto &kv : spec.env) {
        detail::env_set(env_pairs, kv.first, kv.second);
    }
    for (const auto &f : spec.env_files) {
        detail::load_env_file(*this, f, env_pairs);
    }
    if (stage == Stage::Main && spec.type == SvcType::Notify) {
        env_pairs.erase(std::remove_if(env_pairs.begin(), env_pairs.end(),
                                       [](const std::pair<std::string, std::string> &kv) {
                                           return kv.first == "NOTIFY_SOCKET";
                                       }),
                        env_pairs.end());
        if (open_notify(idx) < 0) {
            fail_start(idx, "cannot create notification socket");
            return -1;
        }
        env_pairs.emplace_back("NOTIFY_SOCKET", u.notify_socket);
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

    if (!has_env(env_pairs, "PATH")) {
        env_pairs.emplace_back("PATH", FARO_DEFAULT_PATH);
    }
    for (auto &arg : argv_store) {
        arg = expand_vars(arg, env_pairs);
    }
    if (argv_store.empty() || argv_store[0].empty()) {
        fail_start(idx, "command expands to an empty argv[0]");
        return -1;
    }

    std::vector<char *> argv;
    for (auto &arg : argv_store) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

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
    int ready_read = -1;
    int ready_write = -1;
    std::vector<faro_rlimit_spec> rlimit_store;

    for (const auto &rl : spec.rlimits) {
        faro_rlimit_spec entry;
        entry.resource = rl.resource;
        entry.soft = rl.soft;
        entry.hard = rl.hard;
        rlimit_store.push_back(entry);
    }

    std::memset(&sp, 0, sizeof(sp));
    sp.ready_pipe_fd = -1;
    sp.ready_pipe_read_fd = -1;
    sp.ready_pipe_write_fd = -1;
    sp.ready_pipe_var = nullptr;
    if (stage == Stage::Main &&
        (spec.ready_pipe_fd >= 0 || !spec.ready_pipe_var.empty())) {
        int rp[2];

        if (pipe2(rp, O_CLOEXEC | O_NONBLOCK) != 0) {
            fail_start(idx, "cannot create ready-notification pipe: " +
                                std::string(std::strerror(errno)));
            return -1;
        }
        ready_read = rp[0];
        ready_write = rp[1];
        sp.ready_pipe_fd = spec.ready_pipe_fd;
        sp.ready_pipe_read_fd = ready_read;
        sp.ready_pipe_write_fd = ready_write;
        sp.ready_pipe_var = spec.ready_pipe_var.empty() ? nullptr
                                                        : spec.ready_pipe_var.c_str();
    }
    sp.argv = argv.data();
    sp.envp = envp.data();
    sp.log_path = spec.log_none ? nullptr : u.log_path.c_str();
    sp.log_mode = spec.logfile_mode;
    sp.log_uid = spec.logfile_uid;
    sp.log_gid = spec.logfile_gid;
    sp.no_new_privs = spec.no_new_privs ? 1 : 0;
    sp.capabilities_set = spec.capabilities_set ? 1 : 0;
    sp.cap_inheritable = spec.capabilities.inheritable;
    sp.cap_ambient = spec.capabilities.ambient;
    sp.cap_blocked = spec.capabilities.blocked;
    sp.securebits = spec.securebits;
    sp.oom_score_adj = spec.oom_score_adj;
    sp.ioprio_set = spec.ioprio_set ? 1 : 0;
    sp.ioprio_value = spec.ioprio_set
                          ? ((spec.ioprio_class << 13) | spec.ioprio_data)
                          : 0;
    sp.log_discard = spec.log_none ? 1 : 0;
    sp.cwd = spec.working_dir.empty() ? nullptr : spec.working_dir.c_str();
    sp.cgroup_path = cg.empty() ? nullptr : cg.c_str();
    sp.uid = uid;
    sp.gid = gid;
    sp.umask_value = spec.umask;
    sp.nice_value = spec.nice;
    sp.rlimits = rlimit_store.empty() ? nullptr : rlimit_store.data();
    sp.rlimit_count = static_cast<int>(rlimit_store.size());
    sp.listen_fd_count = static_cast<int>(pass_fds.size());
    for (size_t i = 0; i < pass_fds.size() && i < FARO_MAX_LISTEN_FDS; i++) {
        sp.listen_fds[i] = pass_fds[i];
    }

    if (stage == Stage::Main && !spec.log_none) {
        std::string rotation_err;

        if (!detail::rotate_log_if_needed(u.log_path, spec.log_max_bytes, spec.log_rotate,
                                          rotation_err)) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             ": log rotation failed: " + rotation_err);
        }
    }
    pid_t prev_pid = u.svc.pid;
    int rc = faro_spawn(&u.svc, &sp, &pid);

    if (ready_write >= 0) {
        (void)close(ready_write);
    }
    if (rc < 0 && ready_read >= 0) {
        (void)close(ready_read);
        ready_read = -1;
    }
    if (rc < 0) {
        close_notify(idx);
        close_ready(idx);
    }
    if (stage != Stage::Main) {
        // faro_spawn always records its child in svc.pid.  Auxiliary commands
        // (Pre/Post/Reload/Stop/StopPost) must never displace the owned main
        // process, otherwise a later stop loses the only pid it can signal.
        u.svc.pid = prev_pid;
        u.aux_pid = rc < 0 ? 0 : pid;
    }
    if (rc < 0) {
        if (stage == Stage::Reload || stage == Stage::Stop ||
            stage == Stage::StopPost) {
            /* Hook failures are local to the operation.  Reload and stop
             * hooks must never mark a running service as failed to start. */
            note("WARN", "unit " + std::string(u.svc.name) +
                             ": cannot spawn auxiliary command: " +
                             std::string(std::strerror(-rc)));
            return rc;
        }
        fail_start(idx, "cannot spawn: " + std::string(std::strerror(-rc)));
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
    if (rc >= 0 && ready_read >= 0) {
        detail::ReadyTag *tag = new detail::ReadyTag{this, u.id};

        u.ready_fd = ready_read;
        u.ready_tag = tag;
        if (faro_loop_add_fd(loop_, ready_read, FARO_EV_READ, detail::ready_cb, tag) < 0) {
            (void)close(ready_read);
            u.ready_fd = -1;
            delete tag;
            u.ready_tag = nullptr;
            fail_start(idx, "cannot watch ready-notification pipe");
            return -1;
        }
    }
    children_[pid] = ChildInfo{idx, stage};
    if (stage == Stage::Main) {
        u.main_pid = pid;
        u.svc.pid = pid;
        u.aux_pid = 0;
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
        if (u.svc.type == FARO_TYPE_BGPROCESS && !u.file.spec.pid_file.empty()) {
            /* A pid-file left by the previous run can name an unrelated
             * process that reused the pid.  Remove it before the launcher
             * starts, so the stop path can only read a pid published by this
             * launch. */
            errno = 0;
            if (unlink(u.file.spec.pid_file.c_str()) != 0 && errno != ENOENT) {
                fail_start(idx, "cannot remove stale pid-file: " +
                                    u.file.spec.pid_file + ": " +
                                    std::strerror(errno));
                return;
            }
        }
        if (spawn_command(idx, u.file.spec.exec_start, Stage::Main, nullptr) < 0) {
            return;
        }
        u.stage = Stage::Post;
        u.step = 0;
        if (u.file.spec.type == SvcType::Notify) {
            u.svc.state = FARO_STARTING;
        } else if (u.svc.type == FARO_TYPE_PROCESS) {
            if (u.ready_fd >= 0) {
                u.svc.state = FARO_STARTING;
            } else {
                u.svc.state = FARO_STARTED;
                spawn_post(idx);
            }
        } else if (u.svc.type == FARO_TYPE_BGPROCESS) {
            /* Wait for the launcher to exit and the pid-file to name the daemon. */
            u.svc.state = FARO_STARTING;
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
        cancel_start_timer(idx);
        if (u.svc.type == FARO_TYPE_SCRIPTED) {
            finalize_scripted(idx);
        }
        return;
    }
    if (spawn_command(idx, u.file.spec.exec_start_post, Stage::Post, nullptr) < 0) {
        return;
    }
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

    if (u.bg_start_ticks != 0 && detail::read_pid_start_ticks(u.svc.pid, ticks)) {
        if (ticks == u.bg_start_ticks) {
            arm_bg_poll(idx);
            return;
        }
        /* The pid exists but its kernel start time changed: the daemon is
         * gone and an unrelated process now owns the recycled pid. */
        note("WARN", "bgprocess " + u.key + " pid reused before poll; treating daemon as exited");
    } else {
        errno = 0;
        if (kill(u.svc.pid, 0) == 0 || errno == EPERM) {
            arm_bg_poll(idx);
            return;
        }
    }
    u.main_pid = 0;
    u.svc.pid = 0;
    u.bg_start_ticks = 0;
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
    if (u.svc.target == FARO_STOPPED) {
        pid_t stopped_daemon = 0;
        std::ifstream pid_in(u.file.spec.pid_file);

        if (pid_in && (pid_in >> stopped_daemon) && stopped_daemon > 1) {
            (void)faro_signal_service(stopped_daemon, SIGTERM);
            u.main_pid = stopped_daemon;
            u.svc.pid = stopped_daemon;
            (void)detail::read_pid_start_ticks(stopped_daemon, u.bg_start_ticks);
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
    if (!(in >> daemon) || daemon <= 1 || (in >> extra)) {
        fail_start(idx, "invalid pid in pid-file: " + u.file.spec.pid_file);
        return;
    }
    u.main_pid = daemon;
    u.svc.pid = daemon;
    (void)detail::read_pid_start_ticks(daemon, u.bg_start_ticks);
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
