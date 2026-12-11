# Benchmark records

Measurements of the registered benchmark rows at the two most recent release
points, one table per recorded platform. `record` writes them; nothing else
does. A cell is the median over 20 process invocations of the median of five
samples, taken with the bench sources and the toolchain of the day the table
was written.

Cells are measurements, not verdicts. Whether a change regressed a row is
answered only by a paired `ab` run, never by reading two cells or two versions
of this file. The rules, the report-only workloads and the release sequence are
in `dev/design/tooling.md`.

## Commands

Run from the repository root:

```sh
python3 tools/bench.py list
python3 tools/bench.py ab --base <ref> [--row <id> ...] [--output <path>]
python3 tools/bench.py record --minor <tag> --latest <tag> [--platform <id>]
python3 tools/bench.py render
python3 tools/bench.py lint
make bench    # the reports, including the unregistered workloads
```

## Records

The tables between the `bench:` markers are generated from
`bench/records/<id>.json`. Do not edit them: `lint` compares each one byte for
byte with its record, and `render` regenerates them.

<!-- bench:records -->

<!-- bench:begin m4pro-macos -->
### m4pro-macos — C11, Apple clang 21.0.0, -O2 -flto

| row | unit | minor v0.2.0 | latest v0.2.0 |
|---|---|---:|---:|
| channel.rt.NIL | us/rt | 0.270 | 0.270 |
| channel.rt.64B | us/rt | 0.384 | 0.384 |
| channel.rt.64KiB | us/rt | 4.55 | 4.55 |
| channel.rt.1MiB | us/rt | 51.6 | 51.6 |
| channel.batch.64B | Mmsg/s | 56.4 | 56.4 |
| pool.rt.NIL | us/task | 0.193 | 0.193 |
| pool.rt.4KiB | us/task | 0.748 | 0.748 |
| pool.steal.w1 | ktask/s | 21,400 | 21,400 |
| pool.steal.w2 | ktask/s | 12,500 | 12,500 |
| pool.steal.w4 | ktask/s | 9,770 | 9,770 |
<!-- bench:end m4pro-macos -->

<!-- bench:begin i7-1165g7-linux -->
### i7-1165g7-linux — C11, cc 15.2.0, -O2 -flto

| row | unit | minor v0.2.0 | latest v0.2.0 |
|---|---|---:|---:|
| channel.rt.NIL | us/rt | 0.319 | 0.319 |
| channel.rt.64B | us/rt | 0.323 | 0.323 |
| channel.rt.64KiB | us/rt | 12.8 | 12.8 |
| channel.rt.1MiB | us/rt | 204 | 204 |
| channel.batch.64B | Mmsg/s | 28.8 | 28.8 |
| pool.rt.NIL | us/task | 0.326 | 0.326 |
| pool.rt.4KiB | us/task | 1.57 | 1.57 |
| pool.steal.w1 | ktask/s | 7,900 | 7,900 |
| pool.steal.w2 | ktask/s | 7,000 | 7,000 |
| pool.steal.w4 | ktask/s | 6,620 | 6,620 |
<!-- bench:end i7-1165g7-linux -->

## Calibration

Facts needed to measure correctly or to read a row correctly. Each stays true
until the code or the host changes. This section is edited by hand and is never
appended to by a run; results and history live in Git.

### What the rows exercise

- The suite measures the transport floor: in-process peers on threads, staging
  through the built-in bytes binding, so no language-runtime boundary is in the
  numbers. The R package's rows sit about 1 us higher on the same host. That
  gap is the R-interpreter boundary, so a regression that shows in the R rows
  and not here bisects to the binding layer.
- The channel round-trip rows walk the payload tiers under a 256-byte slot and
  an 8 MiB arena: an empty payload is NIL, 64 bytes INLINE, 64 KiB the ARENA
  tier and 1 MiB the SHM_RAW spill tier. `pool.rt.4KiB` crosses as SHM_RAW in
  both directions under its 512-byte slot.
- `pool.steal.w*` pushes 8-byte echo tasks from one submitter thread, which is
  the bottleneck: the row is the transport's task-throughput ceiling at that
  worker count, not a compute-scaling curve, and it falls as workers are added.
- A registered row is a mean over a fixed batch of operations. The unregistered
  reports keep their own estimands: `parker_wake` is a median of single wake
  turnarounds, `bench_notify` a median of 256-call batches, and `bench_arrow`
  the best of seven runs over 8M rows after one warm-up, with open, size and
  body timed apart.
- In `bench_arrow`, unknown null counts resolve at open, so every unknown-count
  size row reads below the clock's precision, and the dictionary bounds check
  does not depend on the null density.

### Host and known noise

- The two NIL round-trip rows are bimodal on the M4 Pro: about 0.21 us in some
  processes and 0.33 us typically. One low read is not an improvement.
- `spill_fresh_1MiB` swings as much as sixfold between runs and moved up with
  a macOS major upgrade that changed no core code: it tracks the host, not the
  region layer. `parker_wake` has read from under 10 us to the mid twenties
  across OS versions and runs.
- On macOS the monotonic clock ticks in microseconds. A sample of the
  registered rows runs for tens of milliseconds, so the tick is negligible
  there, but a single round trip cannot be timed on it.
- The Arrow report's absolute levels shift with host conditions between
  sessions by more than most of the changes it has been used to judge.

### Tried and dropped

- Coalescing mixed Arrow validity words into one bounded convert run was 5-20%
  slower on most masked rows.
- A branchless select for dense 8-byte Arrow lanes gained 7-13% on random 50%
  nulls and lost 20% on periodic 50% and random 10% nulls.
- Reordering the two terms of the inline atomic-tag predicate, and moving the
  remote claim store ahead of the name formatting, each cost the NA-free
  remote-registration control about 1%.
