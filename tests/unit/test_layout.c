/* Unit tier: the mizu_mizh_ / mizu_mizs_ / mizu_mizl_ layout checks
   (accept written regions, reject truncated or corrupt ones), the
   validity-section setter, the string-block geometry, and the NA
   build/apply primitives. Hand-stamped byte layouts and the canonical
   literal fixtures stand in for the bindings' writers. Assert-based; run
   via `make test` from the repo root (fixture paths are relative). */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mizu_ext.h"
#include "test_fixture.h"

static void put32(unsigned char *base, size_t off, uint32_t v) {
  memcpy(base + off, &v, 4);
}

static void put64(unsigned char *base, size_t off, int64_t v) {
  memcpy(base + off, &v, 8);
}

static void flags_word(unsigned char *base, uint32_t flags) {
  put32(base, MIZU_HDR_FLAGS_OFF, flags);
}

enum { FIX_SIZE = 576, FIX_TABLE = 448, FIX_BITMAP = 512 };

/* A two-entry MIZL region: REAL(3) leaf at 128, STR(2) block at 192, an
   optional validity table and bitmap at the fixture offsets. */
static void write_mizl(unsigned char *base) {
  memset(base, 0, FIX_SIZE);
  put32(base, 0, MIZU_MAGIC_LIST);
  put32(base, MIZU_MIZL_COUNT_OFF, 2);
  put64(base, MIZU_MIZL_ATTRS_OFF, 384);
  put64(base, MIZU_MIZL_ATTRS_SIZE_OFF, 0);
  mizu_mizl_entry e0 = { 128, 24, MIZU_TYPE_REAL, 0, 3, { 0, 0 } };
  memcpy(base + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_OFFSET_OFF,
         &e0.data_offset, 8);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF,
         &e0.data_size, 8);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF,
         &e0.sexptype, 4);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF,
         &e0.attrs_size, 4);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_LENGTH_OFF,
         &e0.length, 8);
  const int64_t str_size = mizu_mizs_geometry(2).data + 5;
  mizu_mizl_entry e1 = { 192, str_size, MIZU_TYPE_STR, 0, 2, { 0, 0 } };
  memcpy(base + MIZU_MIZL_ENTRY_OFF(1) + MIZU_MIZL_DATA_OFFSET_OFF,
         &e1.data_offset, 8);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(1) + MIZU_MIZL_DATA_SIZE_OFF,
         &e1.data_size, 8);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(1) + MIZU_MIZL_SEXPTYPE_OFF,
         &e1.sexptype, 4);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(1) + MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF,
         &e1.attrs_size, 4);
  memcpy(base + MIZU_MIZL_ENTRY_OFF(1) + MIZU_MIZL_LENGTH_OFF,
         &e1.length, 8);
}

static void mizh_tests(void) {
  unsigned char r[192];
  memset(r, 0xAA, sizeof r);
  mizu_mizh_write(r, MIZU_TYPE_REAL, 3);
  int type = 0;
  int64_t n = 0, valid[2] = { 1, 1 };
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) == 0);
  assert(type == MIZU_TYPE_REAL && n == 3);
  assert(valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_ABSENT);

  assert(mizu_mizh_check(r, MIZU_HEADER_SIZE - 1, &type, &n, valid) != 0);
  /* the root-table bit and locator reject outside MIZL; unknown bits reject */
  flags_word(r, MIZU_HDR_FLAG_MIZL_TABLE);
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  flags_word(r, 4u);
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  flags_word(r, 0u);
  put64(r, MIZU_MIZL_TABLE_OFF, 64);
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  put64(r, MIZU_MIZL_TABLE_OFF, 0);
  flags_word(r, MIZU_HDR_FLAG_S4);
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) == 0);
  flags_word(r, 0u);

  mizu_mizh_validity_set(r, MIZU_VALID_ABSENT, MIZU_VALID_NA_FREE);
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) == 0 &&
         valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_NA_FREE);
  mizu_mizh_validity_set(r, 0, 1);              /* {0, count} is neither */
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  mizu_mizh_validity_set(r, 8, 0);              /* misaligned offset */
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  mizu_mizh_validity_set(r, 4096, 0);           /* out of region */
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  mizu_mizh_validity_set(r, 192, 0);            /* 1 bitmap byte needed */
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  mizu_mizh_validity_set(r, 128, 4);            /* count past n */
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) != 0);
  mizu_mizh_validity_set(r, 128, 1);            /* fits: 64 + 24 + 64 */
  assert(mizu_mizh_check(r, sizeof r, &type, &n, valid) == 0 &&
         valid[0] == 128 && valid[1] == 1);
}

