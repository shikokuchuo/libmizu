/** \file mizu_ext.h
    \brief libmizu binding-author API (the unstable tier).

   The sanctioned surface for language bindings and the built-in bytes
   binding: the callback seam, the stager/read/publish services, and the
   promoted internals the first-party bindings (mizu for R, pymizu for
   Python) compile against.

   Tier policy: this header is version-pinned per minor release. Any
   declaration, struct layout, or macro here may change on a minor
   version bump, without deprecation, including after mizu.h's stable
   promise starts at 1.0. Consumers rebuild against each libmizu minor
   release (the first-party bindings vendor the sources at a pinned
   commit). mizu.h carries the stable-ABI promise; src/internal.h stays
   private. There is no third state: a symbol not here or in mizu.h is
   private.

   Conventions differ from mizu.h where the consumers differ: this tier
   is C-only binding surface, so macros are fine, and the hot accessors
   plus the small wire-format helpers ship in dual form (below). Every
   other operation is a real exported function (MIZU_API), so FFI
   consumers see the full tier.

   Dual-form fast paths (the CPython Py_INCREF pattern):
   mizu_parker_snapshot, mizu_zc_rc, mizu_zc_flags_, mizu_stage_bytes,
   mizu_stage_raw, the
   wire helpers (mizu_timeout_ms, mizu_store_na_real,
   mizu_aux_rawspill_pool, mizu_aux_shm_vec, mizu_aux_type, mizu_aux_hi,
   mizu_mizh_write, mizu_mizh_check, mizu_mizh_validity_set, mizu_valid_kind,
   mizu_mizs_geometry, mizu_mizs_check, mizu_mizl_check, mizu_mizl_elem,
   mizu_mizl_table, mizu_na_build, mizu_na_apply), the interchange byte-shape
   helpers
   (mizu_ix_utf8_valid, mizu_ix_tag_of, mizu_ix_attr_reserved,
   mizu_ix_write_err) and emit helpers (mizu_ix_put_*), the runner generation
   pack pair (mizu_ix_runner_gen_pack, mizu_ix_runner_gen_unpack), and the Arrow
   accessors (mizu_arrow_valid, mizu_arrow_str_at) ship as
   `static inline` here AND as same-named exported functions (src/ext.c).
   A C TU inlines its own copy at zero cost, while an FFI binds the
   exported symbol. This is legal C: internal and external linkage of the
   same name in different TUs do not clash; taking the address in an
   ordinary TU yields the local inline's address, which is harmless (the
   accessors are pure offset math over the wire-format offsets). A TU
   defining the exported forms defines MIZU_EXT_NO_INLINES before including
   this header: a static inline and an extern definition of one name
   cannot coexist in a TU. Single-sourcing: both forms delegate to the same
   static-inline implementation helpers below. */

#ifndef MIZU_EXT_H
#define MIZU_EXT_H

#include <math.h>
#include <string.h>

#include "mizu.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Some static inlines below go unused in some TUs; the amalgamation
   folds this header into the single mizu.c TU, where they would trip
   -Wunused-function (header inlines are exempt only in a real header). */
#if defined(__GNUC__) || defined(__clang__)
#  define MIZU_EXT_INLINE static inline __attribute__((unused))
#else
#  define MIZU_EXT_INLINE static inline
#endif

/** The dual-form inlines touch atomics; spell the acquire load per
   language (mizu.h's MIZU_ATOMIC gives C++ consumers std::atomic). */
#ifdef __cplusplus
#  define MIZU_EXT_LOAD_ACQ(p) \
     std::atomic_load_explicit((p), std::memory_order_acquire)
#else
#  define MIZU_EXT_LOAD_ACQ(p) \
     atomic_load_explicit((p), memory_order_acquire)
#endif

// Binding-tier constants ---------------------------------------------------------

#ifdef _WIN32
#  define MIZU_PREFIX_LITERAL "Local\\mizu_"
#else
#  define MIZU_PREFIX_LITERAL "/mizu_"
#endif

#define MIZU_ALIGN64(x) (((x) + 63) & ~(size_t) 63)

MIZU_STATIC_ASSERT(MIZU_ALIGN64(1) == 64 && MIZU_ALIGN64(64) == 64 &&
                   MIZU_ALIGN64(65) == 128,
                   "the 64-byte section round-up keeps its boundary geometry");

/** Staging-policy floors for a binding's stage_fn (the core applies them
   in mizu_stage_raw): SHM_VEC escalates only past max(inline budget,
   MIZU_ZC_FLOOR); the channel's raw floor is higher (the arena copy has
   no region machinery to amortize) and lifts entirely under the churn
   signal. Bindings pick their own. */
#define MIZU_ZC_FLOOR     ((size_t) 32768)
#define MIZU_ZC_FLOOR_RAW ((size_t) (256 << 10))

MIZU_STATIC_ASSERT(MIZU_ZC_FLOOR < MIZU_ZC_FLOOR_RAW,
                   "the channel raw floor exceeds the general zc floor");

/** The core's consumer SHM_RAW mapping cache size; a binding sizes its
   own view cache to match. */
#define MIZU_OPEN_CACHE_MAX  16

MIZU_STATIC_ASSERT(MIZU_OPEN_CACHE_MAX == 16,
                   "binding view caches share the core cache bound");

/** Minimum pool entry / result-slot size. */
#define MIZU_POOL_SLOT_MIN 128u

/** The self-describing stream dispatch byte: payload byte 0 of an INLINE
   frame, where an R native stream carries 'B'/'X'/'A'. The core is
   codec-agnostic; DESIGN.md's codec registry owns every allocation.
   'R' here and MIZU_DROP_R share the letter: both denote an R-binding
   payload, in disjoint contexts. */
#define MIZU_CODEC_MAGIC 0x52u   /**< 'R' */
#define MIZU_PYMIZU_CODEC_MAGIC 0x50u   /**< 'P' */
#define MIZU_PYMIZU_BUNDLE_MAGIC 0x51u  /**< 'Q': pymizu self-contained
   protocol-5 pickle bundle (form 0 only) */
#define MIZU_PYMIZU_PICKLE_MAGIC 0x80u  /**< pickle PROTO opcode;
   the next byte is the protocol version (>= 2) */
#define MIZU_INTEROP_MAGIC 0x49u   /**< 'I': the interchange stream (DESIGN.md's
   Interchange codec section) */
#define MIZU_RSER_MAGIC_B 0x42u  /**< R native binary serialization: 'B' */
#define MIZU_RSER_MAGIC_X 0x58u  /**< R XDR serialization: 'X' */
#define MIZU_RSER_MAGIC_A 0x41u  /**< R ASCII serialization: 'A' */

MIZU_STATIC_ASSERT(MIZU_CODEC_MAGIC == 0x52u &&
                   MIZU_PYMIZU_CODEC_MAGIC == 0x50u &&
                   MIZU_PYMIZU_BUNDLE_MAGIC == 0x51u &&
                   MIZU_PYMIZU_PICKLE_MAGIC == 0x80u &&
                   MIZU_INTEROP_MAGIC == 0x49u &&
                   MIZU_RSER_MAGIC_B == 0x42u && MIZU_RSER_MAGIC_X == 0x58u &&
                   MIZU_RSER_MAGIC_A == 0x41u,
                   "the first-byte codec registry keeps its allocated magics");

/** Whether a payload's first byte identifies R's native serialization rather
   than one of the registered mizu interchange or compact-codec streams. */
MIZU_EXT_INLINE int mizu_stream_is_r_private(uint8_t b) {
  return b == MIZU_RSER_MAGIC_B || b == MIZU_RSER_MAGIC_X ||
         b == MIZU_RSER_MAGIC_A;
}

// Language and capability registries ----------------------------------------------

/** The language registry: the identity word's byte 0, the pool's worker
   identity word, and each binding's handle-level peer_lang. Append-only:
   a value, once shipped, is never reassigned (the byte is
   equality-compared, so a reassignment fails behaviorally, as false join
   rejections across mixed builds). 0 is "none" (no peer attached yet, a
   pool no worker has joined) and never a stored binding identity: a
   binding whose identity word has a zero language byte is rejected at
   create, attach and join. */
#define MIZU_LANG_NONE   0u
#define MIZU_LANG_BYTES  1u   /**< the core's bytes binding and test bindings */
#define MIZU_LANG_R      2u
#define MIZU_LANG_PYTHON 3u

MIZU_STATIC_ASSERT(MIZU_LANG_NONE == 0 && MIZU_LANG_BYTES == 1 &&
                   MIZU_LANG_R == 2 && MIZU_LANG_PYTHON == 3,
                   "language identifiers keep their registry values");

/** Reader capabilities: a 32-bit mask, one bit per layout or format
   extension a reader implements beyond the baseline (MIZH atomic and
   INT64 views, 'I' format 0x01 as specified in DESIGN.md's Interchange
   codec section). Readers ignore bits they do not know rather than
   rejecting them; absent means unsupported, and a writer stages a layout
   or tag only for a peer that sets its bit. A bit names a byte layout, not a
   feature: an incompatible change to a gated layout, tag or shape
   allocates a new bit and retires the old, which is never reassigned.
   Features that always land together in every binding share a bit. */
#define MIZU_CAP_MIZS  (1u << 0)   /**< reads MIZS string layouts */
#define MIZU_CAP_ATTRS (1u << 1)   /**< reads an 'I' attribute blob on a
   layout root or MIZL leaf */
#define MIZU_CAP_MIZL  (1u << 2)   /**< wraps a generic MIZL tree as views */
#define MIZU_CAP_TASKREF (1u << 3) /**< reads 0x13 ref leaves: task
   arguments by reference (task streams and the map descriptor, which
   shares the value grammar) */
#define MIZU_CAP_MIZL_REF (1u << 4) /**< reads MIZL remote leaves —
   directory tag 33 */
#define MIZU_CAP_MIZL_TSN (1u << 5) /**< reads MIZL INT64 leaves carrying
   a tscale attribute — verbatim nanosecond timestamps and durations */
#define MIZU_CAP_MIZL_U64V (1u << 6) /**< reads MIZL INT64 leaves carrying
   a u64 attribute — verbatim uint64 frame columns */
#define MIZU_CAP_LABELED (1u << 7)  /**< reads the labeled attribute
   shapes: a 1-D names vector, a dim + dimnames array (the table class
   included), and the extended frame dict (a class vector ending
   "data.frame" plus extra attributes) */
#define MIZU_CAP_ORDERED (1u << 8)  /**< reads ordered factors: the
   factor attr shape whose class is the two-element strv
   c("ordered", "factor") — on the 'I' inline form, the layout attribute
   blob, and an Arrow frame's dictionary column */
#define MIZU_CAP_LABELED_STR (1u << 9) /**< reads labeled string attr
   shapes: a strv with names, dim, or dim + dimnames — on the 'I' inline
   form and a layout attribute blob */
#define MIZU_CAP_LABELED_FACTOR (1u << 10) /**< reads named factors: the
   factor attr shape with an added names strv of the value's length — on
   the 'I' inline form and a layout attribute blob */
#define MIZU_CAP_MIZT (1u << 11) /**< reads MIZT tensor regions, 0x14
   tensor leaves and MIZL tensor leaves (directory tag 34) */

/** The identity word: the language in bits 0-7, the 32-bit capability mask
   in bits 32-63, bits 8-31 reserved: written zero and ignored by readers
   (a negotiation word, so a later field needs no reader taught to skip
   it). The pool word's exact-match join compares the whole word. */
#define MIZU_IDENT(lang, caps) \
  ((uint64_t) (uint8_t) (lang) | ((uint64_t) (uint32_t) (caps) << 32))
#define MIZU_IDENT_LANG(w) ((uint8_t) (w))
#define MIZU_IDENT_CAPS(w) ((uint32_t) ((uint64_t) (w) >> 32))

MIZU_STATIC_ASSERT(MIZU_CAP_MIZS == 1u && MIZU_CAP_ATTRS == 2u &&
                   MIZU_CAP_MIZL == 4u,
                   "the original capability bits keep their wire values");
MIZU_STATIC_ASSERT(MIZU_IDENT(2, 5) == (UINT64_C(2) | (UINT64_C(5) << 32)) &&
                   MIZU_IDENT_LANG(MIZU_IDENT(2, 5)) == 2 &&
                   MIZU_IDENT_CAPS(MIZU_IDENT(2, 5)) == 5,
                   "the identity word packs language low and capabilities high");

// Handle views -------------------------------------------------------------------

/** Generic handle view for the stager services; the core passes the
   handle a binding's callbacks were registered with. Never constructed
   by bindings; the struct definition stays private (src/internal.h). */
typedef struct mizu_handle_s mizu_handle;
/** Valid only during an exec callback. The struct definition is below
   (the ERR-envelope frame buffer is binding surface). */
typedef struct mizu_result_sink_s mizu_result_sink;

/** Handle-kind discriminator. The staging services are kind-specific:
   mizu_stage_arena_alloc / mizu_stage_reap are channel-only. */
enum { MIZU_HTYPE_CHANNEL = 1, MIZU_HTYPE_POOL = 2 };

/** Handle queries standing in for field access into the private handle
   struct. kind returns MIZU_HTYPE_*. churn reads the spill-churn signal
   (raised on Linux only: a spill pop missed with lent regions
   outstanding; cleared when a ledger sweep or force-reclaim returns one).
   While set, a stager falls back to the copy tiers. The churn read is
   an extern call: gate it behind the payload's size check so it runs
   only for payloads already proven large. Producer free-list and ledger
   counts come from the per-kind public snapshots mizu_channel_info_get /
   mizu_pool_dump_get. */
MIZU_API int mizu_handle_kind(const mizu_handle *);
MIZU_API int mizu_handle_churn(const mizu_handle *);
/** Deterministic read-only test support: the tx-keeper count on a channel
   handle (the reap gate's own count, so side-effect free). -1 for a pool
   handle (its keepers live on both sides of every queue; no one count). */
MIZU_API int64_t mizu_handle_keep_out(const mizu_handle *);

// The binding seam ---------------------------------------------------------------

/** The core never sees a language object. A binding registers these
   callbacks at create/attach/join; the core copies them into the handle,
   so a hot-path call is one load + a predicted indirect branch.

   stage: frame obj as (hdr, payload), with payload capacity inline_max.
     Spill/arena/retain through the mizu_stage_* services on the handle. ctx
     is the handle's binding.ctx. Returns 0 on success, nonzero on
     staging failure (the verb fails as MIZU_ERR / MIZU_ERRCAT_STAGE). May
     also not return (a binding's longjmp):
     staging is transactional: the core mutates no shared state before
     stage returns, a mid-stage arena chunk is FIFO-reclaimed like any
     other, and an uncommitted region checkout or pin rolls back at the
     next verb entry or at destroy. An abandoned stage leaves the handle
     consistent.
   read: produce the binding's object for a received frame; the return
     value goes to the verb's caller, opaque to the core. May also not
     return (a binding's longjmp): invocation points leave the handle
     consistent and nothing consumed. payload is
     always a dereferenceable byte range: the transport resolves its
     arena-referencing kinds (ARENA, channel RAWSPILL) to their byte
     range before the call, bounds-checked against the arena, passing
     the validated capacity as limit (inline_max for slot-resident
     frames). The kinds are NOT rewritten. For a pool collect,
     ctx->outcome carries the result's terminal state (MIZU_RS_OK/ERR
     with a payload frame; MIZU_RS_CANCEL/DIED/LOST without one; read_fn
     builds the binding's error object for every non-OK outcome). A vanished
     out-of-line region: mizu_read_region sets ctx->gone and read_fn
     propagates by returning NULL. A NULL return consumes nothing unless
     the read first set ctx->flags |= MIZU_READ_CONSUME, in which case the
     transport consumes exactly as on success (channel: the head advance
     and its batched publication; pool OK/ERR: the FREE transition, the
     task-keeper drop, and the producer-keeper wake) while the verb
     still returns MIZU_ERR. Use for foreign or corrupt payloads that
     must not wedge the ring behind an unreadable slot: the binding
     carries its specific message in its own state (the core records no
     generic error for a consumed read), and a retried read sees the
     next slot. The consume decision sits with the binding on a single
     receive and on a batch's first message; past that the core defers
     it: a mid-batch read failure ends the batch with MIZU_OK and the
     consumed prefix, and the next receive reproduces the failure and
     decides.
   exec: pool workers only. Runs one claimed task frame and publishes
     through the sink. ctx is a read ctx on the handle (outcome
     MIZU_RS_OK): decode reads ride it (mizu_read_region, ctx->gone), and
     the binding ctx remains reachable as ctx->binding_ctx. Must not
     abandon without MIZU_BINDING_EXEC_UNWIND: the binding catches every
     task condition into the sink; an escape degrades to worker death plus
     the reaper verdict (the hard-crash semantics, never the path for an
     ordinary task error). Under that capability only, an outermost
     catching = 0 invocation may abandon to the binding's outer worker-loop
     handler, which recovers and publishes the result sink exactly once
     before worker-loop reentry. catching marks a reentrant invocation
     (nested-collect help, nested submit's inline execute): contain task
     conditions there instead of letting them unwind through the worker
     loop, including under the capability. Returns 0 on success; nonzero is
     infrastructure failure and takes the worker down (MIZU_EXIT_ERROR).
   check: interrupt/cancel poll, invoked from core wait/work loops at
     abandon-safe points only (no shared-state mutation in progress, no
     cleanup pending), once per spin/park iteration. Return 0 to
     continue, nonzero to abandon: the verb unwinds as MIZU_ERR with
     MIZU_ERRCAT_INTERRUPTED, consuming nothing (a recv interrupted
     mid-wait has claimed no slot; a collect interrupted while parked
     has consumed no result). The hook may also not return (a binding's
     longjmp): invocation points are chosen so an abandoned wait leaves
     the handle consistent. Verb-calling thread only, never death-watch
     or reaper threads. NULL for plain-C consumers: the poll skips at
     one load + a predicted branch.
   park: around-park hook, bracketing each bounded park (after the
     parker's announce, around the sleep only, never around shared-state
     mutation): `entering` is nonzero before the sleep, zero after the
     wake. For runtimes with a global lock: a Python worker holds the
     GIL through collect (nested-collect help reenters exec_fn); this
     hook drops it for each bounded sleep so other threads in the worker
     process run while the worker parks. Verb-calling thread only. NULL
     for runtimes without a global lock, plain-C consumers, and
     submitter handles (which release around the whole verb instead).
   sweep: idle hook, invoked when a pool worker goes idle or departs
     (the core's keeper-table sweep points): drop binding-side caches.
     NULL for bindings without per-handle caches.
   drop: pin-release hook, invoked when a retained staging entry is
     released: at the consumer-done points (collect, slot reuse, the
     submit after a cancel, the worker keeper sweep), on a cancelled
     publish, on a staging rollback, and at handle teardown. `pin` is
     the opaque token the stager registered with mizu_stage_pin. Fires
     only on the thread running the producing verbs (submit, the worker
     loop): under MIZU_BINDING_SPLIT_WAITER a collect's release is
     handed to that thread and fires at its next submit or reap point,
     never on the collecting thread. NULL when the binding never pins.
   ctx: opaque to the core.
   flags: MIZU_BINDING_* bits; an unknown bit fails create/attach/join.
     MIZU_BINDING_SPLIT_WAITER declares that this handle's collect family
     may run on a thread other than its submit family's (mizu.h, Handle
     threading): the collect verbs then touch no producer-owned state
     (the spill free list, the lent-region ledger, the pin drops) and
     hand each release to the producing thread through a per-slot mask,
     drained at its next submit; a worker handle's halves are one thread
     by construction, so the flag is inert there. Without it the two
     halves must share a thread, and every release runs at the collect.
     The two halves sleep on the submitter's one parker, and the pool's
     wakes of that parker reach both (mizu_unpark_all); every other
     parker keeps the single-waiter wake-one. Death-watch fires and
     Windows's auto-reset event wake one, so a wake meant for the other
     half costs that half at most its bounded park (the interrupt-check
     bound) before it re-checks. The error record is per thread either
     way (mizu.h, Error access): each thread reads its own last record on
     the handle.
     MIZU_BINDING_EXEC_UNWIND permits a pool worker's outermost catching = 0
     exec_fn to abandon for mizu_pool_exec_recovery_sink() recovery. The
     core saves that execution's identity only under this flag; the mark and
     sink verbs are inert without it. Nested catching != 0 execution keeps
     the ordinary containment contract. */

typedef int (*mizu_stage_fn)(void *obj, mizu_slot_hdr *hdr,
                            uint8_t *payload, uint32_t inline_max,
                            mizu_handle *, void *ctx);

/** read_fn flags (ctx->flags, zero at each read's start): CONSUME makes a
   NULL return consume the slot exactly as on success while the verb
   still returns MIZU_ERR (the foreign/corrupt-payload contract; see the
   seam comment above). The flag is honoured on a single receive and on a
   batch's first message only; past that the core defers the consume
   decision to the next receive. */
#define MIZU_READ_CONSUME 1u

typedef struct mizu_read_ctx_s {
  uint32_t size;        /**< core-set: sizeof the struct it knows */
  int32_t outcome;      /**< pool: mizu_rs_status of the result (channel:
   MIZU_RS_OK) */
  int32_t gone;         /**< set by mizu_read_region on a vanished region;
   read_fn propagates by returning NULL */
  int32_t died_slot;    /**< MIZU_RS_DIED: the claimant worker slot (-1) */
  int64_t died_pid;     /**< MIZU_RS_DIED: its pid (0 when unknown) */
  mizu_handle *handle;   /**< the reading handle */
  void   *binding_ctx;  /**< the handle's binding.ctx */
  uint32_t flags;       /**< binding-set MIZU_READ_*; zero on entry */
  void   *reserved[4];  /**< zero; future growth without a soname bump */
} mizu_read_ctx;

/** Materialize one frame. The header is the core's stable snapshot of the
   peer-writable slot, shared with the transport's own validation. It is
   valid only for this call; do not retain it. A worker's exec_fn instead
   receives its own claim-stable scratch header, outside this snapshot
   contract. */
typedef void *(*mizu_read_fn)(const mizu_slot_hdr *, const uint8_t *payload,
                             size_t limit, mizu_read_ctx *);

typedef int (*mizu_exec_fn)(const mizu_slot_hdr *hdr, const uint8_t *payload,
                           size_t limit, mizu_result_sink *, int catching,
                           mizu_read_ctx *ctx);
