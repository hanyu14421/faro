# Control protocol

Transport: `AF_UNIX`, `SOCK_STREAM`, path `/run/faro/control.sock` (mode 0660).
Framing: one JSON object per line (`\n` terminated). Flat objects only — this is
a command channel, not a general RPC.

## Handshake

Client sends:

```json
{"req":"1","cmd":"hello"}
```

Server replies:

```json
{"req":"1","ok":"true","proto":"1","capabilities":"ping,hello,version,...,shutdown"}
```

`proto` is a string, bumped on incompatible change. Capabilities are a comma
list; clients must not assume a command exists because it is documented here.

## Requests

Every request has `req` (client-chosen id, echoed back) and `cmd`. Unit
commands add `name` (unit name without `.service`).

```json
{"req":"7","cmd":"start","name":"web"}
```

## Replies

Success:

```json
{"req":"7","ok":"true","dinit_reply":50}
```

Failure:

```json
{"req":"7","ok":"false","code":"FARO.E.IPC.NOT_FOUND","dinit_reply":60,"message":"unit not found: web"}
```

`dinit_reply` carries the corresponding dinit control-protocol reply number:
`50` ACK, `51` NAK, `52` BADREQ, `54` SERVICELOADERR, `58` CPVERSION,
`60` NOSERVICE, `62` SVCINFO,
`63` LISTDONE, `65` DEPENDENTS, `67` PINNEDSTOPPED, `68` PINNEDSTARTED,
`69` SHUTTINGDOWN, `70` SERVICESTATUS, `73` SERVICE_LOG, `74` SIGNAL_NOPID,
`75` SIGNAL_BADSIG and `76` SIGNAL_KILLERR.  Operation failures carry an
internal classification, so reply numbers do not depend on message wording.
The JSON `code` remains the stable
Faro error identifier; the numeric field exists so callers can distinguish the
same failures dinit distinguishes.  This is a JSON mapping, not a byte-level
implementation of dinit's binary socket protocol.

Error codes: `FARO.E.IPC.BAD_REQUEST`, `FARO.E.IPC.NOT_FOUND`,
`FARO.E.IPC.PERMISSION`, `FARO.E.IPC.UNSUPPORTED`, `FARO.E.IPC.UNKNOWN_COMMAND`,
`FARO.E.IPC.OPERATION` (the command was understood but failed).

## Events

`subscribe` turns one connection into a stream. The first reply acknowledges
the subscription, then a snapshot of every unit is sent with `seq:0`, followed
by changes:

```json
{"event":"unit","unit":"web.service","state":"STOPPED","seq":0}
{"event":"unit","unit":"web.service","state":"STARTING","seq":7}
{"event":"unit-removed","unit":"old.service","seq":9}
```

`seq` is manager-wide and monotonic; gaps only mean nothing changed for that
slot. A client that sees `seq` move backwards must resubscribe. Delivery is
best-effort with a 64 KiB per-connection buffer; a client that stops reading is
dropped rather than allowed to stall the manager. Events are produced by
diffing the unit table on every manager tick, so child exits, timers, sockets
and control commands all appear without scattered emit calls.

## Commands

| command | kind | notes |
|---|---|---|
| `hello`, `ping` | read | handshake |
| `version`, `help` | read | |
| `status` | read | returns unit fields, including directional `pin` (`none`/`stopped`/`started`) |
| `subscribe` | stream mode: ack + snapshot + unit/unit-removed events |
| `list` | read | returns `units`; optional `templates:true` also returns on-disk template bases as `base@` |
| `is-started`, `is-failed` | read | returns `value` as `"true"` / `"false"` |
| `catlog` | read | returns `log` path; optional `lines` (1..1000) adds a `text` tail |
| `environment` | read | probe snapshot: `pid1`, `pid1_evidence`, `container`, `container_evidence`, `cgroup`, `cgroup_evidence` |
| `reload` | mutate | no `name`: re-read the units directory, keep running state; with `name`: re-read that unit's definition only (dinit `RELOADSERVICE`), no `ExecReload` |
| `exec-reload` | mutate | run the unit's `ExecReload` hook without changing state |
| `query-load-mech` | read | returns `mechanism` (`file`), `path`, `service`, and `template` (dinit `QUERY_LOAD_MECH`, reply 64) |
| `start`, `stop`, `restart` | mutate | |
| `release`, `wake`, `pin`, `unpin` | mutate | |
| `signal` | mutate | `signal` is a number or a name (`TERM`, `SIGKILL`, …) |
| `setenv`, `unsetenv` | mutate | manager environment for future starts |
| `getallenv` | read | returns `environment` as `NAME=value` strings (dinit `ALLENV`, reply 78) |
| `listenenv` | read | subscribes the connection to environment changes; dinit-style `ACK` (50) with the current `environment` as a Faro extension; later `setenv`/`unsetenv` calls emit `{"event":"env","type":102,"op":…}` (dinit `LISTENENV`/`ENVEVENT`) |
| `settrigger`, `unsettrigger` | mutate | dinit spellings; `settrigger` accepts `value` `on`/`off`; `trigger`/`untrigger` remain aliases |
| `shutdown` | mutate | stops everything, manager exits when idle; optional `action` is `poweroff` (default), `halt` or `reboot` |
| `add-dep`, `rm-dep` | mutate | in-memory graph edit; `kind` is `requires`/`wants`/`milestone`/`after` (or the dinitctl aliases `need`/`regular`, `waits-for`, `depends-ms`), `dep` is a unit name |
| `enable`, `disable` | mutate | `boot.d` links; `enable` also starts the unit |
| `mask`, `unmask`, `unload` | mutate | `mask.d` link to `/dev/null`; instances are masked through their backing template without needing to be loaded; `unload` drops a stopped unit |
| `is-enabled` | read | `value`: `yes`, `no` or `masked` |

Read-only commands are allowed for any peer. Mutating commands require
`SO_PEERCRED` uid 0, or the manager's own uid when it is not root.

## Client

`faro-ctl [--socket PATH] COMMAND [UNIT] [KEY VALUE]`

`status` prints a block, `list` one name per line, `is-started`/`is-failed`
print `yes`/`no` and exit 0/1, everything else prints the raw object.
