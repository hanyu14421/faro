// Faro — PID 1 / supervisor entry point.
// SPDX-License-Identifier: MIT
#include <cerrno>
#include <cstddef>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/reboot.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "boot/boot.h"
#include "env/detect.hpp"
#include "faro/loop.h"
#include "manager/cgroup.hpp"
#include "manager/control.hpp"
#include "manager/manager.hpp"

namespace {

faro_loop *g_loop = nullptr;
faro::Manager *g_mgr = nullptr;
bool g_shutting_down = false;
bool g_done = false;
bool g_recovery_entered = false;
faro::ShutdownAction g_action = faro::ShutdownAction::PowerOff;

void enter_recovery(const std::string &reason)
{
    if (g_recovery_entered) {
        return;
    }
    g_recovery_entered = true;
    std::fprintf(stderr, "faro: entering recovery: %s\n", reason.c_str());

    const char *shell = "/etc/faro/emergency-shell";

    if (access(shell, X_OK) == 0) {
        pid_t pid = fork();

        if (pid == 0) {
            execl(shell, shell, static_cast<char *>(nullptr));
            _exit(127);
        }
    }
    std::fprintf(stderr, "faro: recovery mode: control socket accepts repair commands; "
                         "PID 1 stays alive\n");
}

void make_dir(const std::string &path)
{
    if (mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
        std::fprintf(stderr, "faro: cannot create %s: %s\n", path.c_str(),
                     std::strerror(errno));
    }
}

void tick_cb(void *user)
{
    (void)user;
    if (g_mgr == nullptr) {
        return;
    }
    /* Reserve the next tick before advance() can allocate other timers.  The
     * callback's own slot has already been released, so this must succeed;
     * otherwise the manager would lose its only periodic safety net. */
    if (!g_done && faro_loop_add_timer(g_loop, faro_now_ns() + 250000000ull,
                                      tick_cb, nullptr) < 0) {
        std::fprintf(stderr, "faro: cannot re-arm manager tick\n");
    }
    g_mgr->advance();
    if (!g_recovery_entered) {
        std::string reason;

        if (g_mgr->boot_transaction_failed(reason)) {
            enter_recovery(reason);
        }
    }
    if ((g_shutting_down || g_mgr->is_shutting_down()) && g_mgr->finished()) {
        g_done = true;
    }
}

const char *action_name(faro::ShutdownAction action)
{
    switch (action) {
    case faro::ShutdownAction::Halt:
        return "halt";
    case faro::ShutdownAction::Reboot:
        return "reboot";
    case faro::ShutdownAction::PowerOff:
        break;
    }
    return "poweroff";
}

void run_shutdown_hook(faro::ShutdownAction action)
{
    const char *candidates[] = {"/etc/faro/shutdown-hook", "/usr/lib/faro/shutdown-hook"};

    for (const char *path : candidates) {
        if (access(path, X_OK) != 0) {
            continue;
        }
        pid_t pid = fork();

        if (pid == 0) {
            execl(path, path, action_name(action), static_cast<char *>(nullptr));
            _exit(127);
        }
        if (pid > 0) {
            int status = 0;

            (void)waitpid(pid, &status, 0);
            std::fprintf(stderr, "faro: shutdown hook %s exited %d\n", path, status);
        }
        return;
    }
}

/* Container managers that speak the sd_notify protocol need to know whether
 * the requested action was reboot or poweroff; then PID 1 can simply exit.
 * This is the same handshake systemd-shutdown performs before reboot(2). */
void notify_container_supervisor(faro::ShutdownAction action)
{
    const char *path = std::getenv("NOTIFY_SOCKET");

    if (path == nullptr || path[0] == '\0') {
        return;
    }

    std::string message = "EXIT_STATUS=0\nX_SYSTEMD_SHUTDOWN=";
    message += action_name(action);
    message += "\nFARO_SHUTDOWN=";
    message += action_name(action);
    message += "\n";

    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        return;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    socklen_t len = 0;

    if (path[0] == '@') {
        size_t n = std::strlen(path + 1);

        if (n + 2 > sizeof(addr.sun_path)) {
            close(fd);
            return;
        }
        addr.sun_path[0] = '\0';
        std::memcpy(addr.sun_path + 1, path + 1, n);
        len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n);
    } else {
        size_t n = std::strlen(path);

        if (n + 1 > sizeof(addr.sun_path)) {
            close(fd);
            return;
        }
        std::memcpy(addr.sun_path, path, n + 1);
        len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + n + 1);
    }
    (void)sendto(fd, message.data(), message.size(), 0,
                 reinterpret_cast<const sockaddr *>(&addr), len);
    close(fd);
}

