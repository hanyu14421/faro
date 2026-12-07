# Compatibility

Faro takes dinit's runtime model and dinit's flat file format. This document
states what is accepted, what actually does something, and what will never
happen. `docs/SPEC.md` is the authoritative key-by-key contract; this page is
the short compatibility view.

## Permanent "no"

These are design decisions, not missing features.

| feature | verdict | reason |
|---|---|---|
| systemd-style sandboxing (`ProtectSystem=`, `PrivateTmp=`, `CapabilityBoundingSet=`, `SystemCallFilter=`, …) | **never** | isolation is the container's or VM's job; a supervisor that pretends to sandbox invites false confidence |
| binary log format | **never** | logs must be greppable and tail-able with coreutils; no journal file format, no index |
| cgroup resource limits (`MemoryMax=`, `CPUQuota=`, `TasksMax=`, `IOWeight=`) | **never** | policy belongs to whoever owns the cgroup tree; faro only joins existing leaves |
| D-Bus API, polkit, `sd_journal` | **never** | no library dependency, no daemon-to-daemon protocol |
| five-state systemd model, job objects, `cancel` of a job | **never** | dinit's target model is smaller and easier to reason about |
| `BusName=`, `Forking=`, `Idle=` | **never** | no D-Bus, no forking detection |
| per-service mount namespaces, autofs, udev hotplug | **never** | faro manages mounts as units, not as a device-discovery system |

## Explicit limits

- Service templates are supported for `base@argument` service instances.  Other
  unit kinds cannot be parameterised.  `start`, `stop`, `restart`, `status`,
  `enable`, and boot links instantiate on demand; `list` can only show instances
  that already exist because it does not enumerate possible arguments.  Template
  `Before=`, `RequiresMountsFor=`, and log targets are resolved on instantiation;
  invalid instance names and failed recursive instantiations are rejected without
  leaving partial units behind.

## Supported now

The runtime is dinit syntax, not a systemd INI compatibility layer.

- Service types: `process`, `scripted`, `bgprocess`, `triggered`, `internal`;
  `base@argument` service templates with `$1` substitution;
  `type = notify` waits for `READY=1`.
- Process control: `command`, `stop-command`, `working-dir`, `run-as`,
  `faro-group`, `env-file`, `faro-environment`, `nice`, `ioprio`, `rlimit-*`,
  `capabilities`, `securebits`, `term-signal`, `faro-kill-signal`,
  `faro-final-kill-signal`, `faro-umask`.
  `capabilities` and `securebits` are dinit's process credential keys, not a
  systemd sandbox layer; `no-new-privs` remains an `options` flag.
- Lifecycle: `restart` (`yes|no|on-failure`), `restart-delay`,
  `restart-limit-count`, `restart-limit-interval`, `smooth-recovery`,
  `start-timeout`, `stop-timeout`, `faro-remain-after-exit`,
  `faro-success-exit-status`, `faro-restart-prevent-exit-status`,
  `faro-restart-force-exit-status`, `faro-failure-conditions`, `faro-kill-mode`,
  `faro-send-sigkill`.
- Graph: `depends-on`, `waits-for`, `depends-ms`, `prepared-by`, `after`,
  `before`,
  `waits-for.d`, `depends-on.d`, `depends-ms.d`, `faro-requires-mounts-for`;
  `add-dep` / `rm-dep` at runtime (running dependents allowed; a running
  dependent can only gain a hard dependency that is already started; hard and
  milestone additions are cycle-checked and the last activation edge releases
  a dependency-only service; `need`/`regular`, `waits-for`, and
  `milestone` aliases are accepted).
- Pins: `start --pin` / `stop --pin`, `pin UNIT started|stopped`; a start pin
  propagates `dept_pinned` through hard dependencies and the derived flags are
  rebuilt after graph edits and reload, as in dinit.
- dinit filenames: extensionless service files are loaded as services;
  `type = internal` makes a target. `.service`/`.target` suffixes remain valid.
