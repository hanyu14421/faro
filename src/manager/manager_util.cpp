// Faro — small helpers shared by the manager translation units.
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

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

std::string read_log_tail(const std::string &path, int lines)
{
    if (lines <= 0) {
        lines = 40;
    }
    if (lines > 1000) {
        lines = 1000;
    }
    std::ifstream in(path, std::ios::binary);

    if (!in) {
        return std::string();
    }
    in.seekg(0, std::ios::end);
    std::streamoff size = in.tellg();

    if (size <= 0) {
        return std::string();
    }
    const std::streamoff kWindow = 1024 * 1024;
    std::streamoff start = size > kWindow ? size - kWindow : 0;

    in.seekg(start, std::ios::beg);
    std::string data(static_cast<size_t>(size - start), '\0');
    in.read(&data[0], static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<size_t>(in.gcount()));

    bool trailing_newline = !data.empty() && data.back() == '\n';
    size_t end = trailing_newline ? data.size() - 1 : data.size();
    size_t begin = 0;
    int seen = 0;

    for (size_t i = end; i > 0; i--) {
        if (data[i - 1] == '\n') {
            seen++;
            if (seen == lines) {
                begin = i;
                break;
            }
        }
    }
    std::string out = data.substr(begin, end - begin);

    if (trailing_newline) {
        out.push_back('\n');
    }
    return out;
}

void rotate_log_if_needed(const std::string &path, uint64_t max_bytes, int backups)
{
    if (path.empty() || max_bytes == 0) {
        return;
    }
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);

    if (fd < 0) {
        return;   /* nothing to rotate yet */
    }
    struct stat st;

    if (fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) < max_bytes) {
        (void)close(fd);
        return;
    }
    if (backups <= 0) {
        (void)ftruncate(fd, 0);
        (void)close(fd);
        return;
    }
    for (int i = backups; i > 1; i--) {
        std::string from = path + "." + std::to_string(i - 1);
        std::string to = path + "." + std::to_string(i);

        (void)std::rename(from.c_str(), to.c_str());
    }
    std::string dst = path + ".1";
    int out = open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);

    if (out < 0) {
        (void)close(fd);
        return;
    }
    bool ok = true;
    off_t copied = 0;

    while (copied < st.st_size) {
        char buf[64 * 1024];
        ssize_t n = pread(fd, buf, sizeof(buf), copied);

        if (n <= 0) {
            ok = false;
            break;
        }
        ssize_t written = 0;

        while (written < n) {
            ssize_t w = write(out, buf + written, static_cast<size_t>(n - written));

            if (w <= 0) {
                ok = false;
                break;
            }
            written += w;
        }
        if (!ok) {
            break;
        }
        copied += n;
    }
    (void)close(out);
    if (ok) {
        (void)ftruncate(fd, 0);
    } else {
        (void)unlink(dst.c_str());
    }
    (void)close(fd);
}

void child_cb(pid_t pid, int status, void *user)
{
    static_cast<Manager *>(user)->handle_child(pid, status);
}

}  // namespace detail
}  // namespace faro
