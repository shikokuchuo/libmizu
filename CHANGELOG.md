# Changelog

All notable changes to libmizu are documented here.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).
Versions carry an ABI contract: a change to a preamble-gated struct or an
existing wire meaning bumps `MIZU_ABI_VERSION` in `include/mizu.h`, and the
soname tracks `MIZU_VERSION_MAJOR`. Capability-gated additions leave the ABI
unchanged.

## [Unreleased]

### ABI

- `MIZU_ABI_VERSION` advances to 2, so peers built against an earlier release
  fail at attach. Shared references in list layouts require it.

### Added

- Dense CPU tensors can cross between peers that advertise `MIZU_CAP_MIZT`,
  on their own, inside a list layout and inside an interchange stream. Tensor
  views can be written in place, with synchronization left to the caller;
  other layout views stay read-only.
- `MIZU_AUX_REF_HOME` (binding-author tier): a tensor sent on by reference
  keeps the type its latest sender held, not the type first sent.
- List layouts can preserve shared references between leaves. Existing layouts
  remain readable.
- Arrow `date64` columns now cross as `Date` when every non-null value is a
  whole day. Non-midnight values decline as `MIZU_ERRCAT_NOT_PORTABLE`.
- `MIZU_CAP_LABELED_FACTOR` preserves names on factors. Sends to peers
  without the capability decline rather than dropping the names.
- `MIZU_CAP_LABELED_STR` preserves labels on character vectors and matrices.
  Sends to peers without the capability decline rather than dropping
  metadata.
- `MIZU_PYMIZU_BUNDLE_MAGIC` and `MIZU_PYMIZU_PICKLE_MAGIC` (binding-author
  tier): first-byte tags for pymizu's pickle payloads.
- `mizu_shm_retain`: share one region mapping between several holders. Each
  holder closes the handle once, on any thread, and the last close unmaps it.
- `mizu_stage_bytes` (binding-author tier): reserve a writable destination
  for a nonempty byte stream.
- `mizu_stage_spill_get_zc` (binding-author tier): check out a region for a
  zero-copy layout.
- `mizu_pool_submit_batch_abandon_wake` (binding-author tier): wake workers
  after a binding abandons a batch submit and keeps the accepted tasks.
- `mizu_arrow_open_lazy`, `mizu_arrow_validate` and `mizu_arrow_size_floor`
  (binding-author tier): open an Arrow frame without walking its string
  columns.
- `mizu_arrow_write` (binding-author tier): write an Arrow frame's region
  layout into caller memory, for a region the binding creates outside a stage
  callback.
- `mizu_valid_kind`, `mizu_arrow_dict_index`, `mizu_stream_is_r_private`,
  `mizu_ix_runner_gen_pack` and `mizu_ix_runner_gen_unpack` (binding-author
  tier).
- The binding-author tier adds names for layout field offsets and geometry,
  aux packing, task-stream fields, morsel geometry, Arrow data and
  interchange attributes.
- `mizu.h` now provides stable names for additional wire constants, including
  states, flags, limits, and `NA_real_` bit patterns.

### Changed

- `mizu_stage_retain` and `mizu_stage_retain_zc` (binding-author tier) now
  return `mizu_status`. A retain that does not match the current checkout
  fails with `MIZU_ERR`.
- Faster `mizu_pool_collect_any()` when any task has finished and
  `mizu_pool_collect_all()` when every task has finished.
- Faster `mizu_na_build()` validity bitmap construction.
- Faster Arrow conversion of numeric, temporal, boolean and dictionary columns
  on macOS.
- `mizu_shm_open_view()` and its flags form now fail when the payload tail
  cannot be made read-only, rather than returning a writable view.
- `mizu_pool_map_caps()` now includes a live-worker count.
- `mizu_channel_ready_set()` now releases the peer's bootstrap drop once the
  peer has consumed it.
- The binding-author recovery API is now `mizu_pool_exec_recovery_mark()`,
  `mizu_pool_exec_recovery_sink()` and `mizu_pool_exec_recovery_active()`.
  Nonlocal-exit recovery requires `MIZU_BINDING_EXEC_UNWIND` and outermost
  `catching = 0` execution. The binding must publish exactly one outcome before
  worker-loop reentry.
- Faster inline Arrow frame writes, especially for string and dictionary
  columns and wide frames.
- Faster Arrow validation and pool result publication.
- Faster `mizu_pool_submit()` and `mizu_result_publish()` for self-contained
  payloads.
- `mizu_morsel_lost`, `mizu_arrow_write_ix` and `mizu_arrow_write_ix_col`
  (binding-author tier) now validate their output capacities before writing.
- `mizu_arrow_col_utf8` (binding-author tier) also concatenates a null-free
  `large_utf8` column, where it declined before.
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
- Release libraries no longer contain test-only hooks.
- Mixing files from different four-file amalgamations now fails at compile
  time.

### Removed

- `mizu_rng_jump` and `mizu_handle_spill_info` (binding-author tier). Use
  `mizu_channel_info_get()` or `mizu_pool_dump_get()` to read spill
  information.

### Fixed

- An event-driven consumer (`mizu_pool_notify_arm()`,
  `mizu_pool_task_notify()`) on an attached handle no longer waits
  indefinitely for its tasks when the pool's owner dies and no worker is left.
  The tasks are cancelled.
- `mizu_pool_worker_run()` and `mizu_pool_step()` now respond more reliably to
  an interrupt that arrives just after a task finishes, while the worker is
  going idle.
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