static void mizs_tests(void) {
  mizu_mizs_geom g2 = mizu_mizs_geometry(2);

  unsigned char r[320];
  memset(r, 0, sizeof r);
  const int64_t str_size = g2.data + 5;         /* "hello" packed */
  put32(r, 0, MIZU_MAGIC_STR);
  put32(r, MIZU_MIZS_ATTRS_OFF, 7);
  put64(r, MIZU_MIZS_COUNT_OFF, 2);
  put64(r, MIZU_MIZS_STR_SIZE_OFF, str_size);
  int64_t n = 0, block = 0, attrs = 0;
  assert(mizu_mizs_check(r, 64 + str_size + 7, &n, &block, &attrs) == 0);
  assert(n == 2 && block == str_size && attrs == 7);

  assert(mizu_mizs_check(r, 63, &n, &block, &attrs) != 0);
  flags_word(r, 4u);                            /* an unknown bit */
  assert(mizu_mizs_check(r, 64 + str_size + 7, &n, &block, &attrs) != 0);
  flags_word(r, MIZU_HDR_FLAG_MIZL_TABLE);
  assert(mizu_mizs_check(r, 64 + str_size + 7, &n, &block, &attrs) != 0);
  flags_word(r, 0u);
  put64(r, MIZU_MIZL_TABLE_OFF, 64);
  assert(mizu_mizs_check(r, 64 + str_size + 7, &n, &block, &attrs) != 0);
  put64(r, MIZU_MIZL_TABLE_OFF, 0);
  /* the block end and the attrs end against the region */
  assert(mizu_mizs_check(r, 64 + str_size + 6, &n, &block, &attrs) != 0);
  put64(r, MIZU_MIZS_STR_SIZE_OFF, g2.data - 1); /* fixed sections short */
  assert(mizu_mizs_check(r, sizeof r, &n, &block, &attrs) != 0);
  put64(r, MIZU_MIZS_STR_SIZE_OFF, 64 + str_size + 7); /* block past region */
  assert(mizu_mizs_check(r, 64 + str_size + 7, &n, &block, &attrs) != 0);
}

