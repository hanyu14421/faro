# Architecture

## Layers

```
 cli/            faro-ctl (client), faro-check (linter)
 src/manager/    supervisor logic, control server, main()
 src/manager/    manager.{cpp,hpp}      unit table, load/reload, queries
 src/manager/    spawn_host.cpp        spawn chains, signals, exit handling
 src/manager/    manager_util.cpp      shared helpers, child callback
 src/manager/    manager_internal.hpp  translation-unit-private declarations
 src/manager/    control.{cpp,hpp}     Unix socket protocol
 src/manager/    report.cpp            status/list JSON, env, pin
 src/manager/    mount.cpp             mount units, fstab import, local-fs graph
 src/manager/    swap.cpp              swap units and fstab swap entries
 src/manager/    device.{cpp,hpp}      UUID/LABEL/PARTUUID resolution
 src/manager/    enable.cpp            boot.d, mask.d, enable/disable
 src/manager/    events.cpp            subscribe snapshot and diff stream
 src/manager/    notify.cpp            notify socket, MAINPID, watchdog
 src/manager/    timer.{cpp,hpp}       timer unit arming
 src/manager/    timer_calendar.cpp    OnCalendar subset
 src/manager/    cgroup.cpp            leaf validation for placement
 src/manager/    socket.cpp            socket binding, accept, fd passing
 src/unit/       unit.{cpp,hpp}        unit model and loader entry
 src/unit/       unit_lines.cpp        dinit flat-syntax line reader
 src/unit/       unit_apply.cpp        key application and validation
 src/unit/       unit_util.cpp         name/value and path helpers
 src/unit/       ini.cpp               legacy INI reader
 src/boot/       early boot stages S0–S8 (PID 1 only)
 src/env/        host/container/cgroup detection
 src/ipc/        flat-JSON encode/decode for the control protocol
 src/log/        text log writer
 src/core/       service descriptor, spawn/signal (C)
 src/event/      event loop (C), child reaping (C)
```

C owns the bottom (syscalls, waitpid, epoll, signalfd). C++ owns the top (strings,
containers, parsing). The boundary is `include/faro/*.h`, plain C ABI, no
exceptions thrown across it.

## Event loop

Self-written, no dasynq, no libuv:

- `epoll` for descriptors, `signalfd` for signals, monotonic clock for timers,
  a small defer queue for work requested from callbacks.
- Six invariants:
  1. single-threaded; callbacks must not block;
  2. signals are read only from `signalfd` (the mask is blocked process-wide);
  3. `SIGCHLD` handling loops `waitpid(-1, WNOHANG)` until `ECHILD`, so orphans
     inherited from other parents are reaped here;
  4. PIDs are never trusted alone — the manager matches a child against a unit
     by pid while the unit holds that pid, and bumps `generation` on every new
     start;
  5. timer deadlines come from the monotonic clock and are never re-based, so
     they do not drift;
  6. callbacks never re-enter the state machine; they post work and let the
     manager finish its turn.

`faro_loop_run_once()` returns after one epoll round, expired timers (max 64),
and up to 64 deferred jobs.

## Manager

`Manager` owns the vector of `Unit`, the environment, and the run state. It is
the **only** state-machine owner: every transition of `faro_service` fields is
performed by `Manager` (including `transition_main_exit`). `src/core/service.c`
is deliberately a descriptor plus pure helpers (`faro_service_init`,
`faro_state_name`, `faro_service_is_active`); it has no second start/stop entry
point.

Ordering of a start:

1. `start()` sets `target = STARTED`;
2. `advance()` resolves requirements: start hard deps first, mark broken chains;
3. `start_unit()` sets `STARTING`, then `spawn_stage()` forks `ExecStartPre`
   or the main command;
4. child exit → `handle_child()` walks the pre/main chain, then
   `Manager::transition_main_exit()` records the status and failure class;
5. restart is a timer, never a busy loop.

Async objects (timers, notify fds, socket watches) never store a vector index.
Each `Unit` has a `uint64_t id` stable across reload, and callbacks resolve the
current index through `index_of_id()`; a callback for a removed unit is simply
ignored. Auxiliary process pids live in `aux_pid`, separate from `main_pid` and
`svc.pid`.

## Control surface

There is one control semantics layer, not one per wire protocol. `Control`'s
`do_start_unit` / `do_stop_unit` / `do_restart_unit` / `do_signal_unit` /
`do_wake_unit` / `do_release_unit` / `do_install_dep` / `do_remove_dep` /
`do_reload_unit` / `do_reload_all` / `do_trigger_unit` / `do_unload_unit` /
`do_shutdown_action`
helpers own pin ordering, activation mode, dependency installation, reload,
trigger and shutdown semantics, and make the `Manager` call. The JSON
dispatcher and the dinit v6 binary adapter both call these helpers and only
differ in parsing and reply rendering (JSON error object vs
`ACK`/`NAK`/`ALREADYSS`/`PINNED*`). The dinit
adapter is therefore a protocol front-end, never a second backend: it holds no
lifecycle state and does not reimplement pin or dependency rules.

## Source layout rules

- One subsystem per directory; a file never reaches "sideways" into another
  subsystem's private headers — `src/<sub>/<name>.hpp` includes only public
  headers from `include/` or its own directory.
- Maximum 700 lines per file.
- The build is warning-free with `-Wall -Wextra -Wpedantic -Werror` plus a
  curated extra set (see `meson.build`).
- No globals except in `main.cpp`, where the signal callback needs a process-
  wide handle.

## Error policy

- Library functions return negative errno (C) or fill a `std::string &err`
  (C++); they never exit.
- The manager logs, marks the unit failed with a reason, and continues.
- PID 1 never exits on a unit failure; only an explicit shutdown ends it.