typedef int (*mizu_check_fn)(void *ctx);
typedef void (*mizu_park_fn)(void *ctx, int entering);
typedef void (*mizu_sweep_fn)(void *ctx);
typedef void (*mizu_drop_fn)(void *ctx, void *pin);

typedef struct mizu_binding_s {
  uint32_t     size;    /**< sizeof(mizu_binding); set with mizu_binding_init
      and checked at create/attach/join */
  mizu_stage_fn stage;
  mizu_read_fn  read;
  mizu_exec_fn  exec;    /**< pool workers only; NULL on submitter handles */
  mizu_check_fn check;   /**< interrupt poll; NULL for plain-C consumers */
  mizu_park_fn  park;    /**< around-park lock release; usually NULL */
  mizu_sweep_fn sweep;   /**< idle cache drop; usually NULL */
  mizu_drop_fn  drop;    /**< pin release; NULL when the binding never pins */
  void        *ctx;     /**< opaque to the core */
  uint64_t     ident;   /**< MIZU_IDENT word; a zero language byte is
   rejected at create, attach and join */
  uint32_t     flags;   /**< MIZU_BINDING_* bits (the seam comment above);
   zero from mizu_binding_init */
} mizu_binding;

/** mizu_binding.flags: SPLIT_WAITER permits the collect family on a second
   thread; EXEC_UNWIND permits outermost pool exec recovery (the seam comment
   above). Other bits are reserved; a set one fails create/attach/join. */
#define MIZU_BINDING_SPLIT_WAITER 1u
#define MIZU_BINDING_EXEC_UNWIND  2u
#define MIZU_BINDING_FLAGS_ALL \
  (MIZU_BINDING_SPLIT_WAITER | MIZU_BINDING_EXEC_UNWIND)

/** Zero and size-stamp a binding struct. Call before filling the fn pointers. */
MIZU_API void mizu_binding_init(mizu_binding *);

/** The identity words (the language registry above). Each channel side
   publishes its binding's ident in its entity block: the host at create,
   the peer at attach before ready_set. mizu_channel_peer_ident reads the
   other side's word through the mapping (0 until the peer attaches: a
   host knows its peer's identity once ready_wait returns). A pool's
   first worker join CASes its word into the pool header (an exact match
   joins, a differing word fails), and mizu_pool_worker_ident reads that
   word through the mapping (0 until the first join; never reset for the
   pool's lifetime). */
MIZU_API uint64_t mizu_channel_peer_ident(const mizu_channel *);
MIZU_API uint64_t mizu_pool_worker_ident(const mizu_pool *);

/** Core services for a stager (per handle), valid only during a stage_fn
   call. Staging is single-threaded per handle role, so at most one
   checkout is in flight per handle:
   - arena_alloc: reserve n bytes in the channel's spill arena; *off
     receives the chunk offset for the frame's aux. NULL when
     full/disabled. The arena base stays core-private.
   - spill_get: check out a region of at least n bytes, recycled from
     the free list or created fresh. Uncommitted until retained (below)
     and the frame publishes: rolls back to the free list at the next
     verb entry or at destroy, so a mid-stage abandon never leaks.
   - spill_get_zc: the SHM_VEC checkout, with the same lifetime and rollback
     contract. Requires n >= MIZU_HEADER_SIZE in every build, returning
     MIZU_ERR with *out NULL and no checkout otherwise. On success, the whole
     reserved header band [MIZU_ZC_REFCOUNT_OFF, MIZU_HEADER_SIZE) is zeroed
     exactly once, before the layout write and retain_zc's producer-loan
     store. Staged layout writers use this instead of clearing the band
     themselves; generic SHM_RAW/RAWSPILL checkouts stay untouched.
   - retain / retain_zc: commit the checkout's kind: SPILL surrenders
     to the free list at the consumer-done release point; ZC runs the
     zero-copy refcount protocol (the producer-loan store happens here)
     and lends to the ledger while views are outstanding. `region` must
     be the current, not-yet-retained checkout; retain exactly once per
     checkout. Anything else returns MIZU_ERR and changes nothing, so the
     checkout rolls back: a stager that runs binding code between the
     checkout and the retain checks the status and publishes nothing on
     MIZU_ERR.
   - pin: attach an opaque token to the staging entry, handed to the
     drop hook at the entry's release (a binding pins the staged object,
     whose serialized stream may carry hook-emitted identifiers).
   - reap: the channel's pre-spill consumer-done reap, so a checkout
     sees the freshest surrenders. A no-op on pool handles.
   - rollback: discard the uncommitted checkout (the region rejoins the
     free list, a pin drops through the binding's hook), for a binding
     that abandons a stage after a retain and re-stages within the same
     stage_fn call; a fresh spill_get would otherwise orphan the
     abandoned region by overwriting the checkout. */
MIZU_API void *mizu_stage_arena_alloc(mizu_handle *, size_t n, uint64_t *off);
MIZU_API mizu_status mizu_stage_spill_get(mizu_handle *, size_t n,
                                       mizu_shm **out);
MIZU_API mizu_status mizu_stage_spill_get_zc(mizu_handle *, size_t n,
                                          mizu_shm **out);
MIZU_API mizu_status mizu_stage_retain(mizu_handle *, mizu_shm *region);
MIZU_API mizu_status mizu_stage_retain_zc(mizu_handle *, mizu_shm *region);
MIZU_API void mizu_stage_pin(mizu_handle *, void *pin);
MIZU_API void mizu_stage_reap(mizu_handle *);
MIZU_API void mizu_stage_rollback(mizu_handle *);

/** Byte-stream reservation (stage_bytes.c), valid only during stage_fn:
   reserve n > 0 bytes on the INLINE / ARENA / SHM_RAW tiers and return the
   writable destination with hdr stamped. The caller writes exactly n bytes
   directly (there is no writer callback) and verifies its own write count.
   NULL records a core error and leaves hdr and payload unchanged; an arena
   miss that proceeds to spill is not a failure. No new reservation or retain
   stands after a failure. A short write or nonlocal exit follows the binding's
   ordinary stage rollback and publishes nothing.
   n <= inline_max -> INLINE (len = n, neutral aux = 0, destination = payload).
   Otherwise a channel arena hit -> ARENA (len = 0, aux = chunk offset,
     payload = the exact length as u64, destination = the chunk).
   Otherwise, after the pre-spill reap -> SHM_RAW (len = region-name length,
     aux = exact n rather than the region's capacity, payload = region name,
     ordinary SPILL retain, destination = the region base).
   INLINE aux becomes MIZU_AUX_F_KEEPERLESS only after the caller's complete
   write establishes a self-contained stream, never for a reference-bearing
   one. Empty / NIL policy, pins, error translation and write-mismatch handling
   stay binding-side. Dual form (see the banner): the inline stamps the INLINE
   fast path and calls the exported slow path for zero or past-inline n. */
MIZU_API void *mizu_stage_bytes_spill(mizu_handle *, size_t n,
                                    mizu_slot_hdr *, uint8_t *payload,
                                    uint32_t inline_max);
MIZU_EXT_INLINE void *mizu_ext_stage_bytes_impl(mizu_handle *h, size_t n,
                                               mizu_slot_hdr *hdr,
                                               uint8_t *payload,
                                               uint32_t inline_max) {
  if (n != 0 && n <= (size_t) inline_max) {
    hdr->kind = MIZU_KIND_INLINE;
    hdr->len = (uint32_t) n;
    hdr->aux = 0;
    return payload;
  }
  return mizu_stage_bytes_spill(h, n, hdr, payload, inline_max);
}
#ifdef MIZU_EXT_NO_INLINES
MIZU_API void *mizu_stage_bytes(mizu_handle *, size_t n, mizu_slot_hdr *,
                              uint8_t *payload, uint32_t inline_max);
#else
MIZU_EXT_INLINE void *mizu_stage_bytes(mizu_handle *h, size_t n,
                                     mizu_slot_hdr *hdr, uint8_t *payload,
                                     uint32_t inline_max) {
  return mizu_ext_stage_bytes_impl(h, n, hdr, payload, inline_max);
}
#endif

/** Raw-tier reservation (stage_raw.c), valid only during stage_fn: choose
   the tier for n bare bytes of wire_type and return the destination with
   hdr stamped; the caller memcpys n bytes into it. NULL hands the object
   to the binding's serialized tiers (a reservation failure degrades, never
   errors). Policy:
   n <= inline_max → RAWVEC inline (aux = wire_type).
   channel: arena RAWSPILL (aux = wire_type, payload = chunk offset) when
     n <= MIZU_ZC_FLOOR_RAW or under churn; else flat SHM_VEC (MIZH header +
     retain_zc, aux = wire_type | exact used bytes << 8, payload = region
     name) when n >= max(inline_max, MIZU_ZC_FLOOR) and no churn, reaping
     before the checkout; an arena retry on region failure; else NULL.
   pool: flat SHM_VEC on the same zc gate; else a RAWSPILL region (aux =
     wire_type | name_len << 8, payload = name; n <= UINT32_MAX); else NULL.
   Bare bytes carry no identifier, so nothing is pinned. Eligibility probes
   (which objects are raw), STR1/NIL/REF, and the string/list-tree SHM_VEC
   layouts stay binding-side. Dual form (see the banner): the inline stamps
   the RAWVEC fast path and falls through to the exported slow path. */
MIZU_API void *mizu_stage_raw_spill(mizu_handle *, uint64_t n, int wire_type,
                                  mizu_slot_hdr *, uint8_t *payload,
                                  uint32_t inline_max);
MIZU_EXT_INLINE void *mizu_ext_stage_raw_impl(mizu_handle *h, uint64_t n,
                                             int wire_type, mizu_slot_hdr *hdr,
                                             uint8_t *payload,
                                             uint32_t inline_max) {
  if (n <= (uint64_t) inline_max) {
    hdr->kind = MIZU_KIND_RAWVEC;
    hdr->len = (uint32_t) n;
    hdr->aux = (uint64_t) (uint32_t) wire_type;
    return payload;
  }
  return mizu_stage_raw_spill(h, n, wire_type, hdr, payload, inline_max);
}
#ifdef MIZU_EXT_NO_INLINES
MIZU_API void *mizu_stage_raw(mizu_handle *, uint64_t n, int wire_type,
                            mizu_slot_hdr *, uint8_t *payload,
                            uint32_t inline_max);
#else
MIZU_EXT_INLINE void *mizu_stage_raw(mizu_handle *h, uint64_t n, int wire_type,
                                   mizu_slot_hdr *hdr, uint8_t *payload,
                                   uint32_t inline_max) {
  return mizu_ext_stage_raw_impl(h, n, wire_type, hdr, payload, inline_max);
}
#endif

/** Read-side service, invoked through the read_ctx handed to read_fn: a
   borrowed consumer mapping for a SHM_RAW-class payload name, from the
   handle's open cache (open/fstat/mmap on a miss, LRU-evicted). The
   mapping is cache-owned: copy the payload out before consumer-done. On
   a vanished region, sets ctx->gone and returns NULL; read_fn
   propagates by returning NULL. View tiers do not use it: their
   mappings are binding-owned (mizu_shm_open_view), pinned by the view. */
MIZU_API mizu_shm *mizu_read_region(mizu_read_ctx *, const uint8_t *name,
                                 uint32_t len);

/** Result publish, valid during exec and on the one-shot recovered sink
   after an unwind-capable exec abandons. publish stages value through the
   worker handle's stage_fn and publishes MIZU_RS_OK. A result past the
   inline budget spills to a region whose consumer is the submitter, so
   a large result never has to fit the slot. publish_err publishes
   MIZU_RS_ERR: when inline_n != 0 the binding has already framed the
   flattened envelope INLINE in the sink's frame buffer (a self-contained
   stream pins nothing); otherwise the flattened object rides the tiered
   stage (the tiny-slot fallback). The ERR envelope is INLINE-framed by
   construction wherever a classed condition fits the slot, so the
   publish cannot fail: a task error fails the task, never the worker.
   publish_lost is the status-only terminal (MIZU_RS_LOST) for a task
   whose out-of-line payload vanished with its enqueuer: it carries no
   death verdict on the claiming worker, so the collect side neither
   force-reclaims the claimant's lent regions nor builds a claimant
   record: the task never runs anywhere, and the drain continues
   in this thief. The publish pair return 1 when
   the publish CAS won, 0 when a cancel beat it, and -1 on infrastructure
   failure (recorded on the handle; the worker cannot continue). */
MIZU_API int mizu_result_publish(mizu_result_sink *, void *value);
MIZU_API int mizu_result_publish_err(mizu_result_sink *, void *flattened,
                                   uint32_t inline_n);
#ifdef MIZU_TEST_HOOKS
MIZU_API int mizu_pool_rk_test_fail_set(int on);
#endif
MIZU_API void mizu_result_publish_lost(mizu_result_sink *);

// The built-in bytes binding -----------------------------------------------------

/** A byte buffer. Send: the consumer fills {data, len} and passes its
   address as the verb's obj. Recv: the binding returns a malloc'd
   mizu_bytes (data rides the same allocation); release with
   mizu_bytes_free (an export rather than a documented free(), so a
   shared-library build never crosses allocator domains). Fixed layout,
   never extended. */
typedef struct mizu_bytes_s {
  void *data;
  size_t len;
} mizu_bytes;

/** Fill `binding` with the bytes binding: stage/read only; exec, check,
   park, sweep, drop are NULL (a bytes handle is a channel peer or a pool
   submitter, never a worker). Stage rides the INLINE/ARENA/SHM_RAW tiers
   exactly as a serialize stream does; read copies out before
   consumer-done. The copy tiers of a foreign peer (RAWVEC/RAWSPILL/STR1)
   read as their bare bytes; the view tiers (SHM_VEC/REF) fail the read,
   since they are binding-owned. Pool collects surface non-OK
   outcomes only as the verb's mizu_status; the binding builds no error
   object. This is the FFI zero-callback path, the reference stager for
   binding authors, and the C test tiers' stager. */
MIZU_API void mizu_binding_bytes(mizu_binding *);
MIZU_API void mizu_bytes_free(mizu_bytes *);

// The region handle struct ---------------------------------------------------------

/** The public opaque type in mizu.h; defined here for bindings (the
   core's control-region mappings embed one in the handle structs).
   Layout-pinned per minor release like the rest of this tier: any field
   addition or reorder forces a binding rebuild. addr/size/name are
   borrowed reads, valid until close. */
struct mizu_shm_s {
  void *addr;
  size_t size;
  char name[MIZU_NAME_MAX];
  uint8_t name_len;
  unsigned int pid;            /**< creator PID: fork guard (POSIX only) */
  uint8_t collapsed;           /**< Linux: whole 2 MiB extents of addr are
                                    huge (set by a successful MADV_COLLAPSE;
                                    one-way latch — a shared mapping's folios
                                    are never split by mizu) */
  uint8_t view_rw;             /**< view-opened mapping's tail is writable;
                                    sticky across cached region reuse */
  MIZU_ATOMIC(uint32_t) refs;  /**< holders of this process's mapping; heap
                                    handles only (mizu_shm_retain) */
#ifdef _WIN32
  void *handle;
#endif
};

// Dense tensors (MIZT) ------------------------------------------------------------

/** DLPack's stable numeric dtype and device vocabularies, vendored without a
   dlpack.h dependency. MIZT v1 admits scalar CPU values of the dtypes checked
   by mizu_mizt_check. */
typedef enum mizu_dl_dtype_code_e {
  MIZU_DL_INT = 0,
  MIZU_DL_UINT = 1,
  MIZU_DL_FLOAT = 2,
  MIZU_DL_BFLOAT = 4,
  MIZU_DL_COMPLEX = 5,
  MIZU_DL_BOOL = 6
} mizu_dl_dtype_code;

typedef enum mizu_dl_device_type_e {
  MIZU_DL_CPU = 1,
  MIZU_DL_CUDA = 2
} mizu_dl_device_type;

MIZU_STATIC_ASSERT(MIZU_DL_INT == 0 && MIZU_DL_UINT == 1 &&
                   MIZU_DL_FLOAT == 2 && MIZU_DL_BFLOAT == 4 &&
                   MIZU_DL_COMPLEX == 5 && MIZU_DL_BOOL == 6 &&
                   MIZU_DL_CPU == 1 && MIZU_DL_CUDA == 2,
                   "DLPack vocabulary keeps its stable numeric values");

/** The most dimensions an MIZT layout carries. */
#define MIZU_TENSOR_NDIM_MAX 64u

/** The producer home hint: it guides the consumer's home choice, never
   transport admission. */
typedef enum mizu_tensor_home_e {
  MIZU_TENSOR_HOME_NONE = 0,
  MIZU_TENSOR_HOME_TORCH = 1,
  MIZU_TENSOR_HOME_NUMPY = 2
} mizu_tensor_home;

MIZU_STATIC_ASSERT(MIZU_TENSOR_HOME_NONE == 0 && MIZU_TENSOR_HOME_TORCH == 1 &&
                   MIZU_TENSOR_HOME_NUMPY == 2,
                   "tensor home hints keep their wire values");

/** A tensor description for the MIZT writer. strides == NULL selects the
   C-contiguous values. The writer derives the strided span from the shape,
   strides and dtype. home is a mizu_tensor_home. */
typedef struct mizu_tensor_desc_s {
  uint8_t code, bits;
  uint16_t lanes;
  int32_t device_type, device_id;
  uint32_t ndim;
  uint32_t flags;
  uint8_t home;
  const int64_t *shape;
  const int64_t *strides;
} mizu_tensor_desc;

/** Validated MIZT geometry with aligned, owned shape and stride arrays. data
   may be unaligned for the stream carrier. total can be smaller than the input
   size: a spill region is a size class, not an exact fit. */
typedef struct mizu_mizt_geom_s {
  uint8_t code, bits;
  uint16_t lanes;
  int32_t device_type, device_id;
  uint32_t ndim, flags;
  uint8_t home, contig;
  int64_t shape[MIZU_TENSOR_NDIM_MAX], strides[MIZU_TENSOR_NDIM_MAX];
  const uint8_t *data;
  int64_t numel;
  int64_t data_bytes;
  size_t total;
} mizu_mizt_geom;

/** Return the exact MIZT layout size, or 0 for an invalid descriptor or
   overflow; on success a non-NULL data_bytes receives the strided span and a
   non-NULL numel the element count.
   mizu_mizt_write validates before writing, emits the header and arrays, and
   returns the data pointer (NULL on rejection); the caller fills exactly the
   span there. mizu_mizt_check returns 0 / -1, writes *out on success alone,
   and accepts bytes past the layout's total. All wire accesses are
   memcpy-based. */
MIZU_API size_t mizu_mizt_size(const mizu_tensor_desc *, int64_t *data_bytes,
                               int64_t *numel);
MIZU_API void *mizu_mizt_write(void *dst, const mizu_tensor_desc *);
MIZU_API int mizu_mizt_check(const void *base, size_t size, mizu_mizt_geom *out);

/** Region-carrier staging: capability and churn gates, one ZC checkout, the
   layout write and a SHM_VEC stamp. begin returns the uncommitted checkout
   and its data destination; the binding fills the span and commits with
   mizu_stage_retain_zc, checking its status. A mid-stage failure uses
   mizu_stage_rollback. */
MIZU_API mizu_status mizu_tensor_begin(mizu_handle *, const mizu_tensor_desc *,
                                      uint32_t peer_caps, mizu_slot_hdr *hdr,
                                      unsigned char *payload, mizu_shm **shm,
                                      void **data);

// Parker (wait_*.c) ---------------------------------------------------------------

/** One parker per waiting entity: a 32-bit monotonic epoch word in the
   shared region plus, on Windows only, one named auto-reset event (the
   epoch compare is not atomic with the sleep there). Park sites follow
   snapshot -> announce -> re-check -> sleep-bounded; any unpark that
   observes the announcement bumps the epoch after the snapshot, so the
   sleep returns immediately. Spurious wakes are absorbed by the caller's
   re-check. This handshake is the sole guarantee against lost wakeups;
   no watchdog sits behind it. */

typedef struct mizu_parker_s {
  MIZU_ATOMIC(uint32_t) *epoch;   /**< in the shared region */
#ifdef _WIN32
  void *event;                   /**< named auto-reset event handle */
#endif
} mizu_parker;

typedef enum mizu_park_result_e { MIZU_PARK_WOKEN = 0, MIZU_PARK_TIMEOUT,
                                 MIZU_PARK_INTR } mizu_park_result;

/** region_name/entity name the Windows event ("<region>.pk.<entity>"),
   created by the region's host (create = 1) and opened by name by
   attachers; unused on POSIX. Returns 0 on success. */
MIZU_API int mizu_parker_attach(mizu_parker *pk, MIZU_ATOMIC(uint32_t) *epoch,
                              const char *region_name, int entity,
                              int create);
MIZU_API void mizu_parker_detach(mizu_parker *pk);

/** Sleeps while the epoch still equals snapshot, up to timeout_ms
   (0 = poll: never sleeps; < 0 = indefinite. On POSIX an untimed wait
   would silently restart under SA_RESTART and swallow an interrupt until
   the next genuine wake, so indefinite parks are internally bounded and
   rely on directed unparks). Returns MIZU_PARK_*. */
MIZU_API int mizu_park(mizu_parker *pk, uint32_t snapshot, long timeout_ms);
MIZU_API void mizu_unpark(mizu_parker *pk);
/** The split-waiter form: wakes every sleeper on the epoch word. Only the
   submitter parker of a MIZU_BINDING_SPLIT_WAITER pool binding can have
   two (its submit and collect halves); every other parker has one waiter
   by contract and takes mizu_unpark, whose directed handoff is the
   cheaper wake where the platform distinguishes them (XNU). On Windows
   the auto-reset event wakes one in both forms. */
MIZU_API void mizu_unpark_all(mizu_parker *pk);

MIZU_EXT_INLINE uint32_t mizu_ext_parker_snapshot_impl(const mizu_parker *pk) {
  return MIZU_EXT_LOAD_ACQ(pk->epoch);
}
#ifdef MIZU_EXT_NO_INLINES
MIZU_API uint32_t mizu_parker_snapshot(const mizu_parker *pk);
#else
/** The park handshake's first step (dual form; see the banner). */
MIZU_EXT_INLINE uint32_t mizu_parker_snapshot(const mizu_parker *pk) {
  return mizu_ext_parker_snapshot_impl(pk);
}
#endif

