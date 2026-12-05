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

bool status_list_match(const std::vector<std::string> &list, int status)
{
    for (const auto &item : list) {
        long value = std::strtol(item.c_str(), nullptr, 10);

        if (value > 0 || (item == "0" && value == 0)) {
            if (WIFEXITED(status) && WEXITSTATUS(status) == static_cast<int>(value)) {
                return true;
            }
            continue;
        }
        int sig = signal_number(item, 0);

        if (sig != 0 && WIFSIGNALED(status) && WTERMSIG(status) == sig) {
            return true;
        }
    }
    return false;
}

bool restart_wanted(const ServiceSpec &spec, bool failed, int status)
{
    if (status_list_match(spec.restart_prevent_exit_status, status)) {
        return false;
    }
    bool forced = status_list_match(spec.restart_force_exit_status, status);
    bool base = false;

    switch (spec.restart) {
    case RestartPolicy::No:
        return false;
    case RestartPolicy::Always:
        base = true;
        break;
    case RestartPolicy::OnFailure:
        base = failed;
        break;
    case RestartPolicy::OnSuccess:
        base = !failed;
        break;
    case RestartPolicy::OnAbnormal:
        base = failed && WIFSIGNALED(status);
        break;
    case RestartPolicy::OnAbort:
        base = failed && WIFSIGNALED(status) && WCOREDUMP(status);
        break;
    }
    return base || forced;
}

bool exit_is_failure(const ServiceSpec &spec, int status)
{
    if (status_list_match(spec.success_exit_status, status)) {
        return false;
    }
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

void env_set(std::vector<std::pair<std::string, std::string>> &into,
             const std::string &name, const std::string &value)
{
    into.erase(std::remove_if(into.begin(), into.end(),
                              [&](const std::pair<std::string, std::string> &kv) {
                                  return kv.first == name;
                              }),
               into.end());
    into.emplace_back(name, value);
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
        env_set(into, line.substr(0, eq), line.substr(eq + 1));
    }
}

std::vector<std::string> collect_units(const std::string &dir, std::error_code &ec)
{
    namespace fs = std::filesystem;

    std::vector<std::string> paths;

    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        std::string name = entry.path().filename().string();
        bool regular = entry.is_regular_file(ec);

        if (ec) {
            ec.clear();
            continue;
        }
        bool suffixed =
            (name.size() > 8 && name.compare(name.size() - 8, 8, ".service") == 0) ||
            (name.size() > 6 && name.compare(name.size() - 6, 6, ".timer") == 0) ||
            (name.size() > 7 && name.compare(name.size() - 7, 7, ".socket") == 0) ||
            (name.size() > 7 && name.compare(name.size() - 7, 7, ".target") == 0) ||
            (name.size() > 6 && name.compare(name.size() - 6, 6, ".mount") == 0) ||
            (name.size() > 5 && name.compare(name.size() - 5, 5, ".swap") == 0);

        /* dinit itself does not require a filename suffix.  Load an
         * extensionless regular file as a service; `type = internal` turns it
         * into a target during parsing. */
        if (regular && (suffixed || name.find('.') == std::string::npos)) {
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
