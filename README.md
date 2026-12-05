# faro

**faro** — a lighthouse keeper for your machine. A small, predictable PID 1 init
and service supervisor for Linux, written from scratch in C and C++.

> keeps the light on

Faro is not another systemd. It takes dinit's process and dependency model,
borrows systemd's unit-file syntax and a handful of good ideas from systemd's
runtime behaviour, and refuses the parts we consider wrong: no sandboxing, no
binary log format, no D-Bus, no cgroup accounting.

## Status

M0 — the kernel of the supervisor is in place:

- four-state service model (`STOPPED` / `STARTING` / `STARTED` / `STOPPING`)
- hard/soft dependencies (`Requires=`, `Wants=`), explicit ordering (`After=`, `Before=`), activation cascade,
  runtime `add-dep` / `rm-dep`
- `process` and `scripted` service types, `ExecStartPre=` / `ExecStartPost=`,
  `stop-command`, `term-signal`, restart policy with limits
- systemd-style unit files (`[Unit]`, `[Service]`, `[Install]`)
- Unix socket control protocol (line-delimited JSON) with `faro-ctl`, including
  live `reload` on SIGHUP or command
- manager environment file with `!clear` / `!unset` / `!import`
- `enable`/`disable` with `boot.d` links, `mask`/`unmask` (link to `/dev/null`),
  `unload`, `is-enabled`
- `failure-conditions=none|process-stops|process-fails` (dinit semantics)
- `Type=notify` readiness (`$NOTIFY_SOCKET`, `READY=1`, `STATUS=`, `MAINPID=`),
  `NotifyAccess=`, `WatchdogSec=` (`WATCHDOG=1`), no libsystemd link
- `smooth-recovery=`, `KillMode=`, `SendSIGKILL=`, `FinalKillSignal=`,
  `SuccessExitStatus=`, `RestartPreventExitStatus=`/`RestartForceExitStatus=`
- `subscribe`: line-JSON event stream with a snapshot and a monotonic `seq`
- socket units: `ListenStream=`/`ListenDatagram=`/`ListenFIFO=`, `Accept=yes|no`,
  fd 3 + `LISTEN_FDS`/`LISTEN_PID` passing
- timer units: `OnBootSec=`, `OnActiveSec=`, `OnUnitInactiveSec=`, and
  `OnCalendar=` for minutely/hourly/daily/weekly/monthly/yearly or `HH:MM`
- early boot S0–S8 as PID 1 (proc/sys/dev/run, root-rw, machine-id, random-seed,
  hostname) with per-stage COMPLETE records and a recovery mode that never exits
- cgroup placement: join an existing v2 leaf (`run-in-cgroup=`, `--cgroup-path`),
  never create or limit
- host/container/cgroup probe, `faro-ctl environment`
- unit linter with stable diagnostic codes (`faro-check`)
- self-written event loop: epoll + signalfd + monotonic timers + defer queue
- text logs only, one file per unit

- timers: monotonic and `OnCalendar` (weekday/date/lists/ranges/steps),
  `OnStartupSec`, `OnUnitActiveSec`, `AccuracySec`, `RandomizedDelaySec`,
  `RemainAfterElapse`, `Persistent`
- socket activation: unix/TCP/UDP/FIFO/netlink/seqpacket, `Accept=yes|no`
  with a bounded connection queue, fd passing, `ReusePort`, `FreeBind`,
  `BindIPv6Only`, `PassCredentials`, `FileDescriptorName`, `Symlinks`,
  socket ownership

See `docs/SPEC.md` for the full behaviour contract.

## Build

```sh
meson setup build
ninja -C build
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
[Unit]
Description=Example sleeper service
Requires=db.service
After=db.service

[Service]
Type=process
ExecStart=/usr/bin/sleep 3600
Restart=on-failure
RestartSec=2
User=nobody
Environment=LANG=C

[Install]
WantedBy=default.target
```

## Design rules

1. **Lifecycle is dinit's.** One state machine, no job objects, cancellation is
   the opposite command.
2. **Syntax is familiar.** systemd INI keys for the common cases, lowercase
   dinit extensions where dinit's semantics differ.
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
src/unit/          INI reader, unit model and parser
src/ipc/           JSON helpers
src/manager/       supervisor, control server, entry point
src/log/           text logging
cli/faro-ctl/      control client
cli/faro-check/    unit linter
data/examples/     example units
docs/              specification and compatibility notes
```

## Documentation

- [`docs/SPEC.md`](docs/SPEC.md) — behaviour contract
- [`docs/ARCH.md`](docs/ARCH.md) — architecture and source layout
- [`docs/IPC.md`](docs/IPC.md) — control protocol
- [`docs/COMPAT.md`](docs/COMPAT.md) — supported / unsupported directives
- [`docs/EARLY-BOOT.md`](docs/EARLY-BOOT.md) — early boot stages
- [`docs/BOOT-LAYERS.md`](docs/BOOT-LAYERS.md) — planned bootstrap / mount-manager split
- [`docs/DINIT-BOOT-REFERENCE.md`](docs/DINIT-BOOT-REFERENCE.md) — bare-metal dinit PID 1 reference
- [`docs/PROVENANCE.md`](docs/PROVENANCE.md) — where the ideas come from

## Licence

MIT. See [`LICENSE`](LICENSE).
