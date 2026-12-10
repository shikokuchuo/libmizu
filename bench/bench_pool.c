/* Bench: pool submit-collect round-trip cost and steal scaling against
   the worker count. In-process workers on pthreads (in-process joins
   skip the death watches — fine for timing). A registered group source
   (see bench.h): the public headers only. With no arguments it prints
   its report (`make bench`), which asserts nothing. A regression
   verdict comes only from `tools/bench.py ab`. POSIX (pthread); a stub
   elsewhere. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mizu.h"
#include "mizu_ext.h"

#ifdef _WIN32

int main(void) {
  puts("bench_pool: skipped on Windows (pthread-based)");
  return 0;
}

#else

#include <pthread.h>

#include "bench.h"

enum { MAX_WORKERS = 4, CHUNK = 512 };

/* The echo evaluator: INLINE/NIL tasks echo their bytes; SHM_RAW
   resolves through the read context the core hands the callback (the
   borrowed mapping is valid until the publish, the task's consumer-done
   point). */
static int bench_exec(const mizu_slot_hdr *hdr, const uint8_t *payload,
                      size_t limit, mizu_result_sink *sink, int catching,
                      mizu_read_ctx *ctx) {
  (void) limit; (void) catching;
  mizu_bytes b;
  if (hdr->kind == MIZU_KIND_NIL) {
    b.data = NULL;
    b.len = 0;
  } else if (hdr->kind == MIZU_KIND_INLINE) {
    b.data = (void *) payload;
    b.len = hdr->len;
  } else {
    mizu_shm *shm = mizu_read_region(ctx, payload, hdr->len);
    if (shm == NULL) return 1;
    b.data = mizu_shm_addr(shm);
    b.len = (size_t) hdr->aux;
  }
  return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
}

struct worker_arg {
  char token[64];
  uint32_t slot;
};

static mizu_pool *ctrl;
static uint32_t pool_workers;
static pthread_t tids[MAX_WORKERS];
static struct worker_arg worker_args[MAX_WORKERS];
static uint8_t *payload;
static size_t payload_len;

static void *worker_main(void *arg) {
  struct worker_arg *a = arg;
  mizu_binding b;
  mizu_binding_bytes(&b);
  b.exec = bench_exec;
  mizu_pool *p;
  if (mizu_pool_worker_join(&p, a->token, a->slot, &b) != MIZU_OK) exit(1);
  if (mizu_pool_worker_run(p) != MIZU_EXIT_SHUTDOWN) exit(1);
  if (mizu_pool_leave(p) != MIZU_OK) exit(1);
  mizu_pool_destroy(p);
  return NULL;
}

/* A pool of `workers` in-process workers and a payload of `len` bytes. */
static int pool_open(uint32_t workers, size_t len) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = workers;
  opts.max_submitters = 2;
  opts.injection_cap = 1024;
  opts.per_worker_cap = 1024;
  opts.result_slots = 8192;
  opts.slot_size = 512;
  mizu_binding b;
  mizu_binding_bytes(&b);
  if (mizu_pool_create(&ctrl, &opts, &b) != MIZU_OK) return 1;
  char token[64];
  if (mizu_pool_token(ctrl, token, sizeof(token)) != MIZU_OK) return 1;
  uint32_t slots[MAX_WORKERS];
  for (uint32_t i = 0; i < workers; i++) {
    snprintf(worker_args[i].token, sizeof(worker_args[i].token), "%s", token);
    worker_args[i].slot = i;
    slots[i] = i;
    if (pthread_create(&tids[i], NULL, worker_main, &worker_args[i]) != 0)
      return 1;
  }
  if (mizu_pool_ready_wait(ctrl, slots, workers, 30000) != MIZU_OK) return 1;
  pool_workers = workers;
  payload_len = len;
  payload = malloc(len != 0 ? len : 1);
  if (payload == NULL) return 1;
  memset(payload, 0x5A, len);
  return 0;
}

