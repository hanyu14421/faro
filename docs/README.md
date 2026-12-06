# Documentation

This directory is the documentation set for faro. English is the canonical
language for specifications and design notes; `README.zh-CN.md` is the Chinese
entry point. The two READMEs must stay aligned on status, build steps,
quick-start behaviour and the documentation map.

## Reading order

| document | role | source of truth for |
|---|---|---|
| [`../README.md`](../README.md) | entry point | project status, build, quick start, design rules |
| [`../README.zh-CN.md`](../README.zh-CN.md) | Chinese entry point | status, build, quick start, documentation map |
| [`SPEC.md`](SPEC.md) | contract | states, unit syntax, keys, boot and failure semantics |
| [`ARCH.md`](ARCH.md) | architecture | layer boundaries, event loop, manager ownership, source layout |
| [`IPC.md`](IPC.md) | control protocol | socket framing, commands, replies, `subscribe` events |
| [`COMPAT.md`](COMPAT.md) | compatibility | what works, what is deliberately absent, dinit/systemd name mapping |
| [`EARLY-BOOT.md`](EARLY-BOOT.md) | implementation reference | stages S0–S9, precheck/verify rules, recovery |
| [`BOOT-LAYERS.md`](BOOT-LAYERS.md) | design boundary | bootstrap vs mount manager responsibilities |
| [`DINIT-BOOT-REFERENCE.md`](DINIT-BOOT-REFERENCE.md) | upstream reference | Artix dinit boot/shutdown graph and the faro mapping |
| [`PROVENANCE.md`](PROVENANCE.md) | provenance | upstream projects read for behaviour, no code copied |
| [`STYLE.md`](STYLE.md) | engineering rules | C/C++ policy, formatting, size, warnings, build matrix |
| [`../tests/README.md`](../tests/README.md) | test suite | test layout, language boundaries, current coverage and follow-up layers |

When documents disagree, use this precedence:

1. `SPEC.md` for externally visible behaviour;
2. `ARCH.md` and `IPC.md` for internal structure and protocol;
3. `EARLY-BOOT.md` and `BOOT-LAYERS.md` for boot sequencing;
4. `README.md` / `README.zh-CN.md` for orientation only.

`SPEC.md` is the contract: if code and `SPEC.md` disagree, the code is wrong
unless the spec is being changed in the same commit.

## Maintenance rules

- A behaviour change updates `SPEC.md` and the affected reference document in
  the same commit. Update both READMEs only when the change affects status,
  build, quick start or the documentation map.
- Use dinit key names (`type`, `command`, `depends-on`, `faro-*`) in current
  documentation. systemd spellings belong only in `COMPAT.md`'s migration
  table.
- Mark implemented behaviour as implemented. Do not leave a feature in a
  "planned" table after it ships.
- Keep examples runnable and use the faro syntax, not INI sections.
- Prefer links to a single canonical section over repeating long explanations.
- The in-tree test suite lives in `tests/` and is enabled with
  `-Dtests=true`. Keep tests aligned with the language and semantic policies in
  `STYLE.md`; CI workflows are maintained separately from the test sources.