- Commands: `faro-exec-start-pre`, `faro-exec-start-post`, `faro-exec-reload`,
  `faro-exec-stop-post`; `chain-to`, `always-chain`.
- Logging: `logfile`, `logfile-uid`, `logfile-gid`, `logfile-permissions`,
  `log-type = none|file`, `faro-log-max-bytes` / `faro-log-rotate` main-start rotation; `consumer-of`
  and `faro-log-to` share a target log; `catlog UNIT [LINES]` prints a bounded
  tail instead of only the path.
- Readiness: `ready-notification = pipefd:N|pipevar:NAME`; `$NOTIFY_SOCKET`
  with `READY=1`, `STATUS=`, `WATCHDOG=1`,
  `RELOADING=`, `STOPPING=`, `MAINPID=`, `ERRNO=`; `faro-notify-access`,
  `faro-watchdog-sec`; no libsystemd link.
- Control: `faro-ctl` over line-delimited JSON and dinit control-protocol v6
  binary packets on the same socket (auto-detected by the first byte);
  `hello`, `ping`, `version`,
  `help`, `status`, `list`, `is-started`, `is-failed`, `catlog`, `environment`,
  `reload`, `exec-reload`, `query-load-mech`, `start`, `stop`, `restart`,
  `release`, `wake`, `pin`, `unpin`,
  `signal`, `settrigger`/`unsettrigger` (also `trigger`/`untrigger`),
  `getallenv`, `listenenv`, `setenv`, `unsetenv`, `shutdown`, `add-dep`, `rm-dep`,
  `enable`,
  `disable`, `is-enabled`, `mask`, `unmask`, `unload`, `subscribe`.  `status`
  reports `pin` as `none`/`stopped`/`started`, not only a boolean.
- Boot: `boot.d` activation, generated `faro-boot.target` and
  `local-fs.target`, `faro-before-local-fs`, recovery mode, early boot
  S0–S8, PID 1 shutdown sweep and optional shutdown hook.
- Mounts: `type = mount` with `what`, `where`, `fstype`, `options`,
  `faro-mount-lazy`, `faro-mount-auto`, `faro-mount-timeout`,
  `faro-mount-device-wait`, `faro-mount-critical`,
  `faro-mount-failure = emergency|continue`; `/etc/fstab` import, `noauto`,
  device identifiers, nested parent dependencies, async helper, `local-fs.target`.
- Swap: `type = swap` with `what`, `options` (`sw`, `pri=`, `discard`),
  `faro-swap-auto`; fstab swap import and direct `swapon(2)` / `swapoff(2)`.
- Timers: `faro-unit`, `faro-on-boot`, `faro-on-startup`, `faro-on-active`,
  `faro-on-unit-active`, `faro-on-unit-inactive`, `faro-on-calendar`,
  `faro-accuracy-sec`, `faro-randomized-delay-sec`,
  `faro-remain-after-elapse`, `faro-persistent`.
- Sockets: unix/TCP/UDP/FIFO/netlink/seqpacket listeners, `faro-accept`,
  `faro-service`, fd passing, `faro-listen-backlog`, `faro-reuse-port`,
  `faro-free-bind`, `faro-bind-ipv6-only`, `faro-pass-credentials`,
  `faro-file-descriptor-name`, `faro-symlinks`, socket ownership/mode.
- cgroup placement: `run-in-cgroup` and `--cgroup-path` join an existing v2
  leaf; faro never creates, limits or deletes a cgroup. `control-group` stop
  waits for an empty cgroup, applies the timeout/final-signal policy, and
  reports unreadable or read-error `cgroup.procs` instead of assuming it is
  empty.
- Diagnostics: `faro-check` with the stable codes listed in `SPEC.md` §5.

## Recognised, not applied

