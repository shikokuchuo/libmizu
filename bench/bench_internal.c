/* Bench: parker wake latency, and the spill free-list recycle against
   a fresh region create. Report-only: both drive internal.h functions
   with no public equivalent, and a wake is a tail latency, not a mean
   per operation, so neither joins the managed registry (no bench.h).
   Their figures support no regression verdict and no durable
   before/after claim. POSIX (pthread); a stub elsewhere. `make bench`. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

#ifdef _WIN32

int main(void) {
  puts("bench_internal: skipped on Windows (pthread-based)");
  return 0;
}

#else

#include <pthread.h>
#include <time.h>

static _Atomic int stop_flag;

static int cmp_double(const void *a, const void *b) {
  double d = *(const double *) a - *(const double *) b;
  return (d > 0) - (d < 0);
}

static double median(double *s, size_t n) {
  qsort(s, n, sizeof(double), cmp_double);
  return s[n / 2];
}

/* Parker wake latency: a parked thread, a directed unpark, the
   wake turnaround measured unpark -> park-return. */
struct parker_arg {
  mizu_parker *pk;
  _Atomic uint64_t *wake_at;
};

static void *park_main(void *arg) {
  struct parker_arg *a = arg;
  while (!stop_flag) {
    uint32_t snap = mizu_parker_snapshot(a->pk);
    mizu_park(a->pk, snap, 2000);
    atomic_store_explicit(a->wake_at, (uint64_t) 1, memory_order_release);
  }
  return NULL;
}

static void bench_parker(void) {
  _Atomic uint32_t epoch = 0;
  _Atomic uint64_t wake_at = 0;
  mizu_parker pk;
  if (mizu_parker_attach(&pk, &epoch, NULL, 0, 1) != 0) exit(1);

  pthread_t th;
  struct parker_arg arg = { &pk, &wake_at };
  stop_flag = 0;
  if (pthread_create(&th, NULL, park_main, &arg) != 0) exit(1);

  enum { N = 2000 };
  double *samples = malloc(N * sizeof(double));
  struct timespec ts = { 0, 1000000 };   /* 1 ms: let the thread park */
  for (int i = 0; i < N; i++) {
    nanosleep(&ts, NULL);
    atomic_store_explicit(&wake_at, 0, memory_order_release);
    double t0 = mizu_now();
    mizu_unpark(&pk);
    while (atomic_load_explicit(&wake_at, memory_order_acquire) == 0)
      MIZU_PAUSE();
    samples[i] = (mizu_now() - t0) * 1e6;
  }
  stop_flag = 1;
  mizu_unpark(&pk);
  pthread_join(th, NULL);
  mizu_parker_detach(&pk);
  printf("parker_wake           %8.2f us  (median, n=%d)\n",
         median(samples, N), N);
  free(samples);
}

static void bench_spill(void) {
  enum { FRESH_N = 300, RECYCLE_N = 100000 };
  double t0 = mizu_now();
  for (int i = 0; i < FRESH_N; i++) {
    mizu_shm *shm = NULL;
    if (mizu_shm_create(&shm, 1u << 20) != MIZU_OK) exit(1);
    mizu_shm_close(shm, 1);
  }
  double fresh = (mizu_now() - t0) / FRESH_N * 1e6;

  mizu_spill_fl fl;
  memset(&fl, 0, sizeof(fl));
  mizu_shm *shm = NULL;
  if (mizu_shm_create(&shm, 1u << 20) != MIZU_OK) exit(1);
  mizu_spill_fl_insert(&fl, shm);
  t0 = mizu_now();
  for (int i = 0; i < RECYCLE_N; i++) {
    mizu_shm *s = mizu_spill_region_get(&fl, 1u << 20);
    fl.staging = NULL;   /* no retain machinery in play here */
    mizu_spill_fl_insert(&fl, s);
  }
  double recycle = (mizu_now() - t0) / RECYCLE_N * 1e6;
  mizu_handle h;
  memset(&h, 0, sizeof(h));    /* drop hook NULL: no pins in play here */
  mizu_spill_fl_teardown(&h, &fl);
  printf("spill_fresh_1MiB      %8.2f us  per create+close (n=%d)\n",
         fresh, FRESH_N);
  printf("spill_recycle_1MiB    %8.2f us  per pop+insert (n=%d)\n",
         recycle, RECYCLE_N);
}

int main(void) {
  bench_parker();
  bench_spill();
  return 0;
}

#endif
