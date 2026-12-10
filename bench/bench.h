/* Registry, command line, fixed-count timing and JSON output shared by
   the registered benchmark sources.

   A source that includes this header is a registered group source: the
   managed driver (tools/bench.py) compiles it against each arm's headers
   and static library, so it includes only mizu.h and mizu_ext.h, never
   internal.h (`make test-tools` checks this). It then compiles against
   every release that has the API it measures. Its groups are named
   after the source: bench_<name>.c registers `<name>` or `<name>.<x>`.

     <bench>                       the report (`make bench`)
     <bench> --list                the row registry, one JSON object a row
     <bench> --group <g> --json    five raw samples per row of one group
     <bench> --selftest            the executable path and its arm

   A sample times a fixed number of operations, the row's `ops`, set in
   its definition and identical in every invocation: it is never sized
   at run time. Each row takes one discarded warm-up sample and
   BENCH_SAMPLES measured ones. The shortest is reported as min_ms; the
   driver applies the floor. A row whose setup or workload fails emits
   `na` and the group carries on. */

#ifndef MIZU_BENCH_H
#define MIZU_BENCH_H

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The adapter embeds the arm directory at compile time. */
#ifndef BENCH_ARM
#define BENCH_ARM "working-tree"
#endif

#define BENCH_SAMPLES 5
#define BENCH_MAX_TAGS 4

typedef struct {
  const char *id;     /* stable and dotted, unique in the repository */
  const char *group;  /* rows sharing a process and a pairing unit */
  const char *label;  /* the report's row name */
  const char *unit;
  int higher;         /* 0: `unit` per operation; 1: a rate */
  double scale;       /* 0: `unit` in a second; 1: `unit` in one op/s */
  size_t ops;         /* operations in a sample */
  const char *tags[BENCH_MAX_TAGS + 1];
  const char *doc;
  int (*setup)(void);        /* 0 on success */
  int (*run)(size_t ops);    /* one sample; 0 on success */
  void (*teardown)(void);
} bench_row;

static double bench_now(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1.0;
  return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

static int bench_cmp(const void *a, const void *b) {
  double d = *(const double *) a - *(const double *) b;
  return (d > 0) - (d < 0);
}

static void bench_str(const char *s) {
  putchar('"');
  for (const unsigned char *p = (const unsigned char *) s; *p != 0; p++) {
    if (*p == '"' || *p == '\\') {
      putchar('\\');
      putchar(*p);
    } else if (*p < 0x20) {
      printf("\\u%04x", (unsigned) *p);
    } else {
      putchar(*p);
    }
  }
  putchar('"');
}

static void bench_list(const bench_row *rows, size_t n) {
  for (size_t i = 0; i < n; i++) {
    const bench_row *r = &rows[i];
    fputs("{\"id\":", stdout);
    bench_str(r->id);
    fputs(",\"group\":", stdout);
    bench_str(r->group);
    fputs(",\"unit\":", stdout);
    bench_str(r->unit);
    printf(",\"better\":\"%s\",\"tags\":[", r->higher ? "higher" : "lower");
    for (size_t j = 0; j < BENCH_MAX_TAGS && r->tags[j] != NULL; j++) {
      if (j != 0) putchar(',');
      bench_str(r->tags[j]);
    }
    fputs("],\"doc\":", stdout);
    bench_str(r->doc);
    fputs("}\n", stdout);
  }
}

/* One warm-up sample, then BENCH_SAMPLES measured ones in the row's
   unit. Returns NULL, or why the row has no samples. */
static const char *bench_sample(const bench_row *r, double *samples,
                                double *min_ms) {
  if (r->setup != NULL && r->setup() != 0) return "setup failed";
  const char *why = NULL;
  if (r->run(r->ops) != 0) why = "workload failed in the warm-up sample";
  for (size_t i = 0; i < BENCH_SAMPLES && why == NULL; i++) {
    double t0 = bench_now();
    if (r->run(r->ops) != 0) {
      why = "workload failed";
      break;
    }
    double dt = bench_now() - t0;
    if (t0 < 0.0 || !(dt > 0.0) || !isfinite(dt)) {
      why = "the clock returned a non-positive sample";
      break;
    }
    samples[i] = r->higher ? (double) r->ops * r->scale / dt :
                             dt * r->scale / (double) r->ops;
    if (i == 0 || dt * 1e3 < *min_ms) *min_ms = dt * 1e3;
  }
  if (r->teardown != NULL) r->teardown();
  return why;
}

static void bench_json(const bench_row *r) {
  double samples[BENCH_SAMPLES];
  double min_ms = 0.0;
  const char *why = bench_sample(r, samples, &min_ms);
  fputs("{\"row\":", stdout);
  bench_str(r->id);
  fputs(",\"unit\":", stdout);
  bench_str(r->unit);
  if (why != NULL) {
    fputs(",\"na\":", stdout);
    bench_str(why);
  } else {
    fputs(",\"samples\":[", stdout);
    for (size_t i = 0; i < BENCH_SAMPLES; i++)
      printf("%s%.9g", i != 0 ? "," : "", samples[i]);
    printf("],\"min_ms\":%.6g", min_ms);
  }
  fputs("}\n", stdout);
  fflush(stdout);
}

/* The report: the same workload and counts as the JSON mode, reduced to
   the median sample. Nothing is asserted about the numbers. */
static int bench_report(const bench_row *rows, size_t n) {
  for (size_t i = 0; i < n; i++) {
    const bench_row *r = &rows[i];
    double samples[BENCH_SAMPLES];
    double min_ms = 0.0;
    const char *why = bench_sample(r, samples, &min_ms);
    if (why != NULL) {
      fprintf(stderr, "%s: %s\n", r->label, why);
      return 1;
    }
    qsort(samples, BENCH_SAMPLES, sizeof(samples[0]), bench_cmp);
    printf("%-24s %9.2f %s  (median of %d x %zu)\n", r->label,
           samples[BENCH_SAMPLES / 2], r->unit, BENCH_SAMPLES, r->ops);
    fflush(stdout);
  }
  return 0;
}

static int bench_main(int argc, char **argv, const bench_row *rows,
                      size_t n) {
  if (argc == 1) return bench_report(rows, n);
  if (argc == 2 && strcmp(argv[1], "--list") == 0) {
    bench_list(rows, n);
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--selftest") == 0) {
    char resolved[PATH_MAX];
    fputs("{\"paths\":[", stdout);
    bench_str(realpath(argv[0], resolved) != NULL ? resolved : argv[0]);
    fputs("],\"arm\":", stdout);
    bench_str(BENCH_ARM);
    fputs("}\n", stdout);
    return 0;
  }
  if (argc == 4 && strcmp(argv[1], "--group") == 0 &&
      strcmp(argv[3], "--json") == 0) {
    int found = 0;
    for (size_t i = 0; i < n; i++) {
      if (strcmp(rows[i].group, argv[2]) != 0) continue;
      found = 1;
      bench_json(&rows[i]);
    }
    if (found) return 0;
    fprintf(stderr, "%s: unknown group %s\n", argv[0], argv[2]);
    return 2;
  }
  fprintf(stderr, "usage: %s [--list | --selftest | --group <name> --json]\n",
          argv[0]);
  return 2;
}

#endif
