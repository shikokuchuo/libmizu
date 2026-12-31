/* Unit tier: the pool transport, exercised in-process as a controller
   plus worker/submitter handles in one process (the pool_pair/pool_step
   discipline), staging through the built-in bytes binding with a test
   exec_fn standing in for a language evaluator. Worker death is
   simulated by destroying a worker handle without leave (its liveness
   lock releases; the slot still reads LIVE — exactly a crash), so the
   reaper runs synchronously off the collect/stop probe paths.
   Assert-based; run via `make test`. */

#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#include <time.h>
#endif

#include "internal.h"

// The test binding: bytes stage/read plus a modal exec -------------------------------

static mizu_binding bytesb;
enum exec_mode {
  EXEC_ECHO,
  EXEC_STRAND,
  EXEC_LOST,
  EXEC_INFRA_FAIL,
  EXEC_ABANDON,
  EXEC_ERR_INLINE,
  EXEC_ERR_TIERED,
  EXEC_CANCEL_SELF,
  EXEC_PUBLISH_STAGE_FAIL,
  EXEC_ERR_PAST_INLINE,
  EXEC_ERR_TIERED_STAGE_FAIL,
  EXEC_ERR_EMPTY,
  EXEC_NESTED_HELP_ABANDON,
  EXEC_PUBLISH_RETURN,
  EXEC_ERR_PUBLISH_RETURN,
  EXEC_CANCEL_SELF_SUBMIT,
  EXEC_REHOME_ABORT,
  EXEC_MIXED_REUSE
};
static enum exec_mode exec_mode = EXEC_ECHO;
static int err_read = 0;   /* read_fn returns the ERR envelope's bytes */
static int fail_read = 0;  /* read_fn fails the "rf" payload (no CONSUME) */
static int stage_fail = 0; /* the modal stage wrapper fails every stage */

static void array_sink(void *ctx, size_t i, void *obj) {
  ((void **) ctx)[i] = obj;
}
static _Atomic int exec_calls = 0;   /* threaded storms count from two threads */
static jmp_buf abandon_jmp;
static mizu_pool *ctrl, *wk, *wk2, *sub;
static mizu_task cur_task;                 /* EXEC_CANCEL_SELF's target */
static mizu_task mid_task;                 /* EXEC_CANCEL_SELF_SUBMIT's submit */
static int keep_drops, mid_drops;          /* the pin binding's drop count */

/* Resolve a task frame's bytes: INLINE/NIL directly, SHM_RAW through the
   read-side region service (the worker handle's open cache) on the exec
   ctx. */
static void task_bytes(mizu_read_ctx *ctx, const mizu_slot_hdr *hdr,
                       const uint8_t *payload, size_t limit,
                       const uint8_t **bytes, size_t *n) {
  switch (hdr->kind) {
  case MIZU_KIND_NIL:
    *bytes = NULL;
    *n = 0;
    return;
  case MIZU_KIND_INLINE:
    assert(hdr->len <= limit);
    *bytes = payload;
    *n = hdr->len;
    return;
  case MIZU_KIND_SHM_RAW: {
    mizu_shm *shm = mizu_read_region(ctx, payload, hdr->len);
    assert(shm != NULL);
    assert(hdr->aux <= (uint64_t) shm->size);
    *bytes = shm->addr;
    *n = (size_t) hdr->aux;
    return;
  }
  case MIZU_KIND_RAWSPILL: {
    /* the pool form: the region name in the payload, its length in
       aux >> 8, the bare bytes at the region head */
    mizu_shm *shm =
      mizu_read_region(ctx, payload, (uint32_t) mizu_aux_hi(hdr->aux));
    assert(shm != NULL);
    *bytes = shm->addr;
    *n = hdr->len;
    return;
  }
  case MIZU_KIND_RAWVEC:
    assert(hdr->len <= limit);
    *bytes = payload;
    *n = hdr->len;
    return;
  default:
    assert(0);   /* no other tier appears in these tests */
  }
}

static int test_exec(const mizu_slot_hdr *hdr, const uint8_t *payload,
                     size_t limit, mizu_result_sink *sink, int catching,
                     mizu_read_ctx *ctx) {
  /* payload-keyed outcome, ahead of the mode dispatch: "err" publishes
     the INLINE-framed ERR envelope */
  if (hdr->kind == MIZU_KIND_INLINE && hdr->len == 3 &&
      memcmp(payload, "err", 3) == 0) {
    static const char msg[] = "boom";
    assert(sizeof(msg) <= sink->inline_max);
    memcpy(sink->payload, msg, sizeof(msg));
    assert(mizu_result_publish_err(sink, NULL, (uint32_t) sizeof(msg)) == 1);
    return 0;
  }
  switch (exec_mode) {
  case EXEC_STRAND:
    return 0;   /* claim, never publish: strands the in-flight task */
  case EXEC_LOST:
    mizu_result_publish_lost(sink);
    return 0;
  case EXEC_INFRA_FAIL:
    return 1;   /* infrastructure failure: takes the worker down */
  case EXEC_ABANDON:
    if (!catching) {
      mizu_pool_exec_recovery_mark(sink->p, 1);
      longjmp(abandon_jmp, 1);   /* the binding's unwind path (R's longjmp) */
    }
    break;
  case EXEC_ERR_INLINE: {
    /* the ERR envelope framed INLINE in the sink's frame buffer */
    static const char msg[] = "boom";
    assert(sizeof(msg) <= sink->inline_max);
    memcpy(sink->payload, msg, sizeof(msg));
    assert(mizu_result_publish_err(sink, NULL, (uint32_t) sizeof(msg)) == 1);
    return 0;
  }
  case EXEC_ERR_TIERED: {
    /* the ERR envelope riding the tiered stage */
    mizu_bytes b = { (void *) "boom-tiered", 11 };
    assert(mizu_result_publish_err(sink, &b, 0) == 1);
    return 0;
  }
  case EXEC_CANCEL_SELF: {
    /* cancelled between the claim and the publish: the publish CAS
       loses to CANCEL and the slot frees at pop */
    assert(mizu_pool_cancel(ctrl, &cur_task) == 1);
    const uint8_t *bytes = NULL;
    size_t n = 0;
    task_bytes(ctx, hdr, payload, limit, &bytes, &n);
    mizu_bytes b = { (void *) bytes, n };
    assert(mizu_result_publish(sink, &b) == 0);
    return 0;
  }
  case EXEC_CANCEL_SELF_SUBMIT: {
    /* a producer drain while this worker still holds the cancelled claim */
    assert(mizu_pool_cancel(ctrl, &cur_task) == 1);
    mizu_bytes f = { (void *) "f", 1 };
    assert(mizu_pool_submit(ctrl, &f, &mid_task, 1000) == MIZU_OK);
    mid_drops = keep_drops;
    mizu_bytes b = { (void *) "e", 1 };
    assert(mizu_result_publish(sink, &b) == 0);
    return 0;
  }
  case EXEC_REHOME_ABORT:
    assert(mizu_pool_help_once(sink->p) == 1);
    return 0;
  case EXEC_MIXED_REUSE: {
    void *obj = NULL;
    assert(mizu_pool_collect(ctrl, &cur_task, &obj, 1000) == MIZU_OK);
    mizu_bytes_free(obj);
    mizu_bytes b = { (void *) "ok", 2 };
    assert(mizu_pool_submit(ctrl, &b, &mid_task, 1000) == MIZU_OK);
    exec_mode = EXEC_ECHO;
    assert(mizu_pool_help_once(sink->p) == 1);
    assert(mizu_handle_of(sink->p)->fl.n == 1);
    mizu_bytes outer = { (void *) "outer", 5 };
    assert(mizu_result_publish(sink, &outer) == 1);
    return 0;
  }
  case EXEC_PUBLISH_STAGE_FAIL: {
    /* the publish's stage failure is an infrastructure failure */
    const uint8_t *bytes = NULL;
    size_t n = 0;
    task_bytes(ctx, hdr, payload, limit, &bytes, &n);
    mizu_bytes b = { (void *) bytes, n };
    assert(mizu_result_publish(sink, &b) == -1);
    return 1;
  }
  case EXEC_ERR_PAST_INLINE:
    /* the flattened envelope cannot exceed the inline budget */
    assert(mizu_result_publish_err(sink, NULL, sink->inline_max + 1) == -1);
    return 1;
  case EXEC_ERR_TIERED_STAGE_FAIL: {
    /* the tiered envelope's stage failure is also infrastructure */
    mizu_bytes b = { (void *) "boom", 4 };
    assert(mizu_result_publish_err(sink, &b, 0) == -1);
    return 1;
  }
  case EXEC_ERR_EMPTY: {
    /* an empty envelope: no message bytes cross */
    mizu_bytes b = { (void *) "x", 0 };
    assert(mizu_result_publish_err(sink, &b, 0) == 1);
    return 0;
  }
  case EXEC_NESTED_HELP_ABANDON: {
    if (catching) break;
    mizu_pool_exec_recovery_mark(sink->p, 1);
    mizu_bytes b = { (void *) "nested", 6 };
    mizu_task nested;
    assert(mizu_pool_submit(sink->p, &b, &nested, 0) == MIZU_OK);
    void *obj = NULL;
    assert(mizu_pool_collect(sink->p, &nested, &obj, 1000) == MIZU_OK);
    assert(((mizu_bytes *) obj)->len == 6);
    mizu_bytes_free(obj);
    longjmp(abandon_jmp, 1);
  }
  case EXEC_PUBLISH_RETURN: {
    const uint8_t *bytes = NULL;
    size_t n = 0;
    task_bytes(ctx, hdr, payload, limit, &bytes, &n);
    mizu_bytes b = { (void *) bytes, n };
    int rc = mizu_result_publish(sink, &b);
    if (rc < 0) return 1;
    assert(rc == 1);
    exec_calls++;
    return 0;
  }
  case EXEC_ERR_PUBLISH_RETURN: {
    static const char msg[] = "boom";
    assert(sizeof(msg) <= sink->inline_max);
    memcpy(sink->payload, msg, sizeof(msg));
    int rc = mizu_result_publish_err(sink, NULL, (uint32_t) sizeof(msg));
    if (rc < 0) return 1;
    assert(rc == 1);
    return 0;
  }
  case EXEC_ECHO:
    break;
  }
  /* echo: the task bytes come back as the result */
  const uint8_t *bytes = NULL;   /* MinGW's assert is not noreturn, so */
  size_t n = 0;                  /* task_bytes' default case warns */
  task_bytes(ctx, hdr, payload, limit, &bytes, &n);
  mizu_bytes b = { (void *) bytes, n };
  assert(mizu_result_publish(sink, &b) == 1);
  exec_calls++;
  return 0;
}

static int64_t died_pid_seen;   /* the DIED record's pid, last read */

static void *test_read(const mizu_slot_hdr *hdr, const uint8_t *payload,
                       size_t limit, mizu_read_ctx *ctx) {
  if (ctx->outcome == MIZU_RS_DIED) died_pid_seen = ctx->died_pid;
  if (fail_read && hdr->kind == MIZU_KIND_INLINE && hdr->len == 2 &&
      memcmp(payload, "rf", 2) == 0)
    return NULL;   /* a retryable read failure (no MIZU_READ_CONSUME) */
  if (err_read && ctx->outcome == MIZU_RS_ERR) {
    /* read the envelope's bytes as if OK: verifies the framing crossed */
    mizu_read_ctx tmp = *ctx;
    tmp.outcome = MIZU_RS_OK;
    return bytesb.read(hdr, payload, limit, &tmp);
  }
  return bytesb.read(hdr, payload, limit, ctx);
}

static int trace_events[16];
static int trace_n;
static void trace_cb(mizu_trace_event ev, uint64_t task_id, void *ctx) {
  (void) task_id;
  (void) ctx;
  if (trace_n < 16) trace_events[trace_n++] = (int) ev;
}

static int stage_fail_after = 0; /* one-shot: fails the Nth next stage */

/* A stage that fails on demand: the submit-side and publish-side
   staging errors both record MIZU_ERRCAT_STAGE. */
static int maybe_fail_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                            uint32_t inline_max, mizu_handle *h, void *ctx) {
  if (stage_fail) return 1;
  if (stage_fail_after > 0 && --stage_fail_after == 0) return 1;
  return bytesb.stage(obj, hdr, payload, inline_max, h, ctx);
}

/* A re-armable interrupt hook: fires on the Nth poll. */
static int intr_armed;
static int intr_check(void *ctx) {
  (void) ctx;
  return intr_armed > 0 && --intr_armed <= 0;
}

/* An around-park hook that longjmps out of its second call — abandoning
   the step after the park with the announce still dangling. */
static jmp_buf park_jmp;
static int park_hook_calls;
static void park_hook_longjmp(void *ctx, int entering) {
  (void) ctx;
  (void) entering;
  if (++park_hook_calls == 2) longjmp(park_jmp, 1);
}

// Harness ------------------------------------------------------------------------------

static char token[64];

static void make_binding(mizu_binding *b, int worker) {
  mizu_binding_bytes(b);
  b->read = test_read;
  if (worker) b->exec = test_exec;
}

static mizu_pool_opts pool_opts(mizu_pool_opts overrides) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  if (overrides.max_workers) opts.max_workers = overrides.max_workers;
  if (overrides.max_submitters) opts.max_submitters = overrides.max_submitters;
  if (overrides.injection_cap) opts.injection_cap = overrides.injection_cap;
  if (overrides.per_worker_cap) opts.per_worker_cap = overrides.per_worker_cap;
  if (overrides.result_slots) opts.result_slots = overrides.result_slots;
  if (overrides.slot_size) opts.slot_size = overrides.slot_size;
  return opts;
}

/* Controller plus `joined` worker handles, all in-process. */
static void pool_pair(uint32_t joined, mizu_pool_opts overrides) {
  mizu_pool_opts opts = pool_opts(overrides);
  uint32_t workers = opts.max_workers;
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_handle_keep_out(mizu_handle_of(ctrl)) == -1);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(joined >= 1 && joined <= workers && joined <= 2);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  wk2 = NULL;
  if (joined > 1)
    assert(mizu_pool_worker_join(&wk2, token, 1, &wb) == MIZU_OK);
  sub = NULL;
}

static void pool_end(void) {
  if (sub != NULL) {
    mizu_pool_destroy(sub);
    sub = NULL;
  }
  if (wk2 != NULL) {
    assert(mizu_pool_leave(wk2) == MIZU_OK);
    mizu_pool_destroy(wk2);
    wk2 = NULL;
  }
  if (wk != NULL) {
    assert(mizu_pool_leave(wk) == MIZU_OK);
    mizu_pool_destroy(wk);
    wk = NULL;
  }
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
}

static mizu_task submit_bytes(mizu_pool *p, const void *data, size_t len) {
  mizu_bytes b = { (void *) data, len };
  mizu_task t;
  assert(mizu_pool_submit(p, &b, &t, 1000) == MIZU_OK);
  return t;
}

static void collect_bytes(mizu_pool *p, mizu_task *t, const void *expect,
                          size_t len) {
  void *obj = NULL;
  assert(mizu_pool_collect(p, t, &obj, 1000) == MIZU_OK);
  mizu_bytes *b = obj;
  assert(b->len == len);
  assert(len == 0 || memcmp(b->data, expect, len) == 0);
  mizu_bytes_free(b);
}

// Scenarios ------------------------------------------------------------------------------

/* Round trip: INLINE and NIL tasks, submit -> step -> collect. */
static void test_round_trip(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t = submit_bytes(ctrl, "hello", 5);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_PENDING);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_OK);
  collect_bytes(ctrl, &t, "hello", 5);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_FREE);

  mizu_task t2 = submit_bytes(ctrl, NULL, 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, NULL, 0);
  pool_end();
  puts("ok round_trip");
}

/* Spill tiers both ways: a 100 KB task and its 100 KB result ride
   SHM_RAW regions; the second large submit recycles the first's
   surrendered region (the submitter's free-list hit). */
static void test_spill(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 31u);

  mizu_task t = submit_bytes(ctrl, big, n);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, big, n);

  uint64_t hits_before = (mizu_handle_of(ctrl))->fl.hits;
  mizu_task t2 = submit_bytes(ctrl, big, n);
  assert((mizu_handle_of(ctrl))->fl.hits > hits_before);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, big, n);
  free(big);
  pool_end();
  puts("ok spill");
}

/* A churned submitter sweeps at submit time: the busy-path quota sweep
   is worker-loop-only, and a churned submitter's pops stop missing once
   the copy tiers take over — the submit-side sweep is what lets the
   fallback lift here. */
static void test_submit_sweep_churn(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_handle *h = mizu_handle_of(ctrl);
  mizu_keeper tab[1];
  memset(tab, 0, sizeof(tab));
  mizu_shm *z = mizu_spill_region_get(&h->fl, 100);
  mizu_mizh_write(z->addr, MIZU_TYPE_RAW, 0);
  mizu_stage_retain_zc(h, z);
  mizu_keeper_commit(h, tab, 0);
  mizu_zc_ref(z);
  mizu_keeper_release(h, tab, 0);      /* lent: rc 1 on the ledger */
  mizu_zc_unref(z);                    /* views gone: reclaimable */
  h->fl.churn = 1;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(h->fl.churn == 0);
  assert(h->fl.led_n == 0 && h->fl.n == 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  pool_end();
  puts("ok submit_sweep_churn");
}

/* Batches: a burst larger than the ring ends early at the deadline
   (MIZU_OK, *n_out < n); the single form answers MIZU_FULL. */
static void test_batch(void) {
  pool_pair(1, (mizu_pool_opts) { .injection_cap = 2 });
  mizu_bytes objs[4] = { { (void *) "a", 1 }, { (void *) "b", 1 },
                        { (void *) "c", 1 }, { (void *) "d", 1 } };
  void *objs_p[4] = { &objs[0], &objs[1], &objs[2], &objs[3] };
  mizu_task ts[4];
  size_t n_out = 99;
  assert(mizu_pool_submit_batch(ctrl, objs_p, 4, ts, &n_out, 0) == MIZU_OK);
  assert(n_out == 2);

  mizu_bytes e = { (void *) "e", 1 };
  mizu_task te;
  assert(mizu_pool_submit(ctrl, &e, &te, 0) == MIZU_FULL);

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &ts[0], "a", 1);
  collect_bytes(ctrl, &ts[1], "b", 1);

  assert(mizu_pool_submit(ctrl, &e, &te, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &te, "e", 1);
  pool_end();
  puts("ok batch");
}

/* Result-slot exhaustion raises (MIZU_ERRCAT_EXHAUSTED), distinct from a
   full ring (MIZU_FULL). */
static void test_exhaustion(void) {
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .result_slots = 4 });
  mizu_task a = submit_bytes(ctrl, "a", 1);
  mizu_task b = submit_bytes(ctrl, "b", 1);
  mizu_bytes c = { (void *) "c", 1 };
  mizu_task tc;
  assert(mizu_pool_submit(ctrl, &c, &tc, 0) == MIZU_ERR);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_EXHAUSTED);

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &a, "a", 1);
  assert(mizu_pool_submit(ctrl, &c, &tc, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &b, "b", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &tc, "c", 1);
  pool_end();
  puts("ok exhaustion");
}

/* Cancel: advisory, discard-only. A cancelled task collects as MIZU_ERR
   (the bytes binding builds no error object); the worker's claim skips it
   without executing. */
static void test_cancel(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_cancel(ctrl, &t) == 1);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_CANCEL);
  assert(mizu_pool_cancel(ctrl, &t) == 0);   /* already cancelled */

  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(obj == NULL);
  assert(strcmp(mizu_pool_error(ctrl), "task cancelled or pool stopped") == 0);

  exec_calls = 0;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(exec_calls == 0);

  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_cancel(ctrl, &t2) == 0);   /* too late: completed */
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_OK);
  collect_bytes(ctrl, &t2, "y", 1);

  /* the finalizer release: a terminal, uncollected slot is freed (0 —
     released, not cancelled) so the result never lingers until reuse */
  mizu_task t3 = submit_bytes(ctrl, "z", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_task_state(ctrl, &t3) == MIZU_RS_OK);
  assert(mizu_pool_task_release(ctrl, &t3) == 0);
  assert(mizu_pool_task_state(ctrl, &t3) == MIZU_RS_FREE);
  /* a pending task is cancelled through the same verb */
  mizu_task t4 = submit_bytes(ctrl, "w", 1);
  assert(mizu_pool_task_release(ctrl, &t4) == 1);
  assert(mizu_pool_task_state(ctrl, &t4) == MIZU_RS_CANCEL);
  pool_end();
  puts("ok cancel");
}

/* A second submitter joins by token; malformed and unknown tokens are
   refused. */
static void test_attach(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_binding b;
  make_binding(&b, 0);
  assert(mizu_pool_attach(&sub, token, &b) == MIZU_OK);
  mizu_task t = submit_bytes(sub, "from-sub", 8);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(sub, &t, "from-sub", 8);

  mizu_pool *bad;
  assert(mizu_pool_attach(&bad, "nonsense!", &b) == MIZU_ERR);
  assert(mizu_pool_attach(&bad, "deadbeef_deadbeef", &b) == MIZU_ERR);
  /* valid charset past the name budget; a region without a pool header */
  char longtok[40];
  memset(longtok, 'a', sizeof(longtok) - 1);
  longtok[sizeof(longtok) - 1] = '\0';
  assert(mizu_pool_attach(&bad, longtok, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "malformed region-name") !=
         NULL);
  mizu_shm *garbage = NULL;
  assert(mizu_shm_create(&garbage, 4096) == MIZU_OK);   /* zero-filled */
  char gtoken[64];
  snprintf(gtoken, sizeof(gtoken), "%s",
           mizu_shm_name(garbage) + strlen(MIZU_PREFIX_LITERAL));
  assert(mizu_pool_attach(&bad, gtoken, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "invalid pool region") != NULL);
  mizu_shm_close(garbage, 1);
  pool_end();
  puts("ok attach");
}

/* Stop: cancels pending tasks (a parked collect would wake to CANCEL),
   refuses new submits and late attaches, is idempotent. */
static void test_stop(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_binding b;
  make_binding(&b, 0);
  assert(mizu_pool_attach(&sub, token, &b) == MIZU_OK);
  mizu_task t = submit_bytes(sub, "doomed", 6);   /* never run */

  assert(mizu_pool_leave(wk) == MIZU_OK);   /* the worker exits cleanly first */
  assert(mizu_pool_stop(ctrl, 1000) == MIZU_OK);

  void *obj = NULL;
  assert(mizu_pool_collect(sub, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(sub), "task cancelled or pool stopped") == 0);

  mizu_bytes z = { (void *) "z", 1 };
  mizu_task tz;
  assert(mizu_pool_submit(sub, &z, &tz, 0) == MIZU_ERR);
  assert(mizu_pool_errcat(sub) == MIZU_ERRCAT_STOPPED);

  mizu_pool *late;
  assert(mizu_pool_attach(&late, token, &b) == MIZU_ERR);

  assert(mizu_pool_stop(ctrl, 0) == MIZU_OK);
  mizu_pool_destroy(sub);
  sub = NULL;
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok stop");
}

static int stop_scan_calls, stop_park_calls;
static uint32_t stop_snapshot, stop_current;

static void stop_clean_leave_hook(mizu_pool *p, uint32_t snapshot,
                                  uint32_t current, int stage) {
  assert(p == ctrl);
  if (stage == 0) {
    stop_scan_calls++;
    assert(mizu_pool_leave(wk) == MIZU_OK);   /* the last live worker */
  } else {
    assert(stage == 1);
    stop_park_calls++;
    stop_snapshot = snapshot;
    stop_current = current;
  }
}

/* The final clean leave lands after stop's LIVE scan but before its park.
   The pre-scan snapshot must observe the leave's epoch increment; the old
   post-leave snapshot compares equal and sleeps out its 50 ms slice. */
static void test_stop_clean_leave_wake(void) {
  for (int rep = 0; rep < 12; rep++) {
    pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
    assert(mizu_pool_leave(wk2) == MIZU_OK);
    stop_scan_calls = stop_park_calls = 0;
    stop_snapshot = stop_current = 0;
    mizu_pool_stop_test_hook = stop_clean_leave_hook;
    assert(mizu_pool_stop(ctrl, 1000) == MIZU_OK);
    mizu_pool_stop_test_hook = NULL;
    assert(stop_scan_calls == 1);
    assert(stop_park_calls == 1);
    assert(stop_snapshot != stop_current);
    mizu_pool_destroy(wk2);
    wk2 = NULL;
    mizu_pool_destroy(wk);
    wk = NULL;
    mizu_pool_destroy(ctrl);
    ctrl = NULL;
  }
  puts("ok stop_clean_leave_wake");
}

/* Steal: a nested submit queues on the worker's own deque; a peer's step
   steals and executes it. */
static void test_steal(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  mizu_bytes b = { (void *) "nested", 6 };
  mizu_task t;
  assert(mizu_pool_submit(wk, &b, &t, 0) == MIZU_OK);
  exec_calls = 0;
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);
  assert(exec_calls == 1);
  collect_bytes(wk, &t, "nested", 6);   /* nested tasks collect on wk */
  pool_end();
  puts("ok steal");
}

/* Nested submit with a full deque runs the task inline; a nested collect
   helps (executes its own queued work) instead of parking. */
static void test_nested(void) {
  pool_pair(1, (mizu_pool_opts) { .per_worker_cap = 2 });
  mizu_bytes b = { (void *) "n", 1 };
  mizu_task t1, t2, t3;
  assert(mizu_pool_submit(wk, &b, &t1, 0) == MIZU_OK);
  assert(mizu_pool_submit(wk, &b, &t2, 0) == MIZU_OK);   /* deque: 2 (full) */
  exec_calls = 0;
  assert(mizu_pool_submit(wk, &b, &t3, 0) == MIZU_OK);
  assert(exec_calls == 1);
  collect_bytes(wk, &t3, "n", 1);   /* already published */
  collect_bytes(wk, &t1, "n", 1);   /* help pops + runs both queued */
  collect_bytes(wk, &t2, "n", 1);
  assert(exec_calls == 3);
  pool_end();
  puts("ok nested");
}

/* The ERR publish: the envelope crosses INLINE (and tiered), the binding
   reads it as an error object; the bytes binding surfaces MIZU_ERR. */
static void test_err_publish(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  void *obj = NULL;

  exec_mode = EXEC_ERR_INLINE;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_ERR);
  err_read = 1;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_OK);
  mizu_bytes *eb = obj;
  assert(eb->len == 5 && memcmp(eb->data, "boom", 4) == 0);
  mizu_bytes_free(eb);
  err_read = 0;

  exec_mode = EXEC_ERR_TIERED;
  mizu_task t2 = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  err_read = 1;
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_OK);
  eb = obj;
  assert(eb->len == 11 && memcmp(eb->data, "boom-tiered", 11) == 0);
  mizu_bytes_free(eb);
  err_read = 0;

  exec_mode = EXEC_ERR_INLINE;
  mizu_task t3 = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_collect(ctrl, &t3, &obj, 1000) == MIZU_ERR);
  /* the bytes binding carries the envelope in the record and consumes
     the slot: a second collect reports it collected, and the slot is
     reusable (no leak per failed task) */
  assert(strcmp(mizu_pool_error(ctrl), "task failed: boom") == 0);
  assert(mizu_pool_task_state(ctrl, &t3) == MIZU_RS_FREE);
  assert(mizu_pool_collect(ctrl, &t3, &obj, 0) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "task handle already collected") == 0);
  mizu_pool_info pi = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &pi) == MIZU_OK);
  assert(pi.tasks_by_state[MIZU_RS_ERR] == 0);
  exec_mode = EXEC_ECHO;

  /* an empty envelope records the bare failure and still consumes */
  exec_mode = EXEC_ERR_EMPTY;
  mizu_task t4 = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_collect(ctrl, &t4, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "task failed") == 0);
  assert(mizu_pool_task_state(ctrl, &t4) == MIZU_RS_FREE);
  exec_mode = EXEC_ECHO;
  pool_end();
  puts("ok err_publish");
}