static void mizl_tests(void) {
  unsigned char r[FIX_SIZE];
  write_mizl(r);
  int64_t n = 0, aoff = 0, asz = 0, valid[2] = { 1, 1 };
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0);
  assert(n == 2 && aoff == 384 && asz == 0);
  assert(valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_ABSENT);

  mizu_mizl_entry e;
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) == 0);
  assert(e.data_offset == 128 && e.data_size == 24 &&
         e.sexptype == MIZU_TYPE_REAL && e.length == 3 &&
         e.valid[0] == MIZU_VALID_ABSENT && e.valid[1] == MIZU_VALID_ABSENT);
  assert(mizu_mizl_elem(r, sizeof r, 1, &e) == 0);
  assert(e.sexptype == MIZU_TYPE_STR && e.length == 2);
  assert(mizu_mizl_elem(r, sizeof r, 2, &e) != 0);   /* past n */

  /* a misaligned directory data_offset rejects, in both calls */
  put64(r, MIZU_MIZL_ENTRY_OFF(0), 136);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) != 0);
  put64(r, MIZU_MIZL_ENTRY_OFF(0), 128);

  flags_word(r, 0x80000000u);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  flags_word(r, 0u);

  /* an unlisted sexptype rejects; the S4 bit rides the tag */
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF, 7);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF,
        (uint32_t) MIZU_TYPE_REAL | MIZU_MIZL_S4);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) == 0 &&
         (e.sexptype & MIZU_MIZL_S4) != 0);
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF, MIZU_TYPE_REAL);

  /* a well-formed remote leaf (tag 33): the span is the identifier, and
     length / attrs_size describe the referenced column as resolved */
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF, 20);
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF, MIZU_MIZL_TAG_REMOTE);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_LENGTH_OFF, 1000000);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) == 0 &&
         e.sexptype == 33 && e.length == 1000000);
  /* attrs past the span: the factor case */
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF, 200);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0);
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_ENTRY_ATTRS_SIZE_OFF, 0);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF, 0);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF, 256);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF, 20);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_LENGTH_OFF, -1);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_LENGTH_OFF, 1000000);
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF,
        MIZU_MIZL_TAG_REMOTE | MIZU_MIZL_S4);                         /* S4 bit set */
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF, MIZU_TYPE_REAL);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_DATA_SIZE_OFF, 24);
  put64(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_LENGTH_OFF, 3);

  /* the header validity table: {0, -1} covers every leaf */
  mizu_mizh_validity_set(r, MIZU_VALID_ABSENT, MIZU_VALID_NA_FREE);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0 &&
         valid[0] == MIZU_VALID_ABSENT && valid[1] == MIZU_VALID_NA_FREE);
  assert(mizu_mizl_elem(r, sizeof r, 1, &e) == 0 && e.valid[1] == MIZU_VALID_NA_FREE);

  /* a present table at 448: REAL leaf bitmap at 512, STR leaf {0, 0} */
  mizu_mizh_validity_set(r, FIX_TABLE, 1);
  put64(r, FIX_TABLE, FIX_BITMAP);
  put64(r, FIX_TABLE + 8, 1);
  put64(r, FIX_TABLE + 16, 0);
  put64(r, FIX_TABLE + 24, 0);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0 &&
         valid[0] == FIX_TABLE && valid[1] == 1);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) == 0 &&
         e.valid[0] == FIX_BITMAP && e.valid[1] == 1);
  assert(mizu_mizl_elem(r, sizeof r, 1, &e) == 0 &&
         e.valid[0] == MIZU_VALID_ABSENT && e.valid[1] == MIZU_VALID_ABSENT);

  /* a header total above the directory entry count is accepted... */
  mizu_mizh_validity_set(r, FIX_TABLE, 3);            /* 3 > n = 2, <= sum 3 */
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0);
  /* ...but not past the leaf-length sum */
  mizu_mizh_validity_set(r, FIX_TABLE, 4);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  mizu_mizh_validity_set(r, FIX_TABLE - 1, 1);  /* misaligned table */
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
  mizu_mizh_validity_set(r, FIX_TABLE, 1);

  /* a leaf entry: bitmap out of region, misaligned, count past length */
  put64(r, FIX_TABLE, 65536);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) != 0);
  put64(r, FIX_TABLE, FIX_SIZE);                      /* aligned but no room */
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) != 0);
  put64(r, FIX_TABLE, FIX_BITMAP + 1);                /* misaligned */
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) != 0);
  put64(r, FIX_TABLE, FIX_BITMAP);
  put64(r, FIX_TABLE + 8, 4);                             /* count past length 3 */
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) != 0);

  /* a remote leaf's table row is a {0,0} / {0,-1} claim alone — a bitmap
     offset is region-local and rejects at elem time */
  put32(r, MIZU_MIZL_ENTRY_OFF(0) + MIZU_MIZL_SEXPTYPE_OFF, MIZU_MIZL_TAG_REMOTE);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) != 0);   /* row {512, 4} */
  put64(r, FIX_TABLE, 0);
  put64(r, FIX_TABLE + 8, -1);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) == 0 &&
         e.valid[0] == MIZU_VALID_ABSENT && e.valid[1] == MIZU_VALID_NA_FREE);
  put64(r, FIX_TABLE + 8, 0);
  assert(mizu_mizl_elem(r, sizeof r, 0, &e) == 0 &&
         e.valid[0] == MIZU_VALID_ABSENT && e.valid[1] == MIZU_VALID_ABSENT);

  /* an all-remote tree: a remote column contributes no bitmap and no
     count to the header validity, so tallying one checks as corrupt */
  put32(r, MIZU_MIZL_ENTRY_OFF(1) + MIZU_MIZL_SEXPTYPE_OFF, MIZU_MIZL_TAG_REMOTE);
  mizu_mizh_validity_set(r, FIX_TABLE, 0);
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) == 0 &&
         valid[0] == FIX_TABLE && valid[1] == 0);
  assert(mizu_mizl_elem(r, sizeof r, 1, &e) == 0 &&
         e.valid[0] == MIZU_VALID_ABSENT && e.valid[1] == MIZU_VALID_ABSENT);
  mizu_mizh_validity_set(r, FIX_TABLE, 1);            /* remote nulls tallied */
  assert(mizu_mizl_check(r, sizeof r, &n, &aoff, &asz, valid) != 0);
}

