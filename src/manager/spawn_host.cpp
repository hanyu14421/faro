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

namespace faro {

namespace {

constexpr uint64_t k_ns_per_sec = 1000000000ull;
constexpr uint64_t k_cgroup_poll_ns = 50000000ull;      // 50 ms
constexpr uint64_t k_cgroup_kill_grace_ns = 500000000ull; // 500 ms after SIGKILL

bool cgroup_stop_wait(const Unit &u)
{
    return u.file.spec.kill_mode == KillMode::ControlGroup &&
           !u.file.spec.cgroup_path.empty();
}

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
    for (size_t i = 0; i < pass_fds.size() && i < 4; i++) {
        sp.listen_fds[i] = pass_fds[i];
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
        u.aux_pid = pid;
    }
    if (rc < 0) {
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
    if (kill(u.svc.pid, 0) == 0 || errno == EPERM) {
        arm_bg_poll(idx);
        return;
    }
    if (errno != ESRCH) {
        arm_bg_poll(idx);
        return;
    }
    u.main_pid = 0;
    u.svc.pid = 0;
    u.svc.last_status = 0;
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 0;
    if (u.svc.target == FARO_STOPPED) {
        release_stopped(idx, 0);
        return;
    }
    bool want_restart = detail::restart_wanted(u.file.spec, false, 0);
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
    if (!detail::success_status(status)) {
        fail_start(idx, "bgprocess launcher exited with status " + std::to_string(status));
        return;
    }
    in.open(u.file.spec.pid_file);
    if (!in) {
        fail_start(idx, "cannot read pid-file: " + u.file.spec.pid_file);
        return;
    }
    if (!(in >> daemon) || daemon <= 1) {
        fail_start(idx, "invalid pid in pid-file: " + u.file.spec.pid_file);
        return;
    }
    if (u.svc.target == FARO_STOPPED) {
        (void)faro_signal_service(daemon, SIGTERM);
        release_stopped(idx, status);
        return;
    }
    u.main_pid = daemon;
    u.svc.pid = daemon;
    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STARTED;
    u.svc.failed = 0;
    u.stage = Stage::None;
    children_[daemon] = ChildInfo{idx, Stage::Main};
    arm_bg_poll(idx);
    spawn_post(idx);
}

int Manager::start_unit(int idx)
{
    Unit &u = units_[idx];

    u.completed_one_shot = false;
    u.failure_propagated = false;
    u.stop_propagated = false;
    u.restart_pending = false;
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
    close_notify(idx);
        close_ready(idx);
    cancel_bg_poll(idx);
    u.smooth_restarting = false;
    u.start_times.push_back(faro_now_ns());
    u.svc.state = FARO_STARTING;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    u.stage = Stage::Pre;
    u.step = 0;
    arm_start_timer(idx);
    spawn_next(idx);
    if (u.svc.state == FARO_STARTED) {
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

    u.start_timer = faro_loop_add_timer(loop_, faro_now_ns() + timeout_ns,
                                        detail::start_timer_cb, tag);
    if (u.start_timer < 0) {
        delete tag;
    }
}

void Manager::cancel_start_timer(int idx)
{
    Unit &u = units_[idx];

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
    if (u.svc.state != FARO_STARTING && !(u.svc.state == FARO_STARTED && u.stage == Stage::Post)) {
        return;
    }
    if (u.main_pid > 0) {
        (void)faro_signal_service(u.main_pid, SIGKILL);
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

    uint64_t window = static_cast<uint64_t>(u.file.spec.start_limit_interval_sec * 1e9);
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

    bool wanted = u.svc.target == FARO_STARTED;
    bool retry = allow_restart &&
                 (u.file.spec.restart == RestartPolicy::Always ||
                  u.file.spec.restart == RestartPolicy::OnFailure ||
                  u.file.spec.restart == RestartPolicy::OnAbnormal);
    bool running = u.main_pid > 0 || u.svc.pid > 0 || u.aux_pid > 0;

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

    if (u.restart_timer < 0) {
        return;
    }
    detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.restart_timer));

    delete tag;
    u.restart_timer = -1;
    u.restart_pending = false;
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
    detail::TimerTag *tag = new detail::TimerTag{this, u.id, false};
    uint64_t delay_ns = static_cast<uint64_t>(std::max(0, u.file.spec.restart_sec)) * k_ns_per_sec;

    cancel_restart_timer(idx);
    u.restart_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay_ns, detail::restart_timer_cb, tag);
    if (u.restart_timer < 0) {
        delete tag;
    } else {
        u.restart_pending = true;
    }
}

int Manager::reload_unit(const std::string &name, std::string &err)
{
    int idx = index_of(name);

    if (idx < 0) {
        err = "unit not loaded: " + name;
        return -1;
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
    if (spawn_command(idx, u.file.spec.exec_reload, Stage::Reload, nullptr) < 0) {
        err = "cannot spawn ExecReload for " + name;
        return -1;
    }
    return 0;
}

void Manager::handle_restart_timer(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.restart_timer = -1;
    if (shutting_down_ || u.svc.target != FARO_STARTED ||
        (u.svc.state != FARO_STOPPED && !(u.smooth_restarting && u.svc.state == FARO_STARTING))) {
        u.restart_pending = false;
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
    uint64_t now = faro_now_ns();
    bool cg_wait = cgroup_stop_wait(u) && u.svc.target == FARO_STOPPED;
    int cg_procs = cg_wait
                       ? faro_cgroup_has_procs(u.file.spec.cgroup_path.c_str())
                       : -1;

    auto rearm = [&](uint64_t delay_ns) {
        detail::TimerTag *tag = new detail::TimerTag{this, u.id, true};

        u.stop_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay_ns,
                                           detail::stop_timer_cb, tag);
        if (u.stop_timer < 0) {
            delete tag;
        }
    };

    if (cg_wait && now < u.stop_deadline_ns) {
        if (cg_procs == 0 && u.svc.pid == 0 && u.aux_pid == 0 && u.main_pid == 0) {
            stop_post(idx);
            return;
        }
        uint64_t left = u.stop_deadline_ns - now;

        rearm(std::min(left, k_cgroup_poll_ns));
        return;
    }

    if (cg_wait && u.cgroup_stop_killed && now >= u.stop_deadline_ns) {
        if (cg_procs > 0) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " cgroup still has processes after SIGKILL");
        }
        stop_post(idx);
        return;
    }

