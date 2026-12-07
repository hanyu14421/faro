// Faro — control socket server (line JSON over SOCK_STREAM).
// SPDX-License-Identifier: MIT
#pragma once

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
        "settrigger,unsettrigger,enable,disable,mask,unmask,unload";

private:
    struct Conn {
        int fd = -1;
        std::string buf;
        std::string outbuf;
        bool greeting = false;
        bool subscriber = false;
        bool env_subscriber = false;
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
    void reply_error(int fd, const std::string &req, const char *code,
                     const std::string &message, int dinit_reply = -1);
    void reply_operation_error(int fd, const std::string &req,
                               const std::string &cmd, const std::string &message);
    void reply_ok(int fd, const std::string &req, const std::string &extra = "",
                  int dinit_reply = 50);
    bool allowed_mutation(int fd) const;
    static bool truthy(const std::string &value);

    faro_loop *loop_;
    Manager &mgr_;
    std::string path_;
    int listen_fd_ = -1;
    std::vector<Conn> conns_;
};

}  // namespace faro
