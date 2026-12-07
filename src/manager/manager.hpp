// Faro — in-memory unit table and supervisor.
// SPDX-License-Identifier: MIT
#pragma once

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "faro/loop.h"
#include "faro/pidref.h"
#include "faro/service.h"
#include "manager/socket_tag.hpp"
#include "unit/unit.hpp"

namespace faro {

enum class Stage { None = 0, Pre = 1, Main = 2, Post = 3, Stop = 4, Reload = 5, StopPost = 6,
                   Retired = 7 };
enum class ShutdownAction { PowerOff, Halt, Reboot };

/* Classification of operation failures for protocol replies.  Message text is
 * for humans; reply codes must not depend on it. */
enum class OperationError {
    Generic,
    NotFound,
    Dependents,
    PinnedStopped,
    PinnedStarted,
    ShuttingDown,
    SignalNoPid,
    SignalFailed,
    Count  // must stay last: reply-code table size follows it
};

struct Unit {
    uint64_t id = 0;      // stable across reloads; async tags hold this, not an index
    UnitFile file;
    std::string key;  // full name with kind suffix, e.g. "web.service", "backup.timer"
    faro_service svc{};
    std::vector<int> reqs;
    std::vector<int> wants;
    std::vector<int> milestones;
    std::vector<int> after;
    /* Hard dependency names that did not resolve to a loaded unit.  The
     * unit may still load (so the rest of the graph is inspectable), but no
     * start path may treat the missing edge as absent. */
    std::vector<std::string> missing_reqs;

    std::vector<int> socket_fds;
    std::vector<std::string> socket_paths;   // unix sockets we created
    std::vector<std::string> socket_links;   // Symlinks= aliases to remove
    std::vector<int> socket_pending;         // Accept=yes queued connections
    std::vector<SocketTag *> socket_tags;
    bool socket_watching = false;
    bool socket_spawn_pending = false;
    int socket_conn_fd = -1;
    int timer_id = -1;
    bool timer_arm_failed = false;
    uint64_t timer_last_ns = 0;
    uint64_t timer_started_ns = 0;   // timer activation baseline for OnActiveSec
    time_t timer_last_wall = 0;      // last nominal onset, wall clock
    time_t timer_next_wall = 0;      // nominal onset of the armed trigger
    uint64_t timer_next_ns = 0;      // monotonic deadline (before accuracy jitter)
    uint64_t timer_inactive_since_ns = 0;  // when the target last stopped
    uint64_t timer_active_since_ns = 0;    // when the target last started / fired
    bool timer_target_was_active = false;
    int restart_timer = -1;
    uint64_t restart_deadline_ns = 0;
    int stop_timer = -1;
    uint64_t stop_deadline_ns = 0;
    bool stop_final_sent = false;
    bool stop_deferred = false;      // wait for hard dependents to finish
    int start_timer = -1;
    uint64_t start_deadline_ns = 0;
    int bg_poll_timer = -1;
    uint64_t bg_start_ticks = 0;  // /proc stat starttime, detects pid reuse
    int mount_fd = -1;       // status pipe for an in-flight mount helper
    void *mount_fd_tag = nullptr;  // loop fd registration owned with mount_fd
    pid_t mount_pid = 0;     // helper child performing mount(2)
    bool mount_orphan = false;  // helper was killed; reap and clean up late mount
    int mount_timer = -1;
    uint64_t mount_deadline_ns = 0;
    bool smooth_restarting = false;
    int notify_fd = -1;
    int ready_fd = -1;       // dinit ready-notification pipe
    void *ready_tag = nullptr;
    int watchdog_timer = -1;
    uint64_t watchdog_deadline_ns = 0;
    std::string notify_socket;
    std::string notify_status;
    bool notify_reloading = false;
    void *notify_tag = nullptr;
    int restart_count = 0;
    std::vector<uint64_t> start_times;
    bool start_attempt_recorded = false;  // current start attempt is in start_times
    bool restart_after_stop = false;
    bool restart_waiting_prepared = false;  // target stopped; waiting for prepared-by units
    std::vector<std::string> restart_prepared_pending;  // prepared unit names still stopping
    bool restart_pending = false;      // a restart is scheduled and final failure is not decided
    bool failure_propagated = false;   // failed dependents have already been notified
    bool stop_propagated = false;      // dependents have already been stopped
    bool dept_pinned_started = false;  // kept started because a start-pinned hard dependent needs it
    bool keep_failed_after_stop = false;  // failed=1 must survive the stop path
    bool restart_hold = false;          // stopped only because a hard dependency is restarting
    bool triggered = false;
    bool auto_pulled = false;  // activated only because another unit depends on it
    bool gate_wants = false;   // do not pull wants until reqs/milestones are STARTED
    bool generated = false;    // in-memory unit rebuilt from fstab/boot graph
    bool completed_one_shot = false;  // scripted unit finished successfully
    Stage stage = Stage::None;
    size_t step = 0;
    pid_t main_pid = 0;
    int main_pidfd = -1;                 // identity-pinned fd, if supported
    uint64_t main_start_ticks = 0;  // /proc stat starttime, detects pid reuse
    pid_t aux_pid = 0;    // ExecStartPre/Post/Reload/Stop/StopPost child
    int main_status = 0;

