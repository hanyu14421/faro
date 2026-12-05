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
{"req":"7","ok":"true"}
```

Failure:

```json
{"req":"7","ok":"false","code":"FARO.E.IPC.NOT_FOUND","message":"unit not found: web"}
```

Error codes: `FARO.E.IPC.BAD_REQUEST`, `FARO.E.IPC.NOT_FOUND`,
`FARO.E.IPC.PERMISSION`, `FARO.E.IPC.UNSUPPORTED`, `FARO.E.IPC.UNKNOWN_COMMAND`,
`FARO.E.IPC.OPERATION` (the command was understood but failed).

## Events (planned)

Async notifications will carry a monotonically increasing `seq` and a
`generation` per unit so a client can drop stale state:

```json
{"seq":"42","event":"state","name":"web","generation":"7","state":"STARTED"}
```

M0 does not emit events; clients poll `status`.

## Commands

| command | kind | notes |
|---|---|---|
| `hello`, `ping` | read | handshake |
| `version`, `help` | read | |
| `status` | read | returns unit fields |
| `subscribe` | stream mode: ack + snapshot + unit/unit-removed events |
| `list` | read | returns `units` as space-separated names (M0) |
| `is-started`, `is-failed` | read | returns `value` as `"true"` / `"false"` |
| `catlog` | read | returns `log` path |
| `environment` | read | probe snapshot: `pid1`, `pid1_evidence`, `container`, `container_evidence`, `cgroup`, `cgroup_evidence` |
| `reload` | mutate | re-read the units directory, keep running state |
| `start`, `stop`, `restart` | mutate | |
| `release`, `wake`, `pin`, `unpin` | mutate | |
| `signal` | mutate | `signal` is a number or a name (`TERM`, `SIGKILL`, …) |
| `setenv`, `unsetenv` | mutate | manager environment for future starts |
| `shutdown` | mutate | stops everything, manager exits when idle; optional `action` is `poweroff` (default), `halt` or `reboot` |
| `add-dep`, `rm-dep` | mutate | in-memory graph edit; `kind` is `requires`/`wants`/`after`, `dep` is a unit name |
| `enable`, `disable` | mutate | `boot.d` links; `enable` also starts the unit |
| `mask`, `unmask`, `unload` | mutate | `mask.d` link to `/dev/null`; `unload` drops a stopped unit |
| `is-enabled` | read | `value`: `yes`, `no` or `masked` |

Read-only commands are allowed for any peer. Mutating commands require
`SO_PEERCRED` uid 0, or the manager's own uid when it is not root.

## Client

`faro-ctl [--socket PATH] COMMAND [UNIT] [KEY VALUE]`

`status` prints a block, `list` one name per line, `is-started`/`is-failed`
print `yes`/`no` and exit 0/1, everything else prints the raw object.
