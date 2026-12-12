# libmizu

C library for lock-free shared-memory IPC: SPSC channels and work-stealing
task pools behind a language-agnostic, FFI-safe C ABI, plus a built-in bytes
binding. Lifecycle: experimental (pre-1.0; the API can still change).
License: MIT (`LICENSE.note` holds the third-party attribution for
doxygen-awesome-css).

Sibling repos, normally checked out alongside this one: `../mizu` (the R
binding) and `../pymizu` (the Python binding). Both compile a vendored copy
of these sources, so a change here reaches them only when their vendor
scripts are re-run. Their `AGENTS.md` files do not load from here: read the
sibling's `AGENTS.md` before working in it.

## How these notes are organised

This file holds what applies to every task: requirements, layout, commands
and conventions. The detail is elsewhere: read the matching file before
changing the code it covers, and update it in the same change.

| Before changing | Read |
|---|---|
| A protocol mechanism: wire format, parker, notify endpoints, payload tiers, interchange codec, binding seam, retain table, zero-copy, crash atomicity, pool mechanics, ABI | the matching `DESIGN.md` section |
| Anything in `src/` | `dev/design/source-map.md` |
| `tools/`, `bench/`, the amalgamation, the ABI manifest, export and release checks, the doxygen build, CI | `dev/design/tooling.md` |

When adding to these notes: a rule that applies to every task goes here, an
invariant goes in `DESIGN.md`, what a file owns goes in
`dev/design/source-map.md`, and history (commit ids, dates, what changed)
goes in none of them. `python3 tools/check_agents_md.py` (part of
`make test-tools`) checks that every path and identifier the notes name
still exists and that this file stays within its size budget; run it after
editing them.

## Requirements

- C11 compiler, 64-bit platform (wire formats need lock-free 64-bit atomics).
- Linux: kernel >= 5.3 (`pidfd_open`, no fallback).
- Windows: build with clang-cl only (MSVC C11 atomics unsupported).

## Layout

- `include/mizu.h` — the public API contract. Documents ownership, threading,
  and `mizu_status` returns per verb. Wire struct sizes, field offsets,
  enumerators and state-word geometry have compile-time pins.
- `include/mizu_ext.h` — the binding-author tier: version-pinned per minor
  release, and free to change on any minor bump without deprecation. Its
  accessors over the wire structs are dual-form: C consumers get
  `static inline`s, FFI consumers bind the exported symbols from `src/ext.c`
  (`MIZU_EXT_NO_INLINES` keeps the inlines out of that TU). An addition here
  (a layout-offset, geometry, aux, task-peek or morsel-word macro, or a new
  exported ext symbol) is a source-contract change for the next minor
  release, never a wire-format, stable-ABI or soname change.
- `CHANGELOG.md` — Keep a Changelog; versions carry the ABI contract.
- `CONTRIBUTING.md` — contributor notes: bug reports, the per-PR checks,
  conventions, and the repo layout.
- `CITATION.cff` — citation metadata; same author block as the bindings'.
- `DESIGN.md` — design authority: invariants the implementation maintains
  (wire format, parker protocol, notify endpoints, payload tiers, the 'I'
  interchange codec — the byte authority for every cross-language format —
  binding seam, retain table, zero-copy, crash atomicity, pool mechanics,
  ABI discipline). Code comments reference it.
