// Faro — supervisor implementation.
// SPDX-License-Identifier: MIT
#include "manager/manager.hpp"
#include "manager/timer.hpp"

#include "manager/manager_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <sys/wait.h>
#include <unistd.h>

#include "faro/reap.h"
#include "faro/spawn.h"

extern char **environ;

namespace faro {

namespace {

bool valid_template_argument(const std::string &arg)
{
    if (arg.empty() || arg.size() > 64) {
        return false;
    }
    for (char c : arg) {
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!safe) {
            return false;
        }
    }
    return true;
}

void replace_arg(std::string &value, const std::string &arg)
{
    size_t pos = 0;

    while ((pos = value.find("$1", pos)) != std::string::npos) {
        value.replace(pos, 2, arg);
        pos += arg.size();
    }
}

void replace_arg(std::vector<std::string> &values, const std::string &arg)
{
    for (auto &value : values) {
        replace_arg(value, arg);
    }
}

void expand_template(ServiceSpec &spec, const std::string &arg)
{
    replace_arg(spec.description, arg);
    replace_arg(spec.exec_start, arg);
    replace_arg(spec.exec_start_pre, arg);
    replace_arg(spec.exec_start_post, arg);
    replace_arg(spec.exec_stop, arg);
    replace_arg(spec.exec_stop_post, arg);
    replace_arg(spec.exec_reload, arg);
    replace_arg(spec.working_dir, arg);
    replace_arg(spec.user, arg);
    replace_arg(spec.group, arg);
    replace_arg(spec.env_files, arg);
    for (auto &entry : spec.env) {
        replace_arg(entry.second, arg);
    }
    replace_arg(spec.requires_names, arg);
    replace_arg(spec.requires_mounts_for, arg);
    replace_arg(spec.wants_names, arg);
    replace_arg(spec.milestones_names, arg);
    replace_arg(spec.prepared_names, arg);
    replace_arg(spec.after_names, arg);
    replace_arg(spec.before_names, arg);
    replace_arg(spec.cgroup_path, arg);
    replace_arg(spec.pid_file, arg);
    replace_arg(spec.logfile, arg);
    replace_arg(spec.log_to, arg);
    replace_arg(spec.ready_pipe_var, arg);
    replace_arg(spec.chain_to, arg);
    replace_arg(spec.consumer_of, arg);
    replace_arg(spec.install_wanted_by, arg);
}

}  // namespace

Manager::Manager(faro_loop *loop, std::string units_dir, std::string log_dir,
                 std::string state_dir)
    : loop_(loop), units_dir_(std::move(units_dir)), log_dir_(std::move(log_dir)),
      state_dir_(std::move(state_dir)), boot_ns_(faro_now_ns())
{
    for (char **e = environ; e != nullptr && *e != nullptr; e++) {
        std::string item = *e;
        size_t eq = item.find('=');

        if (eq != std::string::npos) {
            detail::env_set(env_, item.substr(0, eq), item.substr(eq + 1));
        }
    }
    bool has_path = false;

    for (const auto &kv : env_) {
        if (kv.first == "PATH") {
            has_path = true;
            break;
        }
    }
    if (!has_path) {
        env_.emplace_back("PATH", FARO_DEFAULT_PATH);
    }
}

Manager::~Manager() = default;

void Manager::note(const char *level, const std::string &msg)
{
    (void)level;
    (void)fprintf(stderr, "faro: %s\n", msg.c_str());
}


namespace {

bool timer_file_ok(const UnitFile &file, std::string &err)
{
    if (file.kind != UnitKind::Timer) {
        return true;
    }
    for (const std::string &cal : file.timer.on_calendar) {
        if (!timer_calendar_valid(cal, err)) {
            return false;
        }
    }
    return true;
}

}  // namespace

int Manager::index_of_id(uint64_t id) const
{
    if (id == 0) {
        return -1;
    }
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int Manager::index_of_key(const std::string &key) const
{
    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].key == key) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int Manager::index_of(const std::string &name) const
{
    int exact = index_of_key(name);

    if (exact >= 0) {
        return exact;
    }
    /* An explicit suffix names one unit kind.  Only a suffix-less name may
     * fall back to another kind, e.g. "worker" -> worker.service. */
    for (const char *suffix : {".timer", ".socket", ".service", ".target", ".mount", ".swap"}) {
        size_t n = std::strlen(suffix);

        if (name.size() > n && name.compare(name.size() - n, n, suffix) == 0) {
            return -1;
        }
    }
    std::string norm = strip_unit_suffix(name);
    int service = -1;
    int timer = -1;
    int sock = -1;
    int target = -1;
    int mount = -1;
    int swap = -1;

    for (size_t i = 0; i < units_.size(); i++) {
        if (units_[i].file.name != norm) {
            continue;
        }
        switch (units_[i].file.kind) {
        case UnitKind::Swap:
            if (swap < 0) {
                swap = static_cast<int>(i);
            }
            break;
        case UnitKind::Mount:
            if (mount < 0) {
                mount = static_cast<int>(i);
            }
            break;
        case UnitKind::Timer:
            if (timer < 0) {
                timer = static_cast<int>(i);
            }
            break;
        case UnitKind::Socket:
            if (sock < 0) {
                sock = static_cast<int>(i);
            }
            break;
        case UnitKind::Target:
            if (target < 0) {
                target = static_cast<int>(i);
            }
            break;
        case UnitKind::Service:
            if (service < 0) {
                service = static_cast<int>(i);
            }
            break;
        }
    }
    if (service >= 0) {
        return service;
    }
    if (sock >= 0) {
        return sock;
    }
    if (target >= 0) {
        return target;
    }
    if (mount >= 0) {
        return mount;
    }
    if (swap >= 0) {
        return swap;
    }
    return timer;
}

