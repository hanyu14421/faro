// Faro — manager reporting and environment.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include "ipc/json.hpp"

#include <string>

namespace faro {


std::string Manager::status_json(int idx) const
{
    const Unit &u = units_[static_cast<size_t>(idx)];
    std::string out = "{";

    out += "\"unit\":" + quote(u.file.name) + ",";
    out += "\"type\":" + quote(type_name(u.file.spec.type)) + ",";
    out += "\"kind\":" + quote(kind_name(u.file.kind)) + ",";
    out += "\"state\":" + quote(faro_state_name(u.svc.state)) + ",";
    out += "\"target\":" + quote(faro_state_name(u.svc.target)) + ",";
    out += "\"failed\":" + std::string(u.svc.failed != 0 ? "true" : "false") + ",";
    out += "\"pinned\":" + std::string(u.svc.pinned != 0 ? "true" : "false") + ",";
    out += "\"pid\":\"" + std::to_string(u.svc.pid) + "\",";
    out += "\"generation\":\"" + std::to_string(u.svc.generation) + "\",";
    out += "\"last_status\":\"" + std::to_string(u.svc.last_status) + "\",";
    out += "\"restart_count\":\"" + std::to_string(u.restart_count) + "\",";
    out += "\"status\":" + quote(u.notify_status) + ",";
    out += "\"notify_reloading\":" + std::string(u.notify_reloading ? "true" : "false") + ",";
    out += "\"description\":" + quote(u.file.spec.description);
    out += "}";
    return out;
}

std::string Manager::list_json() const
{
    std::string out = "{\"units\":[";

    for (size_t i = 0; i < units_.size(); i++) {
        if (i > 0) {
            out += ",";
        }
        out += quote(units_[i].key);
    }
    out += "]}";
    return out;
}

void Manager::set_pinned(int idx, bool on)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    Unit &u = units_[idx];

    if (on) {
        /* Pin the service in its current stable state.  A running service is
         * pinned started and must not be stopped by pin itself. */
        if (u.svc.state == FARO_STARTED || u.svc.state == FARO_STARTING) {
            u.svc.pinned = 2;
            if (u.stop_deferred) {
                u.stop_deferred = false;
                u.stop_propagated = false;
                u.svc.target = FARO_STARTED;
            }
        } else {
            u.svc.pinned = 1;
        }
        return;
    }
    int was_pinned = u.svc.pinned;

    u.svc.pinned = 0;
    if (was_pinned == 2 && u.auto_pulled && u.svc.state != FARO_STOPPED &&
        !has_active_dependent(idx)) {
        u.svc.target = FARO_STOPPED;
        stop_unit(idx);
    }
}

int Manager::pin_unit(int idx, int pin_state, std::string &err)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        err = "unit not found";
        return -1;
    }
    if (pin_state != 1 && pin_state != 2) {
        err = "invalid pin state";
        return -1;
    }
    Unit &u = units_[idx];

    u.svc.pinned = pin_state;
    if (pin_state == 2) {
        /* A start pin takes effect while the service is still starting or
         * stopping: keep the STARTED intent and cancel a deferred stop. */
        u.stop_deferred = false;
        u.stop_propagated = false;
        u.svc.target = FARO_STARTED;
        if (u.svc.state == FARO_STOPPING) {
            /* Let release_stopped() create the replacement after the old
             * instance has actually exited. */
            u.restart_after_stop = true;
        }
    }
    return 0;
}

void Manager::set_default_cgroup(const std::string &path)
{
    default_cgroup_ = path;
}

void Manager::set_env(const std::string &name, const std::string &value)
{
    if (name.empty() || name.find('=') != std::string::npos ||
        name.find('\0') != std::string::npos ||
        value.find('\0') != std::string::npos) {
        return;
    }
    for (auto &kv : env_) {
        if (kv.first == name) {
            kv.second = value;
            return;
        }
    }
    env_.emplace_back(name, value);
}

void Manager::unset_env(const std::string &name)
{
    if (name.empty()) {
        return;
    }
    for (size_t i = 0; i < env_.size(); i++) {
        if (env_[i].first == name) {
            env_.erase(env_.begin() + static_cast<long>(i));
            return;
        }
    }
}


}  // namespace faro
