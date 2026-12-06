// Faro — control socket server.
// SPDX-License-Identifier: MIT
#include "manager/control.hpp"
#include "manager/control_util.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "faro/service.h"
#include "manager/manager_internal.hpp"
#include "env/detect.hpp"
#include "ipc/json.hpp"

namespace faro {

using detail::action_from;
using detail::is_read_only;
using detail::signal_from_text;

Control::Control(faro_loop *loop, Manager &mgr, std::string socket_path)
    : loop_(loop), mgr_(mgr), path_(std::move(socket_path))
{
}

Control::~Control()
{
    close_listener();
}
void Control::close_listener()
{
    if (listen_fd_ >= 0) {
        (void)faro_loop_del_fd(loop_, listen_fd_);
        (void)close(listen_fd_);
        listen_fd_ = -1;
    }
    for (auto &c : conns_) {
        if (c.fd >= 0) {
            (void)faro_loop_del_fd(loop_, c.fd);
            (void)close(c.fd);
        }
    }
    conns_.clear();
}

bool Control::listen(std::string &err)
{
    struct sockaddr_un addr;
    int fd;

    if (path_.size() + 1 >= sizeof(addr.sun_path)) {
        err = "socket path too long: " + path_;
        return false;
    }
    (void)unlink(path_.c_str());

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        err = "socket(): " + std::string(std::strerror(errno));
        return false;
    }
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        err = "bind(" + path_ + "): " + std::string(std::strerror(errno));
        (void)close(fd);
        return false;
    }
    if (chmod(path_.c_str(), 0660) != 0) {
        err = "chmod(" + path_ + "): " + std::string(std::strerror(errno));
        (void)close(fd);
        (void)unlink(path_.c_str());
        return false;
    }
    if (::listen(fd, 64) != 0) {
        err = "listen(): " + std::string(std::strerror(errno));
        (void)close(fd);
        (void)unlink(path_.c_str());
        return false;
    }
    listen_fd_ = fd;
    if (faro_loop_add_fd(loop_, fd, FARO_EV_READ, on_accept, this) < 0) {
        err = "cannot register control socket with event loop";
        (void)close(fd);
        (void)unlink(path_.c_str());
        listen_fd_ = -1;
        return false;
    }
    return true;
}
void Control::on_accept(int fd, unsigned events, void *user)
{
    (void)events;
    static_cast<Control *>(user)->accept_ready();
    (void)fd;
}

void Control::accept_ready()
{
    for (;;) {
        int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);

        if (cfd < 0) {
            return;
        }
        Conn c;
        c.fd = cfd;
        conns_.push_back(std::move(c));
        if (faro_loop_add_fd(loop_, cfd, FARO_EV_READ, on_conn, this) < 0) {
            (void)close(cfd);
            conns_.pop_back();
        }
    }
}

void Control::on_conn(int fd, unsigned events, void *user)
{
    static_cast<Control *>(user)->conn_ready(fd, events);
}

void Control::conn_ready(int fd, unsigned events)
{
    if ((events & FARO_EV_WRITE) != 0) {
        for (auto &c : conns_) {
            if (c.fd == fd) {
                flush_conn(c);
                break;
            }
        }
    }
    bool alive = false;

    for (const auto &c : conns_) {
        if (c.fd == fd) {
            alive = true;
            break;
        }
    }
    if (alive && (events & (FARO_EV_READ | FARO_EV_HUP | FARO_EV_ERROR)) != 0) {
        read_ready(fd);
    }
}

void Control::set_interest(Conn &c, unsigned events)
{
    if (c.fd < 0 || c.events == events) {
        return;
    }
    (void)faro_loop_del_fd(loop_, c.fd);
    if (faro_loop_add_fd(loop_, c.fd, events, on_conn, this) < 0) {
        int dead = c.fd;
        c.fd = -1;
        (void)close(dead);
        return;
    }
    c.events = events;
}

void Control::drop_fd(int fd)
{
    for (size_t i = 0; i < conns_.size(); i++) {
        if (conns_[i].fd == fd) {
            (void)faro_loop_del_fd(loop_, fd);
            (void)close(fd);
            conns_.erase(conns_.begin() + static_cast<long>(i));
            return;
        }
    }
}