int Manager::ensure_instance(const std::string &name, std::string &err)
{
    if (index_of(name) >= 0) {
        return 0;
    }
    return instantiate(name, err);
}

int Manager::template_instance_file(const std::string &name, UnitFile &tmpl,
                                    std::string &err)
{
    std::string norm = strip_unit_suffix(name);
    size_t at = norm.rfind('@');

    /* The instance name is a unit name, not a path.  Reject separators and
     * dot components before the base is joined into the units directory. */
    if (norm.find('/') != std::string::npos ||
        norm.find('\0') != std::string::npos || norm == "." || norm == ".." ||
        at == std::string::npos || at == 0 || at + 1 == norm.size()) {
        err = "invalid template instance name: " + name;
        return -1;
    }
    std::string base = norm.substr(0, at);
    std::string arg = norm.substr(at + 1);

    /* Template arguments are identifiers, not shell fragments.  They are
     * substituted into command and environment strings textually, so a value
     * containing '$', quotes, backslashes or shell metacharacters could change
     * the meaning of an exec line.  Keep the accepted set deliberately small. */
    if (!valid_template_argument(arg)) {
        err = "invalid template instance argument: " + name;
        return -1;
    }
    std::error_code ec;
    std::string path;

    for (const std::string &candidate :
         {units_dir_ + "/" + base + ".service", units_dir_ + "/" + base}) {
        if (std::filesystem::is_regular_file(candidate, ec)) {
            path = candidate;
            break;
        }
        ec.clear();
    }
    if (path.empty()) {
        return fail(OperationError::NotFound, "template not found: " + base, err);
    }
    tmpl = parse_unit_file(path);
    if (!tmpl.ok() || tmpl.kind != UnitKind::Service) {
        err = "template is not a valid service: " + base;
        return -1;
    }
    expand_template(tmpl.spec, arg);
    tmpl.name = norm;
    tmpl.spec.name = norm;
    tmpl.path = path;
    tmpl.diags.clear();
    return 0;
}

bool Manager::reload_graph_preflight(const std::vector<std::string> &paths,
                                     std::string &err)
{
    struct Node {
        std::string key;
        UnitFile file;
        bool active = false;
    };

    std::vector<Node> nodes;
    std::map<std::string, int> by_key;
    std::set<std::string> live_active;

    for (const auto &u : units_) {
        if (u.svc.state != FARO_STOPPED) {
            live_active.insert(u.key);
        }
    }
    auto add_node = [&](const std::string &key, UnitFile file, bool active) {
        if (key.empty() || by_key.count(key) != 0) {
            return;
        }
        by_key[key] = static_cast<int>(nodes.size());
        nodes.push_back(Node{key, std::move(file), active});
    };

    /* Mirror the file set reload will publish. */
    for (const auto &path : paths) {
        std::string base = base_name(path);
        if (is_masked(base)) {
            continue;
        }
        UnitFile file = parse_unit_file(path);
        if (!file.ok()) {
            continue;
        }
        std::string timer_err;
        if (!timer_file_ok(file, timer_err)) {
            continue;
        }
        std::string key = file.name + kind_suffix(file.kind);
        add_node(key, std::move(file), live_active.count(key) != 0);
    }

    /* Active instances and units whose file vanished are kept by reload even
     * when they are not represented by an on-disk file. */
    for (const auto &u : units_) {
        if (u.svc.state == FARO_STOPPED || by_key.count(u.key) != 0) {
            continue;
        }
        bool template_instance =
            u.file.name.find('@') != std::string::npos &&
            strip_unit_suffix(base_name(u.file.path)) != u.file.name;
        if (template_instance) {
            UnitFile incoming;
            std::string template_err;
            if (template_instance_file(u.file.name, incoming, template_err) == 0) {
                add_node(u.key, std::move(incoming), true);
                continue;
            }
        }
        UnitFile copy = u.file;
        add_node(u.key, std::move(copy), true);
    }

    /* Instances recursively created by an active unit are part of the graph
     * reload will resolve.  Include them before looking for a hard cycle. */
    std::deque<int> queue;
    for (size_t i = 0; i < nodes.size(); i++) {
        if (nodes[i].active) {
            queue.push_back(static_cast<int>(i));
        }
    }
    while (!queue.empty()) {
        int idx = queue.front();
        queue.pop_front();
        const UnitFile &file = nodes[static_cast<size_t>(idx)].file;
        const std::vector<std::string> *lists[] = {
            &file.spec.requires_names,   &file.spec.wants_names,
            &file.spec.milestones_names, &file.spec.after_names,
            &file.spec.before_names,     &file.spec.prepared_names,
        };
        for (const auto *names : lists) {
            for (const auto &name : *names) {
                std::string norm = strip_unit_suffix(name);
                if (norm.find('@') == std::string::npos ||
                    norm.find('$') != std::string::npos) {
                    continue;
                }
                std::string key = norm + ".service";
                if (by_key.count(key) != 0) {
                    continue;
                }
                UnitFile instance;
                std::string instance_err;
                if (template_instance_file(norm, instance, instance_err) != 0) {
                    continue;
                }
                std::string instance_key = instance.name + kind_suffix(instance.kind);
                if (by_key.count(instance_key) != 0) {
                    continue;
                }
                by_key[instance_key] = static_cast<int>(nodes.size());
                nodes.push_back(Node{instance_key, std::move(instance), false});
                queue.push_back(static_cast<int>(nodes.size()) - 1);
            }
        }
    }

    auto resolve_name = [&](const std::string &name) -> int {
        auto exact = by_key.find(name);
        if (exact != by_key.end()) {
            return exact->second;
        }
        for (const char *suffix : {".timer", ".socket", ".service", ".target", ".mount", ".swap"}) {
            size_t n = std::strlen(suffix);
            if (name.size() > n && name.compare(name.size() - n, n, suffix) == 0) {
                return -1;
            }
        }
        std::string norm = strip_unit_suffix(name);
        int service = -1, socket = -1, target = -1, mount = -1, swap = -1, timer = -1;
        for (size_t i = 0; i < nodes.size(); i++) {
            if (nodes[i].file.name != norm) {
                continue;
            }
            switch (nodes[i].file.kind) {
            case UnitKind::Swap:    if (swap < 0) swap = static_cast<int>(i); break;
            case UnitKind::Mount:   if (mount < 0) mount = static_cast<int>(i); break;
            case UnitKind::Timer:   if (timer < 0) timer = static_cast<int>(i); break;
            case UnitKind::Socket:  if (socket < 0) socket = static_cast<int>(i); break;
            case UnitKind::Target:  if (target < 0) target = static_cast<int>(i); break;
            case UnitKind::Service: if (service < 0) service = static_cast<int>(i); break;
            }
        }
        if (service >= 0) return service;
        if (socket >= 0) return socket;
        if (target >= 0) return target;
        if (mount >= 0) return mount;
        if (swap >= 0) return swap;
        return timer;
    };

    std::vector<int> state(nodes.size(), 0);
    std::vector<int> stack;
    std::function<bool(int)> visit = [&](int v) {
        state[static_cast<size_t>(v)] = 1;
        stack.push_back(v);
        const UnitFile &file = nodes[static_cast<size_t>(v)].file;
        for (const auto *names : {&file.spec.requires_names,
                                  &file.spec.milestones_names}) {
            for (const auto &name : *names) {
                int dep = resolve_name(name);
                if (dep < 0) {
                    continue;
                }
                if (dep == v) {
                    err = "hard dependency cycle: " + nodes[static_cast<size_t>(v)].key +
                          " -> " + nodes[static_cast<size_t>(v)].key;
                    return true;
                }
                if (state[static_cast<size_t>(dep)] == 1) {
                    size_t pos = 0;
                    while (pos < stack.size() && stack[pos] != dep) {
                        pos++;
                    }
                    err = "hard dependency cycle: ";
                    for (size_t p = pos; p < stack.size(); p++) {
                        err += nodes[static_cast<size_t>(stack[p])].key + " -> ";
                    }
                    err += nodes[static_cast<size_t>(dep)].key;
                    return true;
                }
                if (state[static_cast<size_t>(dep)] == 0 && visit(dep)) {
                    return true;
                }
            }
        }
        state[static_cast<size_t>(v)] = 2;
        stack.pop_back();
        return false;
    };
    for (size_t i = 0; i < nodes.size(); i++) {
        if (state[i] == 0 && visit(static_cast<int>(i))) {
            return false;
        }
    }
    return true;
}

