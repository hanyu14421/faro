// Faro — in-memory unit table and supervisor.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "faro/loop.h"
#include "faro/service.h"
#include "unit/unit.hpp"

namespace faro {

enum class Stage { None = 0, Pre = 1, Main = 2 };

struct Unit {
    UnitFile file;
    faro_service svc{};
    std::vector<int> reqs;
    std::vector<int> wants;
    std::vector<int> after;

    int restart_timer = -1;
    int stop_timer = -1;
    int restart_count = 0;
    bool restart_after_stop = false;
    Stage stage = Stage::None;
    size_t step = 0;

    std::string log_path;
};

class Manager {
public:
    Manager(faro_loop *loop, std::string units_dir, std::string log_dir);
    ~Manager();

    bool load(std::string &err);
    int index_of(const std::string &name) const;
    const std::vector<Unit> &units() const { return units_; }

    int start(const std::string &name, std::string &err);
    int stop(const std::string &name, std::string &err);
    int restart_service(const std::string &name, std::string &err);
    int signal_unit(const std::string &name, int signo, std::string &err);

    void shutdown();
    bool finished() const;
    bool is_shutting_down() const { return shutting_down_; }

    void advance();
    void on_sigchld();
    void handle_child(pid_t pid, int status);

    void handle_restart_timer(int idx);
    void handle_stop_timer(int idx);

    std::string status_json(int idx) const;
    std::string list_json() const;

    void set_pinned(int idx, bool on);

    void set_env(const std::string &name, const std::string &value);
    void unset_env(const std::string &name);

    void note(const char *level, const std::string &msg);

private:
    void resolve_deps(std::string &err);
    int start_unit(int idx);
    int spawn_stage(int idx);
    void stop_unit(int idx);
    void fail_start(int idx, const std::string &why);
    void arm_restart(int idx);
    int find_by_pid(pid_t pid) const;
    int kill_signal_of(const Unit &u) const;

    faro_loop *loop_;
    std::string units_dir_;
    std::string log_dir_;
    std::vector<Unit> units_;
    std::vector<std::pair<std::string, std::string>> env_;
    bool shutting_down_ = false;
};

}  // namespace faro
