// Faro — apply parsed INI/dinit keys to a UnitFile.
// SPDX-License-Identifier: MIT
#include "faro/spawn.h"
#include "unit/unit_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>

namespace faro {

using namespace unit_detail;

namespace {

namespace fs = std::filesystem;

void add_dependency_dir(UnitFile &uf, int line, const std::string &key,
                        const std::string &path, std::vector<std::string> &out)
{
    if (path.empty()) {
        add_diag(uf, Severity::Warning, "FARO.W.UNIT.DEPDIR", line, key,
                 "dependency directory path is empty");
        return;
    }
    std::error_code ec;
    fs::directory_iterator it(path, ec);

    if (ec) {
        add_diag(uf, Severity::Warning, "FARO.W.UNIT.DEPDIR", line, key,
                 "cannot read dependency directory " + path + ": " + ec.message());
        return;
    }

    std::vector<std::string> found;
    size_t entry_errors = 0;
    const fs::directory_iterator end;

    while (it != end) {
        std::error_code type_ec;

        if (it->is_regular_file(type_ec)) {
            std::string name = strip_unit_suffix(it->path().filename().string());

            if (!name.empty() &&
                std::find(found.begin(), found.end(), name) == found.end()) {
                found.push_back(name);
            }
        } else if (type_ec) {
            ++entry_errors;
        }
        it.increment(ec);
        if (ec) {
            add_diag(uf, Severity::Warning, "FARO.W.UNIT.DEPDIR", line, key,
                     "dependency directory " + path + " changed while reading: " +
                         ec.message());
            break;
        }
    }
    if (entry_errors != 0) {
        add_diag(uf, Severity::Warning, "FARO.W.UNIT.DEPDIR", line, key,
                 "could not inspect " + std::to_string(entry_errors) +
                     " entries in dependency directory " + path);
    }

    /* Sort so the same tree always yields the same dependency list. */
    std::sort(found.begin(), found.end());
    for (const auto &name : found) {
        if (std::find(out.begin(), out.end(), name) == out.end()) {
            out.push_back(name);
        }
    }
}

}  // namespace

static int rlimit_resource_for(const std::string &name)
{
    static const struct {
        const char *name;
        int resource;
    } k_map[] = {
        {"nofile", RLIMIT_NOFILE},
        {"core", RLIMIT_CORE},
        {"data", RLIMIT_DATA},
        {"fsize", RLIMIT_FSIZE},
        {"stack", RLIMIT_STACK},
        {"cpu", RLIMIT_CPU},
        {"as", RLIMIT_AS},
        {"nproc", RLIMIT_NPROC},
        {"memlock", RLIMIT_MEMLOCK},
        {"locks", RLIMIT_LOCKS},
        {"msgqueue", RLIMIT_MSGQUEUE},
        {"nice", RLIMIT_NICE},
        {"rtprio", RLIMIT_RTPRIO},
        {"rttime", RLIMIT_RTTIME},
        {"sigpending", RLIMIT_SIGPENDING},
    };

    for (const auto &m : k_map) {
        if (name == m.name) {
            return m.resource;
        }
    }
    return -1;
}

static bool rlimit_value(const std::string &text, rlim_t *out)
{
    if (text == "unlimited" || text == "infinity") {
        *out = RLIM_INFINITY;
        return true;
    }
    if (text.empty() || text[0] == '-') {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    unsigned long long value = std::strtoull(text.c_str(), &end, 10);

    if (errno != 0 || end == text.c_str() || *end != '\0') {
        return false;
    }
    *out = static_cast<rlim_t>(value);
    return true;
}

static bool parse_rlimit(const std::string &value, rlim_t *soft, rlim_t *hard)
{
    size_t colon = value.find(':');

    if (colon == std::string::npos) {
        return rlimit_value(value, soft) && rlimit_value(value, hard);
    }
    return rlimit_value(value.substr(0, colon), soft) &&
           rlimit_value(value.substr(colon + 1), hard);
}

void apply_ini(UnitFile &uf, const Ini &ini)
{
    auto duration_value = [&](const IniEntry &entry, double fallback) {
        bool ok = false;
        double value = parse_duration(entry.value, fallback, &ok);

        if (!ok) {
            add_diag(uf, Severity::Error, "FARO.E.UNIT.DURATION", entry.line,
                     entry.key, "invalid duration: " + entry.value);
            return fallback;
        }
        return value;
    };

    for (const auto &e : ini.entries) {

        const std::string &sec = e.section;
        const std::string &key = e.key;

        if (is_sandbox_key(key)) {
            add_diag(uf, Severity::Error, "FARO.E.SANDBOX.UNSUPPORTED", e.line, key,
                     "sandboxing is never supported; use a container or VM instead");
            continue;
        }

        if (sec == "Unit") {
            if (key == "Description") {
                uf.spec.description = e.value;
            } else if (key == "Requires") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.requires_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "Wants") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.wants_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "WantsD") {
                add_dependency_dir(uf, e.line, key, e.value, uf.spec.wants_names);
            } else if (key == "RequiresD") {
                add_dependency_dir(uf, e.line, key, e.value, uf.spec.requires_names);
            } else if (key == "PreparedBy") {
                for (const auto &n : split_list(e.value)) {
                    std::string dep = strip_unit_suffix(n);
                    uf.spec.prepared_names.push_back(dep);
                    if (std::find(uf.spec.requires_names.begin(),
                                  uf.spec.requires_names.end(),
                                  dep) == uf.spec.requires_names.end()) {
                        uf.spec.requires_names.push_back(dep);
                    }
                }
            } else if (key == "MilestonesD") {
                add_dependency_dir(uf, e.line, key, e.value, uf.spec.milestones_names);
            } else if (key == "consumer-of") {
                uf.spec.consumer_of = strip_unit_suffix(e.value);
                uf.spec.log_to = uf.spec.consumer_of;
            } else if (key == "Options") {
                for (const auto &opt : split_list(e.value)) {
                    std::string o = opt;
                    if (o == "starts-rwfs") {
                        uf.spec.starts_rwfs = true;
                    } else if (o == "starts-log") {
                        uf.spec.starts_log = true;
                    } else if (o == "runs-on-console") {
                        uf.spec.runs_on_console = true;
                    } else if (o == "starts-on-console") {
                        uf.spec.starts_on_console = true;
                    } else if (o == "shares-console") {
                        uf.spec.shares_console = true;
                    } else if (o == "pass-cs-fd") {
                        uf.spec.pass_cs_fd = true;
                    } else if (o == "start-interruptible") {
                        uf.spec.start_interruptible = true;
                    } else if (o == "skippable") {
                        uf.spec.skippable = true;
                    } else if (o == "signal-process-only") {
                        uf.spec.signal_process_only = true;
                    } else if (o == "kill-all-on-stop") {
                        uf.spec.kill_all_on_stop = true;
                        uf.spec.kill_mode = KillMode::ControlGroup;
                    } else if (o == "no-new-privs") {
                        uf.spec.no_new_privs = true;
                    } else if (o == "unmask-intr") {
                        uf.spec.unmask_intr = true;
                    } else if (o == "always-chain") {
                        uf.spec.always_chain = true;
                    } else {
                        add_diag(uf, Severity::Warning, "FARO.W.UNIT.OPTIONS", e.line, key,
                                 "unknown dinit option: " + o);
                    }
                }
            } else if (key == "Milestones") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.milestones_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "After") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.after_names.push_back(strip_unit_suffix(n));
                }
            } else if (key == "Before") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.before_names.push_back(strip_unit_suffix(n));
                }
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Unit] directive");
            }
            continue;
        }

        if (sec == "Service") {
            if (key == "Type") {
                if (e.value == "process") {
                    uf.spec.type = SvcType::Process;
                } else if (e.value == "scripted" || e.value == "oneshot") {
                    uf.spec.type = SvcType::Scripted;
                } else if (e.value == "notify") {
                    uf.spec.type = SvcType::Notify;
                } else if (e.value == "bgprocess") {
                    uf.spec.type = SvcType::BgProcess;
                } else if (e.value == "triggered") {
                    uf.spec.type = SvcType::Triggered;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.TYPE", e.line, key,
                             "unsupported service type: " + e.value);
                }
            } else if (key == "ExecStart") {
                uf.spec.exec_start = parse_command_value(uf, e);
            } else if (key == "ExecStartPre") {
                uf.spec.exec_start_pre = parse_command_value(uf, e);
            } else if (key == "ExecStartPost") {
                uf.spec.exec_start_post = parse_command_value(uf, e);
            } else if (key == "ExecStopPost") {
                uf.spec.exec_stop_post = parse_command_value(uf, e);
            } else if (key == "ExecReload") {
                uf.spec.exec_reload = parse_command_value(uf, e);
            } else if (key == "WorkingDirectory") {
                uf.spec.working_dir = e.value;
            } else if (key == "User") {
                uf.spec.user = e.value;
            } else if (key == "Group") {
                uf.spec.group = e.value;
            } else if (key == "RequiresMountsFor") {
                for (const auto &p : split_list(e.value)) {
                    uf.spec.requires_mounts_for.push_back(p);
                }
            } else if (key == "EnvironmentFile") {
                uf.spec.env_files.push_back(e.value);
            } else if (key == "Environment") {
                size_t eq = e.value.find('=');
                if (eq == std::string::npos || eq == 0) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.ENV", e.line, key,
                             "Environment= expects a non-empty NAME before '='");
                } else {
                    uf.spec.env.emplace_back(e.value.substr(0, eq), e.value.substr(eq + 1));
                }
            } else if (key == "Restart") {
                if (e.value == "no") {
                    uf.spec.restart = RestartPolicy::No;
                } else if (e.value == "on-failure") {
                    uf.spec.restart = RestartPolicy::OnFailure;
                } else if (e.value == "always" || e.value == "yes") {
                    uf.spec.restart = RestartPolicy::Always;
                } else if (e.value == "on-success") {
                    uf.spec.restart = RestartPolicy::OnSuccess;
                } else if (e.value == "on-abnormal") {
                    uf.spec.restart = RestartPolicy::OnAbnormal;
                } else if (e.value == "on-abort") {
                    uf.spec.restart = RestartPolicy::OnAbort;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RESTART", e.line, key,
                             "unsupported Restart value: " + e.value);
                }
            } else if (key == "RestartSec") {
                uf.spec.restart_sec = parse_sec_value(uf, e, uf.spec.restart_sec);
            } else if (key == "StartLimitIntervalSec") {
                uf.spec.start_limit_interval_sec = duration_value(e, 1.0);
            } else if (key == "StartLimitBurst") {
                int n = parse_int(e.value, -1);

                if (n < 0) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RESTART", e.line, key,
                             "StartLimitBurst= expects a non-negative integer");
                } else {
                    uf.spec.start_limit_burst = n;
                }
            } else if (key == "SuccessExitStatus") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.success_exit_status.push_back(n);
                }
            } else if (key == "RestartPreventExitStatus") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.restart_prevent_exit_status.push_back(n);
                }
            } else if (key == "RestartForceExitStatus") {
                for (const auto &n : split_list(e.value)) {
                    uf.spec.restart_force_exit_status.push_back(n);
                }
            } else if (key == "smooth-recovery") {
                uf.spec.smooth_recovery = (e.value == "yes" || e.value == "true");
            } else if (key == "RemainAfterExit") {
                uf.spec.remain_after_exit = (e.value == "yes" || e.value == "true");
            } else if (key == "BeforeLocalFS") {
                uf.spec.before_local_fs = (e.value == "yes" || e.value == "true");
            } else if (key == "NotifyAccess") {
                if (e.value == "main") {
                    uf.spec.notify_access = NotifyAccess::Main;
                } else if (e.value == "all") {
                    uf.spec.notify_access = NotifyAccess::All;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.NOTIFYACCESS", e.line, key,
                             "NotifyAccess= supports main or all");
                }
            } else if (key == "WatchdogSec") {
                uf.spec.watchdog_sec = parse_sec_value(uf, e, uf.spec.watchdog_sec);
                if (uf.spec.type != SvcType::Notify && uf.spec.watchdog_sec > 0) {
                    add_diag(uf, Severity::Warning, "FARO.W.UNIT.WATCHDOG", e.line, key,
                             "WatchdogSec= only takes effect with Type=notify");
                }
            } else if (key == "KillSignal") {
                uf.spec.kill_signal = e.value;
            } else if (key == "term-signal") {
                uf.spec.term_signal = e.value;
            } else if (key == "stop-command") {
                uf.spec.exec_stop = parse_command_value(uf, e);
            } else if (key == "failure-conditions") {
                if (e.value == "none") {
                    uf.spec.failure_conditions = FailureConditions::None;
                } else if (e.value == "process-stops") {
                    uf.spec.failure_conditions = FailureConditions::ProcessStops;
                } else if (e.value == "process-fails" || e.value.empty()) {
                    uf.spec.failure_conditions = FailureConditions::ProcessFails;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.CONDITION", e.line, key,
                             "failure-conditions expects none, process-stops or process-fails: " + e.value);
                }
            } else if (key == "restart-delay") {
                uf.spec.restart_sec = parse_sec_value(uf, e, uf.spec.restart_sec);
            } else if (key == "KillMode") {
                if (e.value == "control-group" || e.value == "cgroup") {
                    uf.spec.kill_mode = KillMode::ControlGroup;
                } else if (e.value == "mixed") {
                    uf.spec.kill_mode = KillMode::Mixed;
                } else if (e.value == "process") {
                    uf.spec.kill_mode = KillMode::Process;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.KILLMODE", e.line, key,
                             "unsupported KillMode: " + e.value);
                }
            } else if (key == "SendSIGKILL") {
                uf.spec.send_sigkill = (e.value == "yes" || e.value == "true");
            } else if (key == "FinalKillSignal") {
                uf.spec.final_kill_signal = e.value;
            } else if (key == "TimeoutStopSec") {
                uf.spec.stop_timeout_sec = parse_sec_value(uf, e, uf.spec.stop_timeout_sec);
            } else if (key == "TimeoutStartSec") {
                uf.spec.start_timeout_sec = parse_sec_value(uf, e, uf.spec.start_timeout_sec);
            } else if (key == "UMask") {
                int mode = -1;

                if (!parse_octal(e.value, mode, 0777)) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.UMASK", e.line, key,
                             "UMask= expects an octal mode between 0000 and 0777");
                } else {
                    uf.spec.umask = mode;
                }
            } else if (key == "Nice") {
                int nice = parse_signed_int(e.value, -1000001);

                if (nice < -20 || nice > 19) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.NICE", e.line, key,
                             "Nice= must be between -20 and 19");
                    uf.spec.nice = 999;
                } else {
                    uf.spec.nice = nice;
                }
            } else if (key == "restart-limit-count") {
                uf.spec.restart_limit = parse_int(e.value, uf.spec.restart_limit);
            } else if (key == "run-in-cgroup") {
                uf.spec.cgroup_path = e.value;
                add_diag(uf, Severity::Info, "FARO.I.CGROUP.PLACEMENT", e.line, key,
                         "faro joins this existing leaf cgroup at start; it never creates or limits one");
            } else if (key == "start-timeout") {
                uf.spec.start_timeout_sec = parse_sec_value(uf, e, uf.spec.start_timeout_sec);
            } else if (key == "PIDFile") {
                uf.spec.pid_file = e.value;
            } else if (key == "ChainTo") {
                uf.spec.chain_to = strip_unit_suffix(e.value);
            } else if (key == "AlwaysChain") {
                uf.spec.always_chain = (e.value == "yes" || e.value == "true");
            } else if (key.compare(0, 7, "rlimit-") == 0) {
                int resource = rlimit_resource_for(key.substr(7));
                rlim_t soft = 0;
                rlim_t hard = 0;

                if (resource < 0) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RLIMIT", e.line, key,
                             "unknown rlimit resource: " + key.substr(7));
                } else if (!parse_rlimit(e.value, &soft, &hard)) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RLIMIT", e.line, key,
                             "rlimit expects soft[:hard], a number or unlimited");
                } else if (soft == RLIM_INFINITY && hard != RLIM_INFINITY) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RLIMIT", e.line, key,
                             "unlimited soft limit requires an unlimited hard limit");
                } else if (soft != RLIM_INFINITY && hard != RLIM_INFINITY && soft > hard) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.RLIMIT", e.line, key,
                             "soft limit is greater than hard limit");
                } else {
                    RlimitSpec rl;
                    rl.resource = resource;
                    rl.soft = soft;
                    rl.hard = hard;
                    uf.spec.rlimits.push_back(rl);
                }
            } else if (key == "stop-timeout") {
                uf.spec.stop_timeout_sec = parse_sec_value(uf, e, uf.spec.stop_timeout_sec);
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Service] directive");
            }
            continue;
        }

        if (sec == "Install") {
            if (key == "WantedBy") {
                uf.spec.install_wanted_by = e.value;
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Install] directive");
            }
            continue;
        }

        if (sec == "Timer") {
            if (uf.kind != UnitKind::Timer) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.KIND", e.line, sec,
                         "[Timer] is only valid in a .timer unit");
            } else if (key == "OnBootSec") {
                uf.timer.on_boot_sec = duration_value(e, -1);
            } else if (key == "OnStartupSec") {
                uf.timer.on_startup_sec = duration_value(e, -1);
            } else if (key == "OnActiveSec") {
                uf.timer.on_active_sec = duration_value(e, -1);
            } else if (key == "OnUnitActiveSec") {
                uf.timer.on_unit_active_sec = duration_value(e, -1);
            } else if (key == "OnUnitInactiveSec") {
                uf.timer.on_unit_inactive_sec = duration_value(e, -1);
            } else if (key == "OnCalendar") {
                uf.timer.on_calendar.push_back(e.value);
            } else if (key == "Unit") {
                uf.timer.unit = strip_unit_suffix(e.value);
            } else if (key == "AccuracySec") {
                uf.timer.accuracy_sec = duration_value(e, 1.0);
            } else if (key == "RandomizedDelaySec") {
                uf.timer.randomized_sec = duration_value(e, 0.0);
            } else if (key == "RemainAfterElapse") {
                uf.timer.remain_after_elapse = (e.value == "yes" || e.value == "true");
            } else if (key == "Persistent") {
                uf.timer.persistent = (e.value == "yes" || e.value == "true");
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Timer] directive");
            }
            continue;
        }

        if (sec == "Socket") {
            if (uf.kind != UnitKind::Socket) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.KIND", e.line, sec,
                         "[Socket] is only valid in a .socket unit");
            } else if (key == "ListenStream") {
                append_socket_listener(uf, e, ListenKind::Stream);
            } else if (key == "ListenDatagram") {
                append_socket_listener(uf, e, ListenKind::Datagram);
            } else if (key == "ListenFIFO") {
                append_socket_listener(uf, e, ListenKind::Fifo);
            } else if (key == "ListenNetlink") {
                append_socket_listener(uf, e, ListenKind::Netlink);
            } else if (key == "ListenSequentialPacket") {
                append_socket_listener(uf, e, ListenKind::SeqPacket);
            } else if (key == "Accept") {
                uf.socket.accept = (e.value == "yes" || e.value == "true");
            } else if (key == "Service") {
                uf.socket.service = strip_unit_suffix(e.value);
            } else if (key == "SocketMode") {
                int mode = -1;

                if (!parse_octal(e.value, mode, 07777)) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.SOCKETMODE", e.line, key,
                             "SocketMode= expects an octal mode between 0000 and 7777");
                } else {
                    uf.socket.mode = mode;
                }
            } else if (key == "ListenBacklog") {
                uf.socket.backlog = parse_int(e.value, uf.socket.backlog);
            } else if (key == "SocketUser") {
                int id = -1;
                if (parse_id(e.value, false, id)) {
                    uf.socket.uid = id;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.USER", e.line, key,
                             "cannot resolve SocketUser=: " + e.value);
                }
            } else if (key == "SocketGroup") {
                int id = -1;
                if (parse_id(e.value, true, id)) {
                    uf.socket.gid = id;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.GROUP", e.line, key,
                             "cannot resolve SocketGroup=: " + e.value);
                }
            } else if (key == "ReusePort") {
                uf.socket.reuse_port = (e.value == "yes" || e.value == "true");
            } else if (key == "FreeBind") {
                uf.socket.free_bind = (e.value == "yes" || e.value == "true");
            } else if (key == "PassCredentials") {
                uf.socket.pass_credentials = (e.value == "yes" || e.value == "true");
            } else if (key == "BindIPv6Only") {
                if (e.value == "both") {
                    uf.socket.v6_only = V6Only::Both;
                } else if (e.value == "ipv6-only") {
                    uf.socket.v6_only = V6Only::Ipv6Only;
                } else if (e.value == "default") {
                    uf.socket.v6_only = V6Only::Default;
                } else {
                    add_diag(uf, Severity::Warning, "FARO.W.SOCKET.V6ONLY", e.line, key,
                             "BindIPv6Only= expects default, both or ipv6-only");
                }
            } else if (key == "FileDescriptorName") {
                uf.socket.file_descriptor_name = e.value;
            } else if (key == "Symlinks") {
                uf.socket.symlinks = split_ws(e.value);
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "unknown or unimplemented [Socket] directive");
            }
            continue;
        }

        add_diag(uf, Severity::Warning, "FARO.W.UNIT.SECTION", e.line, sec,
                 "unknown section");
    }

    if (uf.kind == UnitKind::Timer) {
        if (uf.timer.on_boot_sec < 0 && uf.timer.on_startup_sec < 0 &&
            uf.timer.on_active_sec < 0 && uf.timer.on_unit_active_sec < 0 &&
            uf.timer.on_unit_inactive_sec < 0 && uf.timer.on_calendar.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.TIMER.EMPTY", 0, "",
                     "timer needs at least one of OnBootSec=/OnStartupSec=/"
                     "OnActiveSec=/OnUnitActiveSec=/OnUnitInactiveSec=/OnCalendar=");
        }
        if (uf.timer.unit.empty()) {
            uf.timer.unit = uf.name;
        }
        if (uf.timer.persistent && uf.timer.on_calendar.empty()) {
            add_diag(uf, Severity::Warning, "FARO.W.TIMER.PERSISTENT", 0, "Persistent",
                     "Persistent= only applies to OnCalendar= timers");
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.TIMER.EXEC", 0, "ExecStart",
                     "ExecStart= is not valid in a .timer unit; put it in the service");
        }
    } else if (uf.kind == UnitKind::Socket) {
        if (uf.socket.listen.size() > 4) {
            add_diag(uf, Severity::Error, "FARO.E.SOCKET.MANY", 0, "",
                     "at most 4 listen sockets per unit are supported");
        }
        if (!uf.socket.symlinks.empty()) {
            if (uf.socket.listen.size() != 1) {
                add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks",
                         "Symlinks= requires exactly one unix socket listener");
            } else {
                const SocketListen &l = uf.socket.listen.front();
                if (l.kind != ListenKind::Stream && l.kind != ListenKind::Datagram &&
                    l.kind != ListenKind::SeqPacket)
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks",
                             "Symlinks= needs unix socket listeners");
                else if (l.address.empty() || l.address[0] != '/')
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks",
                             "Symlinks= needs absolute unix socket paths");
                for (const std::string &alias : uf.socket.symlinks) {
                    if (alias.empty() || alias[0] != '/')
                        add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks", "Symlinks= entries must be absolute paths");
                    else if (alias == l.address)
                        add_diag(uf, Severity::Error, "FARO.E.SOCKET.SYMLINK", 0, "Symlinks", "Symlinks= must not alias the socket path itself");
                }
            }
        }
        if (uf.socket.listen.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SOCKET.EMPTY", 0, "",
                     "socket needs at least one ListenStream=/ListenDatagram=/ListenFIFO=");
        }
        for (const SocketListen &l : uf.socket.listen) {
            if (l.kind == ListenKind::Fifo &&
                (l.address.empty() || l.address[0] != '/')) {
                add_diag(uf, Severity::Error, "FARO.E.SOCKET.FIFO_PATH", 0, "ListenFIFO",
                         "ListenFIFO= needs an absolute path");
            }
        }
        if (uf.socket.service.empty()) {
            uf.socket.service = uf.name;
        }
        if (uf.socket.accept) {
            if (uf.socket.listen.size() != 1) {
                add_diag(uf, Severity::Error, "FARO.E.SOCKET.ACCEPT", 0, "Accept",
                         "Accept=yes requires exactly one Listen directive");
            }
            for (const auto &l : uf.socket.listen) {
                if (l.kind != ListenKind::Stream) {
                    add_diag(uf, Severity::Error, "FARO.E.SOCKET.ACCEPT", 0, "Accept",
                             "Accept=yes is only defined for stream sockets");
                }
            }
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SOCKET.EXEC", 0, "ExecStart",
                     "ExecStart= is not valid in a .socket unit; put it in the service");
        }
    } else if (uf.kind == UnitKind::Mount) {
        if (uf.mount.what.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHAT", 0, "what",
                     "mount unit needs what=");
        }
        if (uf.mount.where.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHERE", 0, "where",
                     "mount unit needs where=");
        } else if (uf.mount.where[0] != '/') {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHERE", 0, "where",
                     "where= must be an absolute path");
        } else if (path_has_dot_component(uf.mount.where)) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.WHERE", 0, "where",
                     "where= must not contain '.' or '..' path components");
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.MOUNT.EXEC", 0, "command",
                     "command= is not valid in a .mount unit");
        }
    } else if (uf.kind == UnitKind::Swap) {
        if (uf.swap.what.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SWAP.WHAT", 0, "what",
                     "swap unit needs what=");
        } else if (uf.swap.what[0] == '/' && path_has_dot_component(uf.swap.what)) {
            add_diag(uf, Severity::Error, "FARO.E.SWAP.WHAT", 0, "what",
                     "swap file path must not contain '.' or '..' path components");
        }
        if (!uf.spec.exec_start.empty()) {
            add_diag(uf, Severity::Error, "FARO.E.SWAP.EXEC", 0, "command",
                     "command= is not valid in a .swap unit");
        }
    } else if (uf.kind == UnitKind::Service && uf.spec.exec_start.empty() &&
               uf.spec.type != SvcType::Triggered) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.EXEC", 0, "ExecStart",
                 "command= is required for this service type");
    }
    if (uf.spec.type == SvcType::BgProcess && uf.spec.pid_file.empty()) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.PIDFILE", 0, "pid-file",
                 "pid-file= is required for a bgprocess service");
    }

}

}  // namespace faro
