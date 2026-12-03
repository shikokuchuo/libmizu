/* Unit tier: the MIZU_READ_CONSUME read contract — a read_fn that fails a
   slot with the flag consumes it exactly as on success while the verb
   still returns MIZU_ERR (foreign/corrupt payloads must not wedge the
   ring); without the flag a failed read consumes nothing. Also pins the
   exec_fn read ctx (the handle's template: outcome OK, the handle and
   binding ctx round-tripping). In-process harnesses over the bytes
   binding. Assert-based; run via `make test`. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

static mizu_binding bytesb;
static int read_pass;       /* reads to let through before failing */
static int read_fails;      /* outstanding forced read failures */
static int read_consume;    /* set MIZU_READ_CONSUME on the failures */
static int read_calls;
static int mutate_live;
static mizu_slot_hdr *live_mutation;
static mizu_slot_hdr mutation_before, mutation_callback_after;
static size_t mutation_callback_limit;

static void *consume_read(const mizu_slot_hdr *hdr, const uint8_t *payload,
                          size_t limit, mizu_read_ctx *ctx) {
  read_calls++;
  if (mutate_live) {
    mutation_before = *hdr;
    live_mutation = (mizu_slot_hdr *) (uintptr_t) (payload - sizeof(*hdr));
    live_mutation->kind = UINT32_MAX;
    live_mutation->len++;
    live_mutation->aux = UINT64_MAX;
    mutation_callback_after = *hdr;
    mutation_callback_limit = limit;
    mutate_live = 0;
    return bytesb.read(hdr, payload, limit, ctx);
  }
  if (read_pass > 0) {
    read_pass--;
  } else if (read_fails > 0) {
    read_fails--;
    if (read_consume) ctx->flags |= MIZU_READ_CONSUME;
    return NULL;
  }
  return bytesb.read(hdr, payload, limit, ctx);
}

static void make_binding(mizu_binding *b, mizu_exec_fn exec, void *ctx) {
  mizu_binding_bytes(b);
  b->read = consume_read;
  b->exec = exec;
  b->ctx = ctx;
}

static void assert_live_mutation(uint32_t len, size_t limit) {
  const mizu_slot_hdr want = { MIZU_KIND_INLINE, len, MIZU_AUX_F_KEEPERLESS };
  assert(live_mutation != NULL);
  assert(memcmp(&mutation_before, &want, sizeof(want)) == 0);
  assert(live_mutation->kind == UINT32_MAX);
  assert(live_mutation->len == len + 1);
  assert(live_mutation->aux == UINT64_MAX);
  assert(memcmp(&mutation_callback_after, &want, sizeof(want)) == 0);
  assert(mutation_callback_limit == limit);
}

static void send_bytes(mizu_channel *c, const void *data, size_t len) {
  mizu_bytes b = { (void *) data, len };
  assert(mizu_channel_send(c, &b) == MIZU_OK);
}

// Channel ----------------------------------------------------------------------

static void channel_tests(void) {
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 8;
  opts.slot_size = 256;              /* inline_max = 240 */
  opts.arena_size = 64 << 10;

  mizu_binding b;
  make_binding(&b, NULL, NULL);
  mizu_channel *host = NULL, *peer = NULL;
  assert(mizu_channel_create(&host, &opts, &b) == MIZU_OK);
  char token[64];
  assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &b) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);

  send_bytes(host, "a", 1);
  send_bytes(host, "b", 1);
  void *obj = NULL;
  read_fails = 2;
  read_consume = 0;
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR);
  assert(mizu_channel_errcat(peer) == MIZU_ERRCAT_OTHER);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 1 &&
         memcmp(((mizu_bytes *) obj)->data, "a", 1) == 0);
  mizu_bytes_free(obj);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  mizu_bytes_free(obj);
  send_bytes(host, "z", 1);
  live_mutation = NULL;
  mutate_live = 1;
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 1 &&
         memcmp(((mizu_bytes *) obj)->data, "z", 1) == 0);
  mizu_bytes_free(obj);
  assert_live_mutation(1, 240);
  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);

  /* The first payload rides a spill region (past the arena): its
     producer keeper must release after the consumed head publishes. A
     fresh pair: the error-slot assertion below needs a handle with no
     prior record. */
  assert(mizu_channel_create(&host, &opts, &b) == MIZU_OK);
  assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &b) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);
  unsigned char *big = malloc(1 << 20);
  assert(big != NULL);
  for (size_t i = 0; i < (size_t) (1 << 20); i++)
    big[i] = (unsigned char) (i * 31);
  send_bytes(host, big, 1 << 20);
  send_bytes(host, "next", 4);
  read_fails = 1;
  read_consume = 1;
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR);
  /* the binding carries its own message: no generic record lands on the
     fresh handle (the slot would otherwise still read NONE) */
  assert(mizu_channel_errcat(peer) == MIZU_ERRCAT_NONE);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 4 &&
         memcmp(((mizu_bytes *) obj)->data, "next", 4) == 0);
  mizu_bytes_free(obj);
  free(big);

  /* the consumed slot's keeper releases once the head publication
     reaches the producer (a quiet verb runs the reap) */
  assert(mizu_channel_recv(host, &obj, 0) == MIZU_TIMEOUT);
  mizu_channel_info info = { .size = sizeof(mizu_channel_info) };
  assert(mizu_channel_info_get(host, &info) == MIZU_OK);
  assert(info.fl_entries == 1);

  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);
}

