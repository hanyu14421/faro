// Faro — internal declarations shared by the manager translation units.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "manager/manager.hpp"

namespace faro {
namespace detail {

struct ReadyTag {
    Manager *mgr = nullptr;
    uint64_t unit_id = 0;
};

struct NotifyTag {
    Manager *mgr = nullptr;
    uint64_t unit_id = 0;
};

struct PollTag {
    Manager *mgr = nullptr;
    uint64_t unit_id = 0;
};

struct TimerTag {
    Manager *mgr = nullptr;
    uint64_t unit_id = 0;
    bool stop = false;
};

int signal_number(const std::string &name, int fallback);
bool success_status(int status);
bool deliberate_signal(int status);
bool exit_is_failure(const ServiceSpec &spec, int status);
bool status_list_match(const std::vector<std::string> &list, int status);
bool restart_wanted(const ServiceSpec &spec, bool failed, int status);
bool read_pid_start_ticks(pid_t pid, uint64_t &out);
void env_set(std::vector<std::pair<std::string, std::string>> &into,
             const std::string &name, const std::string &value);
void load_env_file(Manager &mgr, const std::string &path,
                   std::vector<std::pair<std::string, std::string>> &into);
std::vector<std::string> collect_units(const std::string &dir, std::error_code &ec);

void restart_timer_cb(void *user);
void start_timer_cb(void *user);
void stop_timer_cb(void *user);
void timer_unit_cb(void *user);
void socket_cb(int fd, unsigned revents, void *user);
void child_cb(pid_t pid, int status, void *user);
bool rotate_log_if_needed(const std::string &path, uint64_t max_bytes, int backups,
                           std::string &err);
std::string read_log_tail(const std::string &path, int lines);
void notify_cb(int fd, unsigned revents, void *user);
void ready_cb(int fd, unsigned revents, void *user);
void watchdog_cb(void *user);
void bg_poll_cb(void *user);

}  // namespace detail
}  // namespace faro
