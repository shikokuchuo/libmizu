#include "mizu.h"

int main(void) {
  mizu_shm *shm = NULL;
  if (mizu_shm_create(&shm, 4096) != MIZU_OK) return 1;
  mizu_shm_close(shm, 1);
  return 0;
}
