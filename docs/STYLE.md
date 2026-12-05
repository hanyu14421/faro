# Style

## Languages

- C18 for the kernel side: syscalls, buffers, fixed-size structures, callbacks.
- C++20 for the model side: strings, containers, parsing, the manager.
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

- 700 lines per file is a hard ceiling; if a file approaches it, split by
  responsibility, not by convenience.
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
why the warning is wrong.

## Commits

Present tense, imperative mood, scoped by area: `event: add defer queue`,
`unit: reject sandbox directives`. One logical change per commit.

## C standard policy (C23 where harmless)

The C side is written for C18 and *built* as `-std=c2x` whenever the compiler
accepts the flag (`meson.build` probes `has_argument('-std=c2x')`). That keeps
musl-gcc / older GCC working while letting modern compilers check against C23
and enabling the standard attribute spellings:

```c
[[nodiscard]] int faro_loop_add_timer(...);   /* via FARO_NODISCARD */
[[maybe_unused]] void *user;                  /* via FARO_MAYBE_UNUSED */
[[fallthrough]];                              /* via FARO_FALLTHROUGH */
```

`include/faro/attrs.h` maps these to `__attribute__((...))` when
`__STDC_VERSION__ < 202000L`, so the same sources compile warning-free either
way. The annotation has already paid for itself: `faro_loop_add_timer` is
`[[nodiscard]]`, which caught two ignored returns in `main` that would have
silently stopped the manager tick when the timer table filled up.

Deliberately **not** used, because GCC 11's C front end does not implement them
and musl builds would break:

- `nullptr`, `constexpr`, `auto` type inference, `typeof`/`typeof_unqual`
- `bool`/`true`/`false` as keywords (`<stdbool.h>` is still the portable way)
- `enum E : int` fixed underlying types
- `[[noreturn]]` in C (GCC 11 "ignores" it and `-Werror=attributes` fails);
  `_Noreturn` remains, despite C23 marking it deprecated
- `#embed`, `#elifdef`, digit separators `1'000`

Rule of thumb: a C23 feature may be adopted only after `cc.compiles()` proves
the toolchain accepts it, and only when it removes a real bug class
(`[[nodiscard]]`) rather than decorating code.