int Manager::instantiate(const std::string &name, std::string &err)
{
    operation_error_ = OperationError::Generic;
    if (index_of(name) >= 0) {
        return 0;
    }
    std::string norm = strip_unit_suffix(name);
    size_t at = norm.rfind('@');

    if (norm.find('/') != std::string::npos ||
        norm.find('\0') != std::string::npos || norm == "." || norm == ".." ||
        at == std::string::npos || at == 0 || at + 1 == norm.size()) {
        err = "invalid template instance name: " + name;
        return -1;
    }
    if (std::find(instantiate_stack_.begin(), instantiate_stack_.end(), norm) !=
        instantiate_stack_.end()) {
        err = "template instantiation cycle: " + norm;
        return -1;
    }
    if (is_masked(norm + ".service")) {
        err = "unit is masked: " + norm;
        return -1;
    }
    UnitFile tmpl;
    if (template_instance_file(norm, tmpl, err) != 0) {
        return -1;
    }
    size_t start_size = units_.size();
    Unit u;
    u.id = next_id_++;
    u.key = norm + ".service";
    u.file = std::move(tmpl);
    faro_service_init(&u.svc, u.file.name.c_str(),
                      u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                      : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                      : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                               : FARO_TYPE_PROCESS);
    u.log_path = u.file.spec.logfile.empty()
                    ? log_dir_ + "/" + norm + ".log"
                    : u.file.spec.logfile;

    /* Resolve every parameterised dependency before publishing this unit so a
     * failed instantiation does not leave a half-built graph behind. */
    instantiate_stack_.push_back(norm);
    bool deps_ok = true;
    const std::vector<std::string> *dep_lists[] = {
        &u.file.spec.requires_names,   &u.file.spec.wants_names,
        &u.file.spec.milestones_names, &u.file.spec.after_names,
        &u.file.spec.before_names,     &u.file.spec.prepared_names,
    };
    for (const auto *names : dep_lists) {
        for (const auto &dep_name : *names) {
            if (index_of(dep_name) < 0 &&
                dep_name.find('@') != std::string::npos &&
                instantiate(dep_name, err) != 0) {
                deps_ok = false;
            }
        }
    }
    instantiate_stack_.pop_back();
    std::string ignored;
    if (!deps_ok) {
        units_.resize(start_size);
        /* Nested attempts may have left Before= edges pointing at the units
         * that were just rolled back.  Rebuild the graph so no stale indices
         * survive the failed request. */
        resolve_deps(ignored);
        resolve_log_targets();
        return -1;
    }
    units_.push_back(std::move(u));

    resolve_deps(ignored);
    resolve_log_targets();
    std::string cycle;
    if (!hard_dependency_cycle(cycle)) {
        units_.resize(start_size);
        resolve_deps(ignored);
        resolve_log_targets();
        err = cycle;
        return -1;
    }
    refresh_pin_propagation();
    return 0;
}

