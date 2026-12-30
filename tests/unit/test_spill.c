/* Unit tier: the spill free list, lent-region ledger, zc producer-loan
   release, retain table, open cache, and the staging services — exercised
   in-process over a bare handle (no transport). Assert-based; run via
   `make test`. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/utsname.h>
#endif
#if defined(MIZU_DEBUG) && !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "internal.h"

/* The spill services need only the base members. */
static mizu_handle h;
static int drops;
static void *last_drop;

static void count_drop(void *ctx, void *pin) {
  (void) ctx;
  drops++;
  last_drop = pin;
}

static void handle_reset(void) {
  memset(&h, 0, sizeof(h));
  h.binding.drop = count_drop;
  drops = 0;
  last_drop = NULL;
}

static void retain_zc(mizu_shm *region) {
  mizu_mizh_write(region->addr, MIZU_TYPE_RAW, 0);
  mizu_stage_retain_zc(&h, region);
}

#if defined(MIZU_DEBUG) && !defined(_WIN32)
static void expect_abort(pid_t pid) {
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
}
#endif

static void staging_misuse_tests(void) {
  handle_reset();
  mizu_shm *checkout = mizu_spill_region_get(&h.fl, 100);
  mizu_shm *other = NULL;
  mizu_keeper tab[1];
  memset(tab, 0, sizeof tab);
  assert(checkout != NULL);
  assert(mizu_shm_create_heap(&other, 4096) == MIZU_ERRCAT_NONE);
#if defined(MIZU_DEBUG) && !defined(_WIN32)
#  define EXPECT_ABORT(call)                                                   \
    do {                                                                       \
      pid_t pid = fork();                                                      \
      assert(pid >= 0);                                                        \
      if (pid == 0) {                                                          \
        call;                                                                  \
        _exit(0);                                                              \
      }                                                                        \
      expect_abort(pid);                                                       \
    } while (0)
  EXPECT_ABORT(mizu_spill_region_get(&h.fl, 100));
  EXPECT_ABORT((mizu_stage_retain(&h, checkout),
                mizu_keeper_commit(&h, tab, 0),
                mizu_keeper_commit(&h, tab, 0)));
#  undef EXPECT_ABORT
#endif
  assert(mizu_stage_retain(&h, other) == MIZU_ERR);
  assert(mizu_stage_retain_zc(&h, other) == MIZU_ERR);
  assert(mizu_stage_retain_zc(&h, NULL) == MIZU_ERR);
  assert(h.fl.staging == checkout && h.fl.staging_kind == MIZU_KEEP_FREE);
  assert(mizu_stage_retain(&h, checkout) == MIZU_OK);
  assert(mizu_stage_retain(&h, checkout) == MIZU_ERR);
  assert(mizu_stage_retain_zc(&h, checkout) == MIZU_ERR);
  assert(h.fl.staging_kind == MIZU_KEEP_SPILL &&
         mizu_zc_refcount(checkout) == 0);
  mizu_stage_rollback(&h);
  checkout = mizu_spill_region_get(&h.fl, 100);
  assert(mizu_stage_retain_zc(&h, checkout) == MIZU_OK);
  assert(mizu_stage_retain_zc(&h, checkout) == MIZU_ERR);
  assert(h.fl.staging_kind == MIZU_KEEP_ZC &&
         mizu_zc_refcount(checkout) == 1);
  mizu_stage_rollback(&h);
  assert(mizu_stage_retain_zc(&h, checkout) == MIZU_ERR);
  assert(mizu_stage_retain(&h, NULL) == MIZU_ERR);
  assert(h.fl.staging == NULL && h.fl.staging_kind == MIZU_KEEP_FREE);
#if !defined(MIZU_DEBUG)
  checkout = mizu_spill_region_get(&h.fl, 100);
  mizu_shm *second = mizu_spill_region_get(&h.fl, 100);
  assert(second != NULL && h.fl.staging == second);
#endif
  mizu_stage_rollback(&h);
  mizu_shm_close(other, 1);
  mizu_spill_fl_teardown(&h, &h.fl);
}