/* An exec_fn infrastructure failure takes the worker down
   (MIZU_STEP_SHUTDOWN, the error recorded); the stranded in-flight task
   fails DIED once the reaper confirms the worker's death — here via the
   collect wake-backstop probe after a simulated crash. */
static void test_infra_failure_and_reap(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  exec_mode = EXEC_INFRA_FAIL;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_OTHER);

  mizu_pool_destroy(wk);   /* simulated crash: lock releases, slot LIVE */
  wk = NULL;
  void *obj = NULL;
  /* 250 ms: the backstop probe fires on the first park wake, so the
     timeout only sets when the verdict lands */
  assert(mizu_pool_collect(ctrl, &t, &obj, 250) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  exec_mode = EXEC_ECHO;
  pool_end();
  puts("ok infra_failure_and_reap");
}

/* An orderly leave after an exec_fn infrastructure failure fails the
   announced in-flight claim as DIED itself — no death, no reaper: the
   collector gets the worker-death verdict and the slot frees. */
static void test_leave_fails_in_flight(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  exec_mode = EXEC_INFRA_FAIL;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_worker_run(wk) == MIZU_EXIT_ERROR);
  assert(mizu_pool_leave(wk) == MIZU_OK);

  void *obj = NULL;
  died_pid_seen = -1;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  /* the record names the claimant off the slot's own pid word */
  assert(died_pid_seen == (int64_t) mizu_self_pid());
  mizu_pool_info st = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &st) == MIZU_OK);
  uint32_t live = 0;
  for (int i = 1; i < 6; i++) live += st.tasks_by_state[i];
  assert(live == 0);
  exec_mode = EXEC_ECHO;
  pool_end();
  puts("ok leave_fails_in_flight");
}

/* leave fails every slot the worker was executing, not only the
   announced claim: the second claim overwrote the announce, so the
   first task's slot is found only by its worker_slot stamp — an orderly
   leave runs no reaper to deliver that verdict. */
static void test_leave_fails_executing(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "x", 1);
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  exec_mode = EXEC_STRAND;   /* claim, never publish: strands both */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* announces t1 */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* announce overwritten */
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_leave(wk) == MIZU_OK);

  void *obj = NULL;
  died_pid_seen = -1;
  assert(mizu_pool_collect(ctrl, &t1, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  assert(died_pid_seen == (int64_t) mizu_self_pid());
  obj = NULL;
  died_pid_seen = -1;
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  assert(died_pid_seen == (int64_t) mizu_self_pid());
  pool_end();
  puts("ok leave_fails_executing");
}

static void recovery_pool_pair(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  mizu_binding wb;
  make_binding(&wb, 1);
  wb.flags = MIZU_BINDING_EXEC_UNWIND;
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
}

/* Without the capability, neither an ordinary execution's stale identity nor
   an abandoned execution's mark can mint a recovery sink. */
static void test_exec_recovery_capability(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task ordinary = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &ordinary, "ok", 2);

  mizu_result_sink sink;
  mizu_pool_exec_recovery_mark(wk, 1);
  assert(mizu_pool_exec_recovery_active(wk) == 0);
  assert(mizu_pool_exec_recovery_sink(wk, &sink) == 0);

  exec_mode = EXEC_ABANDON;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  if (setjmp(abandon_jmp) == 0) {
    mizu_pool_step(wk, 0);
    assert(0);
  }
  assert(mizu_pool_exec_recovery_active(wk) == 0);
  assert(mizu_pool_exec_recovery_sink(wk, &sink) == 0);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_RUNNING);
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_leave(wk) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  pool_end();
  puts("ok exec_recovery_capability");
}

/* An opted-in outermost abandonment recovers its saved sink. Consuming the
   sink and publishing its outcome are both exactly once. */
static void test_exec_recovery(void) {
  recovery_pool_pair();
  assert(mizu_pool_exec_recovery_active(NULL) == 0);
  assert(mizu_pool_exec_recovery_active(wk) == 0);
  exec_mode = EXEC_ABANDON;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  if (setjmp(abandon_jmp) == 0) {
    mizu_pool_step(wk, 0);
    assert(0);   /* the exec abandons: step never returns */
  }
  assert(mizu_pool_exec_recovery_active(wk) == 1);
  mizu_result_sink sink;
  assert(mizu_pool_exec_recovery_sink(wk, &sink) == 1);
  assert(mizu_pool_exec_recovery_active(wk) == 0);
  assert(mizu_pool_exec_recovery_sink(wk, &sink) == 0);
  static const char emsg[] = "eval blew up";
  assert(sizeof(emsg) <= sink.inline_max);
  memcpy(sink.payload, emsg, sizeof(emsg));
  assert(mizu_result_publish_err(&sink, NULL, (uint32_t) sizeof(emsg)) == 1);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_ERR);

  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "task failed: eval blew up") == 0);

  exec_mode = EXEC_ECHO;
  mizu_task t2 = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, "ok", 2);
  pool_end();
  puts("ok exec_recovery");
}

/* Nested help contains its own execution and never replaces the outermost
   recovery identity. */
static void test_exec_recovery_nested(void) {
  recovery_pool_pair();
  exec_mode = EXEC_NESTED_HELP_ABANDON;
  mizu_task t = submit_bytes(ctrl, "outer", 5);
  if (setjmp(abandon_jmp) == 0) {
    mizu_pool_step(wk, 0);
    assert(0);
  }
  mizu_result_sink sink;
  assert(mizu_pool_exec_recovery_sink(wk, &sink) == 1);
  static const char emsg[] = "outer boom";
  memcpy(sink.payload, emsg, sizeof(emsg));
  assert(mizu_result_publish_err(&sink, NULL, (uint32_t) sizeof(emsg)) == 1);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "task failed: outer boom") == 0);
  exec_mode = EXEC_ECHO;
  pool_end();
  puts("ok exec_recovery_nested");
}

/* A retired worker lingers as the lifetime anchor for its uncollected
   results: leave does not release while rk_n > 0, the lame-duck beat
   drives the release once the last result is collected. */
static void test_retire_lame_duck(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 17u);
  mizu_task t = submit_bytes(ctrl, big, n);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* spilled result, kept */

  assert(mizu_pool_retire(ctrl, 0) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_RETIRED);
  assert(mizu_pool_leave(wk) == MIZU_OK);   /* rk_n > 0: no release yet */
  assert(mizu_pool_lame_duck(wk) == 0);    /* still anchoring */
  /* the lingering handle owns no slot: a second leave is a no-op, and
     the claim verbs refuse it (a respawn may hold the slot by now) */
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  assert(strcmp(mizu_pool_error(wk), "worker has left the pool") == 0);
  assert(mizu_pool_help_once(wk) == -1);
  assert(mizu_pool_deque_pull(wk, 1) == -1);
  assert(mizu_pool_lame_duck(wk) == 0);
  collect_bytes(ctrl, &t, big, n);        /* frees the slot */
  assert(mizu_pool_lame_duck(wk) == 1);    /* swept + released */
  mizu_pool_destroy(wk);
  wk = NULL;
  free(big);
  pool_end();
  puts("ok retire_lame_duck");
}

/* A lame-duck probe on a non-worker handle answers done and never
   releases: the controller's round trip and orderly teardown are
   unaffected (a released controller could never unlink — only its
   stop/destroy protocol does). */
static void test_lame_duck_role_guard(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  assert(mizu_pool_lame_duck(ctrl) == 1);
  mizu_task t = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "ok", 2);
  pool_end();
  puts("ok lame_duck_role_guard");
}

/* A leaver's nonempty deque orphans (REAPING) and drains through the
   steal path; the observer of the drained deque frees the slot. */
static void test_orphan_drain(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  mizu_bytes b = { (void *) "q", 1 };
  mizu_task t1, t2;
  assert(mizu_pool_submit(wk, &b, &t1, 0) == MIZU_OK);   /* wk's deque */
  assert(mizu_pool_submit(wk, &b, &t2, 0) == MIZU_OK);
  assert(mizu_pool_leave(wk) == MIZU_OK);   /* REAPING with a queued deque */

  exec_calls = 0;
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);   /* steals from REAPING */
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);
  assert(exec_calls == 2);

  /* the drained slot is FREE: a fresh join claims it */
  mizu_pool *wk3;
  mizu_binding wb;
  make_binding(&wb, 1);
  assert(mizu_pool_worker_join(&wk3, token, 0, &wb) == MIZU_OK);
  assert(mizu_pool_leave(wk3) == MIZU_OK);
  mizu_pool_destroy(wk3);
  mizu_pool_destroy(wk);   /* released at leave (nothing kept) */
  wk = NULL;
  pool_end();
  puts("ok orphan_drain");
}

/* No live worker remains to drain an orphaned deque: the leave itself
   finalizes — the queued tasks fail DIED and the slot returns to FREE
   instead of wedging REAPING forever. */
static void test_orphan_finalize(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_bytes b = { (void *) "q", 1 };
  mizu_task t1, t2;
  assert(mizu_pool_submit(ctrl, &b, &t1, 0) == MIZU_OK);
  assert(mizu_pool_submit(ctrl, &b, &t2, 0) == MIZU_OK);
  assert(mizu_pool_deque_pull(wk, 2) == 2);   /* wk's deque, unclaimed */
  assert(mizu_pool_leave(wk) == MIZU_OK);

  assert(mizu_pool_task_state(ctrl, &t1) == MIZU_RS_DIED);
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_DIED);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t1, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_ERR);
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[0] == MIZU_WK_FREE);

  /* the freed slot respawns */
  mizu_pool *wk3;
  mizu_binding wb;
  make_binding(&wb, 1);
  assert(mizu_pool_worker_join(&wk3, token, 0, &wb) == MIZU_OK);
  assert(mizu_pool_leave(wk3) == MIZU_OK);
  mizu_pool_destroy(wk3);
  mizu_pool_destroy(wk);
  wk = NULL;
  pool_end();
  puts("ok orphan_finalize");
}

/* The thief-probe backstop: repeated failed steals against an
   apparently-live, apparently-nonempty victim warrant one death probe —
   the cross-check for a reap the listener never ran. A corrupt deque
   entry (rs_index out of range) fails every steal; after
   MIZU_PROBE_STREAK the probe runs the verdict on the crashed slot. */
static void test_probe_streak(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  mizu_bytes b = { (void *) "q", 1 };
  mizu_task t;
  assert(mizu_pool_submit(wk2, &b, &t, 0) == MIZU_OK);   /* wk2's own deque */

  /* corrupt the queued entry through a fresh mapping (the fields are
     plain shared memory), then "crash" wk2: the slot reads LIVE, its
     liveness lock is released */
  char name[64];
  int nl = snprintf(name, sizeof(name), "%s%s", MIZU_PREFIX_LITERAL, token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = mizu_shm_open_rw_heap(name, 0);
  assert(shm != NULL);
  unsigned char *base = shm->addr;
  mizu_wk_slot *w1 = (mizu_wk_slot *) (base + 128) + 1;
  mizu_entry_hdr *eh = (mizu_entry_hdr *) (base + w1->deque_buf_off);
  eh->rs_index = UINT32_MAX;
  mizu_pool_destroy(wk2);
  wk2 = NULL;

  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  for (int i = 0; i < MIZU_PROBE_STREAK - 1; i++)
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[1] == MIZU_WK_LIVE);   /* below the streak bound */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);   /* the probe fires */
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[1] == MIZU_WK_REAPING);

  /* the drained orphan's slot frees at the next observation */
  atomic_store(&w1->deque_top, 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[1] == MIZU_WK_FREE);

  mizu_shm_close_stack(shm, 0);
  free(shm);
  pool_end();
  puts("ok probe_streak");
}

/* Submitter-slot lifecycle: an orderly destroy frees the slot outright
   (nothing PENDING — no reaper needed); a destroy with PENDING work
   leaves it LIVE and the next attach's claim probe reaps it. Either way
   a live process is never denied attach by a dead registration. */
static void test_sub_slot_recycle(void) {
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2 });   /* ctrl + one more submitter */
  mizu_binding b;
  make_binding(&b, 0);

  /* orderly: two attaches through one slot, each destroyed clean */
  for (int i = 0; i < 2; i++) {
    mizu_pool *s;
    assert(mizu_pool_attach(&s, token, &b) == MIZU_OK);
    char c = (char) ('a' + i);
    mizu_task t = submit_bytes(s, &c, 1);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    collect_bytes(s, &t, &c, 1);
    mizu_pool_destroy(s);   /* nothing outstanding: slot -> FREE */
  }

  /* Repeated dead-submitter reaps transfer the acquired lock to each new
     claimant: a PENDING task keeps the old slot LIVE, its entry cancels and
     skips at pop, and the new claimant's task runs normally. */
  for (int i = 0; i < 2; i++) {
    mizu_pool *s;
    assert(mizu_pool_attach(&s, token, &b) == MIZU_OK);
    mizu_task doomed = submit_bytes(s, "doomed", 6);
    (void) doomed;
    mizu_pool_destroy(s);

    mizu_pool *s2;
    assert(mizu_pool_attach(&s2, token, &b) == MIZU_OK);
    mizu_task t = submit_bytes(s2, "alive", 5);
    exec_calls = 0;
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    assert(exec_calls == 0);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    assert(exec_calls == 1);
    collect_bytes(s2, &t, "alive", 5);
    mizu_pool_destroy(s2);
  }
  pool_end();
  puts("ok sub_slot_recycle");
}

/* The park path: an idle step waits out its timeout (announce -> park ->
   wake), then takes new work immediately. */
static void test_step_idle(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  double t0 = mizu_now();
  assert(mizu_pool_step(wk, 50) == MIZU_STEP_IDLE);
  assert(mizu_now() - t0 >= 0.04);

  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  pool_end();
  puts("ok step_idle");
}

static void test_ready_wait(void) {
  pool_pair(1, (mizu_pool_opts) { .max_workers = 2 });
  uint32_t slot0 = 0, slot1 = 1, slot9 = 9;
  assert(mizu_pool_ready_wait(ctrl, &slot0, 1, 1000) == MIZU_OK);
  assert(mizu_pool_ready_wait(ctrl, &slot1, 1, 30) == MIZU_TIMEOUT);
  assert(mizu_pool_ready_wait(ctrl, &slot9, 1, 0) == MIZU_ERR);
  pool_end();
  puts("ok ready_wait");
}

/* The trace hook: SUBMIT on the submitter, START + DONE on the worker. */
static void test_trace(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  trace_n = 0;
  assert(mizu_pool_set_trace(ctrl, trace_cb, NULL) == MIZU_OK);
  assert(mizu_pool_set_trace(wk, trace_cb, NULL) == MIZU_OK);
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  assert(trace_n == 3);
  assert(trace_events[0] == MIZU_TRACE_SUBMIT);
  assert(trace_events[1] == MIZU_TRACE_START);
  assert(trace_events[2] == MIZU_TRACE_DONE);
  assert(mizu_pool_set_trace(ctrl, NULL, NULL) == MIZU_OK);
  assert(mizu_pool_set_trace(wk, NULL, NULL) == MIZU_OK);
  pool_end();
  puts("ok trace");
}

/* MIZU_TIMEOUT consumes nothing: the task stays collectible. */
static void test_collect_timeout(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t = submit_bytes(ctrl, "x", 1);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 30) == MIZU_TIMEOUT);
  assert(obj == NULL);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_PENDING);
  /* the vectored form's out-params are defined on a timeout too: no
     failing index (n), nothing consumed */
  void *vals[1] = { (void *) 1 };
  size_t err = 9, consumed = 9;
  assert(mizu_pool_collect_all(ctrl, &t, 1, vals, &err, &consumed, 30) ==
         MIZU_TIMEOUT);
  assert(err == 1 && consumed == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  pool_end();
  puts("ok collect_timeout");
}

/* worker_run maps the terminal reasons without blocking when one is
   already set. */
static void test_worker_run_exits(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  assert(mizu_pool_retire(ctrl, 0) == MIZU_OK);
  assert(mizu_pool_worker_run(wk) == MIZU_EXIT_RETIRED);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;

  pool_pair(1, (mizu_pool_opts) {0});
  /* the in-process worker is not running: stop's wait expires, then the
     sweep leaves the live worker alone and tears the pool down */
  assert(mizu_pool_stop(ctrl, 30) == MIZU_TIMEOUT);
  assert(mizu_pool_worker_run(wk) == MIZU_EXIT_SHUTDOWN);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok worker_run_exits");
}

/* Stop over a dead worker: the wait expires (a dead worker cannot exit
   cleanly — the death-listener parcel's off-thread reap is what answers
   MIZU_OK there), then the teardown sweep reaps the slot. */
static void test_stop_reaps_dead_worker(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_pool_destroy(wk);
  wk = NULL;
  assert(mizu_pool_stop(ctrl, 30) == MIZU_TIMEOUT);
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok stop_reaps_dead_worker");
}

/* collect_any: the first terminal handle wins, ties break to the
   earliest position; MIZU_TIMEOUT consumes nothing; a cancelled task
   reports (its index is set even on the error return). */
static void test_collect_any(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "a", 1);
  mizu_task t2 = submit_bytes(ctrl, "b", 1);
  mizu_task t3 = submit_bytes(ctrl, "c", 1);
  mizu_task ts[3] = { t1, t2, t3 };

  size_t idx = 99;
  void *obj = NULL;
  assert(mizu_pool_collect_any(ctrl, ts, 3, &idx, &obj, 0) == MIZU_TIMEOUT);
  assert(obj == NULL);
  assert(mizu_pool_task_state(ctrl, &t1) == MIZU_RS_PENDING);

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* two terminal: a tie */
  assert(mizu_pool_collect_any(ctrl, ts, 3, &idx, &obj, 1000) == MIZU_OK);
  assert(idx == 0);
  mizu_bytes *b = obj;
  assert(b->len == 1 && memcmp(b->data, "a", 1) == 0);
  mizu_bytes_free(b);

  assert(mizu_pool_cancel(ctrl, &t3) == 1);
  mizu_task ts2[2] = { t2, t3 };
  obj = NULL;
  assert(mizu_pool_collect_any(ctrl, ts2, 2, &idx, &obj, 1000) == MIZU_OK);
  assert(idx == 0);   /* both terminal: the earliest position */
  mizu_bytes_free(obj);
  obj = NULL;
  assert(mizu_pool_collect_any(ctrl, &t3, 1, &idx, &obj, 1000) == MIZU_ERR);
  assert(idx == 0);
  assert(strcmp(mizu_pool_error(ctrl), "task cancelled or pool stopped") == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);

  mizu_task e1 = submit_bytes(ctrl, "err", 3);
  mizu_task e2 = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_task es[2] = { e1, e2 };
  obj = NULL;
  assert(mizu_pool_collect_any(ctrl, es, 2, &idx, &obj, 0) == MIZU_ERR);
  assert(idx == 0 && obj == NULL);
  assert(strcmp(mizu_pool_error(ctrl), "task failed: boom") == 0);
  collect_bytes(ctrl, &e2, "ok", 2);
  pool_end();
  puts("ok collect_any");
}

/* collect_all: fills in input order when all OK; on the first non-OK by
   position it reports and consumes that handle alone — the OK results
   ahead of it and the handles past it stay collectible; MIZU_TIMEOUT
   consumes nothing; *err_index_out == n means all OK. */
static void test_collect_all(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "a", 1);
  mizu_task t2 = submit_bytes(ctrl, "err", 3);
  mizu_task t3 = submit_bytes(ctrl, "c", 1);
  mizu_task ts[3] = { t1, t2, t3 };
  void *vals[3] = { (void *) 1, (void *) 1, (void *) 1 };
  size_t err = 99, consumed = 99;
  assert(mizu_pool_collect_all(ctrl, ts, 3, vals, &err, &consumed, 0) ==
         MIZU_TIMEOUT);
  assert(vals[0] == NULL && vals[1] == NULL && vals[2] == NULL);
  assert(consumed == 0);

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  err = 99;
  consumed = 99;
  assert(mizu_pool_collect_all(ctrl, ts, 3, vals, &err, &consumed, 0) ==
         MIZU_TIMEOUT);
  assert(err == 3 && consumed == 0);
  assert(vals[0] == NULL && vals[1] == NULL && vals[2] == NULL);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  err_read = 1;
  assert(mizu_pool_collect_all(ctrl, ts, 3, vals, &err, &consumed, 1000) ==
         MIZU_OK);
  err_read = 0;
  assert(err == 1 && consumed == 0);
  /* only the reported handle is consumed and filled */
  assert(vals[0] == NULL && vals[2] == NULL);
  mizu_bytes *b = vals[1];
  assert(b->len == 5 && memcmp(b->data, "boom", 4) == 0);
  mizu_bytes_free(b);
  collect_bytes(ctrl, &t1, "a", 1);
  collect_bytes(ctrl, &t3, "c", 1);

  mizu_task t4 = submit_bytes(ctrl, "d", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  err = 0;
  assert(mizu_pool_collect_all(ctrl, &t4, 1, vals, &err, &consumed, 1000) ==
         MIZU_OK);
  assert(err == 1 && consumed == 1);   /* err == n: all OK */
  mizu_bytes_free(vals[0]);

  /* sink form: values delivered in input order as claimed */
  mizu_task t5 = submit_bytes(ctrl, "e", 1);
  mizu_task t6 = submit_bytes(ctrl, "f", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_task ts3[2] = { t5, t6 };
  vals[0] = vals[1] = NULL;
  err = 0;
  assert(mizu_pool_collect_all_fn(ctrl, ts3, 2, array_sink, vals, &err,
                                 &consumed, 1000) == MIZU_OK);
  assert(err == 2 && consumed == 2);
  mizu_bytes *b5 = vals[0], *b6 = vals[1];
  assert(b5->len == 1 && memcmp(b5->data, "e", 1) == 0);
  assert(b6->len == 1 && memcmp(b6->data, "f", 1) == 0);
  mizu_bytes_free(b5);
  mizu_bytes_free(b6);

  /* a read failure mid-claim: MIZU_ERR names the failing slot (unconsumed
     when retryable) and carries the consumed prefix out */
  mizu_task u1 = submit_bytes(ctrl, "ok", 2);
  mizu_task u2 = submit_bytes(ctrl, "rf", 2);
  mizu_task u3 = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_task us[3] = { u1, u2, u3 };
  void *uvals[3] = { NULL, NULL, NULL };
  err = 99;
  consumed = 99;
  fail_read = 1;
  assert(mizu_pool_collect_all(ctrl, us, 3, uvals, &err, &consumed, 1000) ==
         MIZU_ERR);
  fail_read = 0;
  assert(err == 1 && consumed == 1);
  mizu_bytes *ub = uvals[0];
  assert(ub->len == 2 && memcmp(ub->data, "ok", 2) == 0);
  mizu_bytes_free(ub);
  assert(uvals[1] == NULL && uvals[2] == NULL);
  collect_bytes(ctrl, &u2, "rf", 2);  /* the failing slot: retryable */
  collect_bytes(ctrl, &u3, "ok", 2);
  pool_end();
  puts("ok collect_all");
}

static mizu_shm *ctrl_words(_Atomic uint64_t **parked, mizu_wk_slot **w0,
                            unsigned char **results, uint32_t *slot_bytes);

static mizu_rs_hdr *take_back_rs;
static uint64_t take_back_word;

static void collect_take_back(mizu_pool *p) {
  (void) p;
  mizu_pool_release_test_hook = NULL;
  uint64_t expected = take_back_word;
  assert(atomic_compare_exchange_strong(
    &take_back_rs->state, &expected,
    mizu_rs_pack(mizu_rs_seq(expected), 0, MIZU_RS_RUNNING)));
}

/* A rival wins DIED -> RUNNING inside the terminal claim: the retry must
   use a fresh predicate, not resolution's cached terminal verdict. */
static void test_collect_set_take_back(void) {
  for (int all = 0; all < 2; all++) {
    pool_pair(1, (mizu_pool_opts) {0});
    _Atomic uint64_t *parked;
    mizu_wk_slot *w0;
    unsigned char *results;
    uint32_t slot_bytes;
    mizu_shm *shm = ctrl_words(&parked, &w0, &results, &slot_bytes);
    mizu_task ts[2] = { submit_bytes(ctrl, "a", 1),
                        submit_bytes(ctrl, "b", 1) };
    take_back_rs = (mizu_rs_hdr *)
      (results + (size_t) mizu_task_rs_index(&ts[0]) * slot_bytes);
    mizu_rs_hdr *rs2 = (mizu_rs_hdr *)
      (results + (size_t) mizu_task_rs_index(&ts[1]) * slot_bytes);
    take_back_word = mizu_rs_pack(
      mizu_rs_seq(atomic_load(&take_back_rs->state)), 1, MIZU_RS_DIED);
    atomic_store(&take_back_rs->state, take_back_word);
    if (all)
      atomic_store(&rs2->state,
                   mizu_rs_pack(mizu_rs_seq(atomic_load(&rs2->state)), 1,
                                MIZU_RS_DIED));
    mizu_pool_release_test_hook = collect_take_back;

    size_t idx = 9, err = 9, consumed = 9;
    void *obj = NULL;
    void *vals[2] = { NULL, NULL };
    mizu_status rc = all ?
      mizu_pool_collect_all(ctrl, ts, 2, vals, &err, &consumed, 0) :
      mizu_pool_collect_any(ctrl, ts, 2, &idx, &obj, 0);
    assert(rc == MIZU_TIMEOUT);
    assert(mizu_rs_st(atomic_load(&take_back_rs->state)) == MIZU_RS_RUNNING);
    if (all) assert(err == 2 && consumed == 0);
    assert(obj == NULL && vals[0] == NULL && vals[1] == NULL);
    assert(mizu_pool_release_test_hook == NULL);

    atomic_store(&take_back_rs->state, take_back_word);
    rc = all ?
      mizu_pool_collect_all(ctrl, ts, 2, vals, &err, &consumed, 0) :
      mizu_pool_collect_any(ctrl, ts, 2, &idx, &obj, 0);
    assert(rc == MIZU_ERR);
    assert((all ? err : idx) == 0);
    assert(strcmp(mizu_pool_error(ctrl),
                  "worker died while executing this task") == 0);
    if (all) {
      obj = NULL;
      assert(mizu_pool_collect(ctrl, &ts[1], &obj, 0) == MIZU_ERR);
      assert(strcmp(mizu_pool_error(ctrl),
                    "worker died while executing this task") == 0);
    }
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    if (!all) collect_bytes(ctrl, &ts[1], "b", 1);
    mizu_shm_close(shm, 0);
    pool_end();
  }
  puts("ok collect_set_take_back");
}

/* Batch collect: terminal items claimed in input order, live items
   skipped, the first failure ending the batch at its index. */
static void test_collect_terminal(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "a", 1);
  mizu_task t2 = submit_bytes(ctrl, "bb", 2);
  mizu_task t3 = submit_bytes(ctrl, "ccc", 3);
  mizu_task t4 = submit_bytes(ctrl, "dddd", 4);
  mizu_task ts[4] = { t1, t2, t3, t4 };
  void *vals[4] = { NULL, NULL, NULL, NULL };
  size_t count = 99, fail = 99;

  /* nothing published: the whole batch skips */
  assert(mizu_pool_collect_terminal(ctrl, ts, 4, vals, &count, &fail) ==
         MIZU_OK);
  assert(count == 0 && fail == 99);
  for (int i = 0; i < 4; i++) assert(vals[i] == NULL);

  assert(mizu_pool_collect_terminal(ctrl, ts, 0, vals, &count, &fail) ==
         MIZU_OK);
  assert(count == 0);

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);

  /* the terminal prefix collects, the live tail skips */
  assert(mizu_pool_collect_terminal(ctrl, ts, 4, vals, &count, &fail) ==
         MIZU_OK);
  assert(count == 2 && fail == 99);
  mizu_bytes *b = vals[0];
  assert(b->len == 1 && memcmp(b->data, "a", 1) == 0);
  mizu_bytes_free(b);
  b = vals[1];
  assert(b->len == 2 && memcmp(b->data, "bb", 2) == 0);
  mizu_bytes_free(b);
  assert(vals[2] == NULL && vals[3] == NULL);

  /* a stale handle ends the batch at its index, the prefix consumed */
  mizu_task t5 = submit_bytes(ctrl, "e", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* t3 */
  mizu_task ts2[3] = { t3, t1, t5 };
  void *vals2[3] = { NULL, NULL, NULL };
  assert(mizu_pool_collect_terminal(ctrl, ts2, 3, vals2, &count, &fail) ==
         MIZU_ERR);
  assert(fail == 1 && count == 1);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_OTHER);
  /* FREE unrecommitted reads "already collected", recommitted
     "...or invalidated" — either is the stale-handle record */
  b = vals2[0];
  assert(b->len == 3 && memcmp(b->data, "ccc", 3) == 0);
  mizu_bytes_free(b);
  assert(vals2[2] == NULL);   /* unprobed past the failure */

  /* a cancelled task is terminal but its claim fails (the bytes read of
     a non-OK outcome): same stop, resumable past it */
  assert(mizu_pool_cancel(ctrl, &t4) == 1);
  mizu_task ts3[2] = { t4, t5 };
  void *vals3[2] = { NULL, NULL };
  assert(mizu_pool_collect_terminal(ctrl, ts3, 2, vals3, &count, &fail) ==
         MIZU_ERR);
  assert(fail == 0 && count == 0);
  assert(strcmp(mizu_pool_error(ctrl),
                "task cancelled or pool stopped") == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* t4: claims, skips */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* t5 */
  assert(mizu_pool_collect_terminal(ctrl, &ts3[1], 1, vals3, &count,
                                   &fail) == MIZU_OK);
  assert(count == 1);
  b = vals3[0];
  assert(b->len == 1 && memcmp(b->data, "e", 1) == 0);
  mizu_bytes_free(b);
  pool_end();
  puts("ok collect_terminal");
}

