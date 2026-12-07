// Faro — control socket server (line JSON over SOCK_STREAM).
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "faro/loop.h"
#include "manager/manager.hpp"

namespace faro {

class Control {
public:
    Control(faro_loop *loop, Manager &mgr, std::string socket_path);
    ~Control();

    bool listen(std::string &err);
    void close_listener();
    void publish(const std::string &line);
    void publish_env(const std::string &line);

    static constexpr const char *k_proto = "1";
    static constexpr const char *k_caps =
        "ping,hello,version,help,status,list,is-started,is-failed,is-enabled,start,stop,"
        "restart,release,pin,unpin,wake,signal,catlog,setenv,unsetenv,shutdown,"
        "environment,getallenv,reload,exec-reload,query-load-mech,listenenv,"
        "add-dep,rm-dep,subscribe,trigger,untrigger,"
        "settrigger,unsettrigger,enable,disable,mask,unmask,unload;"
        "dinit-cp/6";

private:
    enum class Mode { Undecided, Json, Binary };

    struct Conn {
        int fd = -1;
        std::string buf;
        std::string outbuf;
        bool greeting = false;
        bool subscriber = false;
        bool env_subscriber = false;
        Mode mode = Mode::Undecided;
        /* dinit control-protocol service handles are connection-local.  A
         * handle maps back to the manager's stable unit id, never to a
         * vector index that reload can invalidate. */
        std::map<uint32_t, uint64_t> handles;
        std::map<uint64_t, uint32_t> handles_by_id;
        unsigned events = FARO_EV_READ;
    };

    void accept_ready();
    void read_ready(int fd);
    void conn_ready(int fd, unsigned events);
    void flush_conn(Conn &c);
    void set_interest(Conn &c, unsigned events);
    void drop_fd(int fd);
    static void on_accept(int fd, unsigned events, void *user);
    static void on_conn(int fd, unsigned events, void *user);
    void handle_line(int fd, const std::string &line);
    void reply(int fd, const std::string &body);
    void reply_raw(int fd, const std::string &bytes);
    void reply_error(int fd, const std::string &req, const char *code,
                     const std::string &message, int dinit_reply = -1);
    void reply_operation_error(int fd, const std::string &req,
                               const std::string &cmd, const std::string &message,
                               OperationError error = OperationError::Count);
    void reply_ok(int fd, const std::string &req, const std::string &extra = "",
                  int dinit_reply = 50);
    bool allowed_mutation(int fd) const;
    static bool truthy(const std::string &value);

    /* One semantic layer for both wire protocols.  The outcome keeps the
     * manager's error verbatim; JSON and binary only choose how to render it. */
    struct ControlOutcome {
        int rc = 0;
        OperationError error = OperationError::Generic;
        bool already_started = false;
        std::string message;
    };
    ControlOutcome do_start_unit(int idx, bool explicit_activation, bool pin);
    ControlOutcome do_stop_unit(int idx, bool force, bool pin);
    ControlOutcome do_restart_unit(int idx, bool force);
    ControlOutcome do_signal_unit(int idx, int signo);
    ControlOutcome do_wake_unit(int idx);
    ControlOutcome do_release_unit(int idx, bool unpin);
    ControlOutcome do_pin_unit(int idx, bool started);
    ControlOutcome do_unpin_unit(int idx);
    ControlOutcome do_install_dep(int from, const std::string &kind,
                                  const std::string &dep, bool activate);
    ControlOutcome do_remove_dep(int from, const std::string &kind,
                                 const std::string &dep);
    ControlOutcome do_shutdown_action(ShutdownAction action);
    ControlOutcome do_reload_unit(int idx);
    ControlOutcome do_reload_named(const std::string &name);
    ControlOutcome do_reload_all();
    ControlOutcome do_trigger_unit(int idx, bool on);
    ControlOutcome do_unload_unit(int idx);

    /* dinit control protocol (binary frames). */
    enum class BinaryRead { NeedMore, Bad, Complete };
    BinaryRead binary_packet_length(const std::string &buf, size_t &length);
    void handle_binary_packet(int fd, const std::string &packet);
    void binary_find_load(int fd, uint8_t cmd, const std::string &name);
    void binary_start_stop(int fd, uint8_t cmd, uint8_t flags, uint32_t handle);
    void binary_service_status(int fd, uint8_t cmd, uint32_t handle);
    void binary_add_rm_dep(int fd, uint8_t cmd, uint8_t type,
                           uint32_t from, uint32_t to);
    void binary_setenv(int fd, const std::string &assignment);
    void binary_service_name(int fd, uint32_t handle);
    void binary_signal(int fd, int signo, uint32_t handle);
    void binary_catlog(int fd, uint32_t handle);
    uint32_t handle_for(Conn &c, int idx);
    int service_for_handle(Conn &c, uint32_t handle) const;
    std::string status_packet(const Unit &u, int variant) const;
    std::string service_event_packet(Conn &c, uint64_t id, uint8_t event,
                                     const std::string &status5,
                                     const std::string &status0) const;
    void publish_binary_event(const std::string &line);
    void publish_binary_env(const std::string &line);

    faro_loop *loop_;
    Manager &mgr_;
    std::string path_;
    int listen_fd_ = -1;
    std::vector<Conn> conns_;
    std::map<std::string, uint8_t> binary_last_state_;
};

}  // namespace faro
