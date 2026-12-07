# Faro behaviour specification

This document is the contract. Where the implementation has gaps, this file is
right and the code is wrong.

## 1. Service state model

Four states only — this is dinit's model, not systemd's five:

| state | meaning |
|---|---|
| `STOPPED` | not running, `pid == 0` |
| `STARTING` | a start command is in flight (`faro-exec-start-pre`, or the service itself has not confirmed) |
| `STARTED` | running (or, for `scripted` with `RemainAfterExit=yes`, finished successfully) |
| `STOPPING` | a stop command is in flight, the process has been signalled |

`failed` is an orthogonal flag, not a state. A service can be `STOPPED` and
`failed`, or `STOPPED` and healthy. Failure carries a *reason*: exit status,
signal, timeout, `faro-exec-start-pre` failure, or a broken dependency.

`target` is the direction the manager has been asked to move the service
(`STOPPED` or `STARTED`). `pinned` is the user's "do not start this" switch.
These are dimensions, not states; do not fold them into the state enum.

Cancellation is not a job. Reversing a pending start is "set target to STOPPED";
reversing a pending stop is "set target to STARTED". There is no job object, no
operation id, no cancel API (M0: `cancel` is intentionally absent).

## 2. Process model

| `type =` | behaviour |
|---|---|
| `process` | the service is the direct child; restart policy applies on exit |
| `scripted` | the service is a command that runs to completion; `STARTED` on exit 0; with `faro-remain-after-exit = yes` it stays `STARTED` without a process; without it the unit ends `STOPPED` |
| `notify` | faro extension: process type that becomes `STARTED` on `READY=1` from the notification socket |
| `bgprocess` | starts a launcher, waits for it to exit, then adopts the daemon pid from `pid-file`; when faro is not the daemon's parent it polls every 2s |
| `triggered` | target that stays `STARTING` until `faro-ctl trigger UNIT` is issued |
| `internal` | a target: no process, no `command` |

An unexpected `SIGKILL` (including the OOM killer) counts as a failure; a
requested stop is recognised by the unit's `STOPPING`/target state, not by the
signal number alone.

A `triggered` target is one-shot per activation: `trigger` moves it to
`STARTED`; `untrigger`, an explicit stop, `release`, or a dependency cascade
back to `STOPPED` clears the latch. A later `start` therefore returns to
`STARTING` and waits for a new `trigger`. Reloading a stopped unit whose type
changed also clears the latch.

`chain-to` starts another unit when this unit exits successfully without a restart.
`always-chain` does so even after a failed exit. `pid-file` is required for
`bgprocess`.
Unit kinds are `.service`, `.timer`, `.socket` and `.target`. A regular file in
the units directory without a recognised suffix is a dinit-style service file;
`type = internal` turns it into a target. A target has no
process: starting it pulls its `depends-on`/`waits-for` in dependency order,
then marks the target `STARTED`; stopping it releases dependencies that it
pulled in only for itself, but leaves explicitly started services running.
Targets can be
enabled/masked like services.

`faro-exec-start-pre` runs before the main command and must exit 0; a failure
does not repeat that command, but the whole start may be retried by `restart`.
`faro-exec-start-post` runs after the main command is spawned; a failure fails
the start. Auxiliary commands (`faro-exec-start-pre`, `faro-exec-start-post`,
`faro-exec-reload`, `faro-exec-stop-post`) have their own `aux_pid`; they never
overwrite the owned main `pid`, so a stop issued after `faro-exec-start-post`
still signals the real service.

### Stop lifecycle

A stop request is idempotent. Repeating `stop` while the unit is already
`STOPPING` does not reset the timeout, re-signal a process that is already
dying, or signal a running `ExecStop`/`ExecStopPost` hook. Reloading a unit
that is `STOPPING` preserves its remaining stop deadline and rearms the
timeout, so the final signal can still escalate a process that ignored the
initial stop signal. A pending automatic restart also keeps its remaining
delay across reload instead of being stranded without a timer.

A `start` issued while the unit is `STOPPING` changes the target back to
`STARTED` and records a replacement request. The old instance still finishes
its stop path, including `ExecStopPost`; then a fresh instance is started.
This is the dinit interpretation of a start that overtakes an in-flight stop,
and it applies even when `restart = no`.

A plain `stop` succeeds only when no active hard dependent would have to stop.
If one exists, it fails without changing state and asks for `--force`; with
`--force`, hard dependents are stopped first and the dependency waits for them
to reach `STOPPED`. A manual `stop` also removes explicit activation.

`restart` follows the same dependent rule: with active hard dependents it
fails unless `--force` is given. `--force` stops and restarts those dependents,
including when the target itself uses `smooth-recovery`; a manual force restart
is not silently downgraded to smooth recovery. The target keeps running until
every hard dependent has actually reached `STOPPED`, not merely until its stop
was requested; only then is the target signalled and restarted. Preparation
units named by `prepared-by` are not stopped while the target is still alive
waiting for dependents: the target exits first, then the old preparation
instances are stopped, and only after they are gone are the preparation units
and the target started again in that order. This wait is tracked by unit name,
so reloading while a preparation instance is still stopping does not lose or
misroute the pending restart. If any hard dependent is
pin-started, both `stop --force` and `restart --force` are refused until that
dependent is unpinned, because the dependency cannot be stopped. Without
`--force` a unit with no active hard dependents is restarted in place.
`restart` only accepts a unit in `STARTED`, as dinit's
`service_record::restart` does; `STARTING`, `STOPPING` and `STOPPED` are
rejected rather than being rewritten into an implicit start.
Restart does not change explicit activation ownership.

The order is fixed: send the initial stop signal, wait until `stop-timeout`,
then send the final signal, wait a short reaping grace, run `ExecStopPost`
exactly once, and publish `STOPPED`. A one-shot `scripted` unit that has no
process runs `stop-command` instead of signalling. If a scripted `ExecStart`
process exits while a stop request is already pending, the stop path still
runs its `ExecStop`/`stop-command` phase before `ExecStopPost`; it does not
jump directly to `ExecStopPost`. `ExecStop` is eligible only after `ExecStart`
has actually spawned (the main/post stage). A stop that cancels
`ExecStartPre`, or a start whose `ExecStartPre` failed while a stop was
pending, has no service instance to tear down: it skips `ExecStop` and
proceeds to `ExecStopPost` without marking the unit failed. Hook failure or a
hook that cannot be spawned is a warning; it never marks a running service as
failed to start and never aborts the stop path.

Lifecycle timers are one-shot event-loop slots. Stop, start and mount timeouts
save an absolute deadline before arming their timer. If the timer table is
full, faro logs an error and does not depend on the missing timer: the manager
tick still observes the saved deadline and escalates then. This applies while
`ExecStartPost` is running as well as during the main start phase. A pending
automatic restart keeps its deadline and is started by the tick if its timer
could not be armed. Timer exhaustion therefore cannot leave a unit `STOPPING`
or `STARTING` forever, nor silently drop a scheduled restart.

