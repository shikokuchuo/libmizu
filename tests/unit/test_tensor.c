/* Unit tier: MIZT geometry, the interchange tensor leaf, the MIZL tensor
   leaf, and region staging. Assert-based; run via `make test`. */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

static void put16(unsigned char *base, size_t off, uint16_t value) {
  memcpy(base + off, &value, sizeof value);
}

static void put32(unsigned char *base, size_t off, uint32_t value) {
  memcpy(base + off, &value, sizeof value);
}

static void put64(unsigned char *base, size_t off, int64_t value) {
  memcpy(base + off, &value, sizeof value);
}

static mizu_tensor_desc f32_desc(const int64_t *shape, const int64_t *strides,
                                 uint32_t ndim) {
  mizu_tensor_desc desc;
  memset(&desc, 0, sizeof desc);
  desc.code = MIZU_DL_FLOAT;
  desc.bits = 32;
  desc.lanes = 1;
  desc.device_type = MIZU_DL_CPU;
  desc.ndim = ndim;
  desc.home = 1;
  desc.shape = shape;
  desc.strides = strides;
  return desc;
}

static void golden_tests(unsigned char *golden) {
  const int64_t shape[] = { 2, 3 };
  const mizu_tensor_desc desc = f32_desc(shape, NULL, 2);
  assert(MIZU_MAGIC_TENSOR == 0x4D495A54u);
  assert(MIZU_TYPE_TENSOR == 34 && MIZU_IX_TAG_TENSOR == 0x14);
  assert(MIZU_CAP_MIZT == (1u << 11));
  assert(mizu_type_elt_size(MIZU_TYPE_TENSOR) == 0);
  assert(mizu_ix_tag_of(MIZU_TYPE_TENSOR) == MIZU_IX_TAG_NIL);
  int64_t span = -1;
  int64_t numel = 0;
  assert(mizu_mizt_size(&desc, &span, &numel) == 152 && span == 24 &&
         numel == 6);
  assert(mizu_mizt_size(&desc, NULL, NULL) == 152);

  memset(golden, 0xA5, 152);
  void *data = mizu_mizt_write(golden, &desc);
  assert(data == golden + 128);
  const float values[] = { 1, 2, 3, 4, 5, 6 };
  memcpy(data, values, sizeof values);

  unsigned char expected[152] = { 0 };
  put32(expected, 0, 0x4D495A54u);
  expected[4] = 2;
  expected[5] = 32;
  put16(expected, 6, 1);
  put32(expected, 8, 1);
  put32(expected, 16, 2);
  put64(expected, 32, 24);
  expected[40] = 1;
  put64(expected, 64, 2);
  put64(expected, 72, 3);
  put64(expected, 80, 3);
  put64(expected, 88, 1);
  memcpy(expected + 128, values, sizeof values);
  assert(memcmp(golden, expected, sizeof expected) == 0);

  mizu_mizt_geom geom;
  assert(mizu_mizt_check(golden, sizeof expected, &geom) == 0);
  assert(geom.code == MIZU_DL_FLOAT && geom.bits == 32 && geom.lanes == 1);
  assert(geom.device_type == MIZU_DL_CPU && geom.device_id == 0);
  assert(geom.ndim == 2 && geom.flags == 0 && geom.home == 1 && geom.contig == 1);
  assert(geom.shape[0] == 2 && geom.shape[1] == 3);
  assert(geom.strides[0] == 3 && geom.strides[1] == 1);
  assert(geom.data == golden + 128 && geom.numel == 6 &&
         geom.data_bytes == 24 && geom.total == 152);

  unsigned char misaligned[153];
  memcpy(misaligned + 1, golden, 152);
  assert(mizu_mizt_check(misaligned + 1, 152, &geom) == 0);
  assert(geom.data == misaligned + 129);
  assert(memcmp(geom.data, values, sizeof values) == 0);
}