| directive / feature | current behaviour |
|---|---|
| `log-type`, `log-file` | accepted; output is always plain text under `<log-dir>/<unit>.log` |
| `options` | parsed flags; `kill-all-on-stop` maps to `faro-kill-mode = control-group` (cgroup-wide and waits for an empty cgroup when `run-in-cgroup` is set, otherwise process-group); console/log ownership remains faro-managed |
| `x-systemd.*` fstab options | ignored unless mapped to a real faro key |
| automount / autofs | not implemented; mount units and fstab only |
| `fuser -k`-style forced unmount | not built in; shutdown uses normal unmount then `MNT_DETACH` |
| all-filesystem fsck | not part of boot; only root fsck belongs to S5.1 |

## Name mapping

Faro uses dinit syntax directly. This table is for migrations from an old
systemd-style unit file; it is not a second accepted syntax.

| faro / dinit key | old systemd spelling |
|---|---|
| `type = process` | `Type=process` |
| `command =` | `ExecStart=` |
| `stop-command =` | `ExecStop=` |
| `working-dir =` | `WorkingDirectory=` |
| `run-as =` | `User=` |
| `env-file =` | `EnvironmentFile=` |
| `depends-on =` | `Requires=` |
| `waits-for =` | `Wants=` (now waits for startup to finish) |
| `depends-ms =` | mapped to a milestone dependency |
| `before` / `after` | `Before=` / `After=` |
| `restart` (`always` / `on-failure`) | `Restart=always` / `Restart=on-failure` |
| `restart-delay` | `RestartSec=` |
| `restart-limit-count` | `StartLimitBurst=` |
| `restart-limit-interval` | `StartLimitIntervalSec=` |
| `start-timeout` / `stop-timeout` | `TimeoutStartSec=` / `TimeoutStopSec=` |
| `faro-description` | `Description=` in `[Unit]` |
| `faro-environment` | `Environment=` |
| `faro-exec-start-pre` / `faro-exec-start-post` / `faro-exec-reload` / `faro-exec-stop-post` | `ExecStartPre=` / `ExecStartPost=` / `ExecReload=` / `ExecStopPost=` |
| `faro-notify` | `Type=notify` |
| `faro-kill-signal` / `faro-final-kill-signal` | `KillSignal=` / `FinalKillSignal=` |
| `faro-unit` (timer target) | `[Timer] Unit=` |
| `faro-on-calendar` | `OnCalendar=` |
| `faro-service` (socket target) | `[Socket] Service=` |
| `faro-listen-stream` | `ListenStream=` |
| `dinitctl enable` | `faro-ctl enable` |
| `dinitctl mask` | `faro-ctl mask` |

## Behavioural differences we keep on purpose

- `faro-ctl enable` creates the `boot.d` link **and** starts the unit, like
  dinit; unlike systemd, `enable` is not purely declarative.
- `start` on a `STOPPED` unit that failed clears the failure flag; `wake` exists
  for scripts that want to be explicit.
- A `waits-for` dependency that fails does not fail the dependent; the
  dependent still starts when the attempt finishes.
- `reload UNIT` re-reads that unit's definition without running `ExecReload`
  or changing its PID/state; `exec-reload UNIT` runs the reload hook.  The
  no-argument `reload` re-reads all definitions and imports new fstab entries.
- `reload` is definition-only: it imports new fstab entries and units but does
  not mount or start them. A removed entry is not unmounted. Reload still
  reinstantiates stopped template instances that remain referenced by an
  active unit's dependency and ordering lists, so those references are not
  silently lost. A reload that would introduce a hard dependency cycle is
  rejected before any live unit state is moved, matching dinit's load-time
  refusal.
- `list --templates` adds the on-disk template bases (`app@`) to the normal
  loaded-unit list.  Template arguments are caller-supplied, so there is no
  finite enumeration of every possible instance.
- Mount failure policy has no `ignore`: `continue` records the failure and lets
  boot proceed, while `emergency` fails the boot transaction and enters
  recovery. An invalid policy value fails closed as `emergency`.
- Swap and mounts are units with real teardown; shutdown does not pretend an
  unsuccessful unmount succeeded.