A process superseded through a valid `MAINPID` switch is tracked as a retired
main, not dropped. If the replacement main exits first, the retired main is
sent the final signal and reaped; a later `stop` on an already-`STOPPED` unit
also cleans up any retired main instead of returning early. `finished()` and
PID 1 shutdown wait for every tracked child, including retired mains, so a
unit cannot publish a fully stopped state while the old main is still alive.
Shutdown also sweeps retired mains on units that are already `STOPPED`; the
normal stopped fast path is otherwise skipped and would leave PID 1 waiting.

`ExecStop` and `ExecStopPost` are sequential. `ExecStopPost` gets its own
bounded timer: the same `stop-timeout` is restarted when the hook is spawned,
with a one-second floor so `stop-timeout = 0` does not kill a normal post hook
immediately. A post hook that never exits therefore cannot leave the unit in
`STOPPING` forever. If a hook is still running when the final grace expires,
faro logs that it is not waiting for it, skips starting another hook, and
finishes the stop instead of hanging in `STOPPING`. `faro-exec-reload` is
refused while any lifecycle hook is running, so a reload cannot overwrite the
auxiliary pid of an in-flight start/stop hook.
Signal names (`faro-kill-signal`, `faro-final-kill-signal`, `term-signal`,
exit-status lists) are case-insensitive.

With `faro-send-sigkill = no`, a process that outlives the timeout is left
alone, but `ExecStopPost` still runs and the unit becomes `STOPPED`;
faro does not keep the unit `STOPPING` forever. If the final signal is not
SIGKILL and the process still exists after the grace, faro logs the surviving
pids and finishes the stop; SIGKILL is atomic through `cgroup.kill` when a
cgroup is configured.

## 3. Dependencies and activation

Three relationship kinds, all names normalised by dropping `.service`:

- `depends-on` — hard. If a required unit cannot start, the dependent fails;
  a forced stop of the dependency also stops the dependent recursively. A
  plain operator stop is refused while such a dependent is active. A dependency
  whose own restart is still pending keeps the dependent blocked rather than
  failed; only a final failure propagates.
- `waits-for` — pull in and wait until the dependency's start attempt finishes.
  A scripted unit that has already completed successfully counts as a
  finished start; it is not pulled in again and does not keep the waiter
  blocked. A dependency that is retrying remains pending for the waiter; a
  final failure releases the waiter without failing it.
- `waits-for.d` / `depends-on.d` — expand every regular file or symlink in a
  directory into the corresponding `waits-for` / `depends-on` set, stripping a
  recognised suffix. This is the dinit package-suite convention used by
  Chimera for `boot.d` and package overlays.
- `depends-ms` — milestone: the dependency must reach `STARTED`; failure fails
  the dependent. A later stop does not propagate, and a non-smooth restart of
  the dependency does not stop it.
- `after` / `before` — ordering only, never activation: a unit waits while an
  ordered dependency is still activating, but an inactive unit is not pulled in.

Service templates follow dinit's `base@argument` form.  A service file
`base.service` (or extensionless `base`) is instantiated on first reference
as `base@argument.service`; `$1` in commands, environment values, paths, and
dependency names is replaced with the argument.  Each argument creates an
independent unit and child, and template dependencies such as
`depends-on = worker@$1.service` recursively instantiate their own instances.
Instance arguments are restricted to `[A-Za-z0-9._-]` and at most 64 bytes:
the substitution is textual, so quotes, `$`, backslashes and shell
metacharacters are rejected instead of being allowed to change an exec line.
Direct manager and control references (`start`, `stop`, `restart`, `status`,
`enable`, and their variants) instantiate on demand.  `list` enumerates loaded
units, so it only shows instances after such a reference or after a boot link
has activated one; it cannot enumerate possible arguments.  An enabled
instance is stored as a boot link named `base@argument.service` whose target is
the backing template file, and `start_boot` resolves that link before building
the boot gate.  A stopped instance with no remaining references is dropped by
a later reload and recreated on demand; a stopped instance still named through
a running unit's hard/ordering/prepared dependency lists is reinstantiated so
those edges survive the rebuild.  A running instance is re-expanded from the
current template on reload, subject to the same identity checks as an ordinary
running service.
Template expansion covers `Before=` ordering, `RequiresMountsFor=` mount
wiring, and `faro-log-to` resolution, not only command/env substitution.
Instance names are unit names: path separators and `.`/`..` are rejected before
the template base is joined into the units directory.  A failed recursive
instantiation rolls back every unit created for that request.
Service templates are limited to `type = service` definitions.

A hard dependency graph (`depends-on` plus `depends-ms`) must be acyclic, and
a unit may not hard-depend on itself. A self edge is retained in the graph and
rejected by the same cycle check instead of being silently filtered. A
cycle is a load error, not a runtime deadlock: loading the unit set fails with
the cycle path, and a dynamic cycle introduced after load also makes `start`
fail before changing state.  `reload` preflights the complete post-reload graph
including recursively instantiated template dependencies; a cycle is rejected
atomically, with the old unit table and running processes left untouched. Ordering-only cycles (`after`/`before`) are not
rejected by this rule.

A hard dependency name that does not resolve to a loaded unit is not treated
as an absent edge. The missing name is recorded on the unit, and every start
path (explicit start, dependency activation, or boot activation) fails the
unit with a dependency error before spawning a process. The rest of the unit
set may still load so the graph remains inspectable; `reload SERVICE` refuses
a new unresolved hard edge and restores the previous definition.

- `before` — the reverse ordering; it is resolved into `after` on the target at load time.

Runtime `add-dep` / `rm-dep` edits follow dinit's state rules: they are
accepted while the dependent is running.  Adding a hard edge to a dependent
that is not `STOPPED` requires the target to already be `STARTED`; adding an
edge to a `STOPPED` dependent has no state requirement because the target will
be pulled in on the next start.  Adding a hard edge validates the whole hard
graph and rolls the edge back if it would create a cycle.  Removing the last
`requires` / `wants` / milestone edge releases a dependency-only activation,
so the dependency stops if nothing else needs it, even while the dependent
continues running.  Dependency kinds accept Faro names (`requires`, `wants`,
`after`) plus the `dinitctl` aliases `need`/`regular`, `waits-for`, and
`milestone`/`depends-ms`.  Milestone additions are cycle-checked like hard
edges but, matching dinit, have no state requirement, because the gate only
matters on the next start.

Activation is explicit and cascading: starting a unit starts what it requires
and wants, in dependency order. An explicit `start` of an already-running
dependency activation promotes it to explicit, so it survives its former
dependent stopping. Units pulled in only for another unit are
marked as dependency activations and released when their last active dependent
stops; a unit started explicitly (or from `boot.d`) stays until explicitly
stopped. This release is recursive, so `app -> cache -> tmpfiles` collapses
from the leaves when `app` stops.

A failed hard dependency stops and fails its active dependents recursively.
Each dependent then applies its own `restart` policy, bounded by its
`restart-limit-count` / `restart-limit-interval` window. A dependent that
never spawned because a hard dependency failed still consumes one start-limit
slot, so dependency failures cannot retry forever with an empty start history.
A repeated report of the same failed attempt does not create a second retry
timer or consume another slot. When a scheduled automatic retry fires it is
re-checked through the dependency gate first: a still-failed hard dependency
consumes the next slot instead of letting the service spawn anyway. A permanently
failed dependency cannot retry forever.  This matches dinit 0.23 rather than
silently suppressing the dependent's policy. A forced operator stop also stops hard dependents recursively; the
dependency waits until those dependents have actually reached `STOPPED`
before signalling its own process. While it is waiting, an explicit `start`
of the dependency cancels both the deferred stop and the restart intent that
caused it, so a later ordinary stop cannot resurrect the service.
`depends-ms` dependents are left alone by a stop.

