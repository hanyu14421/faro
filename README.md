# faro

**faro** — a lighthouse keeper for your machine. A small, predictable PID 1 init
and service supervisor for Linux, written from scratch in C and C++.

> keeps the light on

English | [简体中文](README.zh-CN.md)

Faro is not another systemd. It takes dinit's process and dependency model,
uses dinit's flat unit-file syntax and a handful of good ideas from systemd's
runtime behaviour, and refuses the parts we consider wrong: no sandboxing, no
binary log format, no D-Bus, no cgroup accounting.

## Status

M0 — the kernel of the supervisor is in place:

- four-state service model (`STOPPED` / `STARTING` / `STARTED` / `STOPPING`)
- hard/soft dependencies (`depends-on`, `waits-for`, `depends-ms`), explicit ordering (`after`, `before`), activation cascade,
  runtime `add-dep` / `rm-dep`, and dinit package directories (`waits-for.d`, `depends-on.d`, `depends-ms.d`)
- `process`, `scripted`, `bgprocess` and `triggered` service types, `faro-exec-start-pre` / `faro-exec-start-post`,
  `stop-command`, `term-signal`, `rlimit-*`, restart policy with limits
- dinit-style flat unit files (`key = value`, `+=`, `#` comments); extensionless
  service files are accepted, and `type = internal` makes a target
- `prepared-by` preparation services and `ready-notification = pipefd:N|pipevar:NAME`
- dinit dependency directories (`waits-for.d`, `depends-on.d`, `depends-ms.d`)
- plain-text per-service logs with `logfile`, `logfile-uid`, `logfile-gid` and
  `logfile-permissions`; `log-type = none|file`; `faro-log-to` shares a target log
- Linux I/O priority via `ioprio = none|idle|best-effort:0..7`
- Unix socket control protocol (line-delimited JSON) with `faro-ctl`, including
  live `reload` on SIGHUP or command
- manager environment file with `!clear` / `!unset` / `!import`
- `enable`/`disable` with `boot.d` links, `mask`/`unmask` (link to `/dev/null`),
  `unload`, `is-enabled`
- `failure-conditions=none|process-stops|process-fails` (dinit semantics)
- `type = notify` readiness (`$NOTIFY_SOCKET`, `READY=1`, `STATUS=`, `MAINPID=`),
  `faro-notify-access`, `faro-watchdog-sec` (`WATCHDOG=1`), no libsystemd link
- `smooth-recovery`, `faro-kill-mode`, `faro-send-sigkill`,
  `faro-final-kill-signal`, `faro-success-exit-status`,
  `faro-restart-prevent-exit-status` / `faro-restart-force-exit-status`
- `subscribe`: line-JSON event stream with a snapshot and a monotonic `seq`
- socket units: `faro-listen-stream`/`faro-listen-datagram`/`faro-listen-fifo`,
  `faro-accept = yes|no`, fd 3 + `LISTEN_FDS`/`LISTEN_PID` passing, backlog,
  reuse-port, free-bind, IPv6-only, credentials, descriptor name, symlinks and
  socket ownership/mode
- mount units: `type = mount` with `what`/`where`/`fstype`/`options`, plus
  `/etc/fstab` import via `--fstab` (`noauto` respected); `UUID=`/`LABEL=`/
  `PARTUUID=`/`PARTLABEL=` resolve through `/dev/disk/by-*` at mount time,
  fstab `/` options are applied with `MS_REMOUNT` before other mounts, nested
  mounts get implicit parent dependencies, `faro-requires-mounts-for` mirrors
  systemd, mounts run in a child helper with a timeout, and local fstab mounts
  aggregate into `local-fs.target`. Mount failure policy is explicit:
  `faro-mount-failure = emergency|continue`; the last action wins over
  `faro-mount-critical`; invalid values fail closed as `emergency`, so a typo
  can never silently downgrade boot to `continue`
- swap units: `type = swap` with `what`/`options` (`pri`, `discard`), also
  generated from fstab swap entries, with the same `UUID=`/`LABEL=` device
  resolution; swap files automatically require their containing mount, and
  `swapon(2)`/`swapoff(2)` run without external tools
- timer units: `faro-on-boot`, `faro-on-startup`, `faro-on-active`,
  `faro-on-unit-active`, `faro-on-unit-inactive`, and `faro-on-calendar`
  (weekday/date/lists/ranges/steps, or `HH:MM`), with accuracy,
  randomized-delay, remain-after-elapse and persistent semantics
- early boot S0–S8 as PID 1 (proc/sys/dev/run, root-ro/fsck-root/root-rw,
  machine-id, random-seed, hostname) with per-stage COMPLETE records and a
  recovery mode that never exits; root fsck treats only 0/1 as success, and
  reboot-required, uncorrectable, unknown, signalled or exec-failed results
  fail the boot stage
