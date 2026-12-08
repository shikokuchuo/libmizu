# Recorded benchmark notes

Dated performance records for libmizu's C bench suite (`make bench` —
`bench_channel`, `bench_pool`, `bench_notify` and `bench_arrow`). Report-only:
nothing here is asserted against — runner timing is too variable for thresholds.

Two parts: the best-known table below is the headline — swap a row's
value in only when a run beats it, with the date of that measurement
(lower is better on the latency rows, higher on the rate rows) — and the
dated run log at the bottom is the source of truth, carrying the bands
and each change's context. Append new dated outcomes at the bottom of
the log; update the table only on a new best.

Log entries follow one format (shared with the mizu and pymizu bench
notes):

```
## YYYY-MM-DD — <what changed or what was run> [(<commit>[, ...])]

<1-4 sentences: the change or the run's purpose, plus any caveat a
reader needs to interpret the numbers — host drift, a re-measure, a
definition change.>

Results: row v; row v; ...   (a short list, or a small table when the
                              entry is an A/B)
Status: <suite/lint state when recorded, e.g. "unit + integration +
        fuzz green"> — omit when nothing was run
```

The suite measures the transport floor: in-process peers staging through
the built-in bytes binding, so no language-runtime boundary is in the
numbers. The R package's records sit ~1 us higher on the same host —
that gap is the R-interpreter boundary, which is why a regression
showing in the R gate but not here bisects to the binding layer.

Latency figures are per-iteration medians (the mean follows the median
closely at these sizes). `pool_steal_w*` uses tiny echo tasks: the
single submitter thread is the bottleneck, so the number is the
transport's task-throughput ceiling at that worker count, not a
compute-scaling curve.

## Best-known results

| row | best | measured |
|---|---|---|
| `channel_roundtrip_NIL` | 0.21 us (n=50k) | 2026-11-13 |
| `channel_roundtrip_64B` | 0.33 us (n=50k) | 2026-08-22 |
| `channel_roundtrip_64KiB` | 4.04 us (n=10k; ARENA tier) | 2026-10-01 |
| `channel_roundtrip_1MiB` | 50.1 us (n=3k; SHM_RAW spill tier) | 2026-11-13 |
| `channel_batch_64B` | 52.8 Mmsg/s (1M msgs, batches of 32) | 2026-10-01 |
| `parker_wake` | 16.7 us (n=2k) | 2026-08-22 |
| `spill_fresh_1MiB` | 7.44 us per create+close (n=300) | 2026-11-13 |
| `spill_recycle_1MiB` | 0.03 us per free-list pop+insert (n=100k) | 2026-08-22 |
| `pool_submit_collect_NIL` | 0.21 us (n=20k) | 2026-11-13 |
| `pool_submit_collect_4KiB` | 0.79 us (n=10k; SHM_RAW both ways) | 2026-11-13 |
| `pool_notify_announce_1` | 2.93 ns (n=2k x 256) | 2026-12-03 |
| `pool_notify_announce_8` | 9.11 ns (n=2k x 256) | 2026-12-03 |
| `pool_steal_w1` | 18.4M tasks/s | 2026-11-13 |
| `pool_steal_w2` | 12.5M tasks/s | 2026-11-13 |
| `pool_steal_w4` | 9.9M tasks/s | 2026-11-13 |

## Run log

Dated outcome records, oldest first — the source of truth for the table
above. Append new dated outcomes at the bottom, with the commit SHA.

## 2026-08-22 — first records; the bench tier lands (9cbf72c + step-3 working tree)

Apple M4 Pro, macOS 26.6.1, arm64. R-package reference points on the
same host (2026-08-19/20): channel rt 1.50 us, pool 1.0 us — the C
floor is ~0.4 us for both, so the seam carve cost the hot path nothing
measurable through the R boundary either.

Results:

| row | value |
|---|---|
| `channel_roundtrip_NIL` | 0.37 us (n=50k) |
| `channel_roundtrip_64B` | 0.33 us (n=50k) |
| `channel_roundtrip_64KiB` | 4.83 us (n=10k; ARENA tier) |
| `channel_roundtrip_1MiB` | 56.46 us (n=3k; SHM_RAW spill tier) |
| `channel_batch_64B` | 47.1 Mmsg/s (1M msgs, batches of 32) |
| `parker_wake` | 16.7 us (unpark -> park-return ack, n=2k) |
| `spill_fresh_1MiB` | 10.95 us per create+close (n=300) |
| `spill_recycle_1MiB` | 0.03 us per free-list pop+insert (n=100k) |
| `pool_submit_collect_NIL` | 0.37 us (n=20k) |
| `pool_submit_collect_4KiB` | 1.04 us (n=10k; SHM_RAW both ways) |
| `pool_steal_w1` / `w2` / `w4` | 9.9M / 11.4M / 6.2M tasks/s (200k tiny echo tasks; submitter-bound — see the header note) |