// Death watch (wait_linux.c / wait_macos.c / wait_win32.c) ------------------------

/** Translates a watched pid's exit into *flag = 1 plus a directed unpark
   of pk (optional, copied). A pid already dead fires immediately. The
   flag target and the parker's epoch word / event must stay valid until
   mizu_death_watch_stop returns: stop synchronizes with any in-flight
   callback, so after it returns nothing touches them. Detection is a
   wake trigger only: the liveness lock decides, and pid-reuse races are
   absorbed there. Callback threading: the core's own reap watch
   (internal start2) fires on OS listener threads; start's flag store +
   unpark is the whole contract here. */

typedef struct mizu_death_watch_s mizu_death_watch;

MIZU_API mizu_death_watch *mizu_death_watch_start(long pid,
                                               MIZU_ATOMIC(int) *flag,
                                               const mizu_parker *pk);
MIZU_API void mizu_death_watch_stop(mizu_death_watch *w);

/** Library-unload teardown; joins the Linux epoll thread (no-op
   elsewhere: macOS dispatch sources and Windows thread-pool waits are
   per-watch). */
MIZU_API void mizu_death_listener_teardown(void);

// Notify endpoints (notify.c; the watches ride the wait_*.c listener machinery) ---

/** Event-driven wakes for a binding's async integration: an armed
   consumer owns a named, pollable endpoint (on POSIX a bound filesystem
   datagram socket under the liveness dir, which is /dev/shm on Linux, so
   the endpoint shares the regions' visibility scope exactly; on Windows
   an auto-reset named event); the publisher
   signals it at the same fenced checkpoint where it tests the parked
   announce, so the arm/re-check discipline is the parker protocol
   transplanted. The arm is edge-triggered: the publisher clears the bit
   as it signals (one signal per idle-to-data transition, never one per
   publish), and spurious or stale signals are absorbed by the consumer's
   drain-and-recheck. The unarmed publish path is unchanged: the notify
   bit rides the word the publish already loads and tests.
   An endpoint is created lazily at the first arm or watch and lives
   until the handle's destroy; a graceful destroy unlinks the socket
   path, a hard kill leaves it for the peer's survivor cleanup, which
   unlinks it with the dead side's .live.* files (unlink-before-bind
   absorbs any residue; the reaper's exact region grammar never touches
   suffixed names).
   arm on a MIZU_FLAG_SPIN channel fails MIZU_ERR: the spin publish path
   skips the wake checkpoint by design.
   The watch registers a persistent pure-C callback on the endpoint: it
   may run on any thread and its targets must stay valid until unwatch
   (or destroy) returns; stop synchronizes with an in-flight callback.
   The channel watch also chains the peer's death watch onto the
   same callback, and the close paths signal the endpoint alongside the
   parker unpark, so an armed consumer's drain also surfaces CLOSED and
   PEER_GONE, not only publishes. The pool watch chains the owner's
   death the same way: a worker death is failed into result publishes by
   the reaper, which reach the armed submitter through the ordinary
   waiter_slot path, but an owner lost together with all its workers has
   nobody left to broadcast. Once the owner's death is known, an arm or an
   announce (on != 0) cancels the pool's outstanding tasks before it
   returns, or leaves that to the participant already doing so, whose
   cancels signal the announces: the caller's re-check or the next wake
   finds every task published before that cancel terminal. A submit racing
   the cancel can publish after it, and that task may never settle.
   mizu_channel_notify_arm(on != 0) sets MIZU_WAIT_NOTIFY in the side's
   parked word and reports in *avail_out (may be NULL) whether a
   zero-timeout recv would not time out: data in the ring, or the
   terminal verdict (closed, peer gone). The caller drains what is
   already there synchronously, then stays armed. The stale-datagram
   drop runs once per arm cycle, at the handle's disarmed -> armed
   transition; a re-arm never drains (under a standing arm a clear word
   is a publish's signal in flight, left for the watch) and re-stores
   the announce a publish cleared. on == 0 disarms and ends the cycle.
   mizu_pool_notify_arm is the submitter-half arm (the coalescing word),
   with the same cycle discipline; mizu_pool_task_notify announces
   (on != 0) or withdraws (on == 0) the MIZU_WS_NOTIFY gate on each
   task's result slot. An announce validates every handle, including that
   its slot has not already been collected, before announcing any: an
   invalid later handle leaves the whole array unannounced. Announce before
   arming the word, then re-check the tasks' terminal states (the sync scan
   resolves whatever was already published). Under a standing arm cycle a
   caller may skip the re-arm
   and issue the seq_cst fence itself: the announce -> re-check pairing
   needs only the fence, and a publish that cleared the word has its
   signal in flight, whose drain re-arms. Withdrawing restores -1 on
   slots still holding this submitter's announce; a publish racing it at
   worst sends one absorbed signal or skips a wake nobody waits on. Both
   pool verbs need a handle with a claimed submitter slot.
   Arm-family calls (arm, task_notify, watch, unwatch) on one handle are
   externally synchronized: a binding's main thread or its global lock.
   The arm-cycle flag and the endpoint's lazy create rely on it. */
MIZU_API mizu_status mizu_channel_notify_arm(mizu_channel *, int on,
                                          int *avail_out);
MIZU_API mizu_status mizu_channel_notify_watch(mizu_channel *,
                                            void (*cb)(void *), void *ctx);
MIZU_API mizu_status mizu_channel_notify_unwatch(mizu_channel *);

/** The consumer's published-not-yet-consumed message count: one acquire
   load on a local-cache miss, otherwise the cached tail. Only this
   consumer shrinks the count, so a caller sizing a receive buffer from
   it never over-allocates on a producer's later publish. Total: a NULL,
   released or inherited (forked) handle answers 0. Exported only (the
   ring locals are internal). */
MIZU_API size_t mizu_channel_avail(mizu_channel *);
MIZU_API mizu_status mizu_pool_notify_arm(mizu_pool *, int on);
MIZU_API mizu_status mizu_pool_notify_watch(mizu_pool *,
                                         void (*cb)(void *), void *ctx);
MIZU_API mizu_status mizu_pool_notify_unwatch(mizu_pool *);
MIZU_API mizu_status mizu_pool_task_notify(mizu_pool *, const mizu_task *,
                                        size_t n, int on);

// Batch collect (pool.c) ----------------------------------------------------------

/** The event-driven drain's batch collect: mizu_pool_collect's claim half
   over a task set, never parking, the per-task checks (handle, submitter
   slot, deferred drain, owner-death probe) hoisted to once per batch.
   values_out is fully written: values_out[i] receives each terminal
   task's outcome (owned, as collect's), or NULL for a live slot (a
   take-back to RUNNING included); *count_out the number collected. The
   first item whose collect fails ends the batch: MIZU_ERR with the
   failure on the handle, *fail_out the item's index, *count_out the
   consumed prefix; items past it are unprobed, their entries NULL. The
   caller surfaces the failure from the handle record or its binding
   state and resumes past the item; a failure the read hook did not
   consume leaves the slot terminal for that later collect. count_out
   and fail_out may be NULL. n == 0 is MIZU_OK with count 0.
   Same threading discipline as mizu_pool_collect. */
MIZU_API mizu_status mizu_pool_collect_terminal(mizu_pool *,
                                             const mizu_task *, size_t n,
                                             void **values_out,
                                             size_t *count_out,
                                             size_t *fail_out);

// Liveness lock (liveness.c) ---------------------------------------------------

/** Exclusive flock (POSIX) / LockFileEx (Windows) held for a process's
   entire lifetime and released by the kernel on any exit path.
   fd-scoped, not PID-scoped: pid reuse cannot fake "alive". A probe is a
   non-blocking acquire on the fd kept from open: ACQUIRED means the
   previous holder is dead (and the caller now holds the lock,
   serializing survivor cleanup); HELD means alive. */

typedef enum mizu_live_probe_e { MIZU_LIVE_ACQUIRED = 0,
                                MIZU_LIVE_HELD = 1 } mizu_live_probe;

/** Directory for liveness lock files: the MIZU_LIVENESS_DIR override
   (read-through, checked every call) else a per-platform default
   resolved once: /dev/shm on Linux, the per-user temp dir on macOS and
   Windows. NULL if unresolvable. Only region creators call this;
   participants read the embedded copy. */
MIZU_API const char *mizu_live_dir(void);

MIZU_API int mizu_live_open(const char *path, intptr_t *out);
MIZU_API int mizu_live_try(intptr_t h);
MIZU_API void mizu_live_close(intptr_t h);

// Preamble (preamble.c) ----------------------------------------------------------

/** Host writes at create, immutable thereafter; the peer validates before
   any shared atomic is read or written. validate returns NULL and fills
   *out on success, else a static error message. The pool header check
   (magic + version) lives in the pool attach path, not here. */
MIZU_API void mizu_preamble_write(void *region, const mizu_preamble *p);
MIZU_API const char *mizu_preamble_validate(const void *region,
                                          size_t region_size,
                                          mizu_preamble *out);

// Map support (pool.c; a binding's map rides these) ---------------------------------

/** The opaque pool-signal trio a map runner loads relaxed once per batch
   transition: the help_wanted doorbell, the pool's shared shutdown word,
   and the handle's process-local listener-written owner_dead flag.
   Borrowed; the binding's map dereferences the words and stays
   pool-layout-free. */
typedef struct mizu_pool_sig_s {
  MIZU_ATOMIC(uint32_t) *help_wanted;
  MIZU_ATOMIC(uint32_t) *shutdown;
  MIZU_ATOMIC(int)      *owner_dead;
} mizu_pool_sig;

/** A malloc'd copy of the signal trio (the caller frees). NULL on
   failure. */
MIZU_API mizu_pool_sig *mizu_pool_signals(mizu_pool *);
/** One doorbell help beat (claims a map runner and re-homes it onto the
   helper's own deque) and the test-harness injection pull. help_once
   returns 1 when it claimed, 0 when not, -1 on an exec_fn
   infrastructure failure (recorded on the handle). */
MIZU_API int mizu_pool_help_once(mizu_pool *);
MIZU_API int mizu_pool_deque_pull(mizu_pool *, uint32_t n);
/** A map's batch-sizing inputs: claims the worker's nested-submitter slot
   when unclaimed (as a first nested submit does), then reports the
   caller's FREE result slots, the injection cap, the entry inline
   budget, and the live-worker count. Only this process allocates from its
   own subrange, so the FREE count can only grow under it. Returns -1 on a
   claim failure (the handle error slot holds it). */
MIZU_API int mizu_pool_map_caps(mizu_pool *, uint32_t *free_rs,
                              uint32_t *inj_cap, uint32_t *inline_entry,
                              uint32_t *live_workers);
/** The map runner's submit: mizu_pool_submit plus the entry flags
   (MIZU_ENTRY_RUNNER marks a map's join ticket, which a doorbell help
   beat re-homes onto the helper's own deque instead of executing). */
MIZU_API mizu_status mizu_pool_submit_flags(mizu_pool *, void *task_obj,
                                         uint16_t flags, mizu_task *out,
                                         double timeout_ms);
/** The batch submit's protocol wake, for a binding that abandons
   mizu_pool_submit_batch_fn mid-burst (a longjmp out of the supply,
   stage_fn or trace hook) and keeps the `done` handles already accepted
   instead of releasing them: the abandon skips the core's own wake after
   the last publish, and without it a worker that lost the park race can
   stay parked on those tasks. One parked-mask sweep, waking at most a
   worker per accepted task. A NULL, released or non-submitter handle
   is a no-op; never fails, never allocates. Not needed after a normal
   return. */
MIZU_API void mizu_pool_submit_batch_abandon_wake(mizu_pool *, size_t done);

// Map morsel protocol (morsel.c) -------------------------------------------------

/** A binding's parallel map rides one fresh region per map call: a 128-byte
   header, the language-specific descriptor stream, an optional bare-bytes x
   section, the morsel state, and an optional template output area. Map
   regions are private to a binding install (workers spawn from the same
   package), so the layout is unified here and each binding keeps only its
   magic tag. The protocol:
   - one CLAIM word per runner *ordinal*, packing (generation << 2) | state,
     so the lane claim and the generation fence are one atomic (a
     check-then-CAS would leave a TOCTOU window against reset's re-arm).
   - the shared cursor is a relaxed ticket dispenser; ordering rides the
     task claim/publish chain. An overshoot of up to k morsels is harmless:
     a runner stops at its first exhausted issue.
   - completion is never recorded: runners publish their batch histories
     through ordinary results, and the lost set on worker death is
     arithmetic over them (mizu_morsel_lost).
   The descriptor codec, the x-section element I/O, the batch loop, and the
   result gather stay binding-side. */

#define MIZU_MORSEL_CANCEL_OFF ((uint64_t) 0)
#define MIZU_MORSEL_GEN_OFF    ((uint64_t) 4)
#define MIZU_MORSEL_CURSOR_OFF ((uint64_t) 64)
#define MIZU_MORSEL_CLAIM_OFF  ((uint64_t) 128)
/** Generation comparisons mask to the CLAIM word's 30 bits (wrap takes 2^30
   resets of one region: harmless). */
#define MIZU_MORSEL_STATE_BITS 2
#define MIZU_MORSEL_STATE_MASK ((UINT32_C(1) << MIZU_MORSEL_STATE_BITS) - 1)
#define MIZU_MORSEL_GEN_MASK   ((uint32_t) 0x3FFFFFFF)
#define MIZU_MORSEL_WORD(gen, state) \
  ((uint32_t) ((uint32_t) (gen) << MIZU_MORSEL_STATE_BITS | \
               (uint32_t) (state)))
#define MIZU_MORSEL_STATE(word) \
  ((uint32_t) (word) & MIZU_MORSEL_STATE_MASK)
#define MIZU_MORSEL_GEN(word) \
  (((uint32_t) (word) >> MIZU_MORSEL_STATE_BITS) & MIZU_MORSEL_GEN_MASK)

enum {
  MIZU_MORSEL_IDLE = 0,
  MIZU_MORSEL_RUNNING = 1,
  MIZU_MORSEL_ABANDONED = 2
};
enum { MIZU_MORSEL_X_DESC = 0, MIZU_MORSEL_X_RAW = 1 };

MIZU_STATIC_ASSERT(MIZU_MORSEL_IDLE == 0 && MIZU_MORSEL_RUNNING == 1 &&
                   MIZU_MORSEL_ABANDONED == 2 &&
                   MIZU_MORSEL_ABANDONED < (1u << MIZU_MORSEL_STATE_BITS),
                   "morsel states fit the CLAIM word's low bits");
MIZU_STATIC_ASSERT(MIZU_MORSEL_GEN_MASK == UINT32_MAX >> MIZU_MORSEL_STATE_BITS &&
                   MIZU_MORSEL_WORD(0, MIZU_MORSEL_IDLE) == 0 &&
                   MIZU_MORSEL_WORD(7, MIZU_MORSEL_RUNNING) == 29 &&
                   MIZU_MORSEL_STATE(MIZU_MORSEL_WORD(7, 2)) == 2 &&
                   MIZU_MORSEL_GEN(MIZU_MORSEL_WORD(7, 2)) == 7,
                   "CLAIM pack and decode preserve generation and state");
MIZU_STATIC_ASSERT(MIZU_MAX_WORKERS <= (1u << 16),
                   "the worker registry fits the map CLAIM array bound");

/** Batch sizing policy (mizu_morsel_next): k targets a batch duration,
   growing at most 2x per step and shrinking immediately on overshoot,
   clamped to the cap, which bounds lost-set coarseness and the ramp worst
   case. Frozen by mizu's 2026-08-04 gate sweep (M4 Pro, W = 4). */
#define MIZU_MORSEL_T_TARGET  200e-6
#define MIZU_MORSEL_BATCH_CAP 64

/** Geometry bounds shared by mizu_morsel_layout and mizu_morsel_hdr_check. */
#define MIZU_MORSEL_N_MAX      (UINT64_C(1) << 48)
#define MIZU_MORSEL_REGION_MAX (UINT64_C(1) << 46)
#define MIZU_MORSEL_OUT_M_MAX  (UINT64_C(1) << 32)
#define MIZU_MORSEL_CLAIM_MAX  (1u << 16)

/** The one map-region magic: "MIZM" read as hex, the core's magic packing
   (MIZU_MAGIC, the pool magic, MIZH/MIZS/MIZL). The morsel module stamps
   and checks it itself. The descriptor's codec identity rides the
   descriptor stream's own first byte, so the magic carried nothing else,
   and no path can hand a runner another binding's region. */
#define MIZU_MORSEL_MAGIC 0x4D495A4Du

MIZU_STATIC_ASSERT(MIZU_MORSEL_MAGIC == 0x4D495A4Du,
                   "the map region magic keeps its wire value");

/** The 128-byte region header. Not pool wire format (it rides its own
   region, keyed by the same ABI version), but the same rules apply: the
   struct is the layout, 64-byte-aligned sections follow it. */
typedef struct mizu_morsel_hdr_s {
  uint32_t magic;          /**< MIZU_MORSEL_MAGIC */
  uint32_t version;        /**< MIZU_ABI_VERSION */
  uint32_t flags;          /**< reserved, 0 */
  uint32_t x_kind;         /**< MIZU_MORSEL_X_* */
  uint32_t x_type;         /**< raw x section wire type (MIZU_TYPE_*) */
  uint32_t out_type;       /**< template element wire type; 0 = no output */
  uint32_t out_elt;        /**< template element size, bytes */
  uint32_t claim_n;        /**< CLAIM word count (runner ordinal bound) */
  uint64_t n;              /**< map elements */
  uint64_t desc_off, desc_len;
  uint64_t x_off, x_len;
  uint64_t out_off;
  uint64_t out_m;          /**< template length: values per element */
  uint64_t morsel_size;    /**< elements per morsel */
  uint64_t n_morsels;      /**< ceiling(n / morsel_size) */
  uint64_t state_off;      /**< morsel state section offset */
  uint8_t  pad[16];
} mizu_morsel_hdr;
MIZU_STATIC_ASSERT(sizeof(mizu_morsel_hdr) == 128,
                  "mizu_morsel_hdr is the wire format");

/** Fill *h with the section layout for a map of n elements (morsel_size the
   geometry input, desc_len the descriptor stream size, x_type/x_len the
   optional raw x section (x_len must be exactly n elements), out_type/out_m
   the optional template output area, claim_n the CLAIM word count). Sections
   land 64-aligned in order: descriptor, x, morsel state, output. Returns the
   region size, 0 on invalid geometry or overflow (the binding raises its own
   error). The caller memcpys the header into the fresh region. */
MIZU_API uint64_t mizu_morsel_layout(mizu_morsel_hdr *h,
                                   uint64_t n, uint64_t morsel_size,
                                   uint64_t desc_len, uint32_t x_type,
                                   uint64_t x_len, uint32_t out_type,
                                   uint64_t out_m, uint32_t claim_n);
/** Validate a region's header against the mapping size, including section
   placement. Returns NULL and fills *out (when non-NULL) on success, else
   a static message. Runs once per mapping. */
MIZU_API const char *mizu_morsel_hdr_check(const void *base, size_t size,
                                         mizu_morsel_hdr *out);

/** Batch-sizing state: process-private, never wire state, reset at each
   run's first-call CLAIM CAS. The binding embeds one per map context; a
   doorbell help that claims a queued runner of the same map aliases it (the
   cost is a mis-sized batch or a re-ramp on resume, which is harmless). */
typedef struct mizu_morsel_sizer_s {
  int32_t  run_r;          /**< ordinal whose ramp this is (-1 = none) */
  uint32_t run_gen;
  uint64_t k;              /**< current batch size, morsels */
  uint64_t k_last;         /**< morsels issued last transition */
  double   t_last;         /**< mizu_now() at the last issue */
  double   cost;           /**< est. seconds per morsel (0 = unknown) */
  int      skip;           /**< last interval contained a help: no update */
} mizu_morsel_sizer;
MIZU_API void mizu_morsel_sizer_init(mizu_morsel_sizer *);

/** One whole batch transition (generation-fenced lane claim, cancel and
   pool-signal checks, sized cursor issue) over the mapped region. Returns
   1 and fills m (the 0-based first morsel), k (morsel count after the final
   partial grant) and help (the doorbell flag); 0 means stop: the lane was
   lost to the trim or a reset re-armed it, the cancel word fired, the pool
   is stopping, the owner died, or the cursor is exhausted. sig (may be
   NULL) is the worker-local pool-signal trio; pin_k != 0 fixes k (a test
   entry, bypassing the sizing policy); now is the caller's mizu_now() read.
   An ordinal r past the header's claim_n (a torn runner stream) refuses
   as 0, as abandon answers IDLE and claim ABANDONED for it. Atomics only,
   no park: safe to call under a global lock. */
MIZU_API int mizu_morsel_next(void *base, const mizu_morsel_hdr *h,
                            mizu_morsel_sizer *sz, uint32_t r, uint32_t gen,
                            const mizu_pool_sig *sig, uint64_t pin_k,
                            double now, uint64_t *m_out, uint64_t *k_out,
                            int *help_out);

/** Prepared-run re-arm, O(1) in n (no per-morsel state exists to clear):
   bump the generation, stamp (new_gen << 2) | IDLE over the CLAIM array,
   zero the cursor, clear the cancel word. The stamped generation is the
   fence against a stale trimmed runner from the prior run: its first-call
   CAS expects the old generation and fails against the re-armed word
   however the reset interleaves. Returns the new generation, the value the
   next run's runner payloads must carry. */
MIZU_API uint32_t mizu_morsel_reset(void *base, const mizu_morsel_hdr *h);

/** The exhausted-runner trim's CAS, folding its own trigger: a no-op unless
   the cursor is exhausted or the cancel word is set. Returns the
   morsel-state verdict: MIZU_MORSEL_ABANDONED (won, or already trimmed),
   MIZU_MORSEL_RUNNING (executing or published: collect it),
   MIZU_MORSEL_IDLE (trigger unarmed: defer rather than park). */
MIZU_API int mizu_morsel_abandon(void *base, const mizu_morsel_hdr *h,
                               uint32_t r, uint32_t gen);

/** The cancel word: set by the submitter on timeout / interrupt / death, and
   by an erroring runner itself before its ERR publish: the fail-fast
   store that stops every peer within about a batch. Idempotent. */
