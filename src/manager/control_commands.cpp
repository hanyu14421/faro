// Faro — control socket command dispatcher.
// SPDX-License-Identifier: MIT
#include "manager/control.hpp"
#include "manager/control_util.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#include "faro/service.h"
#include "manager/manager_internal.hpp"
#include "env/detect.hpp"
#include "ipc/json.hpp"

namespace faro {

using detail::action_from;
using detail::is_read_only;
using detail::signal_from_text;

bool Control::truthy(const std::string &value)
{
    return value == "true" || value == "1" || value == "yes" ||
           value == "on";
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
            /* A client may keep pipelining commands without reading replies.
             * Do not let that grow manager memory without bound. */
            if (c.outbuf.size() + (out.size() - sent) > 1024u * 1024u) {
                int dead = c.fd;

                c.fd = -1;
                (void)faro_loop_del_fd(loop_, dead);
                (void)close(dead);
                return;
            }
            c.outbuf += out.substr(sent);
            set_interest(c, FARO_EV_READ | FARO_EV_WRITE);
            flush_conn(c);
        }
        return;
    }
}

void Control::reply_ok(int fd, const std::string &req, const std::string &extra,
                       int dinit_reply)
{
    std::string body = "{\"req\":" + quote(req) + ",\"ok\":\"true\",\"dinit_reply\":" +
                       std::to_string(dinit_reply);

    if (!extra.empty()) {
        body += "," + extra;
    }
    body += "}";
    reply(fd, body);
}

void Control::reply_error(int fd, const std::string &req, const char *code,
                          const std::string &message, int dinit_reply)
{
    int num = dinit_reply;

    if (num < 0) {
        std::string c = code;

        if (c == "FARO.E.IPC.BAD_REQUEST" || c == "FARO.E.IPC.UNKNOWN_COMMAND") {
            num = 52;   /* dinit BADREQ */
        } else if (c == "FARO.E.IPC.NOT_FOUND") {
            num = 60;   /* dinit NOSERVICE */
        } else {
            num = 51;   /* dinit NAK */
        }
    }
    std::string body = "{\"req\":" + quote(req) + ",\"ok\":\"false\",\"code\":" +
                       quote(code) + ",\"dinit_reply\":" + std::to_string(num) +
                       ",\"message\":" + quote(message) + "}";

    reply(fd, body);
}

