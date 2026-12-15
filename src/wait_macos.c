/* macOS kernel-wait primitive and death listener. The parker sleeps on
   the epoch word with __ulock_wait's UL_COMPARE_AND_WAIT_SHARED opcode
   (the plain compare-and-wait is process-local). __ulock_wait is
   undocumented but stable since 10.12 (_SHARED since 10.15) and underlies
   libc++ atomic::wait and Rust's parking_lot; isolated here so a swap to
   mach ports stays local. The death listener is a dispatch source on a
   per-watch serial queue — no thread of mizu's own. */

#include "internal.h"

#ifdef __APPLE__

#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

/* Darwin's private ulock syscalls have no public header: the reserved
   names are the ABI. */
/* NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp) */
extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value,
                        uint32_t timeout_us);        /* 0 = forever */
/* NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp) */
extern int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);

MIZU_STATIC_ASSERT(MIZU_PARK_NOMINAL_MS > 0 &&
                   (uint64_t) MIZU_PARK_NOMINAL_MS * 1000 <= UINT32_MAX,
                   "the nominal park fits the nonzero microsecond timeout");

#define UL_COMPARE_AND_WAIT_SHARED 3
#define ULF_NO_ERRNO 0x01000000
#define ULF_WAKE_ALL 0x00000100

// Parker -----------------------------------------------------------------------

int mizu_parker_attach(mizu_parker *pk, _Atomic uint32_t *epoch,
                      const char *region_name, int entity, int create) {
  (void) region_name; (void) entity; (void) create;
  pk->epoch = epoch;
  return 0;
}

void mizu_parker_detach(mizu_parker *pk) {
  pk->epoch = NULL;
}

int mizu_park(mizu_parker *pk, uint32_t snapshot, long timeout_ms) {
  for (;;) {
    if (atomic_load_explicit(pk->epoch, memory_order_acquire) != snapshot)
      return MIZU_PARK_WOKEN;
    if (timeout_ms == 0) return MIZU_PARK_TIMEOUT;

    /* Always timed: MIZU_PARK_NOMINAL_MS fits the uint32 microsecond
       argument, so the clamp never produces 0 (which would mean forever). */
    long ms = timeout_ms < 0 ? mizu_park_nominal_ms() : timeout_ms;
    uint64_t us64 = (uint64_t) ms * 1000;
    uint32_t us = us64 > UINT32_MAX ? UINT32_MAX : (uint32_t) us64;
    int r = __ulock_wait(UL_COMPARE_AND_WAIT_SHARED | ULF_NO_ERRNO,
                         (void *) pk->epoch, snapshot, us);
    if (r >= 0) return MIZU_PARK_WOKEN;
    switch (-r) {
    case ETIMEDOUT:
      if (timeout_ms >= 0) return MIZU_PARK_TIMEOUT;
      break;
    case EINTR:     return MIZU_PARK_INTR;
    default:        return MIZU_PARK_WOKEN;
    }
  }
}

void mizu_unpark(mizu_parker *pk) {
  atomic_fetch_add_explicit(pk->epoch, 1, memory_order_release);
  /* -ENOENT (no waiter) is the common no-op case */
  __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_NO_ERRNO,
               (void *) pk->epoch, 0);
}

void mizu_unpark_all(mizu_parker *pk) {
  atomic_fetch_add_explicit(pk->epoch, 1, memory_order_release);
  /* Wake-all is for the one word that can have two sleepers: a
     split-waiter submitter's parker (MIZU_BINDING_SPLIT_WAITER), where a
     wake-one could land on the half whose predicate is still false,
     leaving the other to sleep out its bound. The directed handoff is
     XNU's wake-one path only, so the single-waiter regime keeps
     mizu_unpark: a broadcast here costs the woken process a cross-core
     schedule (~10-25 us) on every wake. */
  __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_WAKE_ALL | ULF_NO_ERRNO,
               (void *) pk->epoch, 0);
}

// Death listener -----------------------------------------------------------------

struct mizu_death_watch_s {
  dispatch_queue_t queue;            /* per-watch serial queue: the stop sync */
  dispatch_source_t source;
  _Atomic int *flag;
  _Atomic int fired;                 /* once-only: ESRCH probe vs source event */
  mizu_parker pk;
  int has_pk;
  void (*cb)(void *);                /* pure-C death callback (may be NULL) */
  void *cb_arg;
};

static void mizu_dw_fire(void *ctx) {
  struct mizu_death_watch_s *w = ctx;
  /* Once per watch: a pid exiting mid-arm is seen by both the source
     and the ESRCH probe below, and the callback is not idempotent by
     contract */
  int expected = 0;
  if (!atomic_compare_exchange_strong_explicit(&w->fired, &expected, 1,
                                               memory_order_acq_rel,
                                               memory_order_acquire))
    return;
  atomic_store_explicit(w->flag, 1, memory_order_release);
  if (w->has_pk) mizu_unpark(&w->pk);
  if (w->cb != NULL) w->cb(w->cb_arg);
}

