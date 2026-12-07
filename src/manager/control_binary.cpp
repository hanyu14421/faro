// Faro — dinit control-protocol (binary packet) compatibility layer.
//
// Faro keeps its richer line-oriented JSON protocol for its own clients, but a
// PID 1 replacement has to speak the protocol real dinit tools already use.
// This file implements the server side of dinit's control protocol v6.  The
// packet layouts are taken from dinit's src/control.cc and control-cmds.h,
// including the status buffers and service-handle semantics.
//
// SPDX-License-Identifier: MIT
#include "manager/control.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

#include "faro/service.h"
#include "ipc/json.hpp"
#include "manager/control_util.hpp"
#include "manager/manager_internal.hpp"

namespace faro {
namespace {

constexpr uint8_t kAck = 50;
constexpr uint8_t kNak = 51;
constexpr uint8_t kBadReq = 52;
constexpr uint8_t kCpVersion = 58;
constexpr uint8_t kServiceRecord = 59;
constexpr uint8_t kNoService = 60;
constexpr uint8_t kAlreadySs = 61;
constexpr uint8_t kSvcInfo = 62;
constexpr uint8_t kListDone = 63;
constexpr uint8_t kLoaderMech = 64;
constexpr uint8_t kDependents = 65;
constexpr uint8_t kServiceName = 66;
constexpr uint8_t kPinnedStopped = 67;
constexpr uint8_t kPinnedStarted = 68;
constexpr uint8_t kShuttingDown = 69;
constexpr uint8_t kServiceStatus = 70;
constexpr uint8_t kServiceLog = 73;
constexpr uint8_t kSignalNoPid = 74;
constexpr uint8_t kSignalBadSig = 75;
constexpr uint8_t kSignalKillErr = 76;
constexpr uint8_t kSvcDscDir = 77;
constexpr uint8_t kAllEnv = 78;
constexpr uint8_t kPreAck = 79;
constexpr uint8_t kServiceEvent = 100;
constexpr uint8_t kServiceEvent5 = 101;
constexpr uint8_t kEnvEvent = 102;

/* dinit control protocol v6.  v7 only changed the enable/rem-dep replies. */
constexpr uint16_t kProtocolVersion = 6;
constexpr size_t kStatusSize = 6 + sizeof(pid_t);       // 10 on Linux
constexpr size_t kStatus5Size = 6 + 2 * sizeof(int);    // 14
constexpr size_t kStatus6Size = kStatus5Size + sizeof(struct timespec);

uint16_t read_le16(const std::string &s, size_t off)
{
    uint16_t v = 0;

    std::memcpy(&v, s.data() + off, sizeof(v));
    return v;
}

uint32_t read_le32(const std::string &s, size_t off)
{
    uint32_t v = 0;

    std::memcpy(&v, s.data() + off, sizeof(v));
    return v;
}

void put_le16(std::string &s, uint16_t v)
{
    s.append(reinterpret_cast<const char *>(&v), sizeof(v));
}

void put_le32(std::string &s, uint32_t v)
{
    s.append(reinterpret_cast<const char *>(&v), sizeof(v));
}

uint8_t state_of(const Unit &u)
{
    return static_cast<uint8_t>(u.svc.state);
}

uint8_t target_of(const Unit &u)
{
    return static_cast<uint8_t>(u.svc.target);
}

uint8_t reply_for_error(OperationError error)
{
    switch (error) {
    case OperationError::NotFound:
        return kNoService;
    case OperationError::Dependents:
        return kDependents;
    case OperationError::PinnedStopped:
        return kPinnedStopped;
    case OperationError::PinnedStarted:
        return kPinnedStarted;
    case OperationError::ShuttingDown:
        return kShuttingDown;
    case OperationError::SignalNoPid:
        return kSignalNoPid;
    case OperationError::SignalFailed:
        return kSignalKillErr;
    case OperationError::Generic:
    case OperationError::Count:
    default:
        return kNak;
    }
}

/* dinit's status buffer, shared by list/status/event packets. */
std::string status_buffer(const Unit &u, int variant)
{
    std::string b;

    if (variant <= 0) {
        b.resize(kStatusSize, '\0');
    } else if (variant == 5) {
        b.resize(kStatus5Size, '\0');
    } else {
        b.resize(kStatus6Size, '\0');
    }
    b[0] = static_cast<char>(state_of(u));
    b[1] = static_cast<char>(target_of(u));

    unsigned flags = 0;

    if (u.svc.target == FARO_STARTED) {
        flags |= 8;   // marked active
    }
    if (u.main_pid > 0 || u.svc.pid > 0) {
        flags |= 16;  // has pid
    }
    b[2] = static_cast<char>(flags);
    b[3] = static_cast<char>(u.svc.failed != 0 ? 3 : 0);  // FAILED or NORMAL

    pid_t pid = u.main_pid > 0 ? u.main_pid : u.svc.pid;

    if (pid > 0) {
        std::memcpy(b.data() + 6, &pid, sizeof(pid));
    } else if (variant <= 0) {
        int status = (WIFEXITED(u.svc.last_status) && WEXITSTATUS(u.svc.last_status) == 0)
                         ? 0
                         : -1;
        std::memcpy(b.data() + 6, &status, sizeof(status));
    } else {
        int si_code = 0;
        int status_value = 0;

        if (WIFEXITED(u.svc.last_status)) {
            si_code = 1;  // CLD_EXITED
            status_value = WEXITSTATUS(u.svc.last_status);
        } else if (WIFSIGNALED(u.svc.last_status)) {
            si_code = 2;  // CLD_KILLED
            status_value = WTERMSIG(u.svc.last_status);
        }
        std::memcpy(b.data() + 6, &si_code, sizeof(si_code));
        std::memcpy(b.data() + 6 + sizeof(si_code), &status_value, sizeof(status_value));
    }

    if (variant >= 6) {
        struct stat st {};
        struct timespec ts {};

        if (!u.file.path.empty() && stat(u.file.path.c_str(), &st) == 0) {
            ts.tv_sec = st.st_mtim.tv_sec;
            ts.tv_nsec = st.st_mtim.tv_nsec;
        }
        std::memcpy(b.data() + kStatus5Size, &ts, sizeof(ts));
    }
    return b;
}

std::string status_reply(const Unit &u, int variant)
{
    std::string out;

    out.push_back(static_cast<char>(kServiceStatus));
    out.push_back(0);
    out += status_buffer(u, variant);
    return out;
}

int state_code(const std::string &s)
{
    if (s == "STARTING") {
        return 1;
    }
    if (s == "STARTED") {
        return 2;
    }
    if (s == "STOPPING") {
        return 3;
    }
    return 0;
}

/* Build a status buffer for an event, without taking the unit's *current* pid
 * or state.  Restart can advance synchronously past the stop event. */
std::string event_status_buffer(const Unit &u, int variant, int state, int target,
                                bool failed, pid_t pid)
{
    std::string b = status_buffer(u, variant);
    unsigned flags = static_cast<unsigned>(static_cast<unsigned char>(b[2]));
    int status_value = 0;
    int si_code = failed ? 2 : 1;

    flags &= ~16u;
    b[0] = static_cast<char>(state);
    b[1] = static_cast<char>(target);
    b[3] = static_cast<char>(failed ? 3 : 0);
    if (pid > 0) {
        flags |= 16u;
        std::memcpy(b.data() + 6, &pid, sizeof(pid));
        if (variant >= 5) {
            std::memset(b.data() + 6 + sizeof(pid), 0,
                        static_cast<size_t>(variant == 5 ? 4 : 8));
        }
    } else {
        if (variant == 5) {
            std::memcpy(b.data() + 6, &si_code, sizeof(si_code));
            std::memcpy(b.data() + 6 + sizeof(si_code), &status_value,
                        sizeof(status_value));
        } else if (variant == 0) {
            status_value = failed ? -1 : 0;
            std::memcpy(b.data() + 6, &status_value, sizeof(status_value));
        }
    }
    b[2] = static_cast<char>(flags);
    return b;
}

}  // namespace

Control::BinaryRead Control::binary_packet_length(const std::string &buf, size_t &length)
{
    if (buf.empty()) {
        return BinaryRead::NeedMore;
    }
    uint8_t cmd = static_cast<uint8_t>(buf[0]);

    length = 1;
    switch (cmd) {
    case 0:    // QUERYVERSION
    case 1:    // FINDSERVICE
    case 2:    // LOADSERVICE
        break;
    case 3:    // STARTSERVICE
    case 4:    // STOPSERVICE
    case 5:    // WAKESERVICE
    case 6:    // RELEASESERVICE
        length = 6;
        break;
    case 7:    // UNPINSERVICE
    case 9:    // UNLOADSERVICE
    case 16:   // RELOADSERVICE
    case 23:   // CLOSEHANDLE
        length = 5;
        break;
    case 8:    // LISTSERVICES
    case 13:   // QUERY_LOAD_MECH
    case 25:   // LISTSERVICES5
    case 27:   // LISTENENV
        length = 1;
        break;
    case 10:   // SHUTDOWN
    case 24:   // GETALLENV
        length = 2;
        break;
    case 11:   // ADD_DEP
    case 12:   // REM_DEP
    case 14:   // ENABLESERVICE
    case 29:   // ENABLE_SERVICE_V7
    case 30:   // REM_DEP_V7
        length = 10;
        break;
    case 15:   // QUERYSERVICENAME
    case 19:   // SETTRIGGER
    case 20:   // CATLOG
    case 22:   // QUERYSERVICEDSCDIR
        length = 6;
        break;
    case 18:   // SERVICESTATUS
    case 26:   // SERVICESTATUS5
    case 28:   // SERVICESTATUS6
        length = 5;
        break;
    case 21:   // SIGNAL
        length = 1 + sizeof(int) + sizeof(uint32_t);
        break;
    case 17:   // SETENV
        if (buf.size() < 3) {
            return BinaryRead::NeedMore;
        } else {
            uint16_t n = read_le16(buf, 1);

            if (n == 0 || n > 1021) {
                return BinaryRead::Bad;
            }
            length = 3 + static_cast<size_t>(n);
        }
        break;
    default:
        return BinaryRead::Bad;
    }

    if (cmd == 1 || cmd == 2) {
        if (buf.size() < 3) {
            return BinaryRead::NeedMore;
        }
        uint16_t n = read_le16(buf, 1);

        if (n == 0 || n > 1021) {
            return BinaryRead::Bad;
        }
        length = 3 + static_cast<size_t>(n);
    }
    if (buf.size() < length) {
        return BinaryRead::NeedMore;
    }
    return BinaryRead::Complete;
}

uint32_t Control::handle_for(Conn &c, int idx)
{
    uint64_t id = mgr_.units()[static_cast<size_t>(idx)].id;
    auto it = c.handles_by_id.find(id);

    if (it != c.handles_by_id.end()) {
        return it->second;
    }
    uint32_t h = 0;

    while (c.handles.find(h) != c.handles.end()) {
        h++;
    }
    c.handles[h] = id;
    c.handles_by_id[id] = h;
    c.subscriber = true;
    return h;
}

int Control::service_for_handle(Conn &c, uint32_t handle) const
{
    auto it = c.handles.find(handle);

    if (it == c.handles.end()) {
        return -1;
    }
    return mgr_.index_of_id(it->second);
}

void Control::handle_binary_packet(int fd, const std::string &packet)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    uint8_t cmd = static_cast<uint8_t>(packet[0]);
    bool read_only = cmd == 0 || cmd == 1 || cmd == 8 || cmd == 13 ||
                     cmd == 15 || cmd == 18 || cmd == 20 || cmd == 22 ||
                     cmd == 24 || cmd == 25 || cmd == 26 || cmd == 27 ||
                     cmd == 28;
    if (!read_only && !allowed_mutation(fd)) {
        reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        return;
    }

