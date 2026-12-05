// Faro — socket units: bind/listen, pass fds, per-connection mode.
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <cstdlib>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <cstring>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "manager/manager.hpp"
#include "manager/socket_tag.hpp"

namespace faro {

namespace detail {

void socket_cb(int fd, unsigned revents, void *user)
{
    (void)fd;
    (void)revents;
    SocketTag *t = static_cast<SocketTag *>(user);

    t->mgr->socket_event(t->idx);
}

}  // namespace detail

namespace {

int bind_unix(const SocketListen &l, const SocketSpec &spec, int type, std::string &path,
              std::string &err)
{
    struct sockaddr_un sa;

    if (l.address.size() >= sizeof(sa.sun_path)) {
        err = "socket path too long: " + l.address;
        return -1;
    }
    std::memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    std::strncpy(sa.sun_path, l.address.c_str(), sizeof(sa.sun_path) - 1);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);

    if (fd < 0) {
        err = "socket(): " + std::string(std::strerror(errno));
        return -1;
    }
    (void)unlink(l.address.c_str());
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0) {
        err = "bind " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        return -1;
    }
    if (type == SOCK_STREAM && listen(fd, spec.backlog) != 0) {
        err = "listen " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        (void)unlink(l.address.c_str());
        return -1;
    }
    long mode = std::strtol(spec.socket_mode.c_str(), nullptr, 8);

    (void)chmod(l.address.c_str(), static_cast<mode_t>(mode));
    path = l.address;
    return fd;
}

// "host:port", ":port" or plain "port" -> IPv4/IPv6 listener.
int bind_inet(const SocketListen &l, int type, int backlog, std::string &err)
{
    std::string addr = l.address;
    std::string host;
    std::string port;
    size_t colon = addr.find_last_of(':');

    if (colon == std::string::npos) {
        port = addr;
    } else {
        host = addr.substr(0, colon);
        port = addr.substr(colon + 1);
    }
    if (host.size() > 1 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    if (host.empty()) {
        host = "0.0.0.0";
    }
    struct addrinfo hints;
    struct addrinfo *res = nullptr;

    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = type;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);

    if (rc != 0) {
        err = "resolve " + l.address + ": " + gai_strerror(rc);
        return -1;
    }
    int fd = -1;

    for (struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        int one = 1;

        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            (void)close(fd);
            fd = -1;
            continue;
        }
        if (type == SOCK_STREAM && listen(fd, backlog) != 0) {
            (void)close(fd);
            fd = -1;
            continue;
        }
        break;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        err = "bind " + l.address + ": " + std::string(std::strerror(errno));
    }
    return fd;
}

int bind_fifo(const SocketListen &l, long mode, std::string &err)
{
    if (mkfifo(l.address.c_str(), static_cast<mode_t>(mode)) != 0 && errno != EEXIST) {
        err = "mkfifo " + l.address + ": " + std::string(std::strerror(errno));
        return -1;
    }
    int fd = open(l.address.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0) {
        err = "open fifo " + l.address + ": " + std::string(std::strerror(errno));
    }
    return fd;
}

void close_all(Unit &u)
{
    for (int fd : u.socket_fds) {
        (void)close(fd);
    }
    u.socket_fds.clear();
    for (const std::string &p : u.socket_paths) {
        (void)unlink(p.c_str());
    }
    u.socket_paths.clear();
}

}  // namespace

