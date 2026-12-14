/* Bench: sentinel-to-validity bitmap builds. A registered group source
   (see bench.h): the public headers only, fixed element counts, report-only.
   A regression verdict comes only from `tools/bench.py ab`. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mizu.h"
#include "mizu_ext.h"

#ifdef _WIN32

int main(void) {
  puts("bench_na: skipped on Windows");
  return 0;
}

#else

#include "bench.h"

enum { N = 1 << 20, OPS = 256 * N };

static int type;
static void *values;
static uint8_t *bitmap;
static uint64_t expected;

static void teardown(void) {
  free(values);
  free(bitmap);
  values = NULL;
  bitmap = NULL;
}

static int setup(int t, int null_1pct) {
  const size_t width = t == MIZU_TYPE_INT ? 4 : 8;
  type = t;
  expected = null_1pct ? (N + 99) / 100 : 0;
  values = malloc((size_t) N * width);
  bitmap = malloc(N / 8);
  if (values == NULL || bitmap == NULL) {
    teardown();
    return 1;
  }
  for (size_t i = 0; i < N; i++) {
    const int na = null_1pct && i % 100 == 0;
    if (t == MIZU_TYPE_INT) {
      const int32_t v = na ? MIZU_NA_INT32 : (int32_t) i;
      memcpy((unsigned char *) values + 4 * i, &v, 4);
    } else if (t == MIZU_TYPE_REAL) {
      const uint64_t v = na ? MIZU_NA_REAL_BITS :
                            UINT64_C(0x3FF0000000000000) + i;
      memcpy((unsigned char *) values + 8 * i, &v, 8);
    } else {
      const int64_t v = na ? MIZU_NA_INT64 : (int64_t) i;
      memcpy((unsigned char *) values + 8 * i, &v, 8);
    }
  }
  return 0;
}

#define SETUP(name, t, null_1pct) \
  static int name(void) { return setup(t, null_1pct); }

SETUP(setup_int32_clean, MIZU_TYPE_INT, 0)
SETUP(setup_int32_null, MIZU_TYPE_INT, 1)
SETUP(setup_real_clean, MIZU_TYPE_REAL, 0)
SETUP(setup_real_null, MIZU_TYPE_REAL, 1)
SETUP(setup_int64_clean, MIZU_TYPE_INT64, 0)
SETUP(setup_int64_null, MIZU_TYPE_INT64, 1)

static int run_build(size_t ops) {
  uint64_t nulls = 0;
  for (size_t done = 0; done < ops; done += N)
    nulls += mizu_na_build(type, bitmap, values, N, 0);
  return nulls != expected * (ops / N);
}

#define NA_ROW(tname, dname, setup_fn)                                     \
  { "na.build." tname "." dname, "na.build." tname,                       \
    "na_build_" tname "_" dname, "ns/element", 0, 1e9, OPS,              \
    { "na", NULL }, "build a " dname " " tname " validity bitmap",       \
    setup_fn, run_build, teardown }

static const bench_row rows[] = {
  NA_ROW("int32", "clean", setup_int32_clean),
  NA_ROW("int32", "null_1pct", setup_int32_null),
  NA_ROW("real", "clean", setup_real_clean),
  NA_ROW("real", "null_1pct", setup_real_null),
  NA_ROW("int64", "clean", setup_int64_clean),
  NA_ROW("int64", "null_1pct", setup_int64_null),
};

int main(int argc, char **argv) {
  return bench_main(argc, argv, rows, sizeof(rows) / sizeof(rows[0]));
}

#endif
