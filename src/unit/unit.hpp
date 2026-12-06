// Faro — unit model and parser.
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <cstdint>
#include <sys/resource.h>
#include <utility>
#include <vector>

namespace faro {

enum class MountFailureAction { Default, Emergency, Continue };

enum class Severity { Info, Warning, Error };

struct Diag {
    Severity sev = Severity::Info;
    std::string code;
    std::string file;
    int line = 0;
    std::string key;
    std::string message;
};

enum class SvcType { Process, Scripted, Notify, BgProcess, Triggered };
enum class NotifyAccess { Main, All };
enum class RestartPolicy { No, OnFailure, Always, OnSuccess, OnAbnormal, OnAbort };
enum class FailureConditions { None, ProcessStops, ProcessFails };
enum class KillMode { ControlGroup, Mixed, Process };
enum class UnitKind { Service, Timer, Socket, Target, Mount, Swap };

struct TimerSpec {
    double on_boot_sec = -1;          // seconds since manager start, one-shot
    double on_startup_sec = -1;       // alias of OnBootSec for a PID 1 manager
    double on_active_sec = -1;        // seconds since timer start, one-shot
    double on_unit_active_sec = -1;   // repeating interval while the target runs
    double on_unit_inactive_sec = -1; // repeating interval after the target stops
    std::vector<std::string> on_calendar;
    std::string unit;                 // target service, default "<base>.service"
    double accuracy_sec = 0.0;        // may fire this late, never early (0 = exact)
    double randomized_sec = 0.0;      // uniform delay after the nominal time
    bool remain_after_elapse = true; // stay active once the last trigger fired
    bool persistent = false;          // catch up missed OnCalendar events
};

enum class ListenKind { Stream, Datagram, Fifo, Netlink, SeqPacket };

enum class V6Only { Default, Both, Ipv6Only };

struct SocketListen {
    ListenKind kind = ListenKind::Stream;
    std::string address;  // "/path", "host:port", "port"
};

struct SocketSpec {
    std::vector<SocketListen> listen;
    bool accept = false;
    std::string service;   // default "<base>.service"
    int mode = 0666;              // SocketMode=
    int backlog = 64;
    int uid = -1;                 // SocketUser= (numeric or /etc/passwd)
    int gid = -1;                 // SocketGroup=
    bool reuse_port = false;      // ReusePort=
    bool free_bind = false;       // FreeBind= (IP_FREEBIND)
    bool pass_credentials = false; // PassCredentials= (SO_PASSCRED)
    V6Only v6_only = V6Only::Default;  // BindIPv6Only=
    std::string file_descriptor_name;  // FileDescriptorName= for LISTEN_FDNAMES
    std::vector<std::string> symlinks; // Symlinks= aliases for unix sockets
};

struct MountSpec {
    std::string what;                  // device, path, "none"
    std::string where;                 // absolute mount point
    std::string fstype;                // empty = let the kernel decide
    std::string options;               // comma-separated mount options
    bool lazy = false;                 // use MNT_DETACH on stop
    bool auto_start = false;           // fstab entry without noauto
    bool network = false;              // _netdev or a network filesystem type
    bool critical = false;             // failure must fail local-fs.target
    MountFailureAction failure_action = MountFailureAction::Default;
    int timeout_sec = 30;              // kill the mount helper after this delay
    int device_wait_sec = 5;           // wait for UUID=/LABEL= symlinks to appear
};

inline bool mount_is_emergency(const MountSpec &m)
{
    return m.failure_action == MountFailureAction::Emergency ||
           (m.failure_action == MountFailureAction::Default && m.critical);
}

struct SwapSpec {
    std::string what;        // device or swap file
    std::string options;     // sw, pri=N, discard[=once|pages]
    bool auto_start = false;
};

struct RlimitSpec {
    int resource = -1;
    rlim_t soft = 0;
    rlim_t hard = 0;
};

struct CapabilityIab {
    uint64_t inheritable = 0;
    uint64_t ambient = 0;
    uint64_t blocked = 0;
};

struct ServiceSpec {
    std::string name;
    std::string description;
    SvcType type = SvcType::Process;