    if (u.svc.pid > 0 || u.aux_pid > 0 || u.main_pid > 0) {
        if (!u.file.spec.send_sigkill) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " did not stop in time; SendSIGKILL=no, leaving it");
            release_stopped(idx, u.main_status);
            return;
        } else {
            int sig = detail::signal_number(u.file.spec.final_kill_signal, SIGKILL);

            note("WARN", "unit " + std::string(u.svc.name) + " did not stop in time, killing");
            pid_t pids[3] = {u.main_pid, u.svc.pid, u.aux_pid};
            bool cgroup_signalled = false;

            if (u.file.spec.kill_mode == KillMode::ControlGroup &&
                !u.file.spec.cgroup_path.empty()) {
                cgroup_signalled =
                    faro_signal_cgroup(u.file.spec.cgroup_path.c_str(), sig) == 0;
            }
            for (pid_t p : pids) {
                if (p <= 0) {
                    continue;
                }
                if (u.file.spec.kill_mode == KillMode::Process) {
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
            if (cg_wait) {
                u.cgroup_stop_killed = true;
                u.stop_deadline_ns = now + k_cgroup_kill_grace_ns;
                rearm(k_cgroup_poll_ns);
            }
        }
    } else if (cg_wait && cg_procs > 0) {
        int sig = detail::signal_number(u.file.spec.final_kill_signal, SIGKILL);

        if (!u.file.spec.send_sigkill) {
            note("WARN", "unit " + std::string(u.svc.name) +
                             " cgroup did not stop in time; SendSIGKILL=no, leaving it");
            release_stopped(idx, u.main_status);
            return;
        }
        note("WARN", "unit " + std::string(u.svc.name) +
                         " cgroup did not stop in time, killing");
        (void)faro_signal_cgroup(u.file.spec.cgroup_path.c_str(), sig);
        u.cgroup_stop_killed = true;
        u.stop_deadline_ns = now + k_cgroup_kill_grace_ns;
        rearm(k_cgroup_poll_ns);
    } else if (u.svc.state != FARO_STOPPED) {
        if (cg_wait) {
            stop_post(idx);
        } else {
            release_stopped(idx, u.main_status);
        }
    }
}

