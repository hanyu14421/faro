// Faro — unit file loader.
// SPDX-License-Identifier: MIT
#include "unit/unit_internal.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace faro {

using namespace unit_detail;

UnitFile parse_unit_file(const std::string &path)

{
    UnitFile uf;
    std::ifstream in(path);
    std::stringstream buffer;

    uf.path = path;
    uf.name = strip_unit_suffix(base_name(path));
    if (ends_with(base_name(path), ".timer")) {
        uf.kind = UnitKind::Timer;
    } else if (ends_with(base_name(path), ".socket")) {
        uf.kind = UnitKind::Socket;
    } else if (ends_with(base_name(path), ".target")) {
        uf.kind = UnitKind::Target;
    } else if (ends_with(base_name(path), ".mount")) {
        uf.kind = UnitKind::Mount;
    } else if (ends_with(base_name(path), ".swap")) {
        uf.kind = UnitKind::Swap;
    }

    if (!in) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.OPEN", 0, "", "cannot open unit file");
        return uf;
    }
    buffer << in.rdbuf();

    std::vector<IniProblem> problems;
    std::vector<RawEntry> raw = parse_dinit_lines(buffer.str(), problems);
    for (const auto &p : problems) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.SYNTAX", p.line, "", p.message);
    }

    Ini ini;
    auto add = [&](int line, const std::string &section, const std::string &key,
                   const std::string &value) {
        IniEntry e;
        e.line = line;
        e.section = section;
        e.key = key;
        e.value = value;
        ini.entries.push_back(std::move(e));
    };
    auto append_or_add = [&](int line, const std::string &section, const std::string &key,
                             const std::string &value, bool append) {
        if (append) {
            for (auto it = ini.entries.rbegin(); it != ini.entries.rend(); ++it) {
                if (it->section == section && it->key == key) {
                    it->value += " " + value;
                    return;
                }
            }
        }
        add(line, section, key, value);
    };

    bool explicit_type = false;
    for (const auto &e : raw) {
        const std::string key = e.key;
        const std::string val = e.value;

        if (key == "type") {
            std::string t = lower_copy(scalar_value(val));
            explicit_type = true;
            if (t == "process") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::Process;
                add(e.line, "Service", "Type", "process");
            } else if (t == "scripted") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::Scripted;
                add(e.line, "Service", "Type", "scripted");
            } else if (t == "notify") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::Notify;
                add(e.line, "Service", "Type", "notify");
            } else if (t == "bgprocess") {
                uf.kind = UnitKind::Service;
                uf.spec.type = SvcType::BgProcess;
            } else if (t == "triggered") {
                uf.kind = UnitKind::Target;
                uf.spec.type = SvcType::Triggered;
            } else if (t == "internal") {
                uf.kind = UnitKind::Target;
            } else if (t == "timer") {
                uf.kind = UnitKind::Timer;
            } else if (t == "socket") {
                uf.kind = UnitKind::Socket;
            } else if (t == "mount") {
                uf.kind = UnitKind::Mount;
            } else if (t == "swap") {
                uf.kind = UnitKind::Swap;
            } else {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.TYPE", e.line, key,
                         "unsupported service type: " + t);
            }
            continue;
        }
        if (uf.kind == UnitKind::Mount) {
            if (key == "what") {
                uf.mount.what = scalar_value(val);
                continue;
            } else if (key == "where") {
                uf.mount.where = scalar_value(val);
                continue;
            } else if (key == "fstype" || key == "fs-type") {
                uf.mount.fstype = scalar_value(val);
                continue;
            } else if (key == "options" || key == "faro-mount-options") {
                uf.mount.options = scalar_value(val);
                continue;
            } else if (key == "faro-mount-lazy") {
                uf.mount.lazy = bool_value(val);
                continue;
            } else if (key == "faro-mount-timeout") {
                uf.mount.timeout_sec = parse_int(val, 0);
                continue;
            } else if (key == "faro-mount-device-wait") {
                uf.mount.device_wait_sec = parse_int(val, 5);
                if (uf.mount.device_wait_sec < 0) {
                    uf.mount.device_wait_sec = 0;
                }
                continue;
            } else if (key == "faro-mount-critical") {
                uf.mount.critical = bool_value(val);
                continue;
            } else if (key == "faro-mount-failure") {
                if (val == "emergency") {
                    uf.mount.failure_action = MountFailureAction::Emergency;
                } else if (val == "continue") {
                    uf.mount.failure_action = MountFailureAction::Continue;
                } else {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.MOUNT_FAILURE", e.line, key,
                             "faro-mount-failure must be emergency or continue");
                }
                continue;
            } else if (key == "faro-mount-auto") {
                uf.mount.auto_start = bool_value(val);
                continue;
            } else if (key == "faro-mount-noauto") {
                uf.mount.auto_start = !bool_value(val);
                continue;
            } else if (key == "faro-description") {
                uf.spec.description = scalar_value(val);
                continue;
            } else if (key == "faro-group") {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNKNOWN", e.line, key,
                         "group is not meaningful for a mount unit");
                continue;
            } else if (key.compare(0, 5, "faro-") == 0) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.EXT", e.line, key,
                         "unknown faro extension key");
                continue;
            }
            /* Common dinit keys (depends-on, after, restart, ...) fall
             * through to the normal handlers below. */
        }
        if (uf.kind == UnitKind::Swap) {
            if (key == "what") {
                uf.swap.what = scalar_value(val);
                continue;
        } else if (key == "options") {
                uf.swap.options = scalar_value(val);
                continue;
            } else if (key == "faro-swap-auto") {
                uf.swap.auto_start = bool_value(val);
                continue;
            } else if (key == "faro-swap-noauto") {
                uf.swap.auto_start = !bool_value(val);
                continue;
            } else if (key == "faro-description") {
                uf.spec.description = scalar_value(val);
                continue;
            } else if (key.compare(0, 5, "faro-") == 0) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.EXT", e.line, key,
                         "unknown faro extension key");
                continue;
            }
        }
        if (key == "command") {
            append_or_add(e.line, "Service", "ExecStart", val, e.append);
        } else if (key == "stop-command") {
            append_or_add(e.line, "Service", "stop-command", val, e.append);
        } else if (key == "working-dir") {
            add(e.line, "Service", "WorkingDirectory", scalar_value(val));
        } else if (key == "run-as") {
            add(e.line, "Service", "User", scalar_value(val));
        } else if (key == "env-file") {
            add(e.line, "Service", "EnvironmentFile", scalar_value(val));
        } else if (key == "restart") {
            std::string v = lower_copy(scalar_value(val));
            if (v == "yes" || v == "true") {
                v = "always";
            } else if (v == "no" || v == "false") {
                v = "no";
            }
            add(e.line, "Service", "Restart", v);
        } else if (key == "restart-delay") {
            add(e.line, "Service", "restart-delay", val);
        } else if (key == "restart-limit-count") {
            add(e.line, "Service", "restart-limit-count", val);
        } else if (key == "restart-limit-interval") {
            add(e.line, "Service", "StartLimitIntervalSec", val);
        } else if (key == "start-timeout") {
            add(e.line, "Service", "TimeoutStartSec", val);
        } else if (key == "stop-timeout") {
            add(e.line, "Service", "TimeoutStopSec", val);
        } else if (key == "term-signal") {
            add(e.line, "Service", "term-signal", scalar_value(val));
        } else if (key == "nice") {
            add(e.line, "Service", "Nice", val);
        } else if (key == "run-in-cgroup") {
            add(e.line, "Service", "run-in-cgroup", scalar_value(val));
        } else if (key == "smooth-recovery") {
            add(e.line, "Service", "smooth-recovery", val);
        } else if (key == "depends-on") {
            add(e.line, "Unit", "Requires", val);
        } else if (key == "prepared-by") {
            add(e.line, "Unit", "PreparedBy", scalar_value(val));
        } else if (key == "waits-for") {
            add(e.line, "Unit", "Wants", val);
        } else if (key == "waits-for.d") {
            add(e.line, "Unit", "WantsD", scalar_value(val));
        } else if (key == "depends-on.d") {
            add(e.line, "Unit", "RequiresD", scalar_value(val));
        } else if (key == "depends-ms.d") {
            add(e.line, "Unit", "MilestonesD", scalar_value(val));
        } else if (key == "depends-ms") {
            add(e.line, "Unit", "Milestones", val);
        } else if (key == "after") {
            add(e.line, "Unit", "After", val);
        } else if (key == "before") {
            add(e.line, "Unit", "Before", val);
        } else if (key == "pid-file") {
            add(e.line, "Service", "PIDFile", scalar_value(val));
        } else if (key == "chain-to") {
            add(e.line, "Service", "ChainTo", scalar_value(val));
        } else if (key == "always-chain") {
            add(e.line, "Service", "AlwaysChain", val);
        } else if (key == "ready-notification") {
            std::string rv = scalar_value(val);
            if (rv.compare(0, 7, "pipefd:") == 0) {
                const std::string num = rv.substr(7);
                char *end = nullptr;
                long fd = std::strtol(num.c_str(), &end, 10);
                if (num.empty() || end == nullptr || *end != '\0' || fd < 0 || fd > 1023) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.READY_PIPE", e.line, key,
                             "ready-notification pipefd expects an fd number 0..1023");
                } else {
                    uf.spec.ready_pipe_fd = static_cast<int>(fd);
                }
            } else if (rv.compare(0, 8, "pipevar:") == 0 && rv.size() > 8) {
                uf.spec.ready_pipe_var = rv.substr(8);
            } else {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.READY_PIPE", e.line, key,
                         "ready-notification expects pipefd:N or pipevar:NAME");
            }
        } else if (key == "oom-score-adj") {
            int v = parse_int(scalar_value(val), uf.spec.oom_score_adj);

            if (v < -1000 || v > 1000) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.OOMADJ", e.line, key,
                         "oom-score-adj must be between -1000 and 1000");
            } else {
                uf.spec.oom_score_adj = v;
            }
        } else if (key == "capabilities") {
            CapabilityIab parsed;
            std::string err;

            if (!parse_capability_iab(scalar_value(val), parsed, err)) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.CAPS", e.line, key, err);
            } else if (e.append && uf.spec.capabilities_set) {
                uf.spec.capabilities.inheritable |= parsed.inheritable;
                uf.spec.capabilities.ambient |= parsed.ambient;
                uf.spec.capabilities.blocked |= parsed.blocked;
            } else {
                uf.spec.capabilities = parsed;
                uf.spec.capabilities_set = true;
            }
        } else if (key == "securebits") {
            unsigned long parsed = 0;
            std::string err;

            if (!parse_securebits(scalar_value(val), parsed, err)) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.CAPS", e.line, key, err);
            } else if (e.append) {
                uf.spec.securebits |= parsed;
            } else {
                uf.spec.securebits = parsed;
            }
        } else if (key == "socket-listen" || key == "socket-permissions" ||
                   key == "socket-uid" || key == "socket-gid") {
            add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNSUPPORTED", e.line, key,
                     key + "= is recognised; use a .socket unit with ListenStream=");
        } else if (key == "load-options" || key == "inittab-id" ||
                   key == "inittab-line" || key == "log-buffer-size") {
            add_diag(uf, Severity::Warning, "FARO.W.UNIT.UNSUPPORTED", e.line, key,
                     key + "= is recognised but only relevant to dinit's own loader");
        } else if (key == "consumer-of") {
            uf.spec.consumer_of = strip_unit_suffix(scalar_value(val));
            uf.spec.log_to = uf.spec.consumer_of;
        } else if (key == "faro-log-to") {
            uf.spec.log_to = strip_unit_suffix(scalar_value(val));
        } else if (key == "ioprio") {
            std::string iop = lower_copy(scalar_value(val));
            if (iop == "none") {
                uf.spec.ioprio_class = 0;
                uf.spec.ioprio_data = 0;
                uf.spec.ioprio_set = true;
            } else if (iop == "idle") {
                uf.spec.ioprio_class = 3;
                uf.spec.ioprio_data = 0;
                uf.spec.ioprio_set = true;
            } else if (iop.compare(0, 12, "best-effort:") == 0) {
                int prio = parse_int(iop.substr(12), -1);

                if (prio < 0 || prio > 7) {
                    add_diag(uf, Severity::Error, "FARO.E.UNIT.IOPRIO", e.line, key,
                             "best-effort priority must be 0..7");
                } else {
                    uf.spec.ioprio_class = 2;
                    uf.spec.ioprio_data = prio;
                    uf.spec.ioprio_set = true;
                }
            } else if (iop.compare(0, 9, "realtime:") == 0) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.IOPRIO", e.line, key,
                         "realtime I/O priority is not supported; use idle or best-effort");
            } else {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.IOPRIO", e.line, key,
                         "ioprio expects none, idle, best-effort:0..7");
            }
        } else if (key == "options") {
            add(e.line, "Unit", "Options", val);
        } else if (key == "rlimit-addrspace") {
            add(e.line, "Service", "rlimit-as", scalar_value(val));
        } else if (key.compare(0, 7, "rlimit-") == 0) {
            add(e.line, "Service", key, scalar_value(val));
        } else if (key == "log-type") {
            std::string lt = lower_copy(scalar_value(val));
            if (lt == "none") {
                uf.spec.log_none = true;
            } else if (lt == "file") {
                uf.spec.log_none = false;
            } else {
                add_diag(uf, Severity::Warning, "FARO.W.UNIT.LOG", e.line, key,
                         "log-type=" + lt + " is not supported; faro writes a plain file");
            }
        } else if (key == "logfile" || key == "log-file") {
            uf.spec.logfile = scalar_value(val);
        } else if (key == "logfile-permissions") {
            char *end = nullptr;
            long mode = std::strtol(scalar_value(val).c_str(), &end, 8);
            if (end == nullptr || *end != '\0' || mode < 0 || mode > 0777) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.LOGFILE", e.line, key,
                         "logfile-permissions expects an octal mode");
            } else {
                uf.spec.logfile_mode = static_cast<int>(mode);
            }
        } else if (key == "logfile-uid") {
            uf.spec.logfile_uid = parse_int(scalar_value(val), uf.spec.logfile_uid);
        } else if (key == "logfile-gid") {
            uf.spec.logfile_gid = parse_int(scalar_value(val), uf.spec.logfile_gid);
        } else if (key == "faro-log-max-bytes") {
            std::string text = scalar_value(val);
            char *end = nullptr;
            errno = 0;
            unsigned long long n = std::strtoull(text.c_str(), &end, 10);

            if (text.empty() || text[0] == '-' || errno != 0 || end == nullptr ||
                *end != '\0') {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.LOGFILE", e.line, key,
                         "faro-log-max-bytes expects a non-negative byte count");
            } else {
                uf.spec.log_max_bytes = static_cast<uint64_t>(n);
            }
        } else if (key == "faro-log-rotate") {
            int n = parse_int(scalar_value(val), -1);

            if (n < 0 || n > 20) {
                add_diag(uf, Severity::Error, "FARO.E.UNIT.LOGFILE", e.line, key,
                         "faro-log-rotate expects 0..20");
            } else {
                uf.spec.log_rotate = n;
            }
        } else if (key == "log-buffer-size") {
            add_diag(uf, Severity::Warning, "FARO.W.UNIT.LOG", e.line, key,
                     "log-buffer-size is not supported; faro writes a plain file");
        } else if (key == "faro-description") {
            add(e.line, "Unit", "Description", scalar_value(val));
        } else if (key == "faro-group") {
            add(e.line, "Service", "Group", scalar_value(val));
        } else if (key == "faro-environment") {
            add(e.line, "Service", "Environment", scalar_value(val));
        } else if (key == "faro-requires-mounts-for") {
            add(e.line, "Service", "RequiresMountsFor", val);
        } else if (key == "faro-exec-start-pre") {
            append_or_add(e.line, "Service", "ExecStartPre", val, e.append);
        } else if (key == "faro-exec-start-post") {
            append_or_add(e.line, "Service", "ExecStartPost", val, e.append);
        } else if (key == "faro-exec-reload") {
            append_or_add(e.line, "Service", "ExecReload", val, e.append);
        } else if (key == "faro-exec-stop-post") {
            append_or_add(e.line, "Service", "ExecStopPost", val, e.append);
        } else if (key == "faro-notify") {
            if (bool_value(val)) {
                add(e.line, "Service", "Type", "notify");
                uf.spec.type = SvcType::Notify;
            }
        } else if (key == "faro-notify-access") {
            add(e.line, "Service", "NotifyAccess", scalar_value(val));
        } else if (key == "faro-watchdog-sec") {
            add(e.line, "Service", "WatchdogSec", val);
        } else if (key == "faro-remain-after-exit") {
            add(e.line, "Service", "RemainAfterExit", val);
        } else if (key == "faro-before-local-fs") {
            add(e.line, "Service", "BeforeLocalFS", val);
        } else if (key == "faro-success-exit-status") {
            add(e.line, "Service", "SuccessExitStatus", val);
        } else if (key == "faro-restart-prevent-exit-status") {
            add(e.line, "Service", "RestartPreventExitStatus", val);
        } else if (key == "faro-restart-force-exit-status") {
            add(e.line, "Service", "RestartForceExitStatus", val);
        } else if (key == "faro-kill-signal") {
            add(e.line, "Service", "KillSignal", scalar_value(val));
        } else if (key == "faro-final-kill-signal") {
            add(e.line, "Service", "FinalKillSignal", scalar_value(val));
        } else if (key == "faro-failure-conditions") {
            add(e.line, "Service", "failure-conditions", scalar_value(val));
        } else if (key == "faro-kill-mode") {
            add(e.line, "Service", "KillMode", scalar_value(val));
        } else if (key == "faro-send-sigkill") {
            add(e.line, "Service", "SendSIGKILL", val);
        } else if (key == "faro-umask") {
            add(e.line, "Service", "UMask", scalar_value(val));
        } else if (key == "faro-start-limit-burst") {
            add(e.line, "Service", "StartLimitBurst", val);
        } else if (key == "faro-unit") {
            add(e.line, "Timer", "Unit", scalar_value(val));
        } else if (key == "faro-on-boot" || key == "faro-on-startup" ||
                   key == "faro-on-active" || key == "faro-on-unit-active" ||
                   key == "faro-on-unit-inactive") {
            std::string mapped = key == "faro-on-boot" ? "OnBootSec" :
                                 key == "faro-on-startup" ? "OnStartupSec" :
                                 key == "faro-on-active" ? "OnActiveSec" :
                                 key == "faro-on-unit-active" ? "OnUnitActiveSec" :
                                                               "OnUnitInactiveSec";
            add(e.line, "Timer", mapped, val);
        } else if (key == "faro-on-calendar") {
            add(e.line, "Timer", "OnCalendar", val);
        } else if (key == "faro-accuracy-sec") {
            add(e.line, "Timer", "AccuracySec", val);
        } else if (key == "faro-randomized-delay-sec") {
            add(e.line, "Timer", "RandomizedDelaySec", val);
        } else if (key == "faro-remain-after-elapse") {
            add(e.line, "Timer", "RemainAfterElapse", val);
        } else if (key == "faro-persistent") {
            add(e.line, "Timer", "Persistent", val);
        } else if (key == "faro-service") {
            add(e.line, "Socket", "Service", scalar_value(val));
        } else if (key == "faro-listen-stream") {
            add(e.line, "Socket", "ListenStream", scalar_value(val));
        } else if (key == "faro-listen-datagram") {
            add(e.line, "Socket", "ListenDatagram", scalar_value(val));
        } else if (key == "faro-listen-fifo") {
            add(e.line, "Socket", "ListenFIFO", scalar_value(val));
        } else if (key == "faro-listen-netlink") {
            add(e.line, "Socket", "ListenNetlink", scalar_value(val));
        } else if (key == "faro-listen-sequential-packet") {
            add(e.line, "Socket", "ListenSequentialPacket", scalar_value(val));
        } else if (key == "faro-accept") {
            add(e.line, "Socket", "Accept", val);
        } else if (key == "faro-socket-mode") {
            add(e.line, "Socket", "SocketMode", scalar_value(val));
        } else if (key == "faro-listen-backlog") {
            add(e.line, "Socket", "ListenBacklog", val);
        } else if (key == "faro-socket-user") {
            add(e.line, "Socket", "SocketUser", scalar_value(val));
        } else if (key == "faro-socket-group") {
            add(e.line, "Socket", "SocketGroup", scalar_value(val));
        } else if (key == "faro-reuse-port") {
            add(e.line, "Socket", "ReusePort", val);
        } else if (key == "faro-free-bind") {
            add(e.line, "Socket", "FreeBind", val);
        } else if (key == "faro-pass-credentials") {
            add(e.line, "Socket", "PassCredentials", val);
        } else if (key == "faro-bind-ipv6-only") {
            add(e.line, "Socket", "BindIPv6Only", scalar_value(val));
        } else if (key == "faro-file-descriptor-name") {
            add(e.line, "Socket", "FileDescriptorName", scalar_value(val));
        } else if (key == "faro-symlinks") {
            add(e.line, "Socket", "Symlinks", val);
        } else if (key.compare(0, 5, "faro-") == 0) {
            add_diag(uf, Severity::Error, "FARO.E.UNIT.EXT", e.line, key,
                     "unknown faro extension key");
        } else if (is_sandbox_key(key)) {
            add(e.line, "Service", key, val);
        } else {
            add(e.line, uf.kind == UnitKind::Timer ? "Timer" :
                          uf.kind == UnitKind::Socket ? "Socket" :
                          uf.kind == UnitKind::Target ? "Unit" : "Service",
                key, val);
        }
    }

    if (!explicit_type && uf.kind == UnitKind::Service && uf.spec.type == SvcType::Notify) {
        add(0, "Service", "Type", "notify");
    }

    for (const auto &p : ini.problems) {
        add_diag(uf, Severity::Error, "FARO.E.UNIT.SYNTAX", p.line, "", p.message);
    }


    apply_ini(uf, ini);
    return uf;
}

}  // namespace faro
