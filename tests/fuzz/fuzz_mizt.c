/* Fuzz tier: MIZT headers and shape/stride geometry at direct and
   deliberately unaligned addresses. Run via `make test-fuzz`. */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mizu_ext.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  mizu_mizt_geom geom;
  (void) mizu_mizt_check(data, size, &geom);
  if (size > FUZZ_MAX_LEN) return 0;
  uint8_t buf[FUZZ_MAX_LEN + 1];
  memcpy(buf + 1, data, size);
  (void) mizu_mizt_check(buf + 1, size, &geom);
  return 0;
}
