// Faro — manager reporting and environment.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"

#include "ipc/json.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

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
    out += "\"pinned\":" + std::string(u.svc.pinned != FARO_PIN_NONE ? "true" : "false") + ",";
    out += "\"pin\":" + quote(u.svc.pinned == FARO_PIN_STOPPED ? "stopped" :
                               u.svc.pinned == FARO_PIN_STARTED ? "started" : "none") + ",";
    out += "\"dept_pinned\":" + std::string(u.dept_pinned_started ? "true" : "false") + ",";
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

std::string Manager::list_json(bool include_templates) const
{
    std::string out = "{\"units\":[";

    for (size_t i = 0; i < units_.size(); i++) {
        if (i > 0) {
            out += ",";
        }
        out += quote(units_[i].key);
    }
    out += "]";
    if (!include_templates) {
        out += "}";
        return out;
    }
    out += ",\"templates\":[";
    std::vector<std::string> templates;

    for (const auto &entry : std::filesystem::directory_iterator(units_dir_)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::string file_name = entry.path().filename().string();
        std::string base = strip_unit_suffix(file_name);

        if (base.find('@') != std::string::npos) {
            continue;
        }
        if (file_name != base && file_name != base + ".service") {
            continue;
        }
        if (is_masked(file_name)) {
            continue;
        }
        std::ifstream in(entry.path());
        std::string content((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
        if (content.find("$1") == std::string::npos) {
            continue;
        }
        UnitFile file = parse_unit_file(entry.path().string());
        if (!file.ok() || file.kind != UnitKind::Service) {
            continue;
        }
        templates.push_back(file.name + "@");
    }
    std::sort(templates.begin(), templates.end());
    for (size_t i = 0; i < templates.size(); i++) {
        if (i > 0) {
            out += ",";
        }
        out += quote(templates[i]);
    }
    out += "]}";
    return out;
}

std::string Manager::environment_json() const
{
    std::string out = "{\"environment\":[";

    for (size_t i = 0; i < env_.size(); i++) {
        if (i > 0) {
            out += ",";
        }
        out += quote(env_[i].first + "=" + env_[i].second);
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
            u.svc.pinned = FARO_PIN_STARTED;
            if (u.stop_deferred) {
                u.stop_deferred = false;
                u.stop_propagated = false;
                u.svc.target = FARO_STARTED;
            }
        } else {
            u.svc.pinned = FARO_PIN_STOPPED;
        }
        refresh_pin_propagation();
        return;
    }
    int was_pinned = u.svc.pinned;

    u.svc.pinned = FARO_PIN_NONE;
    refresh_pin_propagation();
    if (was_pinned == FARO_PIN_STARTED && u.auto_pulled &&
        u.svc.state != FARO_STOPPED &&
        !has_active_dependent(idx)) {
        u.svc.target = FARO_STOPPED;
        stop_unit(idx);
    }
}

int Manager::pin_unit(int idx, int pin_state, std::string &err)
{
    operation_error_ = OperationError::Generic;
    if (idx < 0 || idx >= static_cast<int>(units_.size())) {
        return fail(OperationError::NotFound, "unit not found", err);
    }
    if (pin_state != FARO_PIN_STOPPED && pin_state != FARO_PIN_STARTED) {
        err = "invalid pin state";
        return -1;
    }
    Unit &u = units_[idx];

    u.svc.pinned = pin_state;
    if (pin_state == FARO_PIN_STARTED) {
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
    refresh_pin_propagation();
    return 0;
}

bool Manager::is_start_pinned(const Unit &u) const
{
    return u.svc.pinned == FARO_PIN_STARTED || u.dept_pinned_started;
}

void Manager::refresh_pin_propagation()
{
    /* dinit's pin_start() marks each hard dependency as dept-pinned and
     * repeats that through the hard graph.  Recompute to a fixpoint so the
     * result is stable after pins, unpins, and runtime graph edits. */
    bool changed = true;

    while (changed) {
        changed = false;
        for (size_t i = 0; i < units_.size(); i++) {
            Unit &u = units_[i];
            bool dept = false;

            for (size_t j = 0; j < units_.size() && !dept; j++) {
                const Unit &other = units_[j];

                if (is_start_pinned(other) &&
                    std::find(other.reqs.begin(), other.reqs.end(),
                              static_cast<int>(i)) != other.reqs.end()) {
                    dept = true;
                }
            }
            if (dept != u.dept_pinned_started) {
                u.dept_pinned_started = dept;
                changed = true;
            }
        }
    }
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
