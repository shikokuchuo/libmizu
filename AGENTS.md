# libmizu — project memory

C library for lock-free shared-memory IPC: SPSC channels and work-stealing
task pools behind a language-agnostic, FFI-safe C ABI. Pre-release (v0.2.0).
First-class bindings live in sibling repos: `mizu` (R)
and `pymizu` (Python); they vendor/compile these sources into their own
packages. The channel
and pool transports plus the built-in bytes binding are complete and
tested. License: MIT (`LICENSE.note` holds the third-party attribution for
doxygen-awesome-css).

## Requirements

- C11 compiler, 64-bit platform (wire formats need lock-free 64-bit atomics).
- Linux: kernel >= 5.3 (`pidfd_open`, no fallback).
- Windows: build with clang-cl only (MSVC C11 atomics unsupported).

## Layout

- `include/mizu.h` — the public API contract. Documents ownership, threading,
  and `mizu_status` returns per verb. Wire struct sizes, field offsets,
  enumerators and state-word geometry have compile-time pins.
- `include/mizu_ext.h` — dual-form accessors over the wire structs: C
  consumers get `static inline`s, FFI consumers bind the exported symbols
  from `src/ext.c` (`MIZU_EXT_NO_INLINES` keeps the inlines out of that TU).
  Its named layout offsets, geometry, aux, task-peek and morsel-word macros are
  additive binding-author source contract carried by the next minor release,
  not wire-format additions. The dual-form runner-generation pack pair adds two
  exported ext symbols under that next-minor contract, not a stable-ABI or
  soname change.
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
  Main pieces: region layer (`shm.c`, `shm_rw.c`, `preamble.c`,
  `err_tls.c` — the thread-local error slot for handle-free entry points
  and the per-thread shadow of every handle record (the handle error
  getters read the calling thread's own last record first);
  `shm.c` + `err_tls.c` + `mizu_attr.h` vendor as a region-layer unit, kept link-self-contained by `tests/unit/test_region_layer.c`;
  `mizu_attr.h` owns the shared cold annotation),
  parker (`parker.c`), liveness lock (`liveness.c`), spill/ledger/zc
  machinery (`spill.c`), channel transport (`channel.c` — separate TX/RX
  ring types with a read-only consumer arena view), bytes binding
  (`bytes.c`), pool transport (`pool.c` — full verb surface: vectored
  collects, introspection, map support, armed death watches,
  `mizu_pool_task_release`, `mizu_pool_submit_batch_fn`,
  `mizu_pool_submit_batch_abandon_wake`; the deferred-release
  masks — `rel_pending` per task-table slot and `force_pending` per worker
  slot, set by any thread with one fetch-or and drained by the producing
  thread at submit entry and the worker reap points — carry the collect
  family's releases under `MIZU_BINDING_SPLIT_WAITER`, every
  `mizu_pool_task_release`, and the controller's off-thread death-callback
  forces; the callback graph is type-confined to `pool_reap_view` (mapped
  geometry, parkers, liveness/reap state, notify and deferred verdicts only);
  the reap clears a dead worker's park announce; the result slot's
  state, claimant and incarnation are one tagged 64-bit word
  (`mizu_rs_hdr.state`) and every transition — the claim's PENDING →
  RUNNING, the publish, cancel, reap and collect — is one CAS carrying
  the sequence, so no stale claimant can touch a recommitted slot and a
  reaper's false DIED on a live claim is taken back by the claim CAS
  itself; the reap replays one wake unconditionally, the sink verbs re-read the sequence
  before staging, submitter-slot geometry is written ahead of LIVE, and
  `mizu_pool_leave` is idempotent with the claim verbs refusing a handle
  that has left — `live_self == 0`), the raw-tier
  staging reservation (`stage_raw.c` — `mizu_stage_raw` /
  `mizu_stage_raw_spill`), the map morsel-claim protocol (`morsel.c` —
  `mizu_morsel_*`), the 'I' interchange cursor (`interop.c` — the
  validating pull cursor `mizu_ix_open` / `_next` / `_end`, ext tier,
  plus the exported-only task-stream decode shim `mizu_ixt_open` /
  `_want_code` / `_want_list` / `_want_dict`; the emit half is the
  `mizu_ix_put_*` dual-form helpers in `mizu_ext.h`, and the byte-shape
  helpers `mizu_ix_utf8_valid` / `mizu_ix_tag_of` / `mizu_ix_write_err` /
  `mizu_ix_skip` / `mizu_ix_attr_reserved` single-source the rules both
  bindings share; the dual-form `mizu_ix_runner_gen_pack` / `_unpack` pair
  preserves the full u32 ordinal and generation), the notify endpoints (`notify.c` —
  `mizu_channel_notify_arm` / `_watch` / `_unwatch`,
  `mizu_pool_notify_arm` / `_watch` / `_unwatch`,
  `mizu_pool_task_notify`), and the Arrow frame writer (`arrow.c` — the
  Arrow C Data Interface → MIZL writer, promoted from pymizu's shmframe.c:
  `mizu_arrow_open` / `_open_lazy` + `_validate` + `_size_floor` (the
  string walks deferred past the remote overrides) / `_remote` / `_root_blob` / `_tz` / `_size` /
  `_stage` / `_close` / `_col_info` plus the `mizu_cvt_*` conversion
  kernels, the inline small-table form `mizu_arrow_write_ix` /
  `_write_ix_col` (one complete 'I' stream off the Arrow buffers), the
  per-column ext writers `mizu_arrow_col_body` / `_col_blob`, the
  binding-side concats `mizu_arrow_col_validity` / `_col_utf8`, and the
  dual-form accessors `mizu_arrow_valid` / `mizu_arrow_str_at`; the ABI
  structs live in `mizu_ext.h` under the spec's two include guards. The
  writer borrows the caller's ArrowArray structs
  AND the batches pointer array — both must outlive the handle until
  `mizu_arrow_close`; region and inline sizes are lazy-memoized, with
  overrides invalidating the sizes they affect). Also: `ext.c`
  (exported half of `mizu_ext.h`; excluded from the amalgamation, which
  already carries the inlines), `err.c` (handle-bound error recorders),
  `tune.c` (`mizu_tune` — glibc malloc thresholds, called by the binding
  at load; GLIBC_TUNABLES wins).
  Platform waiters: `wait_linux.c` (futex), `wait_macos.c` (`__ulock`),
  `wait_win32.c` (WaitOnAddress + named events).
  Performance notes: the parker caches the self pid with an atfork reset;
  channel/pool reads start from a per-handle read-ctx template; the error
  recorders are marked cold; on Linux, >= 2 MiB region mappings are
  extent-aligned (`mizu_mmap_aligned` — MADV_COLLAPSE's congruence gate)
  and creates are born huge on kernel >= 6.1 (one fault per extent +
  MADV_COLLAPSE, MADV_POPULATE_WRITE as the failure fallback and over a
  non-extent tail); the free-list-insert collapse remains as the heal
  path for fallback-created regions. The spill free list scales for
  GC-batched recycling; on Linux, a spill pop miss with outstanding lent
  bytes past `MIZU_ZC_LENT_BUDGET` (256 MB) latches the handle's `churn`
  flag, degrading zc staging to the copy tiers until reclaims drop below
  the budget (a submit-time quota sweep lifts it on churned pool
  submitters); `mizu_channel_destroy` waits (bounded, verdict-gated) for
  the peer to drain our tx ring before teardown unlinks any payload
  region, so nothing in flight references a lent region at unlink.
- `src/internal.h` — internals, including the pure-C `MIZU_ASSERT`; unit tests
  may include it, integration tests must not.
- `tests/unit/` — in-process, deterministic tier (one binary per `.c` file),
  linked against `build/test/libmizu_test.a`, whose dedicated objects carry
  `MIZU_DEBUG` and `MIZU_TEST_HOOKS`. `test_consume.c` mutates the live channel and
  pool headers to prove the core passes a stable snapshot to binding reads.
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
- `bench/` — report-only microbenchmarks (no timing asserts); records are
  appended to `bench/notes.md` with the commit SHA.
- `tools/paired_ab.py` — alternating AB/BA benchmark pairs. Each command
  prints one raw measurement as its final line (seconds, or JSON with
  `value` / `row` / `unit` / `metadata`); the driver writes every sample plus
  median, IQR, MAD and paired difference/ratio summaries. Use it for gated
  comparisons from all three repos, with release-only, identically compiled
  arms. `tools/test_paired_ab.py` validates it on known-neutral and
  known-costly local experiments; synthetic validation is not a benchmark
  record. Never add raw JSON paths or other raw-sample references to
  `bench/notes.md`.
- `libmizu.pc.in` — pkg-config template; `make install` sed-substitutes it
  into `$(PREFIX)/lib/pkgconfig/libmizu.pc`.
- `.clang-tidy` / `.clang-format` / `.editorconfig` — diagnostics and style
  configs. clang-format matches the existing style but the tree isn't fully
  conformant; use it for new code, no whole-tree reformat, no CI gate.
- `tools/amalgamate.sh` — generates the four-file distribution `mizu.c` +
  `mizu.h` + `mizu_ext.h` + `mizu_ext.c` (the exported ext surface), folding
  `mizu_attr.h` into `mizu.c`, retaining its Linux feature-macro prologue, and
  stamping distinct per-file macros with one payload digest plus cross-file
  compile-time equality guards. `tools/test_amalgamation_stale.sh` proves each
  deliberate stale-file mixture fails and all three consumer forms still run.
- `tests/abi_manifest.c` + `tools/abi_manifest.py` — the single wire-constant
  table, C sizeof/offsetof probe and semantic checker. `abi/baseline.manifest`
  is the reviewed release baseline; `abi/compatibility.json` holds only exact
  additive/backward-compatible key records at unchanged ABI. `make test-abi`
  proves debug+hook/release output identical with the C probe;
  `make test-abi-policy` (part of `make test-tools`) checks policy, and
  `tools/test_abi_manifest.py` covers policy with synthetic fixtures.
- `tools/check-release.sh` — proves the release archive excludes debug/test
  helpers and defines the production Arrow writer; run by `make check-release`.
  `tools/test_check_release.sh` covers its synthetic-archive regressions.
- `tools/check-exports.sh` — diffs the shared library's exported `mizu_*`
  symbols against `tools/exports.txt` (no leaks, no missing = ABI break);
  `--write` regenerates after an intended change. Run in CI.
- `tools/build-win.bat` — Windows build (clang-cl).
- `Doxyfile` + `tools/doxygen/` — the API reference. Generated from the
  two installed headers' comments (keep them doxygen-formed: `/** ... */`
  blocks on the documented entity, `/**< ... */` trailing on members),
  plus README/DESIGN/CHANGELOG as pages; README.md is the mainpage, so
  its links to files that are not doxygen pages (e.g. `bench/notes.md`)
  stay absolute GitHub URLs.
  `tools/doxygen/` vendors the doxygen-awesome-css theme.
- `dev/` — scratch copies of headers.
- Vendoring anchors for mori (R): its `tools/vendor.sh` carves
  `include/mizu.h`, `include/mizu_ext.h`, `src/internal.h` and `src/api.c` on
  the section banner comments plus paired `/* mori-vendor: carve|strip
  begin|end <key> */` markers, and strips `src/shm.c`'s public heap API at
  its marker pair — all load-bearing: don't reword banners; keep the markers
  paired and attached to their code.

## Build and test

The Makefile is the only build system (on Unix):

```sh
make                  # libmizu.a + shared library
make test             # unit + ext + ABI manifest tiers (per-PR)
make test-unit        # unit tier only
make test-tools       # paired A/B, interop corpus, ABI, RMW and release-check tools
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
                      # binary, e.g. TIDY=/opt/homebrew/opt/llvm/bin/clang-tidy).
                      # Run this after changing src/.
make compile_commands.json  # clangd compilation database (gitignored;
                            # regenerates when the Makefile changes)
make install          # honors PREFIX (/usr/local) and DESTDIR
tools/amalgamate.sh   # writes mizu.c + mizu.h + mizu_ext.h + mizu_ext.c
make docs             # doxygen API reference into docs/html (gitignored)
```

Compile flags: `-std=c11 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden`.
Controlled Linux core, test and fuzz compiles uniformly add `-D_GNU_SOURCE`;
the generated amalgamation instead supplies it in its own top-of-source
prologue, so downstream consumers need no feature define.

Local caveats on this Mac: the fuzz tier needs Homebrew LLVM —
`FUZZ_CC=/opt/homebrew/opt/llvm/bin/clang` (Xcode clang lacks the
libFuzzer runtime) and `FUZZ_SAN="-fsanitize=fuzzer,undefined"` (Homebrew
LLVM's ASan hangs at process startup here; CI runs the full trio).
Sanitizer overrides via CFLAGS/LDFLAGS cover unit, integration, soak and
bench. Integration still compiles only against the public headers by design
(the consumer contract check); CI runs it under ASan/UBSan, while TSan stays
on the unit tier because its runtime refuses the integration tier's forked
threaded children.

Defines: none for release static/vendored/amalgamated builds (`MIZU_API`
empty); `MIZU_SHARED` when building/using the shared library; also
`MIZU_BUILDING` when compiling the library itself on Windows. The Makefile and
build-win.bat set these. Unit, integration, soak, fuzz and amalgamated test
builds use `MIZU_DEBUG` + `MIZU_TEST_HOOKS`; the Makefile and clang-cl driver
compile separate test objects for them. Release libraries and benchmarks never
use those defines. `MIZU_ASSERT` evaluates its condition only in debug builds;
its file/line failure helper and the test hooks compile out of release objects.

## Conventions

- Handles are opaque; nothing public passes or returns a struct by value;
  extensible structs carry a size field; every public op is an exported
  function (no macros or `static inline` in the public contract).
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
- Cross-language wire contract: each handle publishes an identity word
  (`MIZU_IDENT()` — language in bits 0-7 from the `MIZU_LANG_*` registry,
  reader capabilities in bits 32-63 from the `MIZU_CAP_*` bits, a zero
  language byte rejected at create/attach/join; getters
  `mizu_channel_peer_ident()` / `mizu_pool_worker_ident()`). A capability
  bit names a byte layout: bits are append-only, never reassigned, and
  adding one is explicitly no ABI bump — writers gate every gated
  emission on the peer's bit (decline, never strip) and pre-cap readers
  fail loud. The 'I' interchange stream (`MIZU_INTEROP_MAGIC` 0x49) joins
  the first-byte codec registry readers dispatch on; the err tag 0x11,
  task tag 0x12, ref leaf 0x13, and MIZL remote leaf (directory tag 33)
  formats are normative in DESIGN.md's interchange codec section, as are
  the MIZH/MIZS/MIZL layout headers (also documented in `mizu.h`) and the
  validity-as-data section semantics.
- Notify endpoints (`notify.c`, DESIGN.md's section) are edge-triggered
  named wakes (a filesystem datagram socket under the liveness dir on
  POSIX, an auto-reset event on Windows) signaled at the same already-fenced
  checkpoint where a publish tests the parked announce: the notify bit
  rides a word the publish already loads (the channel `parked` word, now
  a `MIZU_WAIT_*` bitmask; the pool `waiter_slot` with `MIZU_WS_NOTIFY`,
  coalesced per submitter through `mizu_sub_slot.notify`), so the unarmed
  path is instruction-identical. Watches are persistent pure-C callback
  registrations on the death-listener machinery (no new thread); close
  and peer death also signal the endpoint, so an armed consumer's drain
  surfaces CLOSED / PEER_GONE.
- `mizu_channel_abandon` / `mizu_pool_abandon` are the forked-child
  teardown for an inherited handle: each releases only the process-local
  half (the child's mappings, fds and heap) and writes no cross-process
  word, so the creator's handle and the wire state are untouched. Calling
  abandon in the owning process is a contract violation, as destroy on an
  inherited handle was and remains.
- Soname tracks `MIZU_VERSION_MAJOR`; release tags (`v*`) must match the
  `MIZU_VERSION_*` macros in `include/mizu.h` (enforced by release CI).
- Comments are concise and to the point: state the invariant or the
  why (protocol guarantees, platform quirks), skip narrative filler and
  restatement of the code. Keep license/attribution headers intact.
- For every new wire-format, ordering, lifetime, or memory-safety invariant,
  add a test, assertion, or other executable check.
- README structure is shared with the bindings; contributor notes live in
  `CONTRIBUTING.md`, not the README.
- Commit messages: a short single-line summary, no body — describe the
  change, don't enumerate every file or edit.
- PR descriptions: brief, tidyverse-style plain English.
- Changelog entries are simple and user-facing: the observable symptom or
  behavior and its trigger, never the internal mechanism (name the verb
  that hung, not the lock that raced).

## CI

- `.github/workflows/ci.yml` — legs: `build-test` (matrix: ubuntu-latest,
  ubuntu-24.04-arm, macos-latest, macos-15-intel) runs `make`, `make test`,
  `make test-tools`, `make test-integration`, the interop-corpus `--check` (regenerating must
  be a clean diff), and the amalgamation test (compiles unit tests against
  `mizu.c`, runs public and both ext-form consumers with no defines, and proves
  deliberate stale-file mixtures fail on the digest guards);
  `exports` runs `tools/check-exports.sh`; `coverage` runs
  `make coverage-export` and uploads the lcov to Codecov; `fuzz` runs the
  fixed-seed bursts on ubuntu; `sanitizers` covers ASan/UBSan on the unit and
  integration tiers and TSan on the unit tier; `windows` (windows-latest)
  runs `tools\build-win.bat test` —
  the unit tier plus the ext-surface proof linked against the DLL
  (the Windows-side ABI check); `windows-mingw` (windows-latest, MSYS2
  UCRT64 gcc) runs `make test`, guarding the R package's Rtools toolchain.
- `.github/workflows/release.yml` — on `v*` tags: checks tag matches
  `MIZU_VERSION`, generates the amalgamation for the release.
- `.github/workflows/docs.yml` — on pushes to main: builds the doxygen
  reference and publishes `docs/html` to the `gh-pages` branch (Pages must
  be enabled on the repo).
