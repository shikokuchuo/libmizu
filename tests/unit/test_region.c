/* Unit tier seed: the region layer, preamble validator, parker, and
   liveness lock, exercised in-process. Assert-based; run via `make test`. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "internal.h"

#ifdef __linux__
#if defined(__SANITIZE_THREAD__)
#  define MIZU_TEST_TSAN 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define MIZU_TEST_TSAN 1
#  endif
#endif

/* The fork-guard test's blocking callback: holds the death listener off
   its reap until the test has forked. */
static _Atomic int dl_cb_entered, dl_cb_release;
static void dl_block_cb(void *ctx) {
  (void) ctx;
  atomic_store_explicit(&dl_cb_entered, 1, memory_order_release);
  while (atomic_load_explicit(&dl_cb_release, memory_order_acquire) == 0) {
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
  }
}

/* A forked child that stays alive until killed or orphaned: its read
   end sees EOF once every write copy closes (the parent's death closes
   its own), so an assert abort mid-test never leaks a lingering
   process. The caller kills the child, reaps it, then closes the
   returned write end. */
static pid_t spawn_lingering(int *wr_fd) {
  int pipefd[2];
  assert(pipe(pipefd) == 0);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(pipefd[1]);
    char c;
    ssize_t n = read(pipefd[0], &c, 1);
    (void) n;
    _exit(0);
  }
  close(pipefd[0]);
  *wr_fd = pipefd[1];
  return pid;
}

static void reap_lingering(pid_t pid, int wr_fd) {
  assert(kill(pid, SIGKILL) == 0);
  int st;
  assert(waitpid(pid, &st, 0) == pid);
  assert(close(wr_fd) == 0);
}
#endif

#ifndef _WIN32
/* The liveness dir resolution is thread-local: a fresh thread re-resolves
   it (TMPDIR unset falls back to the platform default; an oversized
   TMPDIR fails the resolution, refusing the creates). */
struct live_dir_args {
  const char *tmpdir;   /* NULL unsets */
  const char *dir;
  mizu_status ch_rc, pl_rc, sh_rc;
  char ch_msg[128], pl_msg[128];
};

static void *live_dir_main(void *arg) {
  struct live_dir_args *a = arg;
  if (a->tmpdir == NULL)
    unsetenv("TMPDIR");
  else
    setenv("TMPDIR", a->tmpdir, 1);
  a->dir = mizu_live_dir();
  if (a->dir == NULL) {
    /* a failed resolution refuses the creates through the TLS slot */
    mizu_binding b;
    mizu_binding_bytes(&b);
    mizu_channel_opts co;
    mizu_channel_opts_init(&co);
    mizu_channel *c = NULL;
    a->ch_rc = mizu_channel_create(&c, &co, &b);
    snprintf(a->ch_msg, sizeof(a->ch_msg), "%s", mizu_last_error_message());
    mizu_pool_opts po;
    mizu_pool_opts_init(&po);
    po.max_workers = 1;
    mizu_pool *p = NULL;
    a->pl_rc = mizu_pool_create(&p, &po, &b);
    snprintf(a->pl_msg, sizeof(a->pl_msg), "%s", mizu_last_error_message());
  }
  /* a region create resolves the registry log's dir on this thread too */
  mizu_shm *s = NULL;
  a->sh_rc = mizu_shm_create(&s, 4096);
  mizu_shm_close(s, a->sh_rc == MIZU_OK);
  return NULL;
}

/* A signal to the parked thread breaks the sleep as PARK_INTR. */
static mizu_parker intr_pk;
static _Atomic int eintr_done;
static void eintr_handler(int sig) {
  (void) sig;
}
static void *eintr_park_main(void *arg) {
  (void) arg;
  uint32_t e = mizu_parker_snapshot(&intr_pk);
  intptr_t rc = mizu_park(&intr_pk, e, 30000);
  atomic_store_explicit(&eintr_done, 1, memory_order_release);
  return (void *) rc;
}

/* An unpark on a short delay: the indefinite park wakes from its sleep,
   never waiting out the nominal bound. */
static void *delayed_unpark(void *arg) {
  mizu_parker *pk = arg;
  struct timespec ts = { 0, 1000000 };
  nanosleep(&ts, NULL);
  mizu_unpark(pk);
  return NULL;
}

#ifdef __linux__
/* The VMA span containing addr in this process's maps; 1 when found. */
static int maps_span(void *addr, uintptr_t *lo, uintptr_t *hi) {
  FILE *f = fopen("/proc/self/maps", "r");
  if (f == NULL) return 0;
  char line[512];
  int found = 0;
  while (fgets(line, sizeof(line), f) != NULL) {
    unsigned long a, b;
    if (sscanf(line, "%lx-%lx", &a, &b) != 2) continue;
    if ((uintptr_t) addr >= (uintptr_t) a && (uintptr_t) addr < (uintptr_t) b) {
      *lo = (uintptr_t) a;
      *hi = (uintptr_t) b;
      found = 1;
      break;
    }
  }
  fclose(f);
  return found;
}
#endif
#endif

#ifndef _WIN32
static int is_mapped(void *addr, size_t page) {
  return msync(addr, page, MS_ASYNC) == 0;
}