static void layout_fixture_tests(void) {
  unsigned char r[512];
  size_t size = test_layout_fixture("mizs-two-utf8", r, sizeof r);
  assert(size == 259);
  int64_t n = 0, block = 0, attrs = 0;
  assert(mizu_mizs_check(r, size, &n, &block, &attrs) == 0);
  assert(n == 2 && block == 195 && attrs == 0 && r[64] == 0x03);
  int64_t offsets[3];
  memcpy(offsets, r + 128, sizeof offsets);
  assert(offsets[0] == 0 && offsets[1] == 1 && offsets[2] == 3);
  assert(r[192] == MIZU_CE_UTF8 && r[193] == MIZU_CE_UTF8);
  assert(memcmp(r + 256, "abc", 3) == 0);

  size = test_layout_fixture("mizh-int-named", r, sizeof r);
  assert(size == 111);
  int type = 0;
  int64_t valid[2] = { 1, 1 };
  assert(mizu_mizh_check(r, size, &type, &n, valid) == 0);
  assert(type == MIZU_TYPE_INT && n == 2 && valid[0] == 0 && valid[1] == 0);
  int32_t values[2];
  memcpy(values, r + 64, sizeof values);
  assert(values[0] == 7 && values[1] == 9);
  mizu_ix cur;
  assert(mizu_ix_open(&cur, r + 72, size - 72) == MIZU_OK);
  mizu_ix_item item;
  while (!cur.done) assert(mizu_ix_next(&cur, &item) == MIZU_OK);
  assert(mizu_ix_end(&cur) == MIZU_OK);

  size = test_layout_fixture("mizl-remote-leaf", r, sizeof r);
  assert(size == 192);
  int64_t aoff = 0;
  assert(mizu_mizl_check(r, size, &n, &aoff, &attrs, valid) == 0);
  assert(n == 1 && aoff == 192 && attrs == 0 && valid[0] == 0 && valid[1] == 0);
  mizu_mizl_entry e;
  assert(mizu_mizl_elem(r, size, 0, &e) == 0);
  assert(e.data_offset == 128 && e.data_size == 15 &&
         e.sexptype == MIZU_MIZL_TAG_REMOTE && e.attrs_size == 0 &&
         e.length == 3 && e.valid[0] == 0 && e.valid[1] == 0);
  assert(memcmp(r + e.data_offset, "/mizu_remote[1]", 15) == 0);
  int64_t table[2] = { -1, -1 };
  assert(mizu_mizl_table(r, size, table) == 0 && table[0] == 0 &&
         table[1] == 0);
  const mizu_mizl_entry plain = e;

  /* the directory readers neither read nor reject a root's table */
  size = test_layout_fixture("mizl-table", r, sizeof r);
  assert(size == 201);
  assert(mizu_mizl_check(r, size, &n, &aoff, &attrs, valid) == 0 && n == 1);
  assert(mizu_mizl_elem(r, size, 0, &e) == 0 &&
         memcmp(&e, &plain, sizeof e) == 0);
  assert(mizu_mizl_table(r, size, table) == 0 && table[0] == 192 &&
         table[1] == 1);
  assert(mizu_mizl_table(r, MIZU_HEADER_SIZE - 1, table) != 0);

  size = test_layout_fixture("mizl-table-zero-length", r, sizeof r);
  assert(size == 200);
  assert(mizu_mizl_table(r, size, table) != 0);
  size = test_layout_fixture("mizl-table-overlap", r, sizeof r);
  assert(size == 201);
  assert(mizu_mizl_table(r, size, table) != 0);

  /* the flag and the locator agree; unknown bits and misalignment reject */
  size = test_layout_fixture("mizl-table", r, sizeof r);
  put64(r, MIZU_MIZL_TABLE_OFF, 65);
  assert(mizu_mizl_table(r, size, table) != 0);
  put64(r, MIZU_MIZL_TABLE_OFF, 0);
  assert(mizu_mizl_table(r, size, table) != 0);
  put64(r, MIZU_MIZL_TABLE_OFF, 192);
  flags_word(r, 0);
  assert(mizu_mizl_table(r, size, table) != 0);
  flags_word(r, MIZU_HDR_FLAG_MIZL_TABLE | 4u);
  assert(mizu_mizl_table(r, size, table) != 0);
  flags_word(r, MIZU_HDR_FLAG_MIZL_TABLE | MIZU_HDR_FLAG_S4);
  assert(mizu_mizl_table(r, size, table) == 0 && table[0] == 192);

  /* the prefix and the stream against the region */
  size = test_layout_fixture("mizl-table", r, sizeof r);
  assert(mizu_mizl_table(r, 196, table) != 0);
  assert(mizu_mizl_table(r, 200, table) != 0);
  put64(r, MIZU_MIZL_TABLE_OFF, -64);
  assert(mizu_mizl_table(r, size, table) != 0);
  put64(r, MIZU_MIZL_TABLE_OFF, 192);
  put64(r, 192, -1);
  assert(mizu_mizl_table(r, size, table) != 0);
  put64(r, 192, 2);
  assert(mizu_mizl_table(r, size, table) != 0);
  put64(r, 192, INT64_MAX);
  assert(mizu_mizl_table(r, size, table) != 0);

  /* the lower bound is the directory end, 96 here: 64 rejects (the overlap
     fixture) and the first aligned offset past it passes */
  size = test_layout_fixture("mizl-table", r, sizeof r);
  put64(r, MIZU_MIZL_TABLE_OFF, 128);
  put64(r, 128, 1);
  assert(mizu_mizl_table(r, size, table) == 0 && table[0] == 128 &&
         table[1] == 1);

  size = test_layout_fixture("mizs-two-utf8", r, sizeof r);
  assert(mizu_mizl_table(r, size, table) != 0);
}