bool Manager::load(std::string &err)
{
    std::error_code ec;
    std::vector<std::string> paths = detail::collect_units(units_dir_, ec);

    if (ec) {
        err = "cannot read units directory " + units_dir_ + ": " + ec.message();
        return false;
    }

    for (const auto &path : paths) {
        if (is_masked(base_name(path))) {
            note("INFO", "unit masked, not loading: " + base_name(path));
            continue;
        }
        UnitFile file = parse_unit_file(path);

        for (const auto &d : file.diags) {
            std::string text = std::string(severity_name(d.sev)) + " " + d.code;

            if (d.line > 0) {
                text += " (" + base_name(path) + ":" + std::to_string(d.line) + ")";
            }
            if (!d.key.empty()) {
                text += " [" + d.key + "]";
            }
            text += ": " + d.message;
            note(d.sev == Severity::Error ? "ERR" : "WARN", text);
        }
        if (!file.ok()) {
            note("ERR", "skipping invalid unit " + base_name(path));
            continue;
        }
        std::string timer_err;

        if (!timer_file_ok(file, timer_err)) {
            note("ERR", "skipping invalid timer " + base_name(path) + ": " + timer_err);
            continue;
        }

        std::string key = file.name + kind_suffix(file.kind);
        bool dup = false;

        for (const auto &existing : units_) {
            if (existing.key == key) {
                dup = true;
            }
        }
        if (dup) {
            note("ERR", "duplicate unit definition: " + key);
            continue;
        }
        Unit u;
        u.id = next_id_++;
        u.key = key;
        u.file = std::move(file);
        faro_service_init(&u.svc, u.file.name.c_str(),
                          u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                          : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                          : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                   : FARO_TYPE_PROCESS);
        u.log_path = u.file.spec.logfile.empty()
                        ? log_dir_ + "/" +
                              (u.file.kind == UnitKind::Timer ? u.key : u.file.name) + ".log"
                        : u.file.spec.logfile;
        units_.push_back(std::move(u));
    }

    resolve_deps(err);
    if (!hard_dependency_cycle(err)) {
        return false;
    }
    resolve_log_targets();
    return true;
}

bool Manager::boot_transaction_failed(std::string &reason) const
{
    if (boot_failure_.empty()) {
        return false;
    }
    reason = boot_failure_;
    return true;
}

int Manager::fail(OperationError kind, const std::string &message,
                  std::string &err)
{
    operation_error_ = kind;
    err = message;
    return -1;
}

std::string Manager::unit_identity_error(const Unit &old,
                                       const UnitFile &incoming) const
{
    if (old.file.spec.type != incoming.spec.type) {
        return std::string("cannot change Type=");
    }
    if (old.file.spec.pid_file != incoming.spec.pid_file) {
        return std::string("cannot change PIDFile=");
    }
    if (old.file.spec.runs_on_console != incoming.spec.runs_on_console ||
        old.file.spec.starts_on_console != incoming.spec.starts_on_console ||
        old.file.spec.shares_console != incoming.spec.shares_console) {
        return std::string("cannot change console flags");
    }
    return std::string();
}