- shutdown stops dependents before unmounting, retries busy mounts with
  `MNT_DETACH`, keeps failed mounts visible and counts units left for kernel
  cleanup, performs a real `swapoff` for active swap, and runs an optional
  shutdown hook before the final reboot/poweroff syscall
- cgroup placement: join an existing v2 leaf (`run-in-cgroup=`, `--cgroup-path`),
  never create or limit; `control-group` stop waits for an empty cgroup and
  uses `cgroup.kill` for the final SIGKILL
- stop lifecycle: idempotent `stop`, timeout, final signal with bounded reaping
  grace, a separately bounded `ExecStopPost`, hook failures are warnings and
  never fail a running service
- host/container/cgroup probe, `faro-ctl environment`
- unit linter with stable diagnostic codes (`faro-check`)
- self-written event loop: epoll + signalfd + monotonic timers + defer queue
- text logs only, one file per unit; `faro-log-max-bytes` / `faro-log-rotate` rotate logs at main-process start, with rollback and explicit partial-failure warnings, and `faro-ctl catlog UNIT [LINES]` prints a bounded tail

See `docs/SPEC.md` for the full behaviour contract.

## Build

```sh
meson setup build
ninja -C build

# Optional in-tree tests (C18 / C++17)
meson setup build-tests -Dtests=true
ninja -C build-tests
meson test -C build-tests --print-errorlogs
```

Requirements: Linux, a C18/C++17 toolchain (GCC 11+ or Clang 18+), Meson ≥ 1.1, Ninja. No third-party
libraries. glibc and musl are both supported; the build is warning-free
(`-Werror`).

Produces `build/faro`, `build/faro-ctl`, `build/faro-check`.

## Quick start

```sh
mkdir -p /tmp/faro/units /tmp/faro/logs
cp data/examples/*.service /tmp/faro/units/

./build/faro --units /tmp/faro/units --log-dir /tmp/faro/logs \
             --socket /tmp/faro/control.sock &

./build/faro-ctl --socket /tmp/faro/control.sock list
./build/faro-ctl --socket /tmp/faro/control.sock start sleeper
./build/faro-ctl --socket /tmp/faro/control.sock status sleeper
./build/faro-ctl --socket /tmp/faro/control.sock stop sleeper
```

A process unit looks like this:

```ini
# Example sleeper service
type = process
command = /usr/bin/sleep 3600
faro-description = Example sleeper service
depends-on = db.service
after = db.service
restart = on-failure
restart-delay = 2
run-as = nobody
faro-environment = LANG=C
```

## Design rules

1. **Lifecycle is dinit's.** One state machine, no job objects, cancellation is
   the opposite command.
2. **Syntax is dinit's.** Flat `key = value` files; native dinit keys keep
   their names, faro-only features use `faro-*` keys.
3. **Everything textual.** Logs, IPC and state files are plain text.
4. **No sandboxing, ever.** Isolation belongs to containers and VMs. Faro only
   *places* processes into cgroups that already exist.
5. **Small files, no globals.** Each subsystem owns one directory; the manager
   is the only owner of state.
6. **Never lie about failure.** Every boot stage either completes or enters
   recovery; PID 1 never exits on its own.

## Layout

```
include/faro/      C ABI headers of the core kernel
src/event/         event loop, child reaping
src/core/          service state machine, spawning
src/unit/          dinit flat-syntax parser and unit model
src/ipc/           JSON helpers
src/manager/       supervisor, control, mount/swap/timer/socket, entry point
src/log/           text logging
src/boot/          early boot stages
src/env/           host/container/cgroup detection
cli/faro-ctl/      control client
cli/faro-check/    unit linter
data/examples/     example units
tests/             C18 / C++17 unit tests
docs/              specification and compatibility notes
```

## Documentation

- [`docs/README.md`](docs/README.md) — documentation index and maintenance rules
- [`docs/SPEC.md`](docs/SPEC.md) — behaviour contract
- [`docs/ARCH.md`](docs/ARCH.md) — architecture and source layout
- [`docs/IPC.md`](docs/IPC.md) — control protocol
- [`docs/COMPAT.md`](docs/COMPAT.md) — supported / unsupported directives
- [`docs/EARLY-BOOT.md`](docs/EARLY-BOOT.md) — early boot stages
- [`docs/BOOT-LAYERS.md`](docs/BOOT-LAYERS.md) — bootstrap / mount-manager boundary
- [`docs/DINIT-BOOT-REFERENCE.md`](docs/DINIT-BOOT-REFERENCE.md) — bare-metal dinit PID 1 reference
- [`docs/PROVENANCE.md`](docs/PROVENANCE.md) — where the ideas come from
- [`docs/STYLE.md`](docs/STYLE.md) — code style and build rules
- [`tests/README.md`](tests/README.md) — test suite layout and coverage
- [`README.zh-CN.md`](README.zh-CN.md) — Chinese entry point

## Licence

MIT. See [`LICENSE`](LICENSE).