    switch (cmd) {
    case 0: {  // QUERYVERSION
        std::string out;

        out.push_back(static_cast<char>(kCpVersion));
        put_le16(out, 1);
        put_le16(out, kProtocolVersion);
        reply_raw(fd, out);
        return;
    }
    case 1:
    case 2: {  // FINDSERVICE / LOADSERVICE
        uint16_t n = read_le16(packet, 1);

        binary_find_load(fd, cmd, packet.substr(3, n));
        return;
    }
    case 3:
    case 4:
    case 5:
    case 6:
        binary_start_stop(fd, cmd, static_cast<uint8_t>(packet[1]), read_le32(packet, 2));
        return;
    case 7: {  // UNPINSERVICE
        uint32_t h = read_le32(packet, 1);
        int idx = service_for_handle(*conn, h);

        if (idx < 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
            drop_fd(fd);
            return;
        }
        mgr_.set_pinned(idx, false);
        reply_raw(fd, std::string(1, static_cast<char>(kAck)));
        return;
    }
    case 8:
    case 25: {  // LISTSERVICES / LISTSERVICES5
        int variant = cmd == 25 ? 5 : 0;

        for (const Unit &u : mgr_.units()) {
            std::string out;

            out.push_back(static_cast<char>(kSvcInfo));
            std::string name = u.key;

            if (name.size() > 256) {
                name.resize(256);
            }
            out.push_back(static_cast<char>(name.size()));
            out += status_buffer(u, variant);
            out += name;
            reply_raw(fd, out);
        }
        reply_raw(fd, std::string(1, static_cast<char>(kListDone)));
        return;
    }
    case 9: {  // UNLOADSERVICE
        uint32_t h = read_le32(packet, 1);
        int idx = service_for_handle(*conn, h);

        if (idx < 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
            drop_fd(fd);
            return;
        }
        std::string err;
        std::string key = mgr_.units()[static_cast<size_t>(idx)].key;
        std::uint64_t id = mgr_.units()[static_cast<size_t>(idx)].id;
        int rc = mgr_.unload_unit(key, err);

        if (rc == 0) {
            /* unload_unit may compact the unit vector; never index it again
             * after the call using the old position. */
            conn->handles.erase(h);
            conn->handles_by_id.erase(id);
            reply_raw(fd, std::string(1, static_cast<char>(kAck)));
        } else {
            reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        }
        return;
    }
    case 10: {  // SHUTDOWN
        uint8_t type = static_cast<uint8_t>(packet[1]);
        ShutdownAction action;

        /* dinit shutdown_type_t: 0 NONE, 1 REMAIN, 2 HALT, 3 POWEROFF,
         * 4 REBOOT, 5 SOFTREBOOT, 6 KEXEC.  Faro implements the three
         * machine-power actions and refuses the rest without tearing down
         * services. */
        if (type == 2) {
            action = ShutdownAction::Halt;
        } else if (type == 3) {
            action = ShutdownAction::PowerOff;
        } else if (type == 4) {
            action = ShutdownAction::Reboot;
        } else if (type == 0 || type == 1 || type == 5 || type == 6) {
            reply_raw(fd, std::string(1, static_cast<char>(kNak)));
            return;
        } else {
            reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
            drop_fd(fd);
            return;
        }
        mgr_.shutdown(action);
        reply_raw(fd, std::string(1, static_cast<char>(kAck)));
        return;
    }
    case 11:
    case 12:
    case 14:
    case 29:
    case 30:
        binary_add_rm_dep(fd, cmd, static_cast<uint8_t>(packet[1]),
                          read_le32(packet, 2), read_le32(packet, 6));
        return;
    case 13: {  // QUERY_LOAD_MECH
        std::string dir = mgr_.units_dir();
        std::string cwd;
        char buf[4096];

        if (getcwd(buf, sizeof(buf)) != nullptr) {
            cwd = buf;
        }
        uint32_t total = static_cast<uint32_t>(2 + 4 + 4 + 4 + cwd.size() +
                                               4 + dir.size());
        std::string out;

        out.push_back(static_cast<char>(kLoaderMech));
        out.push_back(1);  // SSET_TYPE_DIRLOAD
        put_le32(out, total);
        put_le32(out, 1);  // one directory
        put_le32(out, static_cast<uint32_t>(cwd.size()));
        out += cwd;
        put_le32(out, static_cast<uint32_t>(dir.size()));
        out += dir;
        reply_raw(fd, out);
        return;
    }
    case 15: {  // QUERYSERVICENAME
        binary_service_name(fd, read_le32(packet, 2));
        return;
    }
    case 16: {  // RELOADSERVICE
        uint32_t h = read_le32(packet, 1);
        int idx = service_for_handle(*conn, h);

        if (idx < 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
            drop_fd(fd);
            return;
        }
        std::string err;
        int rc = mgr_.reload_one_unit(mgr_.units()[static_cast<size_t>(idx)].key, err);

        reply_raw(fd, std::string(1, static_cast<char>(rc == 0 ? kAck : kNak)));
        return;
    }
    case 17: {  // SETENV
        uint16_t n = read_le16(packet, 1);

        binary_setenv(fd, packet.substr(3, n));
        return;
    }
    case 18:
    case 26:
    case 28:
        binary_service_status(fd, cmd, read_le32(packet, 1));
        return;
    case 19: {  // SETTRIGGER
        uint32_t h = read_le32(packet, 1);
        int idx = service_for_handle(*conn, h);
        uint8_t value = static_cast<uint8_t>(packet[5]);

        if (idx < 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kNak)));
            return;
        }
        std::string err;
        int rc = mgr_.trigger_unit(mgr_.units()[static_cast<size_t>(idx)].key,
                                   value != 0, err);

        reply_raw(fd, std::string(1, static_cast<char>(rc == 0 ? kAck : kNak)));
        return;
    }
    case 20:
        binary_catlog(fd, read_le32(packet, 2));
        return;
    case 21: {
        int signo = 0;

        std::memcpy(&signo, packet.data() + 1, sizeof(signo));
        binary_signal(fd, signo, read_le32(packet, 1 + sizeof(int)));
        return;
    }
    case 22: {  // QUERYSERVICEDSCDIR
        uint32_t h = read_le32(packet, 2);
        int idx = service_for_handle(*conn, h);

        if (idx < 0 || packet[1] != 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kNak)));
            return;
        }
        std::string dir = mgr_.units_dir();
        std::string out;

        out.push_back(static_cast<char>(kSvcDscDir));
        put_le32(out, static_cast<uint32_t>(dir.size()));
        out += dir;
        reply_raw(fd, out);
        return;
    }
    case 23: {  // CLOSEHANDLE
        uint32_t h = read_le32(packet, 1);
        auto it = conn->handles.find(h);

        if (it == conn->handles.end()) {
            reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
            drop_fd(fd);
            return;
        }
        conn->handles_by_id.erase(it->second);
        conn->handles.erase(it);
        if (conn->handles.empty()) {
            conn->subscriber = false;
        }
        reply_raw(fd, std::string(1, static_cast<char>(kAck)));
        return;
    }
    case 24: {  // GETALLENV
        if (packet[1] != 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
            drop_fd(fd);
            return;
        }
        std::string block;
        size_t n = mgr_.environment().size();
        std::string tmp;

        for (size_t i = 0; i < n; i++) {
            const auto &kv = mgr_.environment()[i];

            tmp = kv.first + "=" + kv.second;
            block.append(tmp);
            block.push_back('\0');
        }
        std::string out;

        out.push_back(static_cast<char>(kAllEnv));
        size_t len = block.size();

        out.append(reinterpret_cast<const char *>(&len), sizeof(len));
        out += block;
        reply_raw(fd, out);
        return;
    }
    case 27:  // LISTENENV
        conn->env_subscriber = true;
        reply_raw(fd, std::string(1, static_cast<char>(kAck)));
        return;
    default:
        reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
        drop_fd(fd);
        return;
    }
}