static void channel_header_tests(void) {
  static const mizu_slot_hdr cases[] = {
    { MIZU_KIND_INLINE, 241, UINT64_MAX },
    { MIZU_KIND_RAWVEC, UINT32_MAX, MIZU_TYPE_RAW },
    { MIZU_KIND_SHM_RAW, UINT32_MAX, UINT64_MAX },
    { UINT32_MAX, UINT32_MAX, UINT64_MAX }
  };
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 8;
  opts.slot_size = 256;
  mizu_binding b;
  make_binding(&b, NULL, NULL);
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    mizu_channel *host = NULL, *peer = NULL;
    assert(mizu_channel_create(&host, &opts, &b) == MIZU_OK);
    char token[64];
    assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
    assert(mizu_channel_attach(&peer, token, &b) == MIZU_OK);
    assert(mizu_channel_ready_set(peer) == MIZU_OK);
    assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);
    send_bytes(host, "bad", 3);
    send_bytes(host, "next", 4);
    char name[80];
    snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
    mizu_shm *shm = NULL;
    assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
    mizu_slot_hdr *live =
      (mizu_slot_hdr *) ((unsigned char *) mizu_shm_addr(shm) +
                         MIZU_FIXED_LAYOUT_SIZE);
    *live = cases[i];
    int before = read_calls;
    void *obj = NULL;
    assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR);
    assert(strcmp(mizu_channel_error(peer), "corrupt payload slot") == 0);
    assert(read_calls == before);
    assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
    assert(((mizu_bytes *) obj)->len == 4);
    mizu_bytes_free(obj);
    mizu_shm_close(shm, 0);
    mizu_channel_destroy(host);
    mizu_channel_destroy(peer);
  }
}

// Batch receive ----------------------------------------------------------------

/* A batch returns every message it consumed: a read failure after the
   first message ends the batch early with MIZU_OK and the prefix, the
   failing slot stays at the head, and the next receive reproduces the
   failure and makes the consume decision. */
