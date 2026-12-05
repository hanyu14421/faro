// Faro — small helpers shared by the manager translation units.
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>

#include "faro/reap.h"

namespace faro {
namespace detail {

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

bool success_status(int status)
{
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool exit_is_failure(const ServiceSpec &spec, int status)
{
    switch (spec.failure_conditions) {
    case FailureConditions::None:
        return false;
    case FailureConditions::ProcessStops:
        return true;
    case FailureConditions::ProcessFails:
        break;
    }
    if (success_status(status)) {
        return false;
    }
    return !deliberate_signal(status);
}

bool deliberate_signal(int status)
{
    if (!WIFSIGNALED(status)) {
        return false;
    }
    int sig = WTERMSIG(status);

    return sig == SIGTERM || sig == SIGKILL || sig == SIGINT || sig == SIGHUP ||
           sig == SIGUSR1 || sig == SIGUSR2;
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

std::vector<std::string> collect_units(const std::string &dir, std::error_code &ec)
{
    namespace fs = std::filesystem;

    std::vector<std::string> paths;

    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        std::string name = entry.path().filename().string();

        if ((name.size() > 8 && name.compare(name.size() - 8, 8, ".service") == 0) ||
            (name.size() > 6 && name.compare(name.size() - 6, 6, ".timer") == 0) ||
            (name.size() > 7 && name.compare(name.size() - 7, 7, ".socket") == 0)) {
            paths.push_back(entry.path().string());
        }
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

void child_cb(pid_t pid, int status, void *user)
{
    static_cast<Manager *>(user)->handle_child(pid, status);
}

}  // namespace detail
}  // namespace faro