MIZU_API void mizu_morsel_cancel_set(void *base, const mizu_morsel_hdr *h);
MIZU_API int mizu_morsel_cancel_get(const void *base, const mizu_morsel_hdr *h);
/** Single reads of the mutable words: the generation (masked), the cursor
   clamped to n_morsels, and one CLAIM word (the protocol tests' view). */
MIZU_API uint32_t mizu_morsel_generation(const void *base,
                                       const mizu_morsel_hdr *h);
MIZU_API uint64_t mizu_morsel_cursor(const void *base,
                                   const mizu_morsel_hdr *h);
MIZU_API uint32_t mizu_morsel_claim(const void *base, const mizu_morsel_hdr *h,
                                  uint32_t r);

/** A batch's element range, 0-based half-open: [m * morsel_size, min((m + k)
   * morsel_size, n)). Bindings with 1-based inclusive ranges add 1 to lo. */
MIZU_API void mizu_morsel_span_of(const mizu_morsel_hdr *h, uint64_t m,
                                uint64_t k, uint64_t *lo, uint64_t *hi);

/** Worker-death lost set: issued = [0, bound), lost = issued minus the union
   of the collected batch histories. A batch in no history was issued but
   never completed (its claimant died, or the map fn errored mid-batch), and
   a dead runner's whole history lands here too, since it publishes only at
   exhaustion. spans (caller-assembled from the histories, element space,
   lo <= hi) is sorted in place; the gaps (at most n + 1) land in out as
   0-based half-open ranges; returns the gap count. out_cap shall be at
   least n + 1. A smaller capacity returns 0 before sorting spans or
   writing out. */
typedef struct mizu_morsel_span_s { uint64_t lo, hi; } mizu_morsel_span;
MIZU_API size_t mizu_morsel_lost(mizu_morsel_span *spans, size_t n,
                               uint64_t bound, mizu_morsel_span *out,
                               size_t out_cap);

// The result sink and exec recovery (pool.c) -----------------------------------

/** The result-sink struct: the core fills it from a claimed entry and
   hands it to exec_fn; the binding passes it back to the publish verbs.
   payload/inline_max expose the slot's frame buffer so the binding
   frames its ERR envelope inline. */
struct mizu_result_sink_s {
  mizu_pool     *p;
  mizu_rs_hdr   *rs;
  unsigned char *payload;   /**< rs + sizeof(mizu_rs_hdr): the frame buffer */
  uint32_t      rs_index;
  uint32_t      inline_max; /**< the slot's payload capacity */
  uint16_t      sub_slot;   /**< the task's submitter (zc keying, probes) */
  uint64_t      seq;        /**< the claimed incarnation (the state word's
      sequence; the publish CAS expects RUNNING, this worker, this seq) */
  uint64_t      task_id;
};

/** The execution-recovery marker for an opted-in binding's outermost
   catching = 0 exec_fn. Set it before the task eval and keep it set through
   the outcome publish, clearing it only after that publish. This lets the
   outer worker-loop handler distinguish a task abandonment from
   infrastructure failure. A handle without MIZU_BINDING_EXEC_UNWIND ignores
   the mark. Nested catching != 0 execution must contain its conditions and
   never uses this recovery path. */
MIZU_API void mizu_pool_exec_recovery_mark(mizu_pool *, int in_flight);
/** Recover an abandoned outermost catching = 0 execution. With the
   capability and an active mark, consumes the mark and mints the saved
   task's sink for exactly one outcome publish before worker-loop reentry.
   Returns 1 then; 0 without the capability or an active mark (an
   infrastructure abandonment, so the worker goes down). Reentry with an
   active mark is a contract violation and asserts in a debug build. */
MIZU_API int mizu_pool_exec_recovery_sink(mizu_pool *, mizu_result_sink *out);
/** Whether an opted-in execution recovery mark is active, without consuming
   it. A trace or other binding callback uses this to lift and restore the
   mark around a non-task call. NULL and capability-negative handles return
   0. */
MIZU_API int mizu_pool_exec_recovery_active(const mizu_pool *);

// Zero-copy refcount words ---------------------------------------------------------

/** The zc refcount / flags words of a MIZU* region header (bytes [24-31]
   of the reserved band, the wire-format offsets MIZU_ZC_REFCOUNT_OFF /
   MIZU_ZC_FLAGS_OFF in mizu.h). Shared by the core release machinery and
   the bindings' view wrap/resolve paths. Dual form (see the banner):
   the exported symbols in src/ext.c are these same bodies. */
MIZU_EXT_INLINE MIZU_ATOMIC(uint32_t) *mizu_ext_zc_rc_impl(void *base) {
  return (MIZU_ATOMIC(uint32_t) *) ((unsigned char *) base +
                                   MIZU_ZC_REFCOUNT_OFF);
}
MIZU_EXT_INLINE MIZU_ATOMIC(uint32_t) *mizu_ext_zc_flags_impl(void *base) {
  return (MIZU_ATOMIC(uint32_t) *) ((unsigned char *) base +
                                   MIZU_ZC_FLAGS_OFF);
}
#ifdef MIZU_EXT_NO_INLINES
MIZU_API MIZU_ATOMIC(uint32_t) *mizu_zc_rc(void *base);
MIZU_API MIZU_ATOMIC(uint32_t) *mizu_zc_flags_(void *base);
#else
MIZU_EXT_INLINE MIZU_ATOMIC(uint32_t) *mizu_zc_rc(void *base) {
  return mizu_ext_zc_rc_impl(base);
}
MIZU_EXT_INLINE MIZU_ATOMIC(uint32_t) *mizu_zc_flags_(void *base) {
  return mizu_ext_zc_flags_impl(base);
}
#endif

// Wire-format helpers --------------------------------------------------------------

/** Binding-author names for mizu.h's layout fields and directory geometry.
   Additive source macros only: they change no wire byte and export no symbol. */
#define MIZU_MIZH_TYPE_OFF       ((size_t) 4)
#define MIZU_MIZH_COUNT_OFF      ((size_t) 8)
#define MIZU_MIZH_ATTRS_OFF      ((size_t) 16)
#define MIZU_MIZS_ATTRS_OFF      ((size_t) 4)
#define MIZU_MIZS_COUNT_OFF      ((size_t) 8)
#define MIZU_MIZS_STR_SIZE_OFF   ((size_t) 16)
#define MIZU_MIZL_COUNT_OFF      ((size_t) 4)
#define MIZU_MIZL_ATTRS_OFF      ((size_t) 8)
#define MIZU_MIZL_ATTRS_SIZE_OFF ((size_t) 16)

#define MIZU_MIZL_ENTRY_SIZE ((size_t) 32)
#define MIZU_MIZL_DATA_OFFSET_OFF ((size_t) 0)
#define MIZU_MIZL_DATA_SIZE_OFF   ((size_t) 8)
#define MIZU_MIZL_SEXPTYPE_OFF    ((size_t) 16)
#define MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF ((size_t) 20)
#define MIZU_MIZL_LENGTH_OFF      ((size_t) 24)
#define MIZU_MIZL_ENTRY_OFF(i) \
  (MIZU_HEADER_SIZE + MIZU_MIZL_ENTRY_SIZE * (size_t) (i))

#define MIZU_MIZS_OFFSETS_OFF(n) \
  ((int64_t) MIZU_ALIGN64(((uint64_t) (n) + 7) / 8))
#define MIZU_MIZS_ENCODING_OFF(n) \
  (MIZU_MIZS_OFFSETS_OFF(n) + \
   (int64_t) MIZU_ALIGN64(8 * ((uint64_t) (n) + 1)))
#define MIZU_MIZS_DATA_OFF(n) \
  (MIZU_MIZS_ENCODING_OFF(n) + (int64_t) MIZU_ALIGN64((uint64_t) (n)))

MIZU_STATIC_ASSERT(MIZU_MIZH_TYPE_OFF == 4 && MIZU_MIZH_COUNT_OFF == 8 &&
                   MIZU_MIZH_ATTRS_OFF == 16,
                   "MIZH header fields keep their wire offsets");
MIZU_STATIC_ASSERT(MIZU_MIZS_ATTRS_OFF == 4 && MIZU_MIZS_COUNT_OFF == 8 &&
                   MIZU_MIZS_STR_SIZE_OFF == 16,
                   "MIZS header fields keep their wire offsets");
MIZU_STATIC_ASSERT(MIZU_MIZL_COUNT_OFF == 4 && MIZU_MIZL_ATTRS_OFF == 8 &&
                   MIZU_MIZL_ATTRS_SIZE_OFF == 16,
                   "MIZL header fields keep their wire offsets");
MIZU_STATIC_ASSERT(MIZU_MIZL_ENTRY_SIZE == 32 &&
                   MIZU_MIZL_DATA_OFFSET_OFF == 0 && MIZU_MIZL_DATA_SIZE_OFF == 8 &&
                   MIZU_MIZL_SEXPTYPE_OFF == 16 &&
                   MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF == 20 &&
                   MIZU_MIZL_LENGTH_OFF == 24 && MIZU_MIZL_ENTRY_OFF(0) == 64 &&
                   MIZU_MIZL_ENTRY_OFF(1) == 96,
                   "MIZL directory entries keep their wire geometry");
MIZU_STATIC_ASSERT(MIZU_MIZS_OFFSETS_OFF(0) == 0 &&
                   MIZU_MIZS_ENCODING_OFF(0) == 64 && MIZU_MIZS_DATA_OFF(0) == 64 &&
                   MIZU_MIZS_OFFSETS_OFF(1) == 64 &&
                   MIZU_MIZS_ENCODING_OFF(1) == 128 && MIZU_MIZS_DATA_OFF(1) == 192 &&
                   MIZU_MIZS_OFFSETS_OFF(2) == 64 &&
                   MIZU_MIZS_ENCODING_OFF(2) == 128 && MIZU_MIZS_DATA_OFF(2) == 192,
                   "MIZS sections keep their 64-byte geometry");

#define MIZU_AUX_HI_SHIFT 8
#define MIZU_AUX_TYPE_MASK ((UINT64_C(1) << MIZU_AUX_HI_SHIFT) - 1)
#define MIZU_AUX_PACK(type, hi) \
  ((uint64_t) (uint32_t) (type) | ((uint64_t) (hi) << MIZU_AUX_HI_SHIFT))

MIZU_STATIC_ASSERT(MIZU_AUX_HI_SHIFT == 8 && MIZU_AUX_TYPE_MASK == UINT64_C(0xFF) &&
                   MIZU_TYPE_INT64 < (1 << MIZU_AUX_HI_SHIFT) &&
                   MIZU_TYPE_TENSOR < (1 << MIZU_AUX_HI_SHIFT) &&
                   MIZU_AUX_PACK(MIZU_TYPE_INT64, 27) ==
                     (UINT64_C(32) | (UINT64_C(27) << 8)),
                   "aux packs a wire type below the high field");

/** The tensor home a REF slot's aux carries: 0 keeps the home the MIZT layout
   records, else a mizu_tensor_home that overrides it for this receive. Written
   nonzero only for a tensor and a peer with MIZU_CAP_MIZT; a reader rejects a
   value past the last home, and a nonzero one on any other object. */
#define MIZU_AUX_REF_HOME(aux) ((uint8_t) ((aux) & MIZU_AUX_TYPE_MASK))

MIZU_STATIC_ASSERT(MIZU_TENSOR_HOME_NUMPY <= MIZU_AUX_TYPE_MASK &&
                   MIZU_AUX_REF_HOME(MIZU_TENSOR_HOME_NUMPY) ==
                     MIZU_TENSOR_HOME_NUMPY &&
                   MIZU_AUX_REF_HOME(UINT64_C(0xFFFFFFFFFFFFFF00)) == 0,
                   "a REF slot's home is the low aux byte alone");

/** The small pure helpers over mizu.h's wire-format conventions, dual form
   like the zc accessors above (see the banner): the timeout unit
   conversion, the NA_real_ store (for a binding filling converted output
   without R headers), the aux packing of the pool RAWSPILL and SHM_VEC
   kinds and its decode pair, the flat MIZH header write/check, the MIZS /
   MIZL layout checks, the validity-section setter, and the NA sentinel
   <-> bitmap primitives (one NA-test implementation behind both
   bindings' validity paths, so two bindings' bitmaps cannot drift apart
   from the sentinels they describe). The layout layouts themselves are
   mizu.h's MIZH / MIZS / MIZL documentation. */

/** The MIZS string block's four section offsets from a string count
   (mizu.h documents the block). data doubles as the size of everything
   before the string bytes. */
typedef struct mizu_mizs_geom_s {
  int64_t validity;
  int64_t offsets;
  int64_t encoding;
  int64_t data;
} mizu_mizs_geom;

/** One MIZL directory entry plus its validity-table pair (mizu.h documents
   the 32-byte entry): mizu_mizl_elem's out-param. sexptype is the wire
   value: MIZU_MIZL_S4 is the S4 bit, the remainder a listed tag. */
typedef struct mizu_mizl_entry_s {
  int64_t data_offset;   /**< 64-byte aligned */
  int64_t data_size;
  int32_t sexptype;
  int32_t attrs_size;
  int64_t length;
  int64_t valid[2];      /**< {0, 0} absent, {0, -1} known-NA-free, else
   {bitmap offset, null count} */
} mizu_mizl_entry;

MIZU_STATIC_ASSERT(offsetof(mizu_mizl_entry, data_offset) ==
                     MIZU_MIZL_DATA_OFFSET_OFF &&
                   offsetof(mizu_mizl_entry, data_size) == MIZU_MIZL_DATA_SIZE_OFF &&
                   offsetof(mizu_mizl_entry, sexptype) == MIZU_MIZL_SEXPTYPE_OFF &&
                   offsetof(mizu_mizl_entry, attrs_size) ==
                     MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF &&
                   offsetof(mizu_mizl_entry, length) == MIZU_MIZL_LENGTH_OFF &&
                   offsetof(mizu_mizl_entry, valid) == MIZU_MIZL_ENTRY_SIZE,
                   "mizu_mizl_entry prefixes the wire directory entry");

/** An MIZL tensor leaf's one validator (tensor.c): the entry, as
   mizu_mizl_elem filled it from the node at base, must carry the tensor
   tag, and its span must hold one MIZT layout whose total equals data_size
   and whose element count equals length. 0 / -1; *out on success alone. */
MIZU_API int mizu_mizl_tensor(const void *base, size_t size,
                              const mizu_mizl_entry *, mizu_mizt_geom *out);

MIZU_EXT_INLINE mizu_mizs_geom mizu_ext_mizs_geometry_impl(int64_t n) {
  mizu_mizs_geom g;
  g.validity = 0;
  g.offsets  = MIZU_MIZS_OFFSETS_OFF(n);
  g.encoding = g.offsets + (int64_t) MIZU_ALIGN64(8 * ((uint64_t) n + 1));
  g.data     = g.encoding + (int64_t) MIZU_ALIGN64((uint64_t) n);
  return g;
}

/** The string block's section offsets for n strings (each section 64-byte
   aligned from the block start). Dual form, like the helpers below. */
#ifdef MIZU_EXT_NO_INLINES
MIZU_API mizu_mizs_geom mizu_mizs_geometry(int64_t n);
#else
MIZU_EXT_INLINE mizu_mizs_geom mizu_mizs_geometry(int64_t n) {
  return mizu_ext_mizs_geometry_impl(n);
}
#endif

/** The [32-35] format flags word admits only the assigned S4 and root-table
   bits. MIZH and MIZS reject the table bit; a MIZL reader that wraps a nested
   header rejects it there with mizu_ext_table_absent. */
MIZU_EXT_INLINE int mizu_ext_flags_known(const void *base) {
  uint32_t flags;
  memcpy(&flags, (const unsigned char *) base + MIZU_HDR_FLAGS_OFF, 4);
  return (flags & ~MIZU_HDR_FLAGS_ALL) == 0;
}

MIZU_EXT_INLINE int mizu_ext_table_absent(const void *base) {
  uint32_t flags;
  int64_t off;
  memcpy(&flags, (const unsigned char *) base + MIZU_HDR_FLAGS_OFF, 4);
  memcpy(&off, (const unsigned char *) base + MIZU_MIZL_TABLE_OFF, 8);
  return (flags & MIZU_HDR_FLAG_MIZL_TABLE) == 0 && off == 0;
}

/** The three validity-pair states: a bitmap section, a lazy sentinel scan,
   or a known-NA-free claim. */
typedef enum mizu_validity_e {
  MIZU_VALIDITY_BITMAP = 0,
  MIZU_VALIDITY_LAZY = 1,
  MIZU_VALIDITY_NA_FREE = 2
} mizu_validity;

MIZU_STATIC_ASSERT(MIZU_VALIDITY_BITMAP == 0 && MIZU_VALIDITY_LAZY == 1 &&
                   MIZU_VALIDITY_NA_FREE == 2,
                   "validity classifier states keep their source values");

/** Classify an MIZH header or MIZL leaf-table validity pair. Dual form (see
   the banner): a nonzero first word names a bitmap section, {0, 0} takes the
   lazy sentinel scan, and {0, -1} is known-NA-free. */
MIZU_EXT_INLINE mizu_validity mizu_ext_valid_kind_impl(
    const int64_t valid[2]) {
  if (valid[0] != MIZU_VALID_ABSENT) return MIZU_VALIDITY_BITMAP;
  return valid[1] == MIZU_VALID_NA_FREE ? MIZU_VALIDITY_NA_FREE
                                         : MIZU_VALIDITY_LAZY;
}
#ifdef MIZU_EXT_NO_INLINES
MIZU_API mizu_validity mizu_valid_kind(const int64_t valid[2]);
#else
MIZU_EXT_INLINE mizu_validity mizu_valid_kind(const int64_t valid[2]) {
  return mizu_ext_valid_kind_impl(valid);
}
#endif

/** The three-state validity pair of an MIZH header or one MIZL leaf-table
   entry: {0, 0} absent, {0, -1} known-NA-free, or a 64-byte-aligned
   offset whose ceil(n / 8)-byte bitmap fits the region, 0 <= count <= n. */
MIZU_EXT_INLINE int mizu_ext_valid_ok(int64_t off, int64_t count,
                                     uint64_t n, size_t size) {
  if (off == MIZU_VALID_ABSENT)
    return count == MIZU_VALID_ABSENT || count == MIZU_VALID_NA_FREE;
  if (count < 0 || (uint64_t) count > n || (off & 63) != 0) return 0;
  const uint64_t bytes = (n + 7) / 8;
  return (uint64_t) off <= (uint64_t) size &&
         bytes <= (uint64_t) size - (uint64_t) off;
}

/** The atomic subset of listed tags, shared by directory validation and
   NA-free remote claims so their type domains cannot drift apart. */
MIZU_EXT_INLINE int mizu_ext_atomic_tag_ok(int32_t tag) {
  switch (tag) {
  case MIZU_TYPE_LGL:
  case MIZU_TYPE_INT:
  case MIZU_TYPE_REAL:
  case MIZU_TYPE_CPLX:
  case MIZU_TYPE_RAW:
  case MIZU_TYPE_INT64:
    return 1;
  default:
    return 0;
  }
}

/** A directory entry's sexptype: MIZU_MIZL_S4 masked off, the remainder a
   listed tag: 0 (a serialized leaf), the atomic tags, STR, VEC, INT64,
   the remote leaf (33) and the tensor leaf (34). Anything else unlisted
   rejects. */
MIZU_EXT_INLINE int mizu_ext_mizl_tag_ok(int32_t sexptype) {
  const int32_t tag = sexptype & ~(int32_t) MIZU_MIZL_S4;
  switch (tag) {
  case 0:
  case MIZU_TYPE_STR:
  case MIZU_TYPE_VEC:
  case MIZU_MIZL_TAG_REMOTE:
  case MIZU_TYPE_TENSOR:
    return 1;
  default:
    return mizu_ext_atomic_tag_ok(tag);
  }
}

/** One per-element NA test per NA-capable wire type (anything else is
   never null): INT32_MIN for LGL and INT, INT64_MIN, and the NA_real_
   payload discriminated from other NaNs: any NaN whose low word is
   1954 (0x7A2), R's own ISNA test, so a writer's quiet-bit-clear
   NA_real_ (R's verbatim form) and the wire's quiet-bit-set twin both
   read as NA while a genuine NaN stays a value. The CPLX pair either
   part. */
MIZU_EXT_INLINE int mizu_ext_na_real_bits(uint64_t bits) {
  return (bits & UINT64_C(0x7FF00000FFFFFFFF)) ==
         UINT64_C(0x7FF00000000007A2);
}
MIZU_EXT_INLINE int mizu_ext_na_at(int type, const void *src, uint64_t i) {
  const unsigned char *p = (const unsigned char *) src;
  uint64_t bits, re, im;
  int32_t v32;
  int64_t v64;
  switch (type) {
  case MIZU_TYPE_LGL:
  case MIZU_TYPE_INT:
    memcpy(&v32, p + 4 * i, 4);
    return v32 == MIZU_NA_INT32;
  case MIZU_TYPE_REAL:
    memcpy(&bits, p + 8 * i, 8);
    return mizu_ext_na_real_bits(bits);
  case MIZU_TYPE_CPLX:
    memcpy(&re, p + 16 * i, 8);
    memcpy(&im, p + 16 * i + 8, 8);
    return mizu_ext_na_real_bits(re) || mizu_ext_na_real_bits(im);
  case MIZU_TYPE_INT64:
    memcpy(&v64, p + 8 * i, 8);
    return v64 == MIZU_NA_INT64;
  default:
    return 0;
  }
}

/** Write the wire type's missing sentinel over element i (the CPLX pair
   both parts). */
MIZU_EXT_INLINE void mizu_ext_na_store(int type, void *dst, uint64_t i) {
  unsigned char *p = (unsigned char *) dst;
  const int32_t na32 = MIZU_NA_INT32;
  const int64_t na64 = MIZU_NA_INT64;
  const uint64_t nabits = MIZU_NA_REAL_BITS;
  switch (type) {
  case MIZU_TYPE_LGL:
  case MIZU_TYPE_INT:
    memcpy(p + 4 * i, &na32, 4);
    break;
  case MIZU_TYPE_REAL:
    memcpy(p + 8 * i, &nabits, 8);
    break;
  case MIZU_TYPE_CPLX:
    memcpy(p + 16 * i, &nabits, 8);
    memcpy(p + 16 * i + 8, &nabits, 8);
    break;
  case MIZU_TYPE_INT64:
    memcpy(p + 8 * i, &na64, 8);
    break;
  default:
    break;
  }
}

