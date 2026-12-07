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
namespace {

/* Remove the control socket only if the path still names a socket.  A
 * plain unlink() after lstat() can delete a regular file swapped in during
 * the window. */
void unlink_control_socket(const std::string &path)
{
    struct stat st {};

    if (lstat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
        (void)unlink(path.c_str());
    }
}

}  // namespace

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
    struct stat old {};
    int probe = lstat(path_.c_str(), &old);

    if (probe == 0) {
        if (!S_ISSOCK(old.st_mode)) {
            err = "refusing to replace non-socket control path: " + path_;
            return false;
        }
        unlink_control_socket(path_);
    } else if (errno != ENOENT) {
        err = "cannot inspect control socket path " + path_ + ": " +
              std::string(std::strerror(errno));
        return false;
    }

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
    /* Apply the mode to the bound inode itself; chmod() by path would follow
     * a symlink planted between bind() and this call. */
    if (fchmod(fd, 0660) != 0) {
        err = "fchmod(" + path_ + "): " + std::string(std::strerror(errno));
        (void)close(fd);
        unlink_control_socket(path_);
        return false;
    }
    if (::listen(fd, 64) != 0) {
        err = "listen(): " + std::string(std::strerror(errno));
        (void)close(fd);
        unlink_control_socket(path_);
        return false;
    }
    listen_fd_ = fd;
    if (faro_loop_add_fd(loop_, fd, FARO_EV_READ, on_accept, this) < 0) {
        err = "cannot register control socket with event loop";
        (void)close(fd);
        unlink_control_socket(path_);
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
        /* Bound accepted connections: a local peer that floods connect()
         * must not exhaust the manager's descriptor table. */
        if (conns_.size() >= 256) {
            (void)close(cfd);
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
    if (!alive) {
        /* flush_conn() may have closed the socket but cannot erase its
         * connection while the caller is iterating.  Reap it here so a
         * failed write does not leave a dead Conn forever. */
        drop_fd(fd);
        return;
    }
    if ((events & (FARO_EV_READ | FARO_EV_HUP | FARO_EV_ERROR)) != 0) {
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
            break;
        }
    }
    /* Connections closed by reply()/flush_conn() keep their slot with
     * fd == -1 until a later publish or read path reaps them.  Do that here
     * so a client that disconnects during a reply cannot leak the slot. */
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (it->fd < 0) {
            it = conns_.erase(it);
        } else {
            ++it;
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
    publish_binary_event(line);
    std::vector<int> dead;

    for (auto &c : conns_) {
        if (!c.subscriber || c.fd < 0 || c.mode == Mode::Binary) {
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

void Control::publish_env(const std::string &line)
{
    publish_binary_env(line);
    std::vector<int> dead;

    for (auto &c : conns_) {
        if (!c.env_subscriber || c.fd < 0 || c.mode == Mode::Binary) {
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
    size_t budget = 64 * 1024;

    for (;;) {
        if (budget == 0) {
            /* Level-triggered: remaining bytes will notify again.  Yield so a
             * pipelining client cannot monopolise the manager loop. */
            return;
        }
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
        size_t used = static_cast<size_t>(n);
        budget = used >= budget ? 0 : budget - used;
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
            if (c->mode == Mode::Undecided && !c->buf.empty()) {
                unsigned char first = static_cast<unsigned char>(c->buf[0]);

                /* dinit control packets start with a command byte below 31;
                 * Faro's line protocol starts with the JSON object brace. */
                c->mode = first <= 30 ? Mode::Binary : Mode::Json;
            }
            if (c->mode == Mode::Binary) {
                for (;;) {
                    size_t need = 0;
                    BinaryRead state = binary_packet_length(c->buf, need);

                    if (state == BinaryRead::NeedMore) {
                        break;
                    }
                    if (state == BinaryRead::Bad) {
                        reply_raw(fd, std::string(1, static_cast<char>(52)));
                        goto drop;
                    }
                    std::string packet = c->buf.substr(0, need);
                    c->buf.erase(0, need);
                    handle_binary_packet(fd, packet);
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
                continue;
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

}  // namespace faro