## 2026-08-23 — no-regression re-run (753e619)

Same host. Covers the `cb845d5`..`753e619` changes (the attach message
alignment, `rei_pool_task_release`, the exit-time registry-log
teardown). All rows within the 2026-08-22 first-record bands.

Results:

| row | value |
|---|---|
| `channel_roundtrip_NIL` / `64B` | 0.42 / 0.42 us |
| `channel_roundtrip_64KiB` / `1MiB` | 4.33 / 50.46 us |
| `channel_batch_64B` | 43.6 Mmsg/s |
| `parker_wake` | 16.96 us |
| `spill_fresh_1MiB` / `spill_recycle_1MiB` | 10.70 / 0.03 us |
| `pool_submit_collect_NIL` / `4KiB` | 0.38 / 1.04 us |
| `pool_steal_w1` / `w2` / `w4` | 10.1M / 11.4M / 5.7M tasks/s |

Status: full re-run green — unit, integration, soak (10 s), fuzz (100k
runs x 3 harnesses, fuzzer+UBSan — the local Homebrew-ASan startup-hang
caveat stands), ASan+UBSan and TSan over unit + soak + bench, the
amalgamation smoke, rei.h under C++17. The shared lib exports 76
`rei_*` symbols (75 + `rei_pool_task_release`).

## 2026-10-01 — no-regression re-run; Phase 5 acceptance (c6f8cd2)

Same host, macOS 27. Phase 5 (the cross-language map) touched no core
code — DESIGN.md/CHANGELOG only — so this run also covers the
`753e619`..`c6f8cd2` record gap (Phases 0-4: the identity words, the
interop cursor, the morsel module, rng_jump, the validity sections).
bench_pool.c's `bench_exec` regained the current `mizu_exec_fn`
signature (`mizu_read_ctx *ctx`) — the bench tier had gone stale
against the exec-hook signature.

Results:

| row | value |
|---|---|
| `channel_roundtrip_NIL` / `64B` | 0.38-0.42 / 0.37-0.38 us |
| `channel_roundtrip_64KiB` / `1MiB` | 4.04-4.21 / 50.4-50.6 us |
| `channel_batch_64B` | 49.6-52.8 Mmsg/s |
| `parker_wake` | 16.8-16.9 us |
| `spill_fresh_1MiB` | 12.3-13.8 us — up from the 10.70 record; the create path carries no post-August code change (the THP collapse runs at free-list insert, recycle flat at 0.03); tracks the host OS move (26.6.1 -> 27), not the core |
| `spill_recycle_1MiB` | 0.03 us |
| `pool_submit_collect_NIL` / `4KiB` | 0.42 / 1.04 us |
| `pool_steal_w1` / `w2` / `w4` | 10.3M / 11.4M / 7.7M tasks/s |

Status: all other rows inside the 2026-08-22/23 bands — no core
regression.

## 2026-11-10 — Arrow kernel baseline (5d8734c)

Apple M4 Pro, macOS 27.2, arm64. New report-only `bench_arrow`: 8M rows,
one batch, one warmup and the best of seven; open, size and body are timed
separately. These are the pre-optimization records for the sparse-null,
dictionary, popcount, temporal and open-overhead work.

Results (ms):

| column | open, null-free / 1% | size, unknown | body, null-free | body, unknown | body, 1% | body, 50% | body, all null |
|---|---:|---:|---:|---:|---:|---:|---:|
| float64 copy | 0.000 / 0.000 | 2.385 | 1.176 | 1.272 | 13.862 | 12.540 | 2.027 |
| int64 copy | 0.000 / 0.000 | 1.913 | 1.068 | 1.282 | 18.689 | 20.022 | 2.020 |
| float32 widen | 0.000 / 0.000 | 2.051 | 1.404 | 1.560 | 9.717 | 8.863 | 2.015 |
| date32 | 0.000 / 0.000 | 1.920 | 2.716 | 4.812 | 5.569 | 4.546 | 4.159 |
| timestamp[us] | 0.000 / 0.000 | 1.941 | 3.454 | 5.494 | 6.294 | 4.952 | 4.058 |
| dictionary, int32 index | 5.694 / 8.331 | 2.018 | 6.038 | 7.644 | 8.299 | 5.952 | 4.133 |