static void mizu_dw_event(void *ctx) {
  struct mizu_death_watch_s *w = ctx;
  mizu_dw_fire(w);
  dispatch_source_cancel(w->source);
}

static void mizu_dw_noop(void *ctx) {
  (void) ctx;
}

mizu_death_watch *mizu_death_watch_start2(long pid, _Atomic int *flag,
                                        const mizu_parker *pk,
                                        void (*cb)(void *), void *cb_arg) {
  struct mizu_death_watch_s *w = calloc(1, sizeof(*w));
  if (w == NULL) return NULL;
  MIZU_DW_INIT_COMMON(w, flag, pk, cb, cb_arg);

  w->queue = dispatch_queue_create("mizu.death", DISPATCH_QUEUE_SERIAL);
  if (w->queue == NULL) {
    free(w);
    return NULL;
  }
  w->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,
                                     (uintptr_t) pid, DISPATCH_PROC_EXIT,
                                     w->queue);
  if (w->source == NULL) {
    dispatch_release(w->queue);
    free(w);
    return NULL;
  }
  dispatch_set_context(w->source, w);
  dispatch_source_set_event_handler_f(w->source, mizu_dw_event);
  dispatch_resume(w->source);

  /* Close the create/exit race: a source armed for an already-dead pid never
     fires. Firing here can race the source's own event — the fired word
     in mizu_dw_fire admits exactly one of them. */
  if (kill((pid_t) pid, 0) != 0 && errno == ESRCH) mizu_dw_fire(w);

  return w;
}

void mizu_death_watch_stop(mizu_death_watch *w) {
  dispatch_source_cancel(w->source);
  /* Drain the serial queue: once this returns, any in-flight handler has
     completed and a cancelled source submits no more, so freeing w (and
     the caller's flag/parker targets) is safe. */
  dispatch_sync_f(w->queue, NULL, mizu_dw_noop);
  dispatch_release(w->source);
  dispatch_release(w->queue);
  free(w);
}

/* Dispatch objects must not be touched after fork, so the source and
   queue stay with the dying child; only the struct itself is freed. */
void mizu_death_watch_abandon(mizu_death_watch *w) {
  free(w);
}

void mizu_death_listener_teardown(void) {
}

// Notify watch ----------------------------------------------------------------

/* The notify endpoint watch: a DISPATCH_SOURCE_TYPE_READ on a duplicate
   endpoint socket — persistent (no re-arm), each fire drains the socket
   then runs the callback. The watch owns and closes its duplicate. */
struct mizu_notify_watch_s {
  dispatch_queue_t queue;            /* per-watch serial queue: the stop sync */
  dispatch_source_t source;
  int fd;                            /* owned duplicate of the endpoint */
  void (*cb)(void *);
  void *cb_arg;
};

static void mizu_nw_event(void *ctx) {
  struct mizu_notify_watch_s *w = ctx;
  char buf[256];
  while (recv(w->fd, buf, sizeof(buf), 0) > 0) { }
  if (w->cb != NULL) w->cb(w->cb_arg);
}

mizu_notify_watch *mizu_notify_watch_start(intptr_t ep_handle,
                                         void (*cb)(void *), void *ctx) {
  struct mizu_notify_watch_s *w = calloc(1, sizeof(*w));
  if (w == NULL) return NULL;
  w->fd = fcntl((int) ep_handle, F_DUPFD_CLOEXEC, 0);
  if (w->fd < 0) {
    free(w);
    return NULL;
  }
  w->cb = cb;
  w->cb_arg = ctx;
  w->queue = dispatch_queue_create("mizu.notify", DISPATCH_QUEUE_SERIAL);
  if (w->queue == NULL) {
    close(w->fd);
    free(w);
    return NULL;
  }
  w->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
                                     (uintptr_t) w->fd, 0, w->queue);
  if (w->source == NULL) {
    dispatch_release(w->queue);
    close(w->fd);
    free(w);
    return NULL;
  }
  dispatch_set_context(w->source, w);
  dispatch_source_set_event_handler_f(w->source, mizu_nw_event);
  dispatch_resume(w->source);
  return w;
}

void mizu_notify_watch_stop(mizu_notify_watch *w) {
  dispatch_source_cancel(w->source);
  dispatch_sync_f(w->queue, NULL, mizu_dw_noop);
  dispatch_release(w->source);
  dispatch_release(w->queue);
  close(w->fd);
  free(w);
}

void mizu_notify_watch_abandon(mizu_notify_watch *w) {
  close(w->fd);
  free(w);
}

#endif /* __APPLE__ */