/* Last-resort sweep, like OpenRC's final TERM/KILL and systemd-shutdown.
 * Units are already stopped; this catches orphans and processes that escaped
 * the unit cgroup before we unmount or leave the container. */
void sweep_remaining_processes()
{
    if (kill(-1, SIGTERM) != 0) {
        if (errno == ESRCH) {
            return;
        }
    } else {
        std::fprintf(stderr, "faro: sending SIGTERM to remaining processes\n");
    }

    struct timespec start;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        pid_t reaped;

        while ((reaped = waitpid(-1, nullptr, WNOHANG)) > 0) {
        }
        if (reaped < 0 && errno == ECHILD) {
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                          (now.tv_nsec - start.tv_nsec) / 1000000L;

        if (elapsed_ms >= 3000) {
            break;
        }
        struct timespec pause{0, 100 * 1000 * 1000};
        (void)nanosleep(&pause, nullptr);
    }
    std::fprintf(stderr, "faro: sending SIGKILL to remaining processes\n");
    (void)kill(-1, SIGKILL);

    for (int i = 0; i < 10; i++) {
        while (waitpid(-1, nullptr, WNOHANG) > 0) {
        }
        struct timespec pause{0, 50 * 1000 * 1000};
        (void)nanosleep(&pause, nullptr);
    }
    sync();
}

/* Called only after all services have stopped and the control socket is gone.
 * As PID 1 faro must never return to the kernel: it either reboots or spins. */
void finish_machine(faro::ShutdownAction action, bool is_pid1, bool in_container,
                    bool shutdown_on_exit)
{
    if (shutdown_on_exit || !is_pid1) {
        return;
    }
    sweep_remaining_processes();
    if (in_container) {
        notify_container_supervisor(action);
        return;
    }
    run_shutdown_hook(action);
    sync();

    int cmd = RB_POWER_OFF;

    if (action == faro::ShutdownAction::Reboot) {
        cmd = RB_AUTOBOOT;
    } else if (action == faro::ShutdownAction::Halt) {
        cmd = RB_HALT_SYSTEM;
    }
    std::fprintf(stderr, "faro: PID 1 shutdown: %s\n", action_name(action));
    if (reboot(cmd) != 0) {
        std::fprintf(stderr, "faro: reboot(2) failed: %s\n", std::strerror(errno));
    }
    for (;;) {
        (void)sleep(60);
    }
}

void on_signal(int signo, void *user)
{
    (void)user;
    switch (signo) {
    case SIGCHLD:
        if (g_mgr != nullptr) {
            g_mgr->on_sigchld();
            g_mgr->advance();
        }
        break;
    case SIGINT:
        g_action = faro::ShutdownAction::Reboot;
        g_shutting_down = true;
        if (g_mgr != nullptr) {
            g_mgr->shutdown(g_action);
        }
        break;
    case SIGTERM:
#ifdef SIGPWR
    case SIGPWR:
#endif
        g_action = faro::ShutdownAction::PowerOff;
        g_shutting_down = true;
        if (g_mgr != nullptr) {
            g_mgr->shutdown(g_action);
        }
        break;
    case SIGHUP:
        /* A reload must not start new units after shutdown has begun. */
        if (g_mgr != nullptr && !g_shutting_down && !g_mgr->is_shutting_down()) {
            std::string err;

            if (g_mgr->reload(err)) {
                std::fprintf(stderr, "faro: reloaded on SIGHUP\n");
            } else {
                std::fprintf(stderr, "faro: reload failed: %s\n", err.c_str());
            }
        }
        break;
    default:
        break;
    }
}

void usage()
{
    std::printf("usage: faro [--units DIR] [--log-dir DIR] [--socket PATH]\n"
                "            [--environment FILE] [--fstab FILE] [--cgroup-path PATH] [--state-dir DIR]\n"
                "            [--shutdown-on-exit] [--supervise] [--early-boot]\n"
                "            [--version]\n");
}

}  // namespace

