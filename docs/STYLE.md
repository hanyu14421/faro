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