static void *close_main(void *arg) {
  mizu_shm_close(arg, 0);
  return NULL;
}
#endif

static int open_ro(mizu_shm **out, const char *name) {
  return mizu_shm_open(out, name) != MIZU_OK;
}
static int open_rw(mizu_shm **out, const char *name) {
  return mizu_shm_open_rw(out, name, 0) != MIZU_OK;
}
static int open_view(mizu_shm **out, const char *name) {
  return mizu_shm_open_view_flags(out, name, MIZU_OPEN_VIEW_NOCOUNT) != MIZU_OK;
}

static void test_retain(size_t page) {
  mizu_shm *shm = NULL, *view = NULL;
  assert(mizu_shm_create(&shm, 2 * page) == MIZU_OK);
  memset(mizu_shm_addr(shm), 0x5A, 2 * page);
  char name[MIZU_NAME_MAX];
  snprintf(name, sizeof(name), "%s", mizu_shm_name(shm));

  int (*const opens[])(mizu_shm **, const char *) = {
    open_ro, open_rw, open_view
  };
  for (size_t i = 0; i < sizeof(opens) / sizeof(opens[0]); i++) {
    assert(opens[i](&view, name) == 0);
    assert(atomic_load(&view->refs) == 1);
    const unsigned char *p = mizu_shm_addr(view);
    mizu_shm_retain(view);
    mizu_shm_close(view, 0);
    assert(p[2 * page - 1] == 0x5A);
    mizu_shm_close(view, 0);
#ifndef _WIN32
    assert(!is_mapped((void *) p, page));
#endif
  }

  /* the name goes with the first unlinking close, the pages with the last */
  unsigned char *addr = mizu_shm_addr(shm);
  mizu_shm_retain(shm);
  mizu_shm_close(shm, 1);
#ifndef _WIN32
  assert(mizu_shm_open(&view, name) == MIZU_ERR);
#endif
  assert(addr[2 * page - 1] == 0x5A);

#ifndef _WIN32
  enum { HOLDERS = 8 };
  pthread_t th[HOLDERS];
  for (int i = 0; i < HOLDERS; i++) mizu_shm_retain(shm);
  for (int i = 0; i < HOLDERS; i++)
    assert(pthread_create(&th[i], NULL, close_main, shm) == 0);
  for (int i = 0; i < HOLDERS; i++) assert(pthread_join(th[i], NULL) == 0);
  assert(atomic_load(&shm->refs) == 1);
  assert(addr[0] == 0x5A);
  pthread_t last;
  assert(pthread_create(&last, NULL, close_main, shm) == 0);
  assert(pthread_join(last, NULL) == 0);
  assert(!is_mapped(addr, page));
#else
  mizu_shm_close(shm, 0);
#endif
}