int Manager::reload_one_unit(const std::string &name, std::string &err)
{
    operation_error_ = OperationError::Generic;
    if (index_of(name) < 0 && name.find('@') != std::string::npos) {
        return ensure_instance(name, err);
    }
    int idx = index_of(name);

    if (idx < 0) {
        /* dinit loads an unloaded service when asked to reload it. */
        std::error_code ec;
        std::vector<std::string> paths = detail::collect_units(units_dir_, ec);
        std::string norm = strip_unit_suffix(name);
        std::string selected;

        if (ec) {
            err = "cannot read units directory " + units_dir_ + ": " + ec.message();
            return -1;
        }
        for (const auto &path : paths) {
            if (strip_unit_suffix(base_name(path)) != norm || is_masked(base_name(path))) {
                continue;
            }
            if (selected.empty() || base_name(path) == name) {
                selected = path;
            }
        }
        if (selected.empty()) {
            return fail(OperationError::NotFound, "unit not found: " + name, err);
        }
        UnitFile file = parse_unit_file(selected);
        if (!file.ok()) {
            err = "invalid unit file: " + base_name(selected);
            return -1;
        }
        std::string timer_err;
        if (file.kind == UnitKind::Timer && !timer_file_ok(file, timer_err)) {
            err = "invalid timer " + base_name(selected) + ": " + timer_err;
            return -1;
        }
        Unit u;
        u.id = next_id_++;
        u.key = file.name + kind_suffix(file.kind);
        u.file = std::move(file);
        faro_service_init(&u.svc, u.file.name.c_str(),
                          u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                          : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                          : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                   : FARO_TYPE_PROCESS);
        u.log_path = u.file.spec.logfile.empty()
                        ? log_dir_ + "/" +
                              (u.file.kind == UnitKind::Timer ? u.key : u.file.name) + ".log"
                        : u.file.spec.logfile;
        size_t size_before = units_.size();
        units_.push_back(std::move(u));
        std::vector<std::string> dep_names;
        for (const auto *names : {&units_.back().file.spec.requires_names,
                                  &units_.back().file.spec.wants_names,
                                  &units_.back().file.spec.milestones_names,
                                  &units_.back().file.spec.after_names,
                                  &units_.back().file.spec.before_names,
                                  &units_.back().file.spec.prepared_names}) {
            for (const auto &dep : *names) {
                dep_names.push_back(dep);
            }
        }
        std::string inst_err;
        for (const auto &dep : dep_names) {
            if (dep.find('@') != std::string::npos &&
                ensure_instance(dep, inst_err) != 0) {
                std::string saved = inst_err;
                units_.resize(size_before);
                resolve_deps(inst_err);
                err = saved;
                return -1;
            }
        }
        std::string ignored;
        resolve_deps(ignored);
        std::string cycle;
        if (!hard_dependency_cycle(cycle)) {
            units_.resize(size_before);
            resolve_deps(ignored);
            err = "reload refused: " + cycle;
            return -1;
        }
        resolve_log_targets();
        return 0;
    }

    Unit &u = units_[static_cast<size_t>(idx)];
    UnitFile incoming;
    bool template_instance =
        u.file.name.find('@') != std::string::npos &&
        strip_unit_suffix(base_name(u.file.path)) != u.file.name;

    if (template_instance) {
        if (template_instance_file(u.file.name, incoming, err) != 0) {
            return -1;
        }
    } else {
        if (u.file.path.empty() || !std::filesystem::is_regular_file(u.file.path)) {
            return fail(OperationError::NotFound, "unit file not found: " + name, err);
        }
        incoming = parse_unit_file(u.file.path);
        if (!incoming.ok()) {
            err = "invalid unit file: " + base_name(u.file.path);
            return -1;
        }
    }
    std::string timer_err;
    if (incoming.kind == UnitKind::Timer && !timer_file_ok(incoming, timer_err)) {
        err = "invalid timer " + name + ": " + timer_err;
        return -1;
    }
    if (u.svc.state != FARO_STOPPED) {
        std::string identity = unit_identity_error(u, incoming);
        if (!identity.empty()) {
            err = "reload refused: " + identity + " while running: " + u.key;
            return -1;
        }
    }

    UnitFile old_file = u.file;
    std::string old_log = u.log_path;
    int old_type = static_cast<int>(u.svc.type);
    bool old_completed = u.completed_one_shot;
    bool old_triggered = u.triggered;
    bool type_changed = old_file.spec.type != incoming.spec.type;

    u.file = std::move(incoming);
    u.log_path = u.file.spec.logfile.empty()
                    ? log_dir_ + "/" +
                          (u.file.kind == UnitKind::Timer ? u.key : u.file.name) + ".log"
                    : u.file.spec.logfile;
    if (type_changed) {
        u.svc.type = u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                  : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                  : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                           : FARO_TYPE_PROCESS;
        u.completed_one_shot = false;
        u.triggered = false;
    }
    std::string ignored;
    size_t size_before_deps = units_.size();
    std::vector<std::string> dep_names;
    for (const auto *names : {&u.file.spec.requires_names,
                              &u.file.spec.wants_names,
                              &u.file.spec.milestones_names,
                              &u.file.spec.after_names,
                              &u.file.spec.before_names,
                              &u.file.spec.prepared_names}) {
        for (const auto &dep : *names) {
            dep_names.push_back(dep);
        }
    }
    std::string inst_err;
    for (const auto &dep : dep_names) {
        if (dep.find('@') != std::string::npos &&
            ensure_instance(dep, inst_err) != 0) {
            Unit &self = units_[static_cast<size_t>(idx)];
            self.file = std::move(old_file);
            self.log_path = old_log;
            self.svc.type = static_cast<faro_type>(old_type);
            self.completed_one_shot = old_completed;
            self.triggered = old_triggered;
            units_.resize(size_before_deps);
            resolve_deps(ignored);
            resolve_log_targets();
            err = inst_err;
            return -1;
        }
    }
    /* ensure_instance() appends units, so the earlier reference may have
     * been invalidated by vector growth. */
    Unit &self = units_[static_cast<size_t>(idx)];
    resolve_deps(ignored);
    if (!self.missing_reqs.empty()) {
        std::string missing;
        for (const auto &dep : self.missing_reqs) {
            if (!missing.empty()) {
                missing += ", ";
            }
            missing += dep;
        }
        self.file = std::move(old_file);
        self.log_path = old_log;
        self.svc.type = static_cast<faro_type>(old_type);
        self.completed_one_shot = old_completed;
        self.triggered = old_triggered;
        units_.resize(size_before_deps);
        resolve_deps(ignored);
        resolve_log_targets();
        err = "reload refused: missing required dependency: " + missing;
        return -1;
    }
    std::string cycle;
    if (!hard_dependency_cycle(cycle)) {
        self.file = std::move(old_file);
        self.log_path = old_log;
        self.svc.type = static_cast<faro_type>(old_type);
        self.completed_one_shot = old_completed;
        self.triggered = old_triggered;
        units_.resize(size_before_deps);
        resolve_deps(ignored);
        resolve_log_targets();
        err = "reload refused: " + cycle;
        return -1;
    }
    if (self.file.kind == UnitKind::Timer) {
        if (self.timer_id >= 0) {
            detail::TimerTag *tag = static_cast<detail::TimerTag *>(
                faro_loop_cancel_timer(loop_, self.timer_id));
            delete tag;
            self.timer_id = -1;
        }
        self.timer_next_ns = 0;
        self.timer_next_wall = 0;
        if (self.svc.state == FARO_STARTED) {
            arm_timer(idx);
        }
    }
    resolve_log_targets();
    return 0;
}

