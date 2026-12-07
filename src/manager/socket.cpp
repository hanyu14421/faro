// Faro — socket units: bind/listen, pass fds, per-connection mode.
// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <cstdlib>
#include <linux/netlink.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <cstring>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "faro/spawn.h"
#include "manager/manager.hpp"
#include "manager/socket_tag.hpp"

namespace faro {
namespace detail {
void socket_cb(int fd, unsigned revents, void *user)
{
    (void)revents;
    SocketTag *t = static_cast<SocketTag *>(user);
    int idx = t->mgr->index_of_id(t->unit_id);
    if (idx >= 0) {
        t->mgr->socket_event(idx, fd);
    }
}
}  // namespace detail
namespace {
/* Error unwinding must not let a path swap delete an unrelated regular file. */
void unlink_special_node(const std::string &p)
{
    struct stat st {};
    if (lstat(p.c_str(), &st) == 0 && (S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode)))
        (void)unlink(p.c_str());
}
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
    if (spec.pass_credentials) {
        int one = 1;

        if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof(one)) != 0) {
            err = "SO_PASSCRED " + l.address + ": " + std::string(std::strerror(errno));
            (void)close(fd);
            return -1;
        }
    }
    struct stat old {};

    if (lstat(l.address.c_str(), &old) == 0 && !S_ISSOCK(old.st_mode)) {
        err = "refusing to replace non-socket path: " + l.address;
        (void)close(fd);
        return -1;
    }
    unlink_special_node(l.address);
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0) {
        err = "bind " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        return -1;
    }
    struct stat st {};

    if (lstat(l.address.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) {
        err = "bind " + l.address + ": path is not a socket after bind";
        (void)close(fd);
        unlink_special_node(l.address);
        return -1;
    }
    if ((type == SOCK_STREAM || type == SOCK_SEQPACKET) && listen(fd, spec.backlog) != 0) {
        err = "listen " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        unlink_special_node(l.address);
        return -1;
    }
    /* Apply mode and ownership to the bound inode through the descriptor.
     * chmod()/chown() by path would follow a symlink planted between bind()
     * and this call and change an unrelated file's permissions. */
    if (fchmod(fd, static_cast<mode_t>(spec.mode)) != 0) {
        err = "fchmod " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        unlink_special_node(l.address);
        return -1;
    }
    if ((spec.uid >= 0 || spec.gid >= 0) &&
        fchown(fd, spec.uid, spec.gid) != 0) {
        err = "fchown " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        unlink_special_node(l.address);
        return -1;
    }
    path = l.address;
    return fd;
}
// "host:port", ":port" or plain "port" -> IPv4/IPv6 listener.
int bind_inet(const SocketListen &l, const SocketSpec &spec, int type, std::string &err)
{
    std::string addr = l.address;
    std::string host;
    std::string port;

    if (!addr.empty() && addr.front() == '[') {
        size_t close = addr.find(']');

        if (close == std::string::npos ||
            (close + 1 < addr.size() && addr[close + 1] != ':')) {
            err = "IPv6 address must use [addr]:port: " + l.address;
            return -1;
        }
        host = addr.substr(1, close - 1);
        if (host.empty()) {
            err = "empty IPv6 address: " + l.address;
            return -1;
        }
        port = close + 1 < addr.size() ? addr.substr(close + 2) : "0";
    } else {
        size_t colon = addr.find_last_of(':');

        if (colon == std::string::npos) {
            port = addr;
        } else {
            host = addr.substr(0, colon);
            port = addr.substr(colon + 1);
            if (host.find(':') != std::string::npos) {
                err = "IPv6 address must use [addr]:port: " + l.address;
                return -1;
            }
        }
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
        if (spec.reuse_port &&
            setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0) {
            (void)close(fd);
            fd = -1;
            continue;
        }
        if (spec.free_bind &&
            setsockopt(fd, IPPROTO_IP, IP_FREEBIND, &one, sizeof(one)) != 0) {
            (void)close(fd);
            fd = -1;
            continue;
        }
        if (ai->ai_family == AF_INET6 && spec.v6_only != V6Only::Default) {
            int only = (spec.v6_only == V6Only::Ipv6Only) ? 1 : 0;

            if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) != 0) {
                (void)close(fd);
                fd = -1;
                continue;
            }
        }
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            (void)close(fd);
            fd = -1;
            continue;
        }
        if ((type == SOCK_STREAM || type == SOCK_SEQPACKET) && listen(fd, spec.backlog) != 0) {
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
int bind_fifo(const SocketListen &l, const SocketSpec &spec, long mode,
              bool &created, std::string &err)
{
    created = false;

    if (mkfifo(l.address.c_str(), static_cast<mode_t>(mode)) == 0) {
        created = true;
    } else if (errno != EEXIST) {
        err = "mkfifo " + l.address + ": " + std::string(std::strerror(errno));
        return -1;
    } else {
        struct stat st {};

        if (lstat(l.address.c_str(), &st) != 0 || !S_ISFIFO(st.st_mode)) {
            err = "existing path is not a FIFO: " + l.address;
            return -1;
        }
    }
    /* O_NOFOLLOW closes the symlink-swap race between the lstat() above and
     * open(); the fstat() check rejects a regular file swapped in afterwards. */
    int fd = open(l.address.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);

    if (fd < 0) {
        err = "open fifo " + l.address + ": " + std::string(std::strerror(errno));
        if (created) {
            unlink_special_node(l.address);
        }
        return -1;
    }
    struct stat st {};

    if (fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode)) {
        err = "path is not a FIFO after open: " + l.address;
        (void)close(fd);
        if (created) {
            unlink_special_node(l.address);
        }
        return -1;
    }
    if (created && fchmod(fd, static_cast<mode_t>(mode)) != 0) {
        err = "fchmod " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        unlink_special_node(l.address);
        return -1;
    }
    if ((spec.uid >= 0 || spec.gid >= 0) &&
        fchown(fd, spec.uid, spec.gid) != 0) {
        err = "fchown " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        if (created) {
            unlink_special_node(l.address);
        }
        return -1;
    }
    return fd;
}
// "route 0x10", "audit 0x1", or a bare protocol number.
int netlink_protocol(const std::string &name)
{
    static const struct {
        const char *name;
        int value;
    } table[] = {
        {"route", 0},      {"usersock", 2},  {"firewire", 3}, {"sock_diag", 4},
        {"nfqueue", 5},    {"netfilter", 6}, {"audit", 7},    {"fib_lookup", 8},
        {"connector", 9},  {"netns", 10},    {"kobject_uevent", 21},
    };
    if (name.empty()) {
        return -1;
    }
    if (name[0] >= '0' && name[0] <= '9') {
        char *end = nullptr;
        errno = 0;
        long v = std::strtol(name.c_str(), &end, 10);

        return errno != 0 || end == name.c_str() || *end != '\0' || v > 0xffff ? -1
                                                                              : static_cast<int>(v);
    }
    for (const auto &e : table) {
        if (name == e.name) {
            return e.value;
        }
    }
    return -1;
}
int bind_netlink(const SocketListen &l, const SocketSpec &spec, std::string &err)
{
    std::string proto = l.address;
    unsigned long groups = 0;
    size_t space = l.address.find(' ');

    if (space != std::string::npos) {
        proto = l.address.substr(0, space);
        std::string g = l.address.substr(space + 1);
        char *end = nullptr;
        int base = (g.size() > 2 && g[0] == '0' && (g[1] == 'x' || g[1] == 'X')) ? 16 : 10;
        const char *start = (base == 16) ? g.c_str() + 2 : g.c_str();

        errno = 0;
        if (g.empty() || g[0] == '-') {
            err = "bad netlink group mask: " + l.address;
            return -1;
        }
        groups = std::strtoul(start, &end, base);
        if (errno != 0 || end == start || *end != '\0' || groups > 0xffffffffUL) {
            err = "bad netlink group mask: " + l.address;
            return -1;
        }
    }
    int family = netlink_protocol(proto);

    if (family < 0) {
        err = "bad netlink protocol: " + l.address;
        return -1;
    }
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, family);

    if (fd < 0) {
        err = "netlink socket(" + proto + "): " + std::string(std::strerror(errno));
        return -1;
    }
    struct sockaddr_nl sa {};

    sa.nl_family = AF_NETLINK;
    sa.nl_pid = 0;  // kernel assigns a unique port id
    sa.nl_groups = static_cast<unsigned int>(groups);
    if (bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0) {
        err = "netlink bind " + l.address + ": " + std::string(std::strerror(errno));
        (void)close(fd);
        return -1;
    }
    if (spec.pass_credentials) {
        int one = 1;

        (void)setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof(one));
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
        /* Only remove the special node we created; a regular file that has
         * replaced the path in the meantime must survive. */
        unlink_special_node(p);
    }
    u.socket_paths.clear();
    for (const std::string &p : u.socket_links) {
        struct stat st {};

        if (lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
            (void)unlink(p.c_str());
        }
    }
    u.socket_links.clear();
}

}  // namespace