int main(void) {
#ifdef _WIN32
  SYSTEM_INFO sys_info;
  GetSystemInfo(&sys_info);
  const size_t page = (size_t) sys_info.dwPageSize;
#else
  const long page_size = sysconf(_SC_PAGESIZE);
  assert(page_size > 0);
  const size_t page = (size_t) page_size;
#endif
  assert(mizu_version() != NULL);
  test_retain(page);
  assert(mizu_type_elt_size(MIZU_TYPE_REAL) == 8);
  assert(mizu_type_elt_size(MIZU_TYPE_INT) == 4);
  assert(mizu_type_elt_size(MIZU_TYPE_INT64) == 8);
  assert(mizu_type_elt_size(MIZU_TYPE_STR) == 0);

  mizu_shm *shm = NULL;
  assert(mizu_shm_create(&shm, 4096) == MIZU_OK);
  assert(mizu_shm_size(shm) == 4096);
  memset(mizu_shm_addr(shm), 0x5A, 4096);

  mizu_shm *ro = NULL;
  assert(mizu_shm_open(&ro, mizu_shm_name(shm)) == MIZU_OK);
  assert(((unsigned char *) mizu_shm_addr(ro))[0] == 0x5A);
  mizu_shm_close(ro, 0);

  mizu_shm *rw = NULL;
  assert(mizu_shm_open_rw(&rw, mizu_shm_name(shm), 1) == MIZU_OK);
  assert(((unsigned char *) mizu_shm_addr(rw))[4095] == 0x5A);
  mizu_shm_close(rw, 0);

  /* a vanished name opens NULL with the error slot set (copy the name
     first — close frees the handle it points into) */
  mizu_shm *gone = NULL;
  char gone_name[MIZU_NAME_MAX];
  snprintf(gone_name, sizeof(gone_name), "%s", mizu_shm_name(shm));
  mizu_shm_close(shm, 1);
  assert(mizu_shm_open(&gone, gone_name) == MIZU_ERR);
  assert(mizu_last_error_category() != MIZU_ERRCAT_NONE);
  assert(mizu_last_error_message()[0] != '\0');

#ifndef _WIN32
  /* a zero-length object: the create-side mmap fails (the create-fail
     walk-back), and both consumer opens fail the same way */
  {
    mizu_shm z;
    assert(mizu_shm_create_stack(&z, 0) != MIZU_ERRCAT_NONE);
    char zname[MIZU_NAME_MAX];
    snprintf(zname, sizeof(zname), "/mizu_zl_%ld", (long) getpid());
#ifdef __linux__
    char zpath[64];
    snprintf(zpath, sizeof(zpath), "/dev/shm%s", zname);
    int zfd = open(zpath, O_CREAT | O_RDWR | O_TRUNC, 0600);
#else
    int zfd = shm_open(zname, O_CREAT | O_RDWR | O_TRUNC, 0600);
#endif
    assert(zfd >= 0);
    assert(close(zfd) == 0);
    assert(mizu_shm_open_stack(&z, zname) != 0);
    assert(mizu_shm_open_rw_stack(&z, zname, 0) != 0);
#ifdef __linux__
    assert(unlink(zpath) == 0);
#else
    assert(shm_unlink(zname) == 0);
#endif
  }
#endif

  /* a create reserves every page up front: write a pattern across the
     whole region, read it back through a second mapping */
  {
    const size_t n = 8 * 1024 * 1024;
    mizu_shm *w = NULL;
    assert(mizu_shm_create(&w, n) == MIZU_OK);
    unsigned char *wp = mizu_shm_addr(w);
    for (size_t i = 0; i < n; i += page) wp[i] = (unsigned char) (i / page);
    mizu_shm *r = NULL;
    assert(mizu_shm_open(&r, mizu_shm_name(w)) == MIZU_OK);
    const unsigned char *rp = mizu_shm_addr(r);
    for (size_t i = 0; i < n; i += page)
      assert(rp[i] == (unsigned char) (i / page));
    mizu_shm_close(r, 0);
    mizu_shm_close(w, 1);
  }

#ifdef __linux__
  /* extent-aligned mappings: every >= 2 MiB region maps 2 MiB-congruently
     (MADV_COLLAPSE's congruence gate) on the create, the plain open, the
     writable attach, the populated RO open, and the view open — with the
     reservation slop trimmed, so the VMA is exactly the region's pages
     and close leaves nothing behind */
  {
    const size_t n = (size_t) 8 << 20;
    mizu_shm *a = NULL;
    assert(mizu_shm_create(&a, n) == MIZU_OK);
    uintptr_t lo, hi;
    assert((uintptr_t) mizu_shm_addr(a) % MIZU_HUGE_EXTENT == 0);
    assert(maps_span(mizu_shm_addr(a), &lo, &hi));
    assert(lo == (uintptr_t) mizu_shm_addr(a) && hi - lo == n);

    mizu_shm *b = NULL;
    assert(mizu_shm_open(&b, mizu_shm_name(a)) == MIZU_OK);
    assert((uintptr_t) mizu_shm_addr(b) % MIZU_HUGE_EXTENT == 0);
    assert(maps_span(mizu_shm_addr(b), &lo, &hi) && hi - lo == n);
    mizu_shm_close(b, 0);

    mizu_shm *c = NULL;
    assert(mizu_shm_open_rw(&c, mizu_shm_name(a), 1) == MIZU_OK);
    assert((uintptr_t) mizu_shm_addr(c) % MIZU_HUGE_EXTENT == 0);
    mizu_shm_close(c, 0);

    mizu_shm *d = mizu_shm_open_ro_heap(mizu_shm_name(a));
    assert(d != NULL);
    assert((uintptr_t) mizu_shm_addr(d) % MIZU_HUGE_EXTENT == 0);
    mizu_shm_close(d, 0);

    mizu_shm *v = NULL;
    mizu_mizh_write(mizu_shm_addr(a), MIZU_TYPE_RAW, 0);   /* the view gate */
    assert(mizu_shm_open_view(&v, mizu_shm_name(a)) == MIZU_OK);
    assert((uintptr_t) mizu_shm_addr(v) % MIZU_HUGE_EXTENT == 0);
    mizu_zc_unref(v);          /* balance the open's counted add */
    mizu_shm_close(v, 0);

    void *gone = mizu_shm_addr(a);
    mizu_shm_close(a, 1);
    assert(!maps_span(gone, &lo, &hi));
  }

  /* a size that is not an extent (or page) multiple: aligned start, the
     tail edge rounded to whole pages, the last byte reachable */
  {
    const size_t n = ((size_t) 6 << 20) + 100;
    mizu_shm *a = NULL;
    assert(mizu_shm_create(&a, n) == MIZU_OK);
    assert((uintptr_t) mizu_shm_addr(a) % MIZU_HUGE_EXTENT == 0);
    uintptr_t lo, hi;
    assert(maps_span(mizu_shm_addr(a), &lo, &hi));
    assert(hi - lo == (n + page - 1) / page * page);
    ((unsigned char *) mizu_shm_addr(a))[n - 1] = 0x7E;
    mizu_shm *b = NULL;
    assert(mizu_shm_open(&b, mizu_shm_name(a)) == MIZU_OK);
    assert(((unsigned char *) mizu_shm_addr(b))[n - 1] == 0x7E);
    mizu_shm_close(b, 0);
    void *gone = mizu_shm_addr(a);
    mizu_shm_close(a, 1);
    assert(!maps_span(gone, &lo, &hi));
  }

  /* a create reserves every page up front (the SIGBUS-proofing
     invariant), whichever reservation path ran: mincore reports the
     whole range resident — including the partial tail's pages, which
     the huge-folio create leaves for the populate */
  {
    const size_t n = ((size_t) 6 << 20) + 100;
    mizu_shm *a = NULL;
    assert(mizu_shm_create(&a, n) == MIZU_OK);
    const size_t pages = (n + page - 1) / page;
    unsigned char *vec = malloc(pages);
    assert(vec != NULL);
    assert(mincore(mizu_shm_addr(a), n, vec) == 0);
    for (size_t i = 0; i < pages; i++) assert(vec[i] & 1);
    free(vec);
    mizu_shm_close(a, 1);
  }

#ifdef MADV_COLLAPSE
  /* the huge-folio create (kernel >= 6.1) reserves at one fault per
     2 MiB extent: single-digit minor faults per create against the
     populate's one per page (2,048 at 8 MiB). Probe availability with
     a re-collapse of the aligned mapping — idempotent where the kernel
     supports it, EINVAL where not */
  {
    const size_t n = (size_t) 8 << 20;
    mizu_shm *a = NULL;
    assert(mizu_shm_create(&a, n) == MIZU_OK);
    if (madvise(mizu_shm_addr(a), n, MADV_COLLAPSE) == 0) {
      struct rusage ru0, ru1;
      assert(getrusage(RUSAGE_SELF, &ru0) == 0);
      mizu_shm *b = NULL;
      assert(mizu_shm_create(&b, n) == MIZU_OK);
      assert(getrusage(RUSAGE_SELF, &ru1) == 0);
      assert(ru1.ru_minflt - ru0.ru_minflt < 512);
      mizu_shm_close(b, 1);
    }
    mizu_shm_close(a, 1);
  }
#endif
#endif

#ifdef __linux__
  /* an oversize create fails fast with NOSPACE and materializes nothing:
     the statvfs availability probe rejects ahead of the reservation,
     which would otherwise grind page-by-page through all of /dev/shm
     (minutes on a large tmpfs — the generous bound below catches a
     regression to the grind; the probe itself is microseconds) */
  {
    struct statvfs sv;
    assert(statvfs("/dev/shm", &sv) == 0);
    uint64_t avail = (uint64_t) sv.f_bavail * sv.f_frsize;
    struct timespec t0, t1;
    assert(clock_gettime(CLOCK_MONOTONIC, &t0) == 0);
    mizu_shm big;
    assert(mizu_shm_create_stack(&big, (size_t) 1 << 52) ==
           MIZU_ERRCAT_NOSPACE);
    assert(clock_gettime(CLOCK_MONOTONIC, &t1) == 0);
    assert(t1.tv_sec - t0.tv_sec < 10);
    assert(statvfs("/dev/shm", &sv) == 0);
    assert((uint64_t) sv.f_bavail * sv.f_frsize == avail);
  }
#endif

  /* preamble write + validate, incl. a corrupt-magic rejection */
  mizu_preamble p;
  memset(&p, 0, sizeof(p));
  p.magic = MIZU_MAGIC;
  p.version = MIZU_ABI_VERSION;
  p.cap = 8;
  p.slot = 64;
  mizu_shm *ctl = NULL;
  size_t ctl_size = MIZU_FIXED_LAYOUT_SIZE + 2 * (size_t) p.cap * p.slot;
  assert(mizu_shm_create(&ctl, ctl_size) == MIZU_OK);
  mizu_preamble_write(mizu_shm_addr(ctl), &p);
  mizu_preamble out;
  assert(mizu_preamble_validate(mizu_shm_addr(ctl), mizu_shm_size(ctl),
                               &out) == NULL);
  assert(out.cap == 8 && out.slot == 64);
  memset(mizu_shm_addr(ctl), 0, 4);
  assert(mizu_preamble_validate(mizu_shm_addr(ctl), mizu_shm_size(ctl),
                               &out) != NULL);

  /* parker: an unpark between snapshot and park makes the park return
     WOKEN immediately (the lost-wakeup handshake) */
  mizu_parker pk;
  _Atomic uint32_t *epoch =
    (_Atomic uint32_t *) ((char *) mizu_shm_addr(ctl) +
                          MIZU_ENTITY_OFFSET(MIZU_ENTITY_HOST));
  assert(mizu_parker_attach(&pk, epoch, mizu_shm_name(ctl), MIZU_ENTITY_HOST,
                           1) == 0);
  uint32_t snap = mizu_parker_snapshot(&pk);
  mizu_unpark(&pk);
  assert(mizu_park(&pk, snap, 0) == MIZU_PARK_WOKEN);
  assert(mizu_park(&pk, mizu_parker_snapshot(&pk), 0) == MIZU_PARK_TIMEOUT);
#ifndef _WIN32
  /* an indefinite park (timeout < 0) sleeps for the nominal bound unless
     unparked — never the untimed-wait swallow */
  pthread_t un;
  /* snapshot first: one taken after the unparker starts can already hold
     its bump, and the park then sleeps out the nominal bound */
  snap = mizu_parker_snapshot(&pk);
  assert(pthread_create(&un, NULL, delayed_unpark, &pk) == 0);
  assert(mizu_park(&pk, snap, -1) == MIZU_PARK_WOKEN);
  assert(pthread_join(un, NULL) == 0);
#endif
  mizu_parker_detach(&pk);
  mizu_shm_close(ctl, 1);

  /* liveness: a held lock probes HELD on a second handle, ACQUIRED after
     the holder closes */
  const char *dir = mizu_live_dir();
  assert(dir != NULL);
  char path[1024];
  int pn = snprintf(path, sizeof(path), "%s/mizu_test_%ld.live", dir,
                    mizu_self_pid());
  assert(pn > 0 && (size_t) pn < sizeof(path));
  intptr_t h1, h2;
  assert(mizu_live_open(path, &h1) == 0);
  assert(mizu_live_try(h1) == MIZU_LIVE_ACQUIRED);
  assert(mizu_live_open_existing(path, &h2) == 0);
  assert(mizu_live_try(h2) == MIZU_LIVE_HELD);
  mizu_live_close(h1);
  assert(mizu_live_try(h2) == MIZU_LIVE_ACQUIRED);
  mizu_live_unlock(h2);
  mizu_live_close(h2);
  remove(path);

#ifndef _WIN32
  /* with stdin closed, a lock fd must bounce off 0 (the consumers'
     not-open sentinel) and close cleanly */
  {
    int saved = dup(0);
    close(0);
    assert(mizu_live_open(path, &h1) == 0);
    assert(h1 > 0);
    assert(fcntl(0, F_GETFD) == -1);   /* fd 0 stays free, not the lock */
    mizu_live_close(h1);
    assert(mizu_live_open_existing(path, &h2) == 0);
    assert(h2 > 0);
    mizu_live_close(h2);
    remove(path);
    if (saved >= 0) {
      dup2(saved, 0);
      close(saved);
    }
  }
#endif

#ifndef _WIN32
  /* with stdout/stderr closed, a lock fd bounces off 1/2 as well: a
     later dup2 / freopen onto it would release the flock (a false DEAD) */
  {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      intptr_t h;
      close(1);
      if (mizu_live_open(path, &h) != 0 || h <= 2) _exit(1);
      if (fcntl(1, F_GETFD) != -1) _exit(2);
      mizu_live_close(h);
      close(2);
      if (mizu_live_open_existing(path, &h) != 0 || h <= 2) _exit(3);
      if (fcntl(2, F_GETFD) != -1) _exit(4);
      mizu_live_close(h);
      _exit(0);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    remove(path);
  }

  /* a fork-without-exec child must not keep a dead holder's lock alive:
     the holder forks a lingering grandchild and exits; the atfork
     handler closed the grandchild's inherited fd at fork, so the probe
     acquires as soon as the holder dies — not when the grandchild
     finally exits */
  {
    char hpath[1100];
    int hn = snprintf(hpath, sizeof(hpath), "%s/mizu_test_fork_%ld.live",
                      dir, mizu_self_pid());
    assert(hn > 0 && (size_t) hn < sizeof(hpath));
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      close(pipefd[0]);
      intptr_t h;
      if (mizu_live_open(hpath, &h) != 0 ||
          mizu_live_try(h) != MIZU_LIVE_ACQUIRED)
        _exit(2);
      if (write(pipefd[1], "1", 1) != 1) _exit(3);
      if (fork() == 0) {
        sleep(2);
        _exit(0);
      }
      _exit(0);
    }
    close(pipefd[1]);
    char c;
    assert(read(pipefd[0], &c, 1) == 1);
    close(pipefd[0]);
    int st;
    assert(waitpid(pid, &st, 0) == pid);
    intptr_t h2;
    assert(mizu_live_open_existing(hpath, &h2) == 0);
    /* the grandchild's atfork handler runs in its own context: on a
       loaded machine it may not have been scheduled yet — poll instead
       of demanding an immediate verdict */
    int acquired = 0;
    for (int i = 0; i < 5000 && !acquired; i++) {
      acquired = mizu_live_try(h2) == MIZU_LIVE_ACQUIRED;
      if (!acquired) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
      }
    }
    assert(acquired);
    mizu_live_unlock(h2);
    mizu_live_close(h2);
    remove(hpath);
  }
