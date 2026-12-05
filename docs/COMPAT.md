# Compatibility

Faro takes dinit's runtime model and dinit's flat file format. This table states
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

faro now uses dinit syntax directly. The table records the old systemd spelling
for anyone migrating an existing unit file.

| dinit key | old systemd spelling |
|---|---|
| `type = process` | `Type=process` |
| `command =` | `ExecStart=` |
| `stop-command =` | `stop-command=` |
| `working-dir =` | `WorkingDirectory=` |
| `run-as =` | `User=` |
| `env-file =` | `EnvironmentFile=` |
| `depends-on =` | `Requires=` |
| `waits-for =` | `Wants=` (now waits for startup to finish) |
| `depends-ms =` | no direct equivalent |
| `before` / `after` | `Before=` / `After=` |
| `restart` (`always`/`on-failure`) | `Restart=always` / `Restart=on-failure` |
| `restart-delay` | `RestartSec=` |
| `restart-limit-count` | `StartLimitBurst=` |
| `restart-limit-interval` | `StartLimitIntervalSec=` |
| `start-timeout` / `stop-timeout` | `TimeoutStartSec=` / `TimeoutStopSec=` |
| `faro-description` | `Description=` in `[Unit]` |
| `faro-environment` | `Environment=` |
| `faro-exec-start-pre` / `faro-exec-start-post` / `faro-exec-reload` / `faro-exec-stop-post` | `ExecStartPre=` / `ExecStartPost=` / `ExecReload=` / `ExecStopPost=` |
| `faro-notify` | `Type=notify` |
| `faro-kill-signal` / `faro-final-kill-signal` | `KillSignal=` / `FinalKillSignal=` |
| `faro-failure-conditions` | `failure-conditions=` |
| `faro-unit` (timer target) | `[Timer] Unit=` |
| `faro-on-calendar` | `OnCalendar=` |
| `faro-service` (socket target) | `[Socket] Service=` |
| `faro-listen-stream` | `ListenStream=` |
| `dinitctl enable` | `faro-ctl enable` |
| `dinitctl mask` | `faro-ctl mask` |

## Behavioural differences we keep on purpose

- `faro-ctl enable` will create the `boot.d` link *and* start the unit, like
  dinit; unlike systemd, `enable` is not purely declarative.
- `start` on a `STOPPED` unit that failed clears the failure flag; `wake` exists
  for scripts that want to be explicit.
- A `Wants=` dependency that fails does not fail the dependent, but the
  dependent's `state` will show it started anyway — the graph is not rewritten.