void Control::binary_find_load(int fd, uint8_t cmd, const std::string &name)
{
    int idx = mgr_.index_of(name);
    std::string err;

    if (idx < 0 && cmd == 2) {
        if (name.find('@') != std::string::npos) {
            (void)mgr_.ensure_instance(name, err);
        } else {
            (void)mgr_.reload_one_unit(name, err);
        }
        idx = mgr_.index_of(name);
    }
    if (idx < 0) {
        std::string out;

        out.push_back(static_cast<char>(kNoService));
        reply_raw(fd, out);
        return;
    }
    if (cmd == 2 && !mgr_.units()[static_cast<size_t>(idx)].missing_reqs.empty()) {
        reply_raw(fd, std::string(1, static_cast<char>(72)));  // SERVICE_LOAD_ERR
        return;
    }
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    uint32_t h = handle_for(*conn, idx);
    const Unit &u = mgr_.units()[static_cast<size_t>(idx)];
    std::string out;

    out.push_back(static_cast<char>(kServiceRecord));
    out.push_back(static_cast<char>(state_of(u)));
    put_le32(out, h);
    out.push_back(static_cast<char>(target_of(u)));
    reply_raw(fd, out);
}

void Control::binary_start_stop(int fd, uint8_t cmd, uint8_t flags, uint32_t handle)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    int idx = service_for_handle(*conn, handle);

    if (idx < 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
        drop_fd(fd);
        return;
    }
    bool do_pin = (flags & 1) != 0;
    bool gentle = (flags & 2) != 0;
    bool do_restart = (flags & 4) != 0;
    bool preack = (flags & 128) != 0;
    const Unit &u = mgr_.units()[static_cast<size_t>(idx)];
    std::string name = u.key;

    if (preack) {
        reply_raw(fd, std::string(1, static_cast<char>(kPreAck)));
    }
    if (mgr_.is_shutting_down() &&
        (cmd == 3 || (cmd == 4 && do_restart))) {
        reply_raw(fd, std::string(1, static_cast<char>(kShuttingDown)));
        return;
    }

    std::string err;
    int rc = 0;
    uint8_t result = kAck;

    if (cmd == 4 && do_restart &&
        (u.svc.state == FARO_STARTED || u.svc.state == FARO_STARTING)) {
        /* dinit emits a STOPPED transition as part of restart.  Faro can
         * complete stop+start synchronously inside restart_service(), so the
         * normal event publisher never observes a stable STOPPED state.  Queue
         * the transition explicitly, before the restart begins. */
        std::string s5 = event_status_buffer(u, 5, 0, 0, false, 0);
        std::string s0 = event_status_buffer(u, 0, 0, 0, false, 0);
        std::string event = service_event_packet(*conn, u.id, 1, s5, s0);

        conn->outbuf += event;
        set_interest(*conn, FARO_EV_READ | FARO_EV_WRITE);
        flush_conn(*conn);
    }

    if (cmd == 3) {  // STARTSERVICE
        if ((u.svc.state == FARO_STOPPED || u.svc.state == FARO_STOPPING) &&
            u.svc.pinned == FARO_PIN_STOPPED) {
            result = kPinnedStopped;
        } else {
            if (do_pin) {
                if (mgr_.pin_unit(idx, FARO_PIN_STARTED, err) != 0) {
                    result = reply_for_error(mgr_.last_operation_error());
                } else {
                    rc = mgr_.start(name, err, true);
                }
            } else {
                rc = mgr_.start(name, err, true);
            }
            if (rc != 0) {
                if (do_pin) {
                    mgr_.set_pinned(idx, false);
                }
                /* dinit acknowledges an accepted start and reports a later
                 * spawn failure as a FAILEDSTART event, not as a NAK. */
                result = mgr_.last_operation_error() == OperationError::NotFound
                             ? kNoService
                             : kAck;
            } else if (mgr_.units()[static_cast<size_t>(idx)].svc.state ==
                       FARO_STARTED) {
                result = kAlreadySs;
            }
        }
    } else if (cmd == 4) {  // STOPSERVICE
        if (do_restart) {
            rc = mgr_.restart_service(name, err, true);
            if (rc == 0 &&
                mgr_.units()[static_cast<size_t>(idx)].svc.state == FARO_STARTED) {
                result = kAlreadySs;
            }
        } else if ((u.svc.state == FARO_STARTED || u.svc.state == FARO_STARTING) &&
                   mgr_.is_start_pinned(u)) {
            result = kPinnedStarted;
        } else if (do_pin) {
            if (mgr_.pin_unit(idx, FARO_PIN_STOPPED, err) != 0) {
                result = reply_for_error(mgr_.last_operation_error());
            } else {
                rc = mgr_.stop(name, err, !gentle);
            }
        } else {
            rc = mgr_.stop(name, err, !gentle);
        }
        if (rc != 0 && result == kAck) {
            if (mgr_.last_operation_error() == OperationError::Dependents) {
                std::string packet;

                packet.push_back(static_cast<char>(kDependents));
                std::vector<uint32_t> deps;

                for (size_t i = 0; i < mgr_.units().size(); i++) {
                    if (static_cast<int>(i) == idx) {
                        continue;
                    }
                    const Unit &dep = mgr_.units()[i];

                    if ((dep.svc.state == FARO_STARTED ||
                         dep.svc.state == FARO_STARTING) &&
                        dep.svc.target == FARO_STARTED &&
                        std::find(dep.reqs.begin(), dep.reqs.end(), idx) != dep.reqs.end()) {
                        deps.push_back(handle_for(*conn, static_cast<int>(i)));
                    }
                }
                size_t count = deps.size();

                packet.append(reinterpret_cast<const char *>(&count), sizeof(count));
                for (uint32_t dep : deps) {
                    put_le32(packet, dep);
                }
                reply_raw(fd, packet);
                return;
            }
            result = reply_for_error(mgr_.last_operation_error());
        }
    } else if (cmd == 5) {  // WAKESERVICE
        rc = mgr_.start(name, err, false);
        if (rc != 0) {
            result = kNak;
        } else if (mgr_.units()[static_cast<size_t>(idx)].svc.state == FARO_STARTED) {
            result = kAlreadySs;
        }
    } else if (cmd == 6) {  // RELEASESERVICE
        if (do_pin) {
            mgr_.set_pinned(idx, false);
        }
        rc = mgr_.release_unit(name, err);
        if (rc != 0) {
            result = reply_for_error(mgr_.last_operation_error());
        } else if (mgr_.units()[static_cast<size_t>(idx)].svc.state == FARO_STOPPED) {
            result = kAlreadySs;
        }
    }
    if (result == kAck && rc != 0 &&
        mgr_.last_operation_error() == OperationError::NotFound) {
        result = kNoService;
    }
    reply_raw(fd, std::string(1, static_cast<char>(result)));
}

