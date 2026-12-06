// Faro — readiness notification and watchdog (no libsystemd dependency).
// SPDX-License-Identifier: MIT
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "faro/spawn.h"
#include "manager/manager_internal.hpp"
#include "manager/manager.hpp"

namespace faro {

namespace {

constexpr uint64_t k_ns_per_sec = 1000000000ull;

pid_t stat_ppid(pid_t pid)
{
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/status", pid);
    FILE *f = std::fopen(path, "r");

    if (f == nullptr) {
        return 0;
    }
    char line[256];
    pid_t ppid = 0;

    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::sscanf(line, "PPid:%d", &ppid) == 1) {
            break;
        }
    }
    std::fclose(f);
    return ppid;
}

bool is_descendant(pid_t pid, pid_t ancestor)
{
    if (pid <= 0 || ancestor <= 0) {
        return false;
    }
    for (int depth = 0; depth < 64; depth++) {
        if (pid == ancestor) {
            return true;
        }
        pid = stat_ppid(pid);
        if (pid <= 1) {
            return false;
        }
    }
    return false;
}

std::string field_value(const std::string &line, size_t eq)
{
    return (eq == std::string::npos) ? std::string() : line.substr(eq + 1);
}

}  // namespace

namespace detail {

void ready_cb(int fd, unsigned revents, void *user)
{
    ReadyTag *tag = static_cast<ReadyTag *>(user);

    (void)fd;
    if ((revents & (FARO_EV_READ | FARO_EV_HUP | FARO_EV_ERROR)) == 0) {
        return;
    }
    tag->mgr->handle_ready(tag->unit_id);
}

void notify_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    detail::NotifyTag *t = static_cast<detail::NotifyTag *>(user);

    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->handle_notify(idx);
    }
}

void watchdog_cb(void *user)
{
    detail::TimerTag *t = static_cast<detail::TimerTag *>(user);

    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->handle_watchdog(idx);
    }
    delete t;
}

}  // namespace detail

int Manager::open_notify(int idx)
{
    Unit &u = units_[idx];

    close_notify(idx);

    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        return -errno;
    }
    int one = 1;

    if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof(one)) != 0) {
        int err = errno;

        (void)close(fd);
        note("ERR", "unit " + std::string(u.svc.name) +
                        ": cannot enable SO_PASSCRED: " + std::strerror(err));
        return -err;
    }

    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    char name[96];
    std::snprintf(name, sizeof(name), "faro-notify/%d/%d/%llu", ::getpid(),
                  idx, static_cast<unsigned long long>(u.svc.generation));
    std::memcpy(addr.sun_path + 1, name, std::strlen(name));
    size_t addr_len = offsetof(struct sockaddr_un, sun_path) + 1 + std::strlen(name);

    if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), addr_len) != 0) {
        int err = errno;

        (void)close(fd);
        return -err;
    }
    detail::NotifyTag *tag = new detail::NotifyTag{this, u.id};

    if (faro_loop_add_fd(loop_, fd, FARO_EV_READ, detail::notify_cb, tag) < 0) {
        delete tag;
        (void)close(fd);
        return -ENOSPC;
    }
    u.notify_fd = fd;
    u.notify_tag = tag;
    u.notify_socket = "@" + std::string(name);
    u.notify_status.clear();
    u.notify_reloading = false;
    return 0;
}

void Manager::close_ready(int idx)
{
    Unit &u = units_[idx];

    if (u.ready_fd < 0) {
        return;
    }
    (void)faro_loop_del_fd(loop_, u.ready_fd);
    (void)close(u.ready_fd);
    u.ready_fd = -1;
    delete static_cast<detail::ReadyTag *>(u.ready_tag);
    u.ready_tag = nullptr;
}

void Manager::handle_ready(uint64_t unit_id)
{
    int idx = index_of_id(unit_id);

    if (idx < 0) {
        return;
    }
    Unit &u = units_[idx];

    if (u.ready_fd < 0 || u.svc.state != FARO_STARTING) {
        close_ready(idx);
        return;
    }
    char buf[64];
    ssize_t n = read(u.ready_fd, buf, sizeof(buf));

    if (n > 0) {
        close_ready(idx);
        u.svc.state = FARO_STARTED;
        u.svc.failed = 0;
        spawn_post(idx);
        return;
    }
    if (n == 0) {
        close_ready(idx);
        fail_start(idx, "ready-notification pipe closed without a byte");
        return;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return;
    }
    close_ready(idx);
    fail_start(idx, "cannot read ready-notification pipe");
}

void Manager::close_notify(int idx)
{
    Unit &u = units_[idx];

    cancel_watchdog(idx);
    if (u.notify_tag != nullptr) {
        delete static_cast<detail::NotifyTag *>(u.notify_tag);
        u.notify_tag = nullptr;
    }
    if (u.notify_fd >= 0) {
        (void)faro_loop_del_fd(loop_, u.notify_fd);
        (void)close(u.notify_fd);
        u.notify_fd = -1;
    }
    u.notify_socket.clear();
    u.notify_status.clear();
    u.notify_reloading = false;
}

void Manager::arm_watchdog(int idx)
{
    Unit &u = units_[idx];

    cancel_watchdog(idx);
    if (u.file.spec.watchdog_sec <= 0 || u.svc.state != FARO_STARTED) {
        return;
    }
    detail::TimerTag *tag = new detail::TimerTag{this, u.id, false};
    uint64_t delay = static_cast<uint64_t>(u.file.spec.watchdog_sec) * k_ns_per_sec;

    u.watchdog_deadline_ns = faro_now_ns() + delay;
    /* The deadline is also enforced by the manager sweep, so a full timer
     * table delays the kill by at most one tick instead of disabling it. */
    u.watchdog_timer = faro_loop_add_timer(loop_, u.watchdog_deadline_ns,
                                           detail::watchdog_cb, tag);
    if (u.watchdog_timer < 0) {
        delete tag;
        note("WARN", "unit " + std::string(u.svc.name) +
                         ": no timer slot for watchdog; deadline sweep armed");
    }
}

