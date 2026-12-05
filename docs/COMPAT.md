# Compatibility

Faro takes dinit's runtime model and systemd's file format. This table states
what is accepted, what does something, and what will never happen.

## Permanent "no"

These are not missing features; they are design decisions.

| feature | verdict | reason |
|---|---|---|
| sandboxing (`ProtectSystem=`, `PrivateTmp=`, `NoNewPrivileges=`, `CapabilityBoundingSet=`, `SystemCallFilter=`, …) | **never** | isolation is the container's or VM's job; a supervisor that pretends to sandbox invites false confidence |
| binary log format | **never** | logs must be greppable and tail-able with coreutils; no journal file format, no index |
| cgroup resource limits (`MemoryMax=`, `CPUQuota=`, `TasksMax=`, `IOWeight=`) | **never** | policy belongs to whoever owns the cgroup tree; faro only joins existing leaves |
| D-Bus API, polkit, `sd_journal` | **never** | no library dependency, no daemon-to-daemon protocol |
| five-state systemd model, job objects, `cancel` of a job | **never** | dinit's target model is smaller and easier to reason about |
| `BusName=`, `Forking=`, `Idle=` | **never** | no D-Bus, no forking detection |

## Supported now (M0)

See `docs/SPEC.md` §4 for the directive table. In short: `Type=process`,
`Type=scripted`/`oneshot`, `ExecStart`, `ExecStartPre`, `WorkingDirectory`,
`User`, `Group`, `Environment`, `EnvironmentFile`, `Restart`, `RestartSec`,
`restart-limit-count`, `RemainAfterExit`, `KillSignal`, `TimeoutStopSec`,
`TimeoutStartSec`, `ExecReload`, `SuccessExitStatus`, `RestartPreventExitStatus`,
`RestartForceExitStatus`, `UMask`, `Nice`, `KillMode`, `SendSIGKILL`,
`FinalKillSignal`, `smooth-recovery`, `Type=notify`, `NotifyAccess`,
`WatchdogSec` (native `sd_notify` protocol, no libsystemd link),
`ExecStartPost`, `stop-command`, `term-signal`, `restart-delay`,
`.target` activation-only units (no process; start pulls Requires/Wants),
`Requires`, `Wants`, `After`, `Description`; plus `reload`, `add-dep`, `rm-dep`,
`enable`/`disable` (`boot.d`), `mask`/`unmask` (`mask.d` → `/dev/null`),
`unload`, `failure-conditions`, `subscribe` event stream, socket units (activation with `Accept=no|yes`, fd passing),
timer units (`OnBootSec=`/`OnActiveSec=`/`OnUnitInactiveSec=` and the
calendar subset), early boot stages (PID 1 only), cgroup placement (`run-in-cgroup=` / `--cgroup-path`, join-only),
manager environment file and `faro-ctl environment`.

## Recognised, arriving later

| directive / feature | milestone |
|---|---|


| `PIDFile` | M2 |
| Timer and Socket units | M4/M5 |
| `Timer` units (`OnCalendar` weekday/date/lists/steps, monotonic including `OnStartupSec`/`OnUnitActiveSec`, `AccuracySec`, `RandomizedDelaySec`, `RemainAfterElapse`, `Persistent`) | M4 |
| `Socket` units (`ListenStream`/`Datagram`/`FIFO`/`Netlink`, `Accept=`, FD passing, `ReusePort`, `FreeBind`, `BindIPv6Only`, `PassCredentials`, ownership, `FileDescriptorName`, `Symlinks`, `ListenSequentialPacket`, queued `Accept=yes`) | M5 |

| early boot stages S0–S9 | M1–M3 |

## Name mapping

| dinit | faro |
|---|---|
| service description | `Description=` in `[Unit]` |
| `type = process` | `Type=process` |
| `command =` | `ExecStart=` |
| `depends-on` | `Requires=` |
| `waits-for` | `Wants=` |
| `before`/`after` | `Before=` / `After=` (both enforced) |
| `restart` (`always`/`on-failure`) | `Restart=always` / `Restart=on-failure` |
| `restart-delay` | `RestartSec=` |
| `restart-limit-count` | `restart-limit-count=` (kept verbatim) |
| `smooth-recovery` | `smooth-recovery=` (kept verbatim) |
| `run-in-cgroup` | `run-in-cgroup=` (kept verbatim) |
| `dinitctl enable` | `faro-ctl enable` (M2) |
| `dinitctl mask` | `faro-ctl mask` (M2) |

## Behavioural differences we keep on purpose

- `faro-ctl enable` will create the `boot.d` link *and* start the unit, like
  dinit; unlike systemd, `enable` is not purely declarative.
- `start` on a `STOPPED` unit that failed clears the failure flag; `wake` exists
  for scripts that want to be explicit.
- A `Wants=` dependency that fails does not fail the dependent, but the
  dependent's `state` will show it started anyway — the graph is not rewritten.