bool Manager::reload(std::string &err)
{
    std::error_code ec;
    std::vector<std::string> paths = detail::collect_units(units_dir_, ec);

    if (ec) {
        err = "cannot read units directory " + units_dir_ + ": " + ec.message();
        return false;
    }


    /* dinit refuses a reload that would change identity-bearing settings on a
     * running service, and leaves the service untouched.  Validate before
     * moving the old unit table so a rejected reload is atomic. */
    for (const auto &path : paths) {
        if (is_masked(base_name(path))) {
            continue;
        }
        UnitFile incoming = parse_unit_file(path);

        if (!incoming.ok()) {
            continue;
        }
        std::string key = incoming.name + kind_suffix(incoming.kind);
        auto old_it = std::find_if(units_.begin(), units_.end(),
                                   [&](const Unit &o) { return o.key == key; });

        if (old_it == units_.end() || old_it->svc.state == FARO_STOPPED) {
            continue;
        }
        std::string identity = unit_identity_error(*old_it, incoming);
        if (!identity.empty()) {
            err = "reload refused: " + identity + " while running: " + key;
            return false;
        }
    }

    /* Running template instances are backed by their template, not by a
     * service file of their own.  Re-expand the current template and apply the
     * same identity check before the table is replaced. */
    for (const auto &old : units_) {
        if (old.svc.state == FARO_STOPPED || old.file.name.find('@') == std::string::npos) {
            continue;
        }
        std::string disk = base_name(old.file.path);
        if (strip_unit_suffix(disk) == old.file.name) {
            continue;
        }
        UnitFile incoming;
        std::string template_err;
        if (template_instance_file(old.file.name, incoming, template_err) != 0) {
            continue;
        }
        std::string identity = unit_identity_error(old, incoming);
        if (!identity.empty()) {
            err = "reload refused: " + identity + " while running: " + old.key;
            return false;
        }
    }

    /* Validate the complete post-reload graph before moving any live unit
     * state.  A hard cycle is a load error in dinit; reload must leave the
     * old unit table untouched instead of tearing down a working graph. */
    std::string graph_err;
    if (!reload_graph_preflight(paths, graph_err)) {
        err = "reload refused: " + graph_err;
        return false;
    }

    std::vector<Unit> old = std::move(units_);
    std::vector<std::string> old_keys;
    for (auto &u : old) {
        old_keys.push_back(u.key);
    }
    units_.clear();

    for (const auto &path : paths) {
        if (is_masked(base_name(path))) {
            note("INFO", "unit masked, not loading: " + base_name(path));
            continue;
        }
        UnitFile file = parse_unit_file(path);

        for (const auto &d : file.diags) {
            if (d.sev == Severity::Error) {
                note("ERR", std::string(d.code) + ": " + d.message + " (" + base_name(path) + ")");
            }
        }
        if (!file.ok()) {
            note("ERR", "skipping invalid unit " + base_name(path));
            continue;
        }
        std::string timer_err;

        if (!timer_file_ok(file, timer_err)) {
            note("ERR", "skipping invalid timer " + base_name(path) + ": " + timer_err);
            continue;
        }

        Unit u;
        u.key = file.name + kind_suffix(file.kind);
        auto it = std::find_if(old.begin(), old.end(), [&](const Unit &o) {
            return o.key == file.name + kind_suffix(file.kind);
        });
        std::string previous_type;

        if (it != old.end()) {
            u = *it;
            /* The descriptor is now owned by the reloaded unit. */
            it->main_pidfd = -1;
            previous_type = type_name(it->file.spec.type);
            SvcType old_type = it->file.spec.type;
            bool type_changed = old_type != file.spec.type;

            if (u.svc.state != FARO_STOPPED && type_changed) {
                note("WARN", "unit " + file.name + ": Type= change ignored while running");
                file.spec.type = old_type;
                type_changed = false;
            }
            u.file = std::move(file);
            if (type_changed) {
                /* A stopped unit may switch type.  The runtime type and the
                 * one-shot completion marker belong to the old definition;
                 * carrying either across would misclassify the new service. */
                u.svc.type = u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                            : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                            : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                     : FARO_TYPE_PROCESS;
                u.completed_one_shot = false;
                u.triggered = false;
            }
        } else {
            u.file = std::move(file);
            u.id = next_id_++;
            faro_service_init(&u.svc, u.file.name.c_str(),
                              u.file.spec.type == SvcType::Scripted ? FARO_TYPE_SCRIPTED
                              : u.file.spec.type == SvcType::BgProcess ? FARO_TYPE_BGPROCESS
                              : u.file.spec.type == SvcType::Triggered ? FARO_TYPE_TRIGGERED
                                                                       : FARO_TYPE_PROCESS);
        }
        if (u.completed_one_shot &&
            (u.file.spec.type != SvcType::Scripted || u.file.spec.remain_after_exit)) {
            u.completed_one_shot = false;
        }
        (void)previous_type;
        u.log_path = u.file.spec.logfile.empty()
                        ? log_dir_ + "/" +
                              (u.file.kind == UnitKind::Timer ? u.key : u.file.name) + ".log"
                        : u.file.spec.logfile;
        units_.push_back(std::move(u));
    }

    for (size_t oi = 0; oi < old.size(); oi++) {
        auto &o = old[oi];

        bool template_instance =
            o.file.name.find('@') != std::string::npos &&
            strip_unit_suffix(base_name(o.file.path)) != o.file.name;
        if (template_instance && o.svc.state != FARO_STOPPED &&
            index_of_key(o.key) < 0) {
            UnitFile incoming;
            std::string template_err;

            if (template_instance_file(o.file.name, incoming, template_err) == 0) {
                std::string name = o.file.name;
                o.file = std::move(incoming);
                o.log_path = o.file.spec.logfile.empty()
                                 ? log_dir_ + "/" + name + ".log"
                                 : o.file.spec.logfile;
                units_.push_back(std::move(o));
                continue;
            }
            note("WARN", "unit " + o.key + ": keeping old definition: " +
                             template_err);
        }

        bool unreaped_child = false;

        for (const auto &child : children_) {
            if (child.second.unit == static_cast<int>(oi)) {
                unreaped_child = true;
                break;
            }
        }
        /* A timed-out mount can be STOPPED while its helper is still alive
         * (mount_orphan).  Dropping that unit would orphan the helper and the
         * late mount cleanup path.  Keep any unit with an in-flight helper or
         * a child that has not been reaped yet. */
        if ((o.svc.state != FARO_STOPPED || o.mount_pid > 0 || o.mount_orphan ||
             o.generated || unreaped_child) &&
            index_of_key(o.key) < 0) {
            note("WARN", "unit " + o.key +
                             ": unit file disappeared while active, keeping state");
            units_.push_back(std::move(o));
        } else {
            if (o.main_pidfd >= 0) {
                (void)close(o.main_pidfd);
                o.main_pidfd = -1;
            }
            if (o.restart_timer >= 0) {
                /* This stopped unit is being dropped; its pending restart timer
                 * would otherwise keep a slot and a manager pointer alive. */
                detail::TimerTag *tag = static_cast<detail::TimerTag *>(
                    faro_loop_cancel_timer(loop_, o.restart_timer));

                delete tag;
                o.restart_timer = -1;
            }
        }
    }

    /* Children and timers reference unit indices; remap or drop them. */
    for (auto it = children_.begin(); it != children_.end();) {
        if (it->second.unit >= 0 && it->second.unit < static_cast<int>(old_keys.size())) {
            int idx = index_of_key(old_keys[static_cast<size_t>(it->second.unit)]);

            if (idx >= 0) {
                it->second.unit = idx;
                ++it;
                continue;
            }
        }
        it = children_.erase(it);
    }
    std::vector<int> rearm_timer_indexes;

    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        bool keep_restart_timer = u.restart_pending;
        uint64_t restart_deadline = u.restart_deadline_ns;

        if (u.restart_timer >= 0) {
            detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.restart_timer));

            delete tag;
            u.restart_timer = -1;
        }
        if (keep_restart_timer) {
            /* reload must not strand a failure-policy retry that is already
             * waiting for its delay. */
            uint64_t now = faro_now_ns();

            arm_restart_at(static_cast<int>(i),
                           restart_deadline > now ? restart_deadline : now);
        }
        bool keep_stop_timer = u.svc.state == FARO_STOPPING;
        uint64_t stop_deadline = u.stop_deadline_ns;

        if (u.stop_timer >= 0) {
            detail::TimerTag *tag = static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.stop_timer));

            delete tag;
            u.stop_timer = -1;
        }
        if (keep_stop_timer) {
            /* reload rebuilds the unit table but must not remove the only
             * timeout that can escalate a process ignoring its stop signal. */
            uint64_t now = faro_now_ns();

            arm_stop_timer(static_cast<int>(i),
                           stop_deadline > now ? stop_deadline - now : 0);
        }
        /* Timer files are replaced above; an armed timer_id still points at
         * the old schedule.  Cancel every one, then rearm active timers after
         * dependency resolution so the new OnCalendar/OnBootSec takes effect
         * immediately instead of after the old deadline fires. */
        bool rearm_timer = u.file.kind == UnitKind::Timer &&
                           u.svc.state == FARO_STARTED;

        if (u.timer_id >= 0) {
            detail::TimerTag *tag =
                static_cast<detail::TimerTag *>(faro_loop_cancel_timer(loop_, u.timer_id));

            delete tag;
            u.timer_id = -1;
        }
        u.timer_next_ns = 0;
        u.timer_next_wall = 0;
        if (rearm_timer) {
            rearm_timer_indexes.push_back(static_cast<int>(i));
        }
    }

    /* An active instance may depend on another parameterised instance that
     * was dropped while stopped.  Recreate those dependencies before the
     * graph is rebuilt from names. */
    std::vector<std::string> instance_deps;
    for (const auto &u : units_) {
        /* Any active unit can name an instance, not only a template instance
         * itself.  A stopped instance referenced only through After=/Before=/
         * prepared-by would otherwise disappear during the rebuild. */
        if (u.svc.state == FARO_STOPPED) {
            continue;
        }
        for (const auto *names : {&u.file.spec.requires_names,
                                  &u.file.spec.wants_names,
                                  &u.file.spec.milestones_names,
                                  &u.file.spec.after_names,
                                  &u.file.spec.before_names,
                                  &u.file.spec.prepared_names}) {
            for (const auto &name : *names) {
                if (name.find('@') != std::string::npos &&
                    name.find('$') == std::string::npos) {
                    instance_deps.push_back(name);
                }
            }
        }
    }
    for (const auto &name : instance_deps) {
        if (index_of(name) < 0) {
            std::string instance_err;
            (void)ensure_instance(name, instance_err);
        }
    }

    resolve_deps(err);
    for (int idx : rearm_timer_indexes) {
        if (idx >= 0 && idx < static_cast<int>(units_.size())) {
            Unit &u = units_[static_cast<size_t>(idx)];

            if (u.file.kind == UnitKind::Timer && u.svc.state == FARO_STARTED) {
                arm_timer(idx);
            }
        }
    }
    resolve_log_targets();
    if (!fstab_path_.empty()) {
        reloading_ = true;
        (void)load_fstab(fstab_path_, err);
        reloading_ = false;
    }
    note("INFO", "reload complete: " + std::to_string(units_.size()) +
                     " unit(s); new fstab mounts are loaded but not started");
    return true;
}