/* info/dump/tasks snapshots: wire-state reads plus the handle-local
   counters. */
static void test_introspection(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "a", 1);
  mizu_task t2 = submit_bytes(ctrl, "b", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* t1 OK, uncollected */

  mizu_pool_info st = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &st) == MIZU_OK);
  assert(st.size == sizeof(st));
  assert(st.role == MIZU_ROLE_CONTROLLER);
  assert(st.max_workers == 1 && st.max_submitters == 8);
  assert(st.n_workers == 1 && st.n_submitters == 1);
  assert(st.worker_state[0] == MIZU_WK_LIVE);
  assert(st.sub_state[0] == MIZU_SUB_LIVE);
  assert(st.sub_state[1] == MIZU_SUB_FREE);
  assert(st.tasks_by_state[MIZU_RS_OK] == 1);
  assert(st.tasks_by_state[MIZU_RS_PENDING] == 1);
  assert(st.inj_queued[0] == 1);   /* t2 unclaimed */
  assert(st.shutdown == 0);

  mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  assert(mizu_pool_dump_get(ctrl, &d) == MIZU_OK);
  assert(d.size == sizeof(d));
  assert(d.n_workers == 1 && d.n_submitters == 8);
  assert(d.workers[0].pid == (int64_t) mizu_self_pid());
  assert(d.workers[0].status == MIZU_WK_LIVE);
  assert(d.submitters[0].injected == 2);
  assert(d.submitters[0].claimed == 1);
  assert(d.submitters[0].rs_count == 8);
  assert(d.help_wanted == 1);   /* no running worker to wake */
  assert(d.info.tasks_by_state[MIZU_RS_OK] == 1);

  mizu_rs_row rows[8];
  uint32_t nrows = 0;
  assert(mizu_pool_tasks_get(ctrl, rows, 8, &nrows) == MIZU_OK);
  assert(nrows == 2);
  assert(rows[0].slot == mizu_task_rs_index(&t1) && rows[0].status == MIZU_RS_OK);
  assert(rows[0].sequence == mizu_task_seq(&t1));
  assert(rows[1].slot == mizu_task_rs_index(&t2) && rows[1].status == MIZU_RS_PENDING);
  uint32_t nrows2 = 0;
  assert(mizu_pool_tasks_get(ctrl, rows, 1, &nrows2) == MIZU_OK);
  assert(nrows2 == 2);   /* the total, not the fill count */

  collect_bytes(ctrl, &t1, "a", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, "b", 1);
  pool_end();
  puts("ok introspection");
}

static int rehome_stage;

static void rehome_abort(mizu_pool *p, int stage) {
  (void) p;
  if (stage == rehome_stage) longjmp(abandon_jmp, 1);
}

static void run_rehome_death(int stage) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  mizu_task outer = submit_bytes(ctrl, "outer", 5);
  mizu_bytes b = { (void *) "runner", 6 };
  mizu_task runner;
  assert(mizu_pool_submit_flags(ctrl, &b, MIZU_ENTRY_RUNNER, &runner, 0) ==
         MIZU_OK);
  rehome_stage = stage;
  exec_mode = EXEC_REHOME_ABORT;
  mizu_pool_rehome_test_hook = rehome_abort;
  if (setjmp(abandon_jmp) == 0) {
    (void) mizu_pool_step(wk, 0);
    assert(0);
  }
  mizu_pool_rehome_test_hook = NULL;
  exec_mode = EXEC_ECHO;
  mizu_pool_destroy(wk);
  wk = NULL;

  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &outer, &obj, 250) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  if (stage == 0) {
    assert(mizu_pool_task_state(ctrl, &runner) == MIZU_RS_DIED);
    assert(mizu_pool_collect(ctrl, &runner, &obj, 0) == MIZU_ERR);
  } else {
    assert(mizu_pool_task_state(ctrl, &runner) == MIZU_RS_PENDING);
    assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);
    collect_bytes(ctrl, &runner, "runner", 6);
  }
  pool_end();
}

static void test_rehome_death_handoff(void) {
  run_rehome_death(0);
  run_rehome_death(1);
  puts("ok rehome_death_handoff");
}

/* Map support: the signal trio, map_caps, a RUNNER-flagged submit
   re-homed by the doorbell help beat, an ordinary claim executed inline
   by it, and the test-harness deque pull. */
static void test_map_support(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  uint32_t free_rs = 0, inj_cap = 0, inline_entry = 0, live = 0;
  assert(mizu_pool_map_caps(ctrl, &free_rs, &inj_cap, &inline_entry,
                            &live) == 0);
  assert(live == 1 && free_rs == 8 && inj_cap == 64);
  assert(inline_entry == 512 - (uint32_t) sizeof(mizu_entry_hdr));

  mizu_pool_sig *sig = mizu_pool_signals(ctrl);
  assert(sig != NULL);
  assert(*sig->shutdown == 0 && *sig->owner_dead == 0);

  /* a RUNNER submit rings the doorbell (no parked worker to wake) */
  mizu_bytes b = { (void *) "r", 1 };
  mizu_task tr;
  assert(mizu_pool_submit_flags(ctrl, &b, MIZU_ENTRY_RUNNER, &tr, 0) == MIZU_OK);
  assert(*sig->help_wanted == 1);

  /* the help beat re-homes the runner onto the worker's own deque
     instead of executing it */
  exec_calls = 0;
  assert(mizu_pool_help_once(wk) == 1);
  assert(exec_calls == 0);
  assert(*sig->help_wanted == 0);   /* ring drained: the bell stays clear */
  mizu_pool_info st = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &st) == MIZU_OK);
  assert(st.deque_depth[0] == 1);
  assert(mizu_pool_help_once(wk) == 0);   /* nothing left to claim */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* pops its own deque */
  collect_bytes(ctrl, &tr, "r", 1);

  /* an ordinary claim executes inline under the help machinery */
  exec_calls = 0;
  mizu_task t0 = submit_bytes(ctrl, "z", 1);
  assert(mizu_pool_help_once(wk) == 1);
  assert(exec_calls == 1);
  collect_bytes(ctrl, &t0, "z", 1);

  /* the deque pull queues ring entries without executing them */
  mizu_task t1 = submit_bytes(ctrl, "x", 1);
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  assert(mizu_pool_deque_pull(wk, 2) == 2);
  assert(mizu_pool_info_get(ctrl, &st) == MIZU_OK);
  assert(st.deque_depth[0] == 2 && st.inj_queued[0] == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t1, "x", 1);
  collect_bytes(ctrl, &t2, "y", 1);

  /* a worker's first map_caps claims its nested-submitter slot */
  assert(mizu_pool_map_caps(wk, &free_rs, NULL, NULL, NULL) == 0);
  assert(free_rs == 8);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_map_caps(ctrl, NULL, NULL, NULL, &live) == 0);
  assert(live == 0);
  free(sig);
  pool_end();
  puts("ok map_support");
}

// The zc binding: bytes plus a spill-region zc loan past the inline budget ---

static mizu_shm *zc_last;      /* the region the last zc stage retained */
enum zc_mode { ZC_ECHO, ZC_STRAND, ZC_LOST, ZC_CANCEL_LOST };
static enum zc_mode zc_mode = ZC_ECHO;
static int zc_expect = -1;     /* the fill byte a zc task arg must carry */

static int zc_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                    uint32_t inline_max, mizu_handle *h, void *ctx) {
  (void) ctx;
  mizu_bytes *b = obj;
  if (b->len <= inline_max) {
    hdr->kind = MIZU_KIND_INLINE;
    hdr->len = (uint32_t) b->len;
    hdr->aux = 0;
    memcpy(payload, b->data, b->len);
    return 0;
  }
  mizu_shm *shm;
  if (mizu_stage_spill_get(h, 64 + b->len, &shm) != MIZU_OK) return 1;
  mizu_mizh_write(shm->addr, MIZU_TYPE_RAW, 0);
  memcpy((unsigned char *) shm->addr + 64, b->data, b->len);
  mizu_stage_retain_zc(h, shm);          /* an SHM_VEC-style zc loan */
  hdr->kind = MIZU_KIND_SHM_RAW;
  hdr->len = shm->name_len;
  hdr->aux = b->len;
  memcpy(payload, shm->name, shm->name_len);
  zc_last = shm;
  return 0;
}

static void *zc_read(const mizu_slot_hdr *hdr, const uint8_t *payload,
                     size_t limit, mizu_read_ctx *ctx) {
  (void) limit;
  if (ctx->outcome != MIZU_RS_OK) return NULL;
  mizu_bytes *b = malloc(sizeof *b);
  if (hdr->kind == MIZU_KIND_INLINE) {
    b->data = malloc(hdr->len);
    b->len = hdr->len;
    memcpy(b->data, payload, hdr->len);
    return b;
  }
  mizu_shm *shm = mizu_read_region(ctx, payload, hdr->len);
  assert(shm != NULL);
  b->data = malloc(hdr->aux);
  b->len = hdr->aux;
  memcpy(b->data, (unsigned char *) shm->addr + 64, hdr->aux);
  return b;
}

static int zc_exec(const mizu_slot_hdr *hdr, const uint8_t *payload,
                   size_t limit, mizu_result_sink *sink, int catching,
                   mizu_read_ctx *ctx) {
  (void) limit;
  (void) catching;
  switch (zc_mode) {
  case ZC_ECHO:
    break;
  case ZC_STRAND:
    return 0;
  case ZC_LOST:                            /* the payload-vanished terminal */
    mizu_result_publish_lost(sink);
    return 0;
  case ZC_CANCEL_LOST:                     /* cancelled mid-exec: the lost
                                              publish discards + probes */
    assert(mizu_pool_cancel(ctrl, &cur_task) == 1);
    mizu_result_publish_lost(sink);
    return 0;
  }
  if (hdr->kind == MIZU_KIND_SHM_RAW) {    /* a big zc task arg: ack it */
    mizu_shm *shm = mizu_read_region(ctx, payload, hdr->len);
    assert(shm != NULL);
    if (zc_expect >= 0) {
      const unsigned char *d = (const unsigned char *) shm->addr + 64;
      assert(d[0] == zc_expect && d[hdr->aux - 1] == zc_expect);
    }
    mizu_bytes b = { (void *) "ack", 3 };
    assert(mizu_result_publish(sink, &b) == 1);
    return 0;
  }
  assert(hdr->kind == MIZU_KIND_INLINE);
  if (hdr->len == 3 && memcmp(payload, "big", 3) == 0) {
    static unsigned char big[1000];
    memset(big, 0xAB, sizeof big);
    mizu_bytes b = { big, sizeof big };
    assert(mizu_result_publish(sink, &b) == 1);
    return 0;
  }
  mizu_bytes b = { (void *) payload, hdr->len };
  assert(mizu_result_publish(sink, &b) == 1);
  return 0;
}

static void make_zc_binding(mizu_binding *b, int worker) {
  mizu_binding_init(b);
  b->stage = zc_stage;
  b->read = zc_read;
  b->ident = MIZU_IDENT(MIZU_LANG_BYTES, 0);
  if (worker) b->exec = zc_exec;
}

static void zc_pool_pair(uint32_t joined, mizu_pool_opts overrides) {
  mizu_pool_opts opts = pool_opts(overrides);
  mizu_binding b, wbv;
  make_zc_binding(&b, 0);
  make_zc_binding(&wbv, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wbv) == MIZU_OK);
  wk2 = NULL;
  if (joined > 1)
    assert(mizu_pool_worker_join(&wk2, token, 1, &wbv) == MIZU_OK);
  sub = NULL;
}

static void spill_info(mizu_pool *p, uint32_t *fl, uint32_t *led) {
  mizu_pool_dump dump = { .size = sizeof(dump) };
  assert(mizu_pool_dump_get(p, &dump) == MIZU_OK);
  *fl = (uint32_t) dump.fl_entries;
  *led = (uint32_t) dump.ledger_entries;
}

/* The lent-region ledger keys a worker handle's result regions by
   consumer kind (submitter slot) and its task-arg regions by kind
   (worker slot): a worker-death force-reclaim of slot k must not
   reclaim a result region lent to submitter k. */
static void test_ledger_key_kinds(void) {
  zc_pool_pair(2, (mizu_pool_opts) { .max_workers = 2, .max_submitters = 3,
               .result_slots = 6, .slot_size = 256 });
  mizu_binding sb;
  make_zc_binding(&sb, 0);
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);   /* submitter 1 */

  /* submitter 1 gets a zc result from worker 0 and still "holds a view" */
  mizu_bytes req = { (void *) "big", 3 };
  mizu_task t;
  assert(mizu_pool_submit(sub, &req, &t, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_shm *region = zc_last;
  mizu_zc_ref(region);                    /* S's view wrap: rc 1 -> 2 */
  void *obj = NULL;
  assert(mizu_pool_collect(sub, &t, &obj, 1000) == MIZU_OK);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);   /* the keeper reap */
  uint32_t fl, led;
  spill_info(wk, &fl, &led);
  assert(fl == 0 && led == 1);     /* lent to submitter 1: keyed (SUB, 1) */

  /* worker slot 1 claims a nested task of wk and dies */
  zc_mode = ZC_STRAND;
  mizu_bytes n = { (void *) "n", 1 };
  mizu_task tn;
  assert(mizu_pool_submit(wk, &n, &tn, 0) == MIZU_OK);
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);   /* stolen, stranded */
  zc_mode = ZC_ECHO;
  mizu_pool_destroy(wk2);
  wk2 = NULL;

  /* wk's nested collect reaps worker 1 (backstop probe) and claims DIED */
  obj = NULL;
  assert(mizu_pool_collect(wk, &tn, &obj, 250) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(wk),
                "worker died while executing this task") == 0);
  spill_info(wk, &fl, &led);
  assert(led == 1 && fl == 0);   /* the (SUB, 1) entry: a different
                                    namespace, untouched by the force */

  /* the held region never recycled: a later big stage gets a fresh one */
  mizu_task t3;
  assert(mizu_pool_submit(sub, &req, &t3, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(zc_last != region);
  obj = NULL;
  assert(mizu_pool_collect(sub, &t3, &obj, 1000) == MIZU_OK);
  free(((mizu_bytes *) obj)->data);
  free(obj);

  mizu_zc_unref(region);   /* the simulated view releases; t3's region
                              keeps only its producer loan (released at
                              wk's leave) */
  pool_end();
  puts("ok ledger_key_kinds");
}

static void test_submitter_force_deferred(void) {
  zc_mode = ZC_ECHO;
  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .result_slots = 6,
               .slot_size = 256 });
  mizu_binding sb;
  make_zc_binding(&sb, 0);
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);

  mizu_bytes req = { (void *) "big", 3 };
  mizu_task t;
  assert(mizu_pool_submit(sub, &req, &t, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_shm *region = zc_last;
  mizu_zc_ref(region);
  void *obj = NULL;
  assert(mizu_pool_collect(sub, &t, &obj, 1000) == MIZU_OK);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  uint32_t fl, led;
  spill_info(wk, &fl, &led);
  assert(fl == 0 && led == 1);

  mizu_bytes n = { (void *) "n", 1 };
  mizu_task cancelled, pending;
  assert(mizu_pool_submit(sub, &n, &cancelled, 0) == MIZU_OK);
  assert(mizu_pool_cancel(sub, &cancelled) == 1);
  assert(mizu_pool_submit(sub, &n, &pending, 0) == MIZU_OK);
  (void) pending;
  mizu_pool_destroy(sub);
  sub = NULL;

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  spill_info(wk, &fl, &led);
  assert(fl == 0 && led == 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  spill_info(wk, &fl, &led);
  assert(fl == 1 && led == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  spill_info(wk, &fl, &led);
  assert(fl == 1 && led == 0);

  pool_end();

  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .result_slots = 6,
               .slot_size = 256 });
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);
  assert(mizu_pool_submit(sub, &n, &pending, 0) == MIZU_OK);
  int64_t dead_pid = mizu_self_pid();
  mizu_pool_destroy(sub);
  sub = NULL;
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);

  mizu_handle *h = mizu_handle_of(sub);
  mizu_keeper tab[1];
  memset(tab, 0, sizeof(tab));
  mizu_shm *z = mizu_spill_region_get(&h->fl, 100);
  mizu_mizh_write(z->addr, MIZU_TYPE_RAW, 0);
  mizu_stage_retain_zc(h, z);
  mizu_keeper_commit(h, tab, 0);
  tab[0].key = MIZU_LED_KEY(MIZU_LED_SUB, 1);
  tab[0].pid = dead_pid;
  mizu_zc_ref(z);
  mizu_keeper_release(h, tab, 0);
  mizu_zc_unref(z);
  spill_info(sub, &fl, &led);
  assert(fl == 0 && led == 1);

  mizu_task live = submit_bytes(sub, "x", 1);
  spill_info(sub, &fl, &led);
  assert(fl == 1 && led == 0);
  /* the dead occupant's pending task precedes the live claimant's */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  obj = NULL;
  assert(mizu_pool_collect(sub, &live, &obj, 1000) == MIZU_OK);
  mizu_bytes *b = obj;
  assert(b->len == 1);
  assert(memcmp(b->data, "x", 1) == 0);
  free(b->data);
  free(b);

  pool_end();
  puts("ok submitter_force_deferred");
}

/* A payload-vanished publish is LOST, not DIED: the claim frees the slot
   with the lost message and no claimant record, and performs no
   force-reclaim of the (live) claimant's lent regions. */
static void test_lost_task(void) {
  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 1, .result_slots = 8 });

  /* a big zc task arg the worker "still views" sits in ctrl's ledger,
     keyed to its consumer worker 0 */
  static unsigned char big[1000];
  memset(big, 0x5A, sizeof big);
  mizu_bytes arg = { big, sizeof big };
  mizu_task t1;
  assert(mizu_pool_submit(ctrl, &arg, &t1, 1000) == MIZU_OK);
  mizu_shm *region = zc_last;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_zc_ref(region);                    /* the worker's live view wrap */
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t1, &obj, 1000) == MIZU_OK);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  uint32_t fl, led;
  spill_info(ctrl, &fl, &led);
  assert(led == 1);

  /* the worker's payload-vanished publish claims LOST: no force */
  zc_mode = ZC_LOST;
  mizu_task t2 = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  obj = NULL;
  assert(mizu_pool_collect(ctrl, &t2, &obj, 500) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "task lost: payload region vanished") == 0);
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_FREE);
  spill_info(ctrl, &fl, &led);
  assert(led == 1);   /* the live claimant's entry stays GC-gated */
  zc_mode = ZC_ECHO;

  mizu_zc_unref(region);
  pool_end();
  puts("ok lost_task");
}

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef MIZU_DEBUG
static void test_owning_abandon_assert(void) {
  int ready[2];
  assert(pipe(ready) == 0);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(ready[0]);
    mizu_pool_opts opts;
    mizu_pool_opts_init(&opts);
    opts.max_workers = 1;
    opts.max_submitters = 1;
    opts.injection_cap = 8;
    opts.per_worker_cap = 8;
    opts.result_slots = 8;
    opts.slot_size = 512;
    mizu_binding b;
    make_binding(&b, 0);
    mizu_pool *own = NULL;
    if (mizu_pool_create(&own, &opts, &b) != MIZU_OK) _exit(2);
    char token[64];
    if (mizu_pool_token(own, token, sizeof token) != MIZU_OK) _exit(3);
    if (write(ready[1], token, sizeof token) != sizeof token) _exit(4);
    mizu_pool_abandon(own);
    _exit(0);
  }
  close(ready[1]);
  char token[64];
  assert(read(ready[0], token, sizeof token) == sizeof token);
  close(ready[0]);
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

  char name[64];
  int n = snprintf(name, sizeof name, MIZU_PREFIX_LITERAL "%s", token);
  assert(n > 0 && (size_t) n < sizeof name);
  mizu_shm *orphan = mizu_shm_open_rw_heap(name, 0);
  assert(orphan != NULL);
  mizu_shm_close(orphan, 1);
  const char *dir = mizu_live_dir();
  assert(dir != NULL);
  const char *suffixes[] = { ".owner", ".wk.0", ".sub.0" };
  for (size_t i = 0; i < sizeof suffixes / sizeof *suffixes; i++) {
    char path[MIZU_PATH_BUF];
    n = snprintf(path, sizeof path, "%s/mizu_%s%s", dir, token, suffixes[i]);
    assert(n > 0 && (size_t) n < sizeof path);
    assert(unlink(path) == 0);
  }
}
#endif

/* A worker dying between the announce and the claim CAS leaves its entry
   queued; the reaper fails the slot DIED and the submitter reuses it.
   The zombie guard (the entry's incarnation stamp): the still-queued
   entry never executes against the slot's new incarnation. */
static void test_zombie_entry(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 1;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 1;
  opts.slot_size = 512;
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);

  /* the worker child: joins slot 0, then "dies" on signal — the slot is
     left LIVE with the lock released, exactly a crash */
  int go[2];
  assert(pipe(go) == 0);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(go[1]);
    mizu_pool *cwk;
    if (mizu_pool_worker_join(&cwk, token, 0, &wb) != MIZU_OK) _exit(2);
    char c;
    if (read(go[0], &c, 1) != 1) _exit(3);
    _exit(0);
  }
  close(go[0]);
  uint32_t s0 = 0;
  assert(mizu_pool_ready_wait(ctrl, &s0, 1, 5000) == MIZU_OK);  /* arms the
                                                                   watch */

  mizu_task t1 = submit_bytes(ctrl, "first", 5);   /* queued, never claimed */

  /* the announce (pool_announce) without the claim CAS, written through a
     fresh mapping: the fields are plain shared memory */
  char name[64];
  int nl = snprintf(name, sizeof(name), "%s%s", MIZU_PREFIX_LITERAL, token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = mizu_shm_open_rw_heap(name, 0);
  assert(shm != NULL);
  unsigned char *base = shm->addr;
  mizu_pool_hdr h;
  memcpy(&h, base, sizeof(h));
  mizu_wk_slot *w0 = (mizu_wk_slot *) (base + 128);
  size_t results_off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE +
    (size_t) h.max_submitters *
      (MIZU_INJ_META_SIZE + (size_t) h.inj_cap * h.slot) +
    (size_t) h.max_workers * ((size_t) h.deque_cap * h.slot);
  mizu_rs_hdr *rs0 = (mizu_rs_hdr *) (base + results_off);
  atomic_store(&w0->in_flight_seq, mizu_rs_seq(atomic_load(&rs0->state)));
  atomic_store(&w0->in_flight_rs, 0);

  assert(write(go[1], "g", 1) == 1);
  close(go[1]);
  int wst;
  assert(waitpid(pid, &wst, 0) == pid);

  /* the death-callback reap fails the announced incarnation */
  int st = 0, died = 0;
  MIZU_SPIN_WAIT((st = mizu_pool_task_state(ctrl, &t1)) == MIZU_RS_DIED,
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, died);
  assert(died && st == MIZU_RS_DIED);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t1, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  int freed = 0;
  MIZU_SPIN_WAIT((mizu_pool_info_get(ctrl, &ps) == MIZU_OK &&
                  ps.worker_state[0] == MIZU_WK_FREE),
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, freed);
  assert(freed);

  /* slot reuse: the zombie entry (incarnation 1) queues ahead of the new
     one (incarnation 2) — the guard drops it without executing. Commit stamps
     the new entry from the sequence already installed in the result slot. */
  mizu_task t2 = submit_bytes(ctrl, "second", 6);
  size_t rings_off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE;
  mizu_entry_hdr *new_eh = (mizu_entry_hdr *) (base + rings_off +
                                               MIZU_INJ_META_SIZE + h.slot);
  uint64_t committed = atomic_load_explicit(&rs0->state, memory_order_acquire);
  assert(new_eh->rs_index == mizu_task_rs_index(&t2));
  assert(new_eh->rs_seq == mizu_task_seq(&t2));
  assert(mizu_rs_st(committed) == MIZU_RS_PENDING);
  assert(mizu_rs_seq(committed) == new_eh->rs_seq);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  exec_calls = 0;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* the zombie */
  assert(exec_calls == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* the real entry */
  assert(exec_calls == 1);
  collect_bytes(ctrl, &t2, "second", 6);

  mizu_shm_close_stack(shm, 0);
  free(shm);
  pool_end();
  puts("ok zombie_entry");
}

/* An attach that finds the owner lock acquirable reads the pool as
   stopped: the child creates a pool, hands the token over, and exits
   with the owner lock held — its kernel release is the death verdict. */
static void test_attach_owner_gone(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 2;
  opts.injection_cap = 8;
  opts.per_worker_cap = 8;
  opts.result_slots = 16;
  opts.slot_size = 256;
  int pipefd[2];
  assert(pipe(pipefd) == 0);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(pipefd[0]);
    mizu_binding b;
    make_binding(&b, 0);
    mizu_pool *dp = NULL;
    if (mizu_pool_create(&dp, &opts, &b) != MIZU_OK) _exit(2);
    char dtok[64];
    if (mizu_pool_token(dp, dtok, sizeof(dtok)) != MIZU_OK) _exit(3);
    size_t want = strlen(dtok) + 1;
    if (write(pipefd[1], dtok, want) != (ssize_t) want) _exit(4);
    _exit(0);                      /* dies holding the owner lock (_exit:
                                      LSan would flag the leaked pool) */
  }
  close(pipefd[1]);
  char dtok[64];
  size_t got = 0;
  while (got < sizeof(dtok)) {
    ssize_t r = read(pipefd[0], dtok + got, sizeof(dtok) - got);
    assert(r > 0);
    got += (size_t) r;
    if (memchr(dtok, '\0', got) != NULL) break;
  }
  close(pipefd[0]);
  int wst;
  assert(waitpid(pid, &wst, 0) == pid);
  assert(WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
  mizu_binding b;
  make_binding(&b, 0);
  mizu_pool *bad = NULL;
  assert(mizu_pool_attach(&bad, dtok, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "pool stopped or owner dead") !=
         NULL);
  mizu_binding wb;
  make_binding(&wb, 1);
  assert(mizu_pool_worker_join(&bad, dtok, 0, &wb) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "pool stopped or owner dead") !=
         NULL);
  assert(bad == NULL);
  /* the orphan's names: the region through the platform reap, the
     liveness files by name */
  char name[64];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", dtok);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  int n = 0;
  char **reaped = mizu_shm_reap(&n);
  int found = 0;
  for (int i = 0; i < n; i++) {
    if (strcmp(reaped[i], name) == 0) found = 1;
    free(reaped[i]);
  }
  free(reaped);
  assert(found);
  const char *dir = mizu_live_dir();
  char lp[1100];
  snprintf(lp, sizeof(lp), "%s/mizu_%s.owner", dir, dtok);
  remove(lp);
  snprintf(lp, sizeof(lp), "%s/mizu_%s.wk.0", dir, dtok);
  remove(lp);
  snprintf(lp, sizeof(lp), "%s/mizu_%s.sub.0", dir, dtok);
  remove(lp);
  snprintf(lp, sizeof(lp), "%s/mizu_%s.sub.1", dir, dtok);
  remove(lp);
  puts("ok attach_owner_gone");
}
#endif