static uint64_t na_test_rng(uint64_t *state) {
  uint64_t x = *state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *state = x;
  return x * UINT64_C(0x2545F4914F6CDD1D);
}

static int na_test_real(uint64_t bits) {
  return ((bits >> 52) & 0x7FF) == 0x7FF && (uint32_t) bits == 0x7A2u;
}

static int na_test_at(int type, const unsigned char *src, uint64_t i) {
  uint64_t re, im;
  int32_t v32;
  int64_t v64;
  switch (type) {
  case MIZU_TYPE_LGL:
  case MIZU_TYPE_INT:
    memcpy(&v32, src + 4 * i, 4);
    return v32 == MIZU_NA_INT32;
  case MIZU_TYPE_REAL:
    memcpy(&re, src + 8 * i, 8);
    return na_test_real(re);
  case MIZU_TYPE_CPLX:
    memcpy(&re, src + 16 * i, 8);
    memcpy(&im, src + 16 * i + 8, 8);
    return na_test_real(re) || na_test_real(im);
  case MIZU_TYPE_INT64:
    memcpy(&v64, src + 8 * i, 8);
    return v64 == MIZU_NA_INT64;
  default:
    return 0;
  }
}

static uint64_t na_test_build_ref(int type, uint8_t *bitmap,
                                  const unsigned char *src, uint64_t n,
                                  uint64_t bit_off) {
  uint64_t nulls = 0;
  for (uint64_t i = 0; i < n; i++) {
    const uint64_t bit = bit_off + i;
    if (na_test_at(type, src, i)) {
      bitmap[bit >> 3] &= (uint8_t) ~(1u << (bit & 7));
      nulls++;
    } else {
      bitmap[bit >> 3] |= (uint8_t) (1u << (bit & 7));
    }
  }
  return nulls;
}