#endif

  /* err_describe: a summary per category, a hint only where one helps */
  {
    const char *summary, *hint;
    mizu_err_describe(MIZU_ERRCAT_NOSPACE, &summary, &hint);
    assert(strstr(summary, "space") != NULL && hint[0] != '\0');
    mizu_err_describe(MIZU_ERRCAT_NOMEMORY, &summary, &hint);
    assert(strstr(summary, "memory") != NULL && hint[0] == '\0');
    mizu_err_describe(MIZU_ERRCAT_EXISTS, &summary, &hint);
    assert(strstr(summary, "already in use") != NULL && hint[0] != '\0');
    mizu_err_describe(MIZU_ERRCAT_NOT_PORTABLE, &summary, &hint);
    assert(strstr(summary, "portable") != NULL && hint[0] == '\0');
    mizu_err_describe(MIZU_ERRCAT_OTHER, &summary, &hint);
    assert(strstr(summary, "unexpected") != NULL && hint[0] == '\0');
  }

  /* the writable / view opens: a vanished name errors with the TLS slot
     set; a malformed view name is refused before the open */
  {
    mizu_shm *no = NULL;
    char no_name[64];
    int nn = snprintf(no_name, sizeof(no_name), "%s0_0", MIZU_PREFIX_LITERAL);
    assert(nn > 0 && (size_t) nn < sizeof(no_name));
    assert(mizu_shm_open_rw(&no, no_name, 0) == MIZU_ERR);
    assert(strstr(mizu_last_error_message(), "cannot open region") != NULL);
    char mal[64];
    nn = snprintf(mal, sizeof(mal), "%s../x", MIZU_PREFIX_LITERAL);
    assert(nn > 0 && (size_t) nn < sizeof(mal));
    assert(mizu_shm_open_view_flags(&no, mal, 0) == MIZU_ERR);
    assert(strstr(mizu_last_error_message(), "malformed region name") !=
           NULL);
    assert(mizu_shm_open_view_flags(&no, no_name, 0) == MIZU_ERR);
    assert(strstr(mizu_last_error_message(), "cannot open region") != NULL);
  }

  /* the spin learner: a completed wait inside the cap grows 1.5x +
     headroom (never below the base, never past the cap); a wait past the
     cap halves toward the floor */
  {
    assert(mizu_spin_learn(20000.0, MIZU_SPIN_BUDGET_NS,
                           MIZU_SPIN_BUDGET_NS) ==
           3 * 20000 / 2 + MIZU_SPIN_HEADROOM_NS);
    assert(mizu_spin_learn(1.0, MIZU_SPIN_BUDGET_NS,
                           MIZU_SPIN_BUDGET_NS) == MIZU_SPIN_BUDGET_NS);
    assert(mizu_spin_learn(MIZU_SPIN_CAP_NS, MIZU_SPIN_BUDGET_NS,
                           MIZU_SPIN_BUDGET_NS) == MIZU_SPIN_CAP_NS);
    assert(mizu_spin_learn(1e9, MIZU_SPIN_CAP_NS, MIZU_SPIN_BUDGET_NS) ==
           MIZU_SPIN_CAP_NS / 2);
    assert(mizu_spin_learn(1e9, 3 * MIZU_SPIN_FLOOR_NS / 2,
                           MIZU_SPIN_BUDGET_NS) == MIZU_SPIN_FLOOR_NS);
  }

  /* the preamble validator's reject matrix */
  {
    mizu_preamble p2;
    memset(&p2, 0, sizeof(p2));
    p2.magic = MIZU_MAGIC;
    p2.version = MIZU_ABI_VERSION;
    p2.cap = 8;
    p2.slot = 64;
    size_t region_size = MIZU_FIXED_LAYOUT_SIZE + 2 * 8 * 64;
    assert(mizu_preamble_validate(&p2, MIZU_FIXED_LAYOUT_SIZE - 1,
                                  NULL) != NULL);
    p2.version += 1;
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.version -= 1;
    p2.cap = 3;
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.cap = 64;          /* 64*64 of rings past half the spare extent */
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.cap = 8;
    p2.arena_size = 32;
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.arena_size = 64;
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.arena_size = 4096;   /* rings + arenas exceed the region */
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.arena_size = 0;
    p2.drop_offset = region_size + 64;
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.drop_offset = 0;
    p2.livedir_offset = region_size + 64;
    assert(mizu_preamble_validate(&p2, region_size, NULL) != NULL);
    p2.livedir_offset = 0;
    assert(mizu_preamble_validate(&p2, region_size, NULL) == NULL);

    /* the create side's upper bounds are release validation too */
    p2.cap = 1u << 24;
    region_size = (size_t) MIZU_FIXED_LAYOUT_SIZE +
      2 * (size_t) p2.cap * p2.slot;
    assert(mizu_preamble_validate(&p2, region_size, NULL) == NULL);
    p2.cap = 1u << 25;
    region_size = (size_t) MIZU_FIXED_LAYOUT_SIZE +
      2 * (size_t) p2.cap * p2.slot;
    const char *msg = mizu_preamble_validate(&p2, region_size, NULL);
    assert(msg != NULL && strstr(msg, "capacity") != NULL);
    p2.cap = 8;
    p2.arena_size = (uint64_t) 1.1e12;
    region_size = (size_t) MIZU_FIXED_LAYOUT_SIZE +
      2 * (size_t) p2.cap * p2.slot + 2 * (size_t) p2.arena_size;
    assert(mizu_preamble_validate(&p2, region_size, NULL) == NULL);
    p2.arena_size += 128;
    region_size += 256;
    msg = mizu_preamble_validate(&p2, region_size, NULL);
    assert(msg != NULL && strstr(msg, "arena") != NULL);
  }

  /* the death-listener teardown is callable (a no-op where the platform
     needs none) */
  mizu_death_listener_teardown();