/* Create validation: the binding check, then every opts gate and the
   liveness-dir budget, refuses through the TLS slot. */
static void test_create_validate(void) {
  mizu_pool *bad = NULL;
  mizu_pool_opts o;
  mizu_pool_opts_init(&o);
  o.max_workers = 1;
  o.max_submitters = 8;
  o.injection_cap = 64;
  o.per_worker_cap = 64;
  o.result_slots = 64;
  o.slot_size = 512;
  mizu_binding b;
  make_binding(&b, 0);

  mizu_binding nb;
  mizu_binding_init(&nb);   /* no stage/read */
  assert(mizu_pool_create(&bad, &o, &nb) == MIZU_ERR);
  nb = b;
  nb.ident = 0;             /* a zero language byte */
  assert(mizu_pool_create(&bad, &o, &nb) == MIZU_ERR);
  /* the size stamps: an options or binding struct not initialized by
     its init verb is refused, so a later field can be versioned on it */
  nb = b;
  nb.size = 0;
  assert(mizu_pool_create(&bad, &o, &nb) == MIZU_ERR);
  mizu_pool_opts uo = o;
  uo.size = (uint32_t) sizeof(uo) - 4;
  assert(mizu_pool_create(&bad, &uo, &b) == MIZU_ERR);

  o.max_workers = 0;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.max_workers = MIZU_MAX_WORKERS + 1;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.max_workers = 1;
  o.max_submitters = 0;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.max_submitters = MIZU_MAX_SUBMITTERS + 1;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.max_submitters = 8;
  o.injection_cap = 3;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.injection_cap = 64;
  o.per_worker_cap = 3;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.per_worker_cap = 64;
  o.slot_size = MIZU_POOL_SLOT_MIN / 2;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.slot_size = 1000;       /* not a power of two */
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.slot_size = 2 * MIZU_SLOT_SIZE_MAX;
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.slot_size = 512;
  o.result_slots = 4;       /* below max_submitters */
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  o.result_slots = 64;

  /* the region size budget: maxed opts exceed 2^46 before any
     allocation happens */
  {
    mizu_pool_opts big = o;
    big.max_workers = MIZU_MAX_WORKERS;
    big.max_submitters = MIZU_MAX_SUBMITTERS;
    big.injection_cap = 1u << 24;
    big.per_worker_cap = 1u << 24;
    big.result_slots = MIZU_RS_SLOTS_MAX;
    big.slot_size = MIZU_SLOT_SIZE_MAX;
    assert(mizu_pool_create(&bad, &big, &b) == MIZU_ERR);
    assert(strstr(mizu_last_error_message(), "pool region too large") !=
           NULL);
  }

#ifndef _WIN32
  /* a liveness directory path past the wire budget refuses */
  char longdir[1000];
  memset(longdir, 'd', sizeof(longdir) - 1);
  longdir[sizeof(longdir) - 1] = '\0';
  assert(setenv("MIZU_LIVENESS_DIR", longdir, 1) == 0);
  assert(mizu_pool_create(&bad, &o, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(),
                "liveness directory path too long") != NULL);
  unsetenv("MIZU_LIVENESS_DIR");
#endif
  assert(bad == NULL);

  /* the token: NULL and released handles, a short buffer */
  char tok[64];
  assert(mizu_pool_token(NULL, tok, sizeof(tok)) == MIZU_ERR);
  pool_pair(1, (mizu_pool_opts) {0});
  char tiny[2];
  assert(mizu_pool_token(ctrl, tiny, sizeof(tiny)) == MIZU_ERR);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_stop(ctrl, 1000) == MIZU_OK);
  assert(mizu_pool_token(ctrl, tok, sizeof(tok)) == MIZU_ERR);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok create_validate");
}

/* The wire header validator: one crafted header, every reject branch. */
static void test_hdr_validate(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  mizu_pool_hdr h;
  memcpy(&h, mizu_shm_addr(shm), sizeof(h));
  const size_t region_size = mizu_shm_size(shm);

  mizu_pool_hdr v;
  h.worker_ident = UINT64_MAX;
  assert(mizu_pool_hdr_validate(&h, region_size, &v) == NULL);
  assert(v.worker_ident == 0);
  assert(h.worker_ident == UINT64_MAX);
  assert(mizu_pool_hdr_validate(&h, 32, NULL) != NULL);

  mizu_pool_hdr bad = h;
  bad.magic += 1;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.version += 1;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.max_workers = 0;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.max_submitters = MIZU_MAX_SUBMITTERS + 1;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.inj_cap = 3;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.deque_cap = 0;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.slot = MIZU_POOL_SLOT_MIN / 2;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.result_slots = 7;   /* not a multiple of max_submitters */
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  /* a multiple of max_submitters past MIZU_RS_SLOTS_MAX: the reject must
     be the range check, not the region-size check */
  bad.result_slots = MIZU_RS_SLOTS_MAX + 8;
  const char *msg = mizu_pool_hdr_validate(&bad, region_size, NULL);
  assert(msg != NULL && strstr(msg, "result slots") != NULL);
  bad = h;
  bad.result_slots = MIZU_RS_SLOTS_MAX;  /* the cap itself stays admissible */
  msg = mizu_pool_hdr_validate(&bad, region_size, NULL);
  assert(msg == NULL || strstr(msg, "result slots") == NULL);
  bad = h;
  bad.inj_cap = 1u << 25;
  msg = mizu_pool_hdr_validate(&bad, region_size, NULL);
  assert(msg != NULL && strstr(msg, "queue capacities") != NULL);
  bad = h;
  bad.inj_cap = 1u << 24;
  msg = mizu_pool_hdr_validate(&bad, region_size, NULL);
  assert(msg == NULL || strstr(msg, "queue capacities") == NULL);
  bad = h;
  bad.deque_cap = 1u << 25;
  msg = mizu_pool_hdr_validate(&bad, region_size, NULL);
  assert(msg != NULL && strstr(msg, "queue capacities") != NULL);
  bad = h;
  bad.deque_cap = 1u << 24;
  msg = mizu_pool_hdr_validate(&bad, region_size, NULL);
  assert(msg == NULL || strstr(msg, "queue capacities") == NULL);
  assert(mizu_pool_hdr_validate(&h, (size_t) 1 << 46, NULL) == NULL);
  msg = mizu_pool_hdr_validate(&h, ((size_t) 1 << 46) + 1, NULL);
  assert(msg != NULL && strstr(msg, "2^46") != NULL);
  bad = h;
  assert(mizu_pool_hdr_validate(&bad, 128, NULL) != NULL);   /* too small */
  bad = h;
  bad.livedir_offset = region_size + 64;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.livedir_size = 0;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);
  bad = h;
  bad.livedir_size = 901;
  assert(mizu_pool_hdr_validate(&bad, region_size, NULL) != NULL);

  mizu_shm_close(shm, 0);
  pool_end();
  puts("ok hdr_validate");
}

/* The open-time slot geometry validator: a worker or live submitter
   slot whose fields disagree with the header-implied layout refuses the
   open; a FREE submitter slot's stale fields are rewritten at claim and
   never checked. */
static void test_slot_geometry(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  unsigned char *base = mizu_shm_addr(shm);
  const uint64_t a127 = ~(uint64_t) 127;
  size_t wk_off = (size_t) ((sizeof(mizu_pool_hdr) + 127) & a127);
  mizu_wk_slot *wks = (mizu_wk_slot *) (base + wk_off);
  size_t sub_off = (size_t) ((wk_off + sizeof(mizu_wk_slot) + 127) & a127);
  mizu_sub_slot *subs = (mizu_sub_slot *) (base + sub_off);
  mizu_binding b;
  make_binding(&b, 0);
  mizu_pool *bad = NULL;

  int64_t save_off = wks[0].deque_buf_off;
  wks[0].deque_buf_off += 512;
  assert(mizu_pool_attach(&bad, token, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(),
                "worker slot geometry mismatch") != NULL);
  wks[0].deque_buf_off = save_off;

  /* the controller's own (live) slot disagrees: refused */
  uint32_t save_rs = subs[0].rs_start;
  subs[0].rs_start += 1;
  assert(mizu_pool_attach(&bad, token, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(),
                "submitter slot geometry mismatch") != NULL);
  subs[0].rs_start = save_rs;

  subs[1].rs_start = 0xdead;
  subs[1].rs_count = 0xbeef;
  mizu_pool *sub2 = NULL;
  assert(mizu_pool_attach(&sub2, token, &b) == MIZU_OK);
  mizu_task t = submit_bytes(sub2, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(sub2, &t, "ok", 2);
  mizu_pool_destroy(sub2);

  mizu_shm_close(shm, 0);
  pool_end();
  puts("ok slot_geometry");
}

/* The handle guards: NULL and released handles answer with the TLS slot
   or the handle's error record; role mismatches refuse. */
static void test_handle_guards(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_bytes b = { (void *) "x", 1 };
  mizu_task t = submit_bytes(ctrl, "x", 1);
  void *obj = NULL;
  size_t idx = 9, err = 9, consumed = 9, n_out = 9;
  mizu_pool_info st = { .size = sizeof(mizu_pool_info) };
  mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  mizu_rs_row rows[1];
  uint32_t nrows = 9;
  mizu_pool_sig *sig;
  uint32_t free_rs, inj_cap, inline_entry;

  /* role mismatches on live handles */
  assert(mizu_pool_leave(ctrl) == MIZU_ERR);         /* not a worker */
  assert(mizu_pool_help_once(ctrl) == -1);
  assert(mizu_pool_deque_pull(ctrl, 1) == -1);
  assert(mizu_pool_step(ctrl, 0) == MIZU_STEP_SHUTDOWN);
  assert(mizu_pool_worker_run(ctrl) == MIZU_EXIT_ERROR);
  assert(mizu_pool_stop(wk, 0) == MIZU_ERR);         /* not the controller */
  assert(mizu_pool_ready_wait(wk, NULL, 0, 0) == MIZU_ERR);
  assert(mizu_pool_retire(wk, 0) == MIZU_ERR);
  assert(mizu_pool_retire(ctrl, 9) == MIZU_ERR);     /* out of range */
  assert(mizu_pool_collect(wk, &t, &obj, 0) == MIZU_ERR);   /* not ours */

  /* invalid task handles */
  mizu_task bogus = mizu_task_make(1, 9999);
  assert(mizu_pool_collect(ctrl, &bogus, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect(ctrl, NULL, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_cancel(ctrl, &bogus) == 0);
  assert(mizu_pool_task_release(ctrl, &bogus) == 0);
  assert(mizu_pool_task_state(ctrl, &bogus) == MIZU_RS_FREE);
  assert(mizu_pool_collect_any(ctrl, &bogus, 1, &idx, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect_any(ctrl, &t, 1, NULL, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect_any(ctrl, NULL, 1, &idx, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect_any(ctrl, &t, 0, &idx, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect_all(ctrl, NULL, 1, &obj, &err, &consumed,
                               0) == MIZU_ERR);
  assert(mizu_pool_submit_flags(ctrl, &b, 0, NULL, 0) == MIZU_ERR);
  assert(mizu_pool_submit_batch_fn(ctrl, NULL, NULL, 1, &t, &n_out,
                                   0) == MIZU_ERR);
  assert(mizu_pool_info_get(NULL, &st) == MIZU_ERR);
  assert(mizu_pool_info_get(ctrl, NULL) == MIZU_ERR);
  assert(mizu_pool_dump_get(NULL, &d) == MIZU_ERR);
  assert(mizu_pool_dump_get(ctrl, NULL) == MIZU_ERR);
  assert(mizu_pool_tasks_get(NULL, rows, 1, &nrows) == MIZU_ERR);
  assert(mizu_pool_tasks_get(ctrl, rows, 1, NULL) == MIZU_ERR);
  assert(mizu_pool_tasks_get(ctrl, NULL, 1, &nrows) == MIZU_ERR);

  /* NULL handles outright */
  assert(mizu_pool_submit(NULL, &b, &t, 0) == MIZU_ERR);
  assert(mizu_pool_submit_batch_fn(NULL, NULL, NULL, 0, &t, &n_out,
                                   0) == MIZU_ERR);
  assert(mizu_pool_collect(NULL, &t, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect_any(NULL, &t, 1, &idx, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_collect_all(NULL, &t, 1, &obj, &err, &consumed,
                               0) == MIZU_ERR);
  assert(mizu_pool_cancel(NULL, &t) == 0);
  assert(mizu_pool_task_release(NULL, &t) == 0);
  assert(mizu_pool_task_state(NULL, &t) == MIZU_RS_FREE);
  assert(mizu_pool_map_caps(NULL, &free_rs, &inj_cap, &inline_entry, NULL) == -1);
  assert(mizu_pool_signals(NULL) == NULL);
  assert(mizu_pool_help_once(NULL) == -1);
  assert(mizu_pool_deque_pull(NULL, 1) == -1);
  mizu_pool_submit_batch_abandon_wake(NULL, 1);   /* total: a no-op */
  assert(mizu_pool_leave(NULL) == MIZU_OK);
  assert(mizu_pool_stop(NULL, 0) == MIZU_OK);
  assert(mizu_pool_retire(NULL, 0) == MIZU_ERR);
  assert(mizu_pool_ready_wait(NULL, NULL, 0, 0) == MIZU_ERR);
  assert(mizu_pool_worker_ident(NULL) == 0);
  assert(mizu_pool_lame_duck(NULL) == 1);
  mizu_pool_destroy(NULL);   /* no-op */
  (void) sig;

  /* released handles: stop released the controller */
  mizu_task live = submit_bytes(ctrl, "y", 1);
  (void) live;
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_stop(ctrl, 1000) == MIZU_OK);
  assert(mizu_pool_submit(ctrl, &b, &t, 0) == MIZU_ERR);
  assert(mizu_pool_collect(ctrl, &t, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_info_get(ctrl, &st) == MIZU_ERR);
  assert(mizu_pool_dump_get(ctrl, &d) == MIZU_ERR);
  assert(mizu_pool_tasks_get(ctrl, rows, 1, &nrows) == MIZU_ERR);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_ERR);
  assert(mizu_pool_signals(ctrl) == NULL);
  assert(mizu_pool_map_caps(ctrl, &free_rs, NULL, NULL, NULL) == -1);
  assert(mizu_pool_stop(ctrl, 0) == MIZU_OK);   /* idempotent */
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok handle_guards");
}

/* Join failures: slot range, the held lock (a live worker), the ghost
   slot (a dead one), the language word, and the full submitter
   registry. */
static void test_join_errors(void) {
  pool_pair(1, (mizu_pool_opts) { .max_workers = 2, .max_submitters = 2 });
  mizu_binding wb, b;
  make_binding(&wb, 1);
  make_binding(&b, 0);
  mizu_pool *x = NULL;

  assert(mizu_pool_worker_join(&x, token, 2, &wb) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "out of range") != NULL);
  assert(mizu_pool_worker_join(&x, token, 0, &wb) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "already held") != NULL);
  assert(mizu_pool_retire(ctrl, 1) == MIZU_ERR);   /* slot never joined */
  assert(strstr(mizu_pool_error(ctrl), "is not live") != NULL);

  /* a dead worker's slot is LIVE: the join fail-fasts on the ghost */
  mizu_pool_destroy(wk);
  wk = NULL;
  assert(mizu_pool_worker_join(&x, token, 0, &wb) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "not free") != NULL);

  /* a binding with a different identity word cannot join */
  mizu_binding fb;
  make_binding(&fb, 1);
  fb.ident = MIZU_IDENT(MIZU_LANG_BYTES + 1, 0);
  assert(mizu_pool_worker_join(&x, token, 1, &fb) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "language") != NULL);

  /* two submitters of two: the third attach probes both LIVE slots and
     reports the full registry */
  mizu_pool *s1;
  assert(mizu_pool_attach(&s1, token, &b) == MIZU_OK);
  mizu_pool *s2;
  assert(mizu_pool_attach(&s2, token, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "submitter registry full") !=
         NULL);
  mizu_pool_destroy(s1);

  /* the pool survives: a clean join on a fresh slot works */
  assert(mizu_pool_worker_join(&wk, token, 1, &wb) == MIZU_OK);
  mizu_task t = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "ok", 2);
  pool_end();
  puts("ok join_errors");
}

/* A worker joined without an evaluator: step/run refuse, and the
   full-deque nested submit errors instead of executing inline. */
static void test_nested_no_exec(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 2;
  opts.result_slots = 64;
  opts.slot_size = 512;
  mizu_binding b, nb;
  make_binding(&b, 0);
  mizu_binding_init(&nb);   /* stage/read but no exec */
  nb.stage = bytesb.stage;
  nb.read = test_read;
  nb.ident = MIZU_IDENT(MIZU_LANG_BYTES, 0);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &nb) == MIZU_OK);

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  assert(strstr(mizu_pool_error(wk), "no evaluator") != NULL);
  assert(mizu_pool_worker_run(wk) == MIZU_EXIT_ERROR);

  mizu_bytes x = { (void *) "n", 1 };
  mizu_task t1, t2, t3;
  assert(mizu_pool_submit(wk, &x, &t1, 0) == MIZU_OK);
  assert(mizu_pool_submit(wk, &x, &t2, 0) == MIZU_OK);   /* deque: 2 (full) */
  assert(mizu_pool_submit(wk, &x, &t3, 0) == MIZU_ERR);
  assert(strstr(mizu_pool_error(wk), "no evaluator") != NULL);

  /* help_once's claim executes through the same refuse */
  mizu_task t4 = submit_bytes(ctrl, "h", 1);
  (void) t4;
  assert(mizu_pool_help_once(wk) == -1);
  assert(strstr(mizu_pool_error(wk), "no evaluator") != NULL);

  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;

  /* the batch form: the prefix nests, the rest would execute inline */
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &nb) == MIZU_OK);
  void *objs3[3] = { &x, &x, &x };
  mizu_task bs[3];
  size_t bn = 0;
  assert(mizu_pool_submit_batch(wk, objs3, 3, bs, &bn, 0) == MIZU_ERR);
  assert(bn == 2);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok nested_no_exec");
}

/* Staging failures: at submit (the slot never commits), at the nested
   submit, and at the publish (an infrastructure failure — the worker
   goes down). */
static void test_stage_failure(void) {
  mizu_binding fb, fwb;
  make_binding(&fb, 0);
  make_binding(&fwb, 1);
  fb.stage = maybe_fail_stage;
  fwb.stage = maybe_fail_stage;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &fb) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &fwb) == MIZU_OK);

  mizu_bytes b = { (void *) "x", 1 };
  mizu_task t;
  stage_fail = 1;
  assert(mizu_pool_submit(ctrl, &b, &t, 0) == MIZU_ERR);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_STAGE);
  stage_fail = 0;
  t = submit_bytes(ctrl, "x", 1);                        /* recovered */
  mizu_task t2 = submit_bytes(ctrl, "y", 1);

  stage_fail = 1;
  mizu_task tn;
  assert(mizu_pool_submit(wk, &b, &tn, 0) == MIZU_ERR);  /* nested */
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_STAGE);
  stage_fail = 0;

  /* the publish's stage failure is an infrastructure failure: the
     worker goes down mid-task, the next claim carries on */
  exec_mode = EXEC_PUBLISH_STAGE_FAIL;
  stage_fail = 1;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);   /* claims t */
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_OTHER);     /* the exec record */
  assert(strstr(mizu_pool_error(wk), "exec_fn failed") != NULL);
  stage_fail = 0;
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);       /* t2 */
  collect_bytes(ctrl, &t2, "y", 1);

  /* the stranded task fails DIED at the worker's leave */
  assert(mizu_pool_leave(wk) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  mizu_pool_destroy(wk);
  wk = NULL;
  puts("ok stage_failure");
}

/* The vectored collects: the park/timeout cycle consuming nothing, the
   dead-claimant backstop probe, and the help modes (a blocked worker's
   own pop, then a steal from a peer's deque). */
static void test_vectored_collect(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  size_t idx = 9, err = 9, consumed = 9;
  void *obj = NULL;
  void *vals[2] = { NULL, NULL };

  /* the park cycle: announced, slept, deadline — nothing consumed */
  mizu_task t1 = submit_bytes(ctrl, "a", 1);
  mizu_task t2 = submit_bytes(ctrl, "b", 1);
  mizu_task ts[2] = { t1, t2 };
  assert(mizu_pool_collect_any(ctrl, ts, 2, &idx, &obj, 30) ==
         MIZU_TIMEOUT);
  assert(obj == NULL);
  assert(mizu_pool_task_state(ctrl, &t1) == MIZU_RS_PENDING);
  assert(mizu_pool_collect_all(ctrl, ts, 2, vals, &err, &consumed, 30) ==
         MIZU_TIMEOUT);
  assert(consumed == 0);

  /* a claimed-but-stranded task: the wake backstop probes the claimant,
     which is alive here — the wait times out anyway */
  exec_mode = EXEC_STRAND;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_collect_any(ctrl, ts, 2, &idx, &obj, 60) ==
         MIZU_TIMEOUT);
  /* with the claimant dead the same probe reaps it: DIED, reported by
     position, the other handle collectible */
  mizu_pool_destroy(wk);
  wk = NULL;
  /* 250 ms: the wake backstop probes on the first park expiry */
  assert(mizu_pool_collect_any(ctrl, ts, 2, &idx, &obj, 250) == MIZU_ERR);
  assert(idx == 0);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, "b", 1);

  /* the reaped slot rejoins */
  mizu_binding wb;
  make_binding(&wb, 1);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);

  /* help mode in collect_any: a worker blocked on its own nested tasks
     pops and executes them rather than parking */
  mizu_bytes b = { (void *) "n", 1 };
  mizu_task n1, n2;
  assert(mizu_pool_submit(wk2, &b, &n1, 0) == MIZU_OK);
  assert(mizu_pool_submit(wk2, &b, &n2, 0) == MIZU_OK);
  exec_calls = 0;
  assert(mizu_pool_collect_any(wk2, &n1, 1, &idx, &obj, 1000) == MIZU_OK);
  assert(idx == 0);
  mizu_bytes_free(obj);
  assert(exec_calls == 2);   /* both nested tasks ran as help */
  collect_bytes(wk2, &n2, "n", 1);

  /* help by steal: own deque empty (its one task is claimed and
     stranded), the peer's deque feeds the steal */
  mizu_task n3;
  assert(mizu_pool_submit(wk2, &b, &n3, 0) == MIZU_OK);   /* wk2's deque */
  mizu_task n4;
  assert(mizu_pool_submit(wk, &b, &n4, 0) == MIZU_OK);    /* wk's deque */
  exec_mode = EXEC_STRAND;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* claims n4, strands */
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_collect_all(wk, &n4, 1, vals, &err, &consumed, 60) ==
         MIZU_TIMEOUT);   /* n3 ran as help on the steal */
  collect_bytes(wk2, &n3, "n", 1);
  /* the leave fails the stranded claim and releases it in place: the
     slot is FREE, the sub slot reaps clean */
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_task_state(ctrl, &n4) == MIZU_RS_FREE);
  mizu_pool_destroy(wk);
  wk = NULL;
  pool_end();
  puts("ok vectored_collect");
}

/* collect_all's claim order: the first non-OK by position is the only
   handle consumed; a read failure past a consumed prefix reports the
   prefix. */
static void test_collect_all_errors(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "ok", 2);
  mizu_task t2 = submit_bytes(ctrl, "rf", 2);   /* the read fails */
  mizu_task ts[2] = { t1, t2 };
  void *vals[2] = { NULL, NULL };
  size_t err = 9, consumed = 9;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  fail_read = 1;
  assert(mizu_pool_collect_all(ctrl, ts, 2, vals, &err, &consumed,
                               1000) == MIZU_ERR);
  assert(err == 1 && consumed == 1);   /* t1's product handed back */
  mizu_bytes_free(vals[0]);
  fail_read = 0;
  collect_bytes(ctrl, &t2, "rf", 2);   /* retryable: still collectible */

  /* an ERR outcome at position 0: only it is consumed */
  exec_mode = EXEC_ERR_INLINE;
  mizu_task t3 = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  mizu_task t4 = submit_bytes(ctrl, "z", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_task ts2[2] = { t3, t4 };
  vals[0] = vals[1] = NULL;
  assert(mizu_pool_collect_all(ctrl, ts2, 2, vals, &err, &consumed,
                               1000) == MIZU_ERR);
  assert(err == 0 && consumed == 0);
  collect_bytes(ctrl, &t4, "z", 1);
  pool_end();
  puts("ok collect_all_errors");
}

/* A cancelled-between-claim-and-publish task: the publish CAS loses to
   CANCEL, the staged result is discarded, the submitter probe runs. */
static void test_cancel_at_publish(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 31u);
  exec_mode = EXEC_CANCEL_SELF;
  cur_task = submit_bytes(ctrl, big, n);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* cancels itself */
  exec_mode = EXEC_ECHO;
  /* the publish lost to the cancel: the slot is FREE outright (the
     worker's publish-tail consume), not CANCEL */
  assert(mizu_pool_task_state(ctrl, &cur_task) == MIZU_RS_FREE);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &cur_task, &obj, 0) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "task handle already collected") ==
         0);
  free(big);
  pool_end();
  puts("ok cancel_at_publish");
}

/* A stop with a worker still live: the interrupt hook abandons the wait
   but the teardown completes. */
static int stop_intr_check(void *ctx) {
  (void) ctx;
  static int calls;
  return ++calls > 2;
}

static void test_stop_interrupt(void) {
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  b.check = stop_intr_check;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);

  /* the worker never observes the shutdown: the wait would park
     forever; the hook abandons it, the teardown still completes */
  assert(mizu_pool_stop(ctrl, -1) == MIZU_ERR);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_INTERRUPTED);
  /* the pool is down: submits refuse, the worker's step exits */
  mizu_bytes x = { (void *) "x", 1 };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &x, &t, 0) == MIZU_ERR);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok stop_interrupt");
}

/* map_caps: the worker's claim fails when the submitter registry is
   full; a stopped pool refuses. */