static void na_test_fill(int type, unsigned char *src, uint64_t n,
                         uint64_t *state, int density) {
  for (uint64_t i = 0; i < n; i++) {
    const uint64_t r = na_test_rng(state);
    const int na = density == 0 ? 0 :
      density == 1 ? (r % 100 == 0 || i == 63 || i == 64) :
      density == 2 ? (r & 1) != 0 : 1;
    switch (type) {
    case MIZU_TYPE_LGL:
    case MIZU_TYPE_INT: {
      uint32_t v = na ? (uint32_t) MIZU_NA_INT32 : (uint32_t) r;
      if (v == (uint32_t) MIZU_NA_INT32 && !na) v = 0;
      memcpy(src + 4 * i, &v, 4);
      break;
    }
    case MIZU_TYPE_REAL: {
      uint64_t v = na ? ((r & 8) != 0 ? MIZU_NA_REAL_BITS :
                                      UINT64_C(0x7FF00000000007A2)) : r;
      if (!na && (i & 7) == 0) v = UINT64_C(0x7FF8000000000001);
      if (na_test_real(v) && !na) v ^= 1;
      memcpy(src + 8 * i, &v, 8);
      break;
    }
    case MIZU_TYPE_CPLX: {
      uint64_t re = r, im = na_test_rng(state);
      if (na) {
        if (r % 3 != 1) re = MIZU_NA_REAL_BITS;
        if (r % 3 != 0) im = UINT64_C(0x7FF00000000007A2);
      }
      if (na_test_real(re) && !na) re ^= 1;
      if (na_test_real(im) && !na) im ^= 1;
      memcpy(src + 16 * i, &re, 8);
      memcpy(src + 16 * i + 8, &im, 8);
      break;
    }
    case MIZU_TYPE_INT64: {
      uint64_t v = na ? (uint64_t) MIZU_NA_INT64 : r;
      if (v == (uint64_t) MIZU_NA_INT64 && !na) v = 0;
      memcpy(src + 8 * i, &v, 8);
      break;
    }
    default:
      src[i] = (unsigned char) r;
      break;
    }
  }
}

static void na_build_differential(void) {
  static const int types[] = {
    MIZU_TYPE_LGL, MIZU_TYPE_INT, MIZU_TYPE_REAL, MIZU_TYPE_CPLX,
    MIZU_TYPE_INT64, MIZU_TYPE_RAW, MIZU_TYPE_STR
  };
  static const uint64_t lengths[] = {
    0, 1, 7, 8, 9, 63, 64, 65, 127, 128, 129
  };
  static const uint64_t offsets[] = {
    0, 1, 3, 7, 8, 9, 31, 32, 63, 64, 65, 127
  };
  union {
    uint64_t align;
    unsigned char bytes[129 * 16 + 1];
  } source;
  union {
    uint64_t align;
    unsigned char bytes[34];
  } actual, expected;
  uint64_t state = UINT64_C(0x9E3779B97F4A7C15);
  for (size_t t = 0; t < sizeof types / sizeof types[0]; t++) {
    for (size_t l = 0; l < sizeof lengths / sizeof lengths[0]; l++) {
      for (size_t o = 0; o < sizeof offsets / sizeof offsets[0]; o++) {
        for (int density = 0; density < 4; density++) {
          const uint64_t n = lengths[l], off = offsets[o];
          na_test_fill(types[t], source.bytes + 1, n, &state, density);
          const size_t bytes = (size_t) (off + n + 7) / 8;
          for (size_t k = 0; k < bytes + 2; k++)
            actual.bytes[k] = expected.bytes[k] =
              (unsigned char) na_test_rng(&state);
          const uint64_t got = mizu_na_build(
            types[t], actual.bytes + 1, source.bytes + 1, n, off);
          const uint64_t want = na_test_build_ref(
            types[t], expected.bytes + 1, source.bytes + 1, n, off);
          assert(got == want);
          assert(memcmp(actual.bytes, expected.bytes, bytes + 2) == 0);
        }
      }
    }
  }
}