void Control::binary_service_status(int fd, uint8_t cmd, uint32_t handle)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    int idx = service_for_handle(*conn, handle);

    if (idx < 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        return;
    }
    int variant = cmd == 28 ? 6 : (cmd == 26 ? 5 : 0);

    reply_raw(fd, status_reply(mgr_.units()[static_cast<size_t>(idx)], variant));
}

void Control::binary_add_rm_dep(int fd, uint8_t cmd, uint8_t type,
                                uint32_t from_handle, uint32_t to_handle)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    int from = service_for_handle(*conn, from_handle);
    int to = service_for_handle(*conn, to_handle);

    if (from < 0 || to < 0 || from == to) {
        reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
        drop_fd(fd);
        return;
    }
    /* dinit accepts only REGULAR (0), WAITS_FOR (2) and MILESTONE (3) for
     * this packet.  Do not invent a soft type 1 or re-map REGULAR on enable:
     * the dependency type is part of the observable behaviour. */
    std::string kind;

    switch (type) {
    case 0:
        kind = "requires";
        break;
    case 2:
        kind = "waits-for";
        break;
    case 3:
        kind = "milestone";
        break;
    default:
        reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
        drop_fd(fd);
        return;
    }
    bool enable = cmd == 14 || cmd == 29;
    const Unit &from_u = mgr_.units()[static_cast<size_t>(from)];
    const Unit &to_u = mgr_.units()[static_cast<size_t>(to)];
    std::string from_name = from_u.key;
    std::string to_name = to_u.key;
    std::string err;
    int rc;
    bool dep_existed = false;

    if (kind == "requires") {
        dep_existed = std::find(from_u.reqs.begin(), from_u.reqs.end(),
                                to) != from_u.reqs.end();
    } else if (kind == "milestone") {
        dep_existed = std::find(from_u.milestones.begin(), from_u.milestones.end(),
                                to) != from_u.milestones.end();
    } else {
        dep_existed = std::find(from_u.wants.begin(), from_u.wants.end(),
                                to) != from_u.wants.end();
    }

    if (cmd == 12 || cmd == 30) {
        rc = mgr_.rm_dep(from, kind, to_name, err);
    } else {
        rc = mgr_.add_dep(from, kind, to_name, err);
    }
    if (rc == 0 && enable && cmd != 12 && cmd != 30) {
        if (mgr_.units()[static_cast<size_t>(from)].svc.state == FARO_STARTED ||
            mgr_.units()[static_cast<size_t>(from)].svc.state == FARO_STARTING) {
            /* dinit acknowledges the dependency as soon as it is installed;
             * the dependent's activation is asynchronous. */
            std::string start_err;
            (void)mgr_.start(to_name, start_err, false);
        }
    }
    if (cmd == 29 || cmd == 30) {
        if (cmd == 29 && rc != 0) {
            reply_raw(fd, std::string(1, static_cast<char>(kNak)));
            return;
        }
        /* Protocol v7 status response: type byte, dep-exists/did-remove flag,
         * then status6. */
        std::string out;

        out.push_back(static_cast<char>(kServiceStatus));
        out.push_back(static_cast<char>(cmd == 29 ? (dep_existed ? 1 : 0)
                                                 : (rc == 0 ? 1 : 0)));
        out += status_buffer(mgr_.units()[static_cast<size_t>(to)], 6);
        reply_raw(fd, out);
        return;
    }
    reply_raw(fd, std::string(1, static_cast<char>(rc == 0 ? kAck : kNak)));
}