static void test_map_caps_errors(void) {
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 1 });   /* ctrl owns the only sub slot */
  uint32_t free_rs = 9, inj = 9, inl = 9;
  assert(mizu_pool_map_caps(wk, &free_rs, &inj, &inl, NULL) == -1);
  assert(strstr(mizu_pool_error(wk), "submitter registry full") != NULL);
  /* a nested submit fails the same way */
  mizu_bytes b = { (void *) "x", 1 };
  mizu_task t;
  assert(mizu_pool_submit(wk, &b, &t, 0) == MIZU_ERR);

  /* a stop with the worker still live times out, but the teardown
     runs — and the worker then reads the shutdown word */
  assert(mizu_pool_stop(ctrl, 100) == MIZU_TIMEOUT);
  assert(mizu_pool_map_caps(wk, &free_rs, &inj, &inl, NULL) == -1);
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_STOPPED);
  mizu_task t2;
  assert(mizu_pool_submit_batch_fn(wk, NULL, NULL, 0, &t2, &(size_t) { 0 },
                                   0) == MIZU_ERR);
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_STOPPED);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok map_caps_errors");
}

/* submit_batch_fn: the worker's nested loop, the bad-argument refuses,
   and a doorbell left set while entries remain. */
static void test_batch_nested(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_bytes b1 = { (void *) "a", 1 }, b2 = { (void *) "b", 1 };
  void *objs[2] = { &b1, &b2 };
  mizu_task ts[2];
  size_t n_out = 0;
  /* the worker's batch form: nested submits onto its own deque */
  assert(mizu_pool_submit_batch(wk, objs, 2, ts, &n_out, 0) == MIZU_OK);
  assert(n_out == 2);
  exec_calls = 0;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(exec_calls == 2);
  collect_bytes(wk, &ts[0], "a", 1);
  collect_bytes(wk, &ts[1], "b", 1);

  /* help_once with more work queued than claimed restores the doorbell */
  mizu_task t1 = submit_bytes(ctrl, "x", 1);
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  exec_calls = 0;
  assert(mizu_pool_help_once(wk) == 1);
  assert(exec_calls == 1);
  mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  assert(mizu_pool_dump_get(ctrl, &d) == MIZU_OK);
  assert(d.help_wanted == 1);   /* an entry remains: the bell rings on */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t1, "x", 1);
  collect_bytes(ctrl, &t2, "y", 1);
  pool_end();

  /* the pull caps at a full deque: deque_cap 2 pulls 2 of 3 */
  pool_pair(1, (mizu_pool_opts) { .per_worker_cap = 2 });
  mizu_task r1 = submit_bytes(ctrl, "q", 1);
  mizu_task r2 = submit_bytes(ctrl, "r", 1);
  mizu_task r3 = submit_bytes(ctrl, "s", 1);
  assert(mizu_pool_deque_pull(wk, 3) == 2);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* pops */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* pops */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* claims the ring */
  collect_bytes(ctrl, &r1, "q", 1);
  collect_bytes(ctrl, &r2, "r", 1);
  collect_bytes(ctrl, &r3, "s", 1);
  pool_end();
  puts("ok batch_nested");
}

/* A mid-table keeper-record removal swaps the tail in (rk_follow covers
   the record following a reused slot's new incarnation): two kept
   results, collecting the first swaps the second's record into the
   vacated slot at the worker's next reap. */
static void test_rk_reuse(void) {
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .result_slots = 4 });   /* ctrl: two result slots */
  size_t m = 100 * 1024;
  unsigned char *bg = malloc(m);
  for (size_t i = 0; i < m; i++) bg[i] = (unsigned char) (i * 13u);
  mizu_task u1 = submit_bytes(ctrl, bg, m);
  mizu_task u2 = submit_bytes(ctrl, bg, m);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &u1, bg, m);   /* frees slot 1st: the swap runs at
                                        the worker's next reap */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  collect_bytes(ctrl, &u2, bg, m);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  free(bg);
  pool_end();
  puts("ok rk_reuse");
}

static void test_rk_mixed_reuse(void) {
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 1, .result_slots = 2 });
  mizu_handle *h = mizu_handle_of(wk);
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  assert(big != NULL);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 23u);

  cur_task = submit_bytes(ctrl, big, n);
  assert(mizu_task_rs_index(&cur_task) == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(h->fl.n == 0);

  mizu_task outer = submit_bytes(ctrl, "outer", 5);
  assert(mizu_task_rs_index(&outer) == 1);
  exec_mode = EXEC_MIXED_REUSE;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_task_rs_index(&mid_task) == 0);
  assert(h->fl.n == 1);

  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_lame_duck(wk) == 1);
  collect_bytes(ctrl, &mid_task, "ok", 2);
  collect_bytes(ctrl, &outer, "outer", 5);
  free(big);
  pool_end();
  puts("ok rk_mixed_reuse");
}

/* Keeperless results never reserve the keeper-drop tables; a retained
   result still reports its reservation failure as infrastructure. */
static void test_rk_keeperless(void) {
  pool_pair(1, (mizu_pool_opts) {0});

  exec_mode = EXEC_PUBLISH_RETURN;
  mizu_task t = submit_bytes(ctrl, "ok", 2);
  assert(mizu_pool_rk_test_fail_set(1) == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_rk_test_fail_set(0) == 1);
  collect_bytes(ctrl, &t, "ok", 2);

  exec_mode = EXEC_ERR_PUBLISH_RETURN;
  t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_rk_test_fail_set(1) == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_rk_test_fail_set(0) == 1);
  err_read = 1;
  collect_bytes(ctrl, &t, "boom", 5);
  err_read = 0;
  exec_mode = EXEC_ECHO;
  pool_end();

  pool_pair(1, (mizu_pool_opts) {0});
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  assert(big != NULL);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 29u);
  exec_mode = EXEC_PUBLISH_RETURN;
  t = submit_bytes(ctrl, big, n);
  assert(mizu_pool_rk_test_fail_set(1) == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  assert(mizu_pool_rk_test_fail_set(0) == 0);
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_leave(wk) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  free(big);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok rk_keeperless");
}

#if !defined(_WIN32)
/* Cross-thread waits: the full-ring space wait unparked by the claim's
   backpressure wake, by the stop broadcast; a parked collect unparked
   by the broadcast's cancel sweep. */
struct wait_ctx {
  mizu_pool *p;
  mizu_bytes b;
  mizu_task t;
  mizu_task ct;
  mizu_status st;
  void *obj;
  double ms;
  int step_rc;
  long n;
  mizu_task *ts;
};

static void *full_submit_main(void *arg) {
  struct wait_ctx *c = arg;
  c->st = mizu_pool_submit(c->p, &c->b, &c->t, -1);
  return NULL;
}

static void *parked_collect_main(void *arg) {
  struct wait_ctx *c = arg;
  c->st = mizu_pool_collect(c->p, &c->ct, &c->obj, -1);
  return NULL;
}

static void *step_main(void *arg) {
  struct wait_ctx *c = arg;
  c->step_rc = mizu_pool_step(c->p, c->ms);
  return NULL;
}

static void *step_n_main(void *arg) {
  struct wait_ctx *c = arg;
  c->step_rc = 0;
  for (long i = 0; i < c->n; i++) {
    if (mizu_pool_step(c->p, 5000) != MIZU_STEP_TASK) break;
    c->step_rc++;
  }
  return NULL;
}

/* Paced submits (~ the spin budget): a full ring simply delays the
   pace. */
static void *paced_submit_main(void *arg) {
  struct wait_ctx *c = arg;
  c->st = MIZU_OK;
  mizu_bytes b = { (void *) "s", 1 };
  for (long i = 0; i < c->n; i++) {
    double t0 = mizu_now();
    while (mizu_now() - t0 < MIZU_SPIN_BUDGET_NS * 1e-9)
      ;
    mizu_status st;
    while ((st = mizu_pool_submit(c->p, &b, &c->ts[i], 5000)) == MIZU_FULL)
      ;
    if (st != MIZU_OK) {
      c->st = st;
      break;
    }
  }
  return NULL;
}

static _Atomic int collect_started;

/* Steps once after a busy-exact delay (ms), anchored to the other
   side's wait having just started: nanosleep overshoots by more than
   the announce window the publish must land in. */
static void *delayed_step_main(void *arg) {
  struct wait_ctx *c = arg;
  while (atomic_load_explicit(&collect_started, memory_order_acquire) == 0)
    ;
  double t0 = mizu_now();
  while (mizu_now() - t0 < c->ms / 1000.0)
    ;
  mizu_pool_step(c->p, 0);
  return NULL;
}

/* A status flip with no exec variance: cancels the awaited task just
   over the collect's fresh spin budget (the announce re-check), from a
   second submitter handle (no two threads on one handle). */
static void *delayed_cancel_main(void *arg) {
  struct wait_ctx *c = arg;
  while (atomic_load_explicit(&collect_started, memory_order_acquire) == 0)
    ;
  double t0 = mizu_now();
  while (mizu_now() - t0 < c->ms / 1000.0)
    ;
  mizu_pool_cancel(c->p, &c->t);
  return NULL;
}

static void test_cross_thread_waits(void) {
  /* the space wait: the worker's claim wakes it */
  pool_pair(1, (mizu_pool_opts) { .injection_cap = 2 });
  mizu_task t1 = submit_bytes(ctrl, "a", 1);
  mizu_task t2 = submit_bytes(ctrl, "b", 1);
  (void) t2;
  struct wait_ctx c;
  memset(&c, 0, sizeof c);
  c.p = ctrl;
  c.b = (mizu_bytes) { (void *) "c", 1 };
  pthread_t th;
  assert(pthread_create(&th, NULL, full_submit_main, &c) == 0);
  struct timespec ts = { 0, 100000000 };   /* the parked-collect wait below */
  /* the waiter is parked before the claim: its full_waiters bit shows */
  mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  int parked = 0;
  MIZU_SPIN_WAIT((mizu_pool_dump_get(ctrl, &d) == MIZU_OK &&
                  d.submitters[0].full_waiter == 1),
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, parked);
  assert(parked);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* claims, wakes */
  assert(pthread_join(th, NULL) == 0);
  assert(c.st == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t1, "a", 1);
  collect_bytes(ctrl, &t2, "b", 1);
  collect_bytes(ctrl, &c.t, "c", 1);
  pool_end();

  /* the stop broadcast wakes a full waiter with STOPPED. The waiter
     parks on its own handle's parker, which the controller-side
     teardown never touches (in production the waiter is a separate
     process — the same isolation applies to its handle here) */
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .injection_cap = 2 });
  mizu_binding sb2;
  make_binding(&sb2, 0);
  assert(mizu_pool_attach(&sub, token, &sb2) == MIZU_OK);
  mizu_task f1 = submit_bytes(sub, "a", 1);
  mizu_task f2 = submit_bytes(sub, "b", 1);
  (void) f1;
  (void) f2;
  memset(&c, 0, sizeof c);
  c.p = sub;
  c.b = (mizu_bytes) { (void *) "c", 1 };
  assert(pthread_create(&th, NULL, full_submit_main, &c) == 0);
  parked = 0;
  MIZU_SPIN_WAIT((mizu_pool_dump_get(ctrl, &d) == MIZU_OK &&
                  d.submitters[1].full_waiter == 1),
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, parked);
  assert(parked);
  assert(mizu_pool_stop(ctrl, 50) == MIZU_TIMEOUT);   /* wk never exits */
  assert(pthread_join(th, NULL) == 0);
  assert(c.st == MIZU_ERR);
  assert(mizu_pool_errcat(sub) == MIZU_ERRCAT_STOPPED);
  mizu_pool_destroy(sub);
  sub = NULL;
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;

  /* the stop broadcast's cancel sweep wakes a parked collect */
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2 });
  mizu_binding sb;
  make_binding(&sb, 0);
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);
  memset(&c, 0, sizeof c);
  c.p = sub;
  c.b = (mizu_bytes) { (void *) "doomed", 6 };
  assert(mizu_pool_submit(sub, &c.b, &c.ct, 0) == MIZU_OK);
  assert(pthread_create(&th, NULL, parked_collect_main, &c) == 0);
  nanosleep(&ts, NULL);   /* announced by now (no wire-visible parked bit) */
  assert(mizu_pool_stop(ctrl, 50) == MIZU_TIMEOUT);   /* wk never exits */
  assert(pthread_join(th, NULL) == 0);
  assert(c.st == MIZU_ERR);
  assert(strcmp(mizu_pool_error(sub), "task cancelled or pool stopped") ==
         0);
  mizu_pool_destroy(sub);
  sub = NULL;
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;

  /* the keeper-drop wake: a worker parked in its step is unparked by the
     collect freeing its kept, spilled result; the woken sweep reclaims
     the region */
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .result_slots = 4 });
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 13u);
  mizu_task t4 = submit_bytes(ctrl, big, n);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* spilled, kept */
  memset(&c, 0, sizeof c);
  c.p = wk;
  c.ms = 500;
  assert(pthread_create(&th, NULL, step_main, &c) == 0);
  /* the worker is parked before the collect: its parked_mask bit shows */
  mizu_pool_info pst = { .size = sizeof(mizu_pool_info) };
  parked = 0;
  MIZU_SPIN_WAIT((mizu_pool_info_get(ctrl, &pst) == MIZU_OK &&
                  (pst.parked_mask & 1) != 0),
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, parked);
  assert(parked);
  collect_bytes(ctrl, &t4, big, n);   /* frees the slot: the keeper drops */
  assert(pthread_join(th, NULL) == 0);
  assert(c.step_rc == MIZU_STEP_IDLE);
  uint32_t fl, led;
  spill_info(wk, &fl, &led);
  assert(led == 0 && fl >= 1);   /* the freed region rejoined the list */
  free(big);
  pool_end();

  /* the step's park wake: a submit unparks the parked worker into the
     claim; sustained submits catch the pre-park spin hint too */
  pool_pair(1, (mizu_pool_opts) {0});
  memset(&c, 0, sizeof c);
  c.p = wk;
  c.ms = 30000;
  assert(pthread_create(&th, NULL, step_main, &c) == 0);
  parked = 0;
  MIZU_SPIN_WAIT((mizu_pool_info_get(ctrl, &pst) == MIZU_OK &&
                  (pst.parked_mask & 1) != 0),
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, parked);
  assert(parked);
  mizu_task t5 = submit_bytes(ctrl, "x", 1);
  assert(pthread_join(th, NULL) == 0);
  assert(c.step_rc == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t5, "x", 1);
  pool_end();

  pool_pair(2, (mizu_pool_opts) { .max_workers = 2, .result_slots = 8192 });   /* 1024 slots per submitter */
  mizu_task ts5[2000];
  memset(&c, 0, sizeof c);
  c.p = ctrl;
  c.n = 1000;
  c.ts = ts5;
  /* paced submits on both tiers (ring and deque): publishes land in the
     worker's spin, rescan, and parked windows alike. A full deque runs its
     task inline on the submitting thread, so the count starts first */
  exec_calls = 0;
  assert(pthread_create(&th, NULL, paced_submit_main, &c) == 0);
  struct wait_ctx c6;
  memset(&c6, 0, sizeof c6);
  c6.p = wk2;
  c6.n = 1000;
  c6.ts = ts5 + 1000;
  pthread_t th6;
  assert(pthread_create(&th6, NULL, paced_submit_main, &c6) == 0);
  struct wait_ctx w5;
  memset(&w5, 0, sizeof w5);
  w5.p = wk;
  w5.n = 2000;
  step_n_main(&w5);
  assert(pthread_join(th, NULL) == 0);
  assert(pthread_join(th6, NULL) == 0);
  assert(c.st == MIZU_OK && c6.st == MIZU_OK);
  assert(exec_calls == 2000);
  for (int i = 0; i < 1000; i++) collect_bytes(ctrl, &ts5[i], "s", 1);
  for (int i = 0; i < 1000; i++) collect_bytes(wk2, &ts5[1000 + i], "s", 1);
  pool_end();

  /* a collect that waits learns: the publish lands in the spin
     (10 µs) or the park (2 ms); the announce re-check takes a flip with
     no exec variance — a cancel anchored busy-exact to the fresh 32 µs
     spin budget (a fresh pool each round, so the budget never adapts
     away); 45 rounds cycle the (tier, verb, delay) combos three times */
  for (int i = 0; i < 45; i++) {
    pool_pair(1, (mizu_pool_opts) { .max_submitters = 2 });
    int tier = (i / 3) % 3;
    if (tier == 1) {
      mizu_binding sb2;
      make_binding(&sb2, 0);
      assert(mizu_pool_attach(&sub, token, &sb2) == MIZU_OK);
    }
    mizu_task t = submit_bytes(ctrl, "x", 1);
    memset(&c, 0, sizeof c);
    c.p = tier == 1 ? sub : wk;
    /* the cancel tier sweeps its delay over the spin-exit window (the
       verb preamble shifts it ~1-2 µs past the nominal budget) */
    c.ms = tier == 0 ? 0.01 : tier == 1 ?
      MIZU_COLLECT_SPIN_BUDGET_NS / 1e6 - 0.001 + (i % 5) * 0.001 : 2.0;
    c.t = t;
    atomic_store_explicit(&collect_started, 0, memory_order_relaxed);
    assert(pthread_create(&th, NULL,
                          tier == 0 ? delayed_step_main : tier == 1 ?
                            delayed_cancel_main : delayed_step_main,
                          &c) == 0);
    atomic_store_explicit(&collect_started, 1, memory_order_release);
    size_t idx = 9, err = 9, consumed = 9;
    if (i % 3 == 0) {
      void *obj = NULL;
      mizu_status want = tier == 1 ? MIZU_ERR : MIZU_OK;
      assert(mizu_pool_collect(ctrl, &t, &obj, 5000) == want);
      if (want == MIZU_OK) mizu_bytes_free(obj);
    } else if (i % 3 == 1) {
      void *obj = NULL;
      mizu_status want = tier == 1 ? MIZU_ERR : MIZU_OK;
      assert(mizu_pool_collect_any(ctrl, &t, 1, &idx, &obj, 5000) ==
             want);
      if (want == MIZU_OK) mizu_bytes_free(obj);
    } else {
      void *vals[1] = { NULL };
      mizu_status want = tier == 1 ? MIZU_ERR : MIZU_OK;
      assert(mizu_pool_collect_all(ctrl, &t, 1, vals, &err, &consumed,
                                   5000) == want);
      if (want == MIZU_OK) mizu_bytes_free(vals[0]);
    }
    assert(pthread_join(th, NULL) == 0);
    pool_end();
  }
  puts("ok cross_thread_waits");
}

/* Races no single-threaded sequence can schedule: two collectors on one
   terminal slot (the claim CAS loser reads "already collected"), two
   thieves on one orphaned entry (the steal CAS loser), two claimants on
   one ring entry (the claim CAS loser). Each thread drives its own
   handle; the assertions are race-invariant — exactly one side wins. */
/* A double collect's loser runs the read before its claim CAS loses:
   the product stays with the binding (the core has no free hook), so
   the racing tests' reads record their allocations for the cleanup. */
static void *tracked_a[2], *tracked_b[2];
static int tracked_a_n, tracked_b_n;
static void *tracking_read_a(const mizu_slot_hdr *hdr, const uint8_t *payload,
                             size_t limit, mizu_read_ctx *ctx) {
  void *obj = test_read(hdr, payload, limit, ctx);
  if (obj != NULL && tracked_a_n < 2) tracked_a[tracked_a_n++] = obj;
  return obj;
}
static void *tracking_read_b(const mizu_slot_hdr *hdr, const uint8_t *payload,
                             size_t limit, mizu_read_ctx *ctx) {
  void *obj = test_read(hdr, payload, limit, ctx);
  if (obj != NULL && tracked_b_n < 2) tracked_b[tracked_b_n++] = obj;
  return obj;
}


static _Atomic int race_ready;   /* both racers hot-spin before the flip */
static _Atomic int race_gate;

struct race_ctx {
  mizu_pool *p;
  mizu_task t;
  mizu_status st;
  void *obj;
  int step_rc;
  char err[256];   /* the thread's own record (per-thread, so read there) */
};

static void race_start(pthread_t *ta, pthread_t *tb,
                       void *(*ma)(void *), void *(*mb)(void *),
                       struct race_ctx *a, struct race_ctx *b) {
  atomic_store_explicit(&race_ready, 0, memory_order_relaxed);
  atomic_store_explicit(&race_gate, 0, memory_order_relaxed);
  assert(pthread_create(ta, NULL, ma, a) == 0);
  assert(pthread_create(tb, NULL, mb, b) == 0);
  while (atomic_load_explicit(&race_ready, memory_order_acquire) < 2)
    ;
  atomic_store_explicit(&race_gate, 1, memory_order_release);
}

static void *gated_collect_main(void *arg) {
  struct race_ctx *c = arg;
  atomic_fetch_add_explicit(&race_ready, 1, memory_order_release);
  while (atomic_load_explicit(&race_gate, memory_order_acquire) == 0)
    ;
  c->st = mizu_pool_collect(c->p, &c->t, &c->obj, 5000);
  snprintf(c->err, sizeof c->err, "%s", mizu_pool_error(c->p));
  return NULL;
}

static void *drain_main(void *arg) {
  struct race_ctx *c = arg;
  atomic_fetch_add_explicit(&race_ready, 1, memory_order_release);
  while (atomic_load_explicit(&race_gate, memory_order_acquire) == 0)
    ;
  c->step_rc = 0;
  while (mizu_pool_step(c->p, 0) == MIZU_STEP_TASK)
    c->step_rc++;
  return NULL;
}

static void test_threaded_races(void) {
  /* OK: one takes the product, the other reads "already collected" — a
     big result widens the winner's claim window; the loser's product
     stays with the binding (tracked and freed) */
  mizu_binding b, wb, sb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  make_binding(&sb, 0);
  b.read = tracking_read_a;
  sb.read = tracking_read_b;
  mizu_pool_opts o;
  mizu_pool_opts_init(&o);
  o.max_workers = 1;
  o.max_submitters = 2;
  o.injection_cap = 64;
  o.per_worker_cap = 64;
  o.result_slots = 64;
  o.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &o, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 13u);
  pthread_t ta, tb;
  for (int round = 0; round < 30; round++) {
    tracked_a_n = tracked_b_n = 0;
    mizu_task t = submit_bytes(ctrl, big, n);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    struct race_ctx ra = { .p = ctrl, .t = t }, rb = { .p = sub, .t = t };
    race_start(&ta, &tb, gated_collect_main, gated_collect_main, &ra, &rb);
    assert(pthread_join(ta, NULL) == 0);
    assert(pthread_join(tb, NULL) == 0);
    assert((ra.st == MIZU_OK) != (rb.st == MIZU_OK));
    void *win = ra.st == MIZU_OK ? ra.obj : rb.obj;
    mizu_bytes_free(win);
    for (int k = 0; k < tracked_a_n; k++)
      if (tracked_a[k] != win) mizu_bytes_free(tracked_a[k]);
    for (int k = 0; k < tracked_b_n; k++)
      if (tracked_b[k] != win) mizu_bytes_free(tracked_b[k]);
    assert(strstr(ra.st == MIZU_OK ? rb.err : ra.err,
                  "already collected") != NULL);
  }
  free(big);
  pool_end();

  /* DIED: one takes the verdict, the other reads "already collected" —
     the first parked collect reaps (both stranded slots fail DIED), the
     gated pair then races the second's claim; the spilled zc arg keeps
     the loser's claim window open */
  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 2 });
  mizu_binding zsb2;
  make_zc_binding(&zsb2, 0);
  assert(mizu_pool_attach(&sub, token, &zsb2) == MIZU_OK);
  static unsigned char zbig[1000];
  memset(zbig, 0x5A, sizeof zbig);
  mizu_bytes zarg = { zbig, sizeof zbig };
  mizu_binding zwb;
  make_zc_binding(&zwb, 1);
  for (int round = 0; round < 12; round++) {
    zc_mode = ZC_STRAND;   /* claim, never publish: strands both */
    mizu_task t1, t2;
    assert(mizu_pool_submit(ctrl, &zarg, &t1, 1000) == MIZU_OK);
    assert(mizu_pool_submit(ctrl, &zarg, &t2, 1000) == MIZU_OK);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    zc_mode = ZC_ECHO;
    mizu_pool_destroy(wk);
    wk = NULL;
    void *obj = NULL;
    /* the probe fires on the first park wake: 100 ms sets only when the
       verdict lands */
    assert(mizu_pool_collect(ctrl, &t1, &obj, 100) == MIZU_ERR);   /* probes:
                                              both slots fail DIED */
    struct race_ctx ra = { .p = ctrl, .t = t2 }, rb = { .p = sub, .t = t2 };
    race_start(&ta, &tb, gated_collect_main, gated_collect_main, &ra, &rb);
    assert(pthread_join(ta, NULL) == 0);
    assert(pthread_join(tb, NULL) == 0);
    assert(ra.st == MIZU_ERR && rb.st == MIZU_ERR);
    const char *ea = ra.err, *eb = rb.err;
    int died = (strcmp(ea, "worker died while executing this task") == 0) +
      (strcmp(eb, "worker died while executing this task") == 0);
    assert(died == 1);
    assert(mizu_pool_worker_join(&wk, token, 0, &zwb) == MIZU_OK);
  }
  pool_end();

  /* LOST: the payload-vanished terminal, claimed once — the spilled arg
     widens the winner's keeper-drop window */
  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .result_slots = 8 });
  mizu_binding zsb;
  make_zc_binding(&zsb, 0);
  assert(mizu_pool_attach(&sub, token, &zsb) == MIZU_OK);
  for (int round = 0; round < 100; round++) {
    zc_mode = ZC_LOST;
    mizu_task tl;
    assert(mizu_pool_submit(ctrl, &zarg, &tl, 1000) == MIZU_OK);
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    zc_mode = ZC_ECHO;
    struct race_ctx ra = { .p = ctrl, .t = tl }, rb = { .p = sub, .t = tl };
    race_start(&ta, &tb, gated_collect_main, gated_collect_main, &ra, &rb);
    assert(pthread_join(ta, NULL) == 0);
    assert(pthread_join(tb, NULL) == 0);
    assert(ra.st == MIZU_ERR && rb.st == MIZU_ERR);
    const char *ea = ra.err, *eb = rb.err;
    int lost =
      (strstr(ea, "task lost") != NULL) + (strstr(eb, "task lost") != NULL);
    assert(lost == 1);
  }
  pool_end();

  /* N entries, two gated drainers: the claim CAS loses at both the ring
     claim and the steal — every entry still executes exactly once */
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 3;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 256;
  opts.slot_size = 512;
  mizu_binding b2, wb2;
  make_binding(&b2, 0);
  make_binding(&wb2, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b2) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb2) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk2, token, 1, &wb2) == MIZU_OK);
  mizu_pool *wk3 = NULL;
  assert(mizu_pool_worker_join(&wk3, token, 2, &wb2) == MIZU_OK);

  mizu_bytes q = { (void *) "q", 1 };
  mizu_task tq[8];
  for (int i = 0; i < 8; i++)
    assert(mizu_pool_submit(wk, &q, &tq[i], 0) == MIZU_OK);   /* wk's deque */
  assert(mizu_pool_leave(wk) == MIZU_OK);   /* REAPING with 8 entries */
  mizu_pool_destroy(wk);
  wk = NULL;
  exec_calls = 0;
  struct race_ctx sa = { .p = wk2 }, sb3 = { .p = wk3 };
  race_start(&ta, &tb, drain_main, drain_main, &sa, &sb3);
  assert(pthread_join(ta, NULL) == 0);
  assert(pthread_join(tb, NULL) == 0);
  assert(exec_calls == 8);

  mizu_task tr[24];
  for (int i = 0; i < 24; i++)
    tr[i] = submit_bytes(ctrl, "r", 1);
  exec_calls = 0;
  sa = (struct race_ctx) { .p = wk2 };
  sb3 = (struct race_ctx) { .p = wk3 };
  race_start(&ta, &tb, drain_main, drain_main, &sa, &sb3);
  assert(pthread_join(ta, NULL) == 0);
  assert(pthread_join(tb, NULL) == 0);
  assert(exec_calls == 24);
  for (int i = 0; i < 24; i++) collect_bytes(ctrl, &tr[i], "r", 1);

  assert(mizu_pool_leave(wk2) == MIZU_OK);
  mizu_pool_destroy(wk2);
  wk2 = NULL;
  assert(mizu_pool_leave(wk3) == MIZU_OK);
  mizu_pool_destroy(wk3);
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok threaded_races");
}