    std::string log_path;
};

class Manager {
public:
    Manager(faro_loop *loop, std::string units_dir, std::string log_dir,
            std::string state_dir = "/var/lib/faro");
    ~Manager();

    bool load(std::string &err);
    bool reload(std::string &err);
    bool load_environment(const std::string &path, std::string &err);
    bool load_fstab(const std::string &path, std::string &err);
    void start_fstab_mounts();
    void start_fstab_network_mounts();
    void start_fstab_swaps();

    int index_of(const std::string &name) const;
    int index_of_id(uint64_t id) const;
    const std::vector<Unit> &units() const { return units_; }
    const std::string &units_dir() const { return units_dir_; }
    const std::vector<std::pair<std::string, std::string>> &environment() const
    {
        return env_;
    }

    int start(const std::string &name, std::string &err,
              bool explicit_activation = true);
    int stop(const std::string &name, std::string &err, bool force = false);
    int restart_service(const std::string &name, std::string &err,
                        bool force = false);
    int signal_unit(const std::string &name, int signo, std::string &err);
    int add_dep(int idx, const std::string &kind, const std::string &dep, std::string &err);
    int rm_dep(int idx, const std::string &kind, const std::string &dep, std::string &err);

    int enable_unit(const std::string &name, std::string &err);
    int disable_unit(const std::string &name, std::string &err);
    int mask_unit(const std::string &name, std::string &err);
    int unmask_unit(const std::string &name, std::string &err);
    int unload_unit(const std::string &name, std::string &err);
    int enabled_state(const std::string &name) const;
    bool start_boot(std::string &err);

    using EventSink = std::function<void(const std::string &)>;

    void set_pinned(int idx, bool on);
    int pin_unit(int idx, int pin_state, std::string &err);
    void set_event_sink(EventSink sink);
    std::string snapshot_events() const;
    void set_default_cgroup(const std::string &path);
    void set_env(const std::string &name, const std::string &value);
    void unset_env(const std::string &name);

    void shutdown(ShutdownAction action = ShutdownAction::PowerOff);
    ShutdownAction shutdown_action() const { return shutdown_action_; }
    bool finished() const;
    bool is_shutting_down() const { return shutting_down_; }
    int shutdown_failures() const { return shutdown_failures_; }
    bool boot_transaction_failed(std::string &reason) const;

    void advance();
    void advance_shutdown();
    void on_sigchld();
    void handle_child(pid_t pid, int status);

    void handle_restart_timer(int idx);
    void handle_timer_unit(int idx);
    void socket_event(int idx, int listen_fd);
    void advance_sockets();
    void advance_timers();
    bool hard_dependency_cycle(std::string &err) const;
    bool has_live_hard_dependent(int idx) const;
    bool has_pinned_started_hard_dependent(int idx) const;
    bool is_start_pinned(const Unit &u) const;
    void refresh_pin_propagation();
    void resume_deferred_stops();
    void socket_watch(int idx);
    void socket_unwatch(int idx);
    void handle_stop_timer(int idx);
    void handle_start_timer(int idx);
    void handle_bg_poll(uint64_t unit_id);
    void handle_mount_result(uint64_t unit_id, int rc);
    void handle_mount_timeout(uint64_t unit_id);
    void arm_bg_poll(int idx);
    void cancel_bg_poll(int idx);
    void handle_notify(int idx);
    void close_notify(int idx);
    void close_ready(int idx);
    void handle_ready(uint64_t unit_id);
    void arm_watchdog(int idx);
    void cancel_watchdog(int idx);
    void handle_watchdog(int idx);
    int open_notify(int idx);
    int reload_unit(const std::string &name, std::string &err);
    int reload_one_unit(const std::string &name, std::string &err);
    int ensure_instance(const std::string &name, std::string &err);
    int trigger_unit(const std::string &name, bool on, std::string &err);
    int release_unit(const std::string &name, std::string &err);