static void pool_close(void) {
  if (mizu_pool_stop(ctrl, 30000) != MIZU_OK) exit(1);
  for (uint32_t i = 0; i < pool_workers; i++) pthread_join(tids[i], NULL);
  mizu_pool_destroy(ctrl);
  free(payload);
  payload = NULL;
}

static int open_nil(void) { return pool_open(1, 0); }
static int open_4k(void) { return pool_open(1, 4096); }
static int open_w1(void) { return pool_open(1, 8); }
static int open_w2(void) { return pool_open(2, 8); }
static int open_w4(void) { return pool_open(4, 8); }

static int roundtrip(size_t ops) {
  mizu_bytes b = { payload, payload_len };
  for (size_t i = 0; i < ops; i++) {
    mizu_task t;
    if (mizu_pool_submit(ctrl, &b, &t, 30000) != MIZU_OK) return 1;
    void *obj = NULL;
    if (mizu_pool_collect(ctrl, &t, &obj, 30000) != MIZU_OK) return 1;
    mizu_bytes_free(obj);
  }
  return 0;
}

/* Steal scaling: a burst of small tasks through the workers, pipelined
   in chunks so submission and execution overlap. */
static int steal(size_t ops) {
  mizu_bytes parts[CHUNK];
  void *objs[CHUNK];
  for (int i = 0; i < CHUNK; i++) {
    parts[i].data = payload;
    parts[i].len = payload_len;
    objs[i] = &parts[i];
  }
  mizu_task ring[2][CHUNK];      /* two chunks in flight: submit into one */
  size_t ring_n[2] = { 0, 0 };   /* while collecting the other            */
  int head_slot = 0;             /* the older chunk's slot                */
  int in_flight = 0;
  size_t submitted = 0, collected = 0;

  while (collected < ops) {
    if (in_flight == 2 || (submitted == ops && in_flight != 0)) {
      void *vals[CHUNK];
      size_t err = 0;
      if (mizu_pool_collect_all(ctrl, ring[head_slot], ring_n[head_slot],
                                vals, &err, NULL, 60000) != MIZU_OK)
        return 1;
      for (size_t i = 0; i < ring_n[head_slot]; i++) mizu_bytes_free(vals[i]);
      collected += ring_n[head_slot];
      head_slot = 1 - head_slot;
      in_flight--;
    } else {
      size_t want = ops - submitted < CHUNK ? ops - submitted : CHUNK;
      int slot = in_flight == 0 ? head_slot : 1 - head_slot;
      size_t n_out = 0;
      if (mizu_pool_submit_batch(ctrl, objs, want, ring[slot], &n_out,
                                 60000) != MIZU_OK || n_out != want)
        return 1;
      ring_n[slot] = n_out;
      submitted += n_out;
      in_flight++;
    }
  }
  return 0;
}

/* A row is tagged "core", the default `ab` set, only once an A/A run on
   the primary host has passed it at 20 pairs and the previous release has
   the API it measures (dev/design/tooling.md). */
#define STEAL(w, open, ...)                                               \
  { "pool.steal.w" w, "pool", "pool_steal_w" w, "ktask/s", 1, 1e-3,       \
    600000, { __VA_ARGS__, NULL },                                        \
    "8-byte echo tasks pipelined in chunks of 512 through " w " worker(s)", \
    open, steal, pool_close }

static const bench_row rows[] = {
  { "pool.rt.NIL", "pool", "pool_submit_collect_NIL", "us/task", 0, 1e6,
    150000,
    { "core", "pool", NULL },
    "one worker, submit and collect of an empty payload",
    open_nil, roundtrip, pool_close },
  { "pool.rt.4KiB", "pool", "pool_submit_collect_4KiB", "us/task", 0, 1e6,
    40000,
    { "core", "pool", NULL },
    "one worker, submit and collect of 4 KiB (SHM_RAW both ways)",
    open_4k, roundtrip, pool_close },
  STEAL("1", open_w1, "core", "pool"),
  STEAL("2", open_w2, "pool"),
  STEAL("4", open_w4, "pool"),
};

int main(int argc, char **argv) {
  return bench_main(argc, argv, rows, sizeof(rows) / sizeof(rows[0]));
}

#endif
