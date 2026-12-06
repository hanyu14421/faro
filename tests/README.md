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
- `tests/cpp/`: C++17 tests for the unit model, parsers and manager-side
  helpers. They use the production implementation through `faro_core`.

The initial batch covers:

| target | current coverage |
|---|---|
| `service-state` | four-state transitions, desired target changes, scripted completion, failure classification, pinning, null inputs and name truncation |
| `unit-parser` | flat syntax, command append (`+=`), dependency suffix normalization, restart/notify fields, mount failure-policy precedence and parser diagnostics |
| `json` | string escaping/round-trip, scalar values, whitespace and malformed objects |
| `timer-calendar` | supported aliases/expressions, invalid ranges and strictly-future next occurrence |

This is the first layer, not the complete verification suite. Follow-up work
should add deterministic tests for the event loop and spawn boundary, then
black-box tests for the manager/control protocol, dependency scheduling,
reload, notify/socket activation, mount/fstab/swap failure handling and
recovery. Privileged early-boot and mount behaviour belongs in isolated QEMU
scenarios rather than ordinary unprivileged unit tests.

Tests should lock down documented semantics and safety invariants. Do not turn
temporary implementation details into permanent compatibility promises.
