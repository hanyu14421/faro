# Test suite

The in-tree suite is enabled with:

```sh
meson setup build-tests -Dtests=true
ninja -C build-tests
meson test -C build-tests --print-errorlogs
```

Tests are split by the production language boundary:

- `tests/c/`: C18 tests for the C kernel modules. These targets compile as C;
  they must not pull C++ runtime code into the C core.
- `tests/cpp/`: C++17 tests for the unit model, manager and parser code.

Current coverage:

| target | current coverage |
|---|---|
| `service-state` | four-state transitions, desired target changes, scripted completion, failure classification, pinning, null inputs and name truncation |
| `unit-parser` | flat syntax, command append (`+=`), dependency suffix normalization, restart/notify fields, signed Nice/oom limits, invalid-duration diagnostics, mount failure-policy precedence and parser diagnostics |
| `json` | string escaping/round-trip, scalar values, whitespace and malformed objects |
| `timer-calendar` | supported aliases/expressions, invalid ranges, strictly-future next occurrence, minutely onset and explicit years beyond the old eight-year scan |
| `event-loop` | fd readiness dispatch, callback-time FD deletion and slot reuse, timer callback rearming, one-shot timer ordering/cancellation/capacity, deferred-work FIFO/budget/capacity and nonblocking child reaping |
| `spawn-lifecycle` | spawn argument validation, exec/setup failures, exit status, signal-mask reset, SIGCHLD/signalfd reaping and exactly-once collection |
| `manager-child-tracking` | live child tracking across unit-table reordering and same-name/different-kind reloads, explicit restart generation advancement, stop-timeout escalation and pending automatic restart deadline preservation across repeated reloads, and explicit-start cancellation of superseded retries, and stop/start/mount timeout enforcement when the timer table is exhausted, including ExecStartPost and automatic restart scheduling, mount-helper success tag ownership, repeated stop preserving the original deadline, timer natural-end dependency release, OnUnitActiveSec firing once per activation, bare IPv6 listener rejection, and control-connection cleanup after a fatal reply send error |

This remains an early verification layer, not the complete suite. Next add
black-box tests for the manager/control protocol, dependency scheduling,
restart policy, notify/socket activation, mount/fstab/swap failure handling
and recovery. Privileged early-boot and mount behaviour belongs in isolated
QEMU scenarios rather than ordinary unprivileged tests.

Tests should lock down documented semantics and safety invariants. Do not turn
temporary implementation details into permanent compatibility promises.