/** One MIZL directory entry's checks, shared by mizu_mizl_check's pass and
   mizu_mizl_elem: alignment and extent, the attrs tail, the listed tag,
   and the length against the leaf kind: the string block's fixed
   sections for STR, the element extent for an atomic leaf. A remote leaf
   (tag 33) skips the attrs-tail and body checks: the span is the
   identifier (1–255 bytes), and length / attrs_size describe the
   referenced column as resolved; the S4 bit rejects. A tensor leaf (tag
   34) checks the entry's shape alone (no S4 bit, no attrs tail, a span
   that holds a layout header); mizu_mizl_tensor validates the layout.
   Fills *e except the valid pair. */
MIZU_EXT_INLINE int mizu_ext_mizl_ent(const void *base, size_t size,
                                     int64_t i, mizu_mizl_entry *e) {
  const unsigned char *dir = (const unsigned char *) base + MIZU_MIZL_ENTRY_OFF(i);
  memcpy(e, dir, MIZU_MIZL_ENTRY_SIZE);
  if (e->data_offset < 0 || (e->data_offset & 63) != 0 ||
      e->data_size < 0 ||
      (uint64_t) e->data_offset > (uint64_t) size ||
      (uint64_t) e->data_size >
        (uint64_t) size - (uint64_t) e->data_offset ||
      e->attrs_size < 0)
    return -1;
  if (!mizu_ext_mizl_tag_ok(e->sexptype)) return -1;
  const int32_t tag = e->sexptype & ~(int32_t) MIZU_MIZL_S4;
  if (tag == MIZU_MIZL_TAG_REMOTE) {  /* the span is the identifier */
    if ((e->sexptype & (int32_t) MIZU_MIZL_S4) != 0 || e->length < 0 ||
        e->data_size < 1 || e->data_size > MIZU_REF_ID_MAX)
      return -1;
    return 0;
  }
  if (tag == MIZU_TYPE_TENSOR) {
    if ((e->sexptype & (int32_t) MIZU_MIZL_S4) != 0 || e->attrs_size != 0 ||
        e->length < 0 || e->data_size < MIZU_HEADER_SIZE)
      return -1;
    return 0;
  }
  if ((int64_t) e->attrs_size > e->data_size) return -1;
  const int64_t body = e->data_size - (int64_t) e->attrs_size;
  const size_t elt = mizu_type_elt_size(tag);
  if (elt != 0) {
    if (e->length < 0 || e->length > body / (int64_t) elt) return -1;
  } else if (tag == MIZU_TYPE_STR) {
    if (e->length < 0 || e->length > ((int64_t) 1 << 50) ||
        MIZU_MIZS_DATA_OFF(e->length) > body)
      return -1;
  } else if (tag == MIZU_TYPE_VEC) {
    if (e->length < 0) return -1;
  }
  return 0;
}

/** The bodies behind the larger dual-form functions below: both the
   header inline and the exported symbol in src/ext.c are one-line
   delegations to these, so the two forms cannot drift apart. */

MIZU_EXT_INLINE int mizu_ext_mizh_check_impl(const void *base, size_t size,
                                            int *wire_type, int64_t *n_elems,
                                            int64_t valid[2]) {
  if (size < MIZU_HEADER_SIZE) return -1;
  uint32_t magic;
  int32_t t32;
  int64_t len, attrs, voff, vcount;
  memcpy(&magic, base, 4);
  if (magic != MIZU_MAGIC_VEC) return -1;
  memcpy(&t32, (const unsigned char *) base + MIZU_MIZH_TYPE_OFF, 4);
  memcpy(&len, (const unsigned char *) base + MIZU_MIZH_COUNT_OFF, 8);
  memcpy(&attrs, (const unsigned char *) base + MIZU_MIZH_ATTRS_OFF, 8);
  memcpy(&voff, (const unsigned char *) base + MIZU_HDR_VALID_OFF, 8);
  memcpy(&vcount, (const unsigned char *) base + MIZU_HDR_VALID_COUNT, 8);
  const size_t elt = mizu_type_elt_size(t32);
  if (elt == 0 || len < 0 || attrs < 0 ||
      len > ((int64_t) size - (int64_t) MIZU_HEADER_SIZE) / (int64_t) elt ||
      attrs > (int64_t) size - (int64_t) MIZU_HEADER_SIZE -
              len * (int64_t) elt)
    return -1;
  if (!mizu_ext_flags_known(base) || !mizu_ext_table_absent(base) ||
      !mizu_ext_valid_ok(voff, vcount, (uint64_t) len, size))
    return -1;
  *wire_type = t32;
  *n_elems = len;
  valid[0] = voff;
  valid[1] = vcount;
  return 0;
}

MIZU_EXT_INLINE int mizu_ext_mizs_check_impl(const void *base, size_t size,
                                            int64_t *n, int64_t *str_size,
                                            int64_t *attrs_size) {
  if (size < MIZU_HEADER_SIZE) return -1;
  uint32_t magic;
  int32_t attrs;
  int64_t count, block;
  memcpy(&magic, base, 4);
  if (magic != MIZU_MAGIC_STR) return -1;
  memcpy(&attrs, (const unsigned char *) base + MIZU_MIZS_ATTRS_OFF, 4);
  memcpy(&count, (const unsigned char *) base + MIZU_MIZS_COUNT_OFF, 8);
  memcpy(&block, (const unsigned char *) base + MIZU_MIZS_STR_SIZE_OFF, 8);
  if (attrs < 0 || count < 0 || count > ((int64_t) 1 << 50) || block < 0)
    return -1;
  if (!mizu_ext_flags_known(base) || !mizu_ext_table_absent(base)) return -1;
  const int64_t fixed = MIZU_MIZS_DATA_OFF(count);
  if (fixed > block ||
      block > (int64_t) size - (int64_t) MIZU_HEADER_SIZE ||
      (int64_t) attrs >
        (int64_t) size - (int64_t) MIZU_HEADER_SIZE - block)
    return -1;
  *n = count;
  *str_size = block;
  *attrs_size = attrs;
  return 0;
}

MIZU_EXT_INLINE int mizu_ext_mizl_check_impl(const void *base, size_t size,
                                            int64_t *n, int64_t *attrs_off,
                                            int64_t *attrs_size,
                                            int64_t valid[2]) {
  if (size < MIZU_HEADER_SIZE) return -1;
  uint32_t magic;
  int32_t n32;
  int64_t aoff, asz, voff, vcount;
  memcpy(&magic, base, 4);
  if (magic != MIZU_MAGIC_LIST) return -1;
  memcpy(&n32, (const unsigned char *) base + MIZU_MIZL_COUNT_OFF, 4);
  memcpy(&aoff, (const unsigned char *) base + MIZU_MIZL_ATTRS_OFF, 8);
  memcpy(&asz, (const unsigned char *) base + MIZU_MIZL_ATTRS_SIZE_OFF, 8);
  memcpy(&voff, (const unsigned char *) base + MIZU_HDR_VALID_OFF, 8);
  memcpy(&vcount, (const unsigned char *) base + MIZU_HDR_VALID_COUNT, 8);
  if (n32 < 0 ||
      (uint64_t) (uint32_t) n32 >
        ((uint64_t) size - (uint64_t) MIZU_HEADER_SIZE) / MIZU_MIZL_ENTRY_SIZE)
    return -1;
  if (aoff < 0 || asz < 0 ||
      (uint64_t) aoff > (uint64_t) size ||
      (uint64_t) asz > (uint64_t) size - (uint64_t) aoff)
    return -1;
  if (!mizu_ext_flags_known(base)) return -1;
  uint64_t sum = 0;
  for (int64_t i = 0; i < (int64_t) n32; i++) {
    mizu_mizl_entry e;
    if (mizu_ext_mizl_ent(base, size, i, &e) != 0) return -1;
    const int32_t tag = e.sexptype & ~(int32_t) MIZU_MIZL_S4;
    /* vcount is an int64, so the bound needs the sum only up to
       INT64_MAX: saturate. Overlapping crafted leaves in a huge region
       can otherwise wrap the accumulation and over-reject. */
    if (mizu_type_elt_size(tag) != 0 && sum < (uint64_t) INT64_MAX) {
      const uint64_t len = (uint64_t) e.length;
      sum = len > (uint64_t) INT64_MAX - sum ? (uint64_t) INT64_MAX
                                             : sum + len;
    }
  }
  if (voff == MIZU_VALID_ABSENT) {
    if (vcount != MIZU_VALID_ABSENT && vcount != MIZU_VALID_NA_FREE) return -1;
  } else {
    const uint64_t bytes = (uint64_t) (uint32_t) n32 * 16;
    if (vcount < 0 || (uint64_t) vcount > sum || (voff & 63) != 0 ||
        (uint64_t) voff > (uint64_t) size ||
        bytes > (uint64_t) size - (uint64_t) voff)
      return -1;
  }
  *n = n32;
  *attrs_off = aoff;
  *attrs_size = asz;
  valid[0] = voff;
  valid[1] = vcount;
  return 0;
}

/* mori-vendor: carve begin mizl-elem-impl */
MIZU_EXT_INLINE int mizu_ext_mizl_elem_impl(const void *base, size_t size,
                                           int64_t i,
                                           mizu_mizl_entry *elem) {
  if (size < MIZU_HEADER_SIZE) return -1;
  uint32_t magic;
  int32_t n32;
  int64_t voff, vcount;
  memcpy(&magic, base, 4);
  if (magic != MIZU_MAGIC_LIST) return -1;
  memcpy(&n32, (const unsigned char *) base + MIZU_MIZL_COUNT_OFF, 4);
  if (n32 < 0 || i < 0 || i >= (int64_t) n32 ||
      (uint64_t) (uint32_t) n32 >
        ((uint64_t) size - (uint64_t) MIZU_HEADER_SIZE) / MIZU_MIZL_ENTRY_SIZE)
    return -1;
  if (!mizu_ext_flags_known(base)) return -1;
  if (mizu_ext_mizl_ent(base, size, i, elem) != 0) return -1;
  memcpy(&voff, (const unsigned char *) base + MIZU_HDR_VALID_OFF, 8);
  memcpy(&vcount, (const unsigned char *) base + MIZU_HDR_VALID_COUNT, 8);
  if (voff == MIZU_VALID_ABSENT) {
    if (vcount != MIZU_VALID_ABSENT && vcount != MIZU_VALID_NA_FREE) return -1;
    elem->valid[0] = MIZU_VALID_ABSENT;
    elem->valid[1] = vcount;
    return 0;
  }
  if ((voff & 63) != 0) return -1;
  const uint64_t bytes = (uint64_t) (uint32_t) n32 * 16;
  if ((uint64_t) voff > (uint64_t) size ||
      bytes > (uint64_t) size - (uint64_t) voff)
    return -1;
  const unsigned char *tab = (const unsigned char *) base + voff;
  int64_t loff, lcount;
  memcpy(&loff, tab + 16 * (size_t) i, 8);
  memcpy(&lcount, tab + 16 * (size_t) i + 8, 8);
  /* a remote leaf (tag 33) carries a {0,0} / {0,-1} claim alone: a
     bitmap offset is region-local and cannot describe a remote column.
     STR / VEC / serialized leaves carry no table bitmap either: the
     string block, the nested header, and the blob each speak for
     themselves, and the writers stamp those rows {0,0} */
  const int32_t ltag = elem->sexptype & ~(int32_t) MIZU_MIZL_S4;
  if ((ltag == MIZU_MIZL_TAG_REMOTE || !mizu_ext_atomic_tag_ok(ltag)) &&
      loff != MIZU_VALID_ABSENT)
    return -1;
  if (!mizu_ext_valid_ok(loff, lcount, (uint64_t) elem->length, size))
    return -1;
  elem->valid[0] = loff;
  elem->valid[1] = lcount;
  return 0;
}
/* mori-vendor: carve end mizl-elem-impl */

/* mori-vendor: carve begin mizl-table-impl */
MIZU_EXT_INLINE int mizu_ext_mizl_table_impl(const void *base, size_t size,
                                            int64_t table[2]) {
  if (size < MIZU_HEADER_SIZE) return -1;
  uint32_t magic, flags;
  int32_t n32;
  int64_t off;
  memcpy(&magic, base, 4);
  memcpy(&n32, (const unsigned char *) base + MIZU_MIZL_COUNT_OFF, 4);
  memcpy(&flags, (const unsigned char *) base + MIZU_HDR_FLAGS_OFF, 4);
  memcpy(&off, (const unsigned char *) base + MIZU_MIZL_TABLE_OFF, 8);
  if (magic != MIZU_MAGIC_LIST || n32 < 0 || !mizu_ext_flags_known(base) ||
      ((flags & MIZU_HDR_FLAG_MIZL_TABLE) != 0) != (off != 0))
    return -1;
  int64_t stream = 0;
  if (off != 0) {
    if (off < 0 || (off & 63) != 0 ||
        (uint64_t) off < MIZU_MIZL_ENTRY_OFF((uint32_t) n32) ||
        (uint64_t) off > (uint64_t) size ||
        (uint64_t) size - (uint64_t) off < MIZU_MIZL_TABLE_PREFIX_SIZE)
      return -1;
    memcpy(&stream, (const unsigned char *) base + off, 8);
    if (stream <= 0 ||
        off > INT64_MAX - (int64_t) MIZU_MIZL_TABLE_PREFIX_SIZE ||
        stream > INT64_MAX - off - (int64_t) MIZU_MIZL_TABLE_PREFIX_SIZE ||
        (uint64_t) stream >
          (uint64_t) size - (uint64_t) off - MIZU_MIZL_TABLE_PREFIX_SIZE)
      return -1;
  }
  table[0] = off;
  table[1] = stream;
  return 0;
}
/* mori-vendor: carve end mizl-table-impl */

/* mori-vendor: carve begin na-build-impl */
MIZU_EXT_INLINE uint64_t mizu_ext_na_build_impl(int type, uint8_t *bitmap,
                                               const void *src, uint64_t n,
                                               uint64_t bit_off) {
  const unsigned char *p = (const unsigned char *) src;
  uint64_t nulls = 0, i = 0;
  for (; i < n && ((bit_off + i) & 63) != 0; i++) {
    const uint64_t bit = bit_off + i;
    if (mizu_ext_na_at(type, src, i)) {
      bitmap[bit >> 3] &= (uint8_t) ~(1u << (bit & 7));
      nulls++;
    } else {
      bitmap[bit >> 3] |= (uint8_t) (1u << (bit & 7));
    }
  }
  /* Only full, aligned destination words take the wide store: the partial
     head and tail must not touch bits or bytes outside the requested range. */
  for (; n - i >= 64; i += 64) {
    uint64_t word = 0;
    switch (type) {
    case MIZU_TYPE_LGL:
    case MIZU_TYPE_INT:
      for (unsigned j = 0; j < 64; j++) {
        int32_t v;
        memcpy(&v, p + 4 * (i + j), 4);
        word |= (uint64_t) (v != MIZU_NA_INT32) << j;
      }
      break;
    case MIZU_TYPE_REAL:
      for (unsigned j = 0; j < 64; j++) {
        uint64_t v;
        memcpy(&v, p + 8 * (i + j), 8);
        word |= (uint64_t) !mizu_ext_na_real_bits(v) << j;
      }
      break;
    case MIZU_TYPE_CPLX:
      for (unsigned j = 0; j < 64; j++) {
        uint64_t v[2];
        memcpy(v, p + 16 * (i + j), 16);
        word |= (uint64_t) !(mizu_ext_na_real_bits(v[0]) |
                             mizu_ext_na_real_bits(v[1])) << j;
      }
      break;
    case MIZU_TYPE_INT64:
      for (unsigned j = 0; j < 64; j++) {
        int64_t v;
        memcpy(&v, p + 8 * (i + j), 8);
        word |= (uint64_t) (v != MIZU_NA_INT64) << j;
      }
      break;
    default:
      word = UINT64_MAX;
      break;
    }
    memcpy(bitmap + ((bit_off + i) >> 3), &word, 8);
    nulls += 64 - (unsigned) __builtin_popcountll(word);
  }
  for (; i < n; i++) {
    const uint64_t bit = bit_off + i;
    if (mizu_ext_na_at(type, src, i)) {
      bitmap[bit >> 3] &= (uint8_t) ~(1u << (bit & 7));
      nulls++;
    } else {
      bitmap[bit >> 3] |= (uint8_t) (1u << (bit & 7));
    }
  }
  return nulls;
}
/* mori-vendor: carve end na-build-impl */

MIZU_EXT_INLINE uint64_t mizu_ext_na_apply_impl(int type, void *dst,
                                               const void *src,
                                               const uint8_t *bitmap,
                                               uint64_t n) {
  const size_t elt = mizu_type_elt_size(type);
  if (elt == 0) return 0;
  if (dst != src) memcpy(dst, src, (size_t) n * elt);
  uint64_t nulls = 0;
  for (uint64_t i = 0; i < n; i++) {
    if (((bitmap[i >> 3] >> (i & 7)) & 1) == 0) {
      mizu_ext_na_store(type, dst, i);
      nulls++;
    }
  }
  return nulls;
}

MIZU_EXT_INLINE double mizu_ext_timeout_ms_impl(double seconds) {
  if (!isfinite(seconds)) return -1;
  if (seconds <= 0) return 0;
  const double ms = seconds * 1000;
  return isfinite(ms) ? ms : -1;
}

MIZU_EXT_INLINE void mizu_ext_store_na_real_impl(void *dst) {
  const uint64_t bits = MIZU_NA_REAL_BITS;
  memcpy(dst, &bits, 8);
}

MIZU_EXT_INLINE uint64_t mizu_ext_aux_rawspill_pool_impl(int type,
                                                        uint32_t name_len) {
  return MIZU_AUX_PACK(type, name_len);
}

MIZU_EXT_INLINE uint64_t mizu_ext_aux_shm_vec_impl(int type, uint64_t total) {
  return MIZU_AUX_PACK(type, total);
}

MIZU_EXT_INLINE int mizu_ext_aux_type_impl(uint64_t aux) {
  return (int) (aux & MIZU_AUX_TYPE_MASK);
}

MIZU_EXT_INLINE uint64_t mizu_ext_aux_hi_impl(uint64_t aux) {
  return aux >> MIZU_AUX_HI_SHIFT;
}

MIZU_EXT_INLINE void mizu_ext_mizh_write_impl(void *base, int wire_type,
                                             int64_t n_elems) {
  const uint32_t magic = MIZU_MAGIC_VEC;
  const int32_t t32 = wire_type;
  const int64_t zero64 = 0;
  memcpy(base, &magic, 4);
  memcpy((unsigned char *) base + MIZU_MIZH_TYPE_OFF, &t32, 4);
  memcpy((unsigned char *) base + MIZU_MIZH_COUNT_OFF, &n_elems, 8);
  memcpy((unsigned char *) base + MIZU_MIZH_ATTRS_OFF, &zero64, 8);
  memset((unsigned char *) base + MIZU_ZC_REFCOUNT_OFF, 0,
         MIZU_HEADER_SIZE - MIZU_ZC_REFCOUNT_OFF);
}

/* mori-vendor: carve begin mizh-validity-set-impl */
MIZU_EXT_INLINE void mizu_ext_mizh_validity_set_impl(void *base, int64_t off,
                                                    int64_t count) {
  memcpy((unsigned char *) base + MIZU_HDR_VALID_OFF, &off, 8);
  memcpy((unsigned char *) base + MIZU_HDR_VALID_COUNT, &count, 8);
}
/* mori-vendor: carve end mizh-validity-set-impl */

#ifdef MIZU_EXT_NO_INLINES
MIZU_API double mizu_timeout_ms(double seconds);
MIZU_API void mizu_store_na_real(void *dst);
MIZU_API uint64_t mizu_aux_rawspill_pool(int type, uint32_t name_len);
MIZU_API uint64_t mizu_aux_shm_vec(int type, uint64_t total);
MIZU_API int mizu_aux_type(uint64_t aux);
MIZU_API uint64_t mizu_aux_hi(uint64_t aux);
MIZU_API void mizu_mizh_write(void *base, int wire_type, int64_t n_elems);
MIZU_API int mizu_mizh_check(const void *base, size_t size,
                           int *wire_type, int64_t *n_elems, int64_t valid[2]);
MIZU_API void mizu_mizh_validity_set(void *base, int64_t off,
                                   int64_t count);
MIZU_API int mizu_mizs_check(const void *base, size_t size, int64_t *n,
                           int64_t *str_size, int64_t *attrs_size);
MIZU_API int mizu_mizl_check(const void *base, size_t size, int64_t *n,
                           int64_t *attrs_off, int64_t *attrs_size,
                           int64_t valid[2]);
MIZU_API int mizu_mizl_elem(const void *base, size_t size, int64_t i,
                           mizu_mizl_entry *elem);
MIZU_API int mizu_mizl_table(const void *base, size_t size, int64_t table[2]);
MIZU_API uint64_t mizu_na_build(int type, uint8_t *bitmap, const void *src,
                              uint64_t n, uint64_t bit_off);
MIZU_API uint64_t mizu_na_apply(int type, void *dst, const void *src,
                              const uint8_t *bitmap, uint64_t n);
#else
/** seconds (a binding's convention; <= 0 polls, non-finite waits
   indefinitely) to the core's timeout_ms (0 polls, < 0 indefinite). A
   finite seconds whose product would overflow reports indefinite: the
   wait is unbounded either way, and downstream deadline arithmetic
   stays in double range. */
MIZU_EXT_INLINE double mizu_timeout_ms(double seconds) {
  return mizu_ext_timeout_ms_impl(seconds);
}
MIZU_EXT_INLINE void mizu_store_na_real(void *dst) {
  mizu_ext_store_na_real_impl(dst);
}
/** aux = wire type tag | region name length << 8. */
MIZU_EXT_INLINE uint64_t mizu_aux_rawspill_pool(int type, uint32_t name_len) {
  return mizu_ext_aux_rawspill_pool_impl(type, name_len);
}
/** aux = layout type tag | exact used bytes << 8. */
MIZU_EXT_INLINE uint64_t mizu_aux_shm_vec(int type, uint64_t total) {
  return mizu_ext_aux_shm_vec_impl(type, total);
}
/** The decode half of the aux split (low byte the type tag, the kind's
   field above it): the tag, and the packed field (the pool RAWSPILL
   region name length; the SHM_VEC exact used bytes). */