int Manager::socket_owner_of(int service_idx) const
{
    for (size_t i = 0; i < units_.size(); i++) {
        const Unit &u = units_[i];

        if (u.file.kind != UnitKind::Socket || u.svc.state != FARO_STARTED) {
            continue;
        }
        if (index_of(u.file.socket.service) == service_idx) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int Manager::start_socket(int idx)
{
    Unit &u = units_[idx];
    const SocketSpec &spec = u.file.socket;

    if (u.svc.state == FARO_STARTED) {
        return 0;
    }
    long mode = std::strtol(spec.socket_mode.c_str(), nullptr, 8);

    for (const SocketListen &l : spec.listen) {
        std::string path;
        std::string err;
        int fd = -1;

        if (l.kind == ListenKind::Fifo) {
            fd = bind_fifo(l, mode, err);
            if (fd >= 0) {
                path = l.address;
            }
        } else if (!l.address.empty() && l.address[0] == '/') {
            fd = bind_unix(l, spec, l.kind == ListenKind::Datagram ? SOCK_DGRAM : SOCK_STREAM,
                           path, err);
        } else {
            fd = bind_inet(l, l.kind == ListenKind::Datagram ? SOCK_DGRAM : SOCK_STREAM,
                           spec.backlog, err);
        }
        if (fd < 0) {
            close_all(u);
            u.svc.state = FARO_STOPPED;
            u.svc.target = FARO_STOPPED;
            u.svc.failed = 1;
            note("ERR", "socket " + u.key + " failed to bind: " + err);
            return -1;
        }
        u.socket_fds.push_back(fd);
        if (!path.empty()) {
            u.socket_paths.push_back(path);
        }
    }
    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    u.socket_watching = true;
    for (int fd : u.socket_fds) {
        SocketTag *tag = new SocketTag{this, idx};

        if (faro_loop_add_fd(loop_, fd, FARO_EV_READ, detail::socket_cb, tag) < 0) {
            delete tag;
        } else {
            u.socket_tags.push_back(tag);
        }
    }
    return 0;
}

void Manager::stop_socket(int idx)
{
    Unit &u = units_[idx];

    for (int fd : u.socket_fds) {
        (void)faro_loop_del_fd(loop_, fd);
    }
    for (SocketTag *tag : u.socket_tags) {
        delete tag;
    }
    u.socket_tags.clear();
    if (u.socket_conn_fd >= 0) {
        (void)close(u.socket_conn_fd);
        u.socket_conn_fd = -1;
    }
    close_all(u);
    u.socket_watching = false;
    u.socket_spawn_pending = false;
    u.svc.state = FARO_STOPPED;
    u.svc.target = FARO_STOPPED;
}

void Manager::socket_event(int idx)
{
    Unit &u = units_[idx];

    if (u.file.kind != UnitKind::Socket || u.svc.state != FARO_STARTED) {
        return;
    }
    int service_idx = index_of(u.file.socket.service);

    if (service_idx < 0) {
        note("ERR", "socket " + u.key + ": service not loaded: " + u.file.socket.service);
        return;
    }
    Unit &svc = units_[static_cast<size_t>(service_idx)];

    if (u.file.socket.accept) {
        if (svc.svc.state != FARO_STOPPED || u.socket_fds.empty()) {
            return;
        }
        int cfd = accept4(u.socket_fds[0], nullptr, nullptr, SOCK_CLOEXEC);

        if (cfd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                note("ERR", "socket " + u.key + ": accept failed: " +
                                std::string(std::strerror(errno)));
            }
            return;
        }
        u.socket_conn_fd = cfd;
        u.socket_spawn_pending = true;
        for (int fd : u.socket_fds) {
            (void)faro_loop_del_fd(loop_, fd);
        }
        for (SocketTag *tag : u.socket_tags) {
            delete tag;
        }
        u.socket_tags.clear();
        u.socket_watching = false;
        svc.svc.target = FARO_STARTED;
        svc.svc.failed = 0;
        return;
    }
    if (svc.svc.state == FARO_STOPPED) {
        svc.svc.target = FARO_STARTED;
        svc.svc.failed = 0;
        u.socket_spawn_pending = true;  // pass the listening fds
    }
}

// Called from Manager::advance on every tick: resume per-connection sockets
// when their service has exited, and keep Accept=no sockets armed.
void Manager::advance_sockets()
{
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        if (u.file.kind != UnitKind::Socket || u.svc.state != FARO_STARTED) {
            continue;
        }
        if (!u.file.socket.accept) {
            continue;
        }
        int service_idx = index_of(u.file.socket.service);

        if (service_idx < 0) {
            continue;
        }
        Unit &svc = units_[static_cast<size_t>(service_idx)];

        if (svc.svc.state != FARO_STOPPED) {
            continue;
        }
        if (u.socket_conn_fd >= 0) {
            (void)close(u.socket_conn_fd);
            u.socket_conn_fd = -1;
        }
        if (!u.socket_watching) {
            u.socket_watching = true;
            for (int fd : u.socket_fds) {
                SocketTag *tag = new SocketTag{this, static_cast<int>(i)};

                if (faro_loop_add_fd(loop_, fd, FARO_EV_READ, detail::socket_cb, tag) < 0) {
                    delete tag;
                } else {
                    u.socket_tags.push_back(tag);
                }
            }
        }
    }
}

}  // namespace faro