void Control::flush_conn(Conn &c)
{
    while (!c.outbuf.empty()) {
        ssize_t n = send(c.fd, c.outbuf.data(), c.outbuf.size(), MSG_NOSIGNAL);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            int dead = c.fd;
            c.fd = -1;
            (void)faro_loop_del_fd(loop_, dead);
            (void)close(dead);
            return;
        }
        c.outbuf.erase(0, static_cast<size_t>(n));
    }
    if (c.outbuf.empty() && c.events != FARO_EV_READ) {
        set_interest(c, FARO_EV_READ);
    }
}

void Control::publish(const std::string &line)
{
    std::vector<int> dead;

    for (auto &c : conns_) {
        if (!c.subscriber || c.fd < 0) {
            continue;
        }
        c.outbuf += line;
        c.outbuf.push_back('\n');
        if (c.outbuf.size() > 65536) {
            dead.push_back(c.fd);
            continue;
        }
        set_interest(c, FARO_EV_READ | FARO_EV_WRITE);
        flush_conn(c);
        if (c.fd < 0) {
            dead.push_back(-1);
        }
    }
    for (int fd : dead) {
        if (fd >= 0) {
            drop_fd(fd);
        }
    }
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (it->fd < 0) {
            it = conns_.erase(it);
        } else {
            ++it;
        }
    }
}

void Control::read_ready(int fd)
{
    char buf[4096];

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));

        if (n == 0) {
            goto drop;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            goto drop;
        }
        {
            Conn *c = nullptr;
            for (auto &item : conns_) {
                if (item.fd == fd) {
                    c = &item;
                    break;
                }
            }
            if (c == nullptr) {
                goto drop;
            }
            c->buf.append(buf, static_cast<size_t>(n));
            if (c->buf.size() > 65536) {
                goto drop;
            }
            for (;;) {
                size_t nl = c->buf.find('\n');

                if (nl == std::string::npos) {
                    break;
                }
                std::string line = c->buf.substr(0, nl);
                c->buf.erase(0, nl + 1);
                if (!line.empty()) {
                    handle_line(fd, line);
                    /* A reply or event publication may drop this connection.
                     * Re-resolve the iterator before touching its buffer. */
                    c = nullptr;
                    for (auto &item : conns_) {
                        if (item.fd == fd) {
                            c = &item;
                            break;
                        }
                    }
                    if (c == nullptr) {
                        goto drop;
                    }
                }
            }
        }
    }
drop:
    drop_fd(fd);
}

bool Control::truthy(const std::string &value)
{
    return value == "true" || value == "1" || value == "yes";
}

bool Control::allowed_mutation(int fd) const
{
    struct ucred cred;
    socklen_t len = sizeof(cred);
    uid_t euid = geteuid();

    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return false;
    }
    if (cred.uid == 0) {
        return true;
    }
    return euid != 0 && cred.uid == euid;
}

void Control::reply(int fd, const std::string &body)
{
    std::string out = body;

    out.push_back('\n');
    for (auto &c : conns_) {
        if (c.fd != fd) {
            continue;
        }
        size_t sent = 0;

        while (sent < out.size()) {
            ssize_t n = send(fd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);

            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                int dead = c.fd;
                c.fd = -1;
                (void)faro_loop_del_fd(loop_, dead);
                (void)close(dead);
                return;
            }
            sent += static_cast<size_t>(n);
        }
        if (sent < out.size()) {
            c.outbuf += out.substr(sent);
            set_interest(c, FARO_EV_READ | FARO_EV_WRITE);
            flush_conn(c);
        }
        return;
    }
}

void Control::reply_ok(int fd, const std::string &req, const std::string &extra)
{
    std::string body = "{\"req\":" + quote(req) + ",\"ok\":\"true\"";

    if (!extra.empty()) {
        body += "," + extra;
    }
    body += "}";
    reply(fd, body);
}

void Control::reply_error(int fd, const std::string &req, const char *code,
                          const std::string &message)
{
    std::string body = "{\"req\":" + quote(req) + ",\"ok\":\"false\",\"code\":" +
                       quote(code) + ",\"message\":" + quote(message) + "}";

    reply(fd, body);
}

