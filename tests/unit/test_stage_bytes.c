/* Unit tier: byte-stream reservation boundaries, failure atomicity and
   stage rollback after a short custom write. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "internal.h"

static void handle_reset(mizu_handle *h, int htype) {
  memset(h, 0, sizeof(*h));
  h->htype = (uint8_t) htype;
  h->id = mizu_handle_next_id();
}

static void fill_sentinels(mizu_slot_hdr *hdr, uint8_t *payload, size_t n) {
  hdr->kind = 0xdeadbeef;
  hdr->len = 0xabcdef01;
  hdr->aux = 0x0123456789abcdefULL;
  memset(payload, 0xA5, n);
}

static void inline_and_zero_tests(void) {
  mizu_handle h;
  handle_reset(&h, MIZU_HTYPE_POOL);
  mizu_slot_hdr hdr;
  uint8_t payload[256];
  fill_sentinels(&hdr, payload, sizeof(payload));

  void *dst = mizu_stage_bytes(&h, 1, &hdr, payload, 1);
  assert(dst == payload && hdr.kind == MIZU_KIND_INLINE && hdr.len == 1 &&
         hdr.aux == 0);
  payload[0] = 0x5A;
  assert(payload[0] == 0x5A && h.fl.staging == NULL);

  mizu_slot_hdr before = hdr;
  uint8_t payload_before[sizeof(payload)];
  memcpy(payload_before, payload, sizeof(payload));
  assert(mizu_stage_bytes(&h, 0, &hdr, payload, 1) == NULL);
  assert(memcmp(&hdr, &before, sizeof(hdr)) == 0 &&
         memcmp(payload, payload_before, sizeof(payload)) == 0);
  assert(h.errcat == MIZU_ERRCAT_OTHER &&
         strstr(h.errmsg, "n > 0") != NULL && h.fl.staging == NULL &&
         h.fl.staging_kind == MIZU_KEEP_FREE);
}

static void builtin_bytes_test(void) {
  mizu_handle h;
  handle_reset(&h, MIZU_HTYPE_POOL);
  mizu_binding b;
  mizu_binding_bytes(&b);
  mizu_slot_hdr hdr;
  uint8_t payload[64];
  fill_sentinels(&hdr, payload, sizeof(payload));
  const uint8_t data[] = { 0x00, 0x5A, 0xFF, 0x11 };
  mizu_bytes out = { (void *) data, sizeof(data) };
  assert(b.stage(&out, &hdr, payload, sizeof(payload), &h, NULL) == 0);
  assert(hdr.kind == MIZU_KIND_INLINE && hdr.len == sizeof(data) &&
         hdr.aux == MIZU_AUX_F_KEEPERLESS &&
         memcmp(payload, data, sizeof(data)) == 0);
  mizu_bytes empty = { NULL, 0 };
  assert(b.stage(&empty, &hdr, payload, sizeof(payload), &h, NULL) == 0);
  assert(hdr.kind == MIZU_KIND_NIL && hdr.len == 0 && hdr.aux == 0);
}

static void overflow_tests(void) {
  const size_t sizes[] = { SIZE_MAX, SIZE_MAX - 62 };
  for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
    mizu_handle h;
    handle_reset(&h, MIZU_HTYPE_POOL);
    mizu_slot_hdr hdr;
    uint8_t payload[64], payload_before[64];
    fill_sentinels(&hdr, payload, sizeof(payload));
    mizu_slot_hdr before = hdr;
    memcpy(payload_before, payload, sizeof(payload));
    assert(mizu_stage_bytes(&h, sizes[i], &hdr, payload, 0) == NULL);
    assert(memcmp(&hdr, &before, sizeof(hdr)) == 0 &&
           memcmp(payload, payload_before, sizeof(payload)) == 0);
    assert(h.errcat == MIZU_ERRCAT_NOSPACE && h.fl.staging == NULL &&
           h.fl.staging_kind == MIZU_KEEP_FREE);
  }
}

static void spill_test(void) {
  mizu_handle h;
  handle_reset(&h, MIZU_HTYPE_POOL);
  mizu_slot_hdr hdr;
  uint8_t payload[256];
  fill_sentinels(&hdr, payload, sizeof(payload));
  const size_t n = 512;
  uint8_t *dst = mizu_stage_bytes(&h, n, &hdr, payload, 64);
  assert(dst != NULL && hdr.kind == MIZU_KIND_SHM_RAW && hdr.aux == n);
  assert(h.fl.staging != NULL && dst == h.fl.staging->addr &&
         h.fl.staging_kind == MIZU_KEEP_SPILL &&
         hdr.len == h.fl.staging->name_len &&
         memcmp(payload, h.fl.staging->name, hdr.len) == 0);
  memset(dst, 0x6C, n);

  mizu_keeper tab;
  memset(&tab, 0, sizeof(tab));
  mizu_keeper_commit(&h, &tab, 0);
  assert(h.fl.staging == NULL && tab.kind == MIZU_KEEP_SPILL);
  mizu_keeper_release(&h, &tab, 0);
  assert(h.fl.n == 1);
  mizu_spill_fl_teardown(&h, &h.fl);
}

static void arena_test(void) {
  mizu_binding b;
  mizu_binding_bytes(&b);
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 8;
  opts.slot_size = 128;
  opts.arena_size = 4096;
  mizu_channel *c = NULL;
  assert(mizu_channel_create(&c, &opts, &b) == MIZU_OK);

  mizu_slot_hdr hdr;
  uint8_t payload[112];
  fill_sentinels(&hdr, payload, sizeof(payload));
  const size_t n = 512;
  uint8_t *dst = mizu_stage_bytes(mizu_handle_of(c), n, &hdr, payload, 112);
  assert(dst != NULL && hdr.kind == MIZU_KIND_ARENA && hdr.len == 0);
  uint64_t framed_n = 0;
  memcpy(&framed_n, payload, sizeof(framed_n));
  assert(framed_n == n && hdr.aux < opts.arena_size);
  memset(dst, 0x7D, n);
  assert((mizu_handle_of(c))->fl.staging == NULL);
  mizu_channel_destroy(c);
}

static void forced_failure_test(void) {
#ifdef MIZU_TEST_HOOKS
  mizu_handle h;
  handle_reset(&h, MIZU_HTYPE_POOL);
  mizu_slot_hdr hdr;
  uint8_t payload[64], payload_before[64];
  fill_sentinels(&hdr, payload, sizeof(payload));
  mizu_slot_hdr before = hdr;
  memcpy(payload_before, payload, sizeof(payload));
  mizu_stage_bytes_test_fail = 1;
  void *dst = mizu_stage_bytes(&h, 512, &hdr, payload, 64);
  mizu_stage_bytes_test_fail = 0;
  assert(dst == NULL && memcmp(&hdr, &before, sizeof(hdr)) == 0 &&
         memcmp(payload, payload_before, sizeof(payload)) == 0);
  assert(h.errcat == MIZU_ERRCAT_OTHER &&
         strstr(h.errmsg, "injected byte-stream spill failure") != NULL);
  assert(h.fl.staging == NULL && h.fl.staging_kind == MIZU_KEEP_FREE &&
         h.fl.n == 0);
  mizu_stage_rollback(&h);
  assert(h.fl.staging == NULL && h.fl.n == 0);
#endif
}

static int short_mode;
static mizu_shm *abandoned;
static int reused_abandoned;

static int short_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                       uint32_t inline_max, mizu_handle *h, void *ctx) {
  (void) ctx;
  mizu_bytes *b = obj;
  void *dst = mizu_stage_bytes(h, b->len, hdr, payload, inline_max);
  if (dst == NULL) return 1;
  size_t written = short_mode ? b->len - 1 : b->len;
  memcpy(dst, b->data, written);
  if (short_mode) {
    abandoned = h->fl.staging;
    return 1;
  }
  reused_abandoned = h->fl.last_reused && h->fl.staging == abandoned;
  if (hdr->kind == MIZU_KIND_INLINE) hdr->aux = MIZU_AUX_F_KEEPERLESS;
  return 0;
}

static void short_write_rollback_test(void) {
  mizu_binding hostb;
  mizu_binding_bytes(&hostb);
  hostb.stage = short_stage;
  mizu_binding peerb;
  mizu_binding_bytes(&peerb);
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 8;
  opts.slot_size = 128;
  opts.arena_size = 0;
  mizu_channel *host = NULL, *peer = NULL;
  assert(mizu_channel_create(&host, &opts, &hostb) == MIZU_OK);
  char token[64];
  assert(mizu_channel_token(host, token, sizeof(token)) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &peerb) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);

  uint8_t bytes[512];
  for (size_t i = 0; i < sizeof(bytes); i++) bytes[i] = (uint8_t) i;
  mizu_bytes out = { bytes, sizeof(bytes) };
  short_mode = 1;
  abandoned = NULL;
  reused_abandoned = 0;
  assert(mizu_channel_send(host, &out) == MIZU_ERR);
  assert(mizu_channel_errcat(host) == MIZU_ERRCAT_STAGE);
  assert(abandoned != NULL);
  void *obj = NULL;
  assert(mizu_channel_recv(peer, &obj, 0) == MIZU_TIMEOUT && obj == NULL);

  short_mode = 0;
  assert(mizu_channel_send(host, &out) == MIZU_OK);
  assert(reused_abandoned);
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_OK);
  mizu_bytes *in = obj;
  assert(in->len == sizeof(bytes) && memcmp(in->data, bytes, sizeof(bytes)) == 0);
  mizu_bytes_free(in);
  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);
}

int main(void) {
  inline_and_zero_tests();
  builtin_bytes_test();
  overflow_tests();
  spill_test();
  arena_test();
  forced_failure_test();
  short_write_rollback_test();
  puts("test_stage_bytes: OK");
  return 0;
}