static void shape_tests(void) {
  const mizu_tensor_desc scalar = f32_desc(NULL, NULL, 0);
  unsigned char buf[256];
  int64_t span = -1;
  assert(mizu_mizt_size(&scalar, &span, NULL) == 68 && span == 4);
  assert(mizu_mizt_write(buf, &scalar) == buf + 64);
  mizu_mizt_geom geom;
  assert(mizu_mizt_check(buf, 68, &geom) == 0);
  assert(geom.ndim == 0 && geom.contig == 1 && geom.numel == 1 &&
         geom.data_bytes == 4);

  const int64_t shape[] = { 2, 3 };
  const int64_t strides[] = { 6, 2 };
  const mizu_tensor_desc strided = f32_desc(shape, strides, 2);
  assert(mizu_mizt_size(&strided, &span, NULL) == 172 && span == 44);
  assert(mizu_mizt_write(buf, &strided) == buf + 128);
  assert(mizu_mizt_check(buf, 172, &geom) == 0);
  assert(geom.contig == 0 && geom.strides[0] == 6 && geom.strides[1] == 2);
  assert(geom.data_bytes == 44);

  const int64_t broadcast_strides[] = { 0, 0 };
  const mizu_tensor_desc broadcast = f32_desc(shape, broadcast_strides, 2);
  assert(mizu_mizt_size(&broadcast, &span, NULL) == 132 && span == 4);
  assert(mizu_mizt_write(buf, &broadcast) == buf + 128);
  assert(mizu_mizt_check(buf, 132, &geom) == 0);
  assert(geom.contig == 0 && geom.numel == 6 && geom.data_bytes == 4);

  const int64_t empty_shape[] = { 2, 0, 3 };
  const mizu_tensor_desc empty = f32_desc(empty_shape, NULL, 3);
  assert(mizu_mizt_size(&empty, &span, NULL) == 128 && span == 0);
  /* the leading extents alone overflow int64: a caller cannot multiply */
  const int64_t huge_empty_shape[] = { INT64_C(1) << 62, 4, 0 };
  const mizu_tensor_desc huge_empty = f32_desc(huge_empty_shape, NULL, 3);
  int64_t numel = -1;
  assert(mizu_mizt_size(&huge_empty, &span, &numel) == 128 && span == 0 &&
         numel == 0);
  assert(mizu_mizt_write(buf, &empty) == buf + 128);
  assert(mizu_mizt_check(buf, 128, &geom) == 0);
  assert(geom.contig == 1 && geom.numel == 0 && geom.data_bytes == 0);
  assert(geom.strides[0] == 0 && geom.strides[1] == 3 && geom.strides[2] == 1);

  const uint8_t valid[][2] = {
    { MIZU_DL_INT, 8 }, { MIZU_DL_INT, 16 }, { MIZU_DL_INT, 32 },
    { MIZU_DL_INT, 64 }, { MIZU_DL_UINT, 8 }, { MIZU_DL_UINT, 16 },
    { MIZU_DL_UINT, 32 }, { MIZU_DL_UINT, 64 }, { MIZU_DL_FLOAT, 16 },
    { MIZU_DL_FLOAT, 32 }, { MIZU_DL_FLOAT, 64 }, { MIZU_DL_BFLOAT, 16 },
    { MIZU_DL_COMPLEX, 64 }, { MIZU_DL_COMPLEX, 128 }, { MIZU_DL_BOOL, 8 }
  };
  for (size_t i = 0; i < sizeof valid / sizeof *valid; i++) {
    mizu_tensor_desc desc = scalar;
    desc.code = valid[i][0];
    desc.bits = valid[i][1];
    assert(mizu_mizt_size(&desc, &span, NULL) == 64u + desc.bits / 8u &&
           span == desc.bits / 8);
    assert(mizu_mizt_write(buf, &desc) == buf + 64);
    assert(mizu_mizt_check(buf, mizu_mizt_size(&desc, NULL, NULL), &geom) == 0);
  }
}