#ifdef __linux__
  /* the listener restarts after a teardown: a fresh watch fires on the
     watched pid's exit, and a pre-teardown (now unlisted) watch's stop
     frees directly */
  {
    int wr;
    pid_t pid = spawn_lingering(&wr);
    _Atomic int dl_flag = 0;
    mizu_death_watch *w1 = mizu_death_watch_start((long) pid, &dl_flag, NULL);
    assert(w1 != NULL);
    mizu_death_listener_teardown();
    mizu_death_watch *w2 = mizu_death_watch_start((long) pid, &dl_flag, NULL);
    assert(w2 != NULL);
    reap_lingering(pid, wr);
    for (int i = 0; i < 5000 && !dl_flag; i++) {
      struct timespec ts = {0, 1000000};
      nanosleep(&ts, NULL);
    }
    assert(dl_flag);
    mizu_death_watch_stop(w1);
    mizu_death_watch_stop(w2);
    mizu_death_listener_teardown();
    puts("ok death listener restart");
  }

  /* the fork guard frees watches stopped before the fork: the parent's
     listener was their reaper and the child inherits none. A callback
     blocked mid-fire holds the listener off the reap until after the
     fork, so the stopped pair is still listed in the child. */
  {
    int wr_a, wr_b;
    pid_t watched = spawn_lingering(&wr_a);
    pid_t watched2 = spawn_lingering(&wr_b);

    _Atomic int flag_a = 0, flag_b = 0;
    mizu_death_watch *wa = mizu_death_watch_start2((long) watched, &flag_a,
                                                   NULL, dl_block_cb, NULL);
    assert(wa != NULL);
    mizu_death_watch *wb = mizu_death_watch_start2((long) watched2, &flag_b,
                                                   NULL, NULL, NULL);
    assert(wb != NULL);

    /* a notify watch stopped in the same window */
    char nreg[64];
    int nn = snprintf(nreg, sizeof(nreg), MIZU_PREFIX_LITERAL "%lx_dlfg",
                      (unsigned long) getpid());
    assert(nn > 0 && (size_t) nn < sizeof(nreg));
    const char *nerr = NULL;
    mizu_notify_ep *nep =
      mizu_notify_ep_open(mizu_live_dir(), nreg, "t", &nerr);
    assert(nep != NULL);
    mizu_notify_watch *nw =
      mizu_notify_watch_start(mizu_notify_ep_handle(nep), dl_block_cb, NULL);
    assert(nw != NULL);

    /* fire A: the listener blocks in its callback, off the reap */
    reap_lingering(watched, wr_a);
    int wst;
    for (int i = 0; i < 5000 &&
         !atomic_load_explicit(&dl_cb_entered, memory_order_acquire); i++) {
      struct timespec ts = {0, 1000000};
      nanosleep(&ts, NULL);
    }
    assert(atomic_load_explicit(&dl_cb_entered, memory_order_acquire));
    assert(flag_a != 0);

    /* stopped now, still listed at the fork */
    mizu_death_watch_stop(wb);
    mizu_notify_watch_stop(nw);

    pid_t kid = fork();
    assert(kid >= 0);
    if (kid == 0) {
#ifndef MIZU_TEST_TSAN
      /* Fresh registrations use the child's reset owner and listener, not
         the parent's inherited bookkeeping. */
      _Atomic int fresh_flag = 0;
      mizu_death_watch *fresh =
        mizu_death_watch_start((long) getppid(), &fresh_flag, NULL);
      assert(fresh != NULL);
      mizu_death_watch_stop(fresh);
      mizu_notify_watch *fresh_nw =
        mizu_notify_watch_start(mizu_notify_ep_handle(nep), NULL, NULL);
      assert(fresh_nw != NULL);
      mizu_notify_watch_stop(fresh_nw);
#endif
      /* TSan forbids a post-fork listener start; teardown still exercises
         the fork guard there. */
      mizu_death_listener_teardown();
      /* the guard frees the stopped pair; the child abandons the rest
         (plain exit: the atexit coverage flush rides along) */
      mizu_death_watch_abandon(wa);
      mizu_notify_ep_close(nep, 0);
      exit(0);
    }
    assert(waitpid(kid, &wst, 0) == kid);
    assert(WIFEXITED(wst) && WEXITSTATUS(wst) == 0);

    /* release the listener: the parent's reap frees its own copies */
    atomic_store_explicit(&dl_cb_release, 1, memory_order_release);
    mizu_death_watch_stop(wa);   /* waits out the in-flight callback */
    assert(flag_b == 0);              /* a stopped watch never fires */
    reap_lingering(watched2, wr_b);
    mizu_notify_ep_close(nep, 1);
    mizu_death_listener_teardown();
    dl_cb_entered = 0;
    dl_cb_release = 0;
    puts("ok death listener fork guard");
  }
