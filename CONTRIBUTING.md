# Contributing

Bug reports and pull requests are welcome.
libmizu is experimental, and its API can change at any time. For a larger change,
open an issue to discuss it before you start work.

## Reporting bugs

Open a GitHub issue with a minimal reproducer, your platform and compiler, and
the kernel version on Linux.
For a hang or a lost wakeup, include the transport (channel or pool) and the
operation in progress. The wait paths differ by OS.

## Pull requests

Before you submit a pull request, build the library. Then run the per-PR test
tiers:

```sh
make
make test               # unit + ext tiers + wire ABI manifest
make test-tools         # tool regression tests
make test-integration   # forked-child tier
```

CI also runs the fuzz tier, sanitizer legs (ASan/UBSan/TSan), the export check,
and the amalgamation smoke test. The soak tier runs on demand with
`make test-soak`.

Conventions:

- Use a single-line commit subject with no body.
- New behavior needs a test.
  Unit tests are deterministic and run in process, with one binary per `.c`
  file. Integration tests compile only against `mizu.h` and `mizu_ext.h` to
  check the API's compile-time contract.
- `include/mizu.h` is the pinned API contract.
  After an intended ABI change, regenerate the export list with
  `tools/check-exports.sh --write`.
  CI compares the shared library's exported `mizu_*` symbols with this list.
- Bump `MIZU_ABI_VERSION` on any wire-format change (the structs in `mizu.h`).
  `tests/abi_manifest.c` is the single source table for cross-process structs,
  enums, constants, and layout geometry. It excludes process-local ext layouts.
  The `make test-abi` target builds the ABI probe with test/debug defines and
  with release defines. Both builds must produce identical output. The
  `make test-abi-policy` target, also run by `make test-tools`, checks
  `abi/baseline.manifest` with `tools/abi_manifest.py`.
  If `MIZU_ABI_VERSION` is unchanged, the check rejects changed or removed
  entries. Each addition needs an exact key in `abi/compatibility.json`, with
  an owner, a rationale, and an `additive/backward-compatible` classification.
  Wildcards are not allowed.
  If you bump `MIZU_ABI_VERSION`, the check accepts semantic differences and
  prints them as a unified diff.
- Run `make abi-manifest` to regenerate only `build/abi/current.manifest`.
  This command never updates the baseline and cannot make a failing check pass.
  The release steps below refresh the checked-in baseline. The initial baseline
  came from `git archive v0.1.0 include`.
  Version-guarded aliases in `tests/abi_manifest.c` reconstruct later names for
  literals and layout formulas already present in the v0.1.0 tag. This includes
  the fixed `mizu_entity` block. The aliases do not define new wire assignments.
- Before you tag a release:
  1. Run `make abi-manifest`.
  2. Review the diff.
  3. Replace `abi/baseline.manifest` with `build/abi/current.manifest`.
  4. Update `baseline_abi` and clear the historical records in
     `abi/compatibility.json`.
  5. Run `make check-abi-release RELEASE=vX.Y.Z`.

  Release CI requires the baseline and current release metadata to match the
  tag. The record list must be empty.
- `DESIGN.md` is the design authority. When you change an invariant, update it.
  For every new wire-format, ordering, lifetime, or memory-safety invariant,
  add a test, assertion, or other executable check.
- Format public header comments for doxygen. Use `/** ... */` blocks and
  trailing `/**< ... */` comments on members. Run `make docs` to build the API
  reference.
- After changing `src/`, run `make tidy`.
- Use clang-format for new code. Do not reformat the whole tree because it is
  not fully conformant.

## Repository layout

- `include/mizu.h`: the stable consumer API.
  The soname tracks its ABI.
- `include/mizu_ext.h`: the binding-author tier, version-pinned per minor
  release.
- `src/`: the implementation.
  Each translation unit has internal platform guards, so every source file
  compiles on every platform.
- `src/internal.h`: private internals. Unit tests can include this header, but
  integration tests must not.
- `tests/unit/`, `tests/ext_surface.c`, `tests/integration/`, `tests/soak/`,
  `tests/fuzz/`: the test tiers.
- `bench/`: report-only microbenchmarks. Their output is never recorded:
  `tools/bench.py ab` is the regression check, and `tools/bench.py record`
  writes the per-release tables in `bench/notes.md`.
- `tools/`: the amalgamation, export-check, and Windows build scripts.
- `dev/design/source-map.md`, `dev/design/tooling.md`: what each source file
  owns, and the tools and CI legs. `AGENTS.md` says which to read before
  changing what.