static void pin_before_retain_tests(void) {
  handle_reset();
  int pin;
  mizu_shm *region = mizu_spill_region_get(&h.fl, 100);
  mizu_stage_pin(&h, &pin);
  mizu_stage_retain(&h, region);
  assert(h.fl.staging_kind == MIZU_KEEP_SPILL);
  mizu_stage_rollback(&h);
  assert(drops == 1);

  region = mizu_spill_region_get(&h.fl, 100);
  mizu_stage_pin(&h, &pin);
  retain_zc(region);
  assert(h.fl.staging_kind == MIZU_KEEP_ZC && mizu_zc_refcount(region) == 1);
  mizu_stage_rollback(&h);
  assert(drops == 2);
  mizu_spill_fl_teardown(&h, &h.fl);
}

static void zc_checkout_tests(void) {
  handle_reset();
  mizu_shm *region = (mizu_shm *) 1;
  assert(mizu_stage_spill_get_zc(&h, MIZU_HEADER_SIZE - 1, &region) ==
         MIZU_ERR);
  assert(region == NULL && h.fl.staging == NULL && h.fl.n == 0);

  assert(mizu_stage_spill_get_zc(&h, MIZU_HEADER_SIZE, &region) == MIZU_OK);
  memset(region->addr, 0xA5, MIZU_HEADER_SIZE);
  mizu_stage_rollback(&h);

  mizu_shm *recycled = NULL;
  assert(mizu_stage_spill_get_zc(&h, MIZU_HEADER_SIZE, &recycled) == MIZU_OK);
  assert(recycled == region && h.fl.last_reused);
  const uint8_t *base = recycled->addr;
  for (size_t i = 0; i < MIZU_ZC_REFCOUNT_OFF; i++) assert(base[i] == 0xA5);
  for (size_t i = MIZU_ZC_REFCOUNT_OFF; i < MIZU_HEADER_SIZE; i++)
    assert(base[i] == 0);
  mizu_stage_retain_zc(&h, recycled);
  assert(mizu_zc_refcount(recycled) == 1 && mizu_zc_flags(recycled) == 0);
  mizu_stage_rollback(&h);
  assert(h.fl.staging == NULL && h.fl.n == 1 && h.fl.led_n == 0);

  /* A generic spill checkout never clears the zc band. */
  memset((uint8_t *) recycled->addr + MIZU_ZC_REFCOUNT_OFF, 0xA5,
         MIZU_HEADER_SIZE - MIZU_ZC_REFCOUNT_OFF);
  assert(mizu_stage_spill_get(&h, MIZU_HEADER_SIZE, &recycled) == MIZU_OK);
  for (size_t i = MIZU_ZC_REFCOUNT_OFF; i < MIZU_HEADER_SIZE; i++)
    assert(base[i] == 0xA5);
  mizu_stage_rollback(&h);
  mizu_spill_fl_teardown(&h, &h.fl);
  puts("ok zc_checkout");
}

#if defined(MIZU_DEBUG) && !defined(_WIN32)
static void lent_accounting_assert_test(void) {
  handle_reset();
  mizu_keeper tab[1];
  memset(tab, 0, sizeof tab);
  mizu_shm *z = mizu_spill_region_get(&h.fl, 100);
  assert(z != NULL);
  retain_zc(z);
  mizu_keeper_commit(&h, tab, 0);
  mizu_zc_ref(z);
  mizu_keeper_release(&h, tab, 0);
  assert(h.fl.led_n == 1 && h.fl.lent_bytes == z->size);

  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    h.fl.lent_bytes++;
    mizu_zc_unref(z);
    mizu_ledger_sweep(&h.fl, MIZU_LEDGER_MAX);
    _exit(0);
  }
  expect_abort(pid);
  mizu_spill_fl_teardown(&h, &h.fl);
}
#endif