void Manager::stop_post(int idx)
{
    Unit &u = units_[idx];

    cancel_stop_timer(idx);
    if (u.file.spec.exec_stop_post.empty()) {
        release_stopped(idx, u.main_status);
        return;
    }
    u.stage = Stage::StopPost;
    if (spawn_command(idx, u.file.spec.exec_stop_post, Stage::StopPost, nullptr) < 0) {
        release_stopped(idx, u.main_status);
    }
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
    u.cgroup_stop_killed = false;
    close_notify(idx);
        close_ready(idx);
    u.svc.state = FARO_STOPPED;
    u.svc.failed = keep_failed ? 1 : 0;
    u.svc.last_status = keep_failed ? 1 : status;
    u.svc.pid = 0;
    cancel_bg_poll(idx);
    u.main_pid = 0;
    u.aux_pid = 0;
    cancel_stop_timer(idx);
    if (u.restart_after_stop) {
        u.restart_after_stop = false;
        for (const auto &prep_name : u.file.spec.prepared_names) {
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
        u.svc.target = FARO_STARTED;
        (void)start_unit(idx);
        advance();
        return;
    }
    if (u.svc.target == FARO_STOPPED) {
        release_dependencies(idx);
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
                bool hard = std::find(other.reqs.begin(), other.reqs.end(),
                                      static_cast<int>(i)) != other.reqs.end() ||
                            std::find(other.milestones.begin(), other.milestones.end(),
                                      static_cast<int>(i)) != other.milestones.end();

                if (!hard) {
                    continue;
                }
                if (other.svc.failed && other.svc.state == FARO_STOPPED &&
                    other.svc.target == FARO_STOPPED) {
                    continue;
                }
                if (!other.svc.failed) {
                    note("ERR", "unit " + std::string(other.svc.name) +
                                     ": required dependency " +
                                     std::string(u.svc.name) + " failed");
                }
                other.svc.failed = 1;
                other.svc.last_status = 1;
                other.failure_propagated = false;
                other.svc.target = FARO_STOPPED;
                if (other.svc.state == FARO_STOPPED) {
                    other.keep_failed_after_stop = false;
                    continue;
                }
                if (other.svc.state == FARO_STOPPING && other.keep_failed_after_stop) {
                    continue;
                }
                other.keep_failed_after_stop = true;
                stop_unit(static_cast<int>(j));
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

void Manager::stop_unit(int idx)
{
    Unit &u = units_[idx];

    if (!u.stop_propagated) {
        u.stop_propagated = true;
        if (!u.restart_after_stop && !u.keep_failed_after_stop) {
            propagate_hard_stop(idx);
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
    if (u.svc.state == FARO_STOPPED) {
        u.svc.target = FARO_STOPPED;
        release_dependencies(idx);
        return;
    }
    u.svc.target = FARO_STOPPED;
    u.stop_deadline_ns =
        faro_now_ns() +
        static_cast<uint64_t>(std::max(0, u.file.spec.stop_timeout_sec)) * k_ns_per_sec;
    u.cgroup_stop_killed = false;
    if (u.svc.state == FARO_STARTING) {
        int sig = u.file.spec.start_interruptible ? SIGINT : stop_signal_of(u);
        int group = u.file.spec.signal_process_only ? 0 : 1;

        if (u.file.spec.kill_mode == KillMode::ControlGroup && group != 0 &&
            !u.file.spec.cgroup_path.empty()) {
            (void)faro_signal_cgroup(u.file.spec.cgroup_path.c_str(), sig);
        }
        if (u.svc.pid > 0) {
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
            return;
        }
    } else if (u.svc.pid > 0 || u.aux_pid > 0) {
        int sig = stop_signal_of(u);
        pid_t pids[2] = {u.svc.pid, u.aux_pid};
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
        if (u.main_pid > 0) {
            if (u.file.spec.kill_mode == KillMode::ControlGroup) {
                if (!cgroup_signalled || u.main_pid != u.svc.pid) {
                    (void)faro_signal_service(u.main_pid, sig);
                }
            } else {
                (void)kill(u.main_pid, sig);
            }
        }
    } else {
        stop_post(idx);
        return;
    }

    if (u.stop_timer < 0) {
        detail::TimerTag *tag = new detail::TimerTag{this, u.id, true};
        uint64_t timeout_ns =
            static_cast<uint64_t>(std::max(0, u.file.spec.stop_timeout_sec)) * k_ns_per_sec;
        uint64_t delay_ns = timeout_ns;

        if (cgroup_stop_wait(u) && delay_ns > k_cgroup_poll_ns) {
            delay_ns = k_cgroup_poll_ns;
        }
        u.stop_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay_ns,
                                           detail::stop_timer_cb, tag);
        if (u.stop_timer < 0) {
            delete tag;
        }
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
    if (u.main_pid == pid) {
        u.main_pid = 0;
        cancel_bg_poll(idx);
    }

    if (stage == Stage::Reload) {
        if (!ok) {
            note("WARN", "unit " + std::string(u.svc.name) + ": ExecReload failed");
        }
        return;
    }
    if (stage == Stage::Stop) {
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
    if (u.svc.target == FARO_STOPPED && stage != Stage::Post) {
        if (u.svc.state == FARO_STOPPED) {
            // Already finalised (e.g. a start timeout or spawn failure). Reaping
            // the killed child must not clear the recorded failure flag.
            u.stage = Stage::None;
            u.svc.pid = 0;
            cancel_start_timer(idx);
            return;
        }
        if (cgroup_stop_wait(u) &&
            faro_cgroup_has_procs(u.file.spec.cgroup_path.c_str()) > 0) {
            if (u.stop_timer < 0) {
                detail::TimerTag *tag = new detail::TimerTag{this, u.id, true};

                u.stop_timer = faro_loop_add_timer(loop_, faro_now_ns() + k_cgroup_poll_ns,
                                                   detail::stop_timer_cb, tag);
                if (u.stop_timer < 0) {
                    delete tag;
                }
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

    if (u.file.spec.type == SvcType::BgProcess && stage == Stage::Main) {
        finalize_bgprocess(idx, status);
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

    faro_service_on_exit(&u.svc, status);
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
    if (u.restart_timer < 0) {
        if ((ok || u.file.spec.always_chain) && u.svc.target == FARO_STARTED) {
            chain_after_exit(idx);
        }
        u.svc.target = FARO_STOPPED;
        release_dependencies(idx);
    }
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
