# libmizu

C11 library for lock-free shared-memory IPC: SPSC channels and work-stealing pools behind a language-agnostic, FFI-safe C ABI.

Sibling repos `../mizu` and `../pymizu` compile vendored copies of these sources. Changes reach them only through their vendor scripts; read a sibling's `AGENTS.md` before working there.

## Read before editing

Read the matching authority before changing its subsystem, and update it in the same change. Put invariants in `DESIGN.md`, file ownership in `dev/design/source-map.md`, and subsystem/tooling detail in the appropriate design note—not here. Keep history out of all of them.

| Before changing | Read |
|---|---|
| Wire format, parker, notify endpoints, payload tiers, interchange codec, binding seam, retain table, zero-copy, crash atomicity, pool mechanics, ABI | Matching `DESIGN.md` section |
| Anything in `src/` | `dev/design/source-map.md` |
| `tools/`, `bench/`, amalgamation, ABI manifest, export/release checks, doxygen, CI | `dev/design/tooling.md` |

After editing these notes, run `python3 tools/check_agents_md.py` (also covered by `make test-tools`).

## Requirements

- C11 compiler on a 64-bit platform with lock-free 64-bit atomics.
- Linux kernel >= 5.3 (`pidfd_open`, no fallback).
- Windows builds require clang-cl; MSVC C11 atomics are unsupported.

## Build and test

On Unix, the Makefile is the only build system; Windows uses `tools/build-win.bat`.

```sh
make
make test             # unit + ext + ABI manifest tiers
make test-tools
make test-integration
make tidy             # required after src/ changes
```

See `dev/design/tooling.md` for specialized test, fuzz, sanitizer, amalgamation, release, benchmark and docs targets. Format new code only; the tree is not fully clang-format-conformant.

## Rules

- Every TU is platform-guarded internally and compiles on every platform. Unit tests may include `src/internal.h`; integration tests compile only against public headers.
- Test objects use `MIZU_DEBUG` and `MIZU_TEST_HOOKS`; release libraries and benchmarks never do. `MIZU_ASSERT` and test hooks compile out of release objects.
- Structs in `include/mizu.h` are the wire format. Bump `MIZU_ABI_VERSION` on any wire change and add every cross-process layout and wire constant to `tests/abi_manifest.c`; never regenerate the checked-in baseline to waive an unreviewed same-ABI difference.
- `include/mizu_ext.h` is the binding-author tier, version-pinned per minor release. Ext additions are source-contract changes, not stable-ABI or soname changes.
- Preserve section banners and paired `mori-vendor` carve/strip markers in `include/mizu.h`, `include/mizu_ext.h`, `src/internal.h`, `src/api.c` and `src/shm.c`; mori's vendor script depends on their exact structure.
- Inherited handles in forked children require `mizu_channel_abandon()` / `mizu_pool_abandon()`, which release only process-local state. Abandon in the owner or destroy on an inherited handle violates the contract.
- On macOS, fuzz with Homebrew LLVM: `FUZZ_CC=/opt/homebrew/opt/llvm/bin/clang FUZZ_SAN="-fsanitize=fuzzer,undefined" make test-fuzz`; its ASan hangs on the development Mac. Keep TSan on the unit tier because its runtime rejects forked threaded integration children.
- Benchmarks are report-only except `tools/bench.py ab --base <ref>`. Run `ab` against the merge base before every push that changes `src/` or `include/`, whatever the change is for, and quote its table in the PR. Never judge a change too small to measure: only the user waives the run or a regressed/inconclusive verdict. Never rerun to convert such a verdict into a pass, or hand-edit records and generated tables.
- Add an executable check for every new wire-format, ordering, lifetime or memory-safety invariant.
- Keep comments limited to non-obvious rationale or contracts; enforce invariants in code or tests instead. Preserve license and attribution headers.
- CHANGELOG entries are succinct. State the public operation, trigger and observable result, not internal mechanisms or performance numbers.
- Push only when the user explicitly requests it, and only after the `ab` run above when the push changes `src/` or `include/`.
