# Tooling and CI

Update this note with every tool or workflow change.

## Tools

- `tools/amalgamate.sh` generates `mizu.c`, `mizu.h`, `mizu_ext.h` and `mizu_ext.c` (the exported ext surface). It folds `mizu_attr.h` into `mizu.c`, retains the Linux feature-macro prologue, and stamps distinct file macros with one payload digest and cross-file equality guards. The amalgamation test compiles unit tests against `mizu.c` and runs public and both ext-form consumers without defines. `tools/test_amalgamation_stale.sh` proves stale-file mixtures fail.
- `tests/abi_manifest.c` and `tools/abi_manifest.py` provide the wire-constant table, C sizeof/offsetof probe and semantic checker. `abi/baseline.manifest` is the reviewed release baseline. `abi/compatibility.json` holds only exact additive, backward-compatible key records at unchanged ABI. `make test-abi` proves debug+hook and release output identical. `make test-abi-policy` (part of `make test-tools`) checks policy. `tools/test_abi_manifest.py` covers policy with synthetic fixtures.
- `tools/check-release.sh` proves the release archive excludes debug/test helpers and defines the production Arrow writer. `make check-release` runs it. `tools/test_check_release.sh` covers synthetic-archive regressions.
- `tools/check-exports.sh` diffs shared-library `mizu_*` exports against `tools/exports.txt`. Missing exports break ABI. Extra exports leak. `--write` regenerates the list after an intended change.
- `tools/build-win.bat` builds on Windows with clang-cl.
- `Doxyfile` and `tools/doxygen/` build the API reference from both installed headers, README, DESIGN and CHANGELOG. Use `/** ... */` on documented entities and `/**< ... */` trailing on members. README.md is the main page. Links to non-Doxygen pages such as `bench/notes.md` must remain absolute GitHub URLs. `tools/doxygen/` vendors doxygen-awesome-css.

## Benchmarks

`make bench` prints timings and asserts nothing. Only `tools/bench.py ab` returns a regression verdict. Mizu and pymizu use `python3 ../libmizu/tools/bench.py` from their roots.

```sh
python3 tools/bench.py list
python3 tools/bench.py ab --base <ref> [--tag <tag> | --row <id> ...] \
    [--tau <fraction>] [--timeout <seconds>] [--output <path>]
python3 tools/bench.py record --minor <tag> --latest <tag> \
    [--platform <id>] [--release-ab <path>]
python3 tools/bench.py render
python3 tools/bench.py lint
```

### Driver and runners

- `tools/bench.py` is stdlib-only. `list`, `ab` and `record` hold one host-wide lock, build fresh arms under the user cache, start children in separate sessions with per-process timeouts, and clean up interrupted runs. They support macOS and Linux only. `render` and `lint` read only records and notes. `PROTOCOL` names sampling and reduction rules. Any rule change bumps it. `tools/test_bench.py` pins pairing and runs under `make test-tools`.
- `tools/test_bench.py` builds no arms and takes no timings. It runs the driver against a stub adapter in a temporary Git repository under temporary `MIZU_BENCH_CACHE`.
- `bench/bench.h` provides registration, command-line handling, fixed-count timing and JSON. Its registered group sources are `bench/bench_channel.c` and `bench/bench_pool.c`. They include only `mizu.h` and `mizu_ext.h`, never `internal.h`, so they compile against every release with the measured API. `make check-bench-sources` (in `make test-tools`) enforces this. `bench_<name>.c` registers `<name>` and `<name>.<x>` groups. No arguments prints the report.
- Each row discards one warm-up and measures five samples on the monotonic clock. Use a fixed count chosen for >= 20 ms on the primary host, never a run-time-sized count. Runners report `min_ms`. The driver applies a 5 ms floor. If a row falls below that floor, increase its count.
- `tools/bench-arm.sh` adapts `list`, `build <source-dir> <arm-dir>` and `run <arm-dir> <runner-arguments>`. The driver invokes runners only through this adapter.
- An arm uses the source's Makefile and release profile with `-flto` added. It builds the static library and one executable per registered source. Ambient compiler, linker, make and search-path variables are removed. Mizu, pymizu and libmizu arms therefore share an LTO profile. The adapter rejects compile lines without `-flto`. The Makefile default remains `-O2` without LTO.
- Bench sources always come from the working tree because release archives omit `bench/`. If a source does not compile against an arm, `ab` reports a harness error. A record marks its rows `na` with the first compiler error.

### Rules