MIZU_EXT_INLINE int mizu_aux_type(uint64_t aux) {
  return mizu_ext_aux_type_impl(aux);
}
MIZU_EXT_INLINE uint64_t mizu_aux_hi(uint64_t aux) {
  return mizu_ext_aux_hi_impl(aux);
}
/** The flat MIZH header for a direct caller: magic, type, element count,
   zero attrs, and the reserved band [24, 64) zeroed. A direct zc region write
   still runs BEFORE mizu_stage_retain_zc, whose producer-loan store follows.
   Core staged SHM_VEC writes instead get that one clear from
   mizu_stage_spill_get_zc and use their private no-clear layout writer. */
MIZU_EXT_INLINE void mizu_mizh_write(void *base, int wire_type,
                                   int64_t n_elems) {
  mizu_ext_mizh_write_impl(base, wire_type, n_elems);
}
/** Validate the MIZH header at base: region size, magic, a known atomic
   wire type, the element/attribute extents against the region size, the
   format flags word, and the validity section (handed back through
   valid). 0 on success, -1 on any rejection. Attribute policy (whether
   the word at [16, 24) may be nonzero, and what it means) stays
   binding-side. */
MIZU_EXT_INLINE int mizu_mizh_check(const void *base, size_t size,
                                  int *wire_type, int64_t *n_elems,
                                  int64_t valid[2]) {
  return mizu_ext_mizh_check_impl(base, size, wire_type, n_elems, valid);
}
/** Stamp the validity pair of an MIZH or MIZL header (the one write site):
   {0, 0} absent, {0, -1} known-NA-free, or the section offset and null
   count. */
MIZU_EXT_INLINE void mizu_mizh_validity_set(void *base, int64_t off,
                                          int64_t count) {
  mizu_ext_mizh_validity_set_impl(base, off, count);
}
/** Validate the MIZS header at base against the region: magic, the format
   flags word, and the string block's fixed sections plus the two end
   offsets (the block's and the attrs blob's). 0 on success, -1 on any
   rejection. The block's own validity bitmap serves where MIZH / MIZL
   carry the header section, so there is no valid out-param. */
MIZU_EXT_INLINE int mizu_mizs_check(const void *base, size_t size,
                                  int64_t *n, int64_t *str_size,
                                  int64_t *attrs_size) {
  return mizu_ext_mizs_check_impl(base, size, n, str_size, attrs_size);
}
/** Validate the MIZL header at base and its directory's extent against
   the region: magic, the format flags word, every entry (mizu_ext_mizl_ent),
   and the header's validity pair, whose count totals the nulls across
   the leaves, so the directory entry count does not bound it; the sum of
   the atomic leaves' lengths does. 0 on success, -1 on any rejection. */
MIZU_EXT_INLINE int mizu_mizl_check(const void *base, size_t size,
                                  int64_t *n, int64_t *attrs_off,
                                  int64_t *attrs_size, int64_t valid[2]) {
  return mizu_ext_mizl_check_impl(base, size, n, attrs_off, attrs_size,
                                 valid);
}
/* mori-vendor: carve begin mizl-table */
/** The shared-reference table of an outermost MIZL root, which
   mizu_mizl_check and mizu_mizl_elem neither read nor reject. table
   receives {0, 0} when absent, else the record offset and the positive
   opaque-stream size: the flag and locator agree, the record is 64-byte
   aligned at or past the directory, and its prefix and stream fit the
   region. 0 on success, -1 on any rejection. */
MIZU_EXT_INLINE int mizu_mizl_table(const void *base, size_t size,
                                   int64_t table[2]) {
  return mizu_ext_mizl_table_impl(base, size, table);
}
/* mori-vendor: carve end mizl-table */
/** One bounds-checked MIZL directory entry (index i), with its
   validity-table pair: a {0, 0}/{0, -1} header state covers every leaf;
   otherwise the table's entry i is validated by the MIZH rule against
   the leaf's length. 0 on success, -1 on any rejection. */
MIZU_EXT_INLINE int mizu_mizl_elem(const void *base, size_t size, int64_t i,
                                 mizu_mizl_entry *elem) {
  return mizu_ext_mizl_elem_impl(base, size, i, elem);
}
/** The sentinels-to-bitmap scan: bit (bit_off + i) of bitmap records
   element i of src, 1 = present (the MIZS string block's convention);
   a type with no missing sentinel is all-present. Returns the null
   count. */
MIZU_EXT_INLINE uint64_t mizu_na_build(int type, uint8_t *bitmap,
                                     const void *src, uint64_t n,
                                     uint64_t bit_off) {
  return mizu_ext_na_build_impl(type, bitmap, src, n, bit_off);
}
/** The bitmap-to-sentinels copy: n elements land at dst, the clear bits'
   elements written as the wire type's missing sentinel. Returns the
   null count. */
MIZU_EXT_INLINE uint64_t mizu_na_apply(int type, void *dst, const void *src,
                                     const uint8_t *bitmap, uint64_t n) {
  return mizu_ext_na_apply_impl(type, dst, src, bitmap, n);
}
#endif

// The interchange stream ('I') ---------------------------------------------------

/** The byte-level half of DESIGN.md's Interchange codec section: a
   validating pull cursor (mizu_ix_open / mizu_ix_next / mizu_ix_end, in
   src/interop.c) and the dual-form emit helpers below, shared by every
   binding so the wire grammar has exactly one implementation. The cursor
   owns bounds, the depth cap, UTF-8 validity, MIZT geometry, the container
   arity accounting (a task is one element of kind-determined arity), and the
   informative unknown-tag / unknown-version / unknown-kind declines,
   recording them in the thread-local error slot
   (mizu_last_error_message). A binding keeps only a builder, allocating a
   native object per item, and a value walk emitting through the put
   helpers; the golden corpus (tests/interop/) certifies the grammar once
   here. */

#define MIZU_IX_VERSION 0x01u
#define MIZU_IX_DEPTH_MAX 64
#define MIZU_IX_TAG8_SIZE 9u

MIZU_STATIC_ASSERT(MIZU_IX_TAG8_SIZE == 1u + sizeof(uint64_t),
                   "a tag8 item is one tag byte plus one u64");

/** The wire tags (DESIGN.md's tag table). */
enum {
  MIZU_IX_TAG_NIL   = 0x00,
  MIZU_IX_TAG_LGL1  = 0x01,
  MIZU_IX_TAG_INT   = 0x02,
  MIZU_IX_TAG_REAL  = 0x03,
  MIZU_IX_TAG_STR   = 0x04,
  MIZU_IX_TAG_BYTES = 0x05,
  MIZU_IX_TAG_LGLV  = 0x06,
  MIZU_IX_TAG_INTV  = 0x07,
  MIZU_IX_TAG_REALV = 0x08,
  MIZU_IX_TAG_CPLXV = 0x09,
  MIZU_IX_TAG_RAWV  = 0x0a,
  MIZU_IX_TAG_STRV  = 0x0b,
  MIZU_IX_TAG_LIST  = 0x0c,
  MIZU_IX_TAG_DICT  = 0x0d,
  MIZU_IX_TAG_I64V  = 0x0e,
  MIZU_IX_TAG_ATTR  = 0x0f,
  MIZU_IX_TAG_CPLX  = 0x10,
  MIZU_IX_TAG_ERR   = 0x11,
  MIZU_IX_TAG_TASK  = 0x12,
  MIZU_IX_TAG_REF   = 0x13,
  MIZU_IX_TAG_TENSOR = 0x14
};

#define MIZU_IX_LGL_NA 2

MIZU_STATIC_ASSERT(MIZU_IX_LGL_NA == 2,
                   "the logical scalar's NA value keeps its wire byte");

/** Cursor-less task-stream peeks: the complete stream's two-byte 'I' header
   precedes these offsets. The emit helper indexes its task item by subtracting
   MIZU_IX_TASK_OFF_TAG. */
#define MIZU_IX_TASK_OFF_TAG    2u
#define MIZU_IX_TASK_OFF_TARGET 3u
#define MIZU_IX_TASK_OFF_KIND   4u

enum {
  MIZU_IX_TASK_NAME = 0,
  MIZU_IX_TASK_SOURCE = 1,
  MIZU_IX_TASK_RUNNER = 2,
  MIZU_IX_TASK_KIND_N = 3
};

MIZU_STATIC_ASSERT(MIZU_IX_TASK_OFF_TAG == 2 && MIZU_IX_TASK_OFF_TARGET == 3 &&
                   MIZU_IX_TASK_OFF_KIND == 4 && MIZU_IX_TASK_NAME == 0 &&
                   MIZU_IX_TASK_SOURCE == 1 && MIZU_IX_TASK_RUNNER == 2 &&
                   MIZU_IX_TASK_KIND_N == 3,
                   "task peek offsets and kind bytes keep their wire values");

#define MIZU_IX_RUNNER_GEN_SHIFT 32

MIZU_STATIC_ASSERT(MIZU_IX_RUNNER_GEN_SHIFT == 32,
                   "runner ordinal and generation each own one u32 lane");

MIZU_EXT_INLINE int64_t mizu_ext_ix_runner_gen_pack_impl(uint32_t ordinal,
                                                         uint32_t generation) {
  const uint64_t bits = ((uint64_t) ordinal << MIZU_IX_RUNNER_GEN_SHIFT) |
                        ((uint64_t) generation & UINT32_MAX);
  int64_t word;
  memcpy(&word, &bits, sizeof word);
  return word;
}

MIZU_EXT_INLINE void mizu_ext_ix_runner_gen_unpack_impl(int64_t word,
                                                        uint32_t *ordinal,
                                                        uint32_t *generation) {
  uint64_t bits;
  memcpy(&bits, &word, sizeof bits);
  *ordinal = (uint32_t) (bits >> MIZU_IX_RUNNER_GEN_SHIFT);
  *generation = (uint32_t) (bits & UINT32_MAX);
}

/** What mizu_ix_next yields. A scalar carries its value; STR1 (the 0x04
   scalar) and STR (a bare string: an strv element or a dict key, key set
   to 1 for the latter) carry a UTF-8-validated span, na set on the -1 form
   (keys are never na); BYTES and VEC carry a (ptr, count) span already
   bounds-checked; STRV / LIST / DICT / ATTR are counted begins whose
   elements arrive as following items (a dict's keys as STR items); ERR
   carries its fields (top level only); TASK is a header item whose
   kind-determined arity (count) of fields arrive as ordinary items; REF
   carries the region identifier span (ptr, len), bounds-checked with the
   content opaque to the cursor (the resolver owns the identifier rules);
   TENSOR carries a validated MIZT layout as a borrowed (ptr, count) byte
   span whose count equals the layout's total. */
enum {
  MIZU_IX_NIL = 0,
  MIZU_IX_LGL,          /**< u64[0]: 0, 1, or 2 (NA) */
  MIZU_IX_INT,          /**< u64[0]: the i64 */
  MIZU_IX_REAL,         /**< u64[0]: the f64 bits */
  MIZU_IX_CPLX,         /**< u64[0..1]: the re / im f64 bits */
  MIZU_IX_STR1,         /**< the 0x04 string scalar */
  MIZU_IX_STR,          /**< a bare string (strv element, or dict key: key=1) */
  MIZU_IX_BYTES,        /**< the 0x05 bytes scalar */
  MIZU_IX_VEC,          /**< 0x06-0x0a, 0x0e: type is the MIZU_TYPE_* tag */
  MIZU_IX_STRV,         /**< begin: count STR items follow */
  MIZU_IX_LIST,         /**< begin: count value items follow */
  MIZU_IX_DICT,         /**< begin: count (STR key, value) pairs follow */
  MIZU_IX_ATTR,         /**< begin: one value item, then one DICT begin */
  MIZU_IX_ERR,          /**< the err fields; legal at the top level only */
  MIZU_IX_TASK,         /**< header: count fields follow as ordinary items */
  MIZU_IX_REF,          /**< the 0x13 region identifier span (ptr, len) */
  MIZU_IX_TENSOR        /**< the 0x14 validated MIZT byte span (ptr, count) */
};

typedef struct mizu_ix_item_s {
  uint32_t kind;        /**< MIZU_IX_* */
  uint32_t type;        /**< VEC / TENSOR: the MIZU_TYPE_* wire type */
  int na;               /**< STR1 / STR: the -1 (NA) form */
  int key;              /**< STR: a dict key (an strv element has 0) */
  const unsigned char *ptr;  /**< STR1 / STR / BYTES / VEC / REF / TENSOR:
   the data span */
  uint64_t len;         /**< STR1 / STR / REF: the span's byte length */
  uint64_t count;       /**< BYTES / VEC / STRV / LIST / DICT: the element
   (pair) count; TASK: the field arity; TENSOR: the MIZT byte count */
  uint64_t u64[2];      /**< LGL: u64[0] in {0, 1, 2}; INT / REAL: u64[0];
   CPLX: both; TASK: u64[0] = submitter identity */
  uint32_t target;      /**< TASK: the target language byte */
  uint32_t task_kind;   /**< TASK: the kind byte */
  uint32_t err_flags;   /**< ERR: bit 0 = index present */
  uint64_t err_index;   /**< ERR: valid when err_flags bit 0 is set */
  struct { const unsigned char *ptr; uint64_t len; } err_str[3];
                        /** ERR: type, message, detail */
} mizu_ix_item;

/** The pull cursor. Stack-allocated by the caller; the frame stack is the
   depth cap's accounting: the container frames (LIST / DICT / ATTR / TASK,
   the dict's remaining counting keys and values alike) count toward the
   cap, while an STRV frame is a leaf — nothing opens under it — and rides
   the one slot past it, so a string vector at depth 64 reads. */
typedef struct mizu_ix_s {
  const unsigned char *p;
  const unsigned char *end;
  uint32_t depth;
  int done;             /**< the root value completed */
  int err;              /**< latched: all later calls fail */
  struct {
    uint32_t kind;      /**< the MIZU_IX_* begin kind */
    uint64_t remaining; /**< items owned at this level */
  } stack[MIZU_IX_DEPTH_MAX + 1];
} mizu_ix;

/** Open a cursor over a whole stream: the magic and version checks, the
   unknown version taking the informative "the peer uses a newer format"
   decline. The stream is borrowed, never copied: buf must outlive the
   cursor, and item spans (mizu_ix_item.ptr) point into it. MIZU_OK, or
   MIZU_ERR with the error in the TLS slot. */
MIZU_API mizu_status mizu_ix_open(mizu_ix *cur, const void *buf, size_t len);
/** The next item: bounds, depth, UTF-8 and grammar checks per the spec.
   MIZU_OK and *item filled, or MIZU_ERR with the informative text in the
   TLS slot (an unknown tag or task kind declines as "the peer uses a
   newer format", never a bare corrupt-stream error). */
MIZU_API mizu_status mizu_ix_next(mizu_ix *cur, mizu_ix_item *item);
/** The finishing check: exactly one value per stream. Fails on a
   truncated root value or on bytes past it. */
MIZU_API mizu_status mizu_ix_end(mizu_ix *cur);
/** Consume one complete value at the cursor's position without building
   it, reporting its byte span: *start points into the stream (borrowed,
   exactly as item spans are) and *len is the value's encoded byte
   length, so a binding can stash a subtree verbatim or re-emit it
   without a decode. MIZU_OK, or MIZU_ERR with the error in the TLS slot
   (the cursor latches as usual). */
MIZU_API mizu_status mizu_ix_skip(mizu_ix *cur, const unsigned char **start,
                                  size_t *len);

/** The task-stream decode shim (DESIGN.md's byte-shape helper registry):
   the per-field shape checks every task-stream decode shares, once.
   Exported only, since it wraps the cursor and records through the TLS
   slot, the cursor's own form. mizu_ixt_open opens the cursor, pulls the
   first item and requires the TASK header with task_kind <= max_kind, the
   decode site's ceiling within the cursor's registry, so a runner stream
   at the exec decode fails informatively instead of misparsing. On
   success *item is the header item, the submitter identity riding
   item->u64[0]; the binding stashes it by its own discipline. Every
   failure is MIZU_ERR with the text in the thread-local slot. */
MIZU_API mizu_status mizu_ixt_open(mizu_ix *cur, const void *buf,
                                   size_t len, mizu_ix_item *item,
                                   int max_kind);
/** The next item must be a non-NA STR1 (the 0x04 code string). */
MIZU_API mizu_status mizu_ixt_want_code(mizu_ix *cur, mizu_ix_item *item);
/** The next item must be a LIST begin (the positional field). */
MIZU_API mizu_status mizu_ixt_want_list(mizu_ix *cur, mizu_ix_item *item);
/** The next item must be a DICT begin (the named field). */
MIZU_API mizu_status mizu_ixt_want_dict(mizu_ix *cur, mizu_ix_item *item);

/** The err framer's budget constants (mizu_ix_write_err below), the wire
   authority for the bounded err item: magic + version + tag + flags +
   index + three counted lengths of headroom, and the type span's share
   cap. */
#define MIZU_IX_ERR_HAS_INDEX 1u
#define MIZU_IX_ERR_OVERHEAD (2u + 1u + 2u + 8u + 3u * 4u)
#define MIZU_IX_ERR_TYPE_SHARE 128u

MIZU_STATIC_ASSERT(MIZU_IX_ERR_OVERHEAD == 25u &&
                   MIZU_IX_ERR_HAS_INDEX == 1u && MIZU_POOL_SLOT_MIN == 128u,
                   "the bounded error stream keeps its fixed wire geometry");
MIZU_STATIC_ASSERT(MIZU_POOL_SLOT_MIN - sizeof(mizu_rs_hdr) >=
                     MIZU_IX_ERR_OVERHEAD &&
                   MIZU_POOL_SLOT_MIN - sizeof(mizu_entry_hdr) >=
                     MIZU_IX_ERR_OVERHEAD,
                   "the minimum pool payloads hold a bounded error stream");
MIZU_STATIC_ASSERT(MIZU_POOL_SLOT_MIN - sizeof(mizu_rs_hdr) >= MIZU_NAME_MAX &&
                   MIZU_POOL_SLOT_MIN - sizeof(mizu_entry_hdr) >= MIZU_NAME_MAX,
                   "the minimum pool payloads hold a spill region name");

/** Maximum inline reservation for a REF leaf carrying a mizu region name. */
#define MIZU_IX_REF_RESERVE (2u + (MIZU_NAME_MAX - 1u))

/** The attribute vocabulary (DESIGN.md's byte-shape helper registry): the
   shape whitelist's wire strings: attr keys, class strings and difftime
   units. The set is append-only: a rename is a wire change; a later
   whitelist shape adds rows. Lengths ride sizeof - 1 at the call sites
   that pass one. */
#define MIZU_IX_ATTR_LIST(X) \
  X(MIZU_IX_ATTR_NAMES, "names") \
  X(MIZU_IX_ATTR_LEVELS, "levels") \
  X(MIZU_IX_ATTR_DIM, "dim") \
  X(MIZU_IX_ATTR_DIMNAMES, "dimnames") \
  X(MIZU_IX_ATTR_CLASS, "class") \
  X(MIZU_IX_ATTR_UNITS, "units") \
  X(MIZU_IX_ATTR_ROWNAMES, "row.names") \
  X(MIZU_IX_ATTR_TZONE, "tzone") \
  X(MIZU_IX_ATTR_TSCALE, "tscale") \
  X(MIZU_IX_ATTR_U64, "u64") \
  X(MIZU_IX_ATTR_TSP, "tsp")

#define MIZU_EXT_IX_ATTR_DEFINE(key, literal) \
  static const char key[] = literal;
MIZU_IX_ATTR_LIST(MIZU_EXT_IX_ATTR_DEFINE)
#undef MIZU_EXT_IX_ATTR_DEFINE

#define MIZU_IX_ATTR_RESERVED_LIST(X) MIZU_IX_ATTR_LIST(X)

#define MIZU_EXT_IX_ATTR_SIZE_ASSERT(key, literal) \
  MIZU_STATIC_ASSERT(sizeof(key) == sizeof(literal), \
                     "reserved attribute definitions keep their spellings");
MIZU_IX_ATTR_RESERVED_LIST(MIZU_EXT_IX_ATTR_SIZE_ASSERT)
#undef MIZU_EXT_IX_ATTR_SIZE_ASSERT

#define MIZU_IX_CLASS_FACTOR    "factor"
#define MIZU_IX_CLASS_ORDERED   "ordered"
#define MIZU_IX_CLASS_DATE      "Date"
#define MIZU_IX_CLASS_POSIXCT   "POSIXct"
#define MIZU_IX_CLASS_POSIXT    "POSIXt"
#define MIZU_IX_CLASS_DIFFTIME  "difftime"
#define MIZU_IX_CLASS_DATAFRAME "data.frame"
#define MIZU_IX_CLASS_TABLE     "table"

#define MIZU_IX_UNIT_SECS  "secs"
#define MIZU_IX_UNIT_MINS  "mins"
#define MIZU_IX_UNIT_HOURS "hours"
#define MIZU_IX_UNIT_DAYS  "days"
#define MIZU_IX_UNIT_WEEKS "weeks"

/** The byte-shape helpers' bodies (DESIGN.md's byte-shape helper
   registry): pure byte math over the wire constants, dual-form below. */

MIZU_EXT_INLINE int mizu_ext_ix_utf8_valid_impl(const void *s, size_t n) {
  /** Strict RFC 3629: rejects overlong forms, surrogates, and code points
     past U+10FFFF. The empty span is valid. */
  const unsigned char *b = (const unsigned char *) s;
  size_t i = 0;
  while (i < n) {
    const unsigned char c = b[i];
    if (c < 0x80) {
      i++;
    } else if (c < 0xC2 || c >= 0xF5) {   /* stray cont., overlong, or
                                             past U+10FFFF */
      return 0;
    } else if (c < 0xE0) {             /* 2 bytes */
      if (i + 2 > n || (b[i + 1] & 0xC0) != 0x80) return 0;
      i += 2;
    } else if (c < 0xF0) {             /* 3 bytes */
      if (i + 3 > n || (b[i + 1] & 0xC0) != 0x80 ||
          (b[i + 2] & 0xC0) != 0x80) return 0;
      if (c == 0xE0 && b[i + 1] < 0xA0) return 0;   /* overlong */
      if (c == 0xED && b[i + 1] >= 0xA0) return 0;  /* surrogate */
      i += 3;
    } else {                           /* 4 bytes: 0xF0..0xF4 */
      if (i + 4 > n || (b[i + 1] & 0xC0) != 0x80 ||
          (b[i + 2] & 0xC0) != 0x80 || (b[i + 3] & 0xC0) != 0x80)
        return 0;
      if (c == 0xF0 && b[i + 1] < 0x90) return 0;   /* overlong */
      if (c == 0xF4 && b[i + 1] > 0x8F) return 0;   /* > U+10FFFF */
      i += 4;
    }
  }
  return 1;
}

