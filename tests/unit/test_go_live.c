#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "internal.h"

static int go_live_pending;

static void check_go_live(const void *status, uint64_t desired) {
  if (!go_live_pending || desired != MIZU_SUB_LIVE) return;
  go_live_pending = 0;
  const mizu_sub_slot *slot = (const mizu_sub_slot *) (
    (const unsigned char *) status - offsetof(mizu_sub_slot, status)
  );
  assert(slot->rs_start == 0);
  assert(slot->rs_count == 8);
}

#define GO_LIVE_CAS_N(type, ptr, expected, desired, success, failure)       \
  __atomic_compare_exchange_n((type *) (ptr), (type *) (expected),          \
                              (type) (desired), 0, success, failure)
#undef atomic_compare_exchange_strong_explicit
#define atomic_compare_exchange_strong_explicit(ptr, expected, desired,     \
                                                success, failure)          \
  (check_go_live((ptr), (uint64_t) (desired)),                             \
   _Generic((ptr),                                                         \
     _Atomic(uint64_t) *: GO_LIVE_CAS_N(                                   \
       uint64_t, ptr, expected, desired, success, failure),                \
     _Atomic(int64_t) *: GO_LIVE_CAS_N(                                    \
       int64_t, ptr, expected, desired, success, failure),                 \
     _Atomic(uint32_t) *: GO_LIVE_CAS_N(                                   \
       uint32_t, ptr, expected, desired, success, failure),                \
     _Atomic(int32_t) *: GO_LIVE_CAS_N(                                    \
       int32_t, ptr, expected, desired, success, failure)))
#include "../../src/pool.c"

int main(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  mizu_binding binding;
  mizu_binding_bytes(&binding);
  mizu_pool *pool = NULL;
  go_live_pending = 1;
  assert(mizu_pool_create(&pool, &opts, &binding) == MIZU_OK);
  assert(!go_live_pending);
  mizu_pool_destroy(pool);
  puts("test_go_live: ok");
  return 0;
}