Automatic release is the default for dependency activations. `pin` is the way
to say "the user, not the graph, decides":

- `release UNIT` — drop the explicit activation; the unit stops if no other
  active unit depends on it, otherwise it stays and is released when the last
  dependent stops.
- `start --pin UNIT` / `stop --pin UNIT` — request the transition and pin it
  in that state, mirroring dinit. The pin is applied before the transition, so
  a `start --pin` also covers the `STARTING` interval. A start-pinned unit that
  is still stopped may subsequently be started; only `pinned-stopped` blocks
  `start`, as in dinit.
- `pin UNIT started|stopped` — pin an already stable unit in the named state.
  A pin-started unit cannot be stopped or restarted, including by dependency
  cascades; `stop` is rejected and `release` is the command that drops its
  explicit activation while the process keeps running. A pin-stopped unit
  cannot be started, automatically or explicitly, until unpinned; a hard
  dependent pulling it in does not override the pin, so that dependent stays
  blocked. A pin-started unit whose start fails has its pin removed.
  This follows dinit's `failed_to_start()`: it clears `pinned_started`, drops
  explicit activation and sets the desired state to STOPPED before deciding on
  a restart. Faro therefore also suppresses an automatic restart in the same
  failure path that removed the pin; a later explicit start can retry cleanly.
  A start pin propagates through the hard graph: every hard dependency becomes
  dept-pinned and cannot be stopped or restarted while the pin holds.  The
  derived flags are recomputed after pin/unpin, runtime `add-dep`/`rm-dep`,
  and reload, matching dinit's `pinned_started` / `dept_pinned_started`
  propagation.  `status` exposes the derived flag as `dept_pinned`.
- `unpin UNIT` — remove the pin. A pin-started unit that is no longer explicitly
  activated and has no active dependents now stops.
- `wake UNIT` — clear the "stopped because of failure" state and try again
  without taking explicit ownership. An already-running unit keeps any
  explicit activation it had; a unit that wake actually starts is treated as a
  dependency activation and can be released when its last dependent stops.
  Use `start` when the caller wants the unit to stay up on its own.


At startup the manager starts every unit linked from `<units>/boot.d`
(`enable` maintains those links). `enable` creates the link **and** asks the
unit to start, like dinit; `disable` removes the link but leaves a running
service alone. The boot list is represented by an in-memory `faro-boot.target`:
it has a hard requirement on `local-fs.target` and `wants` the non-early
boot.d units. Wants are pulled only after local-fs succeeds, so a critical
local mount failure leaves those units unstarted. Mount/swap links are
activated directly because a `noauto` entry may still be explicitly enabled.
A boot.d service that creates devices needed by fstab, such as a udev
implementation, should set `faro-before-local-fs = yes`; it starts directly
before the barrier and every local fstab mount is ordered after it, avoiding
a dependency cycle.

`mask` creates `<units>/mask.d/<name>.service -> /dev/null`; the loader refuses
to load masked names entirely, so they cannot be started by command, by
dependency or at boot. A running unit must be stopped before masking.
`unmask` removes the link and reloads. `unload` drops a stopped unit from memory
without touching its file.

## 4. Unit file syntax

Faro uses dinit's flat `key = value` syntax. No sections, no `[Unit]`, no
`[Install]`. `key: value` is accepted as an alias; `key += value` appends to
the previous value of the same key. `#` starts a comment when it is at the
start of a line or preceded by whitespace; double quotes and backslashes
protect values and command arguments.

File suffixes keep faro's naming convention: `.service`, `.timer`, `.socket`,
`.target`, `.mount`, `.swap`. A `.service` is a process unit by default; `type =` selects the
dinit service type. `type = timer` and `type = socket` are faro extensions for
the scheduler and socket kinds.

Keys are lower-case dinit names. Unknown `faro-*` keys are a load error
(`FARO.E.UNIT.EXT`). Unknown native keys are a warning and are ignored.

### Native dinit keys

| key | status |
|---|---|
| `type = process\|scripted\|internal` | supported; `internal` is a target (no process) |
| `type = notify` | faro extension value; waits for `READY=1` |
| `type = triggered\|bgprocess` | supported; `bgprocess` adopts `pid-file` after the launcher exits |
| `command =` | required for `process`/`scripted`; argv is split honouring quotes and backslashes |
| `stop-command =` | supported for `scripted` with `faro-remain-after-exit = yes` (replaces signalling) |
| `working-dir =` | supported |
| `run-as =` | supported (user name/uid; group uses `faro-group`) |
| `capabilities =`, `capabilities +=` | supported: Linux IAB text syntax (`^` ambient, `%`/bare inheritable, `!` blocked); applied after `run-as` and before exec |
| `securebits =`, `securebits +=` | supported: `keep-caps`, `no-setuid-fixup`, `noroot`, each optionally `-locked`; applied after capabilities |
| `env-file =` | supported, repeatable |
| `depends-on =` | hard dependency: pulled in and waited for; a failed dependency fails the dependent |
| `waits-for =` | pulled in and waited until its start finishes; failure does not block |
| `waits-for.d =`, `depends-on.d =`, `depends-ms.d =` | directory of unit links expanded into `waits-for` / `depends-on` / `depends-ms` |
| `depends-ms =` | must reach `STARTED`; failure fails the dependent |
| `prepared-by =` | preparation units run before the service; restarting the service stops and reruns them |
| `after =`, `before =` | activation ordering only |
| `restart = yes\|no\|on-failure` | mapped to `always` / `no` / `on-failure` |
| `restart-delay =` | supported |
| `restart-limit-count =`, `restart-limit-interval =` | supported; interval is a sliding start window |
| `smooth-recovery =` | supported: process restarts while dependents keep running |
| `start-timeout =`, `stop-timeout =` | supported |
| `term-signal =` | supported (stop signal, falls back to `faro-kill-signal` then `SIGTERM`) |
| `nice =` | supported (`-20..19`) |
| `run-in-cgroup =` | supported; joins an existing cgroup v2 leaf, never creates or limits one |
| `pid-file =` | required for `bgprocess` |
| `chain-to =`, `always-chain =` | supported |
| `ready-notification = pipefd:N\|pipevar:NAME` | child writes one byte to signal readiness; otherwise the service stays `STARTING` |
| `options =` | parsed flags: `starts-rwfs`, `starts-log`, `runs-on-console`, `starts-on-console`, `shares-console`, `pass-cs-fd`, `start-interruptible`, `skippable`, `signal-process-only`, `kill-all-on-stop`, `no-new-privs`, `unmask-intr`, `always-chain` |
| `rlimit-*` | supported: `soft[:hard]`, a number or `unlimited`; applied after dropping privileges; `rlimit-addrspace` aliases `rlimit-as` |
| `oom-score-adj =` | supported (`-1000..1000`) |
| `ioprio = none\|idle\|best-effort:0..7` | supported; `none` explicitly resets the inherited I/O priority; `realtime:` is rejected because it can starve other processes |
| `log-type = none\|file`, `logfile =`, `logfile-uid =`, `logfile-gid =`, `logfile-permissions =` | supported; explicit `fchmod`/`fchown` failures fail the start; default `<log-dir>/<unit>.log`, mode 0640 |
| `faro-log-max-bytes =`, `faro-log-rotate =` | main-start rotation threshold and backup count; `0` bytes disables rotation, rotate is `0..20` (default 3). This is not a live hard quota |
| `consumer-of =` | mapped to `faro-log-to`; the unit appends to the target unit's log file |