static void descriptor_reject_tests(void) {
  const int64_t shape[] = { 2, 3 };
  const mizu_tensor_desc good = f32_desc(shape, NULL, 2);
  mizu_tensor_desc bad = good;
  unsigned char buf[152];
  int64_t span = -7;
  int64_t numel = -7;
  assert(mizu_mizt_size(NULL, &span, &numel) == 0 && span == -7 && numel == -7);
  assert(mizu_mizt_write(NULL, &good) == NULL);

  bad.lanes = 2;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  bad = good;
  bad.device_type = MIZU_DL_CUDA;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  bad = good;
  bad.device_id = 1;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  bad = good;
  bad.ndim = MIZU_TENSOR_NDIM_MAX + 1;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  bad = good;
  bad.flags = 1;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  bad = good;
  bad.home = 3;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  memset(buf, 0xA5, sizeof buf);
  assert(mizu_mizt_write(buf, &bad) == NULL);
  for (size_t i = 0; i < sizeof buf; i++) assert(buf[i] == 0xA5);
  bad = good;
  bad.shape = NULL;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);

  const int64_t negative_shape[] = { -1, 3 };
  bad = f32_desc(negative_shape, NULL, 2);
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  const int64_t negative_strides[] = { 3, -1 };
  bad = f32_desc(shape, negative_strides, 2);
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);

  const uint8_t invalid[][2] = {
    { 3, 8 }, { MIZU_DL_INT, 12 }, { MIZU_DL_UINT, 0 },
    { MIZU_DL_FLOAT, 8 }, { MIZU_DL_BFLOAT, 32 },
    { MIZU_DL_COMPLEX, 32 }, { MIZU_DL_BOOL, 16 }
  };
  for (size_t i = 0; i < sizeof invalid / sizeof *invalid; i++) {
    bad = f32_desc(NULL, NULL, 0);
    bad.code = invalid[i][0];
    bad.bits = invalid[i][1];
    assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  }
  assert(span == -7);

  const int64_t numel_overflow[] = { INT64_MAX, 2 };
  bad = f32_desc(numel_overflow, NULL, 2);
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  const int64_t huge[] = { INT64_MAX };
  const int64_t zero_stride[] = { 0 };
  bad = f32_desc(huge, zero_stride, 1);
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  const int64_t span_shape[] = { INT64_MAX, 1 };
  const int64_t span_strides[] = { 3, 0 };
  bad = f32_desc(span_shape, span_strides, 2);
  bad.code = MIZU_DL_BOOL;
  bad.bits = 8;
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
  const int64_t two[] = { 2 };
  const int64_t huge_stride[] = { INT64_MAX };
  bad = f32_desc(two, huge_stride, 1);
  assert(mizu_mizt_size(&bad, &span, NULL) == 0);
}

static void expect_wire_reject(const unsigned char *good, size_t size,
                               size_t off, const void *value, size_t width) {
  unsigned char *copy = malloc(size);
  assert(copy != NULL);
  memcpy(copy, good, size);
  memcpy(copy + off, value, width);
  mizu_mizt_geom geom;
  assert(mizu_mizt_check(copy, size, &geom) != 0);
  free(copy);
}

static void wire_reject_tests(const unsigned char *golden) {
  mizu_mizt_geom geom;
  assert(mizu_mizt_check(NULL, 152, &geom) != 0);
  assert(mizu_mizt_check(golden, 152, NULL) != 0);
  assert(mizu_mizt_check(golden, 63, &geom) != 0);
  assert(mizu_mizt_check(golden, 95, &geom) != 0);
  assert(mizu_mizt_check(golden, 151, &geom) != 0);

  uint32_t v32 = 0;
  expect_wire_reject(golden, 152, 0, &v32, 4);
  const uint8_t code = 3;
  expect_wire_reject(golden, 152, 4, &code, 1);
  const uint8_t bits = 8;
  expect_wire_reject(golden, 152, 5, &bits, 1);
  const uint16_t lanes = 2;
  expect_wire_reject(golden, 152, 6, &lanes, 2);
  v32 = MIZU_DL_CUDA;
  expect_wire_reject(golden, 152, 8, &v32, 4);
  v32 = 1;
  expect_wire_reject(golden, 152, 12, &v32, 4);
  v32 = 65;
  expect_wire_reject(golden, 152, 16, &v32, 4);
  v32 = 1;
  expect_wire_reject(golden, 152, 20, &v32, 4);
  int64_t v64 = 20;
  expect_wire_reject(golden, 152, 32, &v64, 8);
  v64 = -1;
  expect_wire_reject(golden, 152, 32, &v64, 8);
  const uint8_t home = 3;
  expect_wire_reject(golden, 152, 40, &home, 1);
  const uint8_t one = 1;
  expect_wire_reject(golden, 152, 41, &one, 1);
  expect_wire_reject(golden, 152, 63, &one, 1);
  v64 = -1;
  expect_wire_reject(golden, 152, 64, &v64, 8);
  expect_wire_reject(golden, 152, 80, &v64, 8);

  unsigned char copy[152];
  memcpy(copy, golden, sizeof copy);
  memset(copy + 24, 0xA5, 8);
  assert(mizu_mizt_check(copy, sizeof copy, &geom) == 0);
}

static size_t make_stream(unsigned char *stream, const unsigned char *layout,
                          size_t layout_size) {
  stream[0] = MIZU_INTEROP_MAGIC;
  stream[1] = MIZU_IX_VERSION;
  stream[2] = MIZU_IX_TAG_TENSOR;
  memcpy(stream + 3, layout, layout_size);
  return 3 + layout_size;
}