MIZU_EXT_INLINE int mizu_ext_ix_tag_of_impl(int wire_type) {
  /** The wire-type -> vector-tag mapping; 0 (MIZU_IX_TAG_NIL, never a
     vector tag) for any other input. */
  switch (wire_type) {
  case MIZU_TYPE_LGL:   return MIZU_IX_TAG_LGLV;
  case MIZU_TYPE_INT:   return MIZU_IX_TAG_INTV;
  case MIZU_TYPE_REAL:  return MIZU_IX_TAG_REALV;
  case MIZU_TYPE_CPLX:  return MIZU_IX_TAG_CPLXV;
  case MIZU_TYPE_RAW:   return MIZU_IX_TAG_RAWV;
  case MIZU_TYPE_INT64: return MIZU_IX_TAG_I64V;
  /* A tensor has no fixed-width vector tag; its layout carries the dtype. */
  case MIZU_TYPE_TENSOR:
  default:              return MIZU_IX_TAG_NIL;
  }
}

MIZU_EXT_INLINE int mizu_ext_ix_attr_reserved_impl(const char *key,
                                                   size_t len) {
#define MIZU_EXT_IX_ATTR_RESERVED_ROW(key, literal) key,
  static const char *const reserved[] = {
    MIZU_IX_ATTR_RESERVED_LIST(MIZU_EXT_IX_ATTR_RESERVED_ROW)
  };
#undef MIZU_EXT_IX_ATTR_RESERVED_ROW
  for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
    if (strlen(reserved[i]) == len && memcmp(key, reserved[i], len) == 0)
      return 1;
  return 0;
}

/** The interop emit helpers' bodies (the interchange stream section
   below): every count and value follows its tag byte directly at
   unaligned offsets, little-endian, so writes are memcpy, never casts. */

