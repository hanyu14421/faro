# dinit as bare-metal PID 1: what the Artix packages teach

Reference packages studied (behaviour only, no code copied; dinit is
Apache-2.0, faro stays MIT):

- `dinit-0.22.1` — `dinit-init` wrapper, `shutdown` front-end, halt/poweroff/
  reboot/soft-reboot aliases.
- `dinit-base` — the manager, `dinitctl`, man pages.
- `dinit-rc-0.6.6` — the early boot service graph and shell helpers.
- `artix-cgroups` — cgroup mount and wrapper used by `dinit-init`.

## Startup shape

`dinit-init` is only a shell wrapper: it sources `/etc/artix/cgroups.conf`,
optionally adds `-b /sys/fs/cgroup/<child>`, then execs `dinit "$@"`.
The real graph lives in service files.

```
boot (internal)
└─ depends-on system
   ├─ depends-on login.target
   │  └─ local.target (rclocal) -> pre-local.target
   │     ├─ early-fs-local.target
   │     │  ├─ early-fs-pre.target -> early-devices.target -> udevd-early
   │     │  ├─ waits-for early-root-rw.target -> fsck-root
   │     │  ├─ waits-for early-fs-fstab.target -> mount -a -t nonetwork -O no_netdev
   │     │  └─ waits-for tmpmount
   │     ├─ early-console.target -> vconsole, depends early-devices/fs-local/keyboard
   │     ├─ net-lo, hostname
   │     └─ waits-for swap, random-seed, sysctl, binfmt, hwclock, locale
   └─ depends-on network.target
   └─ waits-for.d /usr/lib/dinit.d/boot.d
```

Notable properties:

- `early-prepare.target` = `root-ro` + `pseudofs` + `cgroups`.
- `pseudofs` mounts sysfs/debugfs/configfs/pstore/securityfs/efivars/proc/
  devtmpfs, seeds `/dev/console`, `/dev/null`, `/dev/kmsg`, `/dev/pts`,
  `/dev/shm`, `/run`.
- `root-ro` remounts `/` read-only and `rshared`; `fsck-root` checks root only
  when fstab passno is not 0 and the root device is a block device and
  `fsck.<type>` exists; `early-root-rw.target` remounts `/` read-write.
- `fsck` (all) runs `fsck -A -R -C -t noopts=_netdev`, honours `fastboot`,
  `forcefsck`, `fsckfix`, `fsck.repair=*` from `/proc/cmdline`; only exit bit
  4 (unrecoverable) fails the service. Options include
  `starts-on-console start-interruptible skippable`.
- `early-fs-fstab.target` is a scripted service whose command is literally
  `mount -a -t nonfs,nonfs4,... -O no_netdev`; `tmpmount` mounts `/tmp`; `swap`
  runs `swapon -a` and depends on `early-fs-local.target`.
- `local.target` runs `/etc/rc.local` via `rclocal startup`, with shutdown via
  `rclocal shutdown`; `login.target` waits for cleanup and gets consoles.
- `single` chains to `boot`; `recovery` is `sulogin` on the console.

Dependency types worth copying as semantics:

- `depends-on` = hard need: dependent will not start until it starts; if it
  later stops, dependent stops.
- `depends-ms` = milestone: must start successfully before dependent starts;
  once started it may stop without affecting the dependent.
- `waits-for` = soft start barrier: wait for success *or* failure, then start
  regardless; later stop has no effect.
- `waits-for.d` / `depends-on.d` = directory of symlinks, used for boot.d.

`options = starts-rwfs` tells dinit it may now create the control socket and
write wtmp if it could not earlier. This is the fix for "PID 1 starts before
/ is writable".

## Shutdown shape

`shutdown`, `halt`, `poweroff`, `reboot` are the same binary; default action
is poweroff, `reboot` selects restart, `-k` kexec, `-s` soft reboot.
`--use-passed-cfd` reuses a control connection from the manager.

Flow: request via dinitctl -> manager stops all services (rollback) -> manager
invokes the shutdown front-end (`--system` after services are gone). The front
end first tries `/etc/dinit/shutdown-hook`, then `/lib/dinit/shutdown-hook`,
passing `poweroff|halt|reboot|soft`. If the hook returns 0 it is assumed to
have unmounted/remounted everything; otherwise shutdown performs the default
unmount itself, then terminates processes and executes the reboot syscall.
The Artix hook does: swapoff, `umount -r -a -t nosysfs,noproc,nodevtmpfs,notmpfs`,
remount `/` ro, `sync`, stop crypt/LVM.