static void stream_tests(const unsigned char *golden) {
  unsigned char raw[3 + 153 + 8];
  const size_t lead = (8 - ((uintptr_t) raw & 7)) & 7;
  unsigned char *stream = raw + lead;
  assert(((uintptr_t) stream & 7) == 0);
  size_t size = make_stream(stream, golden, 152);
  assert(((uintptr_t) (stream + 3) & 7) != 0);

  mizu_ix cur;
  mizu_ix_item item;
  assert(mizu_ix_open(&cur, stream, size) == MIZU_OK);
  assert(mizu_ix_next(&cur, &item) == MIZU_OK);
  assert(item.kind == MIZU_IX_TENSOR && item.type == MIZU_TYPE_TENSOR);
  assert(item.ptr == stream + 3 && item.count == 152);
  mizu_mizt_geom geom;
  assert(mizu_mizt_check(item.ptr, (size_t) item.count, &geom) == 0);
  assert(geom.total == 152);
  assert(mizu_ix_end(&cur) == MIZU_OK);

  stream[size] = 0;
  assert(mizu_ix_open(&cur, stream, size + 1) == MIZU_OK);
  assert(mizu_ix_next(&cur, &item) == MIZU_OK && item.count == 152);
  assert(mizu_ix_end(&cur) == MIZU_ERR);

  assert(mizu_ix_open(&cur, stream, size - 1) == MIZU_OK);
  assert(mizu_ix_next(&cur, &item) == MIZU_ERR);

  assert(mizu_ix_open(&cur, stream, 3 + 63) == MIZU_OK);
  assert(mizu_ix_next(&cur, &item) == MIZU_ERR);

  assert(mizu_ix_open(&cur, stream, 3) == MIZU_OK);
  assert(mizu_ix_next(&cur, &item) == MIZU_ERR);

  size = make_stream(stream, golden, 152);
  stream[3 + 41] = 1;
  assert(mizu_ix_open(&cur, stream, size) == MIZU_OK);
  assert(mizu_ix_next(&cur, &item) == MIZU_ERR);
}

static void put_entry(unsigned char *list, int64_t i, int64_t data_offset,
                      int64_t data_size, int32_t sexptype, int32_t attrs_size,
                      int64_t length) {
  unsigned char *dir = list + MIZU_MIZL_ENTRY_OFF(i);
  put64(dir, MIZU_MIZL_DATA_OFFSET_OFF, data_offset);
  put64(dir, MIZU_MIZL_DATA_SIZE_OFF, data_size);
  put32(dir, MIZU_MIZL_SEXPTYPE_OFF, (uint32_t) sexptype);
  put32(dir, MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF, (uint32_t) attrs_size);
  put64(dir, MIZU_MIZL_LENGTH_OFF, length);
}

enum { LIST_SIZE = 388, LIST_A = 128, LIST_B = 320 };

static void make_list(unsigned char *list, const unsigned char *golden) {
  memset(list, 0, LIST_SIZE);
  put32(list, 0, MIZU_MAGIC_LIST);
  put32(list, MIZU_MIZL_COUNT_OFF, 2);
  memcpy(list + LIST_A, golden, 152);
  const mizu_tensor_desc scalar = f32_desc(NULL, NULL, 0);
  assert(mizu_mizt_write(list + LIST_B, &scalar) == list + LIST_B + 64);
  put_entry(list, 0, LIST_A, 152, MIZU_TYPE_TENSOR, 0, 6);
  put_entry(list, 1, LIST_B, 68, MIZU_TYPE_TENSOR, 0, 1);
}

static void expect_leaf_reject(const unsigned char *golden, int64_t data_offset,
                               int64_t data_size, int32_t sexptype,
                               int32_t attrs_size, int64_t length,
                               int entry_ok) {
  unsigned char list[LIST_SIZE];
  make_list(list, golden);
  put_entry(list, 0, data_offset, data_size, sexptype, attrs_size, length);
  mizu_mizl_entry entry;
  mizu_mizt_geom geom;
  if (mizu_mizl_elem(list, sizeof list, 0, &entry) != 0) {
    assert(!entry_ok);
    return;
  }
  assert(entry_ok);
  assert(mizu_mizl_tensor(list, sizeof list, &entry, &geom) != 0);
}