    std::vector<RlimitSpec> rlimits;

    std::vector<std::string> exec_start;
    std::vector<std::string> exec_start_pre;
    std::vector<std::string> exec_start_post;
    std::vector<std::string> exec_stop;
    std::vector<std::string> exec_stop_post;
    std::vector<std::string> exec_reload;
    std::string working_dir;
    std::string user;
    std::string group;

    std::vector<std::string> env_files;
    std::vector<std::pair<std::string, std::string>> env;

    std::vector<std::string> requires_names;
    std::vector<std::string> requires_mounts_for;
    std::vector<std::string> wants_names;      // dinit waits-for
    std::vector<std::string> milestones_names; // dinit depends-ms
    std::vector<std::string> prepared_names;   // dinit prepared-by
    std::vector<std::string> after_names;
    std::vector<std::string> before_names;

    RestartPolicy restart = RestartPolicy::No;
    int restart_sec = 1;
    int restart_limit = 5;
    double start_limit_interval_sec = 0.0;  // 0 = lifetime limit (legacy)
    int start_limit_burst = 0;              // 0 = use restart_limit
    bool remain_after_exit = false;
    bool before_local_fs = false;      // boot service may start before local-fs barrier
    bool smooth_recovery = false;
    NotifyAccess notify_access = NotifyAccess::Main;
    int watchdog_sec = 0;
    std::vector<std::string> success_exit_status;         // codes and signal names
    std::vector<std::string> restart_prevent_exit_status; // suppress restart on match
    std::vector<std::string> restart_force_exit_status;   // restart on match

    std::string kill_signal;
    std::string term_signal;
    FailureConditions failure_conditions = FailureConditions::ProcessFails;
    int stop_timeout_sec = 10;
    KillMode kill_mode = KillMode::ControlGroup;
    bool send_sigkill = true;
    std::string final_kill_signal;
    int start_timeout_sec = 0;   // 0 = no timeout
    int umask = -1;              // -1 = inherit
    int nice = 999;              // 999 = inherit; setpriority(-20..19) otherwise

    std::string cgroup_path;
    std::string pid_file;
    std::string logfile;
    std::string log_to;
    int logfile_uid = -1;
    int logfile_gid = -1;
    int logfile_mode = -1;
    bool log_none = false;
    uint64_t log_max_bytes = 0;   // 0 = no size cap
    int log_rotate = 3;           // backups kept when the cap is reached
    int ready_pipe_fd = -1;      // dinit ready-notification = pipefd:N
    std::string ready_pipe_var;  // dinit ready-notification = pipevar:NAME
    std::string chain_to;
    bool always_chain = false;
    bool starts_rwfs = false;
    bool starts_log = false;
    bool runs_on_console = false;
    bool starts_on_console = false;
    bool shares_console = false;
    bool pass_cs_fd = false;
    bool start_interruptible = false;
    bool skippable = false;
    bool signal_process_only = false;
    bool kill_all_on_stop = false;
    bool no_new_privs = false;
    bool unmask_intr = false;
    int oom_score_adj = 0;
    CapabilityIab capabilities;
    bool capabilities_set = false;
    unsigned long securebits = 0;
    int ioprio_class = 0;
    int ioprio_data = 0;
    bool ioprio_set = false;
    std::string consumer_of;
    std::string install_wanted_by;
};

struct UnitFile {
    std::string name;   // without the unit suffix
    UnitKind kind = UnitKind::Service;
    std::string path;
    ServiceSpec spec;
    TimerSpec timer;
    SocketSpec socket;
    MountSpec mount;
    SwapSpec swap;
    std::vector<Diag> diags;

    bool ok() const;
};

UnitFile parse_unit_file(const std::string &path);

bool path_has_dot_component(const std::string &path);
std::string strip_unit_suffix(const std::string &name);
std::string base_name(const std::string &path);
const char *severity_name(Severity sev);
const char *type_name(SvcType type);
const char *kind_name(UnitKind kind);
const char *kind_suffix(UnitKind kind);

}  // namespace faro
