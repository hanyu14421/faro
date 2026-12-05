// Faro — supervisor implementation.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <pwd.h>
#include <grp.h>
#include <sys/wait.h>

#include "faro/reap.h"
#include "faro/spawn.h"

namespace faro {
namespace {

struct TimerTag {
    Manager *mgr;
    int idx;
    bool stop;
};

void restart_timer_cb(void *user)
{
    TimerTag *t = static_cast<TimerTag *>(user);

    t->mgr->handle_restart_timer(t->idx);
    delete t;
}

void stop_timer_cb(void *user)
{
    TimerTag *t = static_cast<TimerTag *>(user);

    t->mgr->handle_stop_timer(t->idx);
    delete t;
}

void child_cb(pid_t pid, int status, void *user)
{
    static_cast<Manager *>(user)->handle_child(pid, status);
}

int signal_number(const std::string &name, int fallback)
{
    static const struct {
        const char *name;
        int sig;
    } k_table[] = {
        {"TERM", SIGTERM}, {"KILL", SIGKILL}, {"INT", SIGINT}, {"HUP", SIGHUP},
        {"QUIT", SIGQUIT}, {"USR1", SIGUSR1}, {"USR2", SIGUSR2},
    };

    if (name.empty()) {
        return fallback;
    }
    for (const auto &e : k_table) {
        if (name == e.name || name == std::string("SIG") + e.name) {
            return e.sig;
        }
    }
    return fallback;
}

void load_env_file(Manager &mgr, const std::string &path,
                   std::vector<std::pair<std::string, std::string>> &into)
{
    std::ifstream in(path);
    std::string line;

    if (!in) {
        mgr.note("WARN", "cannot read environment file: " + path);
        return;
    }
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line == "!clear") {
            into.clear();
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            mgr.note("WARN", "bad environment file line: " + path);
            continue;
        }
        into.emplace_back(line.substr(0, eq), line.substr(eq + 1));
    }
}

}  // namespace

Manager::Manager(faro_loop *loop, std::string units_dir, std::string log_dir)
    : loop_(loop), units_dir_(std::move(units_dir)), log_dir_(std::move(log_dir))
{
}

Manager::~Manager() = default;

void Manager::note(const char *level, const std::string &msg)
{
    (void)level;
    (void)fprintf(stderr, "faro: %s\n", msg.c_str());
}

int Manager::index_of(const std::string &name) const
{
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].svc.name == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool Manager::load(std::string &err)
{
    std::vector<std::string> paths;
    namespace fs = std::filesystem;

    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(units_dir_, ec)) {
        std::string name = entry.path().filename().string();

        if (name.size() > 8 && name.compare(name.size() - 8, 8, ".service") == 0) {
            paths.push_back(entry.path().string());
        }
    }
    if (ec) {
        err = "cannot read units directory " + units_dir_ + ": " + ec.message();
        return false;
    }
    std::sort(paths.begin(), paths.end());

    for (const auto &path : paths) {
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

        Unit u;
        u.file = std::move(file);
        faro_service_init(&u.svc, u.file.name.c_str(),
                          u.file.spec.type == SvcType::Scripted
                              ? FARO_TYPE_SCRIPTED
                              : FARO_TYPE_PROCESS);
        u.log_path = log_dir_ + "/" + u.file.name + ".log";
        units_.push_back(std::move(u));
    }

    resolve_deps(err);
    return true;
}

void Manager::resolve_deps(std::string &err)
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];
        auto resolve = [&](const std::vector<std::string> &names,
                          std::vector<int> &out) {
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
        resolve(u.file.spec.after_names, u.after);
        if (!u.reqs.empty()) {
            u.svc.pinned = 0;
        }
    }
    if (!err.empty()) {
        return;
    }
}

int Manager::kill_signal_of(const Unit &u) const
{
    return signal_number(u.file.spec.kill_signal, SIGTERM);
}