static void list_leaf_tests(const unsigned char *golden) {
  unsigned char list[LIST_SIZE];
  make_list(list, golden);
  int64_t n, attrs_off, attrs_size, valid[2];
  assert(mizu_mizl_check(list, sizeof list, &n, &attrs_off, &attrs_size,
                         valid) == 0 && n == 2);
  mizu_mizl_entry entry;
  mizu_mizt_geom geom;
  assert(mizu_mizl_elem(list, sizeof list, 0, &entry) == 0);
  assert(entry.sexptype == MIZU_TYPE_TENSOR && entry.valid[0] == 0 &&
         entry.valid[1] == 0);
  assert(mizu_mizl_tensor(list, sizeof list, &entry, &geom) == 0);
  assert(geom.total == 152 && geom.numel == 6 && geom.data == list + 256);
  assert(mizu_mizl_elem(list, sizeof list, 1, &entry) == 0);
  assert(mizu_mizl_tensor(list, sizeof list, &entry, &geom) == 0);
  assert(geom.total == 68 && geom.numel == 1 &&
         geom.data == list + LIST_B + 64);

  assert(mizu_mizl_tensor(NULL, sizeof list, &entry, &geom) != 0);
  assert(mizu_mizl_tensor(list, sizeof list, NULL, &geom) != 0);
  assert(mizu_mizl_tensor(list, sizeof list, &entry, NULL) != 0);
  assert(mizu_mizl_tensor(list, LIST_B + 67, &entry, &geom) != 0);

  expect_leaf_reject(golden, LIST_A, 152,
                     MIZU_TYPE_TENSOR | (int32_t) MIZU_MIZL_S4, 0, 6, 0);
  expect_leaf_reject(golden, LIST_A, 152, MIZU_TYPE_TENSOR, 8, 6, 0);
  expect_leaf_reject(golden, LIST_A, 152, MIZU_TYPE_TENSOR, 0, -1, 0);
  expect_leaf_reject(golden, LIST_A, 63, MIZU_TYPE_TENSOR, 0, 6, 0);
  expect_leaf_reject(golden, LIST_A, 151, MIZU_TYPE_TENSOR, 0, 6, 1);
  expect_leaf_reject(golden, LIST_A, 192, MIZU_TYPE_TENSOR, 0, 6, 1);
  expect_leaf_reject(golden, LIST_A, 152, MIZU_TYPE_TENSOR, 0, 5, 1);
  expect_leaf_reject(golden, 192, 152, MIZU_TYPE_TENSOR, 0, 6, 1);
  expect_leaf_reject(golden, LIST_A, 152, MIZU_TYPE_RAW, 0, 6, 1);

  make_list(list, golden);
  list[LIST_A + 5] = 8;
  assert(mizu_mizl_elem(list, sizeof list, 0, &entry) == 0);
  assert(mizu_mizl_tensor(list, sizeof list, &entry, &geom) != 0);
}

enum { STAGE_NORMAL, STAGE_WRONG_REGION, STAGE_ROLLBACK, STAGE_TWICE };
static mizu_tensor_desc stage_desc;
static uint32_t stage_caps;
static int stage_mode;
static mizu_status stage_rc;
static mizu_slot_hdr stage_hdr;
static unsigned char stage_name[MIZU_NAME_MAX];

static int tensor_stage_fn(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                           uint32_t inline_max, mizu_handle *h, void *ctx) {
  (void) obj;
  (void) inline_max;
  (void) ctx;
  mizu_shm *shm;
  void *data;
  stage_rc = mizu_tensor_begin(h, &stage_desc, stage_caps, hdr, payload, &shm,
                               &data);
  if (stage_rc != MIZU_OK) {
    assert(shm == NULL && data == NULL);
    return 1;
  }
  assert(data == (unsigned char *) mizu_shm_addr(shm) + 128);
  if (stage_mode == STAGE_WRONG_REGION) {
    stage_rc = mizu_stage_retain_zc(h, NULL);
    assert(stage_rc == MIZU_ERR && mizu_zc_refcount(shm) == 0);
    return 1;
  }
  if (stage_mode == STAGE_ROLLBACK) {
    mizu_stage_rollback(h);
    stage_rc = mizu_stage_retain_zc(h, shm);
    assert(stage_rc == MIZU_ERR);
    return 1;
  }
  int64_t span;
  assert(mizu_mizt_size(&stage_desc, &span, NULL) != 0);
  for (int64_t i = 0; i < span; i++)
    ((unsigned char *) data)[i] = (unsigned char) i;
  stage_rc = mizu_stage_retain_zc(h, shm);
  if (stage_rc != MIZU_OK) return 1;
  if (stage_mode == STAGE_TWICE) {
    stage_rc = mizu_stage_retain_zc(h, shm);
    assert(stage_rc == MIZU_ERR && mizu_zc_refcount(shm) == 1);
    return 1;
  }
  stage_hdr = *hdr;
  memcpy(stage_name, payload, hdr->len);
  return 0;
}

