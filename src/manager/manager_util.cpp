// Faro — small helpers shared by the manager translation units.
// SPDX-License-Identifier: MIT
#include "manager/manager_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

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
    std::string upper;

    for (char c : name) {
        upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    for (const auto &e : k_table) {
        if (upper == e.name || upper == std::string("SIG") + e.name) {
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
        char *end = nullptr;
        errno = 0;
        long value = std::strtol(item.c_str(), &end, 10);

        if (errno == 0 && end != item.c_str() && *end == '\0') {
            if (value >= 0 && value <= 255 && WIFEXITED(status) &&
                WEXITSTATUS(status) == static_cast<int>(value)) {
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

    /* SIGKILL is deliberately absent: the OOM killer and the operator both
     * use it, so it cannot prove that Faro initiated the stop.  A requested
     * stop is already distinguished by the unit's STOPPING/target state. */
    return sig == SIGTERM || sig == SIGINT || sig == SIGHUP ||
           sig == SIGUSR1 || sig == SIGUSR2;
}

void env_set(std::vector<std::pair<std::string, std::string>> &into,
             const std::string &name, const std::string &value)
{
    if (name.empty() || name.find('=') != std::string::npos ||
        name.find('\0') != std::string::npos ||
        value.find('\0') != std::string::npos) {
        return;
    }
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

bool rotate_log_if_needed(const std::string &path, uint64_t max_bytes, int backups,
                           std::string &err)
{
    err.clear();
    if (path.empty() || max_bytes == 0) {
        return true;
    }
    int in = open(path.c_str(), O_RDONLY | O_CLOEXEC);

    if (in < 0) {
        if (errno == ENOENT) {
            return true;
        }
        err = "cannot open log for rotation: " + std::string(std::strerror(errno));
        return false;
    }
    struct stat st;

    if (fstat(in, &st) != 0) {
        err = "cannot stat log for rotation: " + std::string(std::strerror(errno));
        (void)close(in);
        return false;
    }
    if (static_cast<uint64_t>(st.st_size) < max_bytes) {
        (void)close(in);
        return true;
    }
    if (backups <= 0) {
        int live = open(path.c_str(), O_WRONLY | O_CLOEXEC);

        if (live < 0 || ftruncate(live, 0) != 0) {
            err = "cannot truncate log: " + std::string(std::strerror(errno));
            if (live >= 0) {
                (void)close(live);
            }
            (void)close(in);
            return false;
        }
        (void)close(live);
        (void)close(in);
        return true;
    }

    std::string tmpl = path + ".1.tmp.XXXXXX";
    std::vector<char> tmpname(tmpl.begin(), tmpl.end());

    tmpname.push_back('\0');
    int out = mkstemp(tmpname.data());

    if (out < 0) {
        err = "cannot create temporary log backup: " + std::string(std::strerror(errno));
        (void)close(in);
        return false;
    }
    std::string tmp(tmpname.data());
    bool ok = true;

    if (fchmod(out, 0640) != 0) {
        err = "cannot set temporary log backup mode: " +
              std::string(std::strerror(errno));
        ok = false;
    }
    off_t copied = 0;

    while (ok && copied < st.st_size) {
        char buf[64 * 1024];
        ssize_t n = pread(in, buf, sizeof(buf), copied);

        if (n <= 0) {
            err = "cannot read log during rotation: " + std::string(std::strerror(errno));
            ok = false;
            break;
        }
        ssize_t written = 0;

        while (written < n) {
            ssize_t w = write(out, buf + written, static_cast<size_t>(n - written));

            if (w < 0 && errno == EINTR) {
                continue;
            }
            if (w <= 0) {
                err = "cannot write log backup: " + std::string(std::strerror(errno));
                ok = false;
                break;
            }
            written += w;
        }
        copied += n;
    }
    if (ok && fsync(out) != 0) {
        err = "cannot flush log backup: " + std::string(std::strerror(errno));
        ok = false;
    }
    if (close(out) != 0 && ok) {
        err = "cannot close log backup: " + std::string(std::strerror(errno));
        ok = false;
    }
    if (!ok) {
        (void)unlink(tmp.c_str());
        (void)close(in);
        return false;
    }

    /* The new backup is complete on disk.  Only now move the old backups,
     * so a failed copy cannot destroy the previous generation.  A multi-file
     * rename cannot be truly atomic; if a later shift fails, roll the moves
     * already made back and say so in the log instead of pretending the old
     * backup set was untouched. */
    std::vector<std::pair<std::string, std::string>> shifted;
    bool oldest_replaced = false;
    bool oldest_unknown = false;
    std::string oldest_unknown_reason;

    auto oldest_note = [&]() -> std::string {
        if (oldest_replaced) {
            return "; oldest generation may have been replaced";
        }
        if (oldest_unknown) {
            return "; cannot determine whether oldest generation was replaced: " +
                   oldest_unknown_reason;
        }
        return std::string();
    };

    auto rollback = [&]() -> std::string {
        std::string failure;

        for (auto it = shifted.rbegin(); it != shifted.rend(); ++it) {
            if (std::rename(it->second.c_str(), it->first.c_str()) != 0) {
                if (!failure.empty()) {
                    failure += "; ";
                }
                failure += it->second + " -> " + it->first + ": " +
                           std::strerror(errno);
            }
        }
        return failure;
    };

    for (int i = backups; i > 1; i--) {
        std::string from = path + "." + std::to_string(i - 1);
        std::string to = path + "." + std::to_string(i);

        bool oldest_existed = false;

        if (i == backups) {
            struct stat oldest_st;

            /* lstat(), not stat(): rename() replaces the directory entry,
             * including a dangling symlink whose target does not exist. */
            if (lstat(to.c_str(), &oldest_st) == 0) {
                oldest_existed = true;
            } else if (errno != ENOENT) {
                oldest_unknown = true;
                oldest_unknown_reason = std::strerror(errno);
            }
        }
        if (std::rename(from.c_str(), to.c_str()) != 0) {
            if (errno == ENOENT) {
                continue;
            }
            std::string why = std::strerror(errno);
            std::string rb = rollback();

            err = "cannot shift log backup " + from + ": " + why;
            if (!shifted.empty()) {
                if (rb.empty()) {
                    err += "; rolled back " + std::to_string(shifted.size()) +
                           " completed shift(s)";
                } else {
                    err += "; rollback incomplete: " + rb;
                }
            }
            if (!shifted.empty()) {
                err += oldest_note();
            }
            (void)unlink(tmp.c_str());
            (void)close(in);
            return false;
        }
        shifted.emplace_back(from, to);
        if (i == backups) {
            if (oldest_existed) {
                oldest_replaced = true;
            }
        }
    }
    std::string dst = path + ".1";

    if (std::rename(tmp.c_str(), dst.c_str()) != 0) {
        std::string why = std::strerror(errno);
        std::string rb = rollback();

        err = "cannot install log backup: " + why;
        if (!shifted.empty()) {
            if (rb.empty()) {
                err += "; rolled back " + std::to_string(shifted.size()) +
                       " completed shift(s)";
            } else {
                err += "; rollback incomplete: " + rb;
            }
        }
        if (!shifted.empty()) {
            err += oldest_note();
        }
        (void)unlink(tmp.c_str());
        (void)close(in);
        return false;
    }
    int live = open(path.c_str(), O_WRONLY | O_CLOEXEC);

    if (live < 0) {
        err = "log backup installed but live log cannot be reopened; " +
              std::to_string(shifted.size()) +
              " old backup(s) were already shifted: " + std::strerror(errno) +
              oldest_note();
        (void)close(in);
        return false;
    }
    if (ftruncate(live, 0) != 0) {
        err = "log backup installed but truncation failed; " +
              std::to_string(shifted.size()) +
              " old backup(s) were already shifted: " + std::strerror(errno) +
              oldest_note();
        (void)close(live);
        (void)close(in);
        return false;
    }
    (void)close(live);
    (void)close(in);
    return true;
}

void child_cb(pid_t pid, int status, void *user)
{
    static_cast<Manager *>(user)->handle_child(pid, status);
}

}  // namespace detail

int Manager::add_dep(int idx, const std::string &kind, const std::string &dep, std::string &err)
{
    operation_error_ = OperationError::Generic;
    int dep_idx = index_of(dep);

    if (dep_idx < 0) {
        return fail(OperationError::NotFound, "dependency not found: " + dep, err);
    }
    if (dep_idx == idx) {
        err = "unit cannot depend on itself";
        return -1;
    }

    Unit &u = units_[static_cast<size_t>(idx)];

    std::vector<int> *list = nullptr;
    bool hard = false;
    bool milestone = false;

    if (kind == "requires" || kind == "require" || kind == "need" ||
        kind == "regular") {
        list = &u.reqs;
        hard = true;
    } else if (kind == "wants" || kind == "want" || kind == "waits-for") {
        list = &u.wants;
    } else if (kind == "milestone" || kind == "depends-ms") {
        list = &u.milestones;
        milestone = true;
    } else if (kind == "after") {
        list = &u.after;
    } else {
        err = "unknown dependency kind: " + kind;
        return -1;
    }
    bool added = false;

    if (std::find(list->begin(), list->end(), dep_idx) == list->end()) {
        list->push_back(dep_idx);
        added = true;
    }
    if (hard) {
        Unit &d = units_[static_cast<size_t>(dep_idx)];

        /* dinit only requires state consistency for a regular need
         * dependency: when the dependent is not stopped, the dependency must
         * already be started.  A stopped dependent will pull it in on its
         * next start. */
        if (u.svc.state != FARO_STOPPED && d.svc.state != FARO_STARTED) {
            if (added) {
                list->pop_back();
            }
            err = "dependency is not started: " + d.key;
            return -1;
        }
    }
    if (hard || milestone) {
        std::string cycle;

        if (!hard_dependency_cycle(cycle)) {
            if (added) {
                list->pop_back();
            }
            err = cycle;
            return -1;
        }
    }
    refresh_pin_propagation();
    return 0;
}

int Manager::rm_dep(int idx, const std::string &kind, const std::string &dep, std::string &err)
{
    operation_error_ = OperationError::Generic;
    int dep_idx = index_of(dep);

    if (dep_idx < 0) {
        return fail(OperationError::NotFound, "dependency not found: " + dep, err);
    }
    Unit &u = units_[static_cast<size_t>(idx)];

    std::vector<int> *list = nullptr;
    bool hard = false;
    bool milestone = false;

    if (kind == "requires" || kind == "require" || kind == "need" ||
        kind == "regular") {
        list = &u.reqs;
        hard = true;
    } else if (kind == "wants" || kind == "want" || kind == "waits-for") {
        list = &u.wants;
    } else if (kind == "milestone" || kind == "depends-ms") {
        list = &u.milestones;
        milestone = true;
    } else if (kind == "after") {
        list = &u.after;
    } else {
        err = "unknown dependency kind: " + kind;
        return -1;
    }
    std::vector<int>::iterator it =
        std::find(list->begin(), list->end(), dep_idx);

    if (it == list->end()) {
        return fail(OperationError::NotFound,
                    "dependency not found: " + kind + " " + dep, err);
    }
    list->erase(it);
    Unit &d = units_[static_cast<size_t>(dep_idx)];

    /* Removing the last activation edge releases a dependency-only unit, as a
     * normal stop of the dependent would.  Ordered-only edges do not activate. */
    if ((hard || milestone || list == &u.wants) && d.auto_pulled &&
        d.svc.state != FARO_STOPPED) {
        std::string release_err;

        (void)release_unit(std::string(d.svc.name), release_err);
    }
    refresh_pin_propagation();
    return 0;
}

}  // namespace faro
