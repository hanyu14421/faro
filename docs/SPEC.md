# Faro behaviour specification

This document is the contract. Where the implementation has gaps, this file is
right and the code is wrong.

## 1. Service state model

Four states only — this is dinit's model, not systemd's five:

| state | meaning |
|---|---|
| `STOPPED` | not running, `pid == 0` |
| `STARTING` | a start command is in flight (`ExecStartPre`, or the service itself has not confirmed) |
| `STARTED` | running (or, for `scripted` with `RemainAfterExit=yes`, finished successfully) |
| `STOPPING` | a stop command is in flight, the process has been signalled |

`failed` is an orthogonal flag, not a state. A service can be `STOPPED` and
`failed`, or `STOPPED` and healthy. Failure carries a *reason*: exit status,
signal, timeout, `ExecStartPre` failure, or a broken dependency.

`target` is the direction the manager has been asked to move the service
(`STOPPED` or `STARTED`). `pinned` is the user's "do not start this" switch.
These are dimensions, not states; do not fold them into the state enum.

Cancellation is not a job. Reversing a pending start is "set target to STOPPED";
reversing a pending stop is "set target to STARTED". There is no job object, no
operation id, no cancel API (M0: `cancel` is intentionally absent).

## 2. Process model

| `Type=` | behaviour |
|---|---|
| `process` | the service is the direct child; `STARTED` once the fork succeeded; restart policy applies on exit |
| `scripted` | the service is a command that runs to completion; `STARTED` on exit 0; with `RemainAfterExit=yes` it stays `STARTED` without a process; without it the unit ends `STOPPED` |
| `oneshot` | accepted as an alias of `scripted` |
| `notify` | process type that becomes `STARTED` on `READY=1` from the notification socket |

Not supported, by decision: `dbus`, `idle`, `forking`. `bgprocess`/`PIDFile` are
recognised directives but not implemented.

Unit kinds are `.service`, `.timer`, `.socket` and `.target`. A target has no
process and no `[Service]` section: starting it pulls its `Requires=`/`Wants=`
in dependency order, then marks the target `STARTED`; stopping it only changes
the target to `STOPPED`, leaving already-started services alone. Targets can be
enabled/masked like services.

`ExecStartPre=` runs before the main command and must exit 0; a failure does not
repeat that command, but the whole start may be retried by `Restart=`.
`ExecStartPost=` runs after the main command is spawned; a failure fails the start.
Auxiliary commands (`ExecStartPre`, `ExecStartPost`, `ExecReload`, `ExecStop`,
`ExecStopPost`) have their own `aux_pid`; they never overwrite the owned main
`pid`, so a stop issued after `ExecStartPost` still signals the real service.

## 3. Dependencies and activation

Three relationship kinds, all names normalised by dropping `.service`:

- `Requires=` — hard. If a required unit cannot start, the dependent fails.
- `Wants=` — soft. The dependent starts the wanted unit but does not fail with it.
- `After=` — ordering only, never activation: a unit waits while an ordered dependency is still activating, but an inactive unit is not pulled in.
- `Before=` — the reverse ordering; it is resolved into `After=` on the target at load time.

Activation is explicit and cascading: starting a unit starts what it requires
and wants, in dependency order. Stopping a hard dependency stops the dependents
that require it.

`release` and `pin` are the two ways to say "the user, not the graph, decides":

- `pin UNIT` — stop it now and forbid automatic or explicit starts until unpinned.
- `unpin UNIT` — allow starts again.
- `wake UNIT` — clear the "stopped because of failure" state and try again.

At startup the manager starts every unit linked from `<units>/boot.d`
(`enable` maintains those links). `enable` creates the link **and** asks the
unit to start, like dinit; `disable` removes the link but leaves a running
service alone.

`mask` creates `<units>/mask.d/<name>.service -> /dev/null`; the loader refuses
to load masked names entirely, so they cannot be started by command, by
dependency or at boot. A running unit must be stopped before masking.
`unmask` removes the link and reloads. `unload` drops a stopped unit from memory
without touching its file.

## 4. Unit file syntax

systemd INI: `[Unit]`, `[Service]`, `[Install]`. Keys are systemd's where
semantics match; lowercase-hyphenated keys are dinit extensions. On conflict,
lifecycle and dependency semantics come from dinit, syntax from systemd.

### `[Unit]`

