/* Bench: channel round-trip cost across the payload tiers, and batch
   throughput. In-process peers over the built-in bytes binding. A
   registered group source (see bench.h): the public headers only. With
   no arguments it prints its report (`make bench`), which asserts
   nothing — runner timing is too variable. A regression verdict comes
   only from `tools/bench.py ab`. POSIX (pthread); a stub elsewhere. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mizu.h"
#include "mizu_ext.h"

#ifdef _WIN32

int main(void) {
  puts("bench_channel: skipped on Windows (pthread-based)");
  return 0;
}

#else

#include <pthread.h>
#include <stdatomic.h>

#include "bench.h"

enum { BATCH = 32 };

static mizu_channel *host, *peer;
static pthread_t peer_thread;
static _Atomic int stop_flag;
static _Atomic uint64_t drained;
static uint8_t *payload;
static size_t payload_len;

static void *echo_main(void *arg) {
  (void) arg;
  while (!stop_flag) {
    void *obj = NULL;
    mizu_status st = mizu_channel_recv(peer, &obj, 50);
    if (st == MIZU_OK) {
      mizu_status st2 = mizu_channel_send(peer, obj);
      while (st2 == MIZU_FULL && !stop_flag)
        st2 = mizu_channel_send(peer, obj);
      mizu_bytes_free(obj);
    }
  }
  return NULL;
}

static void *drain_main(void *arg) {
  (void) arg;
  void *objs[64];
  while (!stop_flag) {
    size_t n = 0;
    mizu_status st = mizu_channel_recv_batch(peer, objs, 64, &n, 50);
    if (st != MIZU_OK) continue;
    for (size_t i = 0; i < n; i++) mizu_bytes_free(objs[i]);
    drained += n;
  }
  return NULL;
}

/* A channel pair, a payload of `len` bytes and one peer thread. */
static int pair_open(size_t len, void *(*peer_main)(void *)) {
  mizu_binding b;
  mizu_binding_bytes(&b);
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 4096;
  opts.slot_size = 256;
  opts.arena_size = 8u << 20;
  if (mizu_channel_create(&host, &opts, &b) != MIZU_OK) return 1;
  char token[64];
  if (mizu_channel_token(host, token, sizeof(token)) != MIZU_OK) return 1;
  if (mizu_channel_attach(&peer, token, &b) != MIZU_OK) return 1;
  if (mizu_channel_ready_set(peer) != MIZU_OK) return 1;
  if (mizu_channel_ready_wait(host, 30000) != MIZU_OK) return 1;
  payload_len = len;
  payload = malloc(len != 0 ? len : 1);
  if (payload == NULL) return 1;
  memset(payload, 0x5A, len);
  stop_flag = 0;
  return pthread_create(&peer_thread, NULL, peer_main, NULL) != 0;
}

static void pair_close(void) {
  stop_flag = 1;
  pthread_join(peer_thread, NULL);
  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);
  free(payload);
  payload = NULL;
}

static int open_nil(void) { return pair_open(0, echo_main); }
static int open_64b(void) { return pair_open(64, echo_main); }
static int open_64k(void) { return pair_open(64u << 10, echo_main); }
static int open_1m(void) { return pair_open(1u << 20, echo_main); }
static int open_batch(void) { return pair_open(64, drain_main); }

static int roundtrip(size_t ops) {
  mizu_bytes b = { payload, payload_len };
  for (size_t i = 0; i < ops; i++) {
    if (mizu_channel_send(host, &b) != MIZU_OK) return 1;
    void *obj = NULL;
    if (mizu_channel_recv(host, &obj, 30000) != MIZU_OK) return 1;
    mizu_bytes_free(obj);
  }
  return 0;
}

/* One-way: send in batches of BATCH, done when the peer has drained
   them all. */
static int batch(size_t ops) {
  mizu_bytes parts[BATCH];
  void *objs[BATCH];
  for (int i = 0; i < BATCH; i++) {
    parts[i].data = payload;
    parts[i].len = payload_len;
    objs[i] = &parts[i];
  }
  drained = 0;
  double t0 = bench_now();
  size_t sent = 0;
  while (sent < ops) {
    size_t want = ops - sent < BATCH ? ops - sent : BATCH;
    size_t acc = 0;
    if (mizu_channel_send_batch(host, objs, want, &acc) != MIZU_OK) return 1;
    sent += acc;
  }
  while (drained < (uint64_t) ops)
    if (bench_now() - t0 > 60) return 1;
  return 0;
}

/* A row is tagged "core", the default `ab` set, only once an A/A run on
   the primary host has passed it at 20 pairs and the previous release has
   the API it measures (dev/design/tooling.md). */
#define ROUNDTRIP(suffix, name, tier, count, open, ...)                   \
  { "channel.rt." suffix, "channel", "channel_roundtrip_" suffix, "us/rt", \
    0, 1e6, count, { __VA_ARGS__, NULL },                                 \
    "send " name " to an echo thread and receive it back (" tier ")",     \
    open, roundtrip, pair_close }

static const bench_row rows[] = {
  ROUNDTRIP("NIL", "an empty payload", "NIL", 100000, open_nil, "channel"),
  ROUNDTRIP("64B", "64 bytes", "INLINE", 100000, open_64b, "channel"),
  ROUNDTRIP("64KiB", "64 KiB", "ARENA", 8000, open_64k, "core", "channel"),
  ROUNDTRIP("1MiB", "1 MiB", "SHM_RAW spill", 600, open_1m, "core",
            "channel"),
  { "channel.batch.64B", "channel", "channel_batch_64B", "Mmsg/s", 1, 1e-6,
    2000000, { "core", "channel", NULL },
    "one-way send_batch of 64-byte messages in batches of 32",
    open_batch, batch, pair_close },
};

int main(int argc, char **argv) {
  return bench_main(argc, argv, rows, sizeof(rows) / sizeof(rows[0]));
}

#endif