int Manager::spawn_stage(int idx)
{
    Unit &u = units_[idx];
    const ServiceSpec &spec = u.file.spec;
    const std::vector<std::string> *cmds =
        (u.stage == Stage::Pre) ? &spec.exec_start_pre : &spec.exec_start;

    std::vector<std::string> argv_store = *cmds;
    std::vector<char *> argv;
    for (auto &s : argv_store) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    std::vector<std::pair<std::string, std::string>> env_pairs = env_;
    for (const auto &kv : spec.env) {
        env_pairs.push_back(kv);
    }
    for (const auto &f : spec.env_files) {
        load_env_file(*this, f, env_pairs);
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

    struct faro_spawn_spec sp;
    pid_t pid = 0;

    std::memset(&sp, 0, sizeof(sp));
    sp.argv = argv.data();
    sp.envp = envp.data();
    sp.log_path = u.log_path.c_str();
    sp.cwd = spec.working_dir.empty() ? nullptr : spec.working_dir.c_str();
    sp.uid = uid;
    sp.gid = gid;

    int rc = faro_spawn(&u.svc, &sp, &pid);
    if (rc < 0) {
        fail_start(idx, "fork failed: " + std::string(std::strerror(-rc)));
        return rc;
    }
    if (u.stage == Stage::Main && u.svc.type == FARO_TYPE_PROCESS) {
        u.svc.state = FARO_STARTED;
    }
    return 0;
}

int Manager::start_unit(int idx)
{
    Unit &u = units_[idx];
    int rc;

    if (u.svc.state != FARO_STOPPED) {
        return 0;
    }
    u.svc.state = FARO_STARTING;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    u.stage = Stage::Pre;
    u.step = 0;
    if (u.file.spec.exec_start_pre.empty()) {
        u.stage = Stage::Main;
    }
    rc = spawn_stage(idx);
    if (rc < 0) {
        return rc;
    }
    return 0;
}

void Manager::fail_start(int idx, const std::string &why)
{
    Unit &u = units_[idx];

    u.svc.state = FARO_STOPPED;
    u.svc.failed = 1;
    u.svc.target = FARO_STOPPED;
    u.stage = Stage::None;
    if (u.restart_timer >= 0) {
        faro_loop_cancel_timer(loop_, u.restart_timer);
        u.restart_timer = -1;
    }
    note("ERR", "unit " + std::string(u.svc.name) + " failed to start: " + why);
}

void Manager::arm_restart(int idx)
{
    Unit &u = units_[idx];
    TimerTag *tag = new TimerTag{this, idx, false};
    uint64_t delay_ns = static_cast<uint64_t>(std::max(0, u.file.spec.restart_sec)) * 1000000000ull;

    if (u.restart_timer >= 0) {
        faro_loop_cancel_timer(loop_, u.restart_timer);
        u.restart_timer = -1;
    }
    u.restart_timer = faro_loop_add_timer(loop_, faro_now_ns() + delay_ns,
                                          restart_timer_cb, tag);
    if (u.restart_timer < 0) {
        delete tag;
    }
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
        u.svc.state = FARO_STOPPED;
        u.stage = Stage::None;
    }
}

void Manager::stop_unit(int idx)
{
    Unit &u = units_[idx];

    if (u.svc.state == FARO_STOPPED) {
        u.svc.target = FARO_STOPPED;
        return;
    }
    if (u.svc.state == FARO_STARTED && u.svc.pid == 0) {
        /* Scripted service that already finished its command. */
        u.svc.state = FARO_STOPPED;
        u.svc.target = FARO_STOPPED;
        return;
    }

    u.svc.target = FARO_STOPPED;
    if (u.svc.pid > 0) {
        (void)faro_signal_service(u.svc.pid, kill_signal_of(u));
        if (u.stop_timer < 0) {
            TimerTag *tag = new TimerTag{this, idx, true};
            uint64_t timeout_ns =
                static_cast<uint64_t>(std::max(0, u.file.spec.stop_timeout_sec)) * 1000000000ull;

            u.stop_timer = faro_loop_add_timer(loop_, faro_now_ns() + timeout_ns,
                                               stop_timer_cb, tag);
            if (u.stop_timer < 0) {
                delete tag;
            }
        }
    } else {
        u.svc.state = FARO_STOPPED;
        u.stage = Stage::None;
    }
}

