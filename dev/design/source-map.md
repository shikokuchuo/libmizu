# Source map

What each translation unit in `src/` owns, plus short summaries of two
contracts. `DESIGN.md` is the normative text for every protocol; keep this
file current in the same change that moves or renames what it describes.

## Translation units

Every TU is platform-guarded internally, so all sources compile on every
platform (a foreign platform's file is empty).

- Region layer (`shm.c`, `shm_rw.c`, `preamble.c`, `err_tls.c` — the
  magic-keyed view open and the idempotent, fallible `mizu_shm_view_rw` upgrade
  for cached tensor mappings; `err_tls.c` is the
  thread-local error slot for handle-free entry points and the per-thread
  shadow of every handle record (the handle error getters read the calling
  thread's own last record first); `shm.c` + `err_tls.c` + `mizu_attr.h`
  vendor as a region-layer unit, kept link-self-contained by
  `tests/unit/test_region_layer.c`; `mizu_attr.h` owns the shared cold
  annotation).
- Parker (`parker.c`).
- Liveness lock (`liveness.c`).
- Spill/ledger/zc machinery (`spill.c`).
- Channel transport (`channel.c` — separate TX/RX ring types with a read-only
  consumer arena view).
- Bytes binding (`bytes.c`).
- Pool transport (`pool.c` — full verb surface: vectored collects,
  introspection, map support, armed death watches, `mizu_pool_task_release`,
  `mizu_pool_submit_batch_fn`, `mizu_pool_submit_batch_abandon_wake`; the
  deferred-release masks — `rel_pending` per task-table slot and
  `force_pending` per worker slot, set by any thread with one fetch-or and
  drained by the producing thread at submit entry and the worker reap points —
  carry the collect family's releases under `MIZU_BINDING_SPLIT_WAITER`, every
  `mizu_pool_task_release`, every cancelled task's keeper (released once the
  slot is FREE or CANCEL with no claimant), and the controller's off-thread
  death-callback forces; terminal consumes set their release bit only after
  winning the terminal-to-FREE CAS, leaving either the drain or slot reuse to
  release the old keeper; the callback graph is type-confined to
  `pool_reap_view` (mapped
  geometry, parkers, liveness/reap state, notify and deferred verdicts only);
  the reap clears a dead worker's park announce; the result slot's state,
  claimant and incarnation are one tagged 64-bit word (`mizu_rs_hdr.state`)
  and every contended transition — the claim's PENDING → RUNNING, the publish,
  cancel, reap and collect — is one CAS carrying the sequence (the
  submitter-owned FREE → PENDING recommit is the one release store), so no
  stale claimant can touch a recommitted slot and a reaper's false DIED on a
  live claim is taken back by the claim CAS itself; the reap replays one wake
  unconditionally, the sink verbs re-read the sequence before staging,
  submitter-slot geometry is written ahead of LIVE, and `mizu_pool_leave` is
  idempotent with the claim verbs refusing a handle that has left —
  `live_self == 0`).
- The raw-tier staging reservation (`stage_raw.c` — `mizu_stage_raw` /
  `mizu_stage_raw_spill`).
- The map morsel-claim protocol (`morsel.c` — `mizu_morsel_*`).
- The MIZT tensor layout and stager (`tensor.c` — the checked descriptor
  geometry, `mizu_mizt_size` / `_write` / `_check`, the MIZL tensor leaf's
  validator `mizu_mizl_tensor`, and `mizu_tensor_begin` over one ZC
  checkout, committed by `mizu_stage_retain_zc`).
- The 'I' interchange cursor (`interop.c` — the validating pull cursor
  `mizu_ix_open` / `_next` / `_end`, ext tier, plus the exported-only
  task-stream decode shim `mizu_ixt_open` / `_want_code` / `_want_list` /
  `_want_dict`; the emit half is the `mizu_ix_put_*` dual-form helpers in
  `mizu_ext.h`, and the byte-shape helpers `mizu_ix_utf8_valid` /
  `mizu_ix_tag_of` / `mizu_ix_write_err` / `mizu_ix_skip` /
  `mizu_ix_attr_reserved` single-source the rules both bindings share; the
  dual-form `mizu_ix_runner_gen_pack` / `_unpack` pair preserves the full u32
  ordinal and generation).
- The notify endpoints (`notify.c` — `mizu_channel_notify_arm` / `_watch` /
  `_unwatch`, `mizu_pool_notify_arm` / `_watch` / `_unwatch`,
  `mizu_pool_task_notify`).
- The Arrow frame writer (`arrow.c` — the Arrow C Data Interface → MIZL
  writer: `mizu_arrow_open` / `_open_lazy` + `_validate` + `_size_floor` (the
  string walks deferred past the remote overrides) / `_remote` / `_root_blob`
  / `_tz` / `_size` / `_stage` / `_write` (the same layout into caller
  memory, no handle) / `_close` / `_col_info` plus the `mizu_cvt_*`
  conversion kernels, the inline small-table form `mizu_arrow_write_ix` /
  `_write_ix_col` (one complete 'I' stream off the Arrow buffers), the
  per-column ext writers `mizu_arrow_col_body` / `_col_blob`, the binding-side
  concats `mizu_arrow_col_validity` / `_col_utf8`, and the dual-form accessors
  `mizu_arrow_valid` / `mizu_arrow_str_at`; the ABI structs live in
  `mizu_ext.h` under the spec's two include guards. The writer borrows the
  caller's ArrowArray structs AND the batches pointer array — both must
  outlive the handle until `mizu_arrow_close`; region and inline sizes are
  lazy-memoized, with overrides invalidating the sizes they affect).
- `ext.c` (exported half of `mizu_ext.h`; excluded from the amalgamation,
  which already carries the inlines).
- `err.c` (handle-bound error recorders).
- `tune.c` (`mizu_tune` — glibc malloc thresholds, called by the binding at
  load; GLIBC_TUNABLES wins).
- Platform waiters: `wait_linux.c` (futex), `wait_macos.c` (`__ulock`),
  `wait_win32.c` (WaitOnAddress + named events).

## Performance notes

- The parker caches the self pid with an atfork reset.
- Channel/pool reads start from a per-handle read-ctx template.
- The error recorders are marked cold.
- On Linux, >= 2 MiB region mappings are extent-aligned (`mizu_mmap_aligned` —
  MADV_COLLAPSE's congruence gate) and creates are born huge on kernel >= 6.1
  (one fault per extent + MADV_COLLAPSE, MADV_POPULATE_WRITE as the failure
  fallback and over a non-extent tail).
- The free-list-insert collapse remains as the heal path for fallback-created
  regions. The spill free list scales for GC-batched recycling.
- On Linux, a spill pop miss with outstanding lent bytes past
  `MIZU_ZC_LENT_BUDGET` (256 MB) latches the handle's `churn` flag, degrading
  zc staging to the copy tiers until reclaims drop below the budget (a
  submit-time quota sweep lifts it on churned pool submitters).
- `mizu_channel_destroy` waits (bounded, verdict-gated) for the peer to drain
  our tx ring before teardown unlinks any payload region, so nothing in flight
  references a lent region at unlink.

## Cross-language wire contract

Normative text: the interchange codec section of `DESIGN.md`.

Each handle publishes an identity word (`MIZU_IDENT()` — language in bits 0-7
from the `MIZU_LANG_*` registry, reader capabilities in bits 32-63 from the
`MIZU_CAP_*` bits, a zero language byte rejected at create/attach/join;
getters `mizu_channel_peer_ident()` / `mizu_pool_worker_ident()`). A
capability bit names a byte layout: bits are append-only, never reassigned,
and adding one is explicitly no ABI bump — writers gate every gated emission
on the peer's bit (decline, never strip) and pre-cap readers fail loud. The
'I' interchange stream (`MIZU_INTEROP_MAGIC` 0x49) joins the first-byte codec
registry readers dispatch on; the err tag 0x11, task tag 0x12, ref leaf 0x13,
tensor leaf 0x14, MIZL remote leaf (directory tag 33) and MIZL tensor leaf
(directory tag 34) formats are normative
in DESIGN.md's interchange codec section, as are the MIZH/MIZS/MIZL/MIZT layout
headers (also documented in `mizu.h`) and the validity-as-data section semantics. The
outermost-MIZL shared-reference table locator and opaque record are normative
in the zero-copy views section; `mizu_mizl_table` owns their constant-time
bounds validation, while `mizu_mizl_check` and `mizu_mizl_elem` leave the
table unread.

## Notify endpoints

Normative text: the notify endpoints section of `DESIGN.md`.

Notify endpoints (`notify.c`) are edge-triggered named wakes (a filesystem
datagram socket under the liveness dir on POSIX, an auto-reset event on
Windows) signaled at the same already-fenced checkpoint where a publish tests
the parked announce: the notify bit rides a word the publish already loads
(the channel `parked` word, a `MIZU_WAIT_*` bitmask; the pool `waiter_slot`
with `MIZU_WS_NOTIFY`, coalesced per submitter through
`mizu_sub_slot.notify`), so the unarmed path is instruction-identical. Watches
are persistent pure-C callback registrations on the death-listener machinery
(no new thread); close and peer death also signal the endpoint, so an armed
consumer's drain surfaces CLOSED / PEER_GONE.