### Faro extension keys

| key | status |
|---|---|
| `faro-description =` | human-readable description |
| `faro-group =` | group name/gid after `run-as` |
| `faro-environment =` | `NAME=value`, repeatable; overrides inherited environment |
| `faro-exec-start-pre =` | single command before the main command |
| `faro-exec-start-post =` | runs after the main command starts; failure fails the start |
| `faro-exec-reload =` | run by `faro-ctl exec-reload UNIT` without changing state |
| `faro-exec-stop-post =` | runs after stop, before `STOPPED`; failure is a warning |
| `faro-requires-mounts-for =` | whitespace-separated paths; require the deepest mount unit containing each path (systemd `RequiresMountsFor`) |
| `faro-notify = yes` | same as `type = notify` |
| `faro-notify-access = main\|all` | who may send readiness messages |
| `faro-watchdog-sec =` | missed `WATCHDOG=1` sends `SIGABRT` to the main process |
| `faro-remain-after-exit = yes` | keep `STARTED` for `scripted` |
| `faro-before-local-fs = yes` | boot service may start before the local-fs barrier; local fstab mounts wait for it |
| `faro-success-exit-status =` | numeric codes and signal names |
| `faro-restart-prevent-exit-status =`, `faro-restart-force-exit-status =` | supported |
| `faro-kill-signal =` | initial stop signal |
| `faro-final-kill-signal =` | signal after the stop timeout |
| `faro-failure-conditions = none\|process-stops\|process-fails` | enforced |
| `faro-kill-mode = control-group\|mixed\|process` | supported; `control-group` signals every member of `run-in-cgroup` when configured, otherwise the service process group |
| `faro-send-sigkill = yes\|no` | `no` leaves the process alone after the stop timeout |
| `faro-log-to =` | append this unit's stdout/stderr to another unit's log file; `consumer-of` maps here |
| `faro-umask =` | applied in the child before exec |
| `faro-start-limit-burst =` | sliding start limit |

Readiness notification uses a per-unit abstract Unix datagram socket in
`$NOTIFY_SOCKET` (`@faro-notify/<manager-pid>/<unit-index>/<generation>`).
No libsystemd is linked. Supported fields: `READY=1`, `STATUS=`,
`WATCHDOG=1`, `RELOADING=0|1`, `STOPPING=1`, `MAINPID=`, `ERRNO=`. Messages
from a pid other than the accepted set are ignored with a warning. The socket
requires `SO_PASSCRED`; truncated datagrams (`MSG_TRUNC`/`MSG_CTRUNC`) are
dropped. `MAINPID=` is accepted only for a process that is the sender, a
descendant of the old main pid, or a child already owned by this unit, and
never for pid 1 or the manager. An adopted `MAINPID` is pinned with
`pidfd_open(2)`; later single-process signals use `pidfd_send_signal(2)`, so a
recycled pid can never receive them. On kernels without pidfd support the
starttime field of `/proc/<pid>/stat` is compared before every signal instead.
Process-group and cgroup signals keep their group semantics and are not
pidfd-atomic. A `type = notify` service that exits before `READY=1`, or exceeds
`start-timeout` while waiting, fails the start.

### Mount keys

A mount unit uses `type = mount`; the file suffix `.mount` also selects it.
Mount units have no process; `where=` is the mount point.

| key | status |
|---|---|
| `what =` | source device, path or `none`; `UUID=`, `LABEL=`, `PARTUUID=` and `PARTLABEL=` resolve through `/dev/disk/by-*` |
| `where =` | absolute mount point; created if missing |
| `fstype =` | filesystem type; empty lets the kernel decide |
| `options =` | comma-separated mount options; standard `ro/rw/nosuid/nodev/noexec/...` map to `MS_*` flags, everything else becomes filesystem data |
| `faro-mount-lazy = yes` | use `MNT_DETACH` when stopping |
| `faro-mount-auto = yes` | start during boot without a `boot.d` link (fstab entries default to this unless `noauto`) |
| `faro-mount-timeout =` | seconds before the mount helper is killed (default 30; `0` disables) |
| `faro-mount-device-wait =` | seconds the helper retries a missing `/dev/disk/by-*` link (default 5; `0` disables) |
| `faro-mount-critical = yes` | legacy shorthand for `faro-mount-failure = emergency`; fstab accepts `faro-mount-critical` or `faro-mount-critical=yes` |
| `faro-mount-failure =` | `emergency` fails `local-fs.target` and the boot transaction; `continue` records the failed unit but lets boot proceed. The last action wins over earlier ones and over `faro-mount-critical`; fstab accepts `faro-mount-failure=emergency|continue`; an invalid value is treated as `emergency` (fail closed) and logged as an error |

`faro --fstab FILE` imports `/etc/fstab`. Each non-swap entry with an
absolute mount point becomes `<escaped-path>.mount`; `noauto` entries are
loaded but not started. The fstab is imported again after `reload`.
Generated names use systemd-style escaping (`/mnt/data` → `mnt-data.mount`).

`reload` is a definition reload, not a mount operation. A new fstab entry
becomes a loaded `.mount`/`.swap` unit but stays `STOPPED`; start it with
`faro-ctl start <name>`. A removed entry is not unmounted and its unit stays
loaded. An existing entry is kept as loaded: changing its options requires
stopping it, `faro-ctl unload <name>`, then `reload` and `start`, so a reload
never silently remounts a live filesystem behind its users.

The generated `local-fs.target` and `faro-boot.target` are not backed by
unit files.  Their dependency lists are kept as unit names, not raw indices,
and are preserved across `reload`, so a reload does not silently drop the
boot barrier or the mounts already attached to it.
`faro-ctl reload UNIT` re-reads only that unit's definition, matching dinit's
`RELOADSERVICE`: `ExecReload` is not run (use `faro-ctl exec-reload UNIT` for
that), the unit keeps its PID and state, and other units are untouched.  If the
unit is not loaded, its file is loaded as a stopped unit.  A single-unit reload
that would introduce a hard dependency cycle is refused and the previous
definition is restored.  The running identity checks below apply to this path
as well.

A stopped service may change its `type` on reload; the runtime service type
is updated and any one-shot completion marker from the old definition is
discarded. A running service cannot change `type`, `pid-file`, or the console
flags: matching dinit, reload is refused before the unit table is rebuilt, so
the rejected edit is atomic and the old definition keeps running. A running timer is rearmed from the new definition, so changes to
`faro-on-calendar`, `faro-on-boot`, or intervals take effect immediately;
its last nominal onset is preserved to avoid replaying an already-fired
calendar slot, and `faro-on-active` keeps counting from the original timer
activation instead of restarting its clock on every reload.