void Manager::cancel_watchdog(int idx)
{
    Unit &u = units_[idx];

    /* Clear the deadline even when the timer allocation failed, otherwise a
     * stale deadline could kill a later instance of the same unit. */
    u.watchdog_deadline_ns = 0;
    if (u.watchdog_timer < 0) {
        return;
    }
    detail::TimerTag *tag =
        static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.watchdog_timer));

    delete tag;
    u.watchdog_timer = -1;
}

void Manager::handle_watchdog(int idx)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    u.watchdog_timer = -1;
    u.watchdog_deadline_ns = 0;
    if (u.svc.state != FARO_STARTED) {
        return;
    }
    note("ERR", "unit " + std::string(u.svc.name) + ": watchdog timeout, killing");
    if (u.main_pid > 0) {
        (void)faro_signal_service(u.main_pid, SIGABRT);
    } else if (u.svc.pid > 0) {
        (void)faro_signal_service(u.svc.pid, SIGABRT);
    }
}

void Manager::handle_notify(int idx)
{
    Unit &u = units_[idx];
    char buf[4096];
    struct msghdr msg;
    struct iovec iov;
    char control[CMSG_SPACE(sizeof(struct ucred))];

    std::memset(&msg, 0, sizeof(msg));
    std::memset(control, 0, sizeof(control));
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf) - 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    ssize_t n = recvmsg(u.notify_fd, &msg, MSG_DONTWAIT);

    if (n <= 0) {
        return;
    }
    if ((msg.msg_flags & MSG_TRUNC) != 0 || (msg.msg_flags & MSG_CTRUNC) != 0) {
        note("WARN", "unit " + std::string(u.svc.name) +
                         ": truncated notification datagram ignored");
        return;
    }
    buf[n] = '\0';
    pid_t sender = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) {
            sender = reinterpret_cast<struct ucred *>(CMSG_DATA(c))->pid;
        }
    }
    bool accepted = sender > 1 && u.main_pid > 0 &&
                    ((u.file.spec.notify_access == NotifyAccess::All)
                         ? is_descendant(sender, u.main_pid)
                         : (sender == u.main_pid));

    if (!accepted) {
        note("WARN", "unit " + std::string(u.svc.name) +
                         ": ignored readiness message from pid " + std::to_string(sender));
        return;
    }

    std::string message(buf, static_cast<size_t>(n));
    size_t pos = 0;

    while (pos < message.size()) {
        size_t nl = message.find('\n', pos);
        std::string line = message.substr(pos, (nl == std::string::npos) ? std::string::npos
                                                                        : nl - pos);
        pos = (nl == std::string::npos) ? message.size() : nl + 1;
        if (line.empty()) {
            continue;
        }
        size_t eq = line.find('=');
        std::string key = (eq == std::string::npos) ? line : line.substr(0, eq);
        std::string value = field_value(line, eq);

        if (key == "READY" && value == "1") {
            if (u.svc.state == FARO_STARTING) {
                u.svc.state = FARO_STARTED;
                u.svc.failed = 0;
                cancel_start_timer(idx);
                arm_watchdog(idx);
                note("INFO", "unit " + std::string(u.svc.name) + ": ready");
                spawn_post(idx);
            }
        } else if (key == "STATUS") {
            u.notify_status = value.substr(0, 200);
        } else if (key == "WATCHDOG" && value == "1") {
            arm_watchdog(idx);
        } else if (key == "RELOADING") {
            u.notify_reloading = (value == "1");
        } else if (key == "STOPPING" && value == "1") {
            note("INFO", "unit " + std::string(u.svc.name) + ": stopping per notification");
        } else if (key == "MAINPID") {
            char *end = nullptr;
            errno = 0;
            long pid = std::strtol(value.c_str(), &end, 10);

            if (errno != 0 || end == value.c_str() || *end != '\0' ||
                pid <= 1 || pid > INT_MAX) {
                note("WARN", "unit " + std::string(u.svc.name) + ": bad MAINPID notification");
                return;
            }
            pid_t target = static_cast<pid_t>(pid);

            if (target != u.main_pid && target != ::getpid()) {
                char proc[64];
                std::snprintf(proc, sizeof(proc), "/proc/%ld", pid);

                auto own = children_.find(target);
                bool owned_by_others = own != children_.end() && own->second.unit != idx;
                bool belongs = target == sender || is_descendant(target, u.main_pid) ||
                               is_descendant(target, sender);

                if (!owned_by_others && belongs && access(proc, F_OK) == 0) {
                    if (own == children_.end()) {
                        children_[target] = ChildInfo{idx, Stage::Main, false};
                    } else {
                        own->second.stage = Stage::Main;
                        own->second.ignored = false;
                    }
                    auto old = children_.find(u.main_pid);

                    if (old != children_.end()) {
                        old->second.ignored = true;
                    }
                    u.main_pid = target;
                    u.svc.pid = u.main_pid;
                } else {
                    note("WARN", "unit " + std::string(u.svc.name) +
                                     ": rejected MAINPID=" + value);
                }
            }
        } else if (key == "ERRNO") {
            note("WARN", "unit " + std::string(u.svc.name) + ": notification ERRNO=" + value);
        }
    }
}

}  // namespace faro