static void region_name(char name[MIZU_NAME_MAX + 1]) {
  memset(name, 0, MIZU_NAME_MAX + 1);
  memcpy(name, stage_name, stage_hdr.len);
}

static void consume_bytes(mizu_channel *peer) {
  void *obj = NULL;
  assert(mizu_channel_recv(peer, &obj, 1000) == MIZU_ERR && obj == NULL);
}

static void staging_tests(void) {
  mizu_binding bytesb, binding;
  mizu_binding_bytes(&bytesb);
  binding = bytesb;
  binding.stage = tensor_stage_fn;
  binding.ident = MIZU_IDENT(MIZU_LANG_BYTES, MIZU_CAP_MIZT);
  mizu_channel_opts opts;
  mizu_channel_opts_init(&opts);
  opts.capacity = 8;
  opts.slot_size = 256;
  mizu_channel *host = NULL, *peer = NULL;
  assert(mizu_channel_create(&host, &opts, &binding) == MIZU_OK);
  char token[64];
  assert(mizu_channel_token(host, token, sizeof token) == MIZU_OK);
  assert(mizu_channel_attach(&peer, token, &bytesb) == MIZU_OK);
  assert(mizu_channel_ready_set(peer) == MIZU_OK);
  assert(mizu_channel_ready_wait(host, 5000) == MIZU_OK);

  const int64_t shape[] = { 2, 3 };
  stage_desc = f32_desc(shape, NULL, 2);
  stage_mode = STAGE_NORMAL;
  stage_caps = 0;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_ERR);
  assert(stage_rc == MIZU_ERR && mizu_handle_keep_out(mizu_handle_of(host)) == 0);
  stage_caps = MIZU_CAP_MIZT;
  mizu_handle_of(host)->fl.churn = 1;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_ERR);
  assert(stage_rc == MIZU_ERR && mizu_handle_keep_out(mizu_handle_of(host)) == 0);
  mizu_handle_of(host)->fl.churn = 0;
  stage_desc.home = 3;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_ERR);
  assert(stage_rc == MIZU_ERR && mizu_handle_keep_out(mizu_handle_of(host)) == 0);
  stage_desc.home = 1;

  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_OK);
  assert(stage_rc == MIZU_OK && stage_hdr.kind == MIZU_KIND_SHM_VEC);
  assert(mizu_aux_type(stage_hdr.aux) == MIZU_TYPE_TENSOR);
  assert(mizu_aux_hi(stage_hdr.aux) == 152);
  char name[MIZU_NAME_MAX + 1];
  region_name(name);
  mizu_shm *view = NULL;
  assert(mizu_shm_open_view(&view, name) == MIZU_OK);
  mizu_mizt_geom geom;
  assert(mizu_mizt_check(mizu_shm_addr(view), mizu_shm_size(view), &geom) == 0);
  assert(geom.total == 152);
  for (int64_t i = 0; i < geom.data_bytes; i++)
    assert(geom.data[i] == (unsigned char) i);
  ((unsigned char *) geom.data)[0] = 99;
  assert(((unsigned char *) mizu_shm_addr(view))[128] == 99);
  mizu_zc_unref(view);
  mizu_shm_close(view, 0);
  consume_bytes(peer);

  stage_mode = STAGE_WRONG_REGION;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_ERR);
  assert(stage_rc == MIZU_ERR && mizu_handle_keep_out(mizu_handle_of(host)) == 0);
  stage_mode = STAGE_TWICE;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_ERR);
  assert(stage_rc == MIZU_ERR && mizu_handle_keep_out(mizu_handle_of(host)) == 0);
  stage_mode = STAGE_ROLLBACK;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_ERR);
  assert(stage_rc == MIZU_ERR && mizu_handle_keep_out(mizu_handle_of(host)) == 0);
  stage_mode = STAGE_NORMAL;
  assert(mizu_channel_send(host, &(mizu_bytes) { NULL, 0 }) == MIZU_OK);
  consume_bytes(peer);

  mizu_channel_destroy(host);
  mizu_channel_destroy(peer);
}

int main(void) {
  unsigned char golden[152];
  golden_tests(golden);
  shape_tests();
  descriptor_reject_tests();
  wire_reject_tests(golden);
  stream_tests(golden);
  list_leaf_tests(golden);
  staging_tests();
  printf("test_tensor: OK\n");
  return 0;
}