Unit identity during reload is the full key including its suffix. A newly
loaded `worker.target` therefore does not stand in for a removed
`worker.service`: an active old service is retained under its own key until
its child is reaped, and child tracking is remapped by exact key, not by the
suffix-stripped name. An explicitly suffixed lookup never falls back to a
different unit kind; only a suffix-less name such as `worker` gets kind
preference.

Local entries start with the boot transaction. Entries with `_netdev` or a
network filesystem type (`nfs`, `nfs4`, `cifs`, `smbfs`, `9p`, ...) are held
until `network.target` or `network-online.target` reaches `STARTED`; without
such a target they remain stopped and can be started with `faro-ctl`.
This is the localmount/netmount split, not a per-mount timeout.

Faro maintains an in-memory `local-fs.target` for the local fstab graph.
It `wants` every local auto mount, so it waits for each attempt to finish.
Mounts with an emergency failure action are also `milestones`: if such a
mount fails, `local-fs.target` fails and boot.d units do not start. A
`continue` mount failure is logged and left failed, but does not block the
target. There is deliberately no `ignore`: a failed mount stays visible as
a failed unit; `continue` is the way to keep booting.
A failed critical mount records the boot transaction failure. PID 1 enters
the same recovery path used by early root failures: it starts
`/etc/faro/emergency-shell` when that executable exists, otherwise it keeps
the control socket available, and it never reboots in a loop.
`noauto` entries are never pulled by the target. The `/` entry is not part
of this policy; root recovery is handled by the early root stages.
`faro-mount-critical` on a network entry is currently ignored by this
local-only barrier; network entries wait for a network target instead.

Mount points must be absolute and must not contain `.` or `..` components.
Faro does not try to resolve symlinks when matching mount units; a lexical
rewrite of `/a/link/../mnt` could disagree with the kernel, which resolves
`link` first. Source paths are never lexically rewritten either: `//server/share`
and paths crossing symlinks are passed to the kernel as written.

Device identifiers are resolved at mount time, not at load time, so a device
that appears late can still be used. `UUID=`/`LABEL=`/`PARTUUID=`/
`PARTLABEL=` map to `/dev/disk/by-uuid`, `by-label`, `by-partuuid` and
`by-partlabel`. These links are normally created by a udev-compatible device
manager (systemd-udevd or eudev; BusyBox mdev needs explicit by-* rules); a
machine without one must use an explicit `/dev/...` path. A missing link is
retried for `faro-mount-device-wait` seconds, then the mount fails with
`ENOENT`.

The `/` entry is not turned into a unit: the kernel already mounted root,
so faro records its options and applies them with `MS_REMOUNT` after early
boot has made `/` writable, before starting other fstab mounts. `noauto` is
respected. Applying root options is only attempted when faro is PID 1; a
non-PID 1 supervisor using `--fstab` logs a warning and leaves the host root
alone. A failed root remount is logged and boot continues, because `/` is
already usable; this is not treated as a clean application of the options.

Early boot makes `/` recursively shared when the kernel permits it. A
container or restricted mount namespace may refuse this propagation change;
that is logged and boot continues.

When faro is PID 1 it follows the dinit root sequence: remount `/` read-only
and rshared, optionally run the distribution `fsck.<type>` for the root block
device when fstab passno is not zero, then remount `/` read-write. The
`fastboot`/`fsck.mode=skip` command line and `forcefsck`/`fsck.mode=force`,
`fsckfix`/`fsck.repair=yes`, `fsck.repair=no` are honoured. Root fsck accepts
only exit status 0 (clean) and 1 (corrected). Status 2 (reboot requested),
4 (uncorrected errors), every other nonzero status, a signal termination and
an exec failure all fail the boot stage; an unknown fsck result is never
treated as clean.

A mount target nested under another mount target gets an implicit hard
dependency on its nearest parent mount (systemd does the same), so
`/var/lib/data` cannot start before `/var` and `/var` cannot stop while
`/var/lib` is still active.

`mount(2)` runs in a forked helper, so a slow NFS or FUSE mount does not
block the manager loop. The parent waits on a status pipe; `STARTED` is
published only when the helper reports success. A helper killed on timeout is
still reaped: if the uninterruptible `mount(2)` completed late, the mount is
unmounted in the reap callback instead of being forgotten. Reload keeps a
unit with `mount_pid > 0` or `mount_orphan` even when its unit file was
removed, so the late-mount cleanup path is not orphaned by reload. Repeated
slashes and a trailing slash on `where` are collapsed for matching; `.`/`..`
are rejected rather than resolved.

Mount unmount failures are not converted into `STOPPED`: if `umount2`
returns `EBUSY`, the unit stays `STARTED` with `failed = 1`, keeping its
dependents alive. During shutdown a busy mount is retried with
`MNT_DETACH`; if that also fails during shutdown, the unit is marked
`STOPPED` with `failed = 1` and left for the kernel reboot to clean up. This
is an explicit emergency-shutdown policy, not a clean unmount.

### Swap keys

A swap unit uses `type = swap`; the file suffix `.swap` also selects it.

| key | status |
|---|---|
| `what =` | device, swap file, or `UUID=`/`LABEL=`/`PARTUUID=`/`PARTLABEL=` |
| `options =` | `sw`, `pri=N`, `discard`, `discard=once`, `discard=pages` |
| `faro-swap-auto = yes` | start during boot (fstab swap entries default to this unless `noauto`) |

`swapon(2)`/`swapoff(2)` are used directly; `/proc/swaps` is checked so a
second start is idempotent. Device identifiers are resolved through the same
`/dev/disk/by-*` paths as mount units; unlike mount helpers, swap start has
no device wait, so the link must exist when the swap unit starts. fstab
entries with `swap` in the filesystem field become `<escaped-what>.swap`;
`noauto` is respected. A swap file path also gets an implicit hard dependency
on the deepest mount unit containing it, because the filesystem must be
mounted before `swapon` can open the file.

### Timer keys

A timer uses `type = timer`; the file suffix may be `.timer`.

| key | status |
|---|---|
| `faro-unit =` | target service or target; default: the timer's own base name |
| `faro-on-boot =` | since manager start, one-shot |
| `faro-on-startup =` | same anchor (alias kept) |
| `faro-on-active =` | since the timer started, one-shot |
| `faro-on-unit-active =` | once per target activation (systemd semantics) |
| `faro-on-unit-inactive =` | once per target deactivation (systemd semantics) |
| `faro-on-calendar =` | repeating calendar expression |
| `faro-accuracy-sec =` | may fire late, never early (default 0 = exact) |
| `faro-randomized-delay-sec =` | uniform delay after the nominal onset |
| `faro-remain-after-elapse = yes` | stay `STARTED` once nothing is left to trigger |
| `faro-persistent = yes` | catch up a missed `faro-on-calendar` run |

### Socket keys

A socket uses `type = socket`; the file suffix may be `.socket`.

