# Early boot

Only relevant when faro runs as PID 1. In supervisor mode (`--supervise`) the
stages are skipped.

Every stage is four steps: **precheck → execute → verify → record**. The result
is `COMPLETE` or `FATAL`. `FATAL` enters the recovery path and is reported on the
console; PID 1 does not exit. Progress is recorded in `/run/faro/boot-stage`
(one completed stage id per line) so a re-exec resumes instead of repeating.

| stage | precheck | execute | verify |
|---|---|---|---|
| S0 | console fds exist | open `/dev/console`, dup to 0/1/2 | write a boot banner and read back? no: fd is writable |
| S1 | `/proc` not mounted | `mount("proc", "/proc", NULL, MS_NOSUID\|MS_NOEXEC\|MS_NODEV)` | read `/proc/self/stat` |
| S2 | `/sys` not mounted | `mount("sysfs", "/sys", ...)` | `/sys/kernel` exists |
| S3 | `/dev` not mounted or devtmpfs already present | `mount("devtmpfs", "/dev", MS_NOSUID)` | `/dev/null` open works |
| S4 | `/run` not mounted | `mount("tmpfs", "/run", MS_NOSUID\|MS_NODEV, size=…)` | create `/run/faro` |
| S5 | root may be read-only | remount root `rw` (bind remount of `/`) | write probe file in `/run`, not root |
| S6 | `/etc/machine-id` unreadable | read it, else generate a random id and write `/run/machine-id` | 32 hex chars |
| S7 | `/dev/urandom` present | seed the CSPRNG from it; save seed under `/run/faro/random-seed` | read succeeds |
| S8 | `/proc/sys/kernel/hostname` | write `hostname` from `/etc/faro/hostname` if present | read back equals |
| S9 | units dir readable | start the `boot` root unit | manager reports at least one STARTED child |

Container/no-PID1 adjustments, following systemd's detection rules:

- skip S1–S5 when `/proc`, `/sys`, `/dev`, `/run` are already mounted (the
  container runtime did it);
- skip S5 (root remount) and S8 (hostname) inside a container unless explicitly
  allowed;
- never `reboot(2)` or `shutdown` from a container — refuse with
  `FARO.E.BOOT.CONTAINER_REFUSED`.

What we take from OpenRC's early boot era: verify that `/proc` really works
instead of trusting the mount call (`/proc/self/stat` read), mount with
`noexec,nosuid,nodev` where possible, give `/run` and `/run/lock` explicit
permissions, and skip root remount/fsck inside containers.

What we do not take: runlevels, `svcdir`, `udev`/`mdev` handling, fsck, swap,
hwclock, `restorecon`. Those are either obsolete or belong to the distribution.

## Recovery

When a stage returns `FATAL`:

1. record the failing stage and the errno;
2. log to console and, if possible, to `/run/faro/boot-failure.log`;
3. drop to an emergency shell if one is configured (`/etc/faro/emergency-shell`),
   otherwise idle;
4. accept `faro-ctl` commands on the control socket if it is up;
5. never exit, never reboot in a loop.