## 2026-11-10 — Arrow kernel speedups (e3099f2)

Same host and shapes. Unknown-count resolution moved from the size pass to
open: it now costs 0.129-0.191 ms there (dictionary 1.341 ms including index
validation), while every unknown size row is below the clock precision. The
1%-null numeric body rows are within about 2x of their null-free rows, and
the 50%-null rows within about 4x. The dictionary bounds check consults
validity only where a 64-lane word's range fails, so open does not depend
on the null density.

Results (ms):

| column | open, null-free / 1% | body, null-free | body, unknown | body, 1% | body, 50% | body, all null |
|---|---:|---:|---:|---:|---:|---:|
| float64 copy | 0.000 / 0.000 | 1.193 | 1.050 | 1.554 | 2.871 | 2.017 |
| int64 copy | 0.000 / 0.000 | 1.066 | 1.053 | 1.751 | 4.330 | 2.014 |
| float32 widen | 0.000 / 0.000 | 1.346 | 1.363 | 1.621 | 3.108 | 2.017 |
| date32 | 0.000 / 0.000 | 1.369 | 1.370 | 1.590 | 3.305 | 2.021 |
| timestamp[us] | 0.000 / 0.000 | 1.874 | 1.917 | 2.391 | 4.146 | 2.023 |
| dictionary, int32 index | 1.200 / 1.515 | 1.155 | 1.068 | 1.479 | 4.113 | 2.039 |

Status: unit + ext + integration + fuzz (100k runs per harness, fuzzer+UBSan)
green; interop corpus unchanged; export surface unchanged.

## 2026-11-10 — Arrow open and dense-null follow-up (e3099f2 + working tree)

Same host and shapes; before/after are same-session A/B runs (best of five
or six `bench_arrow` invocations each), so compare within this table rather
than against the absolute numbers above. The dictionary bounds check
reduces in the index's own type and checks masked batches 4096 lanes at a
time; unknown null counts resolve with plain word loads at a byte-aligned
offset; dense mixed validity words count their valid lanes' sentinels
directly and patch 4-byte lanes with a branchless select; the rebuilt
validity tail (multi-batch or sliced frames) clears nulls a validity word
at a time, measured by the new `arrow_frame` whole-frame row.

Results (ms, before → after):

| row | before | after |
|---|---:|---:|
| open, dictionary, null-free | 1.376 | 0.430 |
| open, dictionary, 1% / 50% null | 1.710 / 1.728 | 0.441 / 0.433 |
| open, unknown count (numeric rows) | 0.152 | 0.013 |
| body, float64 copy, 50% | 3.072 | 2.105 |
| body, int64 copy, 50% | 4.761 | 3.183 |
| body, float32 widen, 50% | 3.449 | 2.821 |
| body, date32, 50% | 3.465 | 2.859 |
| body, timestamp[us], 50% | 4.646 | 3.576 |
| body, dictionary, 50% | 4.607 | 3.635 |
| frame, float64, two sliced batches, 1% | 5.960 | 1.938 |
| frame, float64, two sliced batches, 50% | 9.069 | 2.624 |

Status: null-free, unknown, 1% and all-null body rows within run-to-run
noise (±5%). Unit + ext + integration + fuzz (100k runs per harness,
fuzzer+UBSan) green; export surface unchanged.

## 2026-11-10 — Arrow sentinel fill and validity rebuild follow-up (c6d4942)

Same host and shapes; same-session A/B (best of five `bench_arrow`
invocations before, ten after). Null-lane sentinel fills copy a replicated
64-byte block instead of storing per lane (the per-lane loop stayed scalar);
the rebuilt validity tail stores each batch's whole bytes directly — one
memcpy when the source is byte-congruent with the destination, shifted
words otherwise — instead of clearing nulls byte by byte; a 64-lane
validity load at a bit offset is one word load plus the spill byte; unknown
null counts take the plain word loads at any offset, after the head lanes
up to a byte boundary.

Results (ms, before → after):

| row | before | after |
|---|---:|---:|
| body, all-null, float64 / int64 / float32 / date32 / timestamp | 2.015 | 0.631 |
| body, all-null, dictionary | 2.017 | 0.393 |
| frame, float64, two sliced batches, 1% | 2.026 | 1.417 |
| frame, float64, two sliced batches, 50% | 2.765 | 2.093 |