void Control::handle_line(int fd, const std::string &line)
{
    Fields f;
    std::string req;
    std::string cmd;

    if (!parse_object(line, f)) {
        reply_error(fd, "0", "FARO.E.IPC.BAD_REQUEST", "request is not a JSON object");
        return;
    }
    req = f.count("req") != 0 ? f.at("req") : "0";
    cmd = f.count("cmd") != 0 ? f.at("cmd") : "";

    if (cmd.empty()) {
        reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "missing cmd");
        return;
    }
    if (!is_read_only(cmd) && !allowed_mutation(fd)) {
        reply_error(fd, req, "FARO.E.IPC.PERMISSION", "permission denied for " + cmd);
        return;
    }

    if (cmd == "hello" || cmd == "ping") {
        reply_ok(fd, req, "\"proto\":\"" + std::string(k_proto) + "\",\"capabilities\":\"" +
                              std::string(k_caps) + "\"");
        return;
    }
    if (cmd == "version") {
        reply_ok(fd, req, "\"version\":\"0.1.0\"");
        return;
    }
    if (cmd == "help") {
        reply_ok(fd, req, "\"commands\":\"" + std::string(k_caps) + "\"");
        return;
    }
    if (cmd == "environment") {
        EnvProbe p = probe_environment();

        std::string body = "{\"req\":" + quote(req) + ",\"ok\":\"true\"," +
            "\"pid1\":\"" + (p.is_pid1 ? "yes" : "no") + "\"," +
            "\"pid1_evidence\":" + quote(p.pid1_evidence) + "," +
            "\"container\":" + quote(p.in_container ? p.container_kind : "none") + "," +
            "\"container_evidence\":" + quote(p.container_evidence) + "," +
            "\"cgroup\":\"" + std::to_string(p.cgroup_version) + "\"," +
            "\"cgroup_evidence\":" + quote(p.cgroup_evidence) + "}";

        reply(fd, body);
        return;
    }
    if (cmd == "reload") {
        std::string err;

        if (f.count("name") != 0) {
            if (mgr_.reload_unit(f.at("name"), err) != 0) {
                reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
            } else {
                reply_ok(fd, req);
            }
            return;
        }
        if (!mgr_.reload(err)) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "list") {
        std::string list = mgr_.list_json();

        reply(fd, "{\"req\":" + quote(req) + ",\"ok\":\"true\"," + list.substr(1));
        return;
    }
    if (cmd == "setenv") {
        if (f.count("name") == 0 || f.count("value") == 0) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "setenv needs name and value");
            return;
        }
        if (f.at("name").empty() || f.at("name").find('=') != std::string::npos) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "invalid environment name");
            return;
        }
        mgr_.set_env(f.at("name"), f.at("value"));
        reply_ok(fd, req);
        return;
    }
    if (cmd == "unsetenv") {
        if (f.count("name") == 0 || f.at("name").empty()) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "unsetenv needs name");
            return;
        }
        mgr_.unset_env(f.at("name"));
        reply_ok(fd, req);
        return;
    }
    if (cmd == "shutdown" || cmd == "reboot" || cmd == "poweroff" || cmd == "halt") {
        ShutdownAction action;

        if (!action_from(f, cmd, action)) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST",
                        "shutdown action must be reboot, halt, poweroff or shutdown");
            return;
        }
        mgr_.shutdown(action);
        reply_ok(fd, req);
        return;
    }

    if (cmd == "subscribe") {
        for (auto &c : conns_) {
            if (c.fd == fd) {
                c.subscriber = true;
                break;
            }
        }
        reply(fd, "{\"req\":" + quote(req) + ",\"ok\":\"true\",\"event\":\"subscribed\",\"seq\":0}");
        std::string snap = mgr_.snapshot_events();

        if (!snap.empty()) {
            publish(snap);   /* one line per unit, already newline-terminated */
        }
        return;
    }

    std::string name = f.count("name") != 0 ? f.at("name") : "";
    if (cmd == "is-enabled") {
        if (name.empty()) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "missing unit name");
            return;
        }
        int state = mgr_.enabled_state(name);

        reply_ok(fd, req, std::string("\"value\":\"") +
                             (state < 0 ? "masked" : (state > 0 ? "yes" : "no")) + "\"");
        return;
    }
    if (name.empty()) {
        reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "missing unit name");
        return;
    }
    int idx = mgr_.index_of(name);
    bool name_only_cmd = (cmd == "enable" || cmd == "disable" || cmd == "mask" ||
                          cmd == "unmask" || cmd == "unload");

    if (idx < 0 && !name_only_cmd) {
        reply_error(fd, req, "FARO.E.IPC.NOT_FOUND", "unit not found: " + name);
        return;
    }

    if (cmd == "status") {
        reply(fd, "{\"req\":" + quote(req) + ",\"ok\":\"true\"," + mgr_.status_json(idx).substr(1));
        return;
    }
    if (cmd == "is-started") {
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];

        reply_ok(fd, req, std::string("\"value\":\"") +
                             (faro_service_is_active(&u.svc) ? "true" : "false") + "\"");
        return;
    }
    if (cmd == "is-failed") {
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];

        reply_ok(fd, req, std::string("\"value\":\"") +
                             (u.svc.failed != 0 ? "true" : "false") + "\"");
        return;
    }
    if (cmd == "catlog") {
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];
        int lines = 0;

        if (f.count("lines") != 0) {
            char *end = nullptr;
            long n = std::strtol(f.at("lines").c_str(), &end, 10);

            if (end == f.at("lines").c_str() || *end != '\0' || n < 1 || n > 1000) {
                reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST",
                            "lines expects 1..1000");
                return;
            }
            lines = static_cast<int>(n);
        }
        if (lines > 0) {
            reply_ok(fd, req, "\"log\":" + quote(u.log_path) +
                               ",\"lines\":" + std::to_string(lines) +
                               ",\"text\":" + quote(detail::read_log_tail(u.log_path, lines)));
        } else {
            reply_ok(fd, req, "\"log\":" + quote(u.log_path));
        }
        return;
    }

    std::string err;

    if (cmd == "start" || cmd == "wake") {
        if (mgr_.start(name, err) != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "release") {
        if (mgr_.release_unit(name, err) != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "stop") {
        if (mgr_.stop(name, err) != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "restart") {
        if (mgr_.restart_service(name, err) != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "add-dep" || cmd == "rm-dep") {
        std::string kind = f.count("kind") != 0 ? f.at("kind") : "requires";
        std::string dep = f.count("dep") != 0 ? f.at("dep") : "";
        int rc;

        if (dep.empty()) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "missing dep");
            return;
        }
        dep = strip_unit_suffix(dep);
        rc = (cmd == "add-dep") ? mgr_.add_dep(idx, kind, dep, err)
                                : mgr_.rm_dep(idx, kind, dep, err);
        if (rc != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "signal") {
        int sig = signal_from_text(f.count("signal") != 0 ? f.at("signal") : "TERM");

        if (sig <= 0) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "invalid signal");
        } else if (mgr_.signal_unit(name, sig, err) != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "trigger" || cmd == "untrigger") {
        if (mgr_.trigger_unit(name, cmd == "trigger", err) != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "pin" || cmd == "unpin") {
        mgr_.set_pinned(idx, cmd == "pin");
        reply_ok(fd, req);
        return;
    }
    if (cmd == "setenv") {
        if (f.count("name") == 0 || f.count("value") == 0) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "setenv needs name and value");
            return;
        }
        mgr_.set_env(f.at("name"), f.at("value"));
        reply_ok(fd, req);
        return;
    }
    if (cmd == "shutdown" || cmd == "reboot" || cmd == "poweroff" || cmd == "halt") {
        ShutdownAction action;

        if (!action_from(f, cmd, action)) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST",
                        "shutdown action must be reboot, halt, poweroff or shutdown");
            return;
        }
        mgr_.shutdown(action);
        reply_ok(fd, req);
        return;
    }
    if (cmd == "enable" || cmd == "disable" || cmd == "mask" || cmd == "unmask" ||
        cmd == "unload") {
        int rc;

        if (cmd == "enable") {
            rc = mgr_.enable_unit(name, err);
        } else if (cmd == "disable") {
            rc = mgr_.disable_unit(name, err);
        } else if (cmd == "mask") {
            rc = mgr_.mask_unit(name, err);
        } else if (cmd == "unmask") {
            rc = mgr_.unmask_unit(name, err);
        } else {
            rc = mgr_.unload_unit(name, err);
        }
        if (rc != 0) {
            reply_error(fd, req, "FARO.E.IPC.OPERATION", err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    reply_error(fd, req, "FARO.E.IPC.UNKNOWN_COMMAND", "unknown command: " + cmd);
}

}  // namespace faro
