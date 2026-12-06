#ifndef MIZU_TEST_UTIL_H
#define MIZU_TEST_UTIL_H

#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>

/* RLIMIT_NOFILE caps the fd value, not the count of open fds: with holes
   in the fd space, exactly k coexisting new fds means the soft limit one
   past the k-th free value (the k-th free value itself for k = 0).
   Recomputed per level: failed creates return fds to the holes. */
static inline rlim_t rlim_for_free(int k) {
  int free_n = 0;
  for (int i = 0; i < 65536; i++) {
    if (fcntl(i, F_GETFD) != -1) continue;
    if (k == 0) return (rlim_t) i;
    if (free_n + 1 == k) return (rlim_t) i + 1;
    free_n++;
  }
  return (rlim_t) -1;
}
#endif

#endif