- `ab` builds the base ref and working tree as fresh arms and pairs invocations by group. It judges each selected row with an exact 99% interval against `--tau` (default 0.05). The guarantee is per row, not family-wise.
- Exit status is 0 passed, 1 regressed, 3 inconclusive at 40 pairs, or 2 for build, harness or protocol errors. Progress and diagnostics use stderr. `--output` writes versioned result JSON.
- Use `ab` for every revision comparison that fits the mean-per-operation protocol. Register one-off rows without `core` and select them with `--row`. There is no arbitrary-command comparison mode.
- `bench/bench_internal.c` (parker wake latency and spill free list), `bench/bench_notify.c` and `bench/bench_arrow.c` drive internal functions or measure a tail. They and every other unregistered workload stay outside the registry. They can illustrate diagnostics only and support no regression verdict or durable before/after claim. A public-API spill cost can be a registered row.
- Report deterministic allocation or operation counts directly, never through timing comparisons.
- Stored cells are not verdicts. Values from different record runs are orientation only.
- Only the driver writes `bench/records/<id>.json` and generated tables in `bench/notes.md`. `make test-tools` lints them. Do not cite raw result paths in the notes. Edit only its Calibration section by hand.
- Tag a row `core` only after an A/A pass on the primary host: `ab --base HEAD` on a clean tree, 20 pairs and default `--tau`. It must also be comparable with the previous release.
- A row whose API is absent from the previous release stays non-core through its first release and in a probation-only group. Keep it in records and select it explicitly against a suitable base.
- Group rows can share state. If any row in a selected row's group is `na` in one arm or only some invocations, `ab` fails with a harness error.
- Every PR that changes `src/` or `include/` quotes the `ab` stdout table in its description, run before the push whatever the change is for, with every earlier result from replicated runs. The release-record PR description quotes the release `ab` table. Changelog entries contain no performance numbers. Their evidence is the PR.
- Use `list` to discover rows. Results and records carry matching `protocol`, `runner` and driver provenance. Record rows retain registry tags as provenance, not verdicts or current eligibility.
- Never rerun `ab` automatically to turn an inconclusive or regressed result into a pass. Independent replication retains all earlier results and does not inherit the single-run error budget. Fix harness errors before rerunning.
- Run `ab` and `record` in the background because they can outlast foreground command limits. Monitor stderr and let them finish. On the primary host, a default core run takes about 2 minutes without second stages and about 4 with both. Each second stage roughly doubles that group's share.
- Run `record` at pushed `main` on an unconfined host with a clean tree. A later record for another platform need not have `--latest` resolve to `HEAD`.
- Each record stores driver HEAD and exact source digest. Recording libmizu requires this checkout clean at `main`; siblings may run `record` with the libmizu driver checkout on a branch or dirty.

### Release sequence

1. At clean, pushed `main`, run `ab --base <previous release tag> --output <path>` over default core rows. This advisory verdict catches losses accumulated below `--tau`.
2. Tag that exact `HEAD` without an intervening source change.
3. Run `record --minor <tag> --latest <tag> --release-ab <path>`. For patch `0.x.y`, keep `--minor` at current `0.x.0`. For minor `0.x.0`, use its tag for both. `--release-ab` requires a clean-`HEAD` default-core result under the same protocol, and the new tag must resolve to `HEAD`.
4. Review every printed `na`. An `na` for an API in the release is a harness bug. Then run `lint`.
5. Commit only the record and regenerated notes together. Quote the step 1 table in the PR description.

### Add a platform

A platform is one host. Its record stores CPU and OS family, and only that host can update it.

1. Use 64-bit macOS or Linux, `git`, `make`, `cc` with C11, and stdlib-only `python3`. Linux requires kernel >= 5.3. Keep arms and results outside the checkout: `~/Library/Caches/mizu-bench` on macOS, `$XDG_CACHE_HOME/mizu-bench` or `~/.cache/mizu-bench` on Linux. `MIZU_BENCH_CACHE` overrides the location.
2. Clone `main`, run `git fetch --tags`, and leave no modified or untracked files. `record` refuses a dirty tree, non-`main` HEAD or unpushed `main`.
3. Use mains power, disable low-power mode, and stop other workloads. Do not wrap commands in `taskpolicy`, `nice` or a batch scheduler. On macOS, `record` refuses confinement and `ab` warns. On Linux, check CPU governor and power profile manually.
4. Run `python3 tools/bench.py list` and make sure that it prints every row.
5. In the background, run `python3 tools/bench.py ab --base HEAD --output <path>`. Both arms use one commit. Exit 2 is a harness error. Investigate inconclusive or regressed A/A rows as host problems and report the table with the record. Do not rerun until a pass or retag rows. Only the primary host decides `core`.
6. Choose a platform ID that names the machine and OS family using lower-case letters, digits and hyphens, such as `m4pro-macos`. It names the record file and table heading. `record` refuses the file from a different CPU or OS family.
7. Run `python3 tools/bench.py record --platform <id> --minor <tag> --latest <tag>`. Use the tags in other platform records, or current `0.x.0` and latest release for the first platform. Omit `--release-ab`. A later platform need not have the tag at `HEAD`. This creates the record and table.
8. Review every `na`, run `python3 tools/bench.py lint`, and commit only the record and notes together. Quote the A/A table in the PR description.

At each later release, run the release `record` step on that host with `--platform <id>`. With multiple record files, the flag is required. New toolchains and OS versions need no flag. The next record stores them.

## CI

- `.github/workflows/ci.yml`: every job sets `timeout-minutes`.
  - `build-test`: matrix `ubuntu-latest`, `ubuntu-26.04-arm`, `macos-latest`, `macos-26-intel`. Runs `make`, `make test`, `make test-tools`, `make test-integration`, interop-corpus `--check` (regeneration must produce a clean diff), and the amalgamation test.
  - `exports`: runs `tools/check-exports.sh`.
  - `coverage`: runs `make coverage-export` and uploads lcov to Codecov.
  - `fuzz`: runs fixed-seed bursts on Ubuntu.
  - `sanitizers`: ASan/UBSan on unit and integration tiers. TSan runs on unit only.
  - `windows`: on `windows-latest`, runs `tools\build-win.bat test`, including unit tests and the ext-surface proof linked against the DLL as the Windows ABI check.
  - `windows-mingw`: on `windows-latest` with MSYS2 UCRT64 gcc, runs `make test` to guard the R package's Rtools toolchain.
- `.github/workflows/release.yml`: on `v*` tags, checks the tag against `MIZU_VERSION` and generates the release amalgamation.
- `.github/workflows/docs.yml`: on pushes to `main`, builds the Doxygen reference and publishes `docs/html` to `gh-pages`. Enable Pages on the repository.