Not in `bench_arrow` (one-off harness over the same 8M rows): validity
rebuild alone 0.681 → 0.019 (the frame row's shape) and 0.420 → 0.048
(offset-0 batches, source bit-shifted against the destination); unknown
count at bit offset 5, 0.447 → 0.013; float64 body, 1% random nulls at bit
offset 5, 1.985 → 1.581.

Tried and dropped: coalescing mixed validity words into one bounded convert
run (5-20% slower on most masked rows), and a branchless select for dense
8-byte lanes (random 50% nulls 7-13% faster, periodic 50% and random 10%
20% slower).

Status: all other rows within run-to-run noise (±5%). Unit + ext +
integration + fuzz (100k runs per harness, fuzzer+UBSan) green; unit
test_arrow also green under ASan+UBSan; export surface unchanged.

## 2026-11-13 — best-known refresh on 0.2.0 (6e55711)

A re-measure, no code change: ten runs of `bench_channel` and `bench_pool`
on the release commit, best per row against the table. The bests sit at
the edge of wide bands — the two NIL rows read 0.21 us in two runs of ten
each and 0.33 us typically, and `spill_fresh_1MiB` swings sixfold — so
read a regression against the bands below, not the table.

Results (min – max over the ten runs):

| row | band | previous best |
|---|---|---|
| `channel_roundtrip_NIL` | 0.21 – 0.38 us | 0.37 us |
| `channel_roundtrip_64B` | 0.37 – 0.42 us | 0.33 us |
| `channel_roundtrip_64KiB` | 4.29 – 4.92 us | 4.04 us |
| `channel_roundtrip_1MiB` | 50.1 – 55.4 us | 50.4 us |
| `channel_batch_64B` | 42.7 – 49.2 Mmsg/s | 52.8 Mmsg/s |
| `parker_wake` | 16.8 – 25.5 us | 16.7 us |
| `spill_fresh_1MiB` | 7.44 – 44.65 us | 10.70 us |
| `spill_recycle_1MiB` | 0.03 – 0.07 us | 0.03 us |
| `pool_submit_collect_NIL` | 0.21 – 0.46 us | 0.37 us |
| `pool_submit_collect_4KiB` | 0.79 – 1.21 us | 1.04 us |
| `pool_steal_w1` | 10.0M – 18.4M tasks/s | 10.3M tasks/s |
| `pool_steal_w2` | 10.3M – 12.5M tasks/s | 11.4M tasks/s |
| `pool_steal_w4` | 7.7M – 9.9M tasks/s | 7.7M tasks/s |

Best-known swaps: `channel_roundtrip_NIL` 0.37 -> 0.21,
`channel_roundtrip_1MiB` 50.4 -> 50.1, `spill_fresh_1MiB` 10.70 -> 7.44,
`pool_submit_collect_NIL` 0.37 -> 0.21, `pool_submit_collect_4KiB` 1.04 ->
0.79, `pool_steal_w1` / `w2` / `w4` 10.3M / 11.4M / 7.7M -> 18.4M / 12.5M /
9.9M. `bench_arrow` ran three times and is unchanged from its last entry.

## 2026-12-03 — preliminary snapshot, notify and create-order fixes

A/B isolation, log only: `90659b6` against the preliminary working tree.
Apple M4 Pro, clang 21, `-O2` without LTO, freshly built identical arms. The
focused rows use the existing C channel / pool benches with one raw result per
invocation. The first 20-pair NIL-channel run had a half-tick candidate median
difference; the independent 40-pair repeat below was exactly neutral, so there
is no repeatable regression and no best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `channel_roundtrip_NIL` (40-pair repeat) | 0.4167 us | 0.4167 us | 0.0000 (0.0417) us | 1.000 |
| `channel_roundtrip_64B` | 0.4167 us | 0.4583 us | 0.0000 (0.0833) us | 1.000 |
| `pool_submit_collect_NIL` | 0.2500 us | 0.2083 us | 0.0000 (0.0104) us | 1.000 |
| `pool_submit_collect_4KiB` | 0.8333 us | 0.7917 us | 0.0000 (0.0521) us | 1.000 |

Status: unit + ext + integration green; the create go-live and collected-slot
notify regressions are green on the fix and fail on `90659b6`.

## 2026-12-03 — bytes reads and notify announce fast path (234e73a + working tree)

A/B isolation: `234e73a` plus the new `bench_notify` against the final working
tree. Apple M4 Pro, Apple clang 21, `-O2` without LTO, freshly built identical
arms, 40 pairs per row. Single-task announce validates and stores in one pass;
batches retain their full preflight and one fence. Splitting announce from
withdrawal also removes the per-task direction branches, leaving the eight-task
control's median unchanged.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `pool_notify_announce_1` | 3.4180 ns | 2.9297 ns | -0.4883 (0.1628) ns | 0.850 |
| `pool_notify_announce_8` | 9.1146 ns | 9.1146 ns | -0.1628 (0.6510) ns | 0.982 |

Status: unit + ext + integration + tools + full bench green; clang-tidy has no
new findings in the changed files. Windows was not run locally.

## 2026-12-04 — Phase 1 release validation (9d74543 + working tree)

A/B isolation, log only: `9d74543` against the current working tree. Apple
M4 Pro, Apple clang 21, `-O2` without LTO, freshly built identical release
arms with no debug or test hooks. Twenty alternating AB/BA pairs per row, two
warmups per arm, with single-measurement harnesses over the built-in bytes
binding. Every paired difference sits within its spread. No best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `channel_NIL` | 0.3750 us | 0.3750 us | +0.0000 (0.0104) us | 1.000 |
| `channel_INLINE` | 0.4167 us | 0.4167 us | +0.0000 (0.0104) us | 1.000 |
| `channel_ARENA` | 4.6667 us | 4.7500 us | +0.1042 (0.3542) us | 1.022 |
| `channel_SHM_RAW` | 54.5625 us | 55.3750 us | +0.6042 (2.2396) us | 1.011 |
| `pool_tiny_shm_raw` | 0.7917 us | 0.7917 us | -0.0417 (0.0521) us | 0.950 |

Status: all five focused transport rows completed; no repeatable slowdown.

## 2026-12-04 — Memoized Arrow inline sizes (7ee2881 + working tree)

A/B isolation: `7ee2881` against the current working tree. Apple M4 Pro,
Apple clang 21, `-O2` without LTO, freshly built identical release arms with
no debug or test hooks. Twenty alternating AB/BA pairs, two warmups per arm.
Each measurement sizes and writes 1024 fresh 8192-row UTF-8 frames once.
Per-column size memoization removes the repeated string walk; the bounded
writing pass and short-capacity failure atomicity are unchanged.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `arrow_write_ix_string_8192` | 43.9945 ms | 33.4451 ms | -10.3542 (1.0510) ms | 0.764 |

Status: unit + ext + release + fuzz + amalgamation green; clang-tidy has no
new findings in the changed code. Windows was not run locally.

## 2026-12-06 — Inline Arrow automatic-root metadata (3cc3286 + working tree)

A/B isolation, log only: `3cc3286` against the Phase 4 working tree. Apple M4
Pro, Apple clang 21, `-O2` without LTO, freshly built identical release arms
with no debug or test hooks. Thirty alternating AB/BA pairs per row, three
warmups per arm. Each measurement sizes and exactly writes one four-column
frame with automatic root metadata; both arms produce byte-identical streams.
No best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `arrow_inline_auto_root_small` | 25.0233 ms | 23.5356 ms | -1.4973 (0.5422) ms | 0.940 |
| `arrow_inline_auto_root_medium` | 43.3539 ms | 40.9192 ms | -2.4233 (0.7812) ms | 0.944 |

Status: core unit + ext + integration + release + amalgamation gates green;
the small row writes 397 bytes and the medium row 16021 bytes per iteration.
Windows was not run locally.

## 2026-12-06 — Phase 5 typed domains and mechanical cleanup (bcf9361 + working tree)

A/B isolation, log only: `bcf9361` against the final Phase 5 working tree.
Apple M4 Pro, Apple clang 21, `-O2` without LTO, freshly built identical release
arms with no debug or test hooks. Thirty alternating AB/BA pairs per row, two
warmups per arm, using the existing single-measurement Arrow conversion benches.
These quiet-host confirmation rows supersede preliminary samples collected
while the final test suites were running. No best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `arrow_int64_copy` (ms) | 3.3990 | 3.4005 | +0.0110 (0.1423) | 1.003 |
| `arrow_timestamp_copy` (ms) | 2.4165 | 2.3465 | -0.0860 (0.0818) | 0.965 |

The int64 row is neutral, with 16 slower and 14 faster candidate pairs. The
timestamp row is faster in 26/30 pairs. No repeatable slowdown remains.

Status: unit + ext + integration + tools + release + export + corpus +
amalgamation gates and fixed-seed fuzz bursts green. Windows was not run locally.

## 2026-12-06 — Split verbatim Arrow copies (c380e43 + working tree)

A/B isolation, log only: `c380e43` against the split verbatim-copy arm.
Apple M4 Pro, Apple clang 21, `-O2` without LTO, freshly built identical release
arms with no debug or test hooks. Thirty alternating AB/BA pairs per row, three
warmups per arm. Each measurement is four whole-frame writes of 8,388,608 rows;
the dense-null confirmation uses eight. No best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `arrow_u64_verbatim_null50` (ms) | 2.1627 | 2.1444 | -0.0367 (0.0803) | 0.983 |
| `arrow_u64_verbatim_null50` confirmation (ms) | 2.1229 | 2.1093 | -0.0111 (0.0617) | 0.995 |
| `arrow_tsn_verbatim_null01` (ms) | 1.5547 | 1.5486 | +0.0034 (0.0390) | 1.002 |
| `arrow_u64_verbatim_valid` (ms) | 1.0144 | 1.0145 | -0.0027 (0.0329) | 0.997 |

The dense-null rows favor the candidate in 20/30 and 19/30 pairs; the sparse-
and null-free rows are neutral. Sentinel values and warning counts are
unchanged.

Status: unit + ext + integration + release + amalgamation gates green;
clang-tidy has no new findings. Windows was not run locally.

## 2026-12-07 — Inline Arrow remote atomic-tag claims (fc0fe4d + working tree)

A/B isolation, log only: `fc0fe4d` against the final working tree. Apple
M4 Pro, Apple clang 21, `-O2` without LTO, freshly built identical release
arms with no debug or test hooks. Thirty alternating AB/BA pairs per row,
three warmups per arm, five million remote registrations per measurement.
The shared inline atomic-tag predicate avoids the out-of-line type-size call
for NA-free claims and skips the claim's tag check for lazy/bitmap inputs.
Every output fixture is byte-identical between arms. No best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `arrow_remote_na_free` (ns/call) | 36.3568 | 36.2323 | -0.0712 (0.6118) | 0.998 |
| `arrow_remote_lazy` (ns/call) | 37.5604 | 37.2117 | -0.1896 (0.7274) | 0.995 |
| `arrow_remote_bitmap` (ns/call) | 46.5053 | 43.2993 | -1.2097 (2.7243) | 0.973 |

Independent 40-pair confirmations kept the NA-free control neutral and the
bitmap row neutral-to-faster; absolute levels shifted with host conditions,
so the paired differences are the evidence.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `arrow_remote_na_free` confirmation (ns/call) | 39.8560 | 39.8861 | +0.0028 (1.9342) | 1.00007 |
| `arrow_remote_bitmap` confirmation (ns/call) | 41.3392 | 41.0319 | -0.3065 (1.7707) | 0.992 |

The NA-free confirmation split 20/20 faster/slower. Reordering the two
existing predicate terms alone was dropped after its 40-pair NA-free control
regressed by 1.1%; moving the claim store ahead of `snprintf` also regressed
that control.

Status: unit + ext + integration + tools + release + export + amalgamation
gates and fixed-seed fuzz bursts green; clang-tidy has no findings at the
changed lines. Windows was not run locally.

## 2026-12-08 — Enforce view tail protection (308dca7 + working tree)

A/B isolation, log only: `308dca7` against the view-protection working tree.
Apple M4 Pro, Apple clang 21, `-O2` without LTO, freshly built identical release
arms with no debug or test hooks. Thirty alternating AB/BA pairs per row, three
warmups per arm, 20,000 direct view-open + unref + close cycles per measurement
on a valid MIZH region. No best-known update.

| row | baseline median | candidate median | paired difference median (IQR) | paired ratio median |
|---|---:|---:|---:|---:|
| `view_open_64KiB` (ns/open) | 2718.15 | 2712.90 | -7.23 (87.04) | 0.997 |
| `view_open_2MiB` (ns/open) | 3955.00 | 3937.13 | -20.67 (129.70) | 0.995 |

The candidate is faster in 16/30 and 19/30 pairs respectively; both rows are
neutral within the paired spread. No measurable regression from checking the
existing protection call's return value.

Status: unit + ext + integration + tools + release + amalgamation gates green;
clang-tidy has no findings at the changed lines. Mizu's full suite and
allocation/symbol gates and pymizu's release + debug-hook/release gates are
green. Windows was not run locally.