| key | status |
|---|---|
| `faro-service =` | default: same base name |
| `faro-listen-stream =`, `faro-listen-datagram =`, `faro-listen-fifo =`, `faro-listen-sequential-packet =`, `faro-listen-netlink =` | listeners |
| `faro-accept = no\|yes` | inetd-style connected-fd queue |
| `faro-socket-mode =`, `faro-socket-user =`, `faro-socket-group =` | ownership/mode for created unix sockets/FIFO |
| `faro-listen-backlog =`, `faro-reuse-port =`, `faro-free-bind =`, `faro-bind-ipv6-only =`, `faro-pass-credentials =` | socket options |
| `faro-file-descriptor-name =` | name exposed through `LISTEN_FDNAMES` |
| `faro-symlinks =` | extra aliases for unix listeners |

`enable`/`disable`/`mask` still work through `boot.d` and `mask.d`; there is no
`[Install]` section. A unit is enabled by the link, not by an install key.
## 5. Diagnostics

Stable codes, `faro-check` and the manager agree on them:

| code | severity | meaning |
|---|---|---|
| `FARO.E.UNIT.SYNTAX` | error | malformed dinit line (missing value or bad key) |
| `FARO.E.UNIT.OPEN` | error | file cannot be read |
| `FARO.E.UNIT.TYPE` | error | unknown or unimplemented `type` |
| `FARO.E.UNIT.EXEC` | error | `command` missing |
| `FARO.E.UNIT.ENV` | error | environment assignment without `=` |
| `FARO.E.UNIT.RESTART` | error | unknown `restart` value |
| `FARO.E.UNIT.KIND` | error | a key belongs to a different unit kind |
| `FARO.E.MOUNT.WHAT` | error | mount unit without `what=` |
| `FARO.E.MOUNT.WHERE` | error | mount unit without an absolute `where=` |
| `FARO.E.MOUNT.EXEC` | error | `command=` used in a `.mount` unit |
| `FARO.E.SWAP.WHAT` | error | swap unit without `what=` |
| `FARO.E.SWAP.EXEC` | error | `command=` used in a `.swap` unit |
| `FARO.E.TIMER.EMPTY` | error | timer without any trigger |
| `FARO.E.TIMER.EXEC` | error | `command =` inside a timer |
| `FARO.E.TIMER.CALENDAR` | error | `faro-on-calendar` outside the supported subset |
| `FARO.E.SOCKET.EMPTY` | error | socket without any listener |
| `FARO.E.SOCKET.ACCEPT` | error | `faro-accept = yes` with multiple or non-stream listeners |
| `FARO.E.SOCKET.EXEC` | error | `command =` inside a socket |
| `FARO.E.SOCKET.MANY` | error | more than 16 listen sockets in one unit |
| `FARO.E.SOCKET.USER` | error | `faro-socket-user` cannot be resolved |
| `FARO.E.SOCKET.GROUP` | error | `faro-socket-group` cannot be resolved |
| `FARO.E.UNIT.CONDITION` | error | `failure-conditions =` not one of none/process-stops/process-fails |
| `FARO.E.UNIT.LOGFILE` | error | bad file mode, size cap, or rotation count |
| `FARO.E.UNIT.NICE` | error | `nice` outside -20..19 |
| `FARO.E.UNIT.RLIMIT` | error | unknown rlimit resource, bad value, or soft > hard |
| `FARO.E.UNIT.IOPRIO` | error | bad `ioprio` class or priority; `realtime` is not supported |
| `FARO.E.UNIT.CAPS` | error | unknown capability in `capabilities`, or unknown flag in `securebits` |
| `FARO.E.UNIT.NOTIFYACCESS` | error | `faro-notify-access` not `main` or `all` |
| `FARO.W.UNIT.WATCHDOG` | warning | `faro-watchdog-sec` on a non-notify service |
| `FARO.E.UNIT.KILLMODE` | error | unknown `faro-kill-mode` |
| `FARO.E.UNIT.MISSING_DEP` | error | dependency name not found |
| `FARO.E.UNIT.CYCLE` | error | dependency cycle |
| `FARO.E.UNIT.DUPLICATE` | error | two units with the same name |
| `FARO.E.SANDBOX.UNSUPPORTED` | error | any sandbox directive; never fixable |
| `FARO.W.UNIT.UNKNOWN` | warning | unknown key |
| `FARO.W.SOCKET.V6ONLY` | warning | `faro-bind-ipv6-only` not default/both/ipv6-only |
| `FARO.E.SOCKET.SYMLINK` | error | `faro-symlinks` with a non-unix listener |
| `FARO.W.TIMER.PERSISTENT` | warning | `faro-persistent` without a calendar trigger |
| `FARO.W.UNIT.NOT_IN_M0` | warning | known dinit directive, later milestone |
| `FARO.W.UNIT.DEPDIR` | warning | dependency directory is unreadable or empty path |
| `FARO.E.UNIT.READY_PIPE` | error | `ready-notification` is not `pipefd:N` or `pipevar:NAME` |
| `FARO.W.UNIT.SECTION` | warning | unknown section |

`check` is read-only. `fix` is proposed but not implemented; it must never
delete units and must never touch a sandbox directive.

## 6. Environment

- Manager environment lives in `/etc/faro/environment` (override with
  `--environment FILE`), same syntax as the process environment: `NAME=VALUE`,
  `#` comments, `!clear`, `!unset NAME`, `!import`. It is loaded before units
  start; `!import` re-seeds from the inherited environment.
- `setenv`/`unsetenv` change the manager environment and affect only services
  started afterwards. Running services keep what they were spawned with.
- Service environment order: manager environment, then `faro-environment`,
  then `env-file` (last file wins, `!clear` empties the service copy). This
  matches systemd: files override inline settings, and duplicate names are
  collapsed so the child never sees two PATH entries.
- `$VAR` and `${VAR}` are expanded in every `Exec*` argument after the
  service environment is assembled; `$$` is a literal dollar. Unknown names
  expand to empty. The dinit-style forms `${VAR:-word}`, `${VAR-word}`,
  `${VAR:+word}` and `${VAR+word}` are supported (word is literal, not
  re-expanded). `faro-environment` and environment-file values are taken literally.
- `PATH` defaults to `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin`
  when the manager or unit does not provide one. Command lookup uses the
  service's own final `PATH`, not the manager's inherited environment, so
  `faro-environment = PATH=/opt/bin` works for a bare `command = mycmd`.
- A command that cannot be found exits 127; the unit sees the usual
  `FARO.E.UNIT.EXEC` failure path.
- `run-as`/`faro-group`: setgid, then supplementary groups, then setuid, in
  that order. Numeric IDs skip name lookup and keep the numeric group.

## 7. Logging

Text only. One file per unit under the log directory
(`<log-dir>/<unit>.log`), opened append, mode 0640, service stdout/stderr
redirected there. The manager never parses the stream to decide state.

`catlog UNIT [LINES]` reads the last `LINES` lines (default 40, maximum
1000) from the final 1 MiB of the file and returns them as `text`; without
`LINES` it returns the `log` path. This is an on-demand tail, not a resident
ring buffer.

`faro-log-max-bytes` is a **main-start rotation threshold**, not a live hard
limit. It is checked only when the main process is spawned; a long-running
process can grow the file beyond the threshold until its next start or
restart. At that point faro writes a complete temporary copy of the current
file, shifts older backups according to `faro-log-rotate`, atomically installs
the new `<path>.1`, and then truncates the live file in place so running
writers keep the same inode. A failed copy, backup shift, install or truncate
does not fail the service start and is recorded as a warning.