static void batch_tests(void) {
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 8;
  opts.slot_size = 256;
  opts.arena_size = 64 << 10;

  mizu_binding b;
  make_binding(&b, NULL, NULL);
  mizu_channel *host = NULL, *peer = NULL;
  char token[64];
  void *objs[4];
  void *obj = NULL;
  size_t n;

  /* [ok, fail, ok], flag set: the batch ends early at the failure with
     MIZU_OK and the prefix, recording nothing; the next recv reproduces
     the failure and consumes; the one after reads the third message */
  assert(mizu_channel_create(&host, &opts, &b) == MIZU_OK);
  assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &b) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);
  send_bytes(host, "a", 1);
  send_bytes(host, "b", 1);
  send_bytes(host, "c", 1);
  read_pass = 1;
  read_fails = 2;
  read_consume = 1;
  n = 99;
  assert(mizu_channel_recv_batch(peer, objs, 4, &n, 1000) == MIZU_OK);
  assert(n == 1);
  assert(((mizu_bytes *) objs[0])->len == 1 &&
         memcmp(((mizu_bytes *) objs[0])->data, "a", 1) == 0);
  mizu_bytes_free(objs[0]);
  assert(mizu_channel_errcat(peer) == MIZU_ERRCAT_NONE);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR);
  assert(mizu_channel_errcat(peer) == MIZU_ERRCAT_NONE);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 1 &&
         memcmp(((mizu_bytes *) obj)->data, "c", 1) == 0);
  mizu_bytes_free(obj);
  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);

  /* [ok, fail, ok], no flag: the batch still ends early with the prefix;
     the next recv reproduces the failure (recording it) without
     consuming, and with the failure cleared the same slot reads */
  assert(mizu_channel_create(&host, &opts, &b) == MIZU_OK);
  assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &b) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);
  send_bytes(host, "a", 1);
  send_bytes(host, "b", 1);
  send_bytes(host, "c", 1);
  read_pass = 1;
  read_fails = 2;
  read_consume = 0;
  n = 99;
  assert(mizu_channel_recv_batch(peer, objs, 4, &n, 1000) == MIZU_OK);
  assert(n == 1);
  mizu_bytes_free(objs[0]);
  assert(mizu_channel_errcat(peer) == MIZU_ERRCAT_NONE);
  obj = NULL;
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR);
  assert(mizu_channel_errcat(peer) == MIZU_ERRCAT_OTHER);
  assert(obj == NULL);
  read_fails = 0;
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 1 &&
         memcmp(((mizu_bytes *) obj)->data, "b", 1) == 0);
  mizu_bytes_free(obj);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  mizu_bytes_free(obj);
  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);

  /* a failure on the first message behaves as recv: MIZU_ERR, consumed
     per the flag */
  assert(mizu_channel_create(&host, &opts, &b) == MIZU_OK);
  assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &b) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);
  send_bytes(host, "x", 1);
  send_bytes(host, "y", 1);
  read_pass = 0;
  read_fails = 1;
  read_consume = 1;
  n = 99;
  assert(mizu_channel_recv_batch(peer, objs, 4, &n, 1000) == MIZU_ERR);
  assert(n == 0);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  assert(((mizu_bytes *) obj)->len == 1 &&
         memcmp(((mizu_bytes *) obj)->data, "y", 1) == 0);
  mizu_bytes_free(obj);
  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);
}

// Pool -------------------------------------------------------------------------

static int exec_ctx_cookie;

/* The exec stub: pins the read-ctx contract (a real ctx on the handle,
   outcome OK), then echoes the task frame. */
static int ctx_exec(const mizu_slot_hdr *hdr, const uint8_t *payload,
                    size_t limit, mizu_result_sink *sink, int catching,
                    mizu_read_ctx *ctx) {
  (void) catching;
  assert(ctx != NULL);
  assert(ctx->outcome == MIZU_RS_OK);
  assert(ctx->handle == (mizu_handle *) sink->p);
  assert(ctx->binding_ctx == &exec_ctx_cookie);
  assert(ctx->died_slot == -1 && ctx->gone == 0);
  if (hdr->kind == MIZU_KIND_NIL) {
    mizu_bytes b = { NULL, 0 };
    return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
  }
  assert(hdr->kind == MIZU_KIND_INLINE && hdr->len <= limit);
  mizu_bytes b = { (void *) payload, hdr->len };
  return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
}

static void pool_tests(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 1;
  opts.injection_cap = 8;
  opts.per_worker_cap = 8;
  opts.result_slots = 8;
  opts.slot_size = 256;

  mizu_binding cb, wb;
  make_binding(&cb, NULL, NULL);
  make_binding(&wb, ctx_exec, &exec_ctx_cookie);
  mizu_pool *ctrl = NULL, *wk = NULL;
  assert(mizu_pool_create(&ctrl, &opts, &cb) == MIZU_OK);
  char token[64];
  assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
  assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);

  mizu_bytes t1 = { "one", 3 }, t2 = { "two", 3 };
  mizu_task h1, h2;
  assert(mizu_pool_submit(ctrl, &t1, &h1, 1000) == MIZU_OK);
  assert(mizu_pool_submit(ctrl, &t2, &h2, 1000) == MIZU_OK);
  assert(mizu_pool_step(wk, 1000) == MIZU_STEP_TASK);   /* t1 (the exec ctx
                                                         asserts run here) */
  assert(mizu_pool_step(wk, 1000) == MIZU_STEP_TASK);

  void *v = NULL;
  read_fails = 1;
  read_consume = 0;
  assert(mizu_pool_collect(ctrl, &h1, &v, 1000) == MIZU_ERR);
  live_mutation = NULL;
  mutate_live = 1;
  assert(mizu_pool_collect(ctrl, &h1, &v, 1000) == MIZU_OK);
  assert(((mizu_bytes *) v)->len == 3);
  mizu_bytes_free(v);
  assert_live_mutation(3, 216);

  /* the flag: the failed collect still frees the slot */
  read_fails = 1;
  read_consume = 1;
  assert(mizu_pool_collect(ctrl, &h2, &v, 1000) == MIZU_ERR);
  mizu_pool_info st = { .size = sizeof(mizu_pool_info) };
  assert(mizu_pool_info_get(ctrl, &st) == MIZU_OK);
  uint32_t live = 0;
  for (int i = 1; i < 6; i++) live += st.tasks_by_state[i];
  assert(live == 0);
  /* consumed: the handle is spent (FREE reads as already-collected) */
  assert(mizu_pool_collect(ctrl, &h2, &v, 1000) == MIZU_ERR);

  assert(mizu_pool_leave(wk) == MIZU_OK);
  mizu_pool_destroy(wk);
  mizu_pool_destroy(ctrl);
}