MIZU_EXT_INLINE size_t mizu_ext_ix_put_header_impl(unsigned char *dst) {
  if (dst != NULL) {
    dst[0] = (unsigned char) MIZU_INTEROP_MAGIC;
    dst[1] = (unsigned char) MIZU_IX_VERSION;
  }
  return 2;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_tag8_impl(unsigned char *dst,
                                                uint32_t tag, uint64_t v) {
  /** tag + one trailing u64: the vector/container/bytes wire shape */
  if (dst != NULL) {
    dst[0] = (unsigned char) tag;
    memcpy(dst + 1, &v, 8);
  }
  return MIZU_IX_TAG8_SIZE;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_nil_impl(unsigned char *dst) {
  if (dst != NULL) dst[0] = MIZU_IX_TAG_NIL;
  return 1;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_lgl_impl(unsigned char *dst,
                                               int value) {
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_LGL1;
    dst[1] = (unsigned char) value;
  }
  return 2;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_int_impl(unsigned char *dst,
                                               int64_t value) {
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_INT;
    memcpy(dst + 1, &value, 8);
  }
  return MIZU_IX_TAG8_SIZE;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_real_impl(unsigned char *dst,
                                                double value) {
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_REAL;
    memcpy(dst + 1, &value, 8);
  }
  return MIZU_IX_TAG8_SIZE;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_cplx_impl(unsigned char *dst,
                                                double re, double im) {
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_CPLX;
    memcpy(dst + 1, &re, 8);
    memcpy(dst + 9, &im, 8);
  }
  return 17;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_str_impl(unsigned char *dst,
                                               const void *s, int32_t len) {
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_STR;
    memcpy(dst + 1, &len, 4);
    if (len > 0) memcpy(dst + 5, s, (size_t) len);
  }
  return (size_t) 5 + (len > 0 ? (size_t) len : 0);
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_bytes_impl(unsigned char *dst,
                                                 const void *data,
                                                 uint64_t count) {
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_BYTES;
    memcpy(dst + 1, &count, 8);
    if (count != 0) memcpy(dst + 9, data, (size_t) count);
  }
  return (size_t) 9 + (size_t) count;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_vec_impl(unsigned char *dst,
                                               int wire_type,
                                               const void *data,
                                               uint64_t count) {
  const int tag = mizu_ext_ix_tag_of_impl(wire_type);
  if (tag == MIZU_IX_TAG_NIL) return 0;
  const size_t elt = mizu_type_elt_size(wire_type);
  if (dst != NULL) {
    dst[0] = (unsigned char) tag;
    memcpy(dst + 1, &count, 8);
    if (count != 0) memcpy(dst + 9, data, (size_t) count * elt);
  }
  return (size_t) 9 + (size_t) count * elt;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_strv_begin_impl(unsigned char *dst,
                                                      uint64_t count) {
  return mizu_ext_ix_put_tag8_impl(dst, MIZU_IX_TAG_STRV, count);
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_strelt_impl(unsigned char *dst,
                                                  const void *s,
                                                  int32_t len) {
  if (dst != NULL) {
    memcpy(dst, &len, 4);
    if (len > 0) memcpy(dst + 4, s, (size_t) len);
  }
  return (size_t) 4 + (len > 0 ? (size_t) len : 0);
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_list_begin_impl(unsigned char *dst,
                                                      uint64_t count) {
  return mizu_ext_ix_put_tag8_impl(dst, MIZU_IX_TAG_LIST, count);
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_dict_begin_impl(unsigned char *dst,
                                                      uint64_t count) {
  return mizu_ext_ix_put_tag8_impl(dst, MIZU_IX_TAG_DICT, count);
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_key_impl(unsigned char *dst,
                                               const void *s, uint32_t len) {
  if (dst != NULL) {
    memcpy(dst, &len, 4);
    if (len != 0) memcpy(dst + 4, s, (size_t) len);
  }
  return (size_t) 4 + (size_t) len;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_attr_impl(unsigned char *dst) {
  if (dst != NULL) dst[0] = MIZU_IX_TAG_ATTR;
  return 1;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_err_impl(unsigned char *dst,
                                               int has_index, uint64_t index,
                                               const void *type,
                                               uint32_t type_len,
                                               const void *message,
                                               uint32_t message_len,
                                               const void *detail,
                                               uint32_t detail_len) {
  if (dst != NULL) {
    const uint16_t flags =
      (uint16_t) (has_index != 0 ? MIZU_IX_ERR_HAS_INDEX : 0u);
    dst[0] = MIZU_IX_TAG_ERR;
    memcpy(dst + 1, &flags, 2);
    size_t off = 3;
    if (has_index) {
      memcpy(dst + off, &index, 8);
      off += 8;
    }
    const void *strs[3] = { type, message, detail };
    const uint32_t lens[3] = { type_len, message_len, detail_len };
    for (int i = 0; i < 3; i++) {
      memcpy(dst + off, &lens[i], 4);
      off += 4;
      if (lens[i] != 0) {
        memcpy(dst + off, strs[i], (size_t) lens[i]);
        off += (size_t) lens[i];
      }
    }
    return off;
  }
  return (size_t) 3 + (has_index ? 8 : 0) +
         (size_t) 12 + (size_t) type_len + (size_t) message_len +
         (size_t) detail_len;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_task_impl(unsigned char *dst,
                                                int target, int kind,
                                                uint64_t ident) {
  if (dst != NULL) {
    const uint16_t zero = 0;
    dst[0] = MIZU_IX_TAG_TASK;
    dst[MIZU_IX_TASK_OFF_TARGET - MIZU_IX_TASK_OFF_TAG] =
      (unsigned char) target;
    dst[MIZU_IX_TASK_OFF_KIND - MIZU_IX_TASK_OFF_TAG] = (unsigned char) kind;
    memcpy(dst + 3, &zero, 2);
    memcpy(dst + 5, &ident, 8);
  }
  return 13;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_put_ref_impl(unsigned char *dst,
                                                const void *name,
                                                uint32_t name_len) {
  /** tag + u8 length + identifier bytes; 0 is malformed on the wire, so
     the helper refuses it the put_vec way (0 returned, nothing written) */
  if (name_len == 0 || name_len > MIZU_REF_ID_MAX) return 0;
  if (dst != NULL) {
    dst[0] = MIZU_IX_TAG_REF;
    dst[1] = (unsigned char) name_len;
    memcpy(dst + 2, name, (size_t) name_len);
  }
  return (size_t) 2 + name_len;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_err_floor_impl(const void *s, size_t n,
                                                  size_t share) {
  /** The UTF-8-boundary floor: n itself within share, else the largest
     len <= share that does not split a multi-byte sequence. */
  if (n <= share) return n;
  const unsigned char *b = (const unsigned char *) s;
  size_t len = share;
  while (len > 0 && (b[len] & 0xC0) == 0x80) len--;
  return len;
}

MIZU_EXT_INLINE size_t mizu_ext_ix_write_err_impl(
    unsigned char *dst, uint32_t inline_max,
    const void *type, size_t type_n,
    const void *msg, size_t msg_n,
    const void *detail, size_t detail_n,
    int has_index, uint64_t index) {
  /** The bounded budget (DESIGN.md's err framer): type capped at its
     share, message at half the inline budget, detail at what remains,
     each floored at a UTF-8 boundary, so the stream fits the slot by
     construction (inline_max >= MIZU_IX_ERR_OVERHEAD) and the writer
     cannot fail. The spans are valid UTF-8 by the caller's guarantee. */
  const size_t budget = inline_max;
  const size_t avail =
    budget > MIZU_IX_ERR_OVERHEAD ? budget - MIZU_IX_ERR_OVERHEAD : 0;
  size_t cap =
    avail < MIZU_IX_ERR_TYPE_SHARE ? avail : MIZU_IX_ERR_TYPE_SHARE;
  const size_t tn = mizu_ext_ix_err_floor_impl(type, type_n, cap);
  cap = budget / 2;
  if (cap > avail - tn) cap = avail - tn;
  const size_t mn = mizu_ext_ix_err_floor_impl(msg, msg_n, cap);
  const size_t dn =
    mizu_ext_ix_err_floor_impl(detail, detail_n, avail - tn - mn);
  size_t n = mizu_ext_ix_put_header_impl(dst);
  n += mizu_ext_ix_put_err_impl(dst != NULL ? dst + n : NULL, has_index,
                                index, type, (uint32_t) tn, msg,
                                (uint32_t) mn, detail, (uint32_t) dn);
  return n;
}

#ifdef MIZU_EXT_NO_INLINES
MIZU_API int mizu_ix_utf8_valid(const void *s, size_t n);
MIZU_API int mizu_ix_tag_of(int wire_type);
MIZU_API int mizu_ix_attr_reserved(const char *key, size_t len);
MIZU_API size_t mizu_ix_put_header(unsigned char *dst);
MIZU_API size_t mizu_ix_put_nil(unsigned char *dst);
MIZU_API size_t mizu_ix_put_lgl(unsigned char *dst, int value);
MIZU_API size_t mizu_ix_put_int(unsigned char *dst, int64_t value);
MIZU_API size_t mizu_ix_put_real(unsigned char *dst, double value);
MIZU_API size_t mizu_ix_put_cplx(unsigned char *dst, double re, double im);
MIZU_API size_t mizu_ix_put_str(unsigned char *dst, const void *s,
                              int32_t len);
MIZU_API size_t mizu_ix_put_bytes(unsigned char *dst, const void *data,
                                uint64_t count);
MIZU_API size_t mizu_ix_put_vec(unsigned char *dst, int wire_type,
                              const void *data, uint64_t count);
MIZU_API size_t mizu_ix_put_strv_begin(unsigned char *dst, uint64_t count);
MIZU_API size_t mizu_ix_put_strelt(unsigned char *dst, const void *s,
                                 int32_t len);
MIZU_API size_t mizu_ix_put_list_begin(unsigned char *dst, uint64_t count);
MIZU_API size_t mizu_ix_put_dict_begin(unsigned char *dst, uint64_t count);
MIZU_API size_t mizu_ix_put_key(unsigned char *dst, const void *s,
                              uint32_t len);
MIZU_API size_t mizu_ix_put_attr(unsigned char *dst);
MIZU_API size_t mizu_ix_put_err(unsigned char *dst, int has_index,
                              uint64_t index,
                              const void *type, uint32_t type_len,
                              const void *message, uint32_t message_len,
                              const void *detail, uint32_t detail_len);
MIZU_API size_t mizu_ix_put_task(unsigned char *dst, int target, int kind,
                               uint64_t ident);
MIZU_API int64_t mizu_ix_runner_gen_pack(uint32_t ordinal,
                                         uint32_t generation);
MIZU_API void mizu_ix_runner_gen_unpack(int64_t word, uint32_t *ordinal,
                                        uint32_t *generation);
MIZU_API size_t mizu_ix_put_ref(unsigned char *dst, const void *name,
                              uint32_t name_len);
MIZU_API size_t mizu_ix_write_err(unsigned char *dst, uint32_t inline_max,
                                  const void *type, size_t type_n,
                                  const void *msg, size_t msg_n,
                                  const void *detail, size_t detail_n,
                                  int has_index, uint64_t index);
#else
/** The emit helpers: each returns its byte count, writing only when dst
   is not NULL, so a binding's two-pass walk sizes (dst NULL) and writes
   through the same byte-level code. The write pass relies on the size
   pass's count, so no limit is carried. Bodies are impl delegations, the
   dual-form single-sourcing discipline. */
/** Strict RFC 3629 UTF-8 validation: 1 when the n bytes at s are a
   well-formed byte sequence (shortest forms only, no surrogates, no code
   point past U+10FFFF), 0 otherwise. The empty span is valid; s shall be
   NULL only when n is 0. A pure predicate: O(n), no allocation, no error
   record. */
MIZU_EXT_INLINE int mizu_ix_utf8_valid(const void *s, size_t n) {
  return mizu_ext_ix_utf8_valid_impl(s, n);
}
/** The wire-type -> vector-tag mapping: MIZU_TYPE_LGL / INT / REAL / CPLX
   / RAW / INT64 -> 0x06 / 0x07 / 0x08 / 0x09 / 0x0a / 0x0e; any other
   input returns 0 (MIZU_IX_TAG_NIL, never a vector tag, so the failure
   is distinguishable from every mapping). */
MIZU_EXT_INLINE int mizu_ix_tag_of(int wire_type) {
  return mizu_ext_ix_tag_of_impl(wire_type);
}
/** The reserved attribute keys: every MIZU_IX_ATTR_* key (the whitelist
   vocabulary and "tsp"): 1 when the (key, len) span names one, 0
   otherwise. An extended frame dict's extra keys must all pass here:
   the whitelist keys would shadow the canonical pairs, and "tsp" is a
   key R validates at apply (a bad one longjmps mid-read). */
MIZU_EXT_INLINE int mizu_ix_attr_reserved(const char *key, size_t len) {
  return mizu_ext_ix_attr_reserved_impl(key, len);
}
MIZU_EXT_INLINE size_t mizu_ix_put_header(unsigned char *dst) {
  return mizu_ext_ix_put_header_impl(dst);
}
MIZU_EXT_INLINE size_t mizu_ix_put_nil(unsigned char *dst) {
  return mizu_ext_ix_put_nil_impl(dst);
}
/** value on the wire: 0, 1, or 2 (NA). */
MIZU_EXT_INLINE size_t mizu_ix_put_lgl(unsigned char *dst, int value) {
  return mizu_ext_ix_put_lgl_impl(dst, value);
}
MIZU_EXT_INLINE size_t mizu_ix_put_int(unsigned char *dst, int64_t value) {
  return mizu_ext_ix_put_int_impl(dst, value);
}
/** real and cplx take doubles and memcpy them: NaN payloads are
   bitwise-preserved. */
MIZU_EXT_INLINE size_t mizu_ix_put_real(unsigned char *dst, double value) {
  return mizu_ext_ix_put_real_impl(dst, value);
}
MIZU_EXT_INLINE size_t mizu_ix_put_cplx(unsigned char *dst, double re,
                                      double im) {
  return mizu_ext_ix_put_cplx_impl(dst, re, im);
}
/** The 0x04 string scalar; len -1 is NA (s may then be NULL). */
MIZU_EXT_INLINE size_t mizu_ix_put_str(unsigned char *dst, const void *s,
                                     int32_t len) {
  return mizu_ext_ix_put_str_impl(dst, s, len);
}
MIZU_EXT_INLINE size_t mizu_ix_put_bytes(unsigned char *dst,
                                       const void *data, uint64_t count) {
  return mizu_ext_ix_put_bytes_impl(dst, data, count);
}
/** The fixed-width vector tags: wire_type one of MIZU_TYPE_LGL / INT /
   REAL / CPLX / RAW / INT64 (any other returns 0; the bindings pass
   only the six). */
MIZU_EXT_INLINE size_t mizu_ix_put_vec(unsigned char *dst, int wire_type,
                                     const void *data, uint64_t count) {
  return mizu_ext_ix_put_vec_impl(dst, wire_type, data, count);
}
MIZU_EXT_INLINE size_t mizu_ix_put_strv_begin(unsigned char *dst,
                                            uint64_t count) {
  return mizu_ext_ix_put_strv_begin_impl(dst, count);
}
/** A bare strv element; len -1 is NA. */
MIZU_EXT_INLINE size_t mizu_ix_put_strelt(unsigned char *dst, const void *s,
                                        int32_t len) {
  return mizu_ext_ix_put_strelt_impl(dst, s, len);
}
MIZU_EXT_INLINE size_t mizu_ix_put_list_begin(unsigned char *dst,
                                            uint64_t count) {
  return mizu_ext_ix_put_list_begin_impl(dst, count);
}
MIZU_EXT_INLINE size_t mizu_ix_put_dict_begin(unsigned char *dst,
                                            uint64_t count) {
  return mizu_ext_ix_put_dict_begin_impl(dst, count);
}
/** A bare dict key: never NA, so the length is unsigned. */
MIZU_EXT_INLINE size_t mizu_ix_put_key(unsigned char *dst, const void *s,
                                     uint32_t len) {
  return mizu_ext_ix_put_key_impl(dst, s, len);
}
MIZU_EXT_INLINE size_t mizu_ix_put_attr(unsigned char *dst) {
  return mizu_ext_ix_put_attr_impl(dst);
}
MIZU_EXT_INLINE size_t mizu_ix_put_err(unsigned char *dst, int has_index,
                                     uint64_t index,
                                     const void *type, uint32_t type_len,
                                     const void *message,
                                     uint32_t message_len,
                                     const void *detail,
                                     uint32_t detail_len) {
  return mizu_ext_ix_put_err_impl(dst, has_index, index, type, type_len,
                                 message, message_len, detail, detail_len);
}
/** The task header: target language byte, kind byte, the reserved u16
   flags written zero, then the submitter identity. */
MIZU_EXT_INLINE size_t mizu_ix_put_task(unsigned char *dst, int target,
                                      int kind, uint64_t ident) {
  return mizu_ext_ix_put_task_impl(dst, target, kind, ident);
}
/** The runner ordinal / morsel generation pair's exact i64 bit pattern. */
MIZU_EXT_INLINE int64_t mizu_ix_runner_gen_pack(uint32_t ordinal,
                                                uint32_t generation) {
  return mizu_ext_ix_runner_gen_pack_impl(ordinal, generation);
}
MIZU_EXT_INLINE void mizu_ix_runner_gen_unpack(int64_t word, uint32_t *ordinal,
                                               uint32_t *generation) {
  mizu_ext_ix_runner_gen_unpack_impl(word, ordinal, generation);
}
/** The ref leaf: the region identifier span (1-255 bytes; 0 returns 0). */
MIZU_EXT_INLINE size_t mizu_ix_put_ref(unsigned char *dst, const void *name,
                                     uint32_t name_len) {
  return mizu_ext_ix_put_ref_impl(dst, name, name_len);
}
/** A complete 'I' err stream in one call: the two-byte header, then the
   0x11 err item, under the bounded budget (DESIGN.md's err framer):
   type truncated at MIZU_IX_ERR_TYPE_SHARE, message at half the inline
   budget, detail at what remains, each cut at a UTF-8 boundary.
   inline_max shall be at least MIZU_IX_ERR_OVERHEAD; the return is then
   at most inline_max, so the caller stamps INLINE with the keeperless
   claim and the writer cannot fail. The three spans shall be valid
   UTF-8; the framer never validates. A NULL dst is the size query. */
MIZU_EXT_INLINE size_t mizu_ix_write_err(unsigned char *dst,
                                         uint32_t inline_max,
                                         const void *type, size_t type_n,
                                         const void *msg, size_t msg_n,
                                         const void *detail, size_t detail_n,
                                         int has_index, uint64_t index) {
  return mizu_ext_ix_write_err_impl(dst, inline_max, type, type_n, msg,
                                    msg_n, detail, detail_n, has_index,
                                    index);
}
#endif

// The Arrow frame writer (arrow.c) -----------------------------------------------

/** The Arrow C Data Interface structs, defined per the spec under its two
   include guards (the layout is frozen ABI; no headers, no dependency):
   ArrowSchema / ArrowArray under ARROW_C_DATA_INTERFACE, ArrowArrayStream
   under ARROW_C_STREAM_INTERFACE (nanoarrow guards the stream struct
   separately; one shared guard would leave it redefinable by a later
   nanoarrow or arrow include). The frame writer reads caller-owned
   structs; a binding's import front-ends produce them. */
#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
typedef struct ArrowSchema {
  const char *format;
  const char *name;
  const char *metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema **children;
  struct ArrowSchema *dictionary;
  void (*release)(struct ArrowSchema *);
  void *private_data;
} ArrowSchema;

typedef struct ArrowArray {
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void **buffers;
  struct ArrowArray **children;
  struct ArrowArray *dictionary;
  void (*release)(struct ArrowArray *);
  void *private_data;
} ArrowArray;
#endif

#ifndef ARROW_C_STREAM_INTERFACE
#define ARROW_C_STREAM_INTERFACE
typedef struct ArrowArrayStream {
  int (*get_schema)(struct ArrowArrayStream *, struct ArrowSchema *out);
  int (*get_next)(struct ArrowArrayStream *, struct ArrowArray *out);
  const char *(*get_last_error)(struct ArrowArrayStream *);
  void (*release)(struct ArrowArrayStream *);
  void *private_data;
} ArrowArrayStream;
#endif

typedef enum mizu_arrow_str_form_e {
  MIZU_ARROW_STR_UTF8 = 1,
  MIZU_ARROW_STR_LARGE = 2,
  MIZU_ARROW_STR_VIEW = 3
} mizu_arrow_str_form;

MIZU_STATIC_ASSERT(MIZU_ARROW_STR_UTF8 == 1 && MIZU_ARROW_STR_LARGE == 2 &&
                   MIZU_ARROW_STR_VIEW == 3,
                   "Arrow string forms keep their accessor values");

/* The element helpers: pure accessors over the ABI structs, dual-form like
   the 'I' cursor's, so the frame writer's own loops and a binding's 'I'
   emitters share the one definition. */
MIZU_EXT_INLINE int mizu_ext_arrow_valid_impl(const ArrowArray *arr,
                                              int64_t k) {
  if (arr->null_count == 0 || arr->buffers[0] == NULL) return 1;
  int64_t i = arr->offset + k;
  const uint8_t *bm = (const uint8_t *) arr->buffers[0];
  return (bm[i >> 3] >> (i & 7)) & 1;
}

MIZU_EXT_INLINE int mizu_ext_arrow_str_at_impl(const ArrowArray *arr,
                                               int64_t k,
                                               mizu_arrow_str_form form,
                                               const uint8_t **ptr,
                                               int32_t *len) {
  if (!mizu_ext_arrow_valid_impl(arr, k)) return 0;
  int64_t i = arr->offset + k;
  if (form == MIZU_ARROW_STR_UTF8) {
    const uint8_t *offs = (const uint8_t *) arr->buffers[1];
    int32_t o0, o1;
    memcpy(&o0, offs + 4 * i, 4);
    memcpy(&o1, offs + 4 * (i + 1), 4);
    if (o0 < 0 || o1 < o0) return -1;
    *ptr = (const uint8_t *) arr->buffers[2] + o0;
    *len = o1 - o0;
  } else if (form == MIZU_ARROW_STR_LARGE) {
    const uint8_t *offs = (const uint8_t *) arr->buffers[1];
    int64_t o0, o1;
    memcpy(&o0, offs + 8 * i, 8);
    memcpy(&o1, offs + 8 * (i + 1), 8);
    if (o0 < 0 || o1 < o0 || o1 - o0 > INT32_MAX)
      return -1;
    *ptr = (const uint8_t *) arr->buffers[2] + o0;
    *len = (int32_t) (o1 - o0);
  } else {
    const uint8_t *vw = (const uint8_t *) arr->buffers[1] + i * 16;
    int32_t l;
    memcpy(&l, vw, 4);
    if (l < 0) return -1;
    if (l <= 12) {
      *ptr = vw + 4;
    } else {
      int32_t bi, off;
      memcpy(&bi, vw + 8, 4);
      memcpy(&off, vw + 12, 4);
      /* The variadic data buffers are slots [2, n_buffers): the C Data
         spec's trailing slot is the int64 sizes array, but a producer
         that skips it (a nanoarrow nested or standalone export) puts a
         data buffer there. The reference tells the layouts apart: a
         spec-layout view never names the trailing slot, so one that
         does proves the no-sizes layout, its span the producer's word;
         any other span the sizes array bounds by the declared size. */
      if (bi < 0 || off < 0 || 2 + (int64_t) bi >= arr->n_buffers)
        return -1;
      if (2 + bi < arr->n_buffers - 1) {
        const uint8_t *sizes =
          (const uint8_t *) arr->buffers[arr->n_buffers - 1];
        if (sizes != NULL) {
          int64_t sz;
          memcpy(&sz, sizes + 8 * (ptrdiff_t) bi, 8);
          if ((int64_t) off + l > sz) return -1;
        }
      }
      *ptr = (const uint8_t *) arr->buffers[2 + bi] + off;
    }
    *len = l;
  }
  return 1;
}

#ifdef MIZU_EXT_NO_INLINES
MIZU_API int mizu_arrow_valid(const ArrowArray *, int64_t k);
MIZU_API int mizu_arrow_str_at(const ArrowArray *, int64_t k,
                               mizu_arrow_str_form form,
                               const uint8_t **ptr, int32_t *len);
#else
/** The validity bit for element k of a batch (Arrow LSB-first). */
MIZU_EXT_INLINE int mizu_arrow_valid(const ArrowArray *arr, int64_t k) {
  return mizu_ext_arrow_valid_impl(arr, k);
}
/** The string forms' per-batch element access: utf8 (i32 offsets),
   large_utf8 (i64), string_view (16-byte views). 0 on a null (ptr/len
   unset), -1 on a malformed record. The Arrow C Data Interface carries no
   buffer lengths, so beyond the view form the byte extent stays the
   producer's word; what is checked here are the catastrophic cases: a
   view's buffer index past the buffer array, negative lengths or
   offsets, non-monotonic offset spans (which would size one way and
   gather another), and, for a producer that wrote the spec's sizes
   array, a view span past its declared size (a view naming the trailing
   slot proves a no-sizes export, and its span crosses unbounded). */
MIZU_EXT_INLINE int mizu_arrow_str_at(const ArrowArray *arr, int64_t k,
                                      mizu_arrow_str_form form,
                                      const uint8_t **ptr, int32_t *len) {
  return mizu_ext_arrow_str_at_impl(arr, k, form, ptr, len);
}
#endif

/** The ArrowSchema flags word bits the writer reads (the spec's values). */
#define MIZU_ARROW_FLAG_DICTIONARY_ORDERED 1
#define MIZU_ARROW_FLAG_NULLABLE 2

/** The Arrow dictionary index format's width and signedness. Returns 1 for
   the eight integer index formats and 0 otherwise. Cold classification path. */
MIZU_EXT_INLINE int mizu_arrow_dict_index(char format, int *width,
                                          int *is_signed) {
  *is_signed = format == 'c' || format == 's' || format == 'i' ||
               format == 'l';
  switch (format) {
  case 'c': case 'C': *width = 1; return 1;
  case 's': case 'S': *width = 2; return 1;
  case 'i': case 'I': *width = 4; return 1;
  case 'l': case 'L': *width = 8; return 1;
  default: *width = 0; *is_signed = 0; return 0;
  }
}

/** The fixed-width conversion rows: an element width pair plus the kernel,
   producing a MIZU_TYPE_* leaf. */
enum {
  MIZU_CVT_COPY = 0,  /**< identity: one memcpy per run */
  MIZU_CVT_I8_INT,    /**< sign-widen */
  MIZU_CVT_I16_INT,
  MIZU_CVT_U16_INT,   /**< zero-widen */
  MIZU_CVT_U32_REAL,  /**< exact */
  MIZU_CVT_U64_INT64, /**< in-range exact; past INT64_MAX the int64 NA
   sentinel, counted in n_range */
  MIZU_CVT_F16_REAL,  /**< exact (half decodes into double's wider fields) */
  MIZU_CVT_F32_REAL,  /**< exact */
  MIZU_CVT_BOOL8_LGL, /**< one byte per source lane (numpy '?') -> int32 0/1 */
  MIZU_CVT_BIT_LGL,   /**< one bit per source lane (Arrow 'b') -> int32 0/1 */
  MIZU_CVT_C64_CPLX   /**< float re/im -> double re/im */
};

typedef struct mizu_cvt_row_s {
  int wire;         /**< the MIZU_TYPE_* the row produces */
  int cvt;          /**< MIZU_CVT_* */
  uint8_t w_in;     /**< source element bytes (0: bit-packed, MIZU_CVT_BIT_LGL) */
  uint8_t w_out;
} mizu_cvt_row;

/** The conversion warning counts, accumulated by mizu_cvt_convert and the
   frame writer; the binding raises them after the stage returns, never
   mid-stage. */
typedef struct mizu_arrow_warn_s {
  uint64_t n_range;   /**< uint64 past INT64_MAX -> the int64 NA sentinel */
  uint64_t n_intmin;  /**< a genuine int32 INT32_MIN: reads as NA in R */
  uint64_t n_int64;   /**< a genuine int64 INT64_MIN: reads as NA in R */
} mizu_arrow_warn;

/** The Arrow-format keying of the conversion table (every supported row a
   single character); NULL when the format has no row. */
MIZU_API const mizu_cvt_row *mizu_cvt_for_arrow(const char *fmt);

/** One run's convert into a reserved destination: the BIT_LGL / masked /
   plain dispatch. src points at the first source element (the caller
   applies the element offset); off is the bit offset into data and
   validity for the bit-packed forms, and into validity for the masked
   forms. valid NULL converts every lane. The warning counts accumulate
   into warn; warn NULL skips the counting (MIZU_CVT_U64_INT64 needs it
   non-NULL). */
MIZU_API void mizu_cvt_convert(uint8_t *dst, const uint8_t *src,
                               const uint8_t *valid, uint64_t off, size_t n,
                               const mizu_cvt_row *row,
                               mizu_arrow_warn *warn);

/** The Arrow -> MIZL frame writer: a classified, batch-vetted frame plus
   its size-pass results, staged through mizu_arrow_stage. Opaque; the
   caller owns the schema and batch structs it handed over (they must
   outlive the handle; the writer reads them only inside
   mizu_arrow_write). */
typedef struct mizu_arrow mizu_arrow;

/** The per-column classification, mizu_arrow_col_info's out-param: the
   kind, the conversion row, and the string-form particulars a binding's
   own emitters key on. The column bodies and attribute dicts are the
   per-column writers below. */
typedef enum mizu_arrow_kind_e {
  MIZU_ARROW_CVT = 0,  /**< fixed-width, through the cvt row */
  MIZU_ARROW_STR,      /**< utf8 / large_utf8 / string_view -> MIZS */
  MIZU_ARROW_DICT,     /**< dictionary<strings> -> a factor */
  MIZU_ARROW_DATE,     /**< date32/date64 -> REAL days + the Date blob */
  MIZU_ARROW_TS,       /**< timestamp -> REAL seconds + the POSIXct blob */
  MIZU_ARROW_TD        /**< duration -> REAL seconds + the difftime blob */
} mizu_arrow_kind;

typedef struct mizu_arrow_col_s {
  mizu_arrow_kind kind;
  const mizu_cvt_row *row;   /**< CVT */
  mizu_arrow_str_form str_form;
  int u64_verbatim;          /**< CVT 'L': the MIZU_CAP_MIZL_U64V verdict
   (the leaf writes INT64 + the u64 blob attr, not the REAL conversion) */
} mizu_arrow_col;

/** Classify every column off the schema (a struct schema; the type map of
   DESIGN.md's frame section), vet every batch (buffer counts, offsets,
   null_count range, column lengths, a uint8 column's nulls, unnamed /
   duplicate names, a zero-column frame) and validate the dictionaries
   (batch 0's levels canonical, a null level or a level set that differs
   across batches declines, every index range-checked) and date64 columns
   (every valid lane is whole-day milliseconds). batches are
   caller-owned and must outlive the handle; the writer reads them only
   inside mizu_arrow_write. peer_caps is the peer's capability mask: the
   stage's capability conjunction and the per-column leaf choices key off
   it. The whole-frame forms decline rows past INT32_MAX even when a root
   override will replace the automatic row.names; mizu_arrow_open_vector is
   exempt. MIZU_OK, or MIZU_ERR with a thread-local diagnostic
   (mizu_last_error_message) describing the decline, including the column,
   format and remedy where applicable. */
MIZU_API mizu_status mizu_arrow_open(mizu_arrow **out,
                                     const ArrowSchema *schema,
                                     const ArrowArray *const *batches,
                                     size_t n_batches, uint32_t peer_caps);

/** The open without the string walks, for a binding that registers remote
   overrides (mizu_arrow_remote) before paying for them: a string column's
   offsets walk (the packed byte total and the malformed-record check) is
   O(rows), and a column crossing as a remote leaf never needs it.
   Otherwise identical to mizu_arrow_open. Between this open and
   mizu_arrow_validate only mizu_arrow_remote, mizu_arrow_col_info,
   mizu_arrow_size_floor and mizu_arrow_close are valid on the handle. */
MIZU_API mizu_status mizu_arrow_open_lazy(mizu_arrow **out,
                                          const ArrowSchema *schema,
                                          const ArrowArray *const *batches,
                                          size_t n_batches,
                                          uint32_t peer_caps);

/** The string walks a lazy open deferred: every string column not yet
   walked and not registered remote. MIZU_OK, or MIZU_ERR with the
   malformed-record decline in the thread-local slot; the handle stays
   open either way (the caller closes it). Idempotent, and a no-op past
   mizu_arrow_open; mizu_arrow_stage runs it itself. A remote column
   stays unwalked: the region writer never reads its buffers, the 'I'
   writers read them per element through mizu_arrow_str_at (a malformed
   record put as NA), and mizu_arrow_col_utf8 declines it. */
MIZU_API mizu_status mizu_arrow_validate(mizu_arrow *);

/** A lower bound on the fully local region span (every remote override
   ignored), O(columns) and valid straight after a lazy open: the header,
   the directory, the fixed-width bodies and each string column's
   validity and offsets — the string bytes, the blobs, the tail and the
   alignment are what it leaves out. A floor past the binding's region
   gate proves the frame takes the region tier before any walk. */
MIZU_API size_t mizu_arrow_size_floor(const mizu_arrow *);

/** The bare-vector counterpart, for a binding's per-column writers over a
   one-column struct wrapper. Classification and batch vetting are identical
   to mizu_arrow_open, but the automatic frame row.names limit does not apply.
   Use mizu_arrow_open for the whole-frame writers. */
MIZU_API mizu_status mizu_arrow_open_vector(mizu_arrow **out,
                                            const ArrowSchema *schema,
                                            const ArrowArray *const *batches,
                                            size_t n_batches,
                                            uint32_t peer_caps);

/** The per-column classification, for a binding's own emitters over the
   same batches (pymizu's inline frame forms). out is zeroed first; a
   negative or out-of-range col leaves it zeroed. */
MIZU_API void mizu_arrow_col_info(const mizu_arrow *, int64_t col,
                                  mizu_arrow_col *out);

/** One column's by-value body bytes over every batch: the cvt lanes, a
   dictionary's 1-based codes, date / timestamp / duration doubles; the
   same loops the MIZL writer's leaves use, for a binding's own 'I'
   emitters. Returns the byte count; dst NULL sizes. 0 for a string
   column: the 'I' string form is the binding's per-element emitter
   (mizu_arrow_str_at), the MIZS block region-only. Always the converting
   form: the MIZL-only verbatim leaves (the ns INT64 counts, the u64
   lanes) never appear here. The conversion counts accumulate into warn
   like the MIZL write's. */
MIZU_API size_t mizu_arrow_col_body(const mizu_arrow *, int64_t col,
                                    uint8_t *dst, mizu_arrow_warn *warn);

/** One column's attribute dict as a bare 0x0d dict value (the attribute blob
   without its stream header, which a binding splices into its own 'I'
   attr form). Returns the byte count; dst NULL sizes. 0 for a plain column
   (CVT, STR): the by-value tiers carry no attribute dict on them, and
   the MIZL-only marker pairs (tscale, u64) never appear here. */
MIZU_API size_t mizu_arrow_col_blob(const mizu_arrow *, int64_t col,
                                    uint8_t *dst);

/** One column's validity over every batch, concatenated from bit 0 into
   dst ((rows + 7) / 8 bytes, Arrow LSB-first; all present when the column
   has no nulls; the padding bits past the rows are unspecified). Returns
   the column's null count; dst NULL counts only. For a binding building
   its own bitmap-carrying column. col shall be in range (0 returned
   otherwise). */
MIZU_API int64_t mizu_arrow_col_validity(const mizu_arrow *, int64_t col,
                                         uint8_t *dst);

/** A null-free utf8 or large_utf8 column's strings over every batch,
   concatenated for a binding's own string column: offs takes rows + 1
   rebased int32 offsets from 0 (a large_utf8 column's narrowed), data the
   packed bytes, one memcpy per batch. Returns the packed byte count; offs
   NULL sizes. -1 (nothing written) when the column is another kind or a
   string_view, a batch carries nulls, or the bytes pass INT32_MAX: the
   caller keeps its per-element gather (mizu_arrow_str_at). */
MIZU_API int64_t mizu_arrow_col_utf8(const mizu_arrow *, int64_t col,
                                     int32_t *offs, uint8_t *data);

/** One column's 'I' value form (the inline small-table path): the plain
   vectors bare (the cvt tag off the row's wire type; the strv form over
   mizu_arrow_str_at, a malformed record put as NA like a null), the
   attr-marked forms splicing mizu_arrow_col_blob's bare dict. dst NULL sizes
   and ignores cap. Otherwise cap is the destination's byte capacity: an
   insufficient cap or unrepresentable size returns SIZE_MAX before any write
   or warning accumulation. Exact fit succeeds, returning the exact byte
   count. col shall be in range (0 returned otherwise, independently of cap).
   The conversion counts accumulate into warn on the writing pass only. */
MIZU_API size_t mizu_arrow_write_ix_col(const mizu_arrow *, int64_t col,
                                        uint8_t *dst, size_t cap,
                                        mizu_arrow_warn *warn);

/** One complete 'I' stream of the whole frame (the small-table path):
   the header, the attr mark, the list of the columns' value forms
   (mizu_arrow_write_ix_col), then the root dict {names, class =
   "data.frame", row.names = c(NA, -n)}: one C write directly off the
   Arrow buffers, where a below-gate frame previously converted back to a
   language value first. mizu_arrow_root_blob replaces the automatic root
   dict as it does on the region writer; the whole-frame INT32_MAX row limit
   at open still applies. The MIZL-only leaves (the ns INT64 counts, the u64
   lanes) never appear. dst NULL sizes and ignores cap. Otherwise cap is the
   destination's byte capacity: an insufficient cap or unrepresentable size
   returns SIZE_MAX before any write or warning accumulation. Exact fit
   succeeds, returning the exact byte count. The conversion counts accumulate
   into warn on the writing pass only. */
MIZU_API size_t mizu_arrow_write_ix(const mizu_arrow *, uint8_t *dst,
                                    size_t cap, mizu_arrow_warn *warn);

/** A remote-leaf override (pymizu's provenance match): column col crosses
   as directory tag 33: the identifier span, the referenced leaf's attrs
   size and validity claim read off the referenced region
   (mizu_mizl_elem), and one REFHELD OR per distinct referenced region at
   write. ident is the referenced region's name, ref_base / ref_size its
   mapping, ref_leaf the referenced 0-based directory leaf; register only
   for a peer with MIZU_CAP_MIZL_REF. 0, or -1 on a torn referenced tree
   (the caller leaves the column local). */
MIZU_API int mizu_arrow_remote(mizu_arrow *, int64_t col,
                               const char *ident, size_t ident_len,
                               void *ref_base, size_t ref_size,
                               int64_t ref_leaf);

/** The root-blob override for both the region and inline frame writers: a
   borrowed complete 'I' stream for caller-built frame attributes, such as
   custom row names. Absent, the writer emits names + class data.frame + the
   automatic c(NA, -n) row.names. blob NULL clears the override. A non-NULL
   blob shorter than the two-byte stream header is rejected and leaves the
   current override unchanged; the caller validates the rest of the stream.
   Installing or clearing after sizing invalidates both memoized frame sizes. */
MIZU_API void mizu_arrow_root_blob(mizu_arrow *, const void *blob,
                                   size_t len);

/** The tzone override: the POSIXct leaf blob writes tz verbatim (a
   same-language sender's naivety-preserving form; the classified default
   writes "UTC" for a naive timestamp). */
MIZU_API void mizu_arrow_tz(mizu_arrow *, int64_t col, const char *tz);

/** The region span in bytes: runs the size pass on first call (the result
   memoizes; an override registered after it re-runs the pass on the next
   call). */
MIZU_API size_t mizu_arrow_size(mizu_arrow *);

/** The region layout written into caller memory, for a binding's own
   standalone region outside a stage_fn call. base holds at least
   mizu_arrow_size bytes. Valid wherever mizu_arrow_size is: past
   mizu_arrow_open, or a lazy open's successful mizu_arrow_validate. The
   write clears the reserved header band (MIZU_ZC_REFCOUNT_OFF up to
   MIZU_HEADER_SIZE) first, so the caller stores its producer loan after
   the call; outside that band the bytes equal mizu_arrow_stage's. No
   capability or churn gate runs: the caller owns the region and its
   peers. A registered remote leaf takes its REFHELD OR here as it does
   at stage. warn (zeroed here) returns the conversion counts. */
MIZU_API void mizu_arrow_write(mizu_arrow *, void *base,
                               mizu_arrow_warn *warn);

/** The one-call stage over the handle seam, valid only during a stage_fn
   call. First the gate, touching no shared state: the capability
   conjunction (MIZU_CAP_MIZL | MIZU_CAP_ATTRS, plus MIZU_CAP_MIZS when any
   column is a string) off the classification and the peer_caps given at
   open, then the churn check. Then mizu_stage_reap, the zero-copy spill
   checkout (which clears the reserved band once), the no-clear staged write,
   the SHM_VEC stamp (name payload, aux type VEC + used bytes) and
   mizu_stage_retain_zc. MIZU_OK staged; otherwise a non-OK status
   (the gate's decline, or the spill status when no region) with nothing
   claimed, so the caller's copy tiers take every non-OK alike. The caller
   pins nothing: the region is self-contained unless it registered remote
   leaves, whose pins are its own. warn (zeroed here) returns the
   conversion counts; the binding raises them after the stage returns. */
MIZU_API mizu_status mizu_arrow_stage(mizu_handle *, mizu_arrow *,
                                      mizu_slot_hdr *hdr,
                                      unsigned char *payload,
                                      mizu_arrow_warn *warn);
MIZU_API void mizu_arrow_close(mizu_arrow *);

// Utilities ----------------------------------------------------------------------

/** Monotonic seconds (the spin/deadline clock) and the current pid
   (cached, with an atfork reset). */
MIZU_API double mizu_now(void);
MIZU_API long mizu_self_pid(void);

/** Category + remediation text for an MIZU_ERRCAT (what the handle /
   thread-local error slot records). */
MIZU_API void mizu_err_describe(mizu_errcat, const char **summary,
                              const char **hint);

/** malloc tuning (tune.c), called by the binding at load. */
MIZU_API void mizu_tune(void);

#ifdef __cplusplus
}
#endif

#endif /* MIZU_EXT_H */