Backup shifting is not a multi-file transaction: each older generation is a
separate `rename()`. If a later shift fails, faro rolls back the shifts it
already completed where possible and records the rollback result. The oldest
generation may already have been replaced before the failure; the warning says
so instead of claiming that all old backups were untouched. Existence of the
oldest entry is checked with `lstat`, so a dangling symlink still counts as an
entry that `rename()` would replace. If the new `.1`
was installed but truncating the live file failed, the warning is explicitly
partial: the backup set advanced, but the live file still contains the old
content. Copy-truncate can still lose lines appended during the copy window;
that is the cost of not reopening every running service's log fd.
`faro-log-rotate = 0` means the old content is discarded when the threshold is
reached.

Rate limiting with a dropped-line counter is not implemented: services write
directly to the log file, and dropping lines would require routing stdout
through a manager-side pipe that can block or kill the service when the
manager cannot drain it. A `short` display format remains planned. A binary
journal format is permanently out of scope.

Disk failure must never take a service down: write errors are counted and
logged, the service keeps running.

## 8. cgroups

Placement only, implemented:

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
- `faro-kill-mode = control-group` signals every pid in `cgroup.procs` when the
  unit was placed in a cgroup. The stop stays in `STOPPING` until the cgroup is
  empty; after `stop-timeout` it sends the final signal (using atomic
  `cgroup.kill` for SIGKILL) and allows a short reaping grace before `STOPPED`.
  A cgroup that has been removed counts as empty. If `cgroup.procs` cannot be
  opened, or a read error occurs while scanning it (`ferror`), faro treats
  cleanup as unverified, still applies the timeout policy, and logs the reason
  instead of silently assuming the cgroup is empty. Faro
  never deletes the cgroup directory and never moves unrelated processes out
  of it. Without `run-in-cgroup`, only the service process group is signalled.
  Therefore `options = kill-all-on-stop` covers arbitrary `setsid`/double-fork
  descendants only when a cgroup is configured.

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
`RB_AUTOBOOT`. `SIGINT` requests reboot; `SIGTERM`/`SIGPWR` request poweroff. Shutdown is
ordered: faro repeatedly stops units with no running dependents, so services
stop before the mounts and targets they depend on; mount units try a normal
unmount and fall back to a lazy detach if a mount is still busy.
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

Stages S0–S9 are described in `docs/EARLY-BOOT.md`. Additional filesystems
from `/etc/fstab` are mounted as `.mount` units after the manager starts.

## 11. Timer units

A `.timer` unit has no process. It is a scheduler entry that activates a
service when one of its triggers elapses.

```ini
type = timer
faro-unit = backup.service          # default: the timer's own base name
faro-on-boot = 45s                  # since manager start, one-shot
faro-on-startup = 45s               # same anchor (alias kept)
faro-on-active = 10min              # since the timer started, one-shot
faro-on-unit-active = 5min          # once per target activation
faro-on-unit-inactive = 1h          # once per target deactivation
faro-on-calendar = Mon-Fri 02:30    # repeating calendar expression
faro-accuracy-sec = 1s              # may fire up to 1s late, never early (default 0 = exact)
faro-randomized-delay-sec = 5min    # uniform delay after the nominal onset
faro-remain-after-elapse = yes      # stay STARTED once nothing is left to trigger
faro-persistent = yes               # catch up a missed calendar run (calendar only)
```

- The timer's state is `STARTED` while armed, `STOPPED` after `stop`; firing a
  one-shot leaves it `STARTED` with no pending arm ("elapsed") unless
  `faro-remain-after-elapse = no`, in which case the timer deactivates.
- Firing sets the target's `target=STARTED`; the manager's normal activation
  pass starts it with all dependency rules intact. A target that is already
  running is not restarted.
- Only one loop timer is armed per unit, at the earliest of the triggers.
- `faro-on-unit-active =` fires once relative to the target's last activation.
  A target that stays active does not make the timer repeat; stop and start it
  again to schedule another occurrence.
- `faro-on-unit-inactive =` counts once after the target has actually run and
  then stopped; a target that never started does not arm it, and staying stopped
  does not repeat the timer. The reference instant is the moment the manager
  observes the target reaching `STOPPED`.
- `faro-accuracy-sec =` may delay the wake-up by up to that value, never advance
  it (default 0, exact). This matches systemd; the nominal onset is remembered
  separately so calendar expressions do not re-fire in a loop.
- `faro-randomized-delay-sec =` adds a uniform delay in `[0, value]` to each
  arm, which spreads fleets that share the same schedule.
- `faro-on-calendar` grammar: `[Weekday] [YYYY-MM-DD] HH:MM[:SS]`, where each field
  accepts `*`, lists (`1,15`), ranges (`1..15`, `Mon..Fri`), and steps (`*/5`,
  `0/15`). Weekday names are `Mon`..`Sun` (or `1`..`7`, Monday first). The
  special day token `last` means the last day of the month and may appear in
  a list (`last,1`). Weekday names must be the three-letter abbreviations. Aliases
  `minutely`, `hourly`, `daily`/`midnight`, `weekly` (Monday 00:00),
  `monthly` (1st, 00:00), `yearly`/`annually` expand to the same grammar.
  Bad expressions are a load error (`FARO.E.TIMER.CALENDAR`), visible in
  `faro-check`.
- Calendar time is wall clock (including DST); monotonic triggers use the
  monotonic clock. `faro-persistent =` records the last nominal onset under
  `<state-dir>/timers/<unit>` (default state dir `/var/lib/faro`, override with
  `--state-dir`) and runs the target once at startup if an occurrence was
  missed. The writer uses a per-owner temporary file, `fsync()`s both the file
  and the containing directory, and only then treats the rename as durable;
  a failed write or flush keeps the previous state file, and a failed
  directory flush reports a warning while leaving the newer file in place.
  An unwritable state dir degrades to a warning, never to a failed start.
- `enable`/`disable`/`mask` use the full unit name (`backup.timer`), so a
  service and a timer may share a base name; `start backup` resolves to the
  service, `start backup.timer` to the timer.

## 12. Socket units

A `.socket` unit owns listening fds while it is `STARTED`; the service it
activates receives them as fd 3.. in the systemd socket-activation protocol
(`LISTEN_FDS`, `LISTEN_PID`, `LISTEN_FDNAMES`).

```ini
type = socket
faro-listen-stream = /run/web.sock      # unix stream
faro-listen-stream = 127.0.0.1:8080     # or [::1]:8080, or just 8080 (0.0.0.0)
faro-listen-datagram = /run/dgram.sock  # unix datagram, or host:port for UDP
faro-listen-fifo = /run/pipe            # mkfifo + O_RDWR
faro-listen-sequential-packet = /run/se.packet # unix SOCK_SEQPACKET (Accept=no)
faro-listen-netlink = route 0x1         # AF_NETLINK, protocol name or number + group mask
faro-service = web.service              # default: same base name
faro-socket-mode = 0660                 # mode for created unix sockets/FIFO
faro-socket-user = www-data             # owner (name or numeric uid)
faro-socket-group = www-data            # group (name or numeric gid)
faro-listen-backlog = 64
faro-reuse-port = yes                   # SO_REUSEPORT
faro-free-bind = yes                    # IP_FREEBIND
faro-bind-ipv6-only = both              # default | both | ipv6-only
faro-pass-credentials = yes             # SO_PASSCRED on unix sockets
faro-file-descriptor-name = web         # name exposed through LISTEN_FDNAMES
faro-symlinks = /run/www.sock           # extra aliases for unix listeners
faro-accept = no                        # default
```