`dinit` as PID 1 also:

- handles shutdown/restart signals itself and invokes the shutdown utility
  after all services stop;
- `--auto-recovery` starts `recovery` if all services stop without a shutdown
  command (apparent boot failure);
- `-o/--container` disables system management: the daemon just exits instead
  of calling the shutdown utility;
- can `reexec` and `soft-reboot` via control commands.

## Chimera dinit suite

Chimera treats dinit as a first-class boot system. Its service suite
(`chimera-linux/dinit-chimera`) uses dinit's packaging conventions directly:

- Service files are extensionless (`services/boot`, `services/system`,
  `services/early-fs-fsck`); `type = internal` marks a target.
- `boot` is the primary root service. It `depends-on: system` and
  `waits-for.d: /etc/dinit.d/boot.d`.
- `system` depends on `login.target` and `network.target`, and pulls
  `/usr/lib/dinit.d/boot.d`.
- Package overlays use `boot.d` symlink directories rather than generated
  `.service` names.
- `options = starts-rwfs`, `runs-on-console`, `shares-console` describe
  console/root-fs ownership; `ready-notification = pipefd:4` lets a process
  report readiness over a dedicated pipe.

faro now accepts extensionless service files and expands `waits-for.d` /
`depends-on.d`, so it can load and lint the full Chimera suite. Remaining
differences are console ownership, `starts-rwfs` side effects and pipe-based
readiness; those are recorded here rather than silently emulated.

## Mapping to faro

Aligned now:

- C-coded S0–S8 bootstrap covers `pseudofs` + `root-ro` + root fsck. It is
  safer before userland exists and avoids shelling out to a helper.
- Root fsck runs before the read-write remount. `fastboot`/`fsck.mode=skip`,
  `forcefsck`/`fsck.mode=force`, `fsckfix`/`fsck.repair=yes` and
  `fsck.repair=no` are honoured. Only status 0/1 succeeds; every other
  nonzero status, a signal and an exec failure fail the boot stage.
- Mounts are per-unit graph nodes, not a batch `mount -a`: fstab import,
  `noauto`, `_netdev` waits, nested parent dependencies, per-unit failure
  policy and reverse-order unmount.
- `local-fs.target` and `faro-boot.target` are generated in memory. An
  emergency mount failure fails both and enters recovery; `continue` records
  the unit without failing the boot transaction.
- `depends-ms` (milestone) exists, as do `depends-on`, `waits-for`, `after`
  and `before`; `faro-before-local-fs` provides the early-device barrier that
  dinit's `early-devices` phase provides.
- Shutdown stops services in reverse dependency order, then stops swap units,
  then unmounts. A busy mount gets `MNT_DETACH`; a still-failing mount is
  counted and reported as unclean. The optional
  `/etc/faro/shutdown-hook` runs before the final syscall, but it is not
  responsible for unmounting: the manager already did that.
- The control socket is created after bootstrap, matching the intent of
  `starts-rwfs`.
- `run-in-cgroup` matches the `dinit-init` cgroup wrapper idea: join an
  existing v2 leaf, never create one.
- PID 1 shutdown follows the same shape: stop units, optional hook, sync,
  reboot/poweroff, never return to the kernel.

Not implemented, and not required for the current contract:

1. A separate phase-enum or internal stage units (`early-fs-fstab`,
   `early-fs-local`, `pre-local`, `local`, `login`). Bootstrap is a fixed C
   sequence; mounts are units, not stages. `boot.d` still activates all boot
   units after `faro-boot.target`.
2. All-filesystem fsck before mounting everything. Root fsck is the only
   built-in check; other filesystems need explicit units.
3. A `/tmp` tmpfs step distinct from fstab/mount units.
4. `vconsole`/console setup after early devices, `sulogin` recovery service,
   and single-user chain-to-boot. Recovery is the built-in
   `/etc/faro/emergency-shell` path.
5. `reexec` and soft-reboot via control commands.
6. A hook that performs the Artix sequence itself: swapoff, recursive
   unmount, root read-only, sync, crypt/LVM teardown. In faro those are
   manager responsibilities; the hook is a last local customization point.

`after` / `before` are enforced during activation: a unit waits for an ordered
dependency that is still activating, without pulling in an inactive one.
Targets, mounts and swaps are implemented and use the same graph.
