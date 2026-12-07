// Faro — control command parsing helpers.
// SPDX-License-Identifier: MIT
#include "manager/control_util.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <string>

namespace faro {
namespace detail {

int signal_from_text(const std::string &text)
{
    static const struct {
        const char *name;
        int sig;
    } k_table[] = {
        {"TERM", SIGTERM}, {"SIGTERM", SIGTERM}, {"KILL", SIGKILL},
        {"SIGKILL", SIGKILL}, {"INT", SIGINT}, {"SIGINT", SIGINT},
        {"HUP", SIGHUP}, {"SIGHUP", SIGHUP}, {"QUIT", SIGQUIT},
        {"USR1", SIGUSR1}, {"USR2", SIGUSR2},
    };

    for (const auto &e : k_table) {
        if (text == e.name) {
            return e.sig;
        }
    }
    char *end = nullptr;
    errno = 0;
    long n = std::strtol(text.c_str(), &end, 10);

    if (errno != 0 || end == text.c_str() || *end != '\0' || n <= 0 || n >= NSIG) {
        return 0;
    }
    return static_cast<int>(n);
}

bool action_from(const Fields &f, const std::string &cmd, ShutdownAction &out)
{
    std::string a = f.count("action") != 0 ? f.at("action") : cmd;

    if (a == "reboot" || a == "soft-reboot") {
        out = ShutdownAction::Reboot;
    } else if (a == "halt" || a == "halt-system") {
        out = ShutdownAction::Halt;
    } else if (a == "poweroff" || a == "shutdown") {
        out = ShutdownAction::PowerOff;
    } else {
        return false;
    }
    return true;
}

bool is_read_only(const std::string &cmd)
{
    return cmd == "ping" || cmd == "hello" || cmd == "version" || cmd == "help" ||
           cmd == "status" || cmd == "list" || cmd == "is-started" ||
           cmd == "is-failed" || cmd == "catlog" || cmd == "environment" ||
           cmd == "getallenv" || cmd == "listenenv" ||
           cmd == "query-load-mech" || cmd == "is-enabled";
}

}  // namespace detail
}  // namespace faro