void Control::binary_setenv(int fd, const std::string &assignment)
{
    std::string::size_type eq = assignment.find('=');

    if (eq == 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kBadReq)));
        drop_fd(fd);
        return;
    }
    if (eq == std::string::npos) {
        mgr_.unset_env(assignment);
    } else {
        mgr_.set_env(assignment.substr(0, eq), assignment.substr(eq + 1));
    }
    reply_raw(fd, std::string(1, static_cast<char>(kAck)));
}

void Control::binary_service_name(int fd, uint32_t handle)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    int idx = service_for_handle(*conn, handle);

    if (idx < 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        return;
    }
    const std::string &name = mgr_.units()[static_cast<size_t>(idx)].key;
    std::string out;

    out.push_back(static_cast<char>(kServiceName));
    out.push_back(0);
    put_le16(out, static_cast<uint16_t>(name.size()));
    out += name;
    reply_raw(fd, out);
}

void Control::binary_signal(int fd, int signo, uint32_t handle)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    int idx = service_for_handle(*conn, handle);

    if (idx < 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        return;
    }
    const Unit &u = mgr_.units()[static_cast<size_t>(idx)];

    if (signo <= 0 || signo > 64) {
        reply_raw(fd, std::string(1, static_cast<char>(kSignalBadSig)));
        return;
    }
    std::string err;
    int rc = mgr_.signal_unit(u.key, signo, err);

    if (rc == 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kAck)));
        return;
    }
    reply_raw(fd, std::string(1, static_cast<char>(
        mgr_.last_operation_error() == OperationError::SignalNoPid
            ? kSignalNoPid
            : kSignalKillErr)));
}