bool Manager::load_environment(const std::string &path, std::string &err)
{
    std::ifstream in(path);
    std::string line;

    if (!in) {
        note("INFO", "no environment file at " + path + ", using inherited environment");
        return true;
    }

    int line_no = 0;
    while (std::getline(in, line)) {
        line_no++;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line == "!clear") {
            env_.clear();
            continue;
        }
        if (line == "!import") {
            for (char **e = environ; e != nullptr && *e != nullptr; e++) {
                std::string item = *e;
                size_t eq = item.find('=');

                if (eq != std::string::npos) {
                    set_env(item.substr(0, eq), item.substr(eq + 1));
                }
            }
            continue;
        }
        if (line.compare(0, 7, "!unset ") == 0) {
            unset_env(line.substr(7));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            err = path + ":" + std::to_string(line_no) + ": expected NAME=value";
            return false;
        }
        set_env(line.substr(0, eq), line.substr(eq + 1));
    }
    return true;
}

void Manager::resolve_log_targets()
{
    for (size_t i = 0; i < units_.size(); ++i) {
        Unit &u = units_[i];

        if (u.file.spec.log_to.empty()) {
            continue;
        }

        std::string name = u.file.spec.log_to;
        int target = index_of(name);
        size_t hops = 0;

        while (target >= 0 && !units_[static_cast<size_t>(target)].file.spec.log_to.empty() &&
               hops++ < units_.size()) {
            name = units_[static_cast<size_t>(target)].file.spec.log_to;
            target = index_of(name);
        }

        if (target >= 0 && target != static_cast<int>(i) &&
            hops <= units_.size()) {
            u.log_path = units_[static_cast<size_t>(target)].log_path;
        } else {
            note("W", "faro-log-to: cannot resolve " + u.file.spec.log_to +
                          " for " + u.file.name + "; keeping own log");
        }
    }
}


