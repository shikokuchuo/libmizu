# Tooling and CI

The distribution, ABI and release tools, the benchmark driver, the API
reference build, and what the workflows run. Keep this file current in the
same change that alters a tool or a workflow.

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

## Benchmarks

`make bench` is report-only: the executables print timings and assert nothing.
A regression verdict comes only from the managed driver, `tools/bench.py`,
which mizu and pymizu share (they run it as `python3 ../libmizu/tools/bench.py`
from their own roots):

```sh
python3 tools/bench.py list
python3 tools/bench.py ab --base <ref> [--tag <tag> | --row <id> ...] \
    [--tau <fraction>] [--timeout <seconds>] [--output <path>]
python3 tools/bench.py record --minor <tag> --latest <tag> \
    [--platform <id>] [--release-ab <path>]
python3 tools/bench.py render
python3 tools/bench.py lint
```

### Parts

- `tools/bench.py` — the driver, stdlib-only. `list`, `ab` and `record` hold
  one host-wide lock, build fresh arms in a run directory under the user cache,
  start every child in its own session with a per-process timeout, and clean up
  after an interrupted run; they are macOS and Linux only. `render` and `lint`
  read the record files and the notes and nothing else. `PROTOCOL` names the
  sampling and reduction rules: a change to any of them bumps it, and
  `tools/test_bench.py` pins the pairing.
- `tools/test_bench.py` — its tests (`make test-tools`). They build no arm and
  take no timing: the real driver runs against a stub adapter in a temporary
  Git repository under a temporary `MIZU_BENCH_CACHE`.
- `bench/bench.h` — registry, command line, fixed-count timing and JSON output
  for the registered sources. A source that includes it is a registered group
  source: `bench/bench_channel.c` and `bench/bench_pool.c`. It includes only
  `mizu.h` and `mizu_ext.h`, never `internal.h`, so it compiles against every
  release that has the API it measures; `make check-bench-sources` (part of
  `make test-tools`) fails otherwise. `bench_<name>.c` registers the groups
  `<name>` and `<name>.<x>`. With no arguments an executable prints its report.
- Each row takes one discarded warm-up sample and five measured ones on the
  monotonic clock. The count is never sized at run time: a faster arm given a
  longer batch would be measured on a different workload. Choose a count for a
  sample of at least 20 ms on the primary host. The runner only reports
  `min_ms`; the driver applies the 5 ms floor, and the fix for a row under it
  is a larger count in the row's definition.
- `tools/bench-arm.sh` — the arm adapter (`list`, `build <source-dir>
  <arm-dir>`, `run <arm-dir> <runner-arguments>`); the driver calls a runner
  only through it. An arm is the source's static library, built by its own
  Makefile at the release profile with `-flto` added and ambient compiler,
  linker, make and search-path variables removed, plus one executable per
  registered source, compiled and linked the same way. Every arm of mizu,
  pymizu and libmizu is a link-time-optimised build, so the three sets of
  records describe one build profile; the adapter fails an arm with a compile
  line that lacks the flag. The `Makefile` default stays `-O2` without LTO. The
  bench sources always come from the working tree: a release archive has no
  `bench/`. A source that does not compile against an arm is a harness error in
  `ab` and `na` for its rows in a record, with the first compiler error as the
  reason.
- `bench/records/<id>.json` — one record file per platform, and the generated
  tables in `bench/notes.md`. Only the driver writes either; `make test-tools`
  runs `lint` over them.

### Rules

- `ab` is the only regression check. It builds the base ref and the working
  tree as two fresh arms, pairs their invocations group by group and judges
  each selected row on an exact 99% interval against `--tau` (default 0.05).
  The guarantee is per row, not family-wise across the rows of a core run.
- Its exit code is the result's `status`: 0 passed, 1 regressed, 3 inconclusive
  at 40 pairs, 2 any build, harness or protocol error. Progress and diagnostics
  are on stderr; `--output` names the versioned result JSON.
- Every revision comparison that fits the mean-per-operation protocol uses
  `ab`. A one-off row is registered without the `core` tag and selected with
  `--row`. There is no arbitrary-command comparison mode.
- `bench/bench_internal.c` (parker wake latency and the spill free list),
  `bench/bench_notify.c` and `bench/bench_arrow.c` drive `internal.h` functions
  or measure a tail, so they stay outside the registry, as does every other
  unregistered workload. Their figures may illustrate a diagnostic discussion,
  but support no regression verdict and no durable before/after comparison
  claim. A spill cost seen through the public API is an ordinary row that can
  be registered.
- Deterministic allocation or operation counts are reported directly, never
  through a timing comparison.
- Stored cells are never quoted as verdicts, and values from different record
  runs are orientation only.
- Records and generated tables are written only by the driver; raw result paths
  are not cited in `bench/notes.md`. Its Calibration section is edited by hand.
- A row is tagged `core` only after it passes an A/A run (`ab --base HEAD` on a
  clean tree, 20 pairs, default `--tau`) on the primary host and is comparable
  with the previous release. A row measuring an API absent from that release
  stays non-core through its first release, remains in the records and can be
  selected explicitly against a suitable base. It always sits in a
  probation-only group.
- Rows of a group may depend on each other's state, so `ab` fails with a
  harness error when any row of a selected row's group is `na` in one arm or in
  some invocations only.