void Manager::socket_watch(int idx)
{
    Unit &u = units_[idx];

    if (u.socket_watching) {
        return;
    }
    u.socket_watching = true;
    for (int fd : u.socket_fds) {
        SocketTag *tag = new SocketTag{this, u.id, fd};

        if (faro_loop_add_fd(loop_, fd, FARO_EV_READ, detail::socket_cb, tag) < 0) {
            delete tag;
        } else {
            u.socket_tags.push_back(tag);
        }
    }
    /* Partial registration is possible when the fd table fills midway.  Keep
     * socket_watching false so the manager tick retries the missing fds; an
     * already-watched fd simply reports EEXIST on the second attempt. */
    if (u.socket_tags.size() != u.socket_fds.size()) {
        u.socket_watching = false;
    }
}
void Manager::socket_unwatch(int idx)
{
    Unit &u = units_[idx];

    for (int fd : u.socket_fds) {
        (void)faro_loop_del_fd(loop_, fd);
    }
    for (SocketTag *tag : u.socket_tags) {
        delete tag;
    }
    u.socket_tags.clear();
    u.socket_watching = false;
}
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
    if (!spec.accept && spec.listen.size() > FARO_MAX_LISTEN_FDS) {
        u.svc.state = FARO_STOPPED;
        u.svc.target = FARO_STOPPED;
        u.svc.failed = 1;
        release_dependencies(idx);
        note("ERR", "socket " + u.key + " has too many listeners (max " +
                        std::to_string(FARO_MAX_LISTEN_FDS) + ")");
        return -1;
    }
    for (const SocketListen &l : spec.listen) {
        std::string path;
        std::string err;
        bool owned_path = false;
        int fd = -1;

        if (l.kind == ListenKind::Fifo) {
            fd = bind_fifo(l, spec, spec.mode, owned_path, err);
            if (fd >= 0) {
                path = l.address;
            }
        } else if (l.kind == ListenKind::Netlink) {
            fd = bind_netlink(l, spec, err);
        } else if (!l.address.empty() && l.address[0] == '/') {
            int type = SOCK_STREAM;

            if (l.kind == ListenKind::Datagram) {
                type = SOCK_DGRAM;
            } else if (l.kind == ListenKind::SeqPacket) {
                type = SOCK_SEQPACKET;
            }
            fd = bind_unix(l, spec, type, path, err);
            owned_path = fd >= 0;
        } else {
            fd = bind_inet(l, spec, l.kind == ListenKind::Datagram ? SOCK_DGRAM : SOCK_STREAM,
                           err);
        }
        if (fd < 0) {
            close_all(u);
            u.svc.state = FARO_STOPPED;
            u.svc.target = FARO_STOPPED;
            u.svc.failed = 1;
            release_dependencies(idx);
            note("ERR", "socket " + u.key + " failed to bind: " + err);
            return -1;
        }
        /* Register the descriptor and its path before any operation that
         * can fail, so close_all() releases both.  Doing it afterwards leaked
         * the socket node when fcntl() below failed. */
        u.socket_fds.push_back(fd);
        if (owned_path && !path.empty()) {
            u.socket_paths.push_back(path);
        }
        if (spec.accept) {
            /* socket_event() calls accept4() directly.  A blocking listener
             * can park the whole manager if the connection is reset between
             * the readiness event and accept(). */
            int flags = fcntl(fd, F_GETFL);

            if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
                close_all(u);
                u.svc.state = FARO_STOPPED;
                u.svc.target = FARO_STOPPED;
                u.svc.failed = 1;
                release_dependencies(idx);
                note("ERR", "socket " + u.key + ": cannot make listener non-blocking");
                return -1;
            }
        }
        if (!path.empty()) {
            bool symlink_failed = false;

            for (const std::string &alias : spec.symlinks) {
                struct stat st {};

                if (lstat(alias.c_str(), &st) == 0 && !S_ISLNK(st.st_mode)) {
                    err = "refusing to replace non-symlink " + alias;
                    symlink_failed = true;
                    break;
                }
                if (lstat(alias.c_str(), &st) == 0) {
                    (void)unlink(alias.c_str());
                }
                if (symlink(l.address.c_str(), alias.c_str()) != 0) {
                    err = "symlink " + alias + " -> " + l.address + ": " +
                          std::string(std::strerror(errno));
                    symlink_failed = true;
                    break;
                }
                u.socket_links.push_back(alias);
            }
            if (symlink_failed) {
                close_all(u);
                u.svc.state = FARO_STOPPED;
                u.svc.target = FARO_STOPPED;
                u.svc.failed = 1;
                release_dependencies(idx);
                note("ERR", "socket " + u.key + " failed to bind: " + err);
                return -1;
            }
        }
    }
    u.svc.state = FARO_STARTED;
    u.svc.target = FARO_STARTED;
    u.svc.generation++;
    u.svc.failed = 0;
    socket_watch(idx);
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
    for (int fd : u.socket_pending) {
        (void)close(fd);
    }
    u.socket_pending.clear();
    for (const std::string &p : u.socket_links) {
        struct stat st {};

        if (lstat(p.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
            (void)unlink(p.c_str());
        }
    }
    u.socket_links.clear();
    close_all(u);
    u.socket_watching = false;
    u.socket_spawn_pending = false;
    u.svc.state = FARO_STOPPED;
    u.svc.target = FARO_STOPPED;
    release_dependencies(idx);
}
void Manager::socket_event(int idx, int listen_fd)
{
    Unit &u = units_[idx];

    if (u.file.kind != UnitKind::Socket || u.svc.state != FARO_STARTED ||
        u.socket_fds.empty()) {
        return;
    }
    int service_idx = index_of(u.file.socket.service);

    if (service_idx < 0) {
        note("ERR", "socket " + u.key + ": service not loaded: " + u.file.socket.service);
        return;
    }
    Unit &svc = units_[static_cast<size_t>(service_idx)];

    if (u.file.socket.accept) {
        constexpr size_t kQueueCap = 64;
        constexpr size_t kQueueLow = 32;

        if (!u.socket_watching && u.socket_pending.size() < kQueueLow) {
            socket_watch(idx);
        }
        if (u.socket_watching && u.socket_pending.size() < kQueueCap) {
            // One accept per readiness event: the listeners stay blocking so
            // Accept=no services can call accept() themselves, and epoll will
            // report the fd again while connections are queued.  Accept from
            // the listener that actually became ready so multiple Listen*
            // entries all make progress.
            bool known = std::find(u.socket_fds.begin(), u.socket_fds.end(), listen_fd) !=
                         u.socket_fds.end();
            int cfd = accept4(known ? listen_fd : u.socket_fds[0], nullptr, nullptr,
                              SOCK_CLOEXEC);

            if (cfd < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    note("ERR", "socket " + u.key + ": accept failed: " +
                                    std::string(std::strerror(errno)));
                }
            } else {
                u.socket_pending.push_back(cfd);
            }
            if (u.socket_pending.size() >= kQueueCap) {
                socket_unwatch(idx);
                note("WARN", "socket " + u.key + ": connection queue full (" +
                                 std::to_string(kQueueCap) + "); pausing accepts");
            }
        }
        if (svc.svc.state == FARO_STOPPED && u.socket_conn_fd < 0 &&
            !u.socket_spawn_pending && !u.socket_pending.empty()) {
            u.socket_conn_fd = u.socket_pending.front();
            u.socket_pending.erase(u.socket_pending.begin());
            u.socket_spawn_pending = true;
            svc.svc.target = FARO_STARTED;
            svc.svc.failed = 0;
        }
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
        /* Retry partial/failed listener registration before the per-accept
         * state machine below; a running service must not hide a dead
         * listener. */
        if (!u.socket_watching && u.socket_pending.size() < 32) {
            socket_watch(static_cast<int>(i));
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
            // The service owns the connected fd now; the parent copy is only
            // closed after it exits.
            u.socket_spawn_pending = false;
            continue;
        }
        // An fd assigned to a service that is about to start must survive the
        // advance pass; closing it here would hand over a closed descriptor.
        if (u.socket_conn_fd >= 0 && !u.socket_spawn_pending) {
            (void)close(u.socket_conn_fd);
            u.socket_conn_fd = -1;
        }
        if (u.socket_spawn_pending && svc.svc.target != FARO_STARTED) {
            if (u.socket_conn_fd >= 0) {
                (void)close(u.socket_conn_fd);
                u.socket_conn_fd = -1;
            }
            u.socket_spawn_pending = false;
        }
        if (!u.socket_pending.empty()) {
            u.socket_conn_fd = u.socket_pending.front();
            u.socket_pending.erase(u.socket_pending.begin());
            u.socket_spawn_pending = true;
            svc.svc.target = FARO_STARTED;
            svc.svc.failed = 0;
        }
    }
}

}  // namespace faro