int Manager::find_by_pid(pid_t pid) const
{
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].svc.pid == pid && pid > 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void Manager::handle_child(pid_t pid, int status)
{
    int idx = find_by_pid(pid);

    if (idx < 0) {
        return;   /* orphan or unknown child: reaped and ignored */
    }
    Unit &u = units_[idx];
    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;

    u.svc.pid = 0;
    if (u.stop_timer >= 0) {
        faro_loop_cancel_timer(loop_, u.stop_timer);
        u.stop_timer = -1;
    }

    if (u.svc.target == FARO_STOPPED) {
        u.stage = Stage::None;
        u.svc.state = FARO_STOPPED;
        u.svc.failed = 0;
        u.svc.last_status = status;
        if (u.restart_after_stop) {
            u.restart_after_stop = false;
            u.svc.target = FARO_STARTED;
            (void)start_unit(idx);
            advance();
        }
        return;
    }

    if (u.stage == Stage::Pre) {
        if (!ok) {
            fail_start(idx, "ExecStartPre failed");
            return;
        }
        u.stage = Stage::Main;
        if (spawn_stage(idx) < 0) {
            return;
        }
        return;
    }

    u.stage = Stage::None;
    if (u.svc.type == FARO_TYPE_SCRIPTED) {
        if (ok) {
            u.svc.last_status = status;
            if (u.file.spec.remain_after_exit) {
                u.svc.state = FARO_STARTED;
                u.svc.target = FARO_STARTED;
            } else {
                u.svc.state = FARO_STOPPED;
                u.svc.target = FARO_STOPPED;
            }
            u.svc.failed = 0;
        } else {
            u.svc.last_status = status;
            u.svc.state = FARO_STOPPED;
            u.svc.target = FARO_STOPPED;
            u.svc.failed =
                !(WIFSIGNALED(status) && (WTERMSIG(status) == SIGTERM || WTERMSIG(status) == SIGKILL));
        }
        return;
    }

    faro_service_on_exit(&u.svc, status);
    if (u.svc.failed != 0 && u.svc.target == FARO_STARTED) {
        const ServiceSpec &spec = u.file.spec;
        bool want_restart = (spec.restart == RestartPolicy::Always) ||
                            (spec.restart == RestartPolicy::OnFailure && u.svc.failed != 0);

        if (want_restart && u.restart_count < spec.restart_limit) {
            u.restart_count++;
            u.svc.target = FARO_STARTED;
            arm_restart(idx);
        } else if (want_restart) {
            note("ERR", "unit " + std::string(u.svc.name) + ": restart limit reached");
            u.svc.target = FARO_STOPPED;
        }
    } else if (u.svc.failed == 0 && u.svc.target == FARO_STARTED &&
               u.file.spec.restart == RestartPolicy::Always &&
               u.restart_count < u.file.spec.restart_limit) {
        u.restart_count++;
        u.svc.target = FARO_STARTED;
        arm_restart(idx);
    }
}

void Manager::on_sigchld()
{
    faro_reap_children(child_cb, this);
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
    u.svc.failed = 0;
    u.restart_count = 0;
    advance();
    if (u.svc.state == FARO_STOPPED) {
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
    stop_unit(idx);
    if (units_[idx].svc.state == FARO_STOPPED) {
        units_[idx].restart_after_stop = false;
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
    if (faro_signal_service(units_[idx].svc.pid, signo) < 0) {
        err = "cannot signal unit: " + name;
        return -1;
    }
    return 0;
}

void Manager::shutdown()
{
    shutting_down_ = true;
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].svc.state != FARO_STOPPED) {
            stop_unit(static_cast<int>(i));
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
            for (int dep : u.reqs) {
                Unit &d = units_[static_cast<size_t>(dep)];

                if (d.svc.state != FARO_STARTED) {
                    if (d.svc.failed != 0) {
                        broken = true;
                    } else {
                        d.svc.target = FARO_STARTED;
                        blocked = true;
                        changed = true;
                    }
                }
            }
            for (int dep : u.wants) {
                Unit &d = units_[static_cast<size_t>(dep)];

                if (d.svc.state == FARO_STOPPED && d.svc.failed == 0) {
                    d.svc.target = FARO_STARTED;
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
}
}  // namespace faro
