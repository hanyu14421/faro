# Early boot: planned two-layer split

Status: design note. See `DINIT-BOOT-REFERENCE.md` for the bare-metal dinit
service graph this plan was checked against. The current code still runs one
`faro_boot_run()` sequence, with the root phase now split into S5/S5.1/S5.2
(`root-ro` → `fsck-root` → `root-rw`). This document fixes the boundary before
the code is split, so the mount manager can grow without turning bootstrap into
a mount library.

## Why split

Bootstrap answers one question: *is there enough of a system to execute units?*
That means console, `/proc`, `/sys`, `/dev`, `/run`, a writable root and the
machine identity. It is a fixed sequence with no per-unit state.

Mounts are different. A mount has its own identity, dependencies, ordering,
failure handling, retry and teardown. Modelling it as "stage S5" forces every
new mount feature into a global stage machine and makes rollback and recovery
coarse. They should be a unit kind managed by the same four-state engine as
services.

## Bootstrap layer

Owns, in order:

| stage | responsibility |
|---|---|
| B0 | console: `/dev/console`, stdio of PID 1 |
| B1 | `/proc` |
| B2 | `/sys` (and `/sys/fs/cgroup` visibility check) |
| B3 | `/dev`: devtmpfs, then static device nodes only if devtmpfs is unavailable |
| B4 | `/run`, `/run/faro`, log and state directories |
| B5 | root filesystem: remount read-write, fall back to read-only with a warning |
| B6 | machine identity: `/etc/machine-id` fallback, random seed, hostname |

Guarantees handed to the next layer:

- PID 1 has a usable stdio and can log.
- `/proc`, `/sys`, `/dev`, `/run` exist and are mounted.
- Root is mounted (possibly read-only) and the unit/log/state directories exist.
- No service unit has been started yet.

Outcome is still `COMPLETE` or `FATAL`. `FATAL` enters recovery; PID 1 does not
exit. Container detection skips the stages that need privileges or hardware,
as today.

Bootstrap must not know about `/etc/fstab`, mount units, or block devices. Its
only mount operations are the ones above.

## Mount manager layer

Runs after bootstrap `COMPLETE`, before the first service activation. It is a
manager subsystem, not a boot stage.

### Unit surface

- New unit kind `mount`, name `<escaped-path>.mount` using systemd escaping
  (leading `/`, `/` → `-`, other unsafe bytes → `\xNN`).
- Keys: `What=`, `Where=`, `Type=`, `Options=`, `DirectoryMode=`,
  `TimeoutSec=`, `LazyUnmount=`, `ForceUnmount=`.
- Optional companion `automount` is **not** planned: no autofs, no udev
  hotplug in this scope.
- Existing four states are reused: `STOPPED` (not mounted), `STARTING`
  (`mount(2)` in progress or helper running), `STARTED` (mounted), `STOPPING`
  (`umount(2)` in progress). Failure is the flag + reason, no job ids.

### Dependency surface

- `Requires=`/`Wants=`/`After=` work unchanged between mounts and services.
- A mount may depend on a device by path (`Requires=/dev/sda1` is expressed as
  a device unit or as `What=` identity); without udev this is a static path
  check, not hotplug.
- `Before=`/`After=` gives the ordering that today would be fstab line order.
- A service that needs a path can use `RequiresMountsFor=`; it expands to
  `Requires=` + `After=` on the corresponding `.mount` units.

### fstab import

- `/etc/fstab` is translated into mount units at load time (a generator step),
  not mounted by bootstrap.
- Local entries are activated by the boot transaction. `_netdev` and network
  filesystem types wait for `network.target` / `network-online.target`, which
  mirrors dinit's `early-fs-fstab` + `netmount` split.
- Lines that cannot be represented (unknown helper, malformed field count) are
  diagnostics; the boot continues.
- The root entry is not turned into a mount unit; its options are applied as
  a `MS_REMOUNT` of `/` after bootstrap has made root writable.
- `/proc`, `/sys`, `/dev`, `/run` entries are ignored if already owned by
  bootstrap.
- `noauto` lines are loaded but not activated; `x-systemd.*` options are
  recognised only where they map to a real key, otherwise warned.

### Failure and recovery

Per-mount policy, defaulting to the fstab intent:

- Implemented now: local fstab mounts are aggregated by an in-memory
  `local-fs.target`; `faro-mount-critical` entries are milestones whose
  failure fails the target. A generated `faro-boot.target` requires
  `local-fs.target` and pulls the boot.d wants only after it succeeds, so
  failed critical mounts leave boot services unstarted. Other mount failures
  are recorded but do not block the target. Both generated targets keep
  their dependency names across `reload`, so their graph does not disappear
  when the units directory is re-read.
- Implemented now: a failed critical mount also marks the boot transaction
  failed. `main` enters recovery, starts `/etc/faro/emergency-shell` if it
  exists, and otherwise keeps the control socket available; boot.d services
  stay unstarted.
- A boot.d device manager that fstab needs sets `faro-before-local-fs = yes`;
  it starts before the barrier and local mounts wait for it, so the barrier
  does not deadlock on `/dev/disk/by-*` links.
- `faro-mount-failure = emergency|continue`, default `emergency` for
  critical mount units and `continue` otherwise. There is no `ignore`:
  every failed mount remains marked failed.
- On `mount(2)` failure: record errno, retry once with `LazyUnmount` cleanup of
  a stale mount point, then apply the policy.
- On `umount` `EBUSY`: optional `fuser -k` equivalent is **not** built in;
  `ForceUnmount=yes` retries with `MNT_FORCE`/`MNT_DETACH` where supported.
- Recovery mode mounts `/` read-only if writable remount failed, starts the
  recovery shell, and exposes `faro-ctl` for manual mount/umount.
- No implicit all-filesystem `fsck`: only the root check belongs to bootstrap;
  checking other filesystems is an external unit if wanted, not a hidden
  mount-manager side effect.

### Interface between layers

Bootstrap returns a small immutable record:

```c
struct faro_bootstrap_result {
    int root_is_read_only;
    int have_devtmpfs;
    const char *root_mount_source;
};
```

The mount manager consumes it; it does not re-probe `/proc/mounts` assumptions
that bootstrap already established. Bootstrap never calls the mount manager.

## Migration order

1. Extract mount/umount helpers and path escaping into `src/mount/`.
2. Add `UnitKind::Mount` parsing and state transitions; no fstab yet.
3. Add the fstab generator and `local-fs.target` semantics.
4. Move the remaining S5/S8 logic (root remount, mount ordering) into the
   mount manager; bootstrap keeps only B0–B6.
5. Only then consider `RequiresMountsFor=` and mount failure policy refinements.

Each step must keep the current early-boot tests green; the split is not a
rewrite of the stage runner in one go.

## Non-goals

- udev, hotplug device discovery, network mounts with implicit network
  dependencies, autofs, swap units, btrfs subvolume policy.
- Mount namespaces per service (the cgroup sandbox decision already rejected
  per-service isolation beyond cgroup placement).
- Binary mount state databases.
