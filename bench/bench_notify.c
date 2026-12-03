/* Bench: pool task-notify announce cost for one task and an eight-task
   batch. Pending tasks isolate validation, announcement and the batch fence
   from worker and watcher timing. Report-only; `make bench`. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

enum { TASKS = 8, INNER = 256, SAMPLES = 2000 };

static int cmp_double(const void *a, const void *b) {
  double d = *(const double *) a - *(const double *) b;
  return (d > 0) - (d < 0);
}

static double announce_cost(mizu_pool *pool, mizu_task *tasks, size_t n) {
  double samples[SAMPLES];
  for (size_t i = 0; i < SAMPLES / 10; i++)
    if (mizu_pool_task_notify(pool, tasks, n, 1) != MIZU_OK) exit(1);
  for (size_t i = 0; i < SAMPLES; i++) {
    double t0 = mizu_now();
    for (size_t j = 0; j < INNER; j++)
      if (mizu_pool_task_notify(pool, tasks, n, 1) != MIZU_OK) exit(1);
    samples[i] = (mizu_now() - t0) * 1e9 / INNER;
  }
  qsort(samples, SAMPLES, sizeof(samples[0]), cmp_double);
  return samples[SAMPLES / 2];
}

int main(int argc, char **argv) {
  int json = argc == 3 && strcmp(argv[1], "--json") == 0;
  size_t selected = json ? (size_t) strtoul(argv[2], NULL, 10) : 0;
  if ((argc != 1 && !json) || (json && selected != 1 && selected != TASKS)) {
    fprintf(stderr, "usage: %s [--json 1|8]\n", argv[0]);
    return 2;
  }

  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 1;
  opts.injection_cap = 64;
  opts.per_worker_cap = 64;
  opts.result_slots = 64;
  opts.slot_size = 512;
  mizu_binding binding;
  mizu_binding_bytes(&binding);
  mizu_pool *pool = NULL;
  if (mizu_pool_create(&pool, &opts, &binding) != MIZU_OK) return 1;

  mizu_task tasks[TASKS];
  mizu_bytes bytes = { NULL, 0 };
  for (size_t i = 0; i < TASKS; i++)
    if (mizu_pool_submit(pool, &bytes, &tasks[i], 1000) != MIZU_OK) return 1;

  size_t first = json ? selected : 1;
  size_t last = json ? selected : TASKS;
  for (size_t n = first;; n = TASKS) {
    double cost = announce_cost(pool, tasks, n);
    if (json) {
      printf("{\"value\":%.9f,\"row\":\"pool_notify_announce_%zu\","
             "\"unit\":\"ns\",\"metadata\":{\"samples\":%d,\"inner\":%d}}\n",
             cost, n, SAMPLES, INNER);
    } else {
      printf("pool_notify_announce_%zu  %8.2f ns  (median, n=%d x %d)\n",
             n, cost, SAMPLES, INNER);
    }
    if (n == last) break;
  }

  if (mizu_pool_task_notify(pool, tasks, TASKS, 0) != MIZU_OK) return 1;
  mizu_pool_destroy(pool);
  return 0;
}