void Control::reply_operation_error(int fd, const std::string &req,
                                    const std::string &cmd,
                                    const std::string &message)
{
    int reply_code = 51;   /* dinit NAK */

    if (message.find("not found") != std::string::npos) {
        reply_code = 60;   /* dinit NOSERVICE */
    } else if (message.find("dependents") != std::string::npos ||
        message.find("hard dependent") != std::string::npos) {
        reply_code = 65;   /* dinit DEPENDENTS */
    } else if (message.find("pinned-stopped") != std::string::npos) {
        reply_code = 67;   /* dinit PINNEDSTOPPED */
    } else if (message.find("pinned-started") != std::string::npos) {
        reply_code = 68;   /* dinit PINNEDSTARTED */
    } else if (message.find("shutdown") != std::string::npos &&
               message.find("progress") != std::string::npos) {
        reply_code = 69;   /* dinit SHUTTINGDOWN */
    } else if (cmd == "signal" && message.find("reused") != std::string::npos) {
        reply_code = 74;   /* dinit SIGNAL_NOPID */
    } else if (cmd == "signal" && message.find("cannot signal") != std::string::npos) {
        reply_code = 76;   /* dinit SIGNAL_KILLERR */
    }
    reply_error(fd, req, "FARO.E.IPC.OPERATION", message, reply_code);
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
                              std::string(k_caps) + "\"", 58);
        return;
    }
    if (cmd == "version") {
        reply_ok(fd, req, "\"version\":\"0.1.0\"", 58);
        return;
    }
    if (cmd == "help") {
        reply_ok(fd, req, "\"commands\":\"" + std::string(k_caps) + "\"");
        return;
    }
    if (cmd == "environment") {
        EnvProbe p = probe_environment();

        std::string body = "{\"req\":" + quote(req) +
            ",\"ok\":\"true\",\"dinit_reply\":50," +
            "\"pid1\":\"" + (p.is_pid1 ? "yes" : "no") + "\"," +
            "\"pid1_evidence\":" + quote(p.pid1_evidence) + "," +
            "\"container\":" + quote(p.in_container ? p.container_kind : "none") + "," +
            "\"container_evidence\":" + quote(p.container_evidence) + "," +
            "\"cgroup\":\"" + std::to_string(p.cgroup_version) + "\"," +
            "\"cgroup_evidence\":" + quote(p.cgroup_evidence) + "}";

        reply(fd, body);
        return;
    }
    if (cmd == "exec-reload") {
        std::string err;
        if (f.count("name") == 0) {
            reply_error(fd, req, "bad-request", "exec-reload requires a unit name",
                        52);
        } else if (mgr_.reload_unit(f.at("name"), err) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "reload") {
        std::string err;

        if (f.count("name") != 0) {
            if (mgr_.reload_one_unit(f.at("name"), err) != 0) {
                reply_operation_error(fd, req, cmd, err);
            } else {
                reply_ok(fd, req);
            }
            return;
        }
        if (!mgr_.reload(err)) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "list") {
        bool include_templates = f.count("templates") != 0 &&
                                 truthy(f.at("templates"));
        std::string list = mgr_.list_json(include_templates);

        reply(fd, "{\"req\":" + quote(req) +
                          ",\"ok\":\"true\",\"dinit_reply\":63," + list.substr(1));
        return;
    }
    if (cmd == "getallenv") {
        std::string env = mgr_.environment_json();

        reply(fd, "{\"req\":" + quote(req) +
                      ",\"ok\":\"true\",\"dinit_reply\":78," + env.substr(1));
        return;
    }
    if (cmd == "listenenv") {
        for (auto &c : conns_) {
            if (c.fd == fd) {
                c.env_subscriber = true;
                break;
            }
        }
        std::string env = mgr_.environment_json();
        /* dinit answers LISTENENV with a plain ACK; the environment snapshot
         * is a Faro extension carried in the same reply. */
        reply(fd, "{\"req\":" + quote(req) +
                      ",\"ok\":\"true\",\"dinit_reply\":50,\"event\":\"listenenv\"," +
                      env.substr(1));
        return;
    }
    if (cmd == "setenv") {
        if (f.count("name") == 0 || f.count("value") == 0) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "setenv needs name and value");
            return;
        }
        if (f.at("name").empty() || f.at("name").find('=') != std::string::npos ||
            f.at("name").find('\0') != std::string::npos ||
            f.at("value").find('\0') != std::string::npos) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "invalid environment entry");
            return;
        }
        mgr_.set_env(f.at("name"), f.at("value"));
        publish_env("{\"event\":\"env\",\"type\":102,\"op\":\"set\",\"name\":" +
                    quote(f.at("name")) + ",\"value\":" + quote(f.at("value")) + "}");
        reply_ok(fd, req);
        return;
    }
    if (cmd == "unsetenv") {
        if (f.count("name") == 0 || f.at("name").empty()) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "unsetenv needs name");
            return;
        }
        mgr_.unset_env(f.at("name"));
        publish_env("{\"event\":\"env\",\"type\":102,\"op\":\"unset\",\"name\":" +
                    quote(f.at("name")) + "}");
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
        reply(fd, "{\"req\":" + quote(req) +
                      ",\"ok\":\"true\",\"dinit_reply\":50,\"event\":\"subscribed\",\"seq\":0}");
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

    if (idx < 0 && !name_only_cmd && name.find('@') != std::string::npos) {
        std::string instance_err;

        if (mgr_.ensure_instance(name, instance_err) != 0) {
            if (instance_err.find("masked") != std::string::npos) {
                reply_error(fd, req, "FARO.E.IPC.OPERATION", instance_err, 54);
            } else {
                reply_error(fd, req, "FARO.E.IPC.NOT_FOUND", instance_err);
            }
            return;
        }
        idx = mgr_.index_of(name);
    }
    if (idx < 0 && !name_only_cmd) {
        reply_error(fd, req, "FARO.E.IPC.NOT_FOUND", "unit not found: " + name);
        return;
    }

    if (cmd == "query-load-mech" || cmd == "load-mech") {
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];
        bool templated = u.file.name.find('@') != std::string::npos &&
                         strip_unit_suffix(base_name(u.file.path)) != u.file.name;

        reply_ok(fd, req, "\"mechanism\":\"file\",\"path\":" +
                             quote(u.file.path) + ",\"template\":" +
                             (templated ? "true" : "false") +
                             ",\"service\":" + quote(u.key), 64);
        return;
    }
    if (cmd == "status") {
        reply(fd, "{\"req\":" + quote(req) +
                          ",\"ok\":\"true\",\"dinit_reply\":62," +
                          mgr_.status_json(idx).substr(1));
        return;
    }
    if (cmd == "is-started") {
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];

        reply_ok(fd, req, std::string("\"value\":\"") +
                             (faro_service_is_active(&u.svc) ? "true" : "false") + "\"", 70);
        return;
    }
    if (cmd == "is-failed") {
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];

        reply_ok(fd, req, std::string("\"value\":\"") +
                             (u.svc.failed != 0 ? "true" : "false") + "\"", 70);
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
                               ",\"text\":" + quote(detail::read_log_tail(u.log_path, lines)),
                      73);
        } else {
            reply_ok(fd, req, "\"log\":" + quote(u.log_path), 73);
        }
        return;
    }

    std::string err;

    bool pin_requested = f.count("pin") != 0 && truthy(f.at("pin"));

    if (cmd == "start" && pin_requested) {
        /* dinit pins before it requests the start, so the pin covers the
         * STARTING transition as well. */
        if (mgr_.pin_unit(idx, FARO_PIN_STARTED, err) != 0) {
            reply_operation_error(fd, req, cmd, err);
            return;
        }
        if (mgr_.start(name, err, true) != 0) {
            mgr_.set_pinned(idx, false);
            reply_operation_error(fd, req, cmd, err);
            return;
        }
        reply_ok(fd, req);
        return;
    }
    if (cmd == "start" || cmd == "wake") {
        bool explicit_activation = cmd == "start";

        if (mgr_.start(name, err, explicit_activation) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "release") {
        if (mgr_.release_unit(name, err) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    bool force = f.count("force") != 0 && truthy(f.at("force"));

    if (cmd == "stop") {
        if (mgr_.stop(name, err, force) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else if (pin_requested) {
            if (mgr_.pin_unit(idx, FARO_PIN_STOPPED, err) != 0) {
                reply_operation_error(fd, req, cmd, err);
                return;
            }
            reply_ok(fd, req);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "restart") {
        if (mgr_.restart_service(name, err, force) != 0) {
            reply_operation_error(fd, req, cmd, err);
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
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "signal") {
        int sig = signal_from_text(f.count("signal") != 0 ? f.at("signal") : "TERM");

        if (sig <= 0) {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST", "invalid signal", 75);
        } else if (mgr_.signal_unit(name, sig, err) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "trigger" || cmd == "untrigger" ||
        cmd == "settrigger" || cmd == "unsettrigger") {
        bool on = cmd == "trigger" || cmd == "settrigger";

        if (cmd == "settrigger") {
            if (f.count("value") != 0) {
                on = truthy(f.at("value"));
            } else if (f.count("trigger") != 0) {
                on = truthy(f.at("trigger"));
            }
        }
        if (cmd == "unsettrigger") {
            on = false;
        }
        if (mgr_.trigger_unit(name, on, err) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "pin") {
        std::string state = f.count("state") != 0 ? f.at("state") : "";

        if (state != "started" && state != "stopped") {
            reply_error(fd, req, "FARO.E.IPC.BAD_REQUEST",
                        "pin needs state started or stopped");
            return;
        }
        const Unit &u = mgr_.units()[static_cast<size_t>(idx)];
        bool active = u.svc.state == FARO_STARTED || u.svc.state == FARO_STARTING;

        if ((state == "started" && !active) ||
            (state == "stopped" && active)) {
            reply_operation_error(fd, req, cmd,
                             state == "started"
                                 ? "start --pin is needed to pin a stopped unit started"
                                 : "stop --pin is needed to pin a running unit stopped");
            return;
        }
        if (mgr_.pin_unit(idx, state == "started" ? FARO_PIN_STARTED : FARO_PIN_STOPPED, err) != 0) {
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    if (cmd == "unpin") {
        mgr_.set_pinned(idx, false);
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
            reply_operation_error(fd, req, cmd, err);
        } else {
            reply_ok(fd, req);
        }
        return;
    }
    reply_error(fd, req, "FARO.E.IPC.UNKNOWN_COMMAND", "unknown command: " + cmd);
}

}  // namespace faro