void Control::binary_catlog(int fd, uint32_t handle)
{
    Conn *conn = nullptr;

    for (auto &c : conns_) {
        if (c.fd == fd) {
            conn = &c;
            break;
        }
    }
    if (conn == nullptr) {
        return;
    }
    int idx = service_for_handle(*conn, handle);

    if (idx < 0) {
        reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        return;
    }
    const Unit &u = mgr_.units()[static_cast<size_t>(idx)];
    std::string data = detail::read_log_tail(u.log_path, 1000);

    if (data.empty()) {
        reply_raw(fd, std::string(1, static_cast<char>(kNak)));
        return;
    }
    std::string out;

    out.push_back(static_cast<char>(kServiceLog));
    out.push_back(0);
    put_le32(out, static_cast<uint32_t>(data.size()));
    out += data;
    reply_raw(fd, out);
}

std::string Control::service_event_packet(Conn &c, uint64_t id, uint8_t event,
                                            const std::string &status5,
                                            const std::string &status0) const
{
    std::string out;
    auto it = c.handles_by_id.find(id);

    if (it == c.handles_by_id.end()) {
        return out;
    }
    uint32_t h = it->second;

    out.push_back(static_cast<char>(kServiceEvent5));
    out.push_back(static_cast<char>(3 + sizeof(h) + status5.size()));
    put_le32(out, h);
    out.push_back(static_cast<char>(event));
    out += status5;

    out.push_back(static_cast<char>(kServiceEvent));
    out.push_back(static_cast<char>(3 + sizeof(h) + status0.size()));
    put_le32(out, h);
    out.push_back(static_cast<char>(event));
    out += status0;
    return out;
}

