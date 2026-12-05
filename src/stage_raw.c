/* stage_raw.c — the raw-tier staging reservation: the RAWVEC / arena
   RAWSPILL / region RAWSPILL / flat-SHM_VEC decision tree, single-sourced
   for the bindings. n > UINT32_MAX skips the arena: hdr->len is 32-bit. */

#include <string.h>

#include "mizu_ext.h"

/* spill_get_zc owns the reserved-band clear on the staged path. */
static void raw_mizh_write(void *base, int wire_type, int64_t n_elems) {
  const uint32_t magic = MIZU_MAGIC_VEC;
  const int32_t t32 = wire_type;
  const int64_t zero64 = 0;
  memcpy(base, &magic, 4);
  memcpy((uint8_t *) base + MIZU_MIZH_TYPE_OFF, &t32, 4);
  memcpy((uint8_t *) base + MIZU_MIZH_COUNT_OFF, &n_elems, 8);
  memcpy((uint8_t *) base + MIZU_MIZH_ATTRS_OFF, &zero64, 8);
}

static uint8_t *raw_reserve_shm_vec(mizu_handle *h, uint64_t n, int wire_type,
                                    size_t elt, mizu_slot_hdr *hdr,
                                    uint8_t *payload) {
  uint64_t total = (uint64_t) MIZU_HEADER_SIZE + n;
  mizu_shm *shm;
  if (mizu_stage_spill_get_zc(h, (size_t) total, &shm) != MIZU_OK) return NULL;
  uint8_t *base = (uint8_t *) shm->addr;
  raw_mizh_write(base, wire_type, (int64_t) (n / elt));
  hdr->kind = MIZU_KIND_SHM_VEC;
  hdr->len = (uint32_t) shm->name_len;
  hdr->aux = mizu_aux_shm_vec(wire_type, total);
  memcpy(payload, shm->name, shm->name_len);
  mizu_stage_retain_zc(h, shm);
  return base + MIZU_HEADER_SIZE;
}

void *mizu_stage_raw_spill(mizu_handle *h, uint64_t n, int wire_type,
                          mizu_slot_hdr *hdr, uint8_t *payload,
                          uint32_t inline_max) {
  /* non-atomic types have no element size: the flat SHM_VEC reserve would
     divide by zero computing the element count */
  const size_t elt = mizu_type_elt_size(wire_type);
  if (elt == 0) return NULL;
  const uint64_t zc_gate = (uint64_t) inline_max > MIZU_ZC_FLOOR ?
    (uint64_t) inline_max : (uint64_t) MIZU_ZC_FLOOR;
  /* zc_ok implies !churn, so the arena-first condition below needs no
     separate churn term */
  const int zc_ok = n >= zc_gate && !mizu_handle_churn(h);

  if (mizu_handle_kind(h) == MIZU_HTYPE_POOL) {
    if (zc_ok) {
      uint8_t *dst = raw_reserve_shm_vec(h, n, wire_type, elt, hdr, payload);
      if (dst != NULL) return dst;
    }
    if (n > UINT32_MAX) return NULL;
    mizu_shm *shm;
    if (mizu_stage_spill_get(h, (size_t) n, &shm) != MIZU_OK) return NULL;
    hdr->kind = MIZU_KIND_RAWSPILL;
    hdr->len = (uint32_t) n;
    hdr->aux = mizu_aux_rawspill_pool(wire_type, shm->name_len);
    memcpy(payload, shm->name, shm->name_len);
    mizu_stage_retain(h, shm);
    return (uint8_t *) shm->addr;
  }

  uint64_t off;
  uint8_t *chunk = NULL;
  if (n <= UINT32_MAX) {
    if (!zc_ok || n <= MIZU_ZC_FLOOR_RAW)
      chunk = (uint8_t *) mizu_stage_arena_alloc(h, MIZU_ALIGN64(n), &off);
    if (chunk == NULL && zc_ok) {
      mizu_stage_reap(h);
      uint8_t *dst = raw_reserve_shm_vec(h, n, wire_type, elt, hdr, payload);
      if (dst != NULL) return dst;
      chunk = (uint8_t *) mizu_stage_arena_alloc(h, MIZU_ALIGN64(n), &off);
    }
  } else if (zc_ok) {
    mizu_stage_reap(h);
    return raw_reserve_shm_vec(h, n, wire_type, elt, hdr, payload);
  }
  if (chunk == NULL) return NULL;
  hdr->kind = MIZU_KIND_RAWSPILL;
  hdr->len = (uint32_t) n;
  hdr->aux = (uint64_t) (uint32_t) wire_type;
  memcpy(payload, &off, sizeof off);
  return chunk;
}
