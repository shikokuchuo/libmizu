/* stage_bytes.c — the INLINE / ARENA / SHM_RAW byte-stream reservation. */

#include <string.h>

#include "internal.h"

#ifdef MIZU_TEST_HOOKS
int mizu_stage_bytes_test_fail = 0;
#endif

void *mizu_stage_bytes_spill(mizu_handle *h, size_t n, mizu_slot_hdr *hdr,
                            uint8_t *payload, uint32_t inline_max) {
  (void) inline_max;
  if (n == 0) {
    mizu_err_record(h, MIZU_ERRCAT_OTHER,
                   "byte-stream reservation requires n > 0");
    return NULL;
  }
  if (n > SIZE_MAX - 63) {
    mizu_err_record(h, MIZU_ERRCAT_NOSPACE,
                   "byte-stream payload is too large");
    return NULL;
  }

  uint64_t off;
  uint8_t *chunk = mizu_stage_arena_alloc(h, MIZU_ALIGN64(n), &off);
  if (chunk != NULL) {
    hdr->kind = MIZU_KIND_ARENA;
    hdr->len = 0;
    hdr->aux = off;
    uint64_t n64 = (uint64_t) n;
    memcpy(payload, &n64, sizeof(n64));
    return chunk;
  }

  mizu_stage_reap(h);
#ifdef MIZU_TEST_HOOKS
  if (mizu_stage_bytes_test_fail) {
    mizu_err_record(h, MIZU_ERRCAT_OTHER,
                   "injected byte-stream spill failure");
    return NULL;
  }
#endif
  mizu_shm *shm;
  if (mizu_stage_spill_get(h, n, &shm) != MIZU_OK) return NULL;
  hdr->kind = MIZU_KIND_SHM_RAW;
  hdr->len = (uint32_t) shm->name_len;
  hdr->aux = (uint64_t) n;
  memcpy(payload, shm->name, shm->name_len);
  mizu_stage_retain(h, shm);
  return shm->addr;
}
