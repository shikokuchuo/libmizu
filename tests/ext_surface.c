/* The ext-tier contract proof: a TU including only mizu.h + mizu_ext.h
   (the Makefile rule puts -Iinclude alone on the path, so internal.h is
   unreachable) that references every mizu_ext.h symbol, then runs
   functional checks on the dual-form accessors.

   Two modes:
   - default (also how CI compiles it against the amalgamation): the
     dual-form accessors resolve to the header's static inlines, as a C
     consumer's do.
   - EXT_PROBE_EXPORTS (make test-ext): MIZU_EXT_NO_INLINES hides the
     inlines, so the address-of references below force the exported
     symbols (src/ext.c) to link — the proof that the FFI forms exist
     in the static/shared library.

   Both modes run the same assertions, so the inline and exported forms
   are checked for agreement. */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef EXT_PROBE_EXPORTS
#  define MIZU_EXT_NO_INLINES
#endif
#include "mizu.h"
#include "mizu_ext.h"

/* C11 6.3.2.3/8: function pointers convert between types and back; only
   calling through an incompatible type is UB (never done here). */
typedef void (*mizu_any_fn)(void);

static int sink(mizu_any_fn f) { return f != NULL; }

static uint32_t staged_kinds[3];
static size_t staged_n;

static int bytes_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                       uint32_t inline_max, mizu_handle *h, void *ctx) {
  (void) ctx;
  mizu_bytes *b = obj;
  void *dst = mizu_stage_bytes(h, b->len, hdr, payload, inline_max);
  if (dst == NULL) return 1;
  memcpy(dst, b->data, b->len);
  staged_kinds[staged_n++] = hdr->kind;
  if (hdr->kind == MIZU_KIND_INLINE) hdr->aux = MIZU_AUX_F_KEEPERLESS;
  return 0;
}

