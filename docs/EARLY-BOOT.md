# Early boot

Only relevant when faro runs as PID 1. In supervisor mode (`--supervise`) the
stages are skipped; `--early-boot` forces them in a normal process for testing.

Status: S0–S8 implemented in `src/boot/boot.c` (precheck-driven, so a container
where everything is already mounted turns them into no-ops), S9 is the manager's
`start_boot`, recovery is implemented in `main` (control socket stays up, boot
root is skipped, optional emergency shell, PID 1 never exits). S5 is split into
the dinit-shaped root sequence: `root-ro` → `fsck-root` → `root-rw`.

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
| S4 | `/run` not mounted | `mount("tmpfs", "/run", MS_NOSUID\|MS_NODEV, mode=0755,size=10%)` | create `/run/faro`, `/run/lock` (01777) |
| S5 | root may be read-write | remount root `ro`, then make `/` `rshared`; skip remount for overlay/squashfs and for initramfs `rootfs` | `statvfs` reports read-only (except skipped types) |
| S5.1 | root is a block device, fstab passno != 0, `fsck.<type>` exists | run the distribution `fsck -C … -t <type> <device>` | exit 0/1 continue; any nonzero exit, abnormal termination or exec failure fails boot |
| S5.2 | root may be read-only | remount root `rw`; skip overlay/squashfs and `rootfs` | `statvfs` reports writable |
| S6 | `/etc/machine-id` unreadable | read it, else generate a random id and write `/run/machine-id` | 32 hex chars |
| S7 | `/dev/urandom` present | write 32 bytes from `/dev/urandom` to `/run/faro/random-seed` (0600) | write succeeds |
| S8 | `/proc/sys/kernel/hostname` | write `hostname` from `/etc/faro/hostname` if present | read back equals |
| S9 | units dir readable | start `faro-boot.target` and wait for `local-fs.target` | manager reports the boot transaction complete or failed |

Container/no-PID1 adjustments, following systemd's detection rules:

- skip S1–S5.2 when `/proc`, `/sys`, `/dev`, `/run` are already mounted (the
  container runtime did it);
- skip S5–S5.2 (root remount and root fsck) and S8 (hostname) inside a container
  unless explicitly allowed;
- never `reboot(2)` or `shutdown` from a container — refuse with
  `FARO.E.BOOT.CONTAINER_REFUSED`.

What we take from OpenRC's early boot era: verify that `/proc` really works
instead of trusting the mount call (`/proc/self/stat` read), mount with
`noexec,nosuid,nodev` where possible, give `/run` and `/run/lock` explicit
permissions, and skip root remount/fsck inside containers.

What we do not take: runlevels, `svcdir`, `udev`/`mdev` handling, fsck for
non-root filesystems, hwclock, `restorecon`. Swap is a manager unit with its
own state, not an early-boot stage; non-root filesystems are external units or
distribution policy.

## Recovery

When a stage returns `FATAL`:

1. record the failing stage and the errno (`/run/faro/boot-failure.log`, stderr/console);
2. log to console and, if possible, to `/run/faro/boot-failure.log`;
3. drop to an emergency shell if one is configured (`/etc/faro/emergency-shell`),
   otherwise idle;
4. accept `faro-ctl` commands on the control socket if it is up;
5. never exit, never reboot in a loop.
