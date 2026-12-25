# Changelog

All notable changes to libmizu are documented here.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).
Versions carry an ABI contract: a change to a preamble-gated struct or an
existing wire meaning bumps `MIZU_ABI_VERSION` in `include/mizu.h`, and the
soname tracks `MIZU_VERSION_MAJOR`. Capability-gated additions leave the ABI
unchanged.

## [Unreleased]

### Added

- Dense CPU tensors can cross in the MIZT region layout and the 0x14
  interchange leaf under `MIZU_CAP_MIZT` (bit 11), without changing the ABI.
  Tensor views support synchronized in-place writes; other layout views stay
  read-only.
- MIZL layouts can preserve shared references between leaves. Existing layouts
  remain readable. `MIZU_ABI_VERSION` advances to 2, so mixed-version peers
  fail at attach.
- Arrow `date64` columns now cross as `Date` when every non-null value is a
  whole day. Non-midnight values decline as `MIZU_ERRCAT_NOT_PORTABLE` without
  changing the wire format or ABI.
- `MIZU_CAP_LABELED_FACTOR` (bit 10) preserves names on factors without
  changing wire layouts or the ABI. Sends to peers without the capability
  decline rather than dropping the names.
- `MIZU_CAP_LABELED_STR` (bit 9) preserves labels on character vectors and
  matrices without changing wire layouts or the ABI. Sends to peers without
  the capability decline rather than dropping metadata.
- The binding-author API adds `MIZU_PYMIZU_BUNDLE_MAGIC` (`'Q'`) and
  `MIZU_PYMIZU_PICKLE_MAGIC` (`0x80`) for pymizu's protocol-5 bundles
  (form 0 only) and standard pickle payloads.
- `mizu_stage_bytes` (binding-author tier): reserve a writable INLINE,
  ARENA or SHM_RAW destination for a nonempty byte stream.
- `mizu_stage_spill_get_zc` (binding-author tier): get an SHM_VEC region and
  clear its reserved header band.
- `mizu_pool_submit_batch_abandon_wake` (binding-author tier): wake workers
  after a binding abandons a batch submit and keeps the accepted tasks.
- `mizu_arrow_open_lazy`, `mizu_arrow_validate` and `mizu_arrow_size_floor`
  (binding-author tier): open an Arrow frame without walking its string
  columns, so a column registered as a remote leaf is never walked.
- `mizu_arrow_write` (binding-author tier): write an Arrow frame's region
  layout into caller memory, for a region the binding creates outside a stage
  callback.
- Core test builds now enable file/line debug assertions through `MIZU_DEBUG`.
- A new human-readable ABI manifest checks wire layouts and constants against
  the v0.1.0 baseline. CI rejects changed or removed entries. Compatible
  additions require a reviewed compatibility record.
- The binding-author tier adds named MIZH/MIZS/MIZL field and directory
  offsets, MIZS geometry and MIZL entry macros, aux packing, task-stream peek
  offsets and kinds, and morsel CLAIM-word helpers. These additive source-level
  helpers are carried by the next ext-tier minor release: they add
  no exported symbols, change no wire bytes, and do not bump
  `MIZU_ABI_VERSION`. The new `mizu_entity`, `MIZU_TASK_RS_BITS`, and
  result-state width names stay in `mizu.h` because they describe its existing
  public channel and task/result-slot wire structures.
- `mizu.h` now provides stable names for additional wire constants, including
  states, flags, limits, and `NA_real_` bit patterns.
- The next ext-tier minor release adds names for existing constants and the
  `mizu_ix_runner_gen_pack` / `mizu_ix_runner_gen_unpack` helpers. Both helpers
  have C inline and exported forms.
- The next ext-tier minor release adds `mizu_arrow_dict_index` and
  `mizu_stream_is_r_private` inline helpers. It also adds named constants and
  types for morsel geometry, Arrow data, R serialization, and interchange
  attributes.
- Add `mizu_valid_kind()` to classify MIZH/MIZL validity pairs, with inline and
  exported binding-author forms.

### Changed

- Faster `mizu_pool_collect_any()` when any task has finished and
  `mizu_pool_collect_all()` when every task has finished.
- Faster `mizu_na_build()` validity bitmap construction.
- Faster Arrow conversion of numeric, temporal, boolean and dictionary columns
  on macOS.
- `mizu_shm_open_view()` and its flags form now fail when the payload tail
  cannot be made read-only, rather than returning a writable view.
- `mizu_pool_map_caps()` now includes a live-worker count, so map setup no
  longer needs a full pool snapshot.
- `mizu_channel_ready_set()` now clears the peer's bootstrap drop view after
  the peer consumes it.
- The binding-author recovery API is now `mizu_pool_exec_recovery_mark()`,
  `mizu_pool_exec_recovery_sink()` and `mizu_pool_exec_recovery_active()`.
  Nonlocal-exit recovery requires `MIZU_BINDING_EXEC_UNWIND` and outermost
  `catching = 0` execution. The binding must publish exactly one outcome before
  worker-loop reentry. Debug builds reject an unrecovered mark at reentry.
- Faster inline Arrow frame writes, especially for string and dictionary
  columns and wide frames.
- Faster Arrow validation and keeperless pool result publication.
- Faster `mizu_pool_submit()` and `mizu_result_publish()` for self-contained
  payloads.
- `mizu_morsel_lost`, `mizu_arrow_write_ix` and `mizu_arrow_write_ix_col`
  (binding-author tier) now validate their output capacities before writing.
- `mizu_arrow_col_utf8` (binding-author tier) also concatenates a null-free
  `large_utf8` column, narrowing its offsets, where it declined before.