int main(void) {
  int refs = 0;

  /* The binding seam and the bytes binding. */
  refs += sink((mizu_any_fn) &mizu_binding_init);
  refs += sink((mizu_any_fn) &mizu_stage_arena_alloc);
  refs += sink((mizu_any_fn) &mizu_stage_spill_get);
  refs += sink((mizu_any_fn) &mizu_stage_spill_get_zc);
  refs += sink((mizu_any_fn) &mizu_stage_retain);
  refs += sink((mizu_any_fn) &mizu_stage_retain_zc);
  refs += sink((mizu_any_fn) &mizu_stage_pin);
  refs += sink((mizu_any_fn) &mizu_stage_reap);
  refs += sink((mizu_any_fn) &mizu_stage_rollback);
  refs += sink((mizu_any_fn) &mizu_read_region);
  refs += sink((mizu_any_fn) &mizu_result_publish);
  refs += sink((mizu_any_fn) &mizu_result_publish_err);
  refs += sink((mizu_any_fn) &mizu_result_publish_lost);
  refs += sink((mizu_any_fn) &mizu_binding_bytes);
  refs += sink((mizu_any_fn) &mizu_bytes_free);

  /* Handle queries. */
  refs += sink((mizu_any_fn) &mizu_handle_kind);
  refs += sink((mizu_any_fn) &mizu_handle_churn);
  refs += sink((mizu_any_fn) &mizu_handle_keep_out);

  /* Parker, death watch, notify, liveness, preamble. */
  refs += sink((mizu_any_fn) &mizu_parker_attach);
  refs += sink((mizu_any_fn) &mizu_parker_detach);
  refs += sink((mizu_any_fn) &mizu_park);
  refs += sink((mizu_any_fn) &mizu_unpark);
  refs += sink((mizu_any_fn) &mizu_death_watch_start);
  refs += sink((mizu_any_fn) &mizu_death_watch_stop);
  refs += sink((mizu_any_fn) &mizu_death_listener_teardown);
  refs += sink((mizu_any_fn) &mizu_channel_notify_arm);
  refs += sink((mizu_any_fn) &mizu_channel_notify_watch);
  refs += sink((mizu_any_fn) &mizu_channel_notify_unwatch);
  refs += sink((mizu_any_fn) &mizu_pool_notify_arm);
  refs += sink((mizu_any_fn) &mizu_pool_notify_watch);
  refs += sink((mizu_any_fn) &mizu_pool_notify_unwatch);
  refs += sink((mizu_any_fn) &mizu_pool_task_notify);
  refs += sink((mizu_any_fn) &mizu_pool_collect_terminal);
  refs += sink((mizu_any_fn) &mizu_live_dir);
  refs += sink((mizu_any_fn) &mizu_live_open);
  refs += sink((mizu_any_fn) &mizu_live_try);
  refs += sink((mizu_any_fn) &mizu_live_close);
  refs += sink((mizu_any_fn) &mizu_preamble_write);
  refs += sink((mizu_any_fn) &mizu_preamble_validate);

  /* Pool map support and exec recovery. */
  refs += sink((mizu_any_fn) &mizu_pool_signals);
  refs += sink((mizu_any_fn) &mizu_pool_help_once);
  refs += sink((mizu_any_fn) &mizu_pool_deque_pull);
  refs += sink((mizu_any_fn) &mizu_pool_map_caps);
  refs += sink((mizu_any_fn) &mizu_pool_submit_flags);
  refs += sink((mizu_any_fn) &mizu_pool_submit_batch_abandon_wake);
  refs += sink((mizu_any_fn) &mizu_pool_exec_recovery_mark);
  refs += sink((mizu_any_fn) &mizu_pool_exec_recovery_sink);
  refs += sink((mizu_any_fn) &mizu_pool_exec_recovery_active);

  /* Utilities. */
  refs += sink((mizu_any_fn) &mizu_now);
  refs += sink((mizu_any_fn) &mizu_self_pid);
  refs += sink((mizu_any_fn) &mizu_err_describe);
  refs += sink((mizu_any_fn) &mizu_tune);

  /* The dual-form accessors and wire helpers: the header's static
     inlines by default, the exported symbols under EXT_PROBE_EXPORTS. */
  refs += sink((mizu_any_fn) &mizu_parker_snapshot);
  refs += sink((mizu_any_fn) &mizu_zc_rc);
  refs += sink((mizu_any_fn) &mizu_zc_flags_);
  refs += sink((mizu_any_fn) &mizu_timeout_ms);
  refs += sink((mizu_any_fn) &mizu_store_na_real);
  refs += sink((mizu_any_fn) &mizu_aux_rawspill_pool);
  refs += sink((mizu_any_fn) &mizu_aux_shm_vec);
  refs += sink((mizu_any_fn) &mizu_aux_type);
  refs += sink((mizu_any_fn) &mizu_aux_hi);
  refs += sink((mizu_any_fn) &mizu_mizh_write);
  refs += sink((mizu_any_fn) &mizu_mizh_check);
  refs += sink((mizu_any_fn) &mizu_mizh_validity_set);
  refs += sink((mizu_any_fn) &mizu_valid_kind);
  refs += sink((mizu_any_fn) &mizu_mizs_geometry);
  refs += sink((mizu_any_fn) &mizu_mizs_check);
  refs += sink((mizu_any_fn) &mizu_mizl_check);
  refs += sink((mizu_any_fn) &mizu_mizl_elem);
  refs += sink((mizu_any_fn) &mizu_mizl_table);
  refs += sink((mizu_any_fn) &mizu_mizt_size);
  refs += sink((mizu_any_fn) &mizu_mizt_write);
  refs += sink((mizu_any_fn) &mizu_mizt_check);
  refs += sink((mizu_any_fn) &mizu_mizl_tensor);
  refs += sink((mizu_any_fn) &mizu_tensor_begin);
  refs += sink((mizu_any_fn) &mizu_na_build);
  refs += sink((mizu_any_fn) &mizu_na_apply);

  /* The identity words and the drain's count form. */
  refs += sink((mizu_any_fn) &mizu_channel_peer_ident);
  refs += sink((mizu_any_fn) &mizu_pool_worker_ident);
  refs += sink((mizu_any_fn) &mizu_channel_avail);

  /* The interchange cursor and emit helpers (the put helpers are
     dual-form: the header's static inlines by default, the exported
     symbols under EXT_PROBE_EXPORTS). */
  refs += sink((mizu_any_fn) &mizu_ix_open);
  refs += sink((mizu_any_fn) &mizu_ix_next);
  refs += sink((mizu_any_fn) &mizu_ix_end);
  refs += sink((mizu_any_fn) &mizu_ix_skip);
  refs += sink((mizu_any_fn) &mizu_ix_put_header);
  refs += sink((mizu_any_fn) &mizu_ix_put_nil);
  refs += sink((mizu_any_fn) &mizu_ix_put_lgl);
  refs += sink((mizu_any_fn) &mizu_ix_put_int);
  refs += sink((mizu_any_fn) &mizu_ix_put_real);
  refs += sink((mizu_any_fn) &mizu_ix_put_cplx);
  refs += sink((mizu_any_fn) &mizu_ix_put_str);
  refs += sink((mizu_any_fn) &mizu_ix_put_bytes);
  refs += sink((mizu_any_fn) &mizu_ix_put_vec);
  refs += sink((mizu_any_fn) &mizu_ix_put_strv_begin);
  refs += sink((mizu_any_fn) &mizu_ix_put_strelt);
  refs += sink((mizu_any_fn) &mizu_ix_put_list_begin);
  refs += sink((mizu_any_fn) &mizu_ix_put_dict_begin);
  refs += sink((mizu_any_fn) &mizu_ix_put_key);
  refs += sink((mizu_any_fn) &mizu_ix_put_attr);
  refs += sink((mizu_any_fn) &mizu_ix_put_err);
  refs += sink((mizu_any_fn) &mizu_ix_put_task);
  refs += sink((mizu_any_fn) &mizu_ix_runner_gen_pack);
  refs += sink((mizu_any_fn) &mizu_ix_runner_gen_unpack);
  refs += sink((mizu_any_fn) &mizu_ix_put_ref);

  /* The byte-shape helper registry: the dual forms resolve like the put
     helpers; the task decode shim is exported-only, like the cursor. */
  refs += sink((mizu_any_fn) &mizu_ix_utf8_valid);
  refs += sink((mizu_any_fn) &mizu_ix_tag_of);
  refs += sink((mizu_any_fn) &mizu_ix_attr_reserved);
  refs += sink((mizu_any_fn) &mizu_ix_write_err);
  refs += sink((mizu_any_fn) &mizu_ixt_open);
  refs += sink((mizu_any_fn) &mizu_ixt_want_code);
  refs += sink((mizu_any_fn) &mizu_ixt_want_list);
  refs += sink((mizu_any_fn) &mizu_ixt_want_dict);

  /* The raw-tier staging reservation (the header inline by default, the
     exported form under EXT_PROBE_EXPORTS; the slow path is extern-only). */
  refs += sink((mizu_any_fn) &mizu_stage_raw);
  refs += sink((mizu_any_fn) &mizu_stage_raw_spill);
  refs += sink((mizu_any_fn) &mizu_stage_bytes);
  refs += sink((mizu_any_fn) &mizu_stage_bytes_spill);

  /* The map morsel protocol. */
  refs += sink((mizu_any_fn) &mizu_morsel_layout);
  refs += sink((mizu_any_fn) &mizu_morsel_hdr_check);
  refs += sink((mizu_any_fn) &mizu_morsel_sizer_init);
  refs += sink((mizu_any_fn) &mizu_morsel_next);
  refs += sink((mizu_any_fn) &mizu_morsel_reset);
  refs += sink((mizu_any_fn) &mizu_morsel_abandon);
  refs += sink((mizu_any_fn) &mizu_morsel_cancel_set);
  refs += sink((mizu_any_fn) &mizu_morsel_cancel_get);
  refs += sink((mizu_any_fn) &mizu_morsel_generation);
  refs += sink((mizu_any_fn) &mizu_morsel_cursor);
  refs += sink((mizu_any_fn) &mizu_morsel_claim);
  refs += sink((mizu_any_fn) &mizu_morsel_span_of);
  refs += sink((mizu_any_fn) &mizu_morsel_lost);

  /* The Arrow frame writer and the conversion kernels. */
  refs += sink((mizu_any_fn) &mizu_cvt_for_arrow);
  refs += sink((mizu_any_fn) &mizu_cvt_convert);
  refs += sink((mizu_any_fn) &mizu_arrow_open);
  refs += sink((mizu_any_fn) &mizu_arrow_open_vector);
  refs += sink((mizu_any_fn) &mizu_arrow_open_lazy);
  refs += sink((mizu_any_fn) &mizu_arrow_validate);
  refs += sink((mizu_any_fn) &mizu_arrow_size_floor);
  refs += sink((mizu_any_fn) &mizu_arrow_col_info);
  refs += sink((mizu_any_fn) &mizu_arrow_col_body);
  refs += sink((mizu_any_fn) &mizu_arrow_col_blob);
  refs += sink((mizu_any_fn) &mizu_arrow_col_validity);
  refs += sink((mizu_any_fn) &mizu_arrow_col_utf8);
  refs += sink((mizu_any_fn) &mizu_arrow_valid);
  refs += sink((mizu_any_fn) &mizu_arrow_str_at);
  refs += sink((mizu_any_fn) &mizu_arrow_remote);
  refs += sink((mizu_any_fn) &mizu_arrow_root_blob);
  refs += sink((mizu_any_fn) &mizu_arrow_tz);
  refs += sink((mizu_any_fn) &mizu_arrow_size);
  refs += sink((mizu_any_fn) &mizu_arrow_stage);
  refs += sink((mizu_any_fn) &mizu_arrow_write);
  refs += sink((mizu_any_fn) &mizu_arrow_write_ix);
  refs += sink((mizu_any_fn) &mizu_arrow_write_ix_col);
  refs += sink((mizu_any_fn) &mizu_arrow_close);

  /* A taste of the stable tier: the proof links both headers' surface. */
  refs += sink((mizu_any_fn) &mizu_shm_open_view_flags);
  refs += sink((mizu_any_fn) &mizu_shm_view_rw);

  assert(refs == 154);

  /* Every ext-tier type is complete here (internal.h is absent). */
  size_t sizes = sizeof(mizu_binding) + sizeof(mizu_read_ctx) +
    sizeof(mizu_result_sink) + sizeof(mizu_shm) + sizeof(mizu_parker) +
    sizeof(mizu_pool_sig) + sizeof(mizu_bytes) + sizeof(mizu_morsel_hdr) +
    sizeof(mizu_morsel_sizer) + sizeof(mizu_morsel_span) +
    sizeof(mizu_mizs_geom) + sizeof(mizu_mizl_entry) + sizeof(mizu_ix) +
    sizeof(mizu_ix_item) + sizeof(mizu_tensor_desc) + sizeof(mizu_mizt_geom);
  assert(sizes > 0);

  /* Macro surface. */
  assert(sizeof(MIZU_PREFIX_LITERAL) > 1);
  assert(MIZU_HTYPE_CHANNEL != MIZU_HTYPE_POOL);
  assert(MIZU_PARK_WOKEN != MIZU_PARK_TIMEOUT);
  assert(MIZU_LIVE_ACQUIRED != MIZU_LIVE_HELD);
  assert(MIZU_BINDING_SPLIT_WAITER == 1u &&
         MIZU_BINDING_EXEC_UNWIND == 2u && MIZU_BINDING_FLAGS_ALL == 3u);
  assert(MIZU_POOL_SLOT_MIN == 128u && MIZU_IX_LGL_NA == 2 &&
         MIZU_IX_ERR_HAS_INDEX == 1u && MIZU_IX_RUNNER_GEN_SHIFT == 32);
  assert(MIZU_ARROW_STR_UTF8 == 1 && MIZU_ARROW_STR_LARGE == 2 &&
         MIZU_ARROW_STR_VIEW == 3);
  assert(MIZU_VALIDITY_BITMAP == 0 && MIZU_VALIDITY_LAZY == 1 &&
         MIZU_VALIDITY_NA_FREE == 2);
  assert(MIZU_IDENT_LANG(MIZU_IDENT(MIZU_LANG_R, 7)) == MIZU_LANG_R &&
         MIZU_IDENT_CAPS(MIZU_IDENT(MIZU_LANG_R, 7)) == 7);
  assert(MIZU_MAGIC_TENSOR == 0x4D495A54u && MIZU_TYPE_TENSOR == 34 &&
         MIZU_CAP_MIZT == (1u << 11) && MIZU_IX_TAG_TENSOR == 0x14);
  assert(MIZU_DL_INT == 0 && MIZU_DL_UINT == 1 && MIZU_DL_FLOAT == 2 &&
         MIZU_DL_BFLOAT == 4 && MIZU_DL_COMPLEX == 5 && MIZU_DL_BOOL == 6 &&
         MIZU_DL_CPU == 1 && MIZU_DL_CUDA == 2);

  mizu_binding b;
  memset(&b, 0xff, sizeof b);
  mizu_binding_init(&b);
  assert(b.size == sizeof b && b.stage == NULL && b.read == NULL &&
         b.exec == NULL && b.ctx == NULL && b.ident == 0 && b.flags == 0);

  /* The dual forms compute the wire-format offsets, in either mode. */
  unsigned char region[MIZU_HEADER_SIZE];
  memset(region, 0, sizeof region);
  atomic_store_explicit(mizu_zc_rc(region), 7, memory_order_relaxed);
  atomic_store_explicit(mizu_zc_flags_(region), 3, memory_order_relaxed);
  uint32_t rc_word;
  memcpy(&rc_word, region + MIZU_ZC_REFCOUNT_OFF, sizeof rc_word);
  assert(rc_word == 7);
  uint32_t fl_word;
  memcpy(&fl_word, region + MIZU_ZC_FLAGS_OFF, sizeof fl_word);
  assert(fl_word == 3);

  uint32_t epoch = 42;
  mizu_parker pk;
  memset(&pk, 0, sizeof pk);
  pk.epoch = (_Atomic uint32_t *) &epoch;
  assert(mizu_parker_snapshot(&pk) == 42);

  /* The wire helpers, in either mode (the edge cases live in
     tests/unit/test_wire.c; here a smoke pass proves the two forms). */
  assert(mizu_timeout_ms(1.5) == 1500.0);
  assert(mizu_timeout_ms(NAN) == -1 && mizu_timeout_ms(-1) == 0);
  assert(mizu_timeout_ms(1e306) == -1);
  unsigned char na8[8];
  mizu_store_na_real(na8);
  uint64_t na_bits;
  memcpy(&na_bits, na8, 8);
  assert(na_bits == MIZU_NA_REAL_BITS);
  assert(mizu_aux_rawspill_pool(MIZU_TYPE_INT64, 27) ==
         ((uint64_t) 32 | ((uint64_t) 27 << 8)));
  assert(mizu_aux_shm_vec(MIZU_TYPE_REAL, 1u << 20) ==
         ((uint64_t) 14 | ((uint64_t) (1u << 20) << 8)));
  assert(mizu_aux_type(mizu_aux_shm_vec(MIZU_TYPE_REAL, 1u << 20)) == 14);
  assert(mizu_aux_hi(mizu_aux_rawspill_pool(MIZU_TYPE_INT64, 27)) == 27);
  static const struct {
    int64_t n, offsets, encoding, data;
  } geometry[] = {
    { 0, 0, 64, 64 },     { 1, 64, 128, 192 },
    { 8, 64, 192, 256 },  { 9, 64, 192, 256 },
    { 64, 64, 640, 704 }, { 65, 64, 640, 768 }
  };
  for (size_t i = 0; i < sizeof geometry / sizeof geometry[0]; i++) {
    mizu_mizs_geom g = mizu_mizs_geometry(geometry[i].n);
    assert(g.validity == 0 && g.offsets == geometry[i].offsets &&
           g.encoding == geometry[i].encoding && g.data == geometry[i].data);
    assert(MIZU_MIZS_DATA_OFF(geometry[i].n) == g.data);
  }
  unsigned char mizh[MIZU_HEADER_SIZE + 24];
  memset(mizh, 0xAA, sizeof mizh);
  mizu_mizh_write(mizh, MIZU_TYPE_REAL, 3);
  int wtype = 0;
  int64_t nelem = 0;
  int64_t valid[2] = { 1, 1 };
  assert(mizu_mizh_check(mizh, sizeof mizh, &wtype, &nelem, valid) == 0);
  assert(wtype == MIZU_TYPE_REAL && nelem == 3);
  assert(valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_ABSENT);
  mizu_mizh_validity_set(mizh, MIZU_VALID_ABSENT, MIZU_VALID_NA_FREE);
  assert(mizu_mizh_check(mizh, sizeof mizh, &wtype, &nelem, valid) == 0 &&
         valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_NA_FREE);
  {
    const int64_t bitmap[2] = { 64, 3 };
    const int64_t lazy[2] = { 0, 0 };
    const int64_t na_free[2] = { 0, -1 };
    assert(mizu_valid_kind(bitmap) == MIZU_VALIDITY_BITMAP);
    assert(mizu_valid_kind(lazy) == MIZU_VALIDITY_LAZY);
    assert(mizu_valid_kind(na_free) == MIZU_VALIDITY_NA_FREE);
  }
  uint32_t rc_after_write;
  memcpy(&rc_after_write, mizh + MIZU_ZC_REFCOUNT_OFF, sizeof rc_after_write);
  assert(rc_after_write == 0);   /* the reserved band write zeroed it */

  {
    mizu_tensor_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.code = MIZU_DL_FLOAT;
    desc.bits = 32;
    desc.lanes = 1;
    desc.device_type = MIZU_DL_CPU;
    desc.home = 1;
    unsigned char mizt[68];
    int64_t span = 0;
    assert(mizu_mizt_size(&desc, &span, NULL) == sizeof mizt && span == 4);
    void *data = mizu_mizt_write(mizt, &desc);
    assert(data == mizt + 64);
    memset(data, 0xA5, 4);
    mizu_mizt_geom geom;
    assert(mizu_mizt_check(mizt, sizeof mizt, &geom) == 0);
    assert(geom.ndim == 0 && geom.contig == 1 && geom.numel == 1 &&
           geom.data_bytes == 4 && geom.total == sizeof mizt &&
           geom.data == data);
  }

  {
    int32_t ints[4] = { 1, MIZU_NA_INT32, 3, MIZU_NA_INT32 };
    uint8_t bitmap[1] = { 0 };
    assert(mizu_na_build(MIZU_TYPE_INT, bitmap, ints, 4, 1) == 2);
    assert(bitmap[0] == 0x0a);
    int32_t copied[4] = { 0 };
    bitmap[0] = 0x05;
    assert(mizu_na_apply(MIZU_TYPE_INT, copied, ints, bitmap, 4) == 2);
    assert(copied[0] == 1 && copied[1] == MIZU_NA_INT32 &&
           copied[2] == 3 && copied[3] == MIZU_NA_INT32);
  }

  {
    int32_t ints[128];
    uint8_t bitmap[17] = { 0 };
    uint64_t nulls = 0;
    for (uint64_t i = 0; i < 128; i++) {
      ints[i] = i % 7 == 0 ? MIZU_NA_INT32 : (int32_t) i;
      nulls += i % 7 == 0;
    }
    assert(mizu_na_build(MIZU_TYPE_INT, bitmap, ints, 128, 3) == nulls);
    for (uint64_t i = 0; i < 128; i++) {
      const uint64_t bit = i + 3;
      assert(((bitmap[bit >> 3] >> (bit & 7)) & 1) == (i % 7 != 0));
    }
    assert((bitmap[16] & 0xF8) == 0);
  }

  {
    unsigned char mizs[256] = { 0 };
    const uint32_t magic = MIZU_MAGIC_STR;
    const int64_t one = 1, block = 192;
    memcpy(mizs, &magic, 4);
    memcpy(mizs + MIZU_MIZS_COUNT_OFF, &one, 8);
    memcpy(mizs + MIZU_MIZS_STR_SIZE_OFF, &block, 8);
    int64_t n = 0, str_size = 0, attrs_size = -1;
    assert(mizu_mizs_check(mizs, sizeof mizs, &n, &str_size, &attrs_size) == 0);
    assert(n == 1 && str_size == 192 && attrs_size == 0);

    unsigned char mizl[132] = { 0 };
    const uint32_t list_magic = MIZU_MAGIC_LIST;
    const int32_t one32 = 1, int_type = MIZU_TYPE_INT;
    const int64_t data_offset = 128, data_size = 4, length = 1;
    memcpy(mizl, &list_magic, 4);
    memcpy(mizl + MIZU_MIZL_COUNT_OFF, &one32, 4);
    memcpy(mizl + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_OFFSET_OFF,
           &data_offset, 8);
    memcpy(mizl + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF,
           &data_size, 8);
    memcpy(mizl + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF,
           &int_type, 4);
    memcpy(mizl + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_LENGTH_OFF, &length, 8);
    int64_t attrs_off = -1;
    assert(mizu_mizl_check(mizl, sizeof mizl, &n, &attrs_off, &attrs_size,
                           valid) == 0);
    assert(n == 1 && attrs_off == 0 && attrs_size == 0 &&
           valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_ABSENT);
    int64_t table[2] = { -1, -1 };
    assert(mizu_mizl_table(mizl, sizeof mizl, table) == 0 &&
           table[0] == 0 && table[1] == 0);
    mizu_mizl_entry entry;
    assert(mizu_mizl_elem(mizl, sizeof mizl, 0, &entry) == 0);
    assert(entry.data_offset == 128 && entry.data_size == 4 &&
           entry.sexptype == MIZU_TYPE_INT && entry.length == 1);
  }

  {
    uint8_t payload[8] = { 0 };
    mizu_slot_hdr hdr = { 0 };
    assert(mizu_stage_raw(NULL, 3, MIZU_TYPE_INT, &hdr, payload, 8) == payload);
    assert(hdr.kind == MIZU_KIND_RAWVEC && hdr.len == 3 &&
           hdr.aux == MIZU_TYPE_INT);
  }

  assert(MIZU_RSER_MAGIC_B == 'B' && MIZU_RSER_MAGIC_X == 'X' &&
         MIZU_RSER_MAGIC_A == 'A');
  assert(MIZU_PYMIZU_BUNDLE_MAGIC == 'Q' &&
         MIZU_PYMIZU_PICKLE_MAGIC == 0x80);
  assert(mizu_stream_is_r_private('B') && mizu_stream_is_r_private('X') &&
         mizu_stream_is_r_private('A'));
  assert(!mizu_stream_is_r_private(MIZU_CODEC_MAGIC) &&
         !mizu_stream_is_r_private(MIZU_PYMIZU_CODEC_MAGIC) &&
         !mizu_stream_is_r_private(MIZU_PYMIZU_BUNDLE_MAGIC) &&
         !mizu_stream_is_r_private(MIZU_PYMIZU_PICKLE_MAGIC) &&
         !mizu_stream_is_r_private(MIZU_INTEROP_MAGIC));

  {
    static const struct { char format; int width, is_signed; } indices[] = {
      { 'c', 1, 1 }, { 'C', 1, 0 }, { 's', 2, 1 }, { 'S', 2, 0 },
      { 'i', 4, 1 }, { 'I', 4, 0 }, { 'l', 8, 1 }, { 'L', 8, 0 }
    };
    for (size_t i = 0; i < sizeof indices / sizeof indices[0]; i++) {
      int width = 0, is_signed = 0;
      assert(mizu_arrow_dict_index(indices[i].format, &width, &is_signed) == 1);
      assert(width == indices[i].width && is_signed == indices[i].is_signed);
    }
    int width = -1, is_signed = -1;
    assert(mizu_arrow_dict_index('g', &width, &is_signed) == 0);
    assert(width == 0 && is_signed == 0);
  }

  {
    const uint8_t validity[1] = { 0x05 };
    const void *valid_buffers[2] = { validity, NULL };
    ArrowArray valid_arr = { .length = 2, .null_count = 2, .offset = 1,
                             .n_buffers = 2, .buffers = valid_buffers };
    assert(mizu_arrow_valid(&valid_arr, 0) == 0);
    assert(mizu_arrow_valid(&valid_arr, 1) == 1);
    valid_arr.null_count = 0;
    assert(mizu_arrow_valid(&valid_arr, 0) == 1);

    const int32_t offsets[4] = { 0, 2, 5, 9 };
    const uint8_t text[] = "0123456789";
    const void *buffers[3] = { validity, offsets, text };
    ArrowArray arr = { .length = 2, .null_count = 0, .offset = 1,
                       .n_buffers = 3, .buffers = buffers };
    const uint8_t *ptr = NULL;
    int32_t len = 0;
    assert(mizu_arrow_str_at(&arr, 0, MIZU_ARROW_STR_UTF8, &ptr, &len) == 1);
    assert(len == 3 && memcmp(ptr, "234", 3) == 0);

    const int64_t large_offsets[3] = { 0, 3, 6 };
    buffers[1] = large_offsets;
    arr.offset = 0;
    arr.length = 2;
    assert(mizu_arrow_str_at(&arr, 1, MIZU_ARROW_STR_LARGE, &ptr, &len) == 1);
    assert(len == 3 && memcmp(ptr, "345", 3) == 0);

    uint8_t view[16] = { 0 };
    const int32_t view_len = 4;
    memcpy(view, &view_len, 4);
    memcpy(view + 4, "test", 4);
    buffers[1] = view;
    arr.length = 1;
    assert(mizu_arrow_str_at(&arr, 0, MIZU_ARROW_STR_VIEW, &ptr, &len) == 1);
    assert(len == 4 && memcmp(ptr, "test", 4) == 0);
  }

  /* The caller-area frame writer: the reserved band and the warning counts
     are the write's to clear, and the tree it leaves passes the reader. */
  {
    ArrowSchema col = { .format = "i", .name = "x" };
    ArrowSchema *kids[1] = { &col };
    ArrowSchema root = { .format = "+s", .n_children = 1, .children = kids };
    const int32_t x[2] = { 7, INT32_MIN };
    const void *xb[2] = { NULL, x };
    ArrowArray ax = { .length = 2, .n_buffers = 2, .buffers = xb,
                      .n_children = -1 };
    ArrowArray *bk[1] = { &ax };
    const void *rb[1] = { NULL };
    ArrowArray batch = { .length = 2, .n_buffers = 1, .buffers = rb,
                         .n_children = 1, .children = bk };
    const ArrowArray *batches[1] = { &batch };
    mizu_arrow *a = NULL;
    assert(mizu_arrow_open(&a, &root, batches, 1, 0) == MIZU_OK);
    const size_t total = mizu_arrow_size(a);
    _Alignas(64) unsigned char region[1024];
    assert(total >= MIZU_HEADER_SIZE && total <= sizeof region);
    memset(region, 0xA5, sizeof region);
    mizu_arrow_warn warn;
    memset(&warn, 0xA5, sizeof warn);
    mizu_arrow_write(a, region, &warn);
    assert(warn.n_range == 0 && warn.n_intmin == 1 && warn.n_int64 == 0);
    assert(atomic_load(mizu_zc_rc(region)) == 0);
    assert(atomic_load(mizu_zc_flags_(region)) == 0);
    int64_t n = 0, aoff = 0, asz = 0, valid[2] = { 0, 0 };
    assert(mizu_mizl_check(region, total, &n, &aoff, &asz, valid) == 0);
    assert(n == 1);
    mizu_mizl_entry e;
    assert(mizu_mizl_elem(region, total, 0, &e) == 0);
    assert(e.sexptype == MIZU_TYPE_INT && e.length == 2);
    assert(memcmp(region + e.data_offset, x, sizeof x) == 0);
    mizu_arrow_close(a);
  }

  /* The interchange emit helpers, in either mode: the counting form and
     the writing form agree, and the cursor reads back what was written. */
  unsigned char ixb[64];
  size_t off = mizu_ix_put_header(ixb);
  off += mizu_ix_put_list_begin(ixb + off, 3);
  off += mizu_ix_put_int(ixb + off, -7000000000LL);
  off += mizu_ix_put_str(ixb + off, "hi", 2);
  off += mizu_ix_put_lgl(ixb + off, MIZU_IX_LGL_NA);
  assert(mizu_ix_put_header(NULL) + mizu_ix_put_list_begin(NULL, 3) +
         mizu_ix_put_int(NULL, -7000000000LL) +
         mizu_ix_put_str(NULL, "hi", 2) + mizu_ix_put_lgl(NULL, MIZU_IX_LGL_NA) == off);
  mizu_ix cur;
  assert(mizu_ix_open(&cur, ixb, off) == MIZU_OK);
  mizu_ix_item it;
  assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_LIST &&
         it.count == 3);
  assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_INT);
  int64_t back;
  memcpy(&back, &it.u64[0], 8);
  assert(back == -7000000000LL);
  assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_STR1 &&
         it.len == 2 && memcmp(it.ptr, "hi", 2) == 0);
  assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_LGL &&
         it.u64[0] == MIZU_IX_LGL_NA);
  assert(mizu_ix_end(&cur) == MIZU_OK);

  off = mizu_ix_put_header(ixb);
  off += mizu_ix_put_ref(ixb + off, "mizu_ab", 8);
  assert(mizu_ix_put_header(NULL) + mizu_ix_put_ref(NULL, "mizu_ab", 8) ==
         off);
  assert(mizu_ix_put_ref(ixb, "mizu_ab", 0) == 0);
  assert(mizu_ix_open(&cur, ixb, off) == MIZU_OK);
  assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_REF &&
         it.len == 8 && memcmp(it.ptr, "mizu_ab", 8) == 0);
  assert(mizu_ix_end(&cur) == MIZU_OK);

  /* The byte-shape helpers, in either mode: a smoke pass (the matrices
     live in tests/unit/test_interop.c). */
  assert(mizu_ix_utf8_valid("abc", 3) == 1);
  assert(mizu_ix_utf8_valid("\xc3\xa9", 2) == 1);       /* U+00E9 */
  assert(mizu_ix_utf8_valid("\xc0\xaf", 2) == 0);       /* overlong */
  assert(mizu_ix_utf8_valid("", 0) == 1);
  assert(mizu_ix_tag_of(MIZU_TYPE_LGL) == MIZU_IX_TAG_LGLV &&
         mizu_ix_tag_of(MIZU_TYPE_INT) == MIZU_IX_TAG_INTV &&
         mizu_ix_tag_of(MIZU_TYPE_REAL) == MIZU_IX_TAG_REALV &&
         mizu_ix_tag_of(MIZU_TYPE_CPLX) == MIZU_IX_TAG_CPLXV &&
         mizu_ix_tag_of(MIZU_TYPE_RAW) == MIZU_IX_TAG_RAWV &&
         mizu_ix_tag_of(MIZU_TYPE_INT64) == MIZU_IX_TAG_I64V);
  assert(mizu_ix_tag_of(0) == 0 && mizu_ix_tag_of(99) == 0);
  assert(MIZU_IX_ERR_OVERHEAD == 25u && MIZU_IX_ERR_TYPE_SHARE == 128u);
  assert(sizeof(MIZU_IX_ATTR_CLASS) == 6 &&
         sizeof(MIZU_IX_CLASS_POSIXCT) == 8 &&
         sizeof(MIZU_IX_UNIT_WEEKS) == 6);

  /* The err framer: fits the slot by construction, and the cursor reads
     back the truncated spans (the full budget matrix is the unit tier's). */
  {
    unsigned char eb[256];
    const char *long_msg = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const size_t budget = 64, type_len = 10;
    size_t en = mizu_ix_write_err(eb, budget, "some.error", type_len,
                                  long_msg, 40, "detail", 6, 0, 0);
    assert(en <= budget);
    assert(mizu_ix_write_err(NULL, budget, "some.error", type_len, long_msg,
                             40, "detail", 6, 0, 0) == en);
    assert(mizu_ix_open(&cur, eb, en) == MIZU_OK);
    assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_ERR &&
           it.err_flags == 0);
    assert(it.err_str[0].len == 10 &&
           memcmp(it.err_str[0].ptr, "some.error", 10) == 0);
    const size_t msg_cap = budget / 2 < budget - MIZU_IX_ERR_OVERHEAD - type_len
      ? budget / 2 : budget - MIZU_IX_ERR_OVERHEAD - type_len;
    assert(it.err_str[1].len == msg_cap);
    assert(it.err_str[2].len == 0);           /* the budget is spent */
    assert(mizu_ix_end(&cur) == MIZU_OK);

    /* short spans survive whole; the index rides flags bit 0 */
    en = mizu_ix_write_err(eb, 64, "type", 4, "msg", 3, "detail", 6, 1, 42);
    assert(mizu_ix_open(&cur, eb, en) == MIZU_OK);
    assert(mizu_ix_next(&cur, &it) == MIZU_OK && it.kind == MIZU_IX_ERR &&
           it.err_flags == MIZU_IX_ERR_HAS_INDEX && it.err_index == 42);
    assert(it.err_str[2].len == 6 &&
           memcmp(it.err_str[2].ptr, "detail", 6) == 0);
    assert(mizu_ix_end(&cur) == MIZU_OK);
  }

  {
    unsigned char tb[64];
    size_t tn = mizu_ix_put_header(tb);
    tn += mizu_ix_put_task(tb + tn, MIZU_LANG_PYTHON, 0, 7);
    tn += mizu_ix_put_str(tb + tn, "pkg::fn", 7);
    tn += mizu_ix_put_list_begin(tb + tn, 0);
    tn += mizu_ix_put_dict_begin(tb + tn, 0);
    assert(mizu_ixt_open(&cur, tb, tn, &it, 1) == MIZU_OK &&
           it.kind == MIZU_IX_TASK && it.u64[0] == 7);
    assert(mizu_ixt_want_code(&cur, &it) == MIZU_OK &&
           it.kind == MIZU_IX_STR1 && it.len == 7);
    assert(mizu_ixt_want_list(&cur, &it) == MIZU_OK &&
           it.kind == MIZU_IX_LIST);
    assert(mizu_ixt_want_dict(&cur, &it) == MIZU_OK &&
           it.kind == MIZU_IX_DICT);
    assert(mizu_ix_end(&cur) == MIZU_OK);

    /* a kind above the site's ceiling declines with the shim's text */
    tn = mizu_ix_put_header(tb);
    tn += mizu_ix_put_task(tb + tn, MIZU_LANG_R, 2, 0);
    tn += mizu_ix_put_str(tb + tn, "r", 1);
    tn += mizu_ix_put_int(tb + tn, 0);
    tn += mizu_ix_put_nil(tb + tn);
    assert(mizu_ixt_open(&cur, tb, tn, &it, 1) == MIZU_ERR);
    assert(strstr(mizu_last_error_message(),
                  "unsupported task kind 0x02") != NULL);

    /* a non-task first item takes the shim's malformed text */
    tn = mizu_ix_put_header(tb);
    tn += mizu_ix_put_nil(tb + tn);
    assert(mizu_ixt_open(&cur, tb, tn, &it, 1) == MIZU_ERR);
    assert(strstr(mizu_last_error_message(), "no task tag") != NULL);
  }

  /* Runner generation packing: both dual forms preserve the exact bits. */
  {
    const int64_t word = mizu_ix_runner_gen_pack(0x200000u, 1u);
    uint64_t bits;
    memcpy(&bits, &word, sizeof bits);
    assert(bits == UINT64_C(0x0020000000000001));
    uint32_t ordinal = 0, generation = 0;
    mizu_ix_runner_gen_unpack(word, &ordinal, &generation);
    assert(ordinal == 0x200000u && generation == 1u);
  }

  /* Byte-stream reservation: both dual forms stage and read every tier. */
  {
    mizu_binding hostb, peerb;
    mizu_binding_bytes(&hostb);
    hostb.stage = bytes_stage;
    mizu_binding_bytes(&peerb);
    mizu_channel_opts opts;
    mizu_channel_opts_init(&opts);
    opts.capacity = 8;
    opts.slot_size = 128;
    opts.arena_size = 128;
    mizu_channel *host = NULL, *peer = NULL;
    assert(mizu_channel_create(&host, &opts, &hostb) == MIZU_OK);
    char token[64];
    assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
    assert(mizu_channel_attach(&peer, token, &peerb) == MIZU_OK);
    assert(mizu_channel_ready_set(peer) == MIZU_OK);
    assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);

    uint8_t data[512];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t) i;
    const size_t sizes[] = { 1, 128, 512 };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
      mizu_bytes out = { data, sizes[i] };
      assert(mizu_channel_send(host, &out) == MIZU_OK);
      void *obj = NULL;
      assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
      mizu_bytes *in = obj;
      assert(in->len == sizes[i] && memcmp(in->data, data, sizes[i]) == 0);
      mizu_bytes_free(in);
    }
    assert(staged_n == 3 && staged_kinds[0] == MIZU_KIND_INLINE &&
           staged_kinds[1] == MIZU_KIND_ARENA &&
           staged_kinds[2] == MIZU_KIND_SHM_RAW);
    mizu_channel_destroy(host);
    mizu_channel_destroy(peer);
  }

  assert(mizu_version() != NULL);
  assert(mizu_now() > 0.0);
  assert(mizu_self_pid() > 0);
  const char *summary, *hint;
  mizu_err_describe(MIZU_ERRCAT_NOSPACE, &summary, &hint);
  assert(summary != NULL && hint != NULL);

  printf("ext_surface: OK (%d symbol refs, %s mode)\n", refs,
#ifdef EXT_PROBE_EXPORTS
         "exports-probe"
#else
         "inline"
#endif
  );
  return 0;
}