- A pull request that makes a performance claim quotes the `ab` stdout table in
  its description, with every earlier result when the run was replicated. The
  release `ab` table goes in the description of the pull request that commits
  the release record. Changelog entries carry no numbers; their evidence is the
  pull request.
- Use `list` to discover rows. `ab` results and records carry the same
  `protocol`, `runner` and driver provenance; record rows keep their registry
  tags, which are provenance, not verdicts or current eligibility.
- Never automatically rerun `ab` until an inconclusive or regressed result
  passes. An explicit independent replication keeps and reports the earlier
  results and does not inherit the single-run error budget. Fix a harness error
  before rerunning.
- `ab` and `record` can outlast a foreground command limit: run them in the
  background, monitor the stderr progress and let them finish. On the primary
  host the default core run takes about 2 minutes when neither group needs the
  second stage and about 4 when both do; a group that needs it roughly doubles
  its share.
- `record` runs at a pushed `main`, on an unconfined host, with a clean working
  tree. A later record for another platform need not have `--latest` resolve to
  `HEAD`.
- Every record stores the driver's HEAD and exact source digest. Recording
  libmizu itself needs this checkout clean and at `main`; a sibling repository
  records with it on a branch or dirty.

### Release sequence

1. At a clean, pushed `main`, run `ab --base <previous release tag> --output
<path>` over the default core rows. This catches losses that accumulated below
`--tau` across the release's changes; the verdict is advisory.
2. Tag that exact `HEAD` commit as the release, with no source change in
between.
3. Run `record --minor <tag> --latest <tag> --release-ab <path>`. A patch
release (`0.x.y`) keeps `--minor` at the current `0.x.0` tag; a minor release
(`0.x.0`) names its own tag in both. The flag is the executable pre-record
check: the result must come from a clean candidate at `HEAD` over the default
core set under the same protocol, and the new tag must resolve to `HEAD`.
4. Review every `na` the command prints (one for an API the release has is a
harness bug), then run `lint`.
5. Commit the record and the regenerated notes together as a change of their
own, quoting the step 1 table in the pull request description.

### A new platform

A platform is one host. Its record file stores the CPU string and the OS family
of the host that wrote it, and only that host can update it. To add one from
scratch:

1. **Requirements.** macOS or Linux on a 64-bit machine. `git`, `make`, a C11
   compiler on the path as `cc`, and `python3` for the driver, which is
   stdlib-only. On Linux the kernel must be 5.3 or later. Arms and results live
   under the user cache (`~/Library/Caches/mizu-bench` on macOS,
   `$XDG_CACHE_HOME/mizu-bench` or `~/.cache/mizu-bench` on Linux;
   `MIZU_BENCH_CACHE` overrides it), never in the checkout.
2. **Checkout.** Clone this repository at `main` with its release tags (`git
   fetch --tags`). Leave nothing modified or untracked. `record` refuses a
   dirty tree, a `HEAD` that is not local `main`, and a `main` that is not
   pushed.
3. **Host.** Mains power, no low-power mode, no other workload, and no
   `taskpolicy`, `nice` or batch scheduler in front of the command. On macOS
   `record` refuses a confined process and `ab` warns. Linux has no such read,
   so check the CPU governor and the power profile yourself.
4. **Registry.** `python3 tools/bench.py list` must print every row. It proves
   the adapter and its toolchain work.
5. **A/A run.** `python3 tools/bench.py ab --base HEAD --output <path>`, in the
   background. It builds two arms of the same commit and must end without a
   harness error (exit 2). A row that comes out inconclusive or regressed here
   describes the host, not the code: find what else is running, and report the
   table with the record. Do not rerun until it passes, and do not retag:
   `core` is decided on the primary host only.
6. **Platform id.** Lower-case letters, digits and hyphens, naming the machine
   and the OS family, for example `m4pro-macos`. It becomes the record's file
   name and the heading of its table. It stays bound to this host: `record`
   refuses the file on a host that reports another CPU or OS family.
7. **First record.** `python3 tools/bench.py record --platform <id> --minor
   <tag> --latest <tag>`, in the background, with the two tags the other
   platforms' records hold (or, for the first platform, the current `0.x.0` tag
   and the latest release tag). Leave `--release-ab` out: it belongs to the
   release itself, and a later platform need not have the tag at `HEAD`. The
   command creates `bench/records/<id>.json` and its table in `bench/notes.md`.
8. **Review and commit.** Review every `na` the command prints, run `python3
   tools/bench.py lint`, and commit the record and the notes together as a
   change of their own, quoting the A/A table in the pull request description.

From then on the platform is re-measured at each release: run the `record` step
of the release sequence on that host with `--platform <id>`, which is required
as soon as there is more than one record file. A new toolchain or OS version
needs no flag: the next `record` stores it.

## CI

- `.github/workflows/ci.yml` — legs: `build-test` (matrix: ubuntu-latest,
  ubuntu-26.04-arm, macos-latest, macos-26-intel) runs `make`, `make test`,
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
  Every job carries `timeout-minutes`, so a hung test fails the leg in
  minutes instead of holding the runner to the platform limit.
- `.github/workflows/release.yml` — on `v*` tags: checks tag matches
  `MIZU_VERSION`, generates the amalgamation for the release.
- `.github/workflows/docs.yml` — on pushes to main: builds the doxygen
  reference and publishes `docs/html` to the `gh-pages` branch (Pages must
  be enabled on the repo).
