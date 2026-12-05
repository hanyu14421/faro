// Faro — PID 1 / supervisor entry point.
// SPDX-License-Identifier: MIT
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "faro/loop.h"
#include "manager/cgroup.hpp"
#include "manager/control.hpp"
#include "manager/manager.hpp"

namespace {

faro_loop *g_loop = nullptr;
faro::Manager *g_mgr = nullptr;
bool g_shutting_down = false;
bool g_done = false;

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
    g_mgr->advance();
    if ((g_shutting_down || g_mgr->is_shutting_down()) && g_mgr->finished()) {
        g_done = true;
        return;
    }
    (void)faro_loop_add_timer(g_loop, faro_now_ns() + 250000000ull, tick_cb, nullptr);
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
    case SIGTERM:
    case SIGINT:
        g_shutting_down = true;
        if (g_mgr != nullptr) {
            g_mgr->shutdown();
        }
        break;
    case SIGHUP:
        if (g_mgr != nullptr) {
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
                "            [--environment FILE] [--shutdown-on-exit] [--supervise]\n"
                "            [--version]\n");
}

}  // namespace

int main(int argc, char **argv)
{
    std::string units_dir = "/etc/faro/units";
    std::string log_dir = "/var/log/faro";
    std::string socket_path = "/run/faro/control.sock";
    std::string env_path = "/etc/faro/environment";
    std::string cgroup_path;
    bool shutdown_on_exit = false;
    bool supervise = false;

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
        } else if (arg == "--cgroup-path" && i + 1 < argc) {
            cgroup_path = argv[++i];
        } else if (arg == "--shutdown-on-exit") {
            shutdown_on_exit = true;
        } else if (arg == "--supervise") {
            supervise = true;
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

    make_dir(log_dir);

    faro_loop loop;
    if (faro_loop_init(&loop, on_signal, nullptr) != 0) {
        std::fprintf(stderr, "faro: cannot initialise event loop\n");
        return 1;
    }
    g_loop = &loop;

    faro::Manager mgr(&loop, units_dir, log_dir);
    std::string err;

    if (!mgr.load(err)) {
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

    if (!mgr.start_boot(err)) {
        std::fprintf(stderr, "faro: %s\n", err.c_str());
    }

    (void)faro_loop_add_timer(&loop, faro_now_ns() + 250000000ull, tick_cb, nullptr);

    while (!g_done) {
        (void)faro_loop_run_once(&loop, 16);
    }

    control.close_listener();
    g_mgr = nullptr;
    g_loop = nullptr;
    faro_loop_fini(&loop);
    (void)unlink(socket_path.c_str());

    if (shutdown_on_exit) {
        std::printf("faro: all units stopped%s\n", supervise ? " (supervise)" : "");
    }
    return 0;
}
