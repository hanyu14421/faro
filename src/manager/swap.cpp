// Faro — swap units.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"
#include "manager/device.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/swap.h>

#ifndef SWAP_FLAG_DISCARD_ONCE
#define SWAP_FLAG_DISCARD_ONCE 0x20000
#endif
#ifndef SWAP_FLAG_DISCARD_PAGES
#define SWAP_FLAG_DISCARD_PAGES 0x40000
#endif

namespace faro {
namespace {

bool swap_active(const std::string &what)
{
    std::ifstream in("/proc/swaps");
    std::string line;

    if (!in) {
        return false;
    }
    /* Skip the header. */
    std::getline(in, line);
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string path;

        if (ss >> path && path == what) {
            return true;
        }
    }
    return false;
}

int swap_flags(const std::string &options, std::string &error)
{
    int flags = 0;
    size_t start = 0;

    while (start <= options.size()) {
        size_t comma = options.find(',', start);
        std::string opt = options.substr(start, comma == std::string::npos
                                                     ? std::string::npos
                                                     : comma - start);

        if (opt == "discard") {
            flags |= SWAP_FLAG_DISCARD;
        } else if (opt == "discard=once") {
            flags |= SWAP_FLAG_DISCARD_ONCE;
        } else if (opt == "discard=pages") {
            flags |= SWAP_FLAG_DISCARD_PAGES;
        } else if (opt.compare(0, 4, "pri=") == 0) {
            int prio = 0;
            char trailing = 0;

            if (std::sscanf(opt.c_str() + 4, "%d%c", &prio, &trailing) != 1 ||
                prio < -1 || prio > 32767) {
                error = "invalid swap priority: " + opt;
                return -1;
            }
            if (prio >= 0) {
                flags |= SWAP_FLAG_PREFER;
                flags |= (prio << SWAP_FLAG_PRIO_SHIFT) & SWAP_FLAG_PRIO_MASK;
            }
        } else if (opt.empty() || opt == "sw" || opt == "defaults") {
            /* no-op */
        } else if (opt == "noauto" || opt == "nofail" ||
                   opt.compare(0, 10, "x-systemd.") == 0) {
            /* boot policy, not a swap(2) flag */
        } else {
            error = "unsupported swap option: " + opt;
            return -1;
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return flags;
}

}  // namespace

int Manager::start_swap(int idx)
{
    Unit &u = units_[idx];

    if (u.svc.state == FARO_STARTED) {
        return 0;
    }
    std::string option_error;
    int flags = swap_flags(u.file.swap.options, option_error);

    if (flags < 0) {
        note("ERR", "swap " + std::string(u.svc.name) + " failed: " + option_error);
        u.svc.target = FARO_STOPPED;
        u.svc.failed = 1;
        release_dependencies(idx);
        return -1;
    }
    std::string what;
    std::string resolve_error;

    if (resolve_device_spec(u.file.swap.what, what, resolve_error) != 0) {
        note("ERR", "swap " + std::string(u.svc.name) + " failed: " + resolve_error);
        u.svc.target = FARO_STOPPED;
        u.svc.failed = 1;
        release_dependencies(idx);
        return -1;
    }
    if (!swap_active(what)) {
        if (swapon(what.c_str(), flags) != 0) {
            int rc = errno;

            note("ERR", "swap " + std::string(u.svc.name) + " failed: " + std::strerror(rc));
            u.svc.target = FARO_STOPPED;
            u.svc.failed = 1;
            release_dependencies(idx);
            return -1;
        }
    }
    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STARTED;
    u.svc.failed = 0;
    u.svc.pid = 0;
    return 0;
}

void Manager::stop_swap(int idx)
{
    Unit &u = units_[idx];

    u.svc.target = FARO_STOPPED;
    if (u.svc.state == FARO_STOPPED) {
        release_dependencies(idx);
        return;
    }
    std::string what;
    std::string resolve_error;

    if (resolve_device_spec(u.file.swap.what, what, resolve_error) != 0) {
        note("ERR", "swap " + std::string(u.svc.name) + " stop failed: " + resolve_error);
        if (shutting_down_) {
            note("ERR", "unit " + std::string(u.svc.name) +
                            ": leaving unresolved swap for kernel shutdown");
            shutdown_failures_++;
            u.svc.state = FARO_STOPPED;
            u.svc.failed = 1;
            u.svc.last_status = 1;
            release_dependencies(idx);
            return;
        }
        u.svc.state = FARO_STARTED;
        u.svc.failed = 1;
        u.svc.last_status = 1;
        return;
    }
    if (swap_active(what) && swapoff(what.c_str()) != 0) {
        int rc = errno;

        note("ERR", "swapoff " + std::string(u.svc.name) + " failed: " + std::strerror(rc));
        if (shutting_down_) {
            note("ERR", "unit " + std::string(u.svc.name) +
                            ": leaving swap for kernel shutdown");
            shutdown_failures_++;
            u.svc.state = FARO_STOPPED;
            u.svc.failed = 1;
            u.svc.last_status = 1;
            release_dependencies(idx);
            return;
        }
        /* Keep the unit active: the swap area is still in use. */
        u.svc.state = FARO_STARTED;
        u.svc.failed = 1;
        u.svc.last_status = 1;
        return;
    }
    u.svc.state = FARO_STOPPED;
    u.svc.failed = 0;
    u.svc.pid = 0;
    release_dependencies(idx);
}

void Manager::start_fstab_swaps()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind == UnitKind::Swap && u.file.swap.auto_start &&
            u.svc.state == FARO_STOPPED && u.svc.failed == 0) {
            u.svc.target = FARO_STARTED;
            u.auto_pulled = false;
        }
    }
}

}  // namespace faro