- `faro-accept = no`: the socket unit keeps the listening fd and watches it;
  on the first connection it starts the service, which takes over `accept()`.
  The parent never reads from the socket. Re-triggering only happens when the
  service is `STOPPED`.
- `faro-accept = yes`: exactly one stream listener. The manager keeps accepting
  while the service runs and queues up to 64 connected fds; the service is
  started with the **connected** fd, one connection at a time (inetd semantics,
  no hidden parallel instances). The queue is drained as services exit, so a
  burst of clients does not overflow the kernel backlog; when the queue is
  full the listener is temporarily removed from the loop.
- Up to 16 listeners per unit (fd 3..18). All are opened before the unit is
  considered started; any bind failure rolls back and leaves `failed=1`.
- Unix socket paths are unlinked before bind (stale-socket recovery) and
  again when the socket unit stops. `faro-socket-mode` / `faro-socket-user` /
  `faro-socket-group` are applied after bind; a failing `chmod`/`chown` rolls
  the unit back (`FARO.E.SOCKET.USER` / `FARO.E.SOCKET.GROUP` at load time for
  bad names).
- `faro-listen-netlink =` takes `protocol [group-mask]`, e.g. `route 0x1`,
  `kobject_uevent`, `audit 0x4`; `nl_pid` is left 0 so the kernel assigns a
  unique port id. Binding groups needs privileges, exactly as with raw netlink.
- `faro-bind-ipv6-only = default` leaves the kernel default alone; `both` sets
  `IPV6_V6ONLY=0`, `ipv6-only` sets it to 1.
- `faro-file-descriptor-name =` is repeated once per passed fd in
  `LISTEN_FDNAMES` (colon-separated), defaulting to the unit name.
- `faro-symlinks =` creates aliases to the bound unix path after bind and
  removes them on stop; it is a load error for non-unix listeners.
- Sequence-packet listeners are unix-only (`SOCK_SEQPACKET`, connection
  oriented, `faro-accept = no`).
- A running socket keeps its already-bound fds across `reload`, so a live
  service is not detached from its listener. Changes to any `faro-listen-*`
  setting take effect after stopping the socket unit, running `reload`, and
  starting it again.

## 13. Failure conditions

`failure-conditions=` decides when a stopped process counts as failed, using
dinit's three values:

| value | a stop counts as failure when |
|---|---|
| `none` | never |
| `process-stops` | the main process stops for any reason, unless faro asked it to stop |
| `process-fails` (default) | non-zero exit, or a signal other than HUP/INT/TERM/USR1/USR2/KILL |

An operator-initiated stop (`stop`, `restart`, shutdown) is never a failure.
A service that exits before signalling readiness, or whose `faro-exec-start-post`
fails, is a failed start: any still-running main process is stopped first, then
the normal restart policy is applied. A scripted unit whose start fails is
retried under the same policy and limit.
Dependency failure propagation is unchanged: a failed `depends-on` still fails
its dependents. The flag feeds `restart = on-failure` and `is-failed`. A failed
start (spawn error, failed `faro-exec-start-pre`, a main process that exits
before readiness, failed `faro-exec-start-post`, `start-timeout` expiry) is
retried under the same restart policy and limit, not just a failed main process.

An explicit `start` supersedes a pending automatic retry: it cancels the old
restart timer and clears both `restart_pending` and its deadline before the
new attempt is spawned.

A restart with `smooth-recovery = no` is a graph-visible stop: hard dependents
are stopped for the duration and restarted when the dependency is ready again.
With `smooth-recovery = yes` the dependency is replaced while its dependents
keep running.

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

### dinit binary protocol

The same control socket also accepts dinit control-protocol v6 packets. A
connection is classified by its first byte: `<= 30` is a dinit command, `{` is
Faro line-JSON. Handles are connection-local and map to stable unit ids, so
reload cannot invalidate an outstanding client references.

Implemented commands: `QUERYVERSION`, `FINDSERVICE`, `LOADSERVICE`,
`STARTSERVICE`, `STOPSERVICE`, `WAKESERVICE`, `RELEASESERVICE`, `UNPINSERVICE`,
`LISTSERVICES(5)`, `UNLOADSERVICE`, `SHUTDOWN`, `ADD_DEP`/`REM_DEP`,
`ENABLESERVICE`, `QUERY_LOAD_MECH`, `QUERYSERVICENAME`, `RELOADSERVICE`,
`SETENV`, `SERVICESTATUS(5/6)`, `SETTRIGGER`, `CATLOG`, `SIGNAL`,
`QUERYSERVICEDSCDIR`, `CLOSEHANDLE`, `GETALLENV`, `LISTENENV`.

Status buffers carry the real pid and file mtime so `dinitctl status/start`
does not warn about a stale service description. Service events are emitted as
both `SERVICEEVENT5` and legacy `SERVICEEVENT`; restart synthesizes the
`STOPPED` transition when a synchronous restart would otherwise skip it.
Binary `SIGNAL` uses the same manager path as JSON `signal`, including the
unit's process-group policy and pid-reuse checks; 0 and values above 64 are
`SIGNAL_BADSIG` before any `kill(2)`. `ADD_DEP` accepts dinit's three packet
types: 0 `requires`, 2 `waits-for`, 3 `milestone`; type 1 is `BADREQ`.
`ENABLESERVICE` keeps the packet's dependency type (it does not rewrite a
REGULAR dependency into `wants`) and acknowledges once the dependency is
installed, leaving the dependent's activation asynchronous. The v7 status
reply reports whether that dependency already existed.
`SHUTDOWN` uses dinit's `shutdown_type_t` values: 2 halt, 3 poweroff, 4 reboot.
REMAIN, SOFTREBOOT and KEXEC are refused with `NAK` without stopping services.

## 15. M0 scope

Implemented: parsing, four-state machine, activation, process/scripted,
`faro-exec-start-pre`/`faro-exec-start-post`, `stop-command`, `term-signal`, restart with
limit, control socket, status/list/is-started/is-failed/catlog/pin/unpin/
signal/restart/release/wake/add-dep/rm-dep/getallenv/listenenv/setenv/unsetenv/reload/exec-reload/
query-load-mech/environment/
shutdown, enable/disable/is-enabled/mask/unmask/unload, `boot.d` startup,
manager environment file, host/container probe, text logs, checker.

Implemented additionally: cgroup placement, early boot stages S0–S8, timer
units (monotonic triggers + the `faro-on-calendar` subset below).

Implemented additionally: socket units (socket activation, both modes),
mount units with an asynchronous helper and `/etc/fstab` import, swap units,
target units, bgprocess/triggered/chain-to, dependency release.

Deliberately deferred: nothing from the first-version scope; remaining gaps are
listed in COMPAT.md.