- `mizu_arrow_root_blob` now also applies to `mizu_arrow_write_ix`, preserving
  custom frame metadata on inline writes. The whole-frame row limit is
  unchanged.
- Ordered-dictionary capability errors no longer recommend an
  ecosystem-specific cast.
- A batch submit wakes at most one idle worker per task: a short batch no
  longer wakes every idle worker in the pool, and no worker is woken twice
  for the same batch.
- Single-task `mizu_pool_task_notify()` announcements and built-in bytes
  payload reads have lower overhead.
- Release libraries no longer contain the deterministic pool-stop test hook
  or the test-only Arrow row-count helper. Test and release builds now use
  separate objects, while benchmarks remain release-only.
- Controlled Linux builds supply `_GNU_SOURCE` uniformly. The four-file
  amalgamation remains self-contained and still needs no consumer defines.
- Channel, pool, layout and interchange wire constants and struct offsets now
  have compile-time pins in both release and debug builds. Header readers and
  the Arrow writer use the same direct offset and geometry macros, with no new
  run-time checks or indirect calls on their hot paths.
- Mixing files from different four-file amalgamations now fails at compile
  time with a digest mismatch. `make test-amalgamation` checks deliberate stale
  mixtures as well as the public, header-inline and exported-ext consumers.

### Removed

- The next binding-author minor release removes `mizu_rng_jump` and
  `mizu_handle_spill_info`. Use `mizu_channel_info_get()` or
  `mizu_pool_dump_get()` to read spill information.

### Fixed

- `mizu_pool_help_once()` no longer leaves submitted work pending indefinitely
  when the helping worker dies and another worker remains alive.
- Channel, pool and morsel validators now reject oversized geometries
  consistently with creation.
- `mizu_arrow_col_info` now clears its output when rejecting an invalid
  column.
- `read_fn` now receives a stable header snapshot even if the peer changes
  the live slot while the payload is being read.
- `mizu_pool_task_notify()` rejects an already-collected task before
  announcing any task in the batch.
- A task cancelled with `mizu_pool_cancel()` or `mizu_pool_task_release()` now
  releases its payload at the next submit. Repeated cancels no longer
  accumulate payload regions.
- Completed tasks no longer retain payload memory when collection or
  task-handle destruction coincides with a submit.

## [0.2.0] - 2026-11-12

### Added

- `mizu_pool_collect_terminal` (binding-author tier): collect every
  terminal task in a set in one call, never parking.
- `mizu_arrow_open_vector` (binding-author tier): open a bare Arrow vector
  without applying the frame's automatic-row.names row limit.

- `mizu_arrow_col_validity` and `mizu_arrow_col_utf8` (binding-author
  tier): concatenate a chunked Arrow column's validity bitmap, and a
  null-free utf8 column's offsets and bytes, into a binding's own buffers.

### Changed

- Much faster conversions of large nullable Arrow columns.
- Faster conversions of large int32 and int64 Arrow columns.
- Faster first reads of large zero-copy views on Linux.
- Repeated sends of a payload larger than 64 MB no longer create a fresh
  shared-memory region per send.

### Fixed

- `mizu_pool_stop()` could wait an extra 50 ms after the last worker exited
  cleanly.
- An event-driven pool consumer could miss the wake for a task result
  published immediately after submission and wait indefinitely.

## [0.1.0] - 2026-11-04

### Added

First public release.

- Lock-free SPSC channels and work-stealing task pools over POSIX shared
  memory (Linux, macOS) and Win32 file mappings, behind a
  language-agnostic, FFI-safe C ABI: opaque handles, `mizu_status`
  terminal states, vectored collects, batch submit, and pool
  introspection. 64-bit platforms; Linux needs kernel >= 5.3.
- Crash-atomic wire formats: every cross-process claim is copy-then-CAS,
  so a peer dying mid-operation cannot wedge a queue, and a per-waiter
  parker protocol (futex / `__ulock` / WaitOnAddress) guarantees no lost
  wakeups.
- Process-liveness verdicts from a kernel-released exclusive lock per
  entity, with per-platform death listeners and an orphan reaper
  reclaiming dead creators' regions.
- Payload tiers from immediate values to spill regions and zero-copy
  layout regions (SHM_VEC) under a cross-process refcount, with
  churn-gated fallback to the copy tiers.
- A binding seam where the core moves opaque frames and never sees a
  language object: bindings register `stage` / `read` / `exec` / `check`
  / `park` / `sweep` / `drop` callbacks per handle, and staging is
  transactional. A built-in bytes binding ships as the reference
  consumer.
- A three-tier API: the stable `mizu.h`, the binding-author `mizu_ext.h`
  (dual-form header inlines plus exported symbols, pinned per minor
  release), and private internals.
- The cross-language wire contract, normative in DESIGN.md and pinned by
  a byte-exact golden corpus: per-handle identity words with append-only
  capability bits, the 'I' interchange stream, and the MIZH / MIZS /
  MIZL zero-copy layout formats.
- Cross-language pools: a neutral task stream with a bounded error
  envelope, task arguments by reference, and the morsel-claim map
  protocol (`mizu_morsel_*`) for self-scheduling runners.
- An Arrow C Data Interface → MIZL frame writer with dictionary,
  temporal and uint64-verbatim forms, fixed-width conversion kernels, an
  inline small-table form, and per-column writers a binding's own
  emitters can share.
- Named, edge-triggered notify endpoints for event-driven bindings,
  signaled at the publish checkpoint; close and peer death also signal.
- L'Ecuyer-CMRG (MRG32k3a) stream jumping for deterministic per-element
  map seeds.
- Distribution as a four-file amalgamation (`mizu.c` + `mizu.h` +
  `mizu_ext.h` + `mizu_ext.c`), `make install` with pkg-config, and a
  doxygen API reference.