| key | status |
|---|---|
| `Description=` | supported |
| `Requires=`, `Wants=`, `After=` | supported (After is enforced during activation) |
| `Before=` | supported (resolved into the target's After list) |
| `Conflicts=` | M2 |

### `[Service]`

| key | status |
|---|---|
| `Type=process\|scripted\|oneshot\|notify` | supported (`notify` waits for `READY=1`) |
| `ExecStart=` | required; argv is split honouring quotes and backslashes |
| `ExecStartPre=` | supported (single command) |
| `ExecStartPost=` | supported (runs after the main command starts; failure fails the start) |
| `ExecStopPost=` | supported; runs after stop (including a killed main process) and before STOPPED; failure is only a warning |
| `WorkingDirectory=` | supported |
| `User=`, `Group=` | supported (name lookup, group list reset when dropping root) |
| `Environment=`, `EnvironmentFile=` | supported |
| `Restart=no\|on-failure\|always\|on-success\|on-abnormal\|on-abort` | supported |
| `RestartSec=` | supported |
| `StartLimitIntervalSec=`, `StartLimitBurst=` | supported: sliding start window; interval 0 keeps the legacy lifetime `restart_limit` |
| `SuccessExitStatus=` | supported (numeric codes and signal names) |
| `RestartPreventExitStatus=`, `RestartForceExitStatus=` | supported |
| `restart-limit-count=` | dinit extension, supported |
| `RemainAfterExit=` | supported for `scripted` |
| `KillSignal=`, `TimeoutStopSec=`, `TimeoutStartSec=` | supported (`TimeoutStartSec=` kills a stuck `ExecStartPre`/main/`ExecStartPost` phase and marks the start failed) |
| `NotifyAccess=` | `main` (default) or `all` (main or any descendant may notify) |
| `WatchdogSec=` | supported for `Type=notify`; missed `WATCHDOG=1` sends `SIGABRT` to the main process |
| `KillMode=` | `control-group` (default), `mixed`, `process`; `mixed` sends the stop signal to the main process and the final signal to the group |
| `SendSIGKILL=`, `FinalKillSignal=` | supported (`SendSIGKILL=no` leaves the process alone after the stop timeout) |
| `smooth-recovery=` | supported: process restarts while dependents keep running |
| `stop-command=` | supported for `scripted` with `RemainAfterExit=` (replaces signalling) |
| `ExecReload=` | supported; run by `faro-ctl reload UNIT` without changing state |
| `UMask=`, `Nice=` | supported (applied in the child before exec) |
| `term-signal=` | supported (stop signal, falls back to `KillSignal=` then `SIGTERM`) |
| `restart-delay=` | supported (alias of `RestartSec=`) |
| `failure-conditions=` | `none` / `process-stops` / `process-fails` (default), enforced |
| `PIDFile=`, `stop-timeout=` | recognised, not implemented yet |
| `run-in-cgroup=` | recognised; placement lands in M4 |

Readiness notification uses a per-unit abstract Unix datagram socket in
`$NOTIFY_SOCKET` (`@faro-notify/<manager-pid>/<unit-index>/<generation>`).
No libsystemd is linked. Supported fields: `READY=1`, `STATUS=`,
`WATCHDOG=1`, `RELOADING=0|1`, `STOPPING=1`, `MAINPID=`, `ERRNO=`. Messages
from a pid other than the accepted set are ignored with a warning. The socket
requires `SO_PASSCRED`; truncated datagrams (`MSG_TRUNC`/`MSG_CTRUNC`) are
dropped. `MAINPID=` is accepted only for a process that is the sender, a
descendant of the old main pid, or a child already owned by this unit, and
never for pid 1 or the manager. A `Type=notify` service that exits before
`READY=1`, or exceeds `TimeoutStartSec=` while waiting, fails the start.

### `[Install]`

`WantedBy=` is stored; symlink management arrives with enable/disable.

## 5. Diagnostics

Stable codes, `faro-check` and the manager agree on them:

| code | severity | meaning |
|---|---|---|
| `FARO.E.UNIT.SYNTAX` | error | malformed INI |
| `FARO.E.UNIT.OPEN` | error | file cannot be read |
| `FARO.E.UNIT.TYPE` | error | unknown or unimplemented `Type=` |
| `FARO.E.UNIT.EXEC` | error | `ExecStart=` missing |
| `FARO.E.UNIT.ENV` | error | `Environment=` without `=` |
| `FARO.E.UNIT.RESTART` | error | unknown `Restart=` |
| `FARO.E.UNIT.KIND` | error | `.socket` unit, or `[Timer]`/`[Service]` in the wrong kind |
| `FARO.E.TIMER.EMPTY` | error | timer without any trigger |
| `FARO.E.TIMER.EXEC` | error | `ExecStart=` inside a `.timer` |
| `FARO.E.TIMER.CALENDAR` | error | `OnCalendar=` outside the supported subset |
| `FARO.E.SOCKET.EMPTY` | error | socket without any `Listen` directive |
| `FARO.E.SOCKET.ACCEPT` | error | `Accept=yes` with multiple or non-stream listeners |
| `FARO.E.SOCKET.EXEC` | error | `ExecStart=` inside a `.socket` |
| `FARO.E.SOCKET.MANY` | error | more than 4 listen sockets in one unit |
| `FARO.E.SOCKET.USER` | error | `SocketUser=` cannot be resolved |
| `FARO.E.SOCKET.GROUP` | error | `SocketGroup=` cannot be resolved |
| `FARO.E.UNIT.CONDITION` | error | `failure-conditions=` not one of none/process-stops/process-fails |
| `FARO.E.UNIT.NICE` | error | `Nice=` outside -20..19 |
| `FARO.E.UNIT.NOTIFYACCESS` | error | `NotifyAccess=` not `main` or `all` |
| `FARO.W.UNIT.WATCHDOG` | warning | `WatchdogSec=` on a non-notify service |
| `FARO.E.UNIT.KILLMODE` | error | unknown `KillMode=` |
| `FARO.E.UNIT.MISSING_DEP` | error | dependency name not found |
| `FARO.E.UNIT.CYCLE` | error | dependency cycle |
| `FARO.E.UNIT.DUPLICATE` | error | two units with the same name |
| `FARO.E.SANDBOX.UNSUPPORTED` | error | any sandbox directive; never fixable |
| `FARO.W.UNIT.UNKNOWN` | warning | unknown key |
| `FARO.W.SOCKET.V6ONLY` | warning | `BindIPv6Only=` not default/both/ipv6-only |
| `FARO.E.SOCKET.SYMLINK` | error | `Symlinks=` with a non-unix listener |
| `FARO.W.TIMER.PERSISTENT` | warning | `Persistent=` without `OnCalendar=` |
| `FARO.W.UNIT.NOT_IN_M0` | warning | known dinit directive, later milestone |
| `FARO.W.UNIT.SECTION` | warning | unknown section |

`check` is read-only by default; `fix` (M3) proposes, never deletes, and never
touches a sandbox directive.

## 6. Environment

- Manager environment lives in `/etc/faro/environment` (override with
  `--environment FILE`), same syntax as the process environment: `NAME=VALUE`,
  `#` comments, `!clear`, `!unset NAME`, `!import`. It is loaded before units
  start; `!import` re-seeds from the inherited environment.
- `setenv`/`unsetenv` change the manager environment and affect only services
  started afterwards. Running services keep what they were spawned with.
- Service environment order: manager environment, then `Environment=`, then
  `EnvironmentFile=` (last file wins, `!clear` empties the service copy). This
  matches systemd: files override inline settings, and duplicate names are
  collapsed so the child never sees two PATH entries.
- `$VAR` and `${VAR}` are expanded in every `Exec*` argument after the
  service environment is assembled; `$$` is a literal dollar. Unknown names
  expand to empty. The dinit-style forms `${VAR:-word}`, `${VAR-word}`,
  `${VAR:+word}` and `${VAR+word}` are supported (word is literal, not
  re-expanded). `Environment=` and environment-file values are taken literally.
- `PATH` defaults to `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin`
  when the manager or unit does not provide one. Command lookup uses the
  service's own final `PATH`, not the manager's inherited environment, so
  `Environment=PATH=/opt/bin` works for a bare `ExecStart=mycmd`.
- A command that cannot be found exits 127; the unit sees the usual
  `FARO.E.UNIT.EXEC` failure path.
- `User=`/`Group=`: setgid, then supplementary groups, then setuid, in that
  order. Numeric IDs skip name lookup and keep the numeric group.

## 7. Logging

Text only. One file per unit under the log directory
(`<log-dir>/<unit>.log`), opened append, mode 0640, service stdout/stderr
redirected there. The manager never parses the stream to decide state.

Planned (M3): ring buffer per unit for `catlog` tail, size cap with rotation,
rate limiting with a dropped-line counter, and a `short` display format. A
binary journal format is permanently out of scope.

Disk failure must never take a service down: write errors are counted and
logged, the service keeps running.

## 8. cgroups

Placement only, implemented in M3:

- `run-in-cgroup=PATH` — join an **existing** cgroup-v2 leaf directory. `PATH`
  may be absolute or relative to `/sys/fs/cgroup`.
- `--cgroup-path PATH` sets a default for units without the directive.
- Validation before fork: directory exists, contains `cgroup.procs`, has no
  child cgroups (leaf). Failure = start failure with the reason logged; the file
  is not created. `faro-check` reports `FARO.E.CGROUP.PATH`.
- The child writes its own pid to `<path>/cgroup.procs` immediately before
  `exec`, so the placement cannot be lost to a manager restart.
- Never create cgroups, never write `cgroup.procs` into non-leaf groups,
- never set `MemoryMax`, `CPUQuota`, `TasksMax`, `IOWeight` or any controller
  knob. Those directives are rejected as sandbox keys.

Rationale: resource limits are policy; policy belongs to the container runtime
or the administrator, not to PID 1 (see dinit's position).

## 9. Environment detection

The manager must know what kind of world it booted into:

1. PID 1? `getpid() == 1` and `/proc/1/comm` matches our own name.
2. WSL? `/proc/sys/kernel/osrelease` containing `Microsoft` or `WSL`
   (the method Microsoft documents, and what systemd uses). Checked before
   every other container hint, so WSL wins over a distribution-supplied
   `$container`; kind is `wsl`.
3. Container? in order: `$container`, `/run/systemd/container`,
   `/run/.containerenv`, `/.dockerenv`, `/proc/1/cgroup` non-root entries,
   cgroup namespace (a cgroup path with `/` beyond the root slice). When no
   manager is identifiable the kind is just `container`; naming the runtime
   is a nicety, knowing we are contained is what drives behaviour.
4. cgroup version: presence of `/sys/fs/cgroup/cgroup.controllers`.

Behaviour matrix:

| capability | PID 1, bare metal | PID 1, container | not PID 1 (supervisor) |
|---|---|---|---|
| start/stop units | yes | yes | yes |
| early boot stages | yes | mount/sysctl skipped | skipped |
| `shutdown`, `reboot` | yes, then reboot(2) | yes, manager exits | yes, manager exits |
| reaping orphans | yes | yes | children only |
| cgroup placement | yes | yes | yes |

When PID 1 finishes a shutdown, it does not return to the kernel. After all
units stop it broadcasts `SIGTERM` to remaining processes, waits up to three
seconds, sends `SIGKILL`, and syncs (the same last-resort sweep as OpenRC and
systemd-shutdown). It then runs the first executable of `/etc/faro/shutdown-hook` and
`/usr/lib/faro/shutdown-hook` (argument `poweroff`, `halt` or `reboot`),
`sync()`s, and calls `reboot(2)` with `RB_POWER_OFF`, `RB_HALT_SYSTEM` or
`RB_AUTOBOOT`. `SIGINT` requests reboot; `SIGTERM`/`SIGPWR` request poweroff.
In a container the manager still stops all units but skips the shutdown hook
and global unmount, then notifies the container supervisor through
`$NOTIFY_SOCKET` with `EXIT_STATUS=0`, `X_SYSTEMD_SHUTDOWN=<action>` and
`FARO_SHUTDOWN=<action>`, and exits. systemd-compatible managers such as
Droidspaces use that handshake to restart or power off the container; faro
never calls `reboot(2)` there, so it cannot reboot the host by accident.
Without a supervisor socket it simply exits. When not PID 1 (plain
supervisor) it also just exits. `--shutdown-on-exit` suppresses the machine
action for test harnesses.

`faro-ctl environment` prints the probe snapshot (implemented).

## 10. Early boot

Never half-done: every stage has four parts — precheck, execute, verify, record.
A stage ends `COMPLETE` or `FATAL`; `FATAL` enters recovery, and PID 1 never
exits. Stage progress is recorded under `/run/faro/boot-stage` so a restart can
resume instead of repeating.

Stages S0–S9 are described in `docs/EARLY-BOOT.md`.

## 11. Timer units

A `.timer` unit has no process. It is a scheduler entry that activates a
service when one of its triggers elapses.

```ini
[Timer]
Unit=backup.service          ; default: the timer's own base name
OnBootSec=45s                ; since manager start, one-shot
OnStartupSec=45s             ; same anchor (alias kept for syntax parity)
OnActiveSec=10min            ; since the timer started, one-shot
OnUnitActiveSec=5min         ; repeating while the target runs
OnUnitInactiveSec=1h         ; repeating interval after the target stops
OnCalendar=Mon-Fri 02:30     ; repeating calendar expression
AccuracySec=1s               ; may fire up to 1s late, never early (default 0 = exact)
RandomizedDelaySec=5min      ; uniform delay after the nominal onset
RemainAfterElapse=yes        ; stay STARTED once nothing is left to trigger
Persistent=yes               ; catch up a missed OnCalendar run (calendar only)
```

- The timer's state is `STARTED` while armed, `STOPPED` after `stop`; firing a
  one-shot leaves it `STARTED` with no pending arm ("elapsed") unless
  `RemainAfterElapse=no`, in which case the timer deactivates.
- Firing sets the target's `target=STARTED`; the manager's normal activation
  pass starts it with all dependency rules intact. A target that is already
  running is not restarted.
- Only one loop timer is armed per unit, at the earliest of the triggers.
- `OnUnitActiveSec=` repeats while the target is active, counting from the
  moment it became active (and from the last fire when it triggers against an
  already-running target).
- `OnUnitInactiveSec=` only counts after the target has actually run and then
  stopped; a target that never started does not arm it. The reference instant
  is the moment the manager observes the target reaching `STOPPED`.
- `AccuracySec=` may delay the wake-up by up to that value, never advance it
  (default 0, exact). This matches systemd; the nominal onset is remembered
  separately so calendar expressions do not re-fire in a loop.
- `RandomizedDelaySec=` adds a uniform delay in `[0, value]` to each arm, which
  spreads fleets that share the same schedule.
- `OnCalendar` grammar: `[Weekday] [YYYY-MM-DD] HH:MM[:SS]`, where each field
  accepts `*`, lists (`1,15`), ranges (`1..15`, `Mon..Fri`), and steps (`*/5`,
  `0/15`). Weekday names are `Mon`..`Sun` (or `1`..`7`, Monday first). The
  special day token `last` means the last day of the month. Aliases
  `minutely`, `hourly`, `daily`/`midnight`, `weekly` (Monday 00:00),
  `monthly` (1st, 00:00), `yearly`/`annually` expand to the same grammar.
  Bad expressions are a load error (`FARO.E.TIMER.CALENDAR`), visible in
  `faro-check`.
- Calendar time is wall clock (including DST); monotonic triggers use the
  monotonic clock. `Persistent=` records the last nominal onset under
  `<state-dir>/timers/<unit>` (default state dir `/var/lib/faro`, override with
  `--state-dir`) and runs the target once at startup if an occurrence was
  missed. An unwritable state dir degrades to a warning, never to a failed
  start.
- `enable`/`disable`/`mask` use the full unit name (`backup.timer`), so a
  service and a timer may share a base name; `start backup` resolves to the
  service, `start backup.timer` to the timer.

## 12. Socket units

A `.socket` unit owns listening fds while it is `STARTED`; the service it
activates receives them as fd 3.. in the systemd socket-activation protocol
(`LISTEN_FDS`, `LISTEN_PID`, `LISTEN_FDNAMES`).

```ini
[Socket]
ListenStream=/run/web.sock      ; unix stream
ListenStream=127.0.0.1:8080     ; or [::1]:8080, or just 8080 (0.0.0.0)
ListenDatagram=/run/dgram.sock  ; unix datagram, or host:port for UDP
ListenFIFO=/run/pipe            ; mkfifo + O_RDWR
ListenSequentialPacket=/run/se.packet ; unix SOCK_SEQPACKET (Accept=no)
ListenNetlink=route 0x1         ; AF_NETLINK, protocol name or number + group mask
Service=web.service             ; default: same base name
SocketMode=0660                 ; mode for created unix sockets/FIFO
SocketUser=www-data             ; owner (name or numeric uid)
SocketGroup=www-data            ; group (name or numeric gid)
ListenBacklog=64
ReusePort=yes                   ; SO_REUSEPORT
FreeBind=yes                    ; IP_FREEBIND
BindIPv6Only=both               ; default | both | ipv6-only
PassCredentials=yes             ; SO_PASSCRED on unix sockets
FileDescriptorName=web          ; name exposed through LISTEN_FDNAMES
Symlinks=/run/www.sock          ; extra aliases for unix listeners
Accept=no                       ; default
```

- `Accept=no`: the socket unit keeps the listening fd and watches it; on the
  first connection it starts the service, which takes over `accept()`. The
  parent never reads from the socket. Re-triggering only happens when the
  service is `STOPPED`.
- `Accept=yes`: exactly one stream listener. The manager keeps accepting while
  the service runs and queues up to 64 connected fds; the service is started
  with the **connected** fd, one connection at a time (inetd semantics, no
  hidden parallel instances). The queue is drained as services exit, so a
  burst of clients does not overflow the kernel backlog; when the queue is full
  the listener is temporarily removed from the loop.
- Up to 4 listeners per unit (fd 3,4,5,6). All are opened before the unit is
  considered started; any bind failure rolls back and leaves `failed=1`.
- Unix socket paths are unlinked before bind (stale-socket recovery) and
  again when the socket unit stops. `SocketMode`/`SocketUser`/`SocketGroup`
  are applied after bind; a failing `chmod`/`chown` rolls the unit back
  (`FARO.E.SOCKET.USER` / `FARO.E.SOCKET.GROUP` at load time for bad names).
- `ListenNetlink=` takes `protocol [group-mask]`, e.g. `route 0x1`,
  `kobject_uevent`, `audit 0x4`; `nl_pid` is left 0 so the kernel assigns a
  unique port id. Binding groups needs privileges, exactly as with raw netlink.
- `BindIPv6Only=default` leaves the kernel default alone; `both` sets
  `IPV6_V6ONLY=0`, `ipv6-only` sets it to 1.
- `FileDescriptorName=` is repeated once per passed fd in `LISTEN_FDNAMES`
  (colon-separated), defaulting to the unit name.
- `Symlinks=` creates aliases to the bound unix path after bind and removes
  them on stop; it is a load error for non-unix listeners.
- Sequence-packet listeners are unix-only (`SOCK_SEQPACKET`, connection
  oriented, `Accept=no`).

## 13. Failure conditions

`failure-conditions=` decides when a stopped process counts as failed, using
dinit's three values:

| value | a stop counts as failure when |
|---|---|
| `none` | never |
| `process-stops` | the main process stops for any reason, unless faro asked it to stop |
| `process-fails` (default) | non-zero exit, or a signal other than HUP/INT/TERM/USR1/USR2/KILL |

An operator-initiated stop (`stop`, `restart`, shutdown) is never a failure.
Dependency failure propagation is unchanged: a failed `Requires` still fails
its dependents. The flag feeds `Restart=on-failure` and `is-failed`. A failed
start (spawn error, failed `ExecStartPre`, `TimeoutStartSec=` expiry) is retried
under the same restart policy and limit, not just a failed main process.

## 14. Event stream (`subscribe`)

`subscribe` turns one control connection into a stream of line-JSON events; it
is the only command whose reply is not a single object.

```
→ {"req":"1","cmd":"subscribe"}
← {"req":"1","ok":"true","event":"subscribed","seq":0}
← {"event":"unit","unit":"web.service","state":"STOPPED",...,"seq":0}   ×N  (snapshot)
← {"event":"unit","unit":"web.service","state":"STARTING",...,"seq":7}  (changes)
← {"event":"unit-removed","unit":"old.service","seq":9}                 (unload/reload)
```

- Snapshot first (`seq:0`) so a client can build state without polling.
- `seq` is a manager-wide monotonic counter; gaps only mean "nothing changed
  for that slot", never lost ordering. A client that sees `seq` go backwards
  must resubscribe.
- Delivery is best-effort with a 64 KiB per-connection buffer; a client that
  stops reading is dropped rather than allowed to stall the manager.
- Events are produced by diffing the unit table on every manager tick, so any
  state source (child exit, timer, socket, control command) is covered without
  scattering emit calls through the state machine.
- `unsubscribe` does not exist: close the connection.

## 15. M0 scope

Implemented: parsing, four-state machine, activation, process/scripted,
`ExecStartPre`/`ExecStartPost`, `stop-command`, `term-signal`, restart with
limit, control socket, status/list/is-started/is-failed/catlog/pin/unpin/
signal/restart/release/wake/add-dep/rm-dep/setenv/unsetenv/reload/environment/
shutdown, enable/disable/is-enabled/mask/unmask/unload, `boot.d` startup,
manager environment file, host/container probe, text logs, checker.

Implemented additionally: cgroup placement, early boot stages S0–S8, timer
units (monotonic triggers + the OnCalendar subset below).

Implemented additionally: socket units (socket activation, both modes).

Deliberately deferred: nothing from the first-version scope; remaining gaps are
listed in COMPAT.md.