static mizu_rs_hdr *pool_result0(mizu_shm *shm) {
  unsigned char *base = mizu_shm_addr(shm);
  mizu_pool_hdr h;
  memcpy(&h, base, sizeof(h));
  size_t off = 128 + (size_t) h.max_workers * sizeof(mizu_wk_slot) +
    (size_t) h.max_submitters * sizeof(mizu_sub_slot) + MIZU_TIER_SIZE +
    (size_t) h.max_submitters *
      (MIZU_INJ_META_SIZE + (size_t) h.inj_cap * h.slot) +
    (size_t) h.max_workers * ((size_t) h.deque_cap * h.slot);
  return (mizu_rs_hdr *) (base + off);
}

static void pool_header_tests(void) {
  static const mizu_slot_hdr cases[] = {
    { MIZU_KIND_INLINE, 217, UINT64_MAX },
    { MIZU_KIND_RAWVEC, UINT32_MAX, MIZU_TYPE_RAW },
    { MIZU_KIND_RAWSPILL, 0, UINT64_C(217) << 8 },
    { UINT32_MAX, UINT32_MAX, UINT64_MAX }
  };
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 1;
  opts.injection_cap = 8;
  opts.per_worker_cap = 8;
  opts.result_slots = 8;
  opts.slot_size = 256;
  mizu_binding cb, wb;
  make_binding(&cb, NULL, NULL);
  make_binding(&wb, ctx_exec, &exec_ctx_cookie);
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    mizu_pool *ctrl = NULL, *wk = NULL;
    assert(mizu_pool_create(&ctrl, &opts, &cb) == MIZU_OK);
    char token[64];
    assert(mizu_pool_token(ctrl, token, sizeof(token)) == MIZU_OK);
    assert(mizu_pool_worker_join(&wk, token, 0, &wb) == MIZU_OK);
    mizu_bytes first = { "bad", 3 }, next = { "next", 4 };
    mizu_task t, tn;
    assert(mizu_pool_submit(ctrl, &first, &t, 1000) == MIZU_OK);
    assert(mizu_pool_submit(ctrl, &next, &tn, 1000) == MIZU_OK);
    assert(mizu_pool_step(wk, 1000) == MIZU_STEP_TASK);
    assert(mizu_pool_step(wk, 1000) == MIZU_STEP_TASK);
    char name[80];
    snprintf(name, sizeof(name), MIZU_PREFIX_LITERAL "%s", token);
    mizu_shm *shm = NULL;
    assert(mizu_shm_open_rw(&shm, name, 0) == MIZU_OK);
    pool_result0(shm)->ph = cases[i];
    int before = read_calls;
    void *v = NULL;
    assert(mizu_pool_collect(ctrl, &t, &v, 1000) == MIZU_ERR);
    assert(strcmp(mizu_pool_error(ctrl), "corrupt payload slot") == 0);
    assert(read_calls == before);
    assert(mizu_pool_task_state(ctrl, &t) == MIZU_RS_FREE);
    assert(mizu_pool_collect(ctrl, &tn, &v, 1000) == MIZU_OK);
    assert(((mizu_bytes *) v)->len == 4);
    mizu_bytes_free(v);
    mizu_shm_close(shm, 0);
    assert(mizu_pool_leave(wk) == MIZU_OK);
    mizu_pool_destroy(wk);
    mizu_pool_destroy(ctrl);
  }
}

int main(void) {
  mizu_binding_bytes(&bytesb);
  channel_tests();
  channel_header_tests();
  batch_tests();
  pool_tests();
  pool_header_tests();
  puts("test_consume: ok");
  return 0;
}
