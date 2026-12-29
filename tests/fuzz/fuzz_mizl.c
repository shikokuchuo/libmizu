/* Fuzz tier: the MIZL directory parser (mizu_mizl_check + mizu_mizl_elem +
   mizu_mizl_table + mizu_mizl_tensor).
   A producer dying mid-layout-write leaves a torn directory; every entry
   check — alignment and extent, the attrs tail, the listed tag, the
   remote leaf's span bounds and claim rows, a tensor leaf's embedded
   layout — must fail cleanly.
   libFuzzer harness; run as short fixed-seed ASan+UBSan bursts via
   `make test-fuzz`. */

#include <stddef.h>
#include <stdint.h>

#include "mizu_ext.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  int64_t n = 0, aoff = 0, asz = 0, valid[2], table[2];
  if (mizu_mizl_table(data, size, table) == 0 && table[0] != 0) {
    volatile uint8_t first = data[table[0] + 8];
    volatile uint8_t last = data[table[0] + 8 + table[1] - 1];
    (void) first;
    (void) last;
  }
  if (mizu_mizl_check(data, size, &n, &aoff, &asz, valid) != 0)
    return 0;
  mizu_mizl_entry e;
  mizu_mizt_geom geom;
  for (int64_t i = 0; i < n; i++) {
    if (mizu_mizl_elem(data, size, i, &e) != 0 ||
        mizu_mizl_tensor(data, size, &e, &geom) != 0 || geom.data_bytes == 0)
      continue;
    volatile uint8_t first = geom.data[0];
    volatile uint8_t last = geom.data[geom.data_bytes - 1];
    (void) first;
    (void) last;
  }
  return 0;
}
