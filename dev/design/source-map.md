# Source map

`DESIGN.md` owns every protocol. This note owns translation-unit responsibility and implementation boundaries. Update it when files or responsibilities move.

## Translation units

Every TU is platform-guarded internally. All sources compile on every platform. Foreign-platform files are empty.

- Region layer: `shm.c`, `shm_rw.c`, `preamble.c`, `err_tls.c`. It owns the magic-keyed view open and the idempotent, fallible `mizu_shm_view_rw` upgrade for cached tensor mappings.
  - `err_tls.c` owns the thread-local error slot for handle-free entry points and the per-thread shadow of each handle record. Handle error getters read the calling thread's last record first.
  - `shm.c`, `err_tls.c` and `mizu_attr.h` vendor as one link-self-contained unit, enforced by `tests/unit/test_region_layer.c`. `mizu_attr.h` owns the shared cold annotation.
- `parker.c`: parker.
- `liveness.c`: liveness lock.
- `spill.c`: spill, ledger and zero-copy machinery.
- `channel.c`: channel transport, separate TX/RX ring types and the read-only consumer arena view.
- `bytes.c`: bytes binding.
- `pool.c`: pool transport and its full verb surface: vectored collects, introspection, map support, armed death watches, `mizu_pool_task_release`, `mizu_pool_submit_batch_fn` and `mizu_pool_submit_batch_abandon_wake`. It owns the deferred-release masks, reap callback view and result-slot transitions described in `DESIGN.md`.
- `stage_raw.c`: raw-tier staging reservation through `mizu_stage_raw` and `mizu_stage_raw_spill`.
- `morsel.c`: map morsel-claim protocol (`mizu_morsel_*`).
- `tensor.c`: MIZT tensor layout and stager. Owns checked descriptor geometry, `mizu_mizt_size` / `_write` / `_check`, MIZL tensor-leaf validator `mizu_mizl_tensor`, and `mizu_tensor_begin` over one ZC checkout committed by `mizu_stage_retain_zc`.
- `interop.c`: 'I' interchange cursor. Owns the validating ext-tier pull cursor `mizu_ix_open` / `_next` / `_end` and the exported-only task-stream decode shim `mizu_ixt_open` / `_want_code` / `_want_list` / `_want_dict`.
  - `mizu_ix_put_*` dual-form helpers in `mizu_ext.h` own emission.
  - `mizu_ix_utf8_valid`, `mizu_ix_tag_of`, `mizu_ix_write_err`, `mizu_ix_skip` and `mizu_ix_attr_reserved` single-source rules shared by both bindings.
  - Dual-form `mizu_ix_runner_gen_pack` / `_unpack` preserves the full u32 ordinal and generation.
- `notify.c`: notify endpoints through `mizu_channel_notify_arm` / `_watch` / `_unwatch`, `mizu_pool_notify_arm` / `_watch` / `_unwatch` and `mizu_pool_task_notify`.
- `arrow.c`: Arrow C Data Interface → MIZL writer.
  - Owns `mizu_arrow_open` / `_open_lazy`, `_validate`, `_size_floor` (string walks deferred past remote overrides), `_remote`, `_root_blob`, `_tz`, `_size` and `_stage`. Also owns `_write` (the same layout in caller memory, no handle), `_close`, `_col_info` and `mizu_cvt_*` conversion kernels.
  - Owns inline small-table `mizu_arrow_write_ix` / `_write_ix_col` (one complete 'I' stream from Arrow buffers), per-column ext writers `mizu_arrow_col_body` / `_col_blob`, binding-side concats `mizu_arrow_col_validity` / `_col_utf8`, and dual-form accessors `mizu_arrow_valid` / `mizu_arrow_str_at`.
  - ABI structs live in `mizu_ext.h` under the spec's two include guards.
  - The caller's ArrowArray structs and batches pointer array must outlive the handle until `mizu_arrow_close`.
  - Region and inline sizes are lazy-memoized. Overrides invalidate the sizes they affect.
- `ext.c`: exported half of `mizu_ext.h`. Excluded from the amalgamation, which already carries the inlines.
- `err.c`: handle-bound error recorders.
- `tune.c`: `mizu_tune` sets glibc malloc thresholds at binding load. `GLIBC_TUNABLES` wins.
- Platform waiters: `wait_linux.c` (futex), `wait_macos.c` (`__ulock`), `wait_win32.c` (WaitOnAddress + named events).

## Performance notes

- The parker caches its pid with an atfork reset. Channel/pool reads start from a per-handle read-ctx template. Error recorders are cold.
- On Linux, `mizu_mmap_aligned` extent-aligns region mappings >= 2 MiB for MADV_COLLAPSE congruence. On kernel >= 6.1, creates use one fault per extent plus MADV_COLLAPSE. MADV_POPULATE_WRITE is the fallback and covers non-extent tails.
- Free-list-insert collapse heals fallback-created regions. The spill free list scales for GC-batched recycling.
- On Linux, a spill pop miss with outstanding lent bytes above `MIZU_ZC_LENT_BUDGET` (256 MB) latches the handle's `churn` flag. ZC staging uses copy tiers until reclaims drop below the budget. A submit-time quota sweep lifts churn on pool submitters.
- `mizu_channel_destroy` waits with a bounded, verdict-gated timeout for the peer to drain our TX ring before teardown unlinks payload regions. No in-flight payload can reference a lent region at unlink.

Protocol formats and state transitions, including the cross-language wire contract and notify endpoints, remain normative in `DESIGN.md`.