- `src/` — implementation. Every TU is platform-guarded internally, so all
  sources compile on every platform (a foreign platform's file is empty).
  What each TU owns: `dev/design/source-map.md`.
- `src/internal.h` — internals, including the pure-C `MIZU_ASSERT`; unit tests
  may include it, integration tests must not.
- `tests/unit/` — in-process, deterministic tier (one binary per `.c` file),
  linked against `build/test/libmizu_test.a`, whose dedicated objects carry
  `MIZU_DEBUG` and `MIZU_TEST_HOOKS`. `test_consume.c` mutates the live
  channel and pool headers to prove the core passes a stable snapshot to
  binding reads.
- `tests/ext_surface.c` — ext tier: includes only `mizu.h` + `mizu_ext.h`,
  references every ext symbol and runs functional checks. Default mode
  exercises the header inlines (also compiled against the amalgamation in
  CI); `EXT_PROBE_EXPORTS` mode (`make test-ext`) forces the exported
  symbols to link, proving both forms agree.
- `tests/integration/` — real fork/spawn children; compiles against the public
  `mizu.h` + `mizu_ext.h` surface, as the API's compile-time contract check.
- `tests/soak/` — minutes-long forked contention runs (on demand, not per-PR;
  `MIZU_SOAK_SECONDS` overrides the duration).
- `tests/fuzz/` — libFuzzer harnesses for the wire parsers a crashed peer
  can leave torn (preamble, pool header, REF/SHM_RAW identifier, the MIZL
  directory, the 'I' cursor, the Arrow open); built with clang, run as
  fixed-seed ASan+UBSan bursts.
- `tests/interop/` — the golden byte-conformance corpus for the 'I'
  codec: `cases.txt` (hand-written cases) → `corpus.txt` (generated
  golden bytes) via `tools/interop_corpus.py` (the spec-derived stdlib
  reference; deterministic — regenerate with `python3
  tools/interop_corpus.py`, CI runs `--check` and asserts a clean diff).
  `tests/unit/test_interop.c` drives the corpus through the cursor and
  re-emits it byte-for-byte.
- `bench/` — microbenchmarks. `make bench` is report-only (no timing
  asserts). `tools/bench.py` is the managed driver shared with mizu and
  pymizu: `ab` is the only regression check, and `record` writes the
  record files and the generated tables in `bench/notes.md`. Quote the `ab`
  table in the pull request, never rerun `ab` to turn an inconclusive or
  regressed result into a pass, and never hand-edit a record or a generated
  table (`dev/design/tooling.md`).
- `libmizu.pc.in` — pkg-config template; `make install` sed-substitutes it
  into `$(PREFIX)/lib/pkgconfig/libmizu.pc`.
- `.clang-tidy` / `.clang-format` / `.editorconfig` — diagnostics and style
  configs. The tree is not fully clang-format-conformant: format new code
  only, never the whole tree; CI does not gate on it.
- `tools/` — the amalgamation, ABI manifest, export and release checks, the
  Windows build and the doxygen theme: `dev/design/tooling.md`.
- `dev/` — only `dev/design/` (the notes this file routes to) is tracked;
  anything else there is local scratch.
- Vendoring anchors for mori (R): its `tools/vendor.sh` carves
  `include/mizu.h`, `include/mizu_ext.h`, `src/internal.h` and `src/api.c` on
  the section banner comments plus paired `/* mori-vendor: carve|strip
  begin|end <key> */` markers, and strips `src/shm.c`'s public heap API at
  its marker pair. All are load-bearing: never reword a banner, and keep the
  markers paired and attached to their code.

## Build and test

On Unix the Makefile is the only build system (Windows:
`tools/build-win.bat`):

```sh
make                  # libmizu.a + shared library
make test             # unit + ext + ABI manifest tiers (per-PR)
make test-unit        # unit tier only
make test-tools       # bench driver, interop corpus, ABI, RMW and release-check tools
make test-ext         # ext surface tier (EXT_PROBE_EXPORTS mode)
make test-abi         # debug/release manifest equivalence (C only)
make test-abi-policy  # baseline compatibility policy (Python)
make check-abi-release RELEASE=vX.Y.Z # release baseline/tag + empty-record gate
make test-integration # fork/spawn tier
make test-soak        # soak tier (on demand; SOAK_SECONDS / MIZU_SOAK_SECONDS)
make test-fuzz        # fuzz bursts (clang; FUZZ_CC/FUZZ_SAN/FUZZ_RUNS/FUZZ_SEED)
make test-amalgamation # debug+hook units, all consumer forms, stale-file guards
make check-release    # release wire/assert tests + internal symbol proof
make bench            # benchmark suite (report-only)
make coverage         # llvm-cov report over the unit tier (report-only)
make tidy             # clang-tidy over src/ (report-only; TIDY overrides the
                      # binary, e.g. TIDY=/opt/homebrew/opt/llvm/bin/clang-tidy)
make compile_commands.json  # clangd compilation database (gitignored;
                            # regenerates when the Makefile changes)
make install          # honors PREFIX (/usr/local) and DESTDIR
tools/amalgamate.sh   # writes mizu.c + mizu.h + mizu_ext.h + mizu_ext.c
make docs             # doxygen API reference into docs/html (gitignored)
```

After changing `src/`, run `make tidy`.

Compile flags: `-std=c11 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden`.
On Linux the Makefile adds `-D_GNU_SOURCE` to every core, test and fuzz
compile; the generated amalgamation defines it in its own source prologue
instead, so downstream consumers need no feature define.

On macOS the fuzz tier needs Homebrew LLVM:
`FUZZ_CC=/opt/homebrew/opt/llvm/bin/clang` (Xcode clang lacks the
libFuzzer runtime) and `FUZZ_SAN="-fsanitize=fuzzer,undefined"` (Homebrew
LLVM's ASan hangs at process startup on the development Mac; CI runs the
full trio). Sanitizer overrides via CFLAGS/LDFLAGS cover unit, integration,
soak and bench. Integration compiles only against the public headers by
design (the consumer contract check); CI runs it under ASan/UBSan, while
TSan stays on the unit tier because its runtime refuses the integration
tier's forked threaded children.

Defines: none for release static/vendored/amalgamated builds (`MIZU_API`
empty); `MIZU_SHARED` when building or using the shared library; also
`MIZU_BUILDING` when compiling the library itself on Windows. The Makefile
and `tools/build-win.bat` set these. Unit, integration, soak, fuzz and
amalgamated test builds add `MIZU_DEBUG` + `MIZU_TEST_HOOKS`, compiled into
separate test objects; release libraries and benchmarks never use those
defines. `MIZU_ASSERT` evaluates its condition only in debug builds; its
file/line failure helper and the test hooks compile out of release objects.

## Conventions

- Handles are opaque; public structs are passed by pointer except the 8-byte
  `mizu_task` returned by `mizu_task_make`. Extensible structs carry a size
  field. Every public op is an exported function except the three
  `static inline` `mizu_task_*` bit helpers, which FFI consumers reimplement.
- Terminal transport states are `mizu_status` values (`MIZU_FULL`,
  `MIZU_TIMEOUT`, `MIZU_CLOSED`, `MIZU_PEER_GONE`), not errors. `MIZU_ERR` is a
  real error with a portable `mizu_errcat` category plus message on the handle.
- Structs in `mizu.h` are the wire format: sizes and field offsets
  static-asserted, 64-byte alignment, one shared hot word per cache line.
  `mizu_task` packs into 8 bytes. `MIZU_ABI_VERSION` gates mixed builds; bump
  it on any wire-format change. Both the release library and the debug+hook
  test archive compile the same static wire pins. Add every cross-process
  layout and wire constant to `tests/abi_manifest.c`; never regenerate the
  checked-in baseline to waive an unreviewed same-ABI difference.
- Concurrent region creation from threads is a supported consumer pattern
  (`tests/unit/test_registry.c`).
- The core moves opaque frames and never sees a language object; bindings
  register callbacks (`stage`, `read`, `exec`, `check`, `park`, `sweep`,
  `drop`) at create/attach/join. Staging is transactional — a binding may
  abandon mid-stage (R longjmp) and leave the handle consistent.
- The cross-language wire contract (identity word, capability bits, the 'I'
  interchange stream) and the notify endpoints are normative in `DESIGN.md`;
  `dev/design/source-map.md` carries short summaries.
- `mizu_channel_abandon` / `mizu_pool_abandon` are the forked-child
  teardown for an inherited handle: each releases only the process-local
  half (the child's mappings, fds and heap) and writes no cross-process
  word, so the creator's handle and the wire state are untouched. Abandon in
  the owning process is a contract violation, and so is destroy on an
  inherited handle.
- Soname tracks `MIZU_VERSION_MAJOR`; release tags (`v*`) must match the
  `MIZU_VERSION_*` macros in `include/mizu.h` (enforced by release CI).
- For every new wire-format, ordering, lifetime, or memory-safety invariant,
  add a test, assertion, or other executable check.
- Comments: keep only succinct, non-obvious rationale or contracts that code
  cannot express; drop restatement, duplicates, history and plan ids, and test
  narration. For any invariant code can enforce, make the code authoritative
  with a static assertion, assertion, type, or test; do not restate the
  condition in a comment. Keep license/attribution headers intact.
- `CHANGELOG.md` entries are user-facing: the observable symptom or behavior
  and its trigger, never the internal mechanism (name the verb that hung,
  not the lock that raced). Before committing, re-read every new entry
  without the diff: if it explains how the fix works or requires
  implementation knowledge, rewrite it around the affected public operation,
  its trigger and the observable result. Public API/contract names are
  allowed; implementation-only vocabulary is not. Entries carry no
  performance numbers (write "Faster X on Y"; the evidence is the `ab` table
  in the pull request).
- Docs prose (README, the doxygen comments in the two installed headers):
  plain wording in running prose, but keep the "term — gloss" em-dashes in
  bullets, definition lists and tables. `DESIGN.md` is a normative spec:
  change wording mechanics only.
- README structure is shared with the bindings; contributor notes live in
  `CONTRIBUTING.md`, not the README.
- Commit messages: a short single-line summary, no body — describe the
  change, don't enumerate every file or edit.
- PR descriptions: brief, tidyverse-style plain English.
- Only push when the user explicitly requests it.
