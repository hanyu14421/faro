# Style

## Languages

- C18 for the kernel side: syscalls, buffers, fixed-size structures, callbacks.
- C++17 for the model side: strings, containers, parsing, the manager.
- Anything crossing the boundary is C ABI in `include/faro/*.h` with
  `extern "C"` guards. No exceptions cross it; C functions return negative errno.

## Formatting

- 4 spaces, no tabs. Braces on their own line for functions, same line for
  control blocks.
- C: `snake_case` functions prefixed with the module (`faro_loop_init`), structs
  `faro_*`, macros `FARO_*`.
- C++: `PascalCase` types, `snake_case` methods and members with a trailing
  underscore for private state.
- One declaration per line. No `auto` when the type is not obvious from the
  right-hand side.

## Size

- 700 lines per file is the target. Split by responsibility before crossing it.
  A cohesive subsystem may exceed the target when splitting would scatter one
  invariant across files; record why in the file and do not let it absorb
  unrelated responsibilities. Reviews treat further growth as a split signal.
- Functions should fit on a screen where practical; long argument lists are a
  smell, use a struct.

## Errors

- Never `abort()` on user input. Never `exit()` outside `main`.
- Every allocation failure is either handled or impossible by construction
  (fixed arrays in the kernel side).
- Every diagnostic carries a stable code; see `docs/SPEC.md` §5.

## Warnings

The build is `-Werror` with `warning_level=3` plus extra flags. If a warning
appears, fix the code; do not add a suppression without a comment explaining
why the warning is wrong. Every configuration in the build matrix below must be
warning-free, not just the default one.

## Commits

Present tense, imperative mood, scoped by area: `event: add defer queue`,
`unit: reject sandbox directives`. One logical change per commit.

## C standard policy (partial C23, standard-only)

No GNU extensions. The C sources are written for C18 and *optionally* built as
`-std=c23` (`-std=c2x` on GCC 11, which lacks the new spelling). Selecting C23
only enables standard features that improve type safety, readability or
concision; everything must still compile as C18.

```c
[[nodiscard]] int faro_loop_add_timer(...);   /* via FARO_NODISCARD */
[[maybe_unused]] void *user;                  /* via FARO_MAYBE_UNUSED */
[[fallthrough]];                              /* via FARO_FALLTHROUGH */
```

`include/faro/attrs.h` no longer maps to `__attribute__((...))`. It includes
`faro_config.h` when the build provides one (via `__has_include`) and expands
the attributes to nothing otherwise, so a C18 fallback is warning-free on any
compiler. Attribute availability is feature-tested with `cc.compiles()` because
GCC 11 advertises C2x yet *ignores* `[[noreturn]]` (`-Werror=attributes`
fails); `__STDC_VERSION__` alone cannot be trusted.

`_Noreturn` (C11) stays for C functions; `[[noreturn]]` is not used in C.

Deliberately **not** used, even under `-std=c23`, because they either split the
two dialects or are unverified on the oldest supported compiler:

- `nullptr`, `constexpr`, `auto` type inference, `typeof`/`typeof_unqual`
- `bool`/`true`/`false` as keywords (`<stdbool.h>` remains the portable form)
- `enum E : int` fixed underlying types
- `#embed`, `#elifdef`, digit separators `1'000`

Rule of thumb: a C23 feature may be adopted only after `cc.compiles()` proves
both GCC and Clang accept it in both modes, and only when it removes a real bug
class rather than decorating code.

### Build matrix (must stay green)

| compiler | mode | `faro_config.h` | notes |
|---|---|---|---|
| GCC 11.4 | `-std=c2x` | attrs on | default build |
| GCC 11.4 | `-Dc23=false` (C18) | attrs off | fallback, musl-style toolchains |
| Clang 18.1.8 | `-std=c23` | attrs on | |
| Clang 18.1.8 | `-Dc23=false` (C18) | attrs off | |

Both compilers are exercised locally before a change is pushed; the tree must
build with zero warnings in all four cells. Clang is not required to build faro,
but a change that only builds under GCC is not accepted.

Headers remain usable outside Meson: `attrs.h` compiles as C18 with attributes
off when no generated `faro_config.h` is on the include path. This fallback is
also exercised by standalone C test targets.

## Test policy

- Tests live in `tests/` and are built only when configured with
  `-Dtests=true`; they are not installed.
- Tests use the same language baseline as the production module they exercise:
  C tests compile as C18 (with the same optional, feature-tested C23 mode), and
  C++ tests compile as C++17. Tests must not require a newer language mode
  than the production code.
- C tests for the kernel layer must remain C translation units. Do not let
  C++ test helpers or frameworks introduce a C++ runtime dependency into C
  production objects.
- The initial suite uses small in-tree assertions and no third-party test
  framework. Test infrastructure may grow when it provides clear value.
- Tests assert documented semantics and safety invariants. Internal details
  that are still evolving must not be frozen as permanent public behaviour.
- A bug fix should add a regression test for the triggering case whenever the
  behaviour can be exercised deterministically.

## C++ policy (C++17 base)

- C++17 is the minimum and shipping standard for the model side, all binaries,
  and all C++ tests. No shipped target or in-tree test uses C++23.
- C++23 may be explored only in a separate external experiment; it must never
  become a requirement for building or running the repository test suite.

- The C core (`src/event`, `src/core`, `src/log`, `src/boot`) must not acquire
  a C++ runtime dependency. This is checked, not assumed:

```sh
for o in build/libfaro_core.a.p/src_{event,core,log,boot}_*.c.o; do
  nm -u "$o" | grep -E '(_Z|__cxa)' && echo "C++ runtime leaked into $o"
done
```

The C++ layer (`src/unit`, `src/manager`, CLIs) may use the standard library
freely; only the C objects are held to the no-runtime rule.