/* The collect wait's announce -> fence -> re-check: a flip landing in
   the ~100 ns between spin exit and the re-check is learned there, not
   by the spin or the post-park read. mizu_pool_cancel is the one
   publisher with no exec variance, so a busy-timed cancel from a second
   thread lands in that window; the spin's clock-stride quantization
   smears the window start over a stride block, which the sweep absorbs.
   Every round runs a fresh pool, so the adaptive spin budget never
   leaves its 32 us initial value, and the 0.1 us sweep straddles the
   window wherever the collect's entry overhead puts it. The outcome is
   deterministic — every task ends CANCEL — only the observing branch
   varies. The cancel shares the collector's handle: the verb touches
   only atomics and immutable fields, so the pair is race-free. */
static _Atomic int poke_seq;
static _Atomic int poke_ack;
static mizu_task poke_tasks[8];
static int poke_n;
static int poke_first;
static double poke_delay;

static void *poke_cancel_main(void *arg) {
  (void) arg;
  int seen = 0;
  for (;;) {
    int s = atomic_load_explicit(&poke_seq, memory_order_acquire);
    if (s == seen) {
      MIZU_PAUSE();
      continue;
    }
    if (s < 0) return NULL;
    seen = s;
    if (poke_first) assert(mizu_pool_cancel(ctrl, &poke_tasks[0]) == 1);
    double t0 = mizu_now();
    while (mizu_now() - t0 < poke_delay) MIZU_PAUSE();
    mizu_pool_cancel(ctrl, &poke_tasks[poke_n - 1]);
    atomic_store_explicit(&poke_ack, seen, memory_order_release);
  }
}

static void test_collect_recheck(void) {
  pthread_t th;
  assert(pthread_create(&th, NULL, poke_cancel_main, NULL) == 0);
  const char *want = "task cancelled or pool stopped";
  for (int round = 0; round < 3 * 40 * 2; round++) {
    int site = round % 3;
    poke_n = site == 1 ? 8 : site == 2 ? 2 : 1;
    poke_first = site == 2;
    poke_delay = (MIZU_COLLECT_SPIN_BUDGET_NS / 1000.0 - 1.0 +
                  (double) ((round / 3) % 40) * 0.1) * 1e-6;
    pool_pair(1, (mizu_pool_opts) {0});
    for (int i = 0; i < poke_n; i++)
      poke_tasks[i] = submit_bytes(ctrl, "x", 1);
    atomic_store_explicit(&poke_seq, round + 1, memory_order_release);
    size_t idx = 99, err = 99, consumed = 99;
    void *obj = NULL;
    if (site == 0) {
      assert(mizu_pool_collect(ctrl, &poke_tasks[0], &obj, 5000) ==
             MIZU_ERR);
    } else if (site == 1) {
      assert(mizu_pool_collect_any(ctrl, poke_tasks, 8, &idx, &obj,
                                   5000) == MIZU_ERR);
    } else {
      void *vals[2] = { NULL, NULL };
      assert(mizu_pool_collect_all(ctrl, poke_tasks, 2, vals, &err,
                                   &consumed, 5000) == MIZU_ERR);
    }
    while (atomic_load_explicit(&poke_ack, memory_order_acquire) !=
           round + 1)
      MIZU_PAUSE();
    assert(strcmp(mizu_pool_error(ctrl), want) == 0);
    if (site == 1) assert(idx == 7);
    if (site == 2) assert(err == 0);
    pool_end();
  }
  atomic_store_explicit(&poke_seq, -1, memory_order_release);
  assert(pthread_join(th, NULL) == 0);
  puts("ok collect_recheck");
}

/* The ready-mask clear's re-check and the claim CAS loss, which no
   single-threaded sequence schedules: a drain leaves ring 0's bit set
   on an empty ring, so the next scan's clear re-reads tail against the
   producer's next push, and two draining workers lose the head CAS to
   each other. The producer's pacing is randomized — a fixed period
   aliases with the claim cycle and never lands in either window. */
struct storm_ctx {
  mizu_pool *p;
  mizu_task *ts;
  _Atomic long *submitted;
  _Atomic long *collected;
  long n;
};

enum { STORM_RS = 8192, STORM_SUBS = 8,
       STORM_THROTTLE = STORM_RS / STORM_SUBS - 64 };
_Static_assert(STORM_THROTTLE < STORM_RS / STORM_SUBS,
               "the producer cannot exhaust its result subrange");

static void *storm_submit_main(void *arg) {
  struct storm_ctx *c = arg;
  uint64_t rng = 0x243f6a8885a308d3ull;
  mizu_bytes b = { (void *) "s", 1 };
  for (long i = 0; i < c->n; i++) {
    /* the result-slot wait is the caller's (pool_alloc_rs fails, it does
       not block): throttle below the subrange or a collector slower than
       the producer (shared CI VMs) exhausts it */
    while (i - atomic_load_explicit(c->collected, memory_order_acquire) >=
           STORM_THROTTLE)
      MIZU_PAUSE();
    assert(mizu_pool_submit(c->p, &b, &c->ts[i], 30000) == MIZU_OK);
    atomic_fetch_add_explicit(c->submitted, 1, memory_order_release);
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    double t0 = mizu_now(), d = (double) (rng % 512) * 1e-9;
    while (mizu_now() - t0 < d) MIZU_PAUSE();
  }
  return NULL;
}

static void *storm_step_main(void *arg) {
  struct storm_ctx *c = arg;
  while (atomic_load_explicit(&exec_calls, memory_order_acquire) < c->n)
    (void) mizu_pool_step(c->p, 100.0);
  return NULL;
}

static void test_ready_claim_storm(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2,
            .max_submitters = STORM_SUBS, .result_slots = STORM_RS });
  long n = 6000;
  mizu_task *ts = malloc((size_t) n * sizeof *ts);
  assert(ts != NULL);
  _Atomic long submitted = 0, collected = 0;
  exec_mode = EXEC_ECHO;
  exec_calls = 0;
  struct storm_ctx cs = { ctrl, ts, &submitted, &collected, n };
  struct storm_ctx cw = { wk, NULL, NULL, NULL, n };
  struct storm_ctx cw2 = { wk2, NULL, NULL, NULL, n };
  pthread_t ps, pw, pw2;
  assert(pthread_create(&ps, NULL, storm_submit_main, &cs) == 0);
  assert(pthread_create(&pw, NULL, storm_step_main, &cw) == 0);
  assert(pthread_create(&pw2, NULL, storm_step_main, &cw2) == 0);
  for (long i = 0; i < n; i++) {
    while (atomic_load_explicit(&submitted, memory_order_acquire) <= i)
      MIZU_PAUSE();
    collect_bytes(ctrl, &ts[i], "s", 1);
    atomic_store_explicit(&collected, i + 1, memory_order_release);
  }
  assert(pthread_join(ps, NULL) == 0);
  assert(pthread_join(pw, NULL) == 0);
  assert(pthread_join(pw2, NULL) == 0);
  assert(exec_calls == n);
  free(ts);
  pool_end();
  puts("ok ready_claim_storm");
}

#ifdef MIZU_DEBUG
/* Reentry must recover first, and the recovered sink publishes exactly once. */
static void test_exec_recovery_publish_asserts(void) {
  for (volatile int republish = 0; republish < 2; republish++) {
    assert(fflush(NULL) == 0);
    int ready[2];
    assert(pipe(ready) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      close(ready[0]);
      recovery_pool_pair();
      if (write(ready[1], token, sizeof token) != sizeof token) _exit(2);
      exec_mode = EXEC_ABANDON;
      mizu_task t = submit_bytes(ctrl, "x", 1);
      (void) t;
      if (setjmp(abandon_jmp) == 0) {
        mizu_pool_step(wk, 0);
        _exit(3);
      }
      if (!mizu_pool_exec_recovery_active(wk)) _exit(4);
      if (republish) {
        mizu_result_sink sink;
        if (mizu_pool_exec_recovery_sink(wk, &sink) != 1) _exit(5);
        static const char emsg[] = "boom";
        memcpy(sink.payload, emsg, sizeof(emsg));
        if (mizu_result_publish_err(&sink, NULL, (uint32_t) sizeof(emsg)) != 1)
          _exit(6);
        (void) mizu_result_publish_err(&sink, NULL, (uint32_t) sizeof(emsg));
        _exit(7);
      }
      mizu_pool_step(wk, 0);
      _exit(8);
    }
    close(ready[1]);
    char child_token[64];
    assert(read(ready[0], child_token, sizeof child_token) ==
           sizeof child_token);
    close(ready[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

    char name[64];
    int n = snprintf(name, sizeof name, MIZU_PREFIX_LITERAL "%s", child_token);
    assert(n > 0 && (size_t) n < sizeof name);
    mizu_shm *orphan = mizu_shm_open_rw_heap(name, 0);
    assert(orphan != NULL);
    mizu_shm_close(orphan, 1);
    const char *dir = mizu_live_dir();
    assert(dir != NULL);
    const char *suffixes[] = { ".owner", ".wk.0", ".sub.0" };
    for (size_t i = 0; i < sizeof suffixes / sizeof *suffixes; i++) {
      char path[MIZU_PATH_BUF];
      n = snprintf(path, sizeof path, "%s/mizu_%s%s", dir, child_token,
                   suffixes[i]);
      assert(n > 0 && (size_t) n < sizeof path);
      assert(unlink(path) == 0);
    }
  }
  puts("ok exec_recovery_publish_asserts");
}
#endif

/* The forked-child teardown: the fork guard refuses the verbs, then
   abandon frees only the child's copies — the parent's pool is
   unharmed. */
static void test_abandon_fork(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    mizu_bytes b = { (void *) "x", 1 };
    mizu_task t;
    if (mizu_pool_submit(ctrl, &b, &t, 0) != MIZU_ERR ||
        strstr(mizu_pool_error(ctrl), "do not survive fork") == NULL)
      _exit(1);
    if (mizu_pool_stop(ctrl, 0) != MIZU_ERR ||
        strstr(mizu_pool_error(ctrl), "do not survive fork") == NULL)
      _exit(1);
    if (mizu_pool_leave(wk) != MIZU_ERR ||
        strstr(mizu_pool_error(wk), "do not survive fork") == NULL)
      _exit(1);
    mizu_pool_abandon(wk);
    mizu_pool_abandon(ctrl);
    _exit(0);
  }
  int st;
  assert(waitpid(pid, &st, 0) == pid);
  assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
#ifdef MIZU_DEBUG
  pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    mizu_pool_destroy(ctrl);
    _exit(0);
  }
  assert(waitpid(pid, &st, 0) == pid);
  assert(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
  test_owning_abandon_assert();
#endif
  mizu_task t = submit_bytes(ctrl, "alive", 5);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "alive", 5);
  pool_end();
  puts("ok abandon_fork");
}
#endif

/* Mid-burst failures: a staging error raises with the accepted prefix;
   a space wait abandoned by the check hook likewise. */
static void test_batch_more(void) {
  mizu_binding fb, fwb;
  make_binding(&fb, 0);
  make_binding(&fwb, 1);
  fb.stage = maybe_fail_stage;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &fb) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &fwb) == MIZU_OK);

  mizu_bytes objs[4] = { { (void *) "a", 1 }, { (void *) "b", 1 },
                        { (void *) "c", 1 }, { (void *) "d", 1 } };
  void *pobjs[4] = { &objs[0], &objs[1], &objs[2], &objs[3] };
  mizu_task ts[4];
  size_t n_out = 0;
  stage_fail_after = 3;   /* the third element's stage fails */
  assert(mizu_pool_submit_batch(ctrl, pobjs, 4, ts, &n_out, 1000) ==
         MIZU_ERR);
  assert(n_out == 2);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_STAGE);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &ts[0], "a", 1);
  collect_bytes(ctrl, &ts[1], "b", 1);
  pool_end();

  /* the space wait's interrupt: the hook abandons the wait mid-burst,
     the published prefix staying valid */
  make_binding(&fb, 0);
  fb.check = intr_check;
  opts.injection_cap = 2;
  assert(mizu_pool_create(&ctrl, &opts, &fb) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &fwb) == MIZU_OK);
  n_out = 0;
  intr_armed = 1;
  assert(mizu_pool_submit_batch(ctrl, pobjs, 4, ts, &n_out, -1) ==
         MIZU_ERR);
  assert(n_out == 2);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_INTERRUPTED);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &ts[0], "a", 1);
  collect_bytes(ctrl, &ts[1], "b", 1);
  pool_end();
  puts("ok batch_more");
}

/* The fairness-tick claim: with the ring drained exactly at the tick, the
   unfiltered scan claims a leaver's orphaned deque entry — the only tier
   that reaches it. */
static void test_fairness(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2, .max_submitters = 2,
            .result_slots = 128 });
  mizu_bytes b = { (void *) "q", 1 };
  mizu_task tq;
  assert(mizu_pool_submit(wk2, &b, &tq, 0) == MIZU_OK);   /* wk2's deque */
  assert(mizu_pool_leave(wk2) == MIZU_OK);   /* REAPING with one entry */
  mizu_pool_destroy(wk2);
  wk2 = NULL;
  mizu_task ts[MIZU_FAIRNESS_TICK - 1];
  for (int i = 0; i < MIZU_FAIRNESS_TICK - 1; i++)
    ts[i] = submit_bytes(ctrl, "x", 1);
  exec_calls = 0;
  for (int i = 0; i < MIZU_FAIRNESS_TICK; i++)
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(exec_calls == MIZU_FAIRNESS_TICK);   /* the tick stole the orphan */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[1] == MIZU_WK_FREE);   /* the drained slot freed */
  for (int i = 0; i < MIZU_FAIRNESS_TICK - 1; i++)
    collect_bytes(ctrl, &ts[i], "x", 1);
  pool_end();
  puts("ok fairness");
}

/* A reused slot's keeper record follows the new incarnation: more than a
   reap quota of kept results keeps the busy reap from reaching slot 1's
   record between its collect and the reused slot's publish, which updates
   the surviving record in place. */
static void test_rk_follow(void) {
  enum { RK_N = MIZU_REAP_QUOTA + 8 };
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 1, .result_slots = RK_N });
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 17u);
  mizu_task ts[RK_N];
  for (int i = 0; i < RK_N; i++) ts[i] = submit_bytes(ctrl, big, n);
  for (int i = 0; i < RK_N; i++)
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* kept results */
  collect_bytes(ctrl, &ts[1], big, n);   /* slot 1 FREE, its record tabled */
  mizu_task t = submit_bytes(ctrl, big, n);   /* wraps to slot 1, new seq */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, big, n);
  for (int i = 0; i < RK_N; i++)
    if (i != 1) collect_bytes(ctrl, &ts[i], big, n);
  free(big);
  pool_end();
  puts("ok rk_follow");
}

/* A cancelled-before-claim task frees its slot at pop; the reuse
   releases the ZC keeper under a key recomputed from the slot's
   (never-stamped) worker_slot. */
static void test_slot_reuse_zc(void) {
  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 1, .result_slots = 1 });
  static unsigned char big[1000];
  memset(big, 0x5A, sizeof big);
  mizu_bytes arg = { big, sizeof big };
  mizu_task t1;
  assert(mizu_pool_submit(ctrl, &arg, &t1, 1000) == MIZU_OK);
  assert(mizu_pool_cancel(ctrl, &t1) == 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* claims, skips, frees */
  mizu_task t2;
  assert(mizu_pool_submit(ctrl, &arg, &t2, 1000) == MIZU_OK);   /* reuse */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_OK);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  pool_end();
  puts("ok slot_reuse_zc");
}

/* Cancelling a stranded claim and a stranded execution: the worker's
   leave returns both slots to FREE directly (no collector waits). */
static void test_cancel_strand_leave(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_task t1 = submit_bytes(ctrl, "x", 1);
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  exec_mode = EXEC_STRAND;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* announces t1 */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* announce overwritten */
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_cancel(ctrl, &t1) == 1);
  assert(mizu_pool_cancel(ctrl, &t2) == 1);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_task_state(ctrl, &t1) == MIZU_RS_FREE);
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_FREE);
  pool_end();
  puts("ok cancel_strand_leave");
}

static uint64_t worker_parks(mizu_pool *p) {
  static mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  assert(mizu_pool_dump_get(p, &d) == MIZU_OK);
  return (uint64_t) d.workers[0].parks;
}

/* The interrupt hook in the worker loop: at the back-edge check after a
   task, between the empty spin and the park, and at the park wake. */
static void test_worker_run_interrupt(void) {
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  wb.check = intr_check;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);

  mizu_task t = submit_bytes(ctrl, "x", 1);
  intr_armed = 1;   /* fires at the back-edge check after the task */
  assert(mizu_pool_worker_run(wk) == MIZU_EXIT_ERROR);
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_INTERRUPTED);
  collect_bytes(ctrl, &t, "x", 1);   /* the task itself completed */

  const uint64_t parks = worker_parks(ctrl);
  intr_armed = 1;   /* before the park: nothing announced, nothing slept */
  assert(mizu_pool_step(wk, 2000) == MIZU_STEP_SHUTDOWN);
  assert(mizu_pool_errcat(wk) == MIZU_ERRCAT_INTERRUPTED);
  assert(worker_parks(ctrl) == parks);
  mizu_pool_info info = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &info) == MIZU_OK);
  assert(info.parked_mask == 0);

  intr_armed = 2;   /* past the pre-park check, at the park wake */
  assert(mizu_pool_step(wk, 100) == MIZU_STEP_SHUTDOWN);
  assert(worker_parks(ctrl) == parks + 1);
  assert(strstr(mizu_pool_error(wk), "interrupted") != NULL);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok worker_run_interrupt");
}

/* A park hook that unwinds after the sleep leaves the announce dangling;
   the next step heals it (and would cost a pusher one failed CAS). */
static void test_park_hook_longjmp(void) {
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  wb.park = park_hook_longjmp;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);

  park_hook_calls = 0;
  if (setjmp(park_jmp) == 0) {
    mizu_pool_step(wk, 50);   /* parks; the hook abandons after the sleep */
    assert(0);                /* never returns */
  }
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* heals, then claims */
  collect_bytes(ctrl, &t, "x", 1);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok park_hook_longjmp");
}

/* Collect guards and waits: the sequence and role refuses, the vectored
   timeouts, the parked interrupt, the help-mode execute failure, and the
   release-after-cancel totality. */
static void test_collect_more(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });

  /* ready_wait's array validation */
  assert(mizu_pool_ready_wait(ctrl, NULL, 1, 0) == MIZU_ERR);
  assert(strstr(mizu_pool_error(ctrl), "slot indices") != NULL);

  /* a second collect on the same handle, once its slot has wrapped to a
     new incarnation (nine submits on eight slots): the sequence check
     refuses */
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  void *obj = NULL;
  size_t idx = 9, err = 9, consumed = 9;
  void *vals[2] = { NULL, NULL };
  mizu_task tw[8];
  for (int i = 0; i < 8; i++) tw[i] = submit_bytes(ctrl, "y", 1);
  assert(mizu_pool_collect(ctrl, &t, &obj, 0) == MIZU_ERR);
  assert(strstr(mizu_pool_error(ctrl), "already collected") != NULL);

  /* the vectored forms: not a submitter's handle; a stale handle in the
     array fails the resolve the same way */
  assert(mizu_pool_collect_any(wk, &tw[7], 1, &idx, &obj, 0) == MIZU_ERR);
  mizu_task ts2[2] = { tw[7], t };   /* tw[7] reincarnated t's slot */
  assert(mizu_pool_collect_any(ctrl, ts2, 2, &idx, &obj, 0) == MIZU_ERR);
  assert(strstr(mizu_pool_error(ctrl), "already collected") != NULL);
  assert(mizu_pool_collect_all(ctrl, ts2, 2, vals, &err, &consumed, 0) ==
         MIZU_ERR);
  assert(strstr(mizu_pool_error(ctrl), "already collected") != NULL);
  for (int i = 0; i < 8; i++) {
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
    collect_bytes(ctrl, &tw[i], "y", 1);
  }

  /* a sub-spin-budget deadline expires inside the spin: the park call
     site itself refuses */
  mizu_task t3 = submit_bytes(ctrl, "z", 1);
  assert(mizu_pool_collect_any(ctrl, &t3, 1, &idx, &obj, 0.001) ==
         MIZU_TIMEOUT);
  assert(mizu_pool_collect_all(ctrl, &t3, 1, vals, &err, &consumed,
                               0.001) == MIZU_TIMEOUT);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t3, "z", 1);

  /* cancel, then the finalizer release: CANCEL is not ours to free */
  mizu_task t4 = submit_bytes(ctrl, "c", 1);
  assert(mizu_pool_cancel(ctrl, &t4) == 1);
  assert(mizu_pool_task_release(ctrl, &t4) == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* pop frees it */
  assert(mizu_pool_task_state(ctrl, &t4) == MIZU_RS_FREE);
  pool_end();

  /* the check hook abandons a parked vectored wait */
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  b.check = intr_check;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  mizu_task t5 = submit_bytes(ctrl, "p", 1);
  intr_armed = 1;
  assert(mizu_pool_collect_any(ctrl, &t5, 1, &idx, &obj, -1) == MIZU_ERR);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_INTERRUPTED);
  intr_armed = 1;
  assert(mizu_pool_collect_all(ctrl, &t5, 1, vals, &err, &consumed, -1) ==
         MIZU_ERR);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_INTERRUPTED);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t5, "p", 1);
  pool_end();

  /* a help-mode execute that fails takes the wait down with it: the
     awaited task is stranded on the collector, the peer's deque feeds
     the steal */
  for (int form = 0; form < 2; form++) {
    pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
    mizu_bytes b2 = { (void *) "n", 1 };
    mizu_task n1, n2;
    assert(mizu_pool_submit(wk2, &b2, &n1, 0) == MIZU_OK);   /* wk2's deque */
    assert(mizu_pool_submit(wk, &b2, &n2, 0) == MIZU_OK);    /* wk's deque */
    exec_mode = EXEC_STRAND;
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* claims n2, strands */
    exec_mode = EXEC_INFRA_FAIL;   /* the help's execute is an infrastructure failure */
    if (form == 0)
      assert(mizu_pool_collect_any(wk, &n2, 1, &idx, &obj, 1000) ==
             MIZU_ERR);
    else
      assert(mizu_pool_collect_all(wk, &n2, 1, vals, &err, &consumed,
                                   1000) == MIZU_ERR);
    exec_mode = EXEC_ECHO;
    pool_end();
  }
  puts("ok collect_more");
}

/* The ERR-publish edges: the inline envelope past the slot budget, the
   tiered envelope's stage failure, and the cancelled-mid-exec lost
   publish. */
static void test_publish_edge(void) {
  mizu_binding fb, fwb;
  make_binding(&fb, 0);
  make_binding(&fwb, 1);
  fwb.stage = maybe_fail_stage;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &fb) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &fwb) == MIZU_OK);
  exec_mode = EXEC_ERR_PAST_INLINE;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  assert(strstr(mizu_pool_error(wk), "exec_fn failed") != NULL);
  exec_mode = EXEC_ERR_TIERED_STAGE_FAIL;
  stage_fail = 1;
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_SHUTDOWN);
  stage_fail = 0;
  exec_mode = EXEC_ECHO;
  /* the stranded claims fail DIED at the leave */
  assert(mizu_pool_leave(wk) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_ERR);
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_ERR);
  pool_end();

  zc_pool_pair(1, (mizu_pool_opts) { .max_submitters = 1, .result_slots = 8 });
  zc_mode = ZC_CANCEL_LOST;   /* cancelled mid-exec, then the lost publish discards */
  cur_task = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  zc_mode = ZC_ECHO;
  assert(mizu_pool_task_state(ctrl, &cur_task) == MIZU_RS_FREE);
  obj = NULL;
  assert(mizu_pool_collect(ctrl, &cur_task, &obj, 0) == MIZU_ERR);
  assert(strstr(mizu_pool_error(ctrl), "already collected") != NULL);
  pool_end();
  puts("ok publish_edge");
}

/* The pool RAWSPILL tier: a past-inline raw payload stages as a named
   region both ways — the task arg read off the region at exec, the
   result read through the bytes binding's pool RAWSPILL branch. */
static int raw_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                     uint32_t inline_max, mizu_handle *h, void *ctx) {
  (void) ctx;
  mizu_bytes *b = obj;
  void *dst =
    mizu_stage_raw(h, b->len, MIZU_TYPE_RAW, hdr, payload, inline_max);
  if (dst == NULL) return 1;
  memcpy(dst, b->data, b->len);
  return 0;
}

static void test_rawspill_pool(void) {
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  b.stage = raw_stage;
  wb.stage = raw_stage;
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 2;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk2, token, 1, &wb) == MIZU_OK);

  unsigned char buf[4096];
  for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (unsigned char) i;
  mizu_bytes rb = { buf, sizeof buf };   /* past inline, below the zc gate */
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &rb, &t, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, buf, sizeof buf);

  /* the corrupt-entry guards: a torn rs_index never claims — ring,
     deque, and steal alike */
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  unsigned char *base = mizu_shm_addr(shm);
  mizu_pool_hdr h;
  memcpy(&h, base, sizeof(h));
  size_t rings_off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE;
  size_t ring_bytes = MIZU_INJ_META_SIZE + (size_t) h.inj_cap * h.slot;
  size_t deques_off = rings_off +
    (size_t) h.max_submitters * ring_bytes;
  const uint32_t bad_idx = 0xFFFFFFFFu;

  mizu_task c1 = submit_bytes(ctrl, "x", 1);
  (void) c1;
  int64_t head;
  memcpy(&head, base + rings_off + MIZU_INJ_HEAD_OFF, 8);
  unsigned char *e0 = base + rings_off + MIZU_INJ_META_SIZE +
    (uint64_t) head % h.inj_cap * h.slot;
  memcpy(e0 + offsetof(mizu_entry_hdr, rs_index), &bad_idx, sizeof(bad_idx));
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);   /* skips, head held */
  assert(strstr(mizu_pool_error(wk), "corrupt pool entry") != NULL);

  /* a torn frame header: the claim's copy falls back to a full slot —
     an INLINE entry past the budget, an unknown kind, a RAWSPILL name
     past the wire cap — the same guard still catches it */
  uint32_t kind = MIZU_KIND_INLINE, badlen = 0xFFFFu;
  memcpy(e0 + offsetof(mizu_entry_hdr, ph) + offsetof(mizu_slot_hdr, kind),
         &kind, sizeof(kind));
  memcpy(e0 + offsetof(mizu_entry_hdr, ph) + offsetof(mizu_slot_hdr, len),
         &badlen, sizeof(badlen));
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  kind = 99;
  memcpy(e0 + offsetof(mizu_entry_hdr, ph) + offsetof(mizu_slot_hdr, kind),
         &kind, sizeof(kind));
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  kind = MIZU_KIND_RAWSPILL;
  uint64_t badaux = 255ull << 8;
  memcpy(e0 + offsetof(mizu_entry_hdr, ph) + offsetof(mizu_slot_hdr, kind),
         &kind, sizeof(kind));
  memcpy(e0 + offsetof(mizu_entry_hdr, ph) + offsetof(mizu_slot_hdr, aux),
         &badaux, sizeof(badaux));
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  assert(strstr(mizu_pool_error(wk), "corrupt pool entry") != NULL);

  mizu_bytes nb = { (void *) "n", 1 };
  mizu_task n1;
  assert(mizu_pool_submit(wk, &nb, &n1, 0) == MIZU_OK);   /* wk's deque */
  memcpy(base + deques_off + offsetof(mizu_entry_hdr, rs_index), &bad_idx,
         sizeof(bad_idx));
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);   /* the pop refuses */
  assert(strstr(mizu_pool_error(wk), "corrupt pool entry") != NULL);

  mizu_task n2;
  assert(mizu_pool_submit(wk2, &nb, &n2, 0) == MIZU_OK);   /* wk2's deque */
  memcpy(base + deques_off + (size_t) h.deque_cap * h.slot +
           offsetof(mizu_entry_hdr, rs_index),
         &bad_idx, sizeof(bad_idx));
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);   /* the steal aborts */
  assert(strstr(mizu_pool_error(wk), "corrupt pool entry") != NULL);

  mizu_shm_close(shm, 0);
  mizu_pool_destroy(wk2);
  wk2 = NULL;
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok rawspill_pool");
}