int main(int argc, char **argv)
{
    /* Adopt orphaned service grandchildren so daemonizing services remain
     * trackable even when faro itself is not PID 1. */
    (void)prctl(PR_SET_CHILD_SUBREAPER, 1);

    std::string units_dir = "/etc/faro/units";
    std::string log_dir = "/var/log/faro";
    std::string socket_path = "/run/faro/control.sock";
    std::string env_path = "/etc/faro/environment";
    std::string fstab_path;
    bool fstab_given = false;
    std::string cgroup_path;
    std::string state_dir = "/var/lib/faro";
    bool shutdown_on_exit = false;
    bool supervise = false;
    bool early_boot = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--units" && i + 1 < argc) {
            units_dir = argv[++i];
        } else if (arg == "--log-dir" && i + 1 < argc) {
            log_dir = argv[++i];
        } else if (arg == "--socket" && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (arg == "--environment" && i + 1 < argc) {
            env_path = argv[++i];
        } else if (arg == "--fstab" && i + 1 < argc) {
            fstab_path = argv[++i];
            fstab_given = true;
        } else if (arg == "--cgroup-path" && i + 1 < argc) {
            cgroup_path = argv[++i];
        } else if (arg == "--state-dir" && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (arg == "--shutdown-on-exit") {
            shutdown_on_exit = true;
        } else if (arg == "--supervise") {
            supervise = true;
        } else if (arg == "--early-boot") {
            early_boot = true;
        } else if (arg == "--version") {
            std::printf("faro 0.1.0\n");
            return 0;
        } else if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "faro: unknown argument: %s\n", arg.c_str());
            usage();
            return 2;
        }
    }

    bool recovery = false;
    std::string recovery_reason;
    bool verified_pid1 = false;
    bool is_pid1 = faro_boot_is_pid1(&verified_pid1);

    if (!fstab_given && is_pid1) {
        fstab_path = "/etc/fstab";
    }

    if ((is_pid1 && !supervise) || early_boot) {
        char boot_err[256] = {0};
        faro::EnvProbe probe = faro::probe_environment();

        if (faro_boot_run(probe.in_container, boot_err, sizeof(boot_err)) != 0) {
            recovery = true;
            recovery_reason = boot_err;
        } else {
            std::printf("faro: early boot stages complete%s\n",
                        probe.in_container ? " (container)" : "");
        }
    }

    make_dir(log_dir);

    faro_loop loop;
    if (faro_loop_init(&loop, on_signal, nullptr) != 0) {
        std::fprintf(stderr, "faro: cannot initialise event loop\n");
        return 1;
    }
    g_loop = &loop;

    faro::Manager mgr(&loop, units_dir, log_dir, state_dir);
    std::string err;

    if (!mgr.load(err)) {
        std::fprintf(stderr, "faro: %s\n", err.c_str());
        faro_loop_fini(&loop);
        return 1;
    }
    if (!fstab_path.empty() && !mgr.load_fstab(fstab_path, err)) {
        std::fprintf(stderr, "faro: %s\n", err.c_str());
        faro_loop_fini(&loop);
        return 1;
    }
    if (!mgr.load_environment(env_path, err)) {
        std::fprintf(stderr, "faro: %s\n", err.c_str());
        faro_loop_fini(&loop);
        return 1;
    }
    if (!cgroup_path.empty()) {
        std::string cg_err;

        if (!faro::cgroup_path_valid(cgroup_path, cg_err)) {
            std::fprintf(stderr, "faro: %s\n", cg_err.c_str());
            faro_loop_fini(&loop);
            return 1;
        }
        mgr.set_default_cgroup(cgroup_path);
    }
    g_mgr = &mgr;

    faro::Control control(&loop, mgr, socket_path);
    if (!control.listen(err)) {
        std::fprintf(stderr, "faro: %s\n", err.c_str());
        g_mgr = nullptr;
        faro_loop_fini(&loop);
        return 1;
    }
    std::printf("faro: control socket %s (proto %s)\n", socket_path.c_str(),
                faro::Control::k_proto);
    mgr.set_event_sink([&control](const std::string &line) { control.publish(line); });

    if (recovery) {
        enter_recovery(recovery_reason);
    } else if (!mgr.start_boot(err)) {
        std::fprintf(stderr, "faro: %s\n", err.c_str());
    }

    if (faro_loop_add_timer(&loop, faro_now_ns() + 250000000ull, tick_cb, nullptr) < 0) {
        std::fprintf(stderr, "faro: cannot arm the manager tick\n");
    }

    while (!g_done) {
        (void)faro_loop_run_once(&loop, 16);
    }

    faro::ShutdownAction action = mgr.shutdown_action();
    int shutdown_failures = mgr.shutdown_failures();

    if (shutdown_failures != 0) {
        std::fprintf(stderr,
                     "faro: shutdown is not clean: %d unit(s) left for kernel cleanup\n",
                     shutdown_failures);
    }
    control.close_listener();
    g_mgr = nullptr;
    g_loop = nullptr;
    faro_loop_fini(&loop);
    {
        struct stat st {};

        if (lstat(socket_path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
            (void)unlink(socket_path.c_str());
        }
    }

    if (shutdown_on_exit) {
        std::printf("faro: all units stopped%s\n", supervise ? " (supervise)" : "");
    }
    faro::EnvProbe shutdown_probe = faro::probe_environment();

    finish_machine(action, is_pid1, shutdown_probe.in_container, shutdown_on_exit);
    return 0;
}