static void na_tests(void) {
  uint8_t bm[8];

  /* INT / LGL share the INT32_MIN sentinel; build writes set and clear */
  int32_t vi[4] = { 1, INT32_MIN, -7, INT32_MIN };
  memset(bm, 0xFF, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_INT, bm, vi, 4, 0) == 2);
  assert(bm[0] == 0xF5);                        /* bits 1, 3 cleared */
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_LGL, bm, vi, 4, 0) == 2);
  assert(bm[0] == 0x05);                        /* bits 0, 2 set */
  int32_t di[4] = { 0, 0, 0, 0 };
  assert(mizu_na_apply(MIZU_TYPE_INT, di, vi, bm, 4) == 2);
  assert(memcmp(di, vi, sizeof di) == 0);

  /* REAL: the NA_real_ payload is discriminated from other NaNs, in
     either quiet-bit form (R's verbatim NA_real_ is the clear-bit
     twin) */
  uint64_t vr[6] = { 0x3FF0000000000000ULL,     /* 1.0 */
                     MIZU_NA_REAL_BITS,
                     0x7FF8000000000001ULL,     /* another NaN payload */
                     0x7FF00000000007A2ULL,     /* R's verbatim NA_real_ */
                     0x7FF80000000007A2ULL,     /* the quiet-bit twin */
                     0x7FF0000000000000ULL };   /* a plain NaN: a value */
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_REAL, bm, vr, 6, 0) == 3);
  assert(bm[0] == 0x25);                        /* bits 0, 2, 5 set */
  double dr[6];
  assert(mizu_na_apply(MIZU_TYPE_REAL, dr, vr, bm, 6) == 3);
  /* present elements verbatim; the nulls the canonical sentinel */
  uint64_t w;
  memcpy(&w, &dr[0], 8);
  assert(w == vr[0]);
  memcpy(&w, &dr[2], 8);
  assert(w == vr[2]);
  memcpy(&w, &dr[5], 8);
  assert(w == vr[5]);
  memcpy(&w, &dr[1], 8);
  assert(w == MIZU_NA_REAL_BITS);
  memcpy(&w, &dr[3], 8);
  assert(w == MIZU_NA_REAL_BITS);
  memcpy(&w, &dr[4], 8);
  assert(w == MIZU_NA_REAL_BITS);
  uint64_t signs[3] = { UINT64_C(0xFFF12345000007A2),
                        UINT64_C(0x7FF12345000007A2),
                        UINT64_C(0x7FF12345000007A3) };
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_REAL, bm, signs, 3, 0) == 2);
  assert(bm[0] == 0x04);

  /* CPLX: either part carrying the payload */
  uint64_t vc[4] = { MIZU_NA_REAL_BITS, 0,      /* re NA */
                     0x7FF8000000000001ULL, 0x3FF0000000000000ULL };
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_CPLX, bm, vc, 2, 0) == 1);
  assert(bm[0] == 0x02);                        /* element 0 null, 1 ok */
  uint64_t dc[4] = { 0, 0, 0, 0 };
  assert(mizu_na_apply(MIZU_TYPE_CPLX, dc, vc, bm, 2) == 1);
  /* the canonical sentinel writes both parts; other elements verbatim */
  assert(dc[0] == MIZU_NA_REAL_BITS && dc[1] == MIZU_NA_REAL_BITS &&
         dc[2] == vc[2] && dc[3] == vc[3]);

  /* INT64_MIN, and a bit_off build */
  int64_t vx[3] = { 5, INT64_MIN, -9 };
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_INT64, bm, vx, 3, 3) == 1);
  assert(bm[0] == 0x28);                        /* bits 3 and 5 set */
  int64_t dx[3] = { 0, 0, 0 };
  uint8_t one[1] = { 0x06 };                    /* element 0 null, 1, 2 ok */
  assert(mizu_na_apply(MIZU_TYPE_INT64, dx, vx, one, 3) == 1);
  assert(dx[0] == INT64_MIN && dx[1] == INT64_MIN && dx[2] == -9);

  /* RAW has no missing sentinel: all-present, never a null */
  uint8_t vraw[3] = { 0, 1, 255 };
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_RAW, bm, vraw, 3, 0) == 0);
  assert(bm[0] == 0x07);

  int32_t src[5] = { INT32_MIN, 2, INT32_MIN, 4, 5 };
  int32_t dst[5] = { 0, 0, 0, 0, 0 };
  memset(bm, 0, sizeof bm);
  assert(mizu_na_build(MIZU_TYPE_INT, bm, src, 5, 0) == 2);
  assert(mizu_na_apply(MIZU_TYPE_INT, dst, src, bm, 5) == 2);
  assert(memcmp(dst, src, sizeof dst) == 0);
}

int main(void) {
  mizh_tests();
  mizs_tests();
  mizl_tests();
  layout_fixture_tests();
  na_tests();
  na_build_differential();
  printf("test_layout: OK\n");
  return 0;
}
