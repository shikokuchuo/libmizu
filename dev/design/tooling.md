# Tooling and CI

The distribution, ABI and release tools, the API reference build, and what the
workflows run. Keep this file current in the same change that alters a tool or
a workflow.

## Tools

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