void Control::publish_binary_event(const std::string &line)
{
    Fields f;

    if (!parse_object(line, f) || f.count("event") == 0 || f.at("event") != "unit") {
        return;
    }
    auto key_it = f.find("unit");
    auto state_it = f.find("state");
    auto failed_it = f.find("failed");

    if (key_it == f.end() || state_it == f.end()) {
        return;
    }
    int idx = mgr_.index_of(key_it->second);

    if (idx < 0) {
        return;
    }
    uint8_t event = 0;
    const Unit &u = mgr_.units()[static_cast<size_t>(idx)];

    if (state_it->second == "STARTED") {
        event = 0;  // STARTED
    } else if (state_it->second == "STOPPED") {
        event = (failed_it != f.end() && failed_it->second == "true") ? 2 : 1;
    } else {
        return;
    }

    /* The manager may already have advanced to the next state by the time it
     * publishes the JSON line (notably during a synchronous restart).  The
     * binary event must describe the event that occurred, not the current
     * unit snapshot. */
    auto event_status = [&](int variant) {
        auto tf = f.find("target");
        auto pf = f.find("pid");
        int state = state_code(state_it->second);
        int target = tf == f.end() ? state : state_code(tf->second);
        pid_t pid = -1;

        if (pf != f.end()) {
            pid = std::atoi(pf->second.c_str());
        }
        return event_status_buffer(u, variant, state, target,
                                   failed_it != f.end() && failed_it->second == "true",
                                   pid);
    };
    std::string status5 = event_status(5);
    std::string status0 = event_status(0);

    for (auto &c : conns_) {
        if (c.fd < 0 || c.mode != Mode::Binary || c.handles_by_id.count(u.id) == 0) {
            continue;
        }
        std::string packet = service_event_packet(c, u.id, event, status5, status0);

        if (packet.empty()) {
            continue;
        }
        c.outbuf += packet;
        if (c.outbuf.size() > 65536) {
            int dead = c.fd;

            c.fd = -1;
            (void)faro_loop_del_fd(loop_, dead);
            (void)close(dead);
            continue;
        }
        set_interest(c, FARO_EV_READ | FARO_EV_WRITE);
        flush_conn(c);
    }
}

void Control::publish_binary_env(const std::string &line)
{
    Fields f;

    if (!parse_object(line, f) || f.count("event") == 0 || f.at("event") != "env") {
        return;
    }
    auto name_it = f.find("name");
    auto value_it = f.find("value");
    auto op_it = f.find("op");

    if (name_it == f.end()) {
        return;
    }
    std::string text = name_it->second;

    if (value_it != f.end()) {
        text += "=" + value_it->second;
    }
    text.push_back('\0');

    std::string packet;

    packet.push_back(static_cast<char>(kEnvEvent));
    packet.push_back(5);  // dinit's environment-event header size
    packet.push_back(0);
    put_le16(packet, static_cast<uint16_t>(text.size()));
    packet += text;
    for (auto &c : conns_) {
        if (c.fd < 0 || c.env_subscriber == false || c.mode != Mode::Binary) {
            continue;
        }
        c.outbuf += packet;
        if (c.outbuf.size() > 65536) {
            int dead = c.fd;

            c.fd = -1;
            (void)faro_loop_del_fd(loop_, dead);
            (void)close(dead);
            continue;
        }
        set_interest(c, FARO_EV_READ | FARO_EV_WRITE);
        flush_conn(c);
    }
    (void)op_it;
}

}  // namespace faro
