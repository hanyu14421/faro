# Provenance

Faro is independently written. Its behaviour is modelled on two upstream
projects, whose source code was read for understanding only.

## References

- **dinit** (Apache-2.0) — reference for the service state machine (four states,
  target/pin dimensions, no job objects), the dependency and activation model
  (`depends-on`, `waits-for`, `before`/`after`), the process model (`process`,
  `bgprocess`, `scripted`, `internal`), environment handling, and the
  `dinitctl` command vocabulary including `enable`/`disable`/`mask`.
  No code copied. dinit's `dasynq` event library is intentionally not used;
  Faro's event loop is its own epoll/signalfd implementation.

- **systemd** (LGPL-2.1-or-later) — reference for diagnostic style with
  stable codes, calendar timer and socket unit semantics, environment
  detection (PID 1 detection, container detection order, cgroup version
  detection), and the shape of early boot. No systemd INI syntax is accepted.
  No code copied: LGPL code cannot be relicensed, and none was needed.

- **OpenRC** — reference for early-boot practicalities only (verify `/proc`
  after mounting, mount flags, container skips). No code copied.

## Statement

```
Reference: dinit and systemd for architecture and behaviour.
No source code copied; all implementation independently written.
```

Every line in this repository is original work licensed under MIT. If a future
contribution is derived from an upstream file, it must be marked at the top of
that file with its origin and licence, and it must not be Apache-2.0 code
without the NOTICE obligations being met.