    std::string status_json(int idx) const;
    std::string list_json(bool include_templates = false) const;
    std::string environment_json() const;
    OperationError last_operation_error() const { return operation_error_; }
    void reset_operation_error() { operation_error_ = OperationError::Generic; }

    void note(const char *level, const std::string &msg);

private:
    struct ChildInfo {
        int unit = -1;
        Stage stage = Stage::None;
        bool ignored = false;
    };

    int fail(OperationError kind, const std::string &message, std::string &err);
    int index_of_key(const std::string &key) const;
    int instantiate(const std::string &name, std::string &err);
    int template_instance_file(const std::string &name, UnitFile &file,
                               std::string &err);
    bool reload_graph_preflight(const std::vector<std::string> &paths,
                                std::string &err);
    std::string unit_identity_error(const Unit &old, const UnitFile &incoming) const;
    std::vector<std::string> instantiate_stack_;
    bool main_pid_current(const Unit &u) const;
    int signal_main(const Unit &u, int signo, bool group) const;
    void signal_retired_children(int idx, int signo, bool group);
    bool has_retired_children(int idx) const;
    void clear_main_identity(Unit &u);
    void resolve_deps(std::string &err);
    void resolve_log_targets();
    int ensure_local_fs_target();
    int ensure_boot_target(const std::vector<std::string> &names, int local_fs);
    void publish_events();
    int start_unit(int idx);
    int socket_owner_of(int service_idx) const;
    int start_timer(int idx);
    int start_socket(int idx);
    int start_mount(int idx);
    void stop_mount(int idx);
    void cleanup_mount_orphan(int idx);
    int start_swap(int idx);
    void stop_swap(int idx);
    void stop_socket(int idx);
    void stop_timer(int idx);
    void arm_start_timer(int idx);
    void cancel_start_timer(int idx);
    void arm_timer(int idx);
    void write_timer_state(int idx);
    void spawn_next(int idx);
    void spawn_post(int idx);
    int spawn_command(int idx, const std::vector<std::string> &cmd, Stage stage, pid_t *out);
    void finalize_scripted(int idx);
    void finalize_bgprocess(int idx, int status);
    void chain_after_exit(int idx);
    void stop_unit(int idx);
    void transition_main_exit(Unit &u, int status);
    void stop_post(int idx);
    void fail_start(int idx, const std::string &why, bool allow_restart = true);
    void propagate_hard_stop(int idx);
    void hold_restart_subtree(int idx);
    void stop_dependents_for_restart(int idx);
    void begin_restart_after_stop(int idx);
    void finish_restart_after_stop(int idx);
    void resume_restarts_after_prepared();
    void sweep_failures();
    void arm_restart(int idx);
    void arm_restart_at(int idx, uint64_t deadline_ns);
    bool restart_allowed(int idx);
    void cancel_restart_timer(int idx);
    void cancel_stop_timer(int idx);
    void arm_stop_timer(int idx, uint64_t delay_ns);
    void sweep_lifecycle_deadlines();
    int stop_signal_of(const Unit &u) const;
    bool bg_pid_stale(const Unit &u) const;
    void release_stopped(int idx, int status);
    void release_dependencies(int idx);
    bool has_active_dependent(int idx) const;
    void canonicalize_unit_paths();
    void link_mount_parents();
    void link_service_mounts_for();
    void link_swap_file_mounts();
    void remount_root();
    void cancel_mount_helper(int idx);
    std::string boot_link(const std::string &unit_file_name) const;
    std::string mask_link(const std::string &unit_file_name) const;
    bool is_masked(const std::string &unit_file_name) const;
    std::string full_unit_name(const std::string &name) const;

    faro_loop *loop_;
    std::string units_dir_;
    std::string log_dir_;
    std::string state_dir_;  // persistent timer state
    std::string fstab_path_; // imported at load and after reload
    MountSpec root_fstab_;
    bool root_fstab_valid_ = false;
    bool root_remount_attempted_ = false;
    std::vector<Unit> units_;
    std::map<pid_t, ChildInfo> children_;
    std::vector<std::pair<std::string, std::string>> env_;
    std::string default_cgroup_;
    uint64_t boot_ns_ = 0;
    EventSink event_sink_;
    std::map<std::string, std::string> shadow_;
    uint64_t event_seq_ = 0;
    bool shutting_down_ = false;
    bool reloading_ = false;
    int shutdown_failures_ = 0;
    std::string boot_failure_;
    bool releasing_ = false;
    std::vector<int> release_queue_;
    ShutdownAction shutdown_action_ = ShutdownAction::PowerOff;
    uint64_t next_id_ = 1;
    OperationError operation_error_ = OperationError::Generic;
};

}  // namespace faro