/* Reaper paths: the orphaned deque's waiter unparks, the REAPING re-run
   and the CLAIMING conclusion from the stop sweep, and the sweep's
   submitter reap of published-but-uncollected results. */
static void test_reap_paths(void) {
  /* a worker dies with a queued deque: the collect's backstop probe
     reaps it — the orphan walk unparks the entry's waiter */
  pool_pair(1, (mizu_pool_opts) { .max_workers = 2 });
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_deque_pull(wk, 1) == 1);   /* queued on wk's deque */
  mizu_pool_destroy(wk);
  wk = NULL;
  void *obj = NULL;
  /* 250 ms: the backstop probe reaps on the first park expiry, then the
     wait times out as nothing ever publishes */
  assert(mizu_pool_collect(ctrl, &t, &obj, 250) == MIZU_TIMEOUT);
  /* the orphaned entry steals back onto a fresh worker */
  mizu_binding wb;
  make_binding(&wb, 1);
  assert(mizu_pool_worker_join(&wk2, token, 1, &wb) == MIZU_OK);
  mizu_step_result sr = mizu_pool_step(wk2, 0);
  if (sr != MIZU_STEP_TASK)
    fprintf(stderr, "reap_paths: step %d err %s\n", sr,
            mizu_pool_error(wk2));
  assert(sr == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  pool_end();

  /* a leaver's REAPING slot re-runs the reap from the stop sweep */
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  mizu_bytes b = { (void *) "q", 1 };
  mizu_task tq1, tq2;
  assert(mizu_pool_submit(wk, &b, &tq1, 0) == MIZU_OK);   /* wk's deque */
  assert(mizu_pool_submit(wk, &b, &tq2, 0) == MIZU_OK);
  assert(mizu_pool_leave(wk) == MIZU_OK);   /* REAPING, deque queued */
  mizu_pool_destroy(wk);
  wk = NULL;
  exec_calls = 0;
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_TASK);   /* steals one orphan */
  assert(exec_calls == 1);
  /* one remains: the sweep re-runs the reap on the REAPING slot (wk2
     never exits, so the wait expires first) */
  assert(mizu_pool_stop(ctrl, 30) == MIZU_TIMEOUT);
  assert(mizu_pool_leave(wk2) == MIZU_OK);
  mizu_pool_destroy(wk2);
  wk2 = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;

  /* the CLAIMING conclusion: a slot that died between its lock acquire
     and going LIVE frees outright */
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_pool_destroy(wk);
  wk = NULL;
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  mizu_wk_slot *w0 = (mizu_wk_slot *) ((unsigned char *) mizu_shm_addr(shm) +
                                       128);
  atomic_store(&w0->status, MIZU_WK_CLAIMING);
  mizu_shm_close(shm, 0);
  mizu_pool *x = NULL;
  assert(mizu_pool_worker_join(&x, token, 0, &wb) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "not free") != NULL);
  assert(mizu_pool_stop(ctrl, 30) == MIZU_TIMEOUT);   /* sweep concludes */
  mizu_pool_destroy(ctrl);
  ctrl = NULL;

  /* the submitter reap: a PENDING task outstanding keeps the slot LIVE
     past the destroy; the worker's claim consuming the cancelled entry
     probes and reaps — freeing the uncollected OK result (dropping the
     producing worker's keeper) and cancelling the pending one */
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2 });
  mizu_binding sb;
  make_binding(&sb, 0);
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);
  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 31u);
  mizu_task t2 = submit_bytes(sub, big, n);
  (void) t2;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* OK, kept, uncollected */
  mizu_task t4 = submit_bytes(sub, "doomed", 6);
  assert(mizu_pool_cancel(sub, &t4) == 1);
  mizu_task t3 = submit_bytes(sub, "pending", 7);   /* holds the slot LIVE */
  (void) t3;
  mizu_pool_destroy(sub);   /* dead: the slot stays LIVE past it */
  sub = NULL;
  exec_calls = 0;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* skips, probes, reaps */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* the cancelled one */
  assert(exec_calls == 0);
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_stop(ctrl, 1000) == MIZU_OK);
  free(big);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok reap_paths");
}


/* The announced-but-not-yet-parked wake: a pusher finding a worker in
   WPK_IDLE unparks it (the epoch bump turns its upcoming sleep into an
   immediate return). Wire state set up directly — the window is a race
   no single-threaded sequence can schedule. */
static void test_unpark_idle(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  unsigned char *base = mizu_shm_addr(shm);
  mizu_wk_slot *w0 = (mizu_wk_slot *) (base + 128);
  mizu_pool_hdr h;
  memcpy(&h, base, sizeof(h));
  size_t ctrl_off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE +
    (size_t) h.max_submitters *
      (MIZU_INJ_META_SIZE + (size_t) h.inj_cap * h.slot) +
    (size_t) h.max_workers * ((size_t) h.deque_cap * h.slot) +
    (size_t) h.result_slots * h.slot;
  _Atomic uint64_t *parked =
    (_Atomic uint64_t *) (base + ctrl_off + MIZU_CTRL_PARKED_OFF);

  /* announce as the worker would mid-transition: IDLE + the mask bit */
  atomic_store(&w0->park_state, MIZU_WPK_IDLE);
  uint32_t epoch_before = atomic_load(&w0->park_epoch);
  atomic_fetch_or(parked, 1ull);
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(atomic_load(&w0->park_epoch) > epoch_before);
  /* restore: the step must see a clean, running slot */
  atomic_fetch_and(parked, ~1ull);
  atomic_store(&w0->park_state, MIZU_WPK_RUNNING);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);

  /* the same mask poke with RUNNING: mid-transition, no unpark, no
     doorbell — the task still claims on the step's own scan */
  atomic_store(&w0->park_state, MIZU_WPK_RUNNING);
  epoch_before = atomic_load(&w0->park_epoch);
  atomic_fetch_or(parked, 1ull);
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  assert(atomic_load(&w0->park_epoch) == epoch_before);
  atomic_fetch_and(parked, ~1ull);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, "y", 1);
  mizu_shm_close(shm, 0);
  pool_end();
  puts("ok unpark_idle");
}

/* A sticky WAKING — the state a pusher dying between the park_state CAS
   and the unpark leaves — must not wedge the worker: the next pusher
   completes the wake. */
static void test_unpark_waking(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  unsigned char *base = mizu_shm_addr(shm);
  mizu_wk_slot *w0 = (mizu_wk_slot *) (base + 128);
  mizu_pool_hdr h;
  memcpy(&h, base, sizeof(h));
  size_t ctrl_off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE +
    (size_t) h.max_submitters *
      (MIZU_INJ_META_SIZE + (size_t) h.inj_cap * h.slot) +
    (size_t) h.max_workers * ((size_t) h.deque_cap * h.slot) +
    (size_t) h.result_slots * h.slot;
  _Atomic uint64_t *parked =
    (_Atomic uint64_t *) (base + ctrl_off + MIZU_CTRL_PARKED_OFF);

  atomic_store(&w0->park_state, MIZU_WPK_WAKING);
  uint32_t epoch_before = atomic_load(&w0->park_epoch);
  atomic_fetch_or(parked, 1ull);
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(atomic_load(&w0->park_epoch) > epoch_before);
  atomic_fetch_and(parked, ~1ull);
  atomic_store(&w0->park_state, MIZU_WPK_RUNNING);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "x", 1);
  mizu_shm_close(shm, 0);
  pool_end();
  puts("ok unpark_waking");
}

/* owner_dead gates: every verb past the verdict fails STOPPED after an
   orphan-teardown attempt — refused here, because the join handle's
   liveness fd is a fresh open file description: the in-process owner
   still holds its lock, so no shutdown, no cancel sweep, and the
   collect loops just wait out the deadline. The verdict itself is
   poked through the public signals word: the cross-process delivery
   (watch -> flag) is the reap tier's. */
static void test_owner_dead_gates(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_binding b0;
  make_binding(&b0, 0);
  assert(mizu_pool_attach(&sub, token, &b0) == MIZU_OK);
  mizu_task t = submit_bytes(sub, "x", 1);   /* an outstanding task for
                                                the collect loops */

  mizu_pool_sig *sig = mizu_pool_signals(sub);
  assert(sig != NULL);
  *sig->owner_dead = 1;

  mizu_bytes b = { (void *) "x", 1 };
  mizu_task t2;
  assert(mizu_pool_submit(sub, &b, &t2, 5000) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(sub), "pool stopped or owner dead") == 0);
  void *objs[1] = { &b };
  mizu_task bt[1];
  size_t ndone = 9;
  assert(mizu_pool_submit_batch(sub, objs, 1, bt, &ndone, 5000) ==
         MIZU_ERR);

  void *obj = NULL;
  assert(mizu_pool_collect(sub, &t, &obj, 50) == MIZU_TIMEOUT);
  size_t idx = 9;
  assert(mizu_pool_collect_any(sub, &t, 1, &idx, &obj, 50) ==
         MIZU_TIMEOUT);
  void *vals[1];
  size_t err_i = 9, used = 9;
  assert(mizu_pool_collect_all(sub, &t, 1, vals, &err_i, &used, 50) ==
         MIZU_TIMEOUT);
  *sig->owner_dead = 0;
  free(sig);

  /* the worker's run loop takes the same verdict to OWNER_GONE */
  mizu_pool_sig *wsig = mizu_pool_signals(wk);
  assert(wsig != NULL);
  *wsig->owner_dead = 1;
  assert(mizu_pool_worker_run(wk) == MIZU_EXIT_OWNER_GONE);
  *wsig->owner_dead = 0;
  free(wsig);

  pool_end();
  puts("ok owner_dead_gates");
}

#ifndef _WIN32
/* A blocked injection-space wait wakes into the verdict. The poke is
   gated on the dump's full_waiter bit: announced means the wait loop's
   owner check fires — not the submit gate's (which runs first at
   entry). The join handle again (its fd keeps the teardown refused). */
static void *rf_submit_main(void *arg) {
  (void) arg;
  mizu_bytes b = { (void *) "x", 1 };
  mizu_task t;
  return (void *) (intptr_t) mizu_pool_submit(sub, &b, &t, 5000);
}

static void test_owner_dead_ring_full(void) {
  pool_pair(1, (mizu_pool_opts) { .max_submitters = 2, .injection_cap = 8 });
  mizu_binding b0;
  make_binding(&b0, 0);
  assert(mizu_pool_attach(&sub, token, &b0) == MIZU_OK);
  for (int i = 0; i < 8; i++) (void) submit_bytes(sub, "x", 1);

  pthread_t th;
  assert(pthread_create(&th, NULL, rf_submit_main, NULL) == 0);
  mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  int announced = 0;
  MIZU_SPIN_WAIT((mizu_pool_dump_get(ctrl, &d) == MIZU_OK &&
                  d.submitters[1].full_waiter == 1),
                 mizu_now() + 5, MIZU_SPIN_CLOCK_EVERY_LIGHT, announced);
  assert(announced);

  mizu_pool_sig *sig = mizu_pool_signals(sub);
  assert(sig != NULL);
  *sig->owner_dead = 1;
  intptr_t st = MIZU_OK;
  assert(pthread_join(th, (void **) &st) == 0);
  assert((mizu_status) st == MIZU_ERR);
  *sig->owner_dead = 0;
  free(sig);

  pool_end();
  puts("ok owner_dead_ring_full");
}
#endif

/* The control block's parked-workers word, worker slot 0 and the result
   slot array, through a fresh writable mapping (the fields are plain
   shared memory). */
static mizu_shm *ctrl_words(_Atomic uint64_t **parked, mizu_wk_slot **w0,
                            unsigned char **results, uint32_t *slot) {
  char name[80];
  int nl = snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
  assert(nl > 0 && (size_t) nl < sizeof(name));
  mizu_shm *shm = NULL;
  assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
  unsigned char *base = mizu_shm_addr(shm);
  mizu_pool_hdr h;
  memcpy(&h, base, sizeof(h));
  size_t rs_off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE +
    (size_t) h.max_submitters *
      (MIZU_INJ_META_SIZE + (size_t) h.inj_cap * h.slot) +
    (size_t) h.max_workers * ((size_t) h.deque_cap * h.slot);
  size_t ctrl_off = rs_off + (size_t) h.result_slots * h.slot;
  *parked = (_Atomic uint64_t *) (base + ctrl_off + MIZU_CTRL_PARKED_OFF);
  *w0 = (mizu_wk_slot *) (base + 128);
  if (results != NULL) *results = base + rs_off;
  if (slot != NULL) *slot = h.slot;
  return shm;
}

#if !defined(_WIN32)
static void *worker_run_main(void *arg) {
  mizu_worker_exit *ex = arg;
  *ex = mizu_pool_worker_run(wk2);
  if (*ex == MIZU_EXIT_SHUTDOWN && mizu_pool_leave(wk2) != MIZU_OK)
    *ex = MIZU_EXIT_ERROR;
  return NULL;
}
#endif

/* A worker that dies while parked (its announce bit set, park_state
   PARKED) must not absorb the wakes that follow: the reap clears both,
   so a submit's unpark reaches the live worker. Before the fix the
   corpse's PARKED -> WAKING CAS "delivered" every wake its rotation
   reached, and the task sat unclaimed for the live worker's nominal
   park. The reap runs off wk2's thief backstop, the orphaned nested
   entry its trigger. */
static void test_parked_death(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  mizu_bytes q = { (void *) "q", 1 };
  mizu_task tq;
  assert(mizu_pool_submit(wk, &q, &tq, 0) == MIZU_OK);   /* wk's own deque */
  _Atomic uint64_t *parked;
  mizu_wk_slot *w0;
  mizu_shm *shm = ctrl_words(&parked, &w0, NULL, NULL);
  /* the queued entry is corrupted so wk2's steals fail into the streak
     probe (test_probe_streak's trigger) */
  mizu_entry_hdr *eh =
    (mizu_entry_hdr *) ((unsigned char *) mizu_shm_addr(shm) +
                        w0->deque_buf_off);
  eh->rs_index = UINT32_MAX;
  atomic_store(&w0->park_state, MIZU_WPK_PARKED);
  atomic_fetch_or(parked, 1ull);
  mizu_pool_destroy(wk);   /* no leave: a crash while parked */
  wk = NULL;
  for (int i = 0; i < MIZU_PROBE_STREAK + 1; i++)
    assert(mizu_pool_step(wk2, 0) == MIZU_STEP_IDLE);   /* the probe fires */
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[0] == MIZU_WK_REAPING ||
         ps.worker_state[0] == MIZU_WK_FREE);
  assert((atomic_load(parked) & 1ull) == 0);
  assert(atomic_load(&w0->park_state) == MIZU_WPK_RUNNING);
  /* drain the corpse's deque (the corrupt entry is unstealable, and a
     visible orphan keeps wk2 from parking), then let the observation
     free the slot */
  atomic_store(&w0->deque_top, atomic_load(&w0->deque_bottom));
  assert(mizu_pool_step(wk2, 0) == MIZU_STEP_IDLE);
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[0] == MIZU_WK_FREE);
#if !defined(_WIN32)
  /* the live worker parks for real; every submit must wake it */
  pthread_t th;
  mizu_worker_exit ex = MIZU_EXIT_ERROR;
  assert(pthread_create(&th, NULL, worker_run_main, &ex) == 0);
  int parked1 = 0;
  MIZU_SPIN_WAIT((atomic_load(parked) & 2ull) != 0, mizu_now() + 5,
                 MIZU_SPIN_CLOCK_EVERY_LIGHT, parked1);
  assert(parked1);
  for (int round = 0; round < 4; round++) {
    mizu_task t = submit_bytes(ctrl, "hi", 2);
    collect_bytes(ctrl, &t, "hi", 2);   /* 1 s bound: an absorbed wake fails */
  }
  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(pthread_join(th, NULL) == 0);
  assert(ex == MIZU_EXIT_SHUTDOWN);
  mizu_pool_destroy(wk2);
  wk2 = NULL;
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
#else
  pool_end();
#endif
  mizu_shm_close(shm, 0);
  puts("ok parked_death");
}

/* A dead loser's announce must not fail a live claimant's task: wk2
   "announced" entry X (poked in_flight_rs/_seq) and died; wk holds the
   claim (worker_slot 0, stranded mid-exec). The reap of wk2 skips X —
   a false DIED would let the collector free the slot under the live
   executor, whose publish then lands in the next incarnation. */
static void test_false_died_guard(void) {
  pool_pair(2, (mizu_pool_opts) { .max_workers = 2 });
  exec_mode = EXEC_STRAND;   /* claim, never publish: X stays PENDING, claimed by wk */
  mizu_task x = submit_bytes(ctrl, "x", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  _Atomic uint64_t *parked;
  mizu_wk_slot *w0;
  unsigned char *results;
  uint32_t slot_bytes;
  mizu_shm *shm = ctrl_words(&parked, &w0, &results, &slot_bytes);
  mizu_wk_slot *w1 = w0 + 1;
  mizu_rs_hdr *rs = (mizu_rs_hdr *)
    (results + (size_t) mizu_task_rs_index(&x) * slot_bytes);
  assert(mizu_rs_wk(atomic_load(&rs->state)) == 0);
  atomic_store(&w1->in_flight_rs, (int32_t) mizu_task_rs_index(&x));
  atomic_store(&w1->in_flight_seq, mizu_rs_seq(atomic_load(&rs->state)));
  /* wk2 "dies" with the stale announce; wk's thief backstop reaps it off
     an orphaned nested entry */
  mizu_bytes q = { (void *) "q", 1 };
  mizu_task tq;
  assert(mizu_pool_submit(wk2, &q, &tq, 0) == MIZU_OK);
  mizu_entry_hdr *eh =
    (mizu_entry_hdr *) ((unsigned char *) mizu_shm_addr(shm) +
                        w1->deque_buf_off);
  eh->rs_index = UINT32_MAX;   /* steals fail into the streak probe */
  mizu_pool_destroy(wk2);
  wk2 = NULL;
  for (int i = 0; i < MIZU_PROBE_STREAK + 1; i++)
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_IDLE);
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.worker_state[1] != MIZU_WK_LIVE);
  assert(mizu_pool_task_state(ctrl, &x) == MIZU_RS_RUNNING);   /* untouched */
  /* wk's own leave fails its claim as DIED */
  assert(mizu_pool_leave(wk) == MIZU_OK);
  assert(mizu_pool_task_state(ctrl, &x) == MIZU_RS_DIED);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &x, &obj, 0) == MIZU_ERR);
  mizu_pool_destroy(wk);
  wk = NULL;
  mizu_shm_close(shm, 0);
  pool_end();
  puts("ok false_died_guard");
}

/* MIZU_BINDING_SPLIT_WAITER: the collect family never touches the free
   list — the task keeper of a spilled payload stays until the producing
   thread's next submit drains the pending mask (the stage then pops the
   surrendered region: fl.hits moves). Without the flag the release runs
   at the collect (test_spill). mizu_pool_task_release hands over the
   same way on every handle. An unknown flag bit fails create. */
static void test_split_waiter(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  mizu_binding b, wb;
  make_binding(&b, 0);
  b.flags = 4u;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "unknown binding flags") != NULL);
  b.flags = MIZU_BINDING_SPLIT_WAITER;
  make_binding(&wb, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  wk2 = NULL;
  sub = NULL;

  size_t n = 100 * 1024;
  unsigned char *big = malloc(n);
  for (size_t i = 0; i < n; i++) big[i] = (unsigned char) (i * 31u);
  mizu_handle *h = mizu_handle_of(ctrl);

  mizu_task t = submit_bytes(ctrl, big, n);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, big, n);
  assert(h->fl.n == 0);              /* deferred: nothing surrendered yet */
  uint64_t hits = h->fl.hits;
  mizu_task t2 = submit_bytes(ctrl, big, n);   /* the drain, then the pop */
  assert(h->fl.hits == hits + 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, big, n);

  /* task_release: flagged from any thread, released at the next submit */
  mizu_task t3 = submit_bytes(ctrl, big, n);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_task_release(ctrl, &t3) == 0);
  assert(h->fl.n == 0);
  hits = h->fl.hits;
  mizu_task t4 = submit_bytes(ctrl, big, n);
  assert(h->fl.hits == hits + 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t4, big, n);
  free(big);
  pool_end();
  puts("ok split_waiter");
}

/* The split hand-off of a zc task keeper: the deferred release runs at
   the producing thread's next submit, rekeying the loan to the executing
   worker, so a worker death force-reclaims only what its own views still
   pin. */
static void test_split_waiter_zc(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 8;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  mizu_binding b, wb;
  make_zc_binding(&b, 0);
  b.flags = MIZU_BINDING_SPLIT_WAITER;
  make_zc_binding(&wb, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  wk2 = NULL;
  sub = NULL;

  static unsigned char big[1000];
  memset(big, 0x5A, sizeof big);
  mizu_bytes arg = { big, sizeof big };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &arg, &t, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  mizu_shm *region = zc_last;
  mizu_zc_ref(region);                    /* the worker's live view wrap */
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 1000) == MIZU_OK);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  uint32_t fl, led;
  spill_info(ctrl, &fl, &led);
  assert(fl == 0 && led == 0);            /* deferred: the loan stands */
  assert(mizu_zc_refcount(region) == 2);

  mizu_task t2;
  assert(mizu_pool_submit(ctrl, &arg, &t2, 1000) == MIZU_OK);   /* drains */
  spill_info(ctrl, &fl, &led);
  assert(led == 1);   /* released: lent against worker 0's held view */
  assert(mizu_zc_refcount(region) == 1);

  mizu_zc_unref(region);                  /* the view lets go */
  mizu_task t3;
  assert(mizu_pool_submit(ctrl, &arg, &t3, 1000) == MIZU_OK);
  assert(zc_last == region);   /* the sweep reclaimed it for t3's stage */

  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  obj = NULL;
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 3 &&
         memcmp(((mizu_bytes *) obj)->data, "ack", 3) == 0);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  obj = NULL;
  assert(mizu_pool_collect(ctrl, &t3, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 3 &&
         memcmp(((mizu_bytes *) obj)->data, "ack", 3) == 0);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  pool_end();
  puts("ok split_waiter_zc");
}

// The pin binding: bytes plus a drop-counted pin on each task stage ------------------

static int keep_pin;
static int keep_on;   /* off while the pinning handle stages a result */

static void keep_drop(void *ctx, void *pin) {
  (void) ctx;
  assert(pin == &keep_pin);
  keep_drops++;
}

static int keep_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                      uint32_t inline_max, mizu_handle *h, void *ctx) {
  int rc = bytesb.stage(obj, hdr, payload, inline_max, h, ctx);
  if (rc == 0 && keep_on) mizu_stage_pin(h, &keep_pin);
  return rc;
}

/* wk_pins: the worker pins its nested tasks, not the controller its own. */
static void keep_pool_pair(uint32_t flags, int wk_pins,
                           mizu_pool_opts overrides) {
  mizu_pool_opts opts = pool_opts(overrides);
  mizu_binding b, wb;
  make_binding(&b, 0);
  make_binding(&wb, 1);
  mizu_binding *pinned = wk_pins ? &wb : &b;
  pinned->stage = keep_stage;
  pinned->drop = keep_drop;
  b.flags = flags;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  wk2 = NULL;
  sub = NULL;
  keep_drops = 0;
  keep_on = !wk_pins;
}

static mizu_task release_race_task;

static void release_window_submit(mizu_pool *p) {
  mizu_pool_release_test_hook = NULL;
  release_race_task = submit_bytes(p, "r", 1);
}

static void release_window_case(int32_t st, uint32_t flags, int use_release) {
  keep_pool_pair(flags, 0, (mizu_pool_opts) {
    .max_submitters = 1, .result_slots = 3
  });
  if (st == MIZU_RS_DIED) exec_mode = EXEC_STRAND;
  if (st == MIZU_RS_LOST) exec_mode = EXEC_LOST;
  mizu_task t = submit_bytes(ctrl, "x", 1);
  assert(mizu_task_rs_index(&t) == 0);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  if (st == MIZU_RS_DIED) {
    mizu_pool_destroy(wk);
    wk = NULL;
  } else {
    assert(mizu_pool_task_state(ctrl, &t) == st);
  }

  mizu_pool_release_test_hook = release_window_submit;
  if (use_release) {
    assert(st == MIZU_RS_OK);
    assert(mizu_pool_task_release(ctrl, &t) == 0);
  } else {
    void *obj = NULL;
    mizu_status rc = mizu_pool_collect(ctrl, &t, &obj, 1000);
    if (st == MIZU_RS_OK) {
      assert(rc == MIZU_OK);
      mizu_bytes *b = obj;
      assert(b->len == 1 && memcmp(b->data, "x", 1) == 0);
      mizu_bytes_free(b);
    } else {
      const char *expected = st == MIZU_RS_DIED ?
        "worker died while executing this task" :
        "task lost: payload region vanished";
      assert(rc == MIZU_ERR && obj == NULL);
      assert(strcmp(mizu_pool_error(ctrl), expected) == 0);
    }
  }
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_FREE);
  assert(mizu_pool_release_test_hook == NULL);
  assert(mizu_task_rs_index(&release_race_task) == 1);
  assert(mizu_pool_task_state(ctrl, &release_race_task) == MIZU_RS_PENDING);
  assert(keep_drops == 0);

  mizu_task post = submit_bytes(ctrl, "p", 1);
  assert(mizu_task_rs_index(&post) == 2);
  assert(mizu_pool_task_state(ctrl, &release_race_task) == MIZU_RS_PENDING);
  assert(mizu_pool_task_state(ctrl, &post) == MIZU_RS_PENDING);
  assert(keep_drops == 1);
  pool_end();
}

static void test_release_window(void) {
  release_window_case(MIZU_RS_OK, MIZU_BINDING_SPLIT_WAITER, 0);
  release_window_case(MIZU_RS_DIED, MIZU_BINDING_SPLIT_WAITER, 0);
  release_window_case(MIZU_RS_LOST, MIZU_BINDING_SPLIT_WAITER, 0);
  release_window_case(MIZU_RS_OK, 0, 1);
  release_window_case(MIZU_RS_OK, MIZU_BINDING_SPLIT_WAITER, 1);
  puts("ok release_window");
}

#if !defined(_WIN32)
static void *cancel_main(void *arg) {
  *(int *) arg = mizu_pool_cancel(ctrl, &cur_task);
  return NULL;
}
#endif

/* A cancel that beat the claim releases at the next submit, the entry
   still queued; task_release's cancelling arm likewise. */
