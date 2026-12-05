# Early boot layers

Status: implemented as a code boundary. Bootstrap lives in `src/boot/boot.c`;
mount, swap and fstab handling live in `src/manager/mount.cpp` and
`src/manager/swap.cpp`. The two layers are not separate binaries and share no
private state: bootstrap finishes, then the manager builds and activates the
mount graph.

This document fixes that boundary so new mount features do not turn bootstrap
into a mount library. `DINIT-BOOT-REFERENCE.md` records the dinit graph this
shape was checked against.

## Why split

Bootstrap answers one question: *is there enough of a system to execute units?*
That means console, `/proc`, `/sys`, `/dev`, `/run`, a writable root and the
machine identity. It is a fixed sequence with no per-unit state.

Mounts are different. A mount has its own identity, dependencies, ordering,
failure policy and teardown. Modelling it as another boot stage would force
every mount feature into a global stage machine and make recovery coarse.
Mounts are units managed by the same four-state engine as services.

## Bootstrap layer

Owns, in order:

| stage | responsibility |
|---|---|
| S0 | console: `/dev/console`, stdio of PID 1 |
| S1 | `/proc` |
| S2 | `/sys` (and `/sys/fs/cgroup` visibility check) |
| S3 | `/dev`: devtmpfs, then static device nodes only if devtmpfs is unavailable |
| S4 | `/run`, `/run/faro`, log and state directories |
| S5 | root read-only remount and recursive shared propagation |
| S5.1 | root fsck when fstab passno is nonzero and `fsck.<type>` exists |
| S5.2 | root read-write remount |
| S6 | machine identity: `/etc/machine-id` fallback |
| S7 | random seed |
| S8 | hostname |

S9 is not a bootstrap step: it is the manager's `start_boot`, which starts
`faro-boot.target`, waits for `local-fs.target` and then pulls the `boot.d`
units. Recovery is a `main` path, not another stage.

Guarantees handed to the manager:

- PID 1 has usable stdio and can log.
- `/proc`, `/sys`, `/dev`, `/run` exist and are mounted.
- Root is mounted read-write when possible; a container may skip the remount.
- No service unit has been started yet.

Outcome is `COMPLETE` or `FATAL`. `FATAL` enters recovery; PID 1 does not exit.
Container detection skips stages that need privileges or hardware.

Bootstrap must not know about `/etc/fstab`, mount units or block devices
outside the root check. Its only mount operations are the ones above.

## Mount manager layer

Runs after bootstrap `COMPLETE`, before the first service activation. It is a
manager subsystem, not a boot stage.

### Unit surface

- Unit kind `mount`, name `<escaped-path>.mount` using systemd-style escaping
  (leading `/`, `/` → `-`, unsafe bytes → `\xNN`).
- Keys: `what`, `where`, `fstype`, `options`, `faro-mount-lazy`,
  `faro-mount-auto`, `faro-mount-timeout`, `faro-mount-device-wait`,
  `faro-mount-critical`, `faro-mount-failure = emergency|continue`.
- `swap` is a separate unit kind: `what`, `options` (`pri`, `discard`),
  `faro-swap-auto`, generated from fstab or defined directly.
- Existing four states are reused: `STOPPED` (not mounted), `STARTING`
  (`mount(2)` in progress or helper running), `STARTED` (mounted), `STOPPING`
  (unmount in progress). Failure is the flag plus reason, no job ids.
- `automount`/autofs is not planned.

### Dependency surface

- `depends-on`, `waits-for`, `depends-ms`, `after` and `before` work unchanged
  between mounts and services.
- A mount nested below another mount point gets an implicit hard dependency on
  its nearest parent. A swap file gets an implicit hard dependency on the
  deepest mount unit containing it; a swap file without a dedicated mount unit
  is warned and left to the already-mounted root.
- `faro-requires-mounts-for` resolves a service path to the deepest containing
  mount unit.
- Device identifiers (`UUID=`, `LABEL=`, `PARTUUID=`, `PARTLABEL=`) are
  resolved at mount time, not load time.

### fstab import

- `/etc/fstab` is translated into mount and swap units at load time.
- Local entries are activated by the boot transaction. `_netdev` and network
  filesystem types wait for `network.target` / `network-online.target`.
- `noauto` lines are loaded but not activated; `faro-ctl start` can start them.
- The root entry is not a mount unit: its options are applied with
  `MS_REMOUNT` after bootstrap makes root writable.
- Incomplete or non-absolute entries are diagnostics; boot continues.
- `reload` is definition-only. New mount/swap entries load as `STOPPED`;
  existing definitions are kept; removed entries are not unmounted.

### Failure and recovery

- Local fstab mounts are aggregated by an in-memory `local-fs.target`.
  `faro-mount-failure=emergency` entries are milestones: their failure fails
  the target and the boot transaction.
- A generated `faro-boot.target` requires `local-fs.target` and pulls the
  `boot.d` wants only after it succeeds.
- `continue` records the failed unit and lets boot proceed. There is no
  `ignore`: every failed mount remains visible.
- An invalid `faro-mount-failure` value is an error and is treated as
  `emergency` (fail closed).
- A failed critical mount makes `main` enter recovery, start
  `/etc/faro/emergency-shell` if executable, and keep the control socket
  available; boot services stay unstarted.
- A boot.d device manager that fstab needs sets `faro-before-local-fs = yes`;
  it starts before the barrier and local mounts wait for it.
- No implicit all-filesystem fsck. Only the root check belongs to bootstrap;
  other filesystems are external units if wanted.
- Shutdown stops dependents first. A busy mount gets a lazy `MNT_DETACH`; if
  that also fails the unit stays failed, the failure is counted, and PID 1
  reports the unclean shutdown before the final syscall. Active swap is
  stopped with `swapoff(2)`.

### Interface between layers

The interface is a completed boot stage, not a shared C struct: bootstrap
returns success/fatal plus the mounted root; the manager then owns the fstab
graph. Bootstrap never calls mount units, and the mount manager does not re-run
boot stages or re-probe assumptions bootstrap already established.

## Maintenance rules

1. New mount/swap behaviour belongs to `src/manager`, not `src/boot`.
2. New root behaviour belongs to `src/boot` and must be reflected in
   `EARLY-BOOT.md` and `SPEC.md`.
3. A new mount key updates `SPEC.md`, this file only when the layer boundary
   changes, and `COMPAT.md` when support status changes.
4. No second mount implementation in a shell helper; the unit graph is the
   only source of mount state.

## Non-goals

- udev, hotplug discovery, autofs.
- Network mount dependencies beyond explicit `network.target` waits.
- Per-service mount namespaces.
- Binary mount state databases.