int main(void) {
  handle_reset();

  /* the collect-side keeperless gate: the immediate kinds and an INLINE
     frame stamped with the stager's keeperless claim skip the
     keeper-drop wake; the reference-capable kinds test keeper-ful even
     with the bit set (the claim is INLINE-only) */
  assert(mizu_keeperless(MIZU_KIND_NIL, 0));
  assert(mizu_keeperless(MIZU_KIND_RAWVEC, 0));
  assert(mizu_keeperless(MIZU_KIND_STR1, 0));
  assert(mizu_keeperless(MIZU_KIND_INLINE, MIZU_AUX_F_KEEPERLESS));
  assert(!mizu_keeperless(MIZU_KIND_INLINE, 0));
  assert(!mizu_keeperless(MIZU_KIND_SHM_RAW, MIZU_AUX_F_KEEPERLESS));
  assert(!mizu_keeperless(MIZU_KIND_SHM_VEC, MIZU_AUX_F_KEEPERLESS));
  assert(!mizu_keeperless(MIZU_KIND_RAWSPILL, MIZU_AUX_F_KEEPERLESS));
  /* a REF's torch home is the claim's bit */
  assert(!mizu_keeperless(MIZU_KIND_REF, MIZU_TENSOR_HOME_TORCH));

  mizu_shm *a = mizu_spill_region_get(&h.fl, 100);
  assert(a != NULL && a->size == MIZU_SPILL_FL_FLOOR);
  assert(h.fl.staging == a && !h.fl.last_reused);

  mizu_stage_rollback(&h);
  assert(h.fl.staging == NULL && h.fl.n == 1);

  mizu_shm *b = mizu_spill_region_get(&h.fl, 100);
  assert(b == a && h.fl.last_reused && h.fl.hits == 1 && h.fl.n == 0);

  mizu_keeper tab[8];
  memset(tab, 0, sizeof(tab));
  mizu_stage_retain(&h, b);
  mizu_keeper_commit(&h, tab, 3);
  assert(h.fl.staging == NULL && h.fl.staging_kind == MIZU_KEEP_FREE);
  assert(tab[3].kind == MIZU_KEEP_SPILL && tab[3].region == b &&
         tab[3].key == -1);
  mizu_keeper_release(&h, tab, 3);
  assert(tab[3].kind == MIZU_KEEP_FREE && h.fl.n == 1);

  int token = 42;
  mizu_shm *c = mizu_spill_region_get(&h.fl, 100);
  mizu_stage_retain(&h, c);
  mizu_stage_pin(&h, &token);
  assert(h.fl.staging_kind == MIZU_KEEP_SPILL);   /* pin doesn't rekindle */
  mizu_keeper_commit(&h, tab, 4);
  assert(tab[4].pin == &token);
  mizu_keeper_release(&h, tab, 4);
  assert(drops == 1 && last_drop == &token);

  /* pin-only staging (the serialize tiers): no region, kind PIN */
  mizu_stage_pin(&h, &token);
  assert(h.fl.staging_kind == MIZU_KEEP_PIN && h.fl.staging == NULL);
  mizu_keeper_commit(&h, tab, 5);
  mizu_keeper_release(&h, tab, 5);
  assert(drops == 2);

  mizu_stage_pin(&h, &token);
  mizu_stage_rollback(&h);
  assert(drops == 3 && h.fl.staging_pin == NULL);

  /* discard (the never-published path): region + pin both released */
  mizu_shm *d = mizu_spill_region_get(&h.fl, 100);
  mizu_stage_retain(&h, d);
  mizu_stage_pin(&h, &token);
  mizu_keeper_discard(&h);
  assert(drops == 4 && h.fl.n == 1 && h.fl.staging == NULL);

  mizu_shm *z = mizu_spill_region_get(&h.fl, 100);
  retain_zc(z);
  assert(mizu_zc_refcount(z) == 1 && mizu_zc_flags(z) == 0);
  mizu_keeper_commit(&h, tab, 6);
  mizu_zc_ref(z);                       /* the consumer's view wrap */
  assert(mizu_zc_refcount(z) == 2);
  mizu_keeper_release(&h, tab, 6);      /* consumer-done: loan drops */
  assert(h.fl.led_n == 1 && h.fl.n == 0);   /* views outstanding: lent */
  assert(h.fl.lent_bytes == z->size);
  mizu_ledger_sweep(&h.fl, MIZU_LEDGER_MAX);
  assert(h.fl.led_n == 1);             /* count still 1: stays */
  mizu_zc_unref(z);                     /* the view releases */
  mizu_ledger_sweep(&h.fl, MIZU_LEDGER_MAX);
  assert(h.fl.led_n == 0 && h.fl.n == 1);
  assert(h.fl.lent_bytes == 0);

  /* ZC with no view outstanding: straight to the free list (z was
     popped for this checkout, so only z2 returns) */
  mizu_shm *z2 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(z2);
  mizu_keeper_commit(&h, tab, 7);
  mizu_keeper_release(&h, tab, 7);
  assert(h.fl.n == 1 && h.fl.led_n == 0);

  /* the death backstop: unflagged lent regions rejoin; REFHELD leak +
     unlink (never force-reclaimed) */
  mizu_shm *z3 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(z3);
  mizu_keeper_commit(&h, tab, 0);
  mizu_zc_ref(z3);
  mizu_keeper_release(&h, tab, 0);
  mizu_shm *z4 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(z4);
  mizu_keeper_commit(&h, tab, 1);
  mizu_zc_ref(z4);
  mizu_zc_flag_refheld(z4);
  mizu_keeper_release(&h, tab, 1);
  assert(h.fl.led_n == 2);
  uint32_t before = h.fl.n;
  mizu_ledger_force(&h.fl, -1, -1, 0);
  assert(h.fl.led_n == 0);
  assert(h.fl.n == before + 1);        /* z3 rejoined; z4 leaked + unlinked
                                          (destroyed — not observable) */

  /* keyed force touches only that consumer's entries — kind-tagged, so
     a same-numbered slot of the other namespace never matches */
  mizu_shm *z5 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(z5);
  mizu_keeper_commit(&h, tab, 2);
  mizu_zc_ref(z5);
  tab[2].key = MIZU_LED_KEY(MIZU_LED_WK, 7);   /* the pool's keying */
  tab[2].pid = 100;
  mizu_keeper_release(&h, tab, 2);
  assert(h.fl.led_n == 1);
  mizu_ledger_force(&h.fl, MIZU_LED_WK, 3, 0);    /* a different worker */
  assert(h.fl.led_n == 1);
  mizu_ledger_force(&h.fl, MIZU_LED_SUB, 7, 0);   /* submitter namespace */
  assert(h.fl.led_n == 1);
  mizu_ledger_force(&h.fl, MIZU_LED_WK, 7, 200);  /* another occupant */
  assert(h.fl.led_n == 1);
  mizu_ledger_force(&h.fl, MIZU_LED_WK, 7, 100);
  assert(h.fl.led_n == 0);

  /* the occupant key: a verdict on one occupant of a slot leaves the
     entries of its other occupants (a respawn, a clean departure whose
     process still holds views); 0 matches any occupant */
  mizu_shm *o1 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(o1);
  mizu_keeper_commit(&h, tab, 4);
  mizu_zc_ref(o1);
  tab[4].key = MIZU_LED_KEY(MIZU_LED_WK, 7);
  tab[4].pid = 100;
  mizu_keeper_release(&h, tab, 4);
  mizu_shm *o2 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(o2);
  mizu_keeper_commit(&h, tab, 5);
  mizu_zc_ref(o2);
  tab[5].key = MIZU_LED_KEY(MIZU_LED_WK, 7);
  tab[5].pid = 200;
  mizu_keeper_release(&h, tab, 5);
  assert(h.fl.led_n == 2);
  uint32_t occ_n = h.fl.n;
  mizu_ledger_force(&h.fl, MIZU_LED_WK, 7, 100);
  assert(h.fl.led_n == 1 && h.fl.led_pid[0] == 200 && h.fl.n == occ_n + 1);
  mizu_ledger_force(&h.fl, MIZU_LED_WK, 7, 0);
  assert(h.fl.led_n == 0 && h.fl.n == occ_n + 2);

  /* an over-released region (a consumer's count already at 0 when the
     producer loan drops) never recycles: leaked + unlinked, so no view
     that still maps it is overwritten */
  mizu_shm *o3 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(o3);
  mizu_keeper_commit(&h, tab, 4);
  atomic_store(mizu_zc_rc(o3->addr), 0);   /* the stray unref */
  occ_n = h.fl.n;
  mizu_keeper_release(&h, tab, 4);
  assert(h.fl.n == occ_n && h.fl.led_n == 0);

  /* a REFHELD force clears churn like any reclaim: every drop path runs
     the budget check */
  mizu_shm *z6 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(z6);
  mizu_keeper_commit(&h, tab, 3);
  mizu_zc_ref(z6);
  mizu_zc_flag_refheld(z6);
  mizu_keeper_release(&h, tab, 3);
  assert(h.fl.led_n == 1);
  h.fl.churn = 1;
  mizu_ledger_force(&h.fl, -1, -1, 0);
  assert(h.fl.led_n == 0 && h.fl.churn == 0);

  /* the quota sweep rotates its window across calls: long-held regions
     at the ledger front must not starve the entries behind them */
  mizu_shm *r[4];
  for (int i = 0; i < 4; i++) {
    r[i] = mizu_spill_region_get(&h.fl, 100);
    retain_zc(r[i]);
    mizu_keeper_commit(&h, tab, (uint32_t) i);
    mizu_zc_ref(r[i]);                      /* held: stays lent */
    mizu_keeper_release(&h, tab, (uint32_t) i);
  }
  assert(h.fl.led_n == 4);
  uint32_t n0 = h.fl.n;
  mizu_zc_unref(r[2]);                      /* releasable */
  mizu_zc_unref(r[3]);
  mizu_ledger_sweep(&h.fl, 2);              /* visits r[0], r[1]: held */
  assert(h.fl.led_n == 4 && h.fl.n == n0);
  mizu_ledger_sweep(&h.fl, 2);              /* wraps to r[2], r[3] */
  assert(h.fl.led_n == 2 && h.fl.n == n0 + 2);

  mizu_shm *big = NULL;
  assert(mizu_shm_create_heap(&big, MIZU_SPILL_FL_BYTES + 4096) ==
         MIZU_ERRCAT_NONE);
  uint32_t n_before = h.fl.n;
  mizu_spill_fl_insert(&h.fl, big);
  assert(h.fl.n == n_before && h.fl.large == big &&
         h.fl.large->size == MIZU_SPILL_FL_BYTES + 4096);
  mizu_spill_fl_teardown(&h, &h.fl);
  assert(h.fl.large == NULL && h.fl.n == 0);

  /* The cache owns its mappings (evict/teardown closes them), so store
     consumer-opened mappings and keep the creator handles apart. */
  mizu_open_cache oc;
  memset(&oc, 0, sizeof(oc));
  mizu_shm *keep[MIZU_OPEN_CACHE_MAX + 1];
  char names[MIZU_OPEN_CACHE_MAX + 1][MIZU_NAME_MAX];
  for (int i = 0; i <= MIZU_OPEN_CACHE_MAX; i++) {
    assert(mizu_shm_create_heap(&keep[i], 4096) == MIZU_ERRCAT_NONE);
    snprintf(names[i], sizeof(names[i]), "%s", keep[i]->name);
    mizu_shm *view = mizu_shm_open_ro_heap(names[i]);
    assert(view != NULL);
    mizu_oc_store(&oc, view);
  }
  assert(oc.misses == MIZU_OPEN_CACHE_MAX + 1);
  /* the first entry was evicted (LRU); the rest hit */
  assert(mizu_oc_lookup(&oc, (const unsigned char *) names[0],
                       (uint32_t) strlen(names[0])) == NULL);
  for (int i = 1; i <= MIZU_OPEN_CACHE_MAX; i++)
    assert(mizu_oc_lookup(&oc, (const unsigned char *) names[i],
                         (uint32_t) strlen(names[i])) != NULL);
  mizu_oc_teardown(&oc);
  assert(oc.maps[1] == NULL);
  /* the cache closed its mappings; the creators still own the names */
  for (int i = 0; i <= MIZU_OPEN_CACHE_MAX; i++)
    mizu_shm_close(keep[i], 1);

  mizu_spill_fl_teardown(&h, &h.fl);        /* retire the regions held so far */
  handle_reset();
  mizu_shm *target = NULL;
  assert(mizu_shm_create_heap(&target, 4096) == MIZU_ERRCAT_NONE);
  memset(target->addr, 0x7E, 64);
  mizu_read_ctx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.size = sizeof(ctx);
  ctx.handle = &h;
  mizu_shm *got = mizu_read_region(&ctx, (const uint8_t *) target->name,
                                 target->name_len);
  assert(got != NULL && !ctx.gone);
  assert(((unsigned char *) got->addr)[0] == 0x7E);
  assert(h.oc.hits == 0 && h.oc.misses == 1);
  got = mizu_read_region(&ctx, (const uint8_t *) target->name,
                        target->name_len);
  assert(got != NULL && h.oc.hits == 1);
  /* a vanished name (PID-keyed: no stray region from another run) */
  char gname[64];
  int gn = snprintf(gname, sizeof(gname), "/mizu_0_%ld", mizu_self_pid());
  assert(gn > 0 && (size_t) gn < sizeof(gname));
  mizu_shm *gone = mizu_read_region(&ctx, (const uint8_t *) gname,
                                    (uint32_t) strlen(gname));
  assert(gone == NULL && ctx.gone == 1);
  /* the wire-name grammar gate: a traversal or malformed name is refused
     before the open, reported gone like a vanished region */
  const char *bad_names[] = {
    "/mizu_../x", "/mizu_1", "/mizu_1_2x", "/mizu__1", "/etc/mizu_1_2"
  };
  for (size_t i = 0; i < sizeof bad_names / sizeof *bad_names; i++) {
    ctx.gone = 0;
    assert(mizu_read_region(&ctx, (const uint8_t *) bad_names[i],
                           (uint32_t) strlen(bad_names[i])) == NULL);
    assert(ctx.gone == 1);
  }
  mizu_shm_close(target, 1);
  mizu_oc_teardown(&h.oc);

  handle_reset();
  mizu_shm *t1 = mizu_spill_region_get(&h.fl, 100);
  mizu_stage_retain(&h, t1);
  mizu_stage_pin(&h, &token);
  mizu_keeper_commit(&h, tab, 0);
  mizu_shm *t2 = mizu_spill_region_get(&h.fl, 100);
  mizu_stage_retain(&h, t2);
  mizu_keeper_commit(&h, tab, 1);
  mizu_keeper_release(&h, tab, 1);      /* one in the free list */
  mizu_keepers_teardown(&h, tab, 8);
  assert(drops == 1);
  mizu_spill_fl_teardown(&h, &h.fl);
  assert(h.fl.n == 0 && h.fl.total == 0 && h.fl.staging == NULL);

  /* free-list caps: MIZU_SPILL_FL_CLASS entries per size class — one more
     is destroyed, not listed */
  handle_reset();
  for (int i = 0; i < MIZU_SPILL_FL_CLASS; i++) {
    mizu_shm *q = NULL;
    assert(mizu_shm_create_heap(&q, 4096) == MIZU_ERRCAT_NONE);
    mizu_spill_fl_insert(&h.fl, q);
  }
  assert(h.fl.n == MIZU_SPILL_FL_CLASS);
  mizu_shm *q3 = NULL;
  assert(mizu_shm_create_heap(&q3, 4096) == MIZU_ERRCAT_NONE);
  mizu_spill_fl_insert(&h.fl, q3);
  assert(h.fl.n == MIZU_SPILL_FL_CLASS);
  mizu_spill_fl_teardown(&h, &h.fl);

  /* the byte cap evicts largest-oldest until the insert fits */
  handle_reset();
  mizu_shm *e1 = NULL, *e2 = NULL, *e3 = NULL, *e4 = NULL;
  assert(mizu_shm_create_heap(&e1, (size_t) 16 << 20) == MIZU_ERRCAT_NONE);
  assert(mizu_shm_create_heap(&e2, (size_t) 16 << 20) == MIZU_ERRCAT_NONE);
  assert(mizu_shm_create_heap(&e3, (size_t) 16 << 20) == MIZU_ERRCAT_NONE);
  assert(mizu_shm_create_heap(&e4, (size_t) 16 << 20) == MIZU_ERRCAT_NONE);
  mizu_spill_fl_insert(&h.fl, e1);
  mizu_spill_fl_insert(&h.fl, e2);
  mizu_spill_fl_insert(&h.fl, e3);
  mizu_spill_fl_insert(&h.fl, e4);
  assert(h.fl.n == 4 && h.fl.total == ((size_t) 64 << 20));
  mizu_shm *e5 = NULL;
  assert(mizu_shm_create_heap(&e5, (size_t) 16 << 20) == MIZU_ERRCAT_NONE);
  mizu_spill_fl_insert(&h.fl, e5);   /* over the cap: e1 evicted */
  assert(h.fl.n == 4 && h.fl.total == ((size_t) 64 << 20));
  assert(h.fl.regions[0] == NULL ||
         h.fl.regions[0] != e1);      /* e1's slot was reused */
  mizu_spill_fl_teardown(&h, &h.fl);

  /* every slot occupied (four per class, eight classes): an insert of a
     fresh class destroys outright */
  MIZU_STATIC_ASSERT(4 * 8 == MIZU_SPILL_FL_MAX &&
                     4 <= MIZU_SPILL_FL_CLASS,
                     "the occupied-class fixture fills the free list");
  handle_reset();
  for (int c = 0; c < 8; c++)
    for (int i = 0; i < 4; i++) {
      mizu_shm *o = NULL;
      assert(mizu_shm_create_heap(&o, (size_t) 4096 << c) ==
             MIZU_ERRCAT_NONE);
      mizu_spill_fl_insert(&h.fl, o);
    }
  assert(h.fl.n == MIZU_SPILL_FL_MAX);
  mizu_shm *o17 = NULL;
  assert(mizu_shm_create_heap(&o17, 1 << 20) == MIZU_ERRCAT_NONE);
  mizu_spill_fl_insert(&h.fl, o17);
  assert(h.fl.n == MIZU_SPILL_FL_MAX);
  mizu_spill_fl_teardown(&h, &h.fl);

#ifdef __linux__
  /* the collapsed latch: a born-huge create (kernel >= 6.1) sets it, the
     insert's re-scan skip keeps it, and it rides the pop/reinsert cycle.
     Failure to collapse (older kernel) leaves it 0 — the insert's heal
     attempt then remains live, idempotently. */
  handle_reset();
  {
    struct utsname uts;
    int kv = uname(&uts) == 0
               ? atoi(uts.release) * 100 + atoi(strchr(uts.release, '.') + 1)
               : 0;
    int born_huge = kv >= 601;
    mizu_shm *g = NULL;
    assert(mizu_shm_create_heap(&g, MIZU_HUGE_EXTENT) == MIZU_ERRCAT_NONE);
    assert(g->collapsed == born_huge);
    mizu_spill_fl_insert(&h.fl, g);
    assert(g->collapsed == born_huge);
    mizu_shm *g2 = mizu_spill_region_get(&h.fl, MIZU_HUGE_EXTENT);
    assert(g2 == g && g2->collapsed == born_huge);
    mizu_stage_rollback(&h);
    int found = 0;
    for (int i = 0; i < MIZU_SPILL_FL_MAX; i++)
      if (h.fl.regions[i] == g) found = 1;
    assert(h.fl.n == 1 && found);
    mizu_spill_fl_teardown(&h, &h.fl);
  }
#endif

  /* a free-list miss sweeps the ledger once and retries: a lent region
     whose last view released rejoins and serves the checkout */
  handle_reset();
  mizu_shm *lz = mizu_spill_region_get(&h.fl, 100);
  retain_zc(lz);
  mizu_keeper_commit(&h, tab, 0);
  mizu_zc_ref(lz);
  mizu_keeper_release(&h, tab, 0);    /* lent: rc 1 on the ledger */
  assert(h.fl.led_n == 1 && h.fl.n == 0);
  mizu_zc_unref(lz);
  mizu_shm *lz2 = mizu_spill_region_get(&h.fl, 100);
  assert(lz2 == lz && h.fl.last_reused);
  assert(h.fl.led_n == 0 && h.fl.n == 0);
  mizu_spill_fl_teardown(&h, &h.fl);

  /* the churn budget (a Linux-only signal): a miss with lent regions
     under the budget creates fresh and never engages the fallback; past
     the budget the same miss sets churn, and a reclaim that brings the
     total back under clears it. The past-budget state is
     field-simulated — 256 MB of real regions has no place in a unit
     test */
#ifdef __linux__
  handle_reset();
  mizu_shm *bz = mizu_spill_region_get(&h.fl, 100);
  retain_zc(bz);
  mizu_keeper_commit(&h, tab, 0);
  mizu_zc_ref(bz);
  mizu_keeper_release(&h, tab, 0);
  assert(h.fl.led_n == 1 && h.fl.lent_bytes == bz->size);
  mizu_shm *bz2 = mizu_spill_region_get(&h.fl, 100);
  assert(bz2 != NULL && !h.fl.last_reused && h.fl.churn == 0);
  mizu_stage_rollback(&h);
  assert(h.fl.n == 1);
  mizu_shm *bz2r = mizu_spill_region_get(&h.fl, 100);
  assert(bz2r == bz2);
  mizu_stage_retain(&h, bz2);
  mizu_keeper_commit(&h, tab, 1);      /* checked out: the list is empty */
  h.fl.lent_bytes = MIZU_ZC_LENT_BUDGET + bz->size;
  mizu_shm *bz3 = mizu_spill_region_get(&h.fl, 100);
  assert(bz3 != NULL && !h.fl.last_reused && h.fl.churn == 1);
  h.fl.lent_bytes = bz->size;
  mizu_stage_retain(&h, bz3);
  mizu_keeper_commit(&h, tab, 2);
  /* a sweep that reclaims nothing keeps it (the volume is unmoved) */
  mizu_ledger_sweep(&h.fl, MIZU_LEDGER_MAX);
  assert(h.fl.churn == 1 && h.fl.led_n == 1);
  mizu_zc_unref(bz);
  mizu_ledger_sweep(&h.fl, MIZU_LEDGER_MAX);
  assert(h.fl.led_n == 0 && h.fl.lent_bytes == 0);
  assert(h.fl.churn == 0 && h.fl.n == 1);
  mizu_keepers_teardown(&h, tab, 8);
  mizu_spill_fl_teardown(&h, &h.fl);
  assert(h.fl.lent_bytes == 0);
#endif

  /* a full ledger overflows: the region's mapping closes but its name
     is deferred to the teardown (a REF in flight can still resolve) */
  handle_reset();
  for (uint32_t i = 0; i < MIZU_LEDGER_MAX; i++) {
    mizu_shm *g = mizu_spill_region_get(&h.fl, 100);
    retain_zc(g);
    mizu_keeper_commit(&h, tab, 0);
    mizu_zc_ref(g);
    mizu_keeper_release(&h, tab, 0);
  }
  assert(h.fl.led_n == MIZU_LEDGER_MAX);
  mizu_shm *g64 = mizu_spill_region_get(&h.fl, 100);
  retain_zc(g64);
  mizu_keeper_commit(&h, tab, 0);
  mizu_zc_ref(g64);
  mizu_keeper_release(&h, tab, 0);
  assert(h.fl.led_n == MIZU_LEDGER_MAX);
  assert(h.fl.dropped_n == 1 && h.fl.dropped[0] == g64);
  /* the drop keeps its bytes counted (the file persists until
     teardown) */
  assert(h.fl.lent_bytes == (MIZU_LEDGER_MAX + 1) * MIZU_SPILL_FL_FLOOR);
  mizu_spill_fl_teardown(&h, &h.fl);
  assert(h.fl.dropped_n == 0 && h.fl.dropped == NULL);

  /* the large slot: retained for a same-class relay re-stage; smaller
     pops never steal it, a larger insert replaces it */
  handle_reset();
  size_t bign = MIZU_SPILL_FL_BYTES + (1u << 20);
  mizu_shm *L = mizu_spill_region_get(&h.fl, bign);
  assert(L != NULL && L->size == bign && !h.fl.last_reused);
  mizu_stage_rollback(&h);
  assert(h.fl.n == 0 && h.fl.large == L && h.fl.large->size == bign);

  mizu_shm *sm = mizu_spill_region_get(&h.fl, 100);
  assert(sm != NULL && sm != L && sm->size == MIZU_SPILL_FL_FLOOR);
  assert(h.fl.large == L);
  mizu_stage_rollback(&h);
  assert(h.fl.n == 1 && h.fl.large == L);

  mizu_shm *L2 = mizu_spill_region_get(&h.fl, bign);
  assert(L2 == L && h.fl.last_reused && h.fl.large == NULL);
  mizu_stage_rollback(&h);
  assert(h.fl.large == L);

  mizu_shm *L3 = mizu_spill_region_get(&h.fl, bign + (1u << 20));
  assert(L3 != NULL && L3 != L && !h.fl.last_reused);
  mizu_stage_rollback(&h);
  assert(h.fl.large == L3 && h.fl.large->size == bign + (1u << 20));

  mizu_spill_fl_teardown(&h, &h.fl);
  assert(h.fl.large == NULL && h.fl.n == 0);

  /* a zero-length region name is gone, never opened */
  handle_reset();
  mizu_read_ctx ctx2;
  memset(&ctx2, 0, sizeof(ctx2));
  ctx2.size = sizeof(ctx2);
  ctx2.handle = &h;
  assert(mizu_read_region(&ctx2, (const uint8_t *) "/mizu_1_1", 0) == NULL);
  assert(ctx2.gone == 1);

  staging_misuse_tests();
  pin_before_retain_tests();
  zc_checkout_tests();
#if defined(MIZU_DEBUG) && !defined(_WIN32)
  lent_accounting_assert_test();
#endif

  puts("test_spill: ok");
  return 0;
}