#endif

#ifndef _WIN32
  {
    char saved_tmp[1100];
    const char *tmp0 = getenv("TMPDIR");
    snprintf(saved_tmp, sizeof(saved_tmp), "%s", tmp0 != NULL ? tmp0 : "");

    struct live_dir_args a;
    pthread_t th;
#ifndef __linux__
    /* an oversized TMPDIR fails the resolution (Linux never consults
       TMPDIR: the liveness dir is always /dev/shm) */
    char longtmp[2000];
    memset(longtmp, 't', sizeof(longtmp) - 1);
    longtmp[sizeof(longtmp) - 1] = '\0';
    memset(&a, 0, sizeof(a));
    a.tmpdir = longtmp;
    assert(pthread_create(&th, NULL, live_dir_main, &a) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(a.dir == NULL);
    assert(a.ch_rc == MIZU_ERR);
    assert(strstr(a.ch_msg, "cannot resolve liveness lock directory") !=
           NULL);
    assert(a.pl_rc == MIZU_ERR);
    assert(strstr(a.pl_msg, "cannot resolve liveness lock directory") !=
           NULL);
    char resolved[MIZU_PATH_BUF];
    assert(mizu_posix_temp_dir(resolved, sizeof(resolved)) == -1);
    assert(setenv("TMPDIR", "/tmp/mizu_temp_owner///", 1) == 0);
    assert(mizu_posix_temp_dir(resolved, sizeof(resolved)) == 0);
    assert(strcmp(resolved, "/tmp/mizu_temp_owner///") == 0);
#endif

    memset(&a, 0, sizeof(a));
    a.tmpdir = NULL;
    assert(pthread_create(&th, NULL, live_dir_main, &a) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(a.dir != NULL);
    assert(a.sh_rc == MIZU_OK);
#ifndef __linux__
    char fallback[2000];
    assert(mizu_posix_temp_dir(fallback, sizeof(fallback)) == 0);
    assert(fallback[0] != '\0');
#endif

    if (tmp0 != NULL)
      setenv("TMPDIR", saved_tmp, 1);
    else
      unsetenv("TMPDIR");
  }

  /* a forked child with TMPDIR unset resolves the registry log dir via
     the platform default (confstr on macOS) — the resolution runs per
     process, so only a child re-opens its log */
  {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      unsetenv("TMPDIR");
      mizu_shm *s = NULL;
      if (mizu_shm_create(&s, 4096) != MIZU_OK) exit(1);
      mizu_shm_close(s, 1);
      exit(0);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }

  {
    mizu_shm *ctl2 = NULL;
    assert(mizu_shm_create(&ctl2, 4096) == MIZU_OK);
    _Atomic uint32_t *epoch2 = (_Atomic uint32_t *) mizu_shm_addr(ctl2);
    assert(mizu_parker_attach(&intr_pk, epoch2, mizu_shm_name(ctl2),
                             MIZU_ENTITY_HOST, 1) == 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = eintr_handler;
    assert(sigaction(SIGUSR1, &sa, NULL) == 0);
    pthread_t th;
    assert(pthread_create(&th, NULL, eintr_park_main, NULL) == 0);
    /* signals are not queued: keep poking until one lands inside the
       sleep — an early one is absorbed by the handler and the next
       interrupts the park */
    for (int i = 0; i < 30000 &&
         !atomic_load_explicit(&eintr_done, memory_order_acquire); i++) {
      assert(pthread_kill(th, SIGUSR1) == 0);
      struct timespec ts = { 0, 1000000 };
      nanosleep(&ts, NULL);
    }
    void *rc = NULL;
    assert(pthread_join(th, &rc) == 0);
    assert((intptr_t) rc == MIZU_PARK_INTR);
    mizu_parker_detach(&intr_pk);
    mizu_shm_close(ctl2, 1);
  }
#endif

#ifndef _WIN32
  /* a forked child: the atfork handler closes the inherited lock fds
     (the registry in the child is empty, so a close of the stale handle
     copy is a no-op) and the pid cache resets. The child exit()s so its
     coverage profile flushes. */
  {
    char hpath2[1100];
    int hn = snprintf(hpath2, sizeof(hpath2), "%s/mizu_test_atfork_%ld.live",
                      dir, mizu_self_pid());
    assert(hn > 0 && (size_t) hn < sizeof(hpath2));
    intptr_t hf;
    assert(mizu_live_open(hpath2, &hf) == 0);
    long parent_pid = mizu_self_pid();
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      mizu_live_close(hf);
      if (mizu_self_pid() == parent_pid || mizu_self_pid() != (long) getpid())
        exit(1);
      if (mizu_live_dir() == NULL) exit(2);
      exit(0);
    }
    int st;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    mizu_live_close(hf);
    remove(hpath2);
  }
#endif

  /* a region name past the buffer is refused, never truncated: a
     truncated copy would open the right region and unlink another */
  {
    char longname[64];
    memset(longname, 'a', sizeof(longname) - 1);
    memcpy(longname, MIZU_PREFIX_LITERAL, strlen(MIZU_PREFIX_LITERAL));
    longname[sizeof(longname) - 1] = '\0';
    mizu_shm *bad = NULL;
    assert(mizu_shm_open(&bad, longname) == MIZU_ERR && bad == NULL);
    assert(mizu_shm_open_rw(&bad, longname, 0) == MIZU_ERR && bad == NULL);
    assert(mizu_shm_open_view(&bad, longname) == MIZU_ERR && bad == NULL);
  }

  puts("test_region: ok");
  return 0;
}