bool Manager::hard_dependency_cycle(std::string &err) const
{
    std::vector<int> state(units_.size(), 0);
    std::vector<int> stack;
    std::function<bool(int)> visit = [&](int v) {
        state[static_cast<size_t>(v)] = 1;
        stack.push_back(v);
        const Unit &u = units_[static_cast<size_t>(v)];
        std::vector<int> deps = u.reqs;

        deps.insert(deps.end(), u.milestones.begin(), u.milestones.end());
        for (int dep : deps) {
            if (dep < 0 || dep >= static_cast<int>(units_.size())) {
                continue;
            }
            if (state[static_cast<size_t>(dep)] == 1) {
                size_t pos = 0;

                while (pos < stack.size() && stack[pos] != dep) {
                    pos++;
                }
                err = "hard dependency cycle: ";
                for (size_t p = pos; p < stack.size(); p++) {
                    err += units_[static_cast<size_t>(stack[p])].key + " -> ";
                }
                err += units_[static_cast<size_t>(dep)].key;
                return true;
            }
            if (state[static_cast<size_t>(dep)] == 0 && visit(dep)) {
                return true;
            }
        }
        state[static_cast<size_t>(v)] = 2;
        stack.pop_back();
        return false;
    };

    for (size_t i = 0; i < units_.size(); i++) {
        if (state[i] == 0 && visit(static_cast<int>(i))) {
            return false;
        }
    }
    return true;
}

void Manager::resolve_deps(std::string &err)
{
    (void)err;
    canonicalize_unit_paths();
    link_mount_parents();
    link_service_mounts_for();
    link_swap_file_mounts();
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        u.reqs.clear();
        u.wants.clear();
        u.milestones.clear();
        u.after.clear();
        u.missing_reqs.clear();

        auto resolve = [&](const std::vector<std::string> &names,
                           std::vector<int> &out, bool hard) {
            for (const auto &n : names) {
                int idx = index_of(n);

                if (idx < 0) {
                    if (hard) {
                        /* A missing hard dependency is a start failure,
                         * not an absent edge.  Keep the diagnostic and a
                         * durable record so every activation path can
                         * refuse to spawn without it. */
                        u.missing_reqs.push_back(n);
                    }
                    note("ERR", "unit " + std::string(u.svc.name) +
                                     ": dependency not found: " + n);
                } else if (idx == static_cast<int>(i) && !hard) {
                    /* Ordering/soft edges to self are meaningless; hard
                     * self edges are retained so cycle detection rejects
                     * them instead of silently dropping the edge. */
                    continue;
                } else {
                    out.push_back(idx);
                }
            }
        };

        resolve(u.file.spec.requires_names, u.reqs, true);
        resolve(u.file.spec.wants_names, u.wants, false);
        resolve(u.file.spec.milestones_names, u.milestones, true);
        resolve(u.file.spec.after_names, u.after, false);
    }

    /* Before= is the reverse of After=: no start dependency, only ordering. */
    for (size_t i = 0; i < units_.size(); i++) {
        Unit &u = units_[i];

        for (const std::string &n : u.file.spec.before_names) {
            int idx = index_of(n);

            if (idx < 0) {
                note("WARN", "unit " + u.key + ": Before= target not found: " + n);
                continue;
            }
            if (idx == static_cast<int>(i)) {
                continue;
            }
            Unit &target = units_[static_cast<size_t>(idx)];

            if (std::find(target.after.begin(), target.after.end(), static_cast<int>(i)) ==
                target.after.end()) {
                target.after.push_back(static_cast<int>(i));
            }
        }
    }
    /* Reload keeps unit objects and their pins; rebuild derived dept pins
     * against the newly resolved hard graph. */
    refresh_pin_propagation();
}


}  // namespace faro