static void cancel_keeper_unclaimed(uint32_t flags, int threaded) {
  keep_pool_pair(flags, 0, (mizu_pool_opts) {0});
  cur_task = submit_bytes(ctrl, "a", 1);
  int won = 0;
  if (threaded) {
#if !defined(_WIN32)
    pthread_t th;
    assert(pthread_create(&th, NULL, cancel_main, &won) == 0);
    assert(pthread_join(th, NULL) == 0);
#endif
  } else {
    won = mizu_pool_cancel(ctrl, &cur_task);
  }
  assert(won == 1);
  assert(keep_drops == 0);
  mizu_task t2 = submit_bytes(ctrl, "b", 1);
  assert(mizu_pool_task_state(ctrl, &cur_task) == MIZU_RS_CANCEL);
  assert(keep_drops == 1);
  exec_calls = 0;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* consumes the cancel */
  assert(exec_calls == 0);
  assert(mizu_pool_task_state(ctrl, &cur_task) == MIZU_RS_FREE);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t2, "b", 1);

  /* t2's keeper is out by this submit under either waiter form */
  mizu_task t3 = submit_bytes(ctrl, "c", 1);
  assert(keep_drops == 2);
  assert(mizu_pool_task_release(ctrl, &t3) == 1);
  assert(keep_drops == 2);
  mizu_task t4 = submit_bytes(ctrl, "d", 1);
  assert(mizu_pool_task_state(ctrl, &t3) == MIZU_RS_CANCEL);
  assert(keep_drops == 3);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t4, "d", 1);
  pool_end();
}

/* A cancel that landed on the claim releases only after the worker frees
   the slot. */
static void cancel_keeper_claimed(uint32_t flags) {
  keep_pool_pair(flags, 0, (mizu_pool_opts) {0});
  exec_mode = EXEC_CANCEL_SELF_SUBMIT;
  mid_drops = -1;
  cur_task = submit_bytes(ctrl, "e", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  assert(mid_drops == 0);
  assert(mizu_pool_task_state(ctrl, &cur_task) == MIZU_RS_FREE);
  assert(keep_drops == 0);
  mizu_task t3 = submit_bytes(ctrl, "g", 1);
  assert(keep_drops == 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &mid_task, "f", 1);
  collect_bytes(ctrl, &t3, "g", 1);
  pool_end();
}

/* The drain gates on the slot's state alone: each flagged slot is staged
   as its next incarnation, one state each, through ctrl_words' mapping. */
static void cancel_keeper_stale(void) {
  keep_pool_pair(0, 0, (mizu_pool_opts) { .result_slots = 128 });
  _Atomic uint64_t *parked;
  mizu_wk_slot *w0;
  unsigned char *results;
  uint32_t slot_bytes;
  mizu_shm *shm = ctrl_words(&parked, &w0, &results, &slot_bytes);
  static const struct { int32_t wk, st; int released; } next[] = {
    { -1, MIZU_RS_PENDING, 0 }, { 0, MIZU_RS_RUNNING, 0 },
    { 0, MIZU_RS_OK, 0 },       { 0, MIZU_RS_ERR, 0 },
    { 0, MIZU_RS_DIED, 0 },     { 0, MIZU_RS_LOST, 0 },
    { 0, MIZU_RS_CANCEL, 0 },   { -1, MIZU_RS_CANCEL, 1 },
    { -1, MIZU_RS_FREE, 1 }
  };
  enum { N = sizeof(next) / sizeof(next[0]), CLAIMED = 6 };
  mizu_task t[N];
  mizu_rs_hdr *rs[N];
  uint64_t seq[N];
  int released = 0;
  for (int i = 0; i < N; i++) t[i] = submit_bytes(ctrl, "s", 1);
  for (int i = 0; i < N; i++) {   /* no submit, so no drain, between */
    assert(mizu_pool_cancel(ctrl, &t[i]) == 1);
    rs[i] = (mizu_rs_hdr *)
      (results + (size_t) mizu_task_rs_index(&t[i]) * slot_bytes);
    seq[i] = mizu_rs_seq(atomic_load(&rs[i]->state)) + 1;
    atomic_store(&rs[i]->state, mizu_rs_pack(seq[i], next[i].wk, next[i].st));
    released += next[i].released;
  }
  assert(next[CLAIMED].st == MIZU_RS_CANCEL && next[CLAIMED].wk >= 0);
  assert(keep_drops == 0);
  mizu_task d1 = submit_bytes(ctrl, "x", 1);
  assert(keep_drops == released);
  atomic_store(&rs[CLAIMED]->state, mizu_rs_pack(seq[CLAIMED], 0, MIZU_RS_FREE));
  mizu_task d2 = submit_bytes(ctrl, "y", 1);
  assert(keep_drops == released + 1);        /* the re-armed bit */
  mizu_task d3 = submit_bytes(ctrl, "z", 1);
  assert(keep_drops == released + 1);

  for (int i = 0; i < N; i++)
    atomic_store(&rs[i]->state, mizu_rs_pack(seq[i], -1, MIZU_RS_FREE));
  exec_calls = 0;
  for (int i = 0; i < N + 3; i++)            /* N zombie entries, then 3 */
    assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(exec_calls == 3);
  collect_bytes(ctrl, &d1, "x", 1);
  collect_bytes(ctrl, &d2, "y", 1);
  collect_bytes(ctrl, &d3, "z", 1);
  mizu_shm_close(shm, 0);
  pool_end();
}

/* A nested submit drains too. */
static void cancel_keeper_nested(void) {
  keep_pool_pair(0, 1, (mizu_pool_opts) {0});
  mizu_bytes b = { (void *) "n", 1 };
  mizu_task n1, n2;
  keep_on = 1;
  assert(mizu_pool_submit(wk, &b, &n1, 0) == MIZU_OK);
  assert(mizu_pool_cancel(wk, &n1) == 1);
  assert(keep_drops == 0);
  assert(mizu_pool_submit(wk, &b, &n2, 0) == MIZU_OK);
  keep_on = 0;
  assert(mizu_pool_task_state(wk, &n1) == MIZU_RS_CANCEL);
  assert(keep_drops == 1);
  exec_calls = 0;
  collect_bytes(wk, &n2, "n", 1);                    /* help runs n2 */
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* n1's entry: skipped */
  assert(exec_calls == 1);
  assert(mizu_pool_task_state(wk, &n1) == MIZU_RS_FREE);
  pool_end();
}

/* A zc region recycled under the cancelled entry that still names it: the
   entry is skipped unread, and the new task reads its own contents. */
static void cancel_keeper_zc(uint32_t flags) {
  mizu_pool_opts opts = pool_opts((mizu_pool_opts) {0});
  mizu_binding b, wb;
  make_zc_binding(&b, 0);
  b.flags = flags;
  make_zc_binding(&wb, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  wk2 = NULL;
  sub = NULL;

  static unsigned char old[1000], fresh[1000];
  memset(old, 0xA5, sizeof old);
  memset(fresh, 0x5A, sizeof fresh);
  mizu_bytes arg = { old, sizeof old };
  mizu_task t1, t2;
  assert(mizu_pool_submit(ctrl, &arg, &t1, 1000) == MIZU_OK);
  mizu_shm *region = zc_last;
  assert(mizu_pool_cancel(ctrl, &t1) == 1);
  uint32_t fl, led;
  spill_info(ctrl, &fl, &led);
  assert(fl == 0 && led == 0);
  arg.data = fresh;
  assert(mizu_pool_submit(ctrl, &arg, &t2, 1000) == MIZU_OK);
  assert(zc_last == region);
  assert(mizu_zc_refcount(region) == 1);

  zc_expect = 0x5A;
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);   /* t1's entry: skipped */
  assert(mizu_pool_task_state(ctrl, &t1) == MIZU_RS_FREE);
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_PENDING);
  assert(mizu_zc_refcount(region) == 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  zc_expect = -1;
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t2, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 3 &&
         memcmp(((mizu_bytes *) obj)->data, "ack", 3) == 0);
  free(((mizu_bytes *) obj)->data);
  free(obj);
  pool_end();
}

static void test_cancel_keeper(void) {
  static const uint32_t forms[] = { 0, MIZU_BINDING_SPLIT_WAITER };
  for (int i = 0; i < 2; i++) {
    cancel_keeper_unclaimed(forms[i], 0);
#if !defined(_WIN32)
    cancel_keeper_unclaimed(forms[i], 1);
#endif
    cancel_keeper_claimed(forms[i]);
    cancel_keeper_zc(forms[i]);
  }
  cancel_keeper_stale();
  cancel_keeper_nested();
  puts("ok cancel_keeper");
}

/* collect_all's wait probes a claimant that died mid-task and forces the
   drain: the stranded task fails DIED, and a second stranded slot keeps
   its sequence for the explicit task_release, which frees it and defers
   the dead worker's force. */
static void test_dead_claimant_release(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  exec_mode = EXEC_STRAND;
  mizu_task t1 = submit_bytes(ctrl, "x", 1);
  mizu_task t2 = submit_bytes(ctrl, "y", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  mizu_pool_destroy(wk);
  wk = NULL;

  void *vals[1] = { (void *) 1 };
  size_t err = 99, consumed = 99;
  assert(mizu_pool_collect_all(ctrl, &t1, 1, vals, &err, &consumed, 1000) ==
         MIZU_ERR);
  assert(err == 0 && consumed == 0 && vals[0] == NULL);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);

  /* the same verdict failed t2; the release frees the slot */
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_DIED);
  assert(mizu_pool_task_release(ctrl, &t2) == 0);
  assert(mizu_pool_task_state(ctrl, &t2) == MIZU_RS_FREE);
  pool_end();
  puts("ok dead_claimant_release");
}

#if !defined(_WIN32)
/* The split configuration under load: one thread submits spilled
   payloads and steps the worker, another collects every task in order.
   The two halves share the handle with no lock; the sanitizer legs
   (TSan) prove the free list is never touched from the collector. */
#define SPLIT_N 200
#define SPLIT_WINDOW 16
#define SPLIT_RS 64
#define SPLIT_SUBS 2
_Static_assert(SPLIT_WINDOW < SPLIT_RS / SPLIT_SUBS,
               "a starved collector cannot exhaust the submitter");
static mizu_task split_tasks[SPLIT_N];
static _Atomic int split_submitted = 0;
static _Atomic int split_collected = 0;
static unsigned char split_big[2048];

static void *split_collect_main(void *arg) {
  int *ok = arg;
  for (int i = 0; i < SPLIT_N; i++) {
    int ready = 0;
    MIZU_SPIN_WAIT(atomic_load(&split_submitted) > i, mizu_now() + 10,
                   MIZU_SPIN_CLOCK_EVERY_LIGHT, ready);
    if (!ready) return NULL;
    void *obj = NULL;
    if (mizu_pool_collect(ctrl, &split_tasks[i], &obj, 10000) != MIZU_OK)
      return NULL;
    mizu_bytes *b = obj;
    if (b->len != sizeof split_big ||
        memcmp(b->data, split_big, sizeof split_big) != 0)
      return NULL;
    mizu_bytes_free(b);
    atomic_fetch_add(&split_collected, 1);
  }
  *ok = 1;
  return NULL;
}

static void test_split_threads(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = SPLIT_SUBS;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = SPLIT_RS;
  opts.slot_size = 512;
  mizu_binding b, wb;
  make_binding(&b, 0);
  b.flags = MIZU_BINDING_SPLIT_WAITER;
  make_binding(&wb, 1);
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
  wk2 = NULL;
  sub = NULL;
  for (size_t i = 0; i < sizeof split_big; i++)
    split_big[i] = (unsigned char) (i * 7u);
  atomic_store(&split_submitted, 0);
  atomic_store(&split_collected, 0);
  int ok = 0;
  pthread_t th;
  assert(pthread_create(&th, NULL, split_collect_main, &ok) == 0);
  for (int i = 0; i < SPLIT_N; i++) {
    /* backpressure: stay within the window of the collector */
    int room = 0;
    MIZU_SPIN_WAIT(atomic_load(&split_collected) + SPLIT_WINDOW > i,
                   mizu_now() + 10, MIZU_SPIN_CLOCK_EVERY_LIGHT, room);
    assert(room);
    mizu_bytes tb = { split_big, sizeof split_big };
    assert(mizu_pool_submit(ctrl, &tb, &split_tasks[i], 10000) == MIZU_OK);
    atomic_fetch_add(&split_submitted, 1);
    assert(mizu_pool_step(wk, 1000) == MIZU_STEP_TASK);
  }
  assert(pthread_join(th, NULL) == 0);
  assert(ok == 1);
  pool_end();
  puts("ok split_threads");
}
#endif

#if !defined(_WIN32)
/* The error record is per thread: two threads failing verbs on one
   handle each read their own message (the shadow), a handle-free record
   on a thread leaves that thread's shadow alone, and a thread that never
   recorded on the handle reads the handle slot (the last writer). */
static _Atomic int shadow_stage = 0;
static int shadow_b_ok = 0;

static void *shadow_b_main(void *arg) {
  (void) arg;
  while (atomic_load(&shadow_stage) < 1) { }
  mizu_task junk = { 0 };
  void *v = NULL;
  assert(mizu_pool_collect_any(ctrl, &junk, 1, NULL, &v, 0) == MIZU_ERR);
  atomic_store(&shadow_stage, 2);
  while (atomic_load(&shadow_stage) < 3) { }
  shadow_b_ok = strcmp(mizu_pool_error(ctrl),
                       "expected an index out-param") == 0 &&
    mizu_pool_errcat(ctrl) == MIZU_ERRCAT_OTHER;
  return NULL;
}

static void test_error_shadow(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  atomic_store(&shadow_stage, 0);
  pthread_t th;
  assert(pthread_create(&th, NULL, shadow_b_main, NULL) == 0);
  mizu_task bad = mizu_task_make(1, 1u << 20);   /* rs_index out of range */
  void *v = NULL;
  assert(mizu_pool_collect(ctrl, &bad, &v, 0) == MIZU_ERR);
  atomic_store(&shadow_stage, 1);
  while (atomic_load(&shadow_stage) < 2) { }
  /* B's record is the handle slot's now; this thread reads its own */
  assert(strcmp(mizu_pool_error(ctrl), "invalid task handle") == 0);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_OTHER);
  atomic_store(&shadow_stage, 3);
  assert(pthread_join(th, NULL) == 0);
  assert(shadow_b_ok);
  /* a handle-free record is the other slot: this thread's shadow stands,
     and the handle-free message is untouched by handle records */
  mizu_shm *s = NULL;
  assert(mizu_shm_open(&s, "/mizu_nope") == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "invalid task handle") == 0);
  const char *free_msg = mizu_last_error_message();
  assert(mizu_pool_collect(ctrl, &bad, &v, 0) == MIZU_ERR);
  assert(mizu_last_error_message() == free_msg &&
         strstr(free_msg, "invalid task handle") == NULL);
  /* a fresh handle this thread never failed on reads its own slot */
  mizu_binding sb;
  make_binding(&sb, 0);
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);
  assert(strcmp(mizu_pool_error(sub), "") == 0);
  pool_end();
  puts("ok error_shadow");
}
#endif

/* The const snapshot getters record for the handle through the shadow:
   after a stop, mizu_pool_error answers "pool handle is closed" on the
   calling thread, and the thread slot carries it too. */
static void test_closed_getters(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  wk = NULL;
  assert(mizu_pool_stop(ctrl, 1000) == MIZU_OK);
  mizu_pool_info info = { .size = sizeof(mizu_pool_info) };
  mizu_pool_dump *d = malloc(sizeof *d);
  mizu_rs_row row;
  uint32_t n = 0;
  assert(mizu_pool_info_get(ctrl, &info) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "pool handle is closed") == 0);
  assert(mizu_pool_errcat(ctrl) == MIZU_ERRCAT_OTHER);
  assert(strcmp(mizu_last_error_message(), "pool handle is closed") == 0);
  assert(mizu_pool_dump_get(ctrl, d) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "pool handle is closed") == 0);
  assert(mizu_pool_tasks_get(ctrl, &row, 1, &n) == MIZU_ERR);
  assert(strcmp(mizu_pool_error(ctrl), "pool handle is closed") == 0);
  free(d);
  mizu_pool_destroy(ctrl);
  ctrl = NULL;
  puts("ok closed_getters");
}

/* The tagged state word: a claim, publish, cancel and collect are one CAS
   each on (sequence, claimant, state), so an entry bound to one
   incarnation can never touch the slot's next. The interleavings a
   reaper's false DIED can leave behind are staged directly on the word
   through ctrl_words' RW mapping. */
static void test_claim_incarnation(void) {
  pool_pair(1, (mizu_pool_opts) { .result_slots = 8 });
  _Atomic uint64_t *parked;
  mizu_wk_slot *w0;
  unsigned char *results;
  uint32_t slot_bytes;
  mizu_shm *shm = ctrl_words(&parked, &w0, &results, &slot_bytes);
  mizu_pool_info unstamped = { .size = 0 };   /* the caller's stamp */
  assert(mizu_pool_info_get(ctrl, &unstamped) == MIZU_ERR);
  mizu_pool_dump unstamped_dump = { .size = 0 };
  assert(mizu_pool_dump_get(ctrl, &unstamped_dump) == MIZU_ERR);

  /* a false DIED on the queued entry's incarnation (a dead loser's stale
     announce): the claim CAS reads DIED, takes the slot back, and the
     task runs and collects */
  mizu_task t = submit_bytes(ctrl, "a", 1);
  mizu_rs_hdr *rs = (mizu_rs_hdr *)
    (results + (size_t) mizu_task_rs_index(&t) * slot_bytes);
  uint64_t w = atomic_load(&rs->state);
  assert(mizu_rs_st(w) == MIZU_RS_PENDING && mizu_rs_wk(w) < 0);
  atomic_store(&rs->state, mizu_rs_pack(mizu_rs_seq(w), 1, MIZU_RS_DIED));
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_DIED);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_OK);
  w = atomic_load(&rs->state);
  assert(mizu_rs_wk(w) == 0);   /* the publisher's claim rides the word */
  /* and its pid the header word beside it (an in-process worker) */
  assert(atomic_load(&rs->claimant_pid) == (int64_t) mizu_self_pid());
  collect_bytes(ctrl, &t, "a", 1);
  w = atomic_load(&rs->state);
  assert(mizu_rs_st(w) == MIZU_RS_FREE && mizu_rs_wk(w) == 0);

  /* the verdict consumed first: the claim is dead work — the slot stays
     FREE at the same incarnation, nothing runs */
  t = submit_bytes(ctrl, "b", 1);
  rs = (mizu_rs_hdr *)
    (results + (size_t) mizu_task_rs_index(&t) * slot_bytes);
  w = atomic_load(&rs->state);
  atomic_store(&rs->state, mizu_rs_pack(mizu_rs_seq(w), 1, MIZU_RS_DIED));
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 0) == MIZU_ERR);   /* DIED */
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_FREE);
  (void) mizu_pool_step(wk, 0);
  uint64_t after = atomic_load(&rs->state);
  assert(mizu_rs_st(after) == MIZU_RS_FREE &&
         mizu_rs_seq(after) == mizu_rs_seq(w));

  /* recommitted under the claim: the next incarnation's PENDING is
     untouched by the stale entry — no claimant, no state change */
  t = submit_bytes(ctrl, "c", 1);
  rs = (mizu_rs_hdr *)
    (results + (size_t) mizu_task_rs_index(&t) * slot_bytes);
  w = atomic_load(&rs->state);
  uint64_t next = mizu_rs_pack(mizu_rs_seq(w) + 1, -1, MIZU_RS_PENDING);
  atomic_store(&rs->state, next);
  (void) mizu_pool_step(wk, 0);
  assert(atomic_load(&rs->state) == next);
  assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_FREE);   /* moved on */
  /* an executing task reads RUNNING, and a cancel lands on it: the
     publish then drops and the worker returns the slot */
  atomic_store(&rs->state, mizu_rs_pack(mizu_rs_seq(w) + 1, -1,
                                        MIZU_RS_FREE));
  exec_mode = EXEC_CANCEL_SELF;
  cur_task = submit_bytes(ctrl, "d", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  exec_mode = EXEC_ECHO;
  assert(mizu_pool_task_state(ctrl, &cur_task) == MIZU_RS_FREE);
  mizu_shm_close(shm, 0);
  pool_end();
  puts("ok claim_incarnation");
}

/* A stage_fn that abandons mid-burst (a binding's longjmp): the accepted
   count is reported per task, so the binding's unwind can release the
   handles the verb will never return. */
static jmp_buf stage_jmp;
static int stage_jmp_at = -1;
static int stage_count;
static mizu_stage_fn bytes_stage;

static int jumping_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                         uint32_t inline_max, mizu_handle *h, void *ctx) {
  if (stage_count++ == stage_jmp_at) longjmp(stage_jmp, 1);
  return bytes_stage(obj, hdr, payload, inline_max, h, ctx);
}

static void *supply_bytes(void *ctx, size_t i) {
  return &((mizu_bytes *) ctx)[i];
}

static void test_batch_abandon(void) {
  pool_pair(1, (mizu_pool_opts) {0});
  mizu_binding sb;
  make_binding(&sb, 0);
  bytes_stage = sb.stage;
  sb.stage = jumping_stage;
  assert(mizu_pool_attach(&sub, token, &sb) == MIZU_OK);
  mizu_bytes objs[8];
  for (int i = 0; i < 8; i++) {
    objs[i].data = (void *) "x";
    objs[i].len = 1;
  }
  mizu_task ts[8];
  volatile size_t n_out = 99;   /* read after the longjmp */
  stage_count = 0;
  stage_jmp_at = 3;
  if (setjmp(stage_jmp) == 0) {
    (void) mizu_pool_submit_batch_fn(sub, supply_bytes, objs, 8, ts,
                                     (size_t *) &n_out, 1000);
    assert(0);
  }
  stage_jmp_at = -1;
  assert(n_out == 3);
  for (size_t i = 0; i < n_out; i++)
    assert(mizu_pool_task_state(sub, &ts[i]) == MIZU_RS_PENDING);
  /* the unwind's release cancels the accepted tasks; the worker's claims
     consume them, and the submitter continues */
  for (size_t i = 0; i < n_out; i++)
    assert(mizu_pool_task_release(sub, &ts[i]) == 1);
  while (mizu_pool_step(wk, 0) == MIZU_STEP_TASK) { }
  mizu_task t = submit_bytes(sub, "y", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(sub, &t, "y", 1);
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(sub, &ps) == MIZU_OK);
  assert(ps.tasks_by_state[MIZU_RS_PENDING] == 0 &&
         ps.tasks_by_state[MIZU_RS_RUNNING] == 0 &&
         ps.tasks_by_state[MIZU_RS_CANCEL] == 0);
  /* a binding that keeps the accepted handles instead owes the burst's
     protocol wake; the tasks then run and collect */
  stage_count = 0;
  stage_jmp_at = 2;
  n_out = 99;
  if (setjmp(stage_jmp) == 0) {
    (void) mizu_pool_submit_batch_fn(sub, supply_bytes, objs, 8, ts,
                                     (size_t *) &n_out, 1000);
    assert(0);
  }
  stage_jmp_at = -1;
  assert(n_out == 2);
  mizu_pool_submit_batch_abandon_wake(sub, n_out);
  mizu_pool_submit_batch_abandon_wake(sub, 0);
  mizu_pool_submit_batch_abandon_wake(wk, n_out);   /* a worker handle: a no-op */
  while (mizu_pool_step(wk, 0) == MIZU_STEP_TASK) { }
  for (size_t i = 0; i < n_out; i++)
    collect_bytes(sub, &ts[i], "x", 1);
  pool_end();
  puts("ok batch_abandon");
}

/* A trace hook that abandons at SUBMIT: the trace runs ahead of the
   commit, so nothing is observable — no PENDING slot, no queued entry —
   and the submitter continues. */
static jmp_buf trace_jmp;

static void jumping_trace(mizu_trace_event ev, uint64_t id, void *ctx) {
  (void) id;
  (void) ctx;
  if (ev == MIZU_TRACE_SUBMIT) longjmp(trace_jmp, 1);
}

static void test_trace_abandon(void) {
  pool_pair(1, (mizu_pool_opts) { .result_slots = 8 });
  assert(mizu_pool_set_trace(ctrl, jumping_trace, NULL) == MIZU_OK);
  mizu_bytes b = { (void *) "x", 1 };
  mizu_task t;
  if (setjmp(trace_jmp) == 0) {
    (void) mizu_pool_submit(ctrl, &b, &t, 1000);
    assert(0);
  }
  assert(mizu_pool_set_trace(ctrl, NULL, NULL) == MIZU_OK);
  mizu_pool_info ps = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.tasks_by_state[MIZU_RS_PENDING] == 0);
  for (uint32_t j = 0; j < ps.n_submitters; j++) assert(ps.inj_queued[j] == 0);
  t = submit_bytes(ctrl, "y", 1);
  assert(mizu_pool_step(wk, 0) == MIZU_STEP_TASK);
  collect_bytes(ctrl, &t, "y", 1);
  /* the nested path's trace runs ahead of its commit too */
  assert(mizu_pool_set_trace(wk, jumping_trace, NULL) == MIZU_OK);
  if (setjmp(trace_jmp) == 0) {
    (void) mizu_pool_submit(wk, &b, &t, 0);
    assert(0);
  }
  assert(mizu_pool_set_trace(wk, NULL, NULL) == MIZU_OK);
  assert(mizu_pool_info_get(ctrl, &ps) == MIZU_OK);
  assert(ps.tasks_by_state[MIZU_RS_PENDING] == 0);
  pool_end();
  puts("ok trace_abandon");
}

int main(void) {
  mizu_binding_bytes(&bytesb);

  test_create_validate();
  test_claim_incarnation();
  test_batch_abandon();
  test_trace_abandon();
  test_hdr_validate();
  test_slot_geometry();
  test_handle_guards();
  test_join_errors();
  test_nested_no_exec();
  test_stage_failure();
  test_vectored_collect();
  test_collect_all_errors();
  test_cancel_at_publish();
  test_stop_interrupt();
  test_map_caps_errors();
  test_batch_nested();
  test_rk_reuse();
  test_rk_mixed_reuse();
  test_rk_keeperless();
  test_batch_more();
  test_fairness();
  test_rk_follow();
  test_slot_reuse_zc();
  test_cancel_strand_leave();
  test_worker_run_interrupt();
  test_park_hook_longjmp();
  test_collect_more();
  test_publish_edge();
  test_rawspill_pool();
  test_reap_paths();
#if !defined(_WIN32)
  test_cross_thread_waits();
  test_threaded_races();
  test_collect_recheck();
  test_ready_claim_storm();
  test_abandon_fork();
#ifdef MIZU_DEBUG
  test_exec_recovery_publish_asserts();
#endif
#endif
  test_unpark_idle();
  test_unpark_waking();
  test_parked_death();
  test_false_died_guard();
  test_split_waiter();
  test_split_waiter_zc();
  test_cancel_keeper();
  test_release_window();
  test_dead_claimant_release();
  test_closed_getters();
#if !defined(_WIN32)
  test_split_threads();
  test_error_shadow();
#endif
  test_round_trip();
  test_spill();
  test_submit_sweep_churn();
  test_batch();
  test_exhaustion();
  test_cancel();
  test_attach();
  test_stop();
  test_stop_clean_leave_wake();
  test_steal();
  test_nested();
  test_err_publish();
  test_infra_failure_and_reap();
  test_leave_fails_in_flight();
  test_leave_fails_executing();
  test_exec_recovery_capability();
  test_exec_recovery();
  test_exec_recovery_nested();
  test_retire_lame_duck();
  test_lame_duck_role_guard();
  test_orphan_drain();
  test_orphan_finalize();
  test_probe_streak();
  test_sub_slot_recycle();
  test_step_idle();
  test_ready_wait();
  test_trace();
  test_collect_timeout();
  test_worker_run_exits();
  test_stop_reaps_dead_worker();
  test_owner_dead_gates();
#if !defined(_WIN32)
  test_owner_dead_ring_full();
#endif
  test_collect_any();
  test_collect_all();
  test_collect_set_take_back();
  test_collect_terminal();
  test_introspection();
  test_rehome_death_handoff();
  test_map_support();
  test_ledger_key_kinds();
  test_submitter_force_deferred();
  test_lost_task();
#if !defined(_WIN32)
  test_zombie_entry();
  test_attach_owner_gone();
#endif

  puts("test_pool: all passed");
  return 0;
}
