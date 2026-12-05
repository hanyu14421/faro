// Faro — manager reporting and environment.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include <string>

namespace faro {


std::string Manager::status_json(int idx) const
{
    const Unit &u = units_[static_cast<size_t>(idx)];
    std::string out = "{";

    out += "\"unit\":\"" + u.file.name + "\",";
    out += "\"type\":\"" + std::string(type_name(u.file.spec.type)) + "\",";
    out += "\"kind\":\"" + std::string(kind_name(u.file.kind)) + "\",";
    out += "\"state\":\"" + std::string(faro_state_name(u.svc.state)) + "\",";
    out += "\"target\":\"" + std::string(faro_state_name(u.svc.target)) + "\",";
    out += "\"failed\":" + std::string(u.svc.failed != 0 ? "true" : "false") + ",";
    out += "\"pinned\":" + std::string(u.svc.pinned != 0 ? "true" : "false") + ",";
    out += "\"pid\":\"" + std::to_string(u.svc.pid) + "\",";
    out += "\"generation\":\"" + std::to_string(u.svc.generation) + "\",";
    out += "\"last_status\":\"" + std::to_string(u.svc.last_status) + "\",";
    out += "\"restart_count\":\"" + std::to_string(u.restart_count) + "\",";
    out += "\"status\":\"" + u.notify_status + "\",";
    out += "\"notify_reloading\":" + std::string(u.notify_reloading ? "true" : "false") + ",";
    out += "\"description\":\"" + u.file.spec.description + "\"";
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
        out += "\"" + units_[i].key + "\"";
    }
    out += "]}";
    return out;
}

void Manager::set_pinned(int idx, bool on)
{
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return;
    }
    units_[idx].svc.pinned = on ? 1 : 0;
    if (on && units_[idx].svc.state != FARO_STOPPED) {
        std::string ignored;
        stop(units_[idx].svc.name, ignored);
    }
}

void Manager::set_default_cgroup(const std::string &path)
{
    default_cgroup_ = path;
}

void Manager::set_env(const std::string &name, const std::string &value)
{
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
    for (size_t i = 0; i < env_.size(); i++) {
        if (env_[i].first == name) {
            env_.erase(env_.begin() + static_cast<long>(i));
            return;
        }
    }
}


}  // namespace faro
