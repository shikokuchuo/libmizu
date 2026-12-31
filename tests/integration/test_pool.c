/* Integration tier: the pool across real processes. Children are forked
   copies of this binary re-joining by token (fresh handles — pool handles
   do not survive fork); each child role ends in _exit.
   Compiles against the installed headers (mizu.h + mizu_ext.h — the bytes
   binding is ext-tier surface) with internal.h absent: the API's
   compile-time contract check.
   POSIX (fork); a stub passes elsewhere. Run via `make test-integration`. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mizu.h"
#include "mizu_ext.h"

#ifdef _WIN32

int main(void) {
  puts("test_pool integration: skipped on Windows (fork-based)");
  return 0;
}

#else

#include <signal.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Child plumbing ------------------------------------------------------------------

static char child_token[64];
static int child_role;
static uint32_t child_slot;
static mizu_worker_exit child_expect;
static int child_linger;
static int go_pipe[2] = { -1, -1 };   /* parent -> child go-ahead */
static int joined_wr = -1;            /* child -> parent join signal */

enum { ROLE_WORKER, ROLE_NEST, ROLE_SUB_CANCEL, ROLE_SUB_ECHO,
       ROLE_SUB_WATCH_ABANDON, ROLE_WORKER_HOLD };

static void sleep_ms(long ms) {
  struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
  nanosleep(&ts, NULL);
}

/* The child evaluator: echoes INLINE tasks; "die" kills the worker
   mid-task; "big" returns a 100 KB (spilled) result. */
static int child_exec(const mizu_slot_hdr *hdr, const uint8_t *payload,
                      size_t limit, mizu_result_sink *sink, int catching,
                      mizu_read_ctx *ctx) {
  (void) limit; (void) catching; (void) ctx;
  if (hdr->kind == MIZU_KIND_NIL) {
    mizu_bytes b = { NULL, 0 };
    return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
  }
  assert(hdr->kind == MIZU_KIND_INLINE);
  if (hdr->len == 3 && memcmp(payload, "die", 3) == 0)
    raise(SIGKILL);
  if (hdr->len == 3 && memcmp(payload, "big", 3) == 0) {
    static unsigned char big[100 * 1024];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (unsigned char) (i * 31u);
    mizu_bytes b = { big, sizeof big };
    return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
  }
  mizu_bytes b = { (void *) payload, hdr->len };
  return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
}

static void child_binding(mizu_binding *b, int worker) {
  mizu_binding_bytes(b);
  if (worker) b->exec = child_exec;
}

/* A worker that keeps a view on every spilled task argument it sees
   (the uncounted open plus its own mizu_zc_ref, never released), so the
   controller's lent-region ledger holds the
   region after the collect — the state a held zero-copy view leaves on a
   worker death. */
static int child_exec_hold(const mizu_slot_hdr *hdr, const uint8_t *payload,
                           size_t limit, mizu_result_sink *sink,
                           int catching, mizu_read_ctx *ctx) {
  if (hdr->kind == MIZU_KIND_SHM_RAW) {
    char name[MIZU_NAME_MAX + 1];
    assert(hdr->len <= MIZU_NAME_MAX);
    memcpy(name, payload, hdr->len);
    name[hdr->len] = '\0';
    mizu_shm *view = NULL;
    assert(mizu_shm_open_view_flags(&view, name,
                                   MIZU_OPEN_VIEW_NOCOUNT) == MIZU_OK);
    mizu_zc_ref(view);   /* held for life */
    mizu_bytes b = { (void *) "ack", 3 };
    return mizu_result_publish(sink, &b) >= 0 ? 0 : 1;
  }
  return child_exec(hdr, payload, limit, sink, catching, ctx);
}

/* The controller's stage for the hold scenario: past the inline budget
   the bytes go to a spill region under a zero-copy loan (an SHM_VEC-style
   retain), named in the frame as SHM_RAW. */
static int zc_loan_stage(void *obj, mizu_slot_hdr *hdr, uint8_t *payload,
                         uint32_t inline_max, mizu_handle *h, void *ctx) {
  (void) ctx;
  mizu_bytes *b = obj;
  if (b->len <= inline_max) {
    hdr->kind = MIZU_KIND_INLINE;
    hdr->len = (uint32_t) b->len;
    hdr->aux = 0;
    memcpy(payload, b->data, b->len);
    return 0;
  }
  mizu_shm *shm;
  if (mizu_stage_spill_get(h, 64 + b->len, &shm) != MIZU_OK) return 1;
  mizu_mizh_write(mizu_shm_addr(shm), MIZU_TYPE_RAW, 0);
  memcpy((unsigned char *) mizu_shm_addr(shm) + 64, b->data, b->len);
  mizu_stage_retain_zc(h, shm);
  hdr->kind = MIZU_KIND_SHM_RAW;
  hdr->len = (uint32_t) strlen(mizu_shm_name(shm));
  hdr->aux = b->len;
  memcpy(payload, mizu_shm_name(shm), hdr->len);
  return 0;
}

_Noreturn static void run_worker(uint32_t slot, mizu_worker_exit expect,
                                 int linger) {
  mizu_binding b;
  child_binding(&b, 1);
  mizu_pool *p;
  if (mizu_pool_worker_join(&p, child_token, slot, &b) != MIZU_OK) _exit(3);
  if (joined_wr >= 0) {
    char c = 'j';
    ssize_t wr = write(joined_wr, &c, 1);   /* glibc's warn_unused_result:
       a (void) cast does not silence it under -O2 */
    (void) wr;
  }
  mizu_worker_exit ex = mizu_pool_worker_run(p);
  if (ex != expect) _exit(4);
  if (mizu_pool_leave(p) != MIZU_OK) _exit(5);
  if (linger)
    while (!mizu_pool_lame_duck(p)) sleep_ms(10);
  mizu_pool_destroy(p);
  _exit(0);
}

_Noreturn static void run_worker_hold(uint32_t slot) {
  mizu_binding b;
  child_binding(&b, 1);
  b.exec = child_exec_hold;
  mizu_pool *p;
  if (mizu_pool_worker_join(&p, child_token, slot, &b) != MIZU_OK) _exit(3);
  mizu_worker_exit ex = mizu_pool_worker_run(p);
  if (ex != MIZU_EXIT_SHUTDOWN) _exit(4);
  if (mizu_pool_leave(p) != MIZU_OK) _exit(5);
  mizu_pool_destroy(p);
  _exit(0);
}

/* Nested-submit four tasks onto the own deque, wait the go-ahead, die
   with them queued. */
_Noreturn static void run_nest(uint32_t slot) {
  mizu_binding b;
  child_binding(&b, 1);
  mizu_pool *p;
  if (mizu_pool_worker_join(&p, child_token, slot, &b) != MIZU_OK) _exit(3);
  const char *names[4] = { "n0", "n1", "n2", "n3" };
  for (int i = 0; i < 4; i++) {
    mizu_bytes tb = { (void *) names[i], 2 };
    mizu_task t;
    if (mizu_pool_submit(p, &tb, &t, 0) != MIZU_OK) _exit(6);
  }
  char c;
  if (read(go_pipe[0], &c, 1) != 1) _exit(7);
  raise(SIGKILL);
  _exit(8);
}

/* Attach, submit, cancel, exit — dead with a cancelled task queued. */
_Noreturn static void run_submitter_cancel(void) {
  mizu_binding b;
  child_binding(&b, 0);
  mizu_pool *p;
  if (mizu_pool_attach(&p, child_token, &b) != MIZU_OK) _exit(3);
  mizu_bytes tb = { (void *) "x", 1 };
  mizu_task t;
  if (mizu_pool_submit(p, &tb, &t, 0) != MIZU_OK) _exit(6);
  if (mizu_pool_cancel(p, &t) != 1) _exit(7);
  _exit(0);   /* no destroy: the death is the point */
}

/* Attach, submit, collect and check — the reclaimed slot serves. */
_Noreturn static void run_submitter_echo(void) {
  mizu_binding b;
  child_binding(&b, 0);
  mizu_pool *p;
  if (mizu_pool_attach(&p, child_token, &b) != MIZU_OK) _exit(3);
  mizu_bytes tb = { (void *) "y", 1 };
  mizu_task t;
  if (mizu_pool_submit(p, &tb, &t, 1000) != MIZU_OK) _exit(6);
  void *obj = NULL;
  if (mizu_pool_collect(p, &t, &obj, 5000) != MIZU_OK) _exit(7);
  mizu_bytes *rb = obj;
  int ok = rb != NULL && rb->len == 1 && memcmp(rb->data, "y", 1) == 0;
  mizu_bytes_free(rb);
  mizu_pool_destroy(p);
  _exit(ok ? 0 : 8);
}

/* Attach (the owner watch arms), then fork: the grandchild abandons the
   inherited handle — the owner-watch arm of mizu_pool_abandon. The
   parent's own handle stays valid: an echo round trip proves it. */
_Noreturn static void run_sub_watch_abandon(void) {
  mizu_binding b;
  child_binding(&b, 0);
  mizu_pool *p;
  if (mizu_pool_attach(&p, child_token, &b) != MIZU_OK) _exit(3);
  fflush(stdout);
  pid_t g = fork();
  if (g < 0) _exit(9);
  if (g == 0) {
    mizu_pool_abandon(p);
    _exit(0);
  }
  int st = 0;
  if (waitpid(g, &st, 0) != g || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
    _exit(9);
  mizu_bytes tb = { (void *) "z", 1 };
  mizu_task t;
  if (mizu_pool_submit(p, &tb, &t, 1000) != MIZU_OK) _exit(6);
  void *obj = NULL;
  if (mizu_pool_collect(p, &t, &obj, 5000) != MIZU_OK) _exit(7);
  mizu_bytes *rb = obj;
  int ok = rb != NULL && rb->len == 1 && memcmp(rb->data, "z", 1) == 0;
  mizu_bytes_free(rb);
  mizu_pool_destroy(p);
  _exit(ok ? 0 : 8);
}

static pid_t spawn(int role, uint32_t slot) {
  fflush(stdout);
  child_role = role;
  child_slot = slot;
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    switch (child_role) {
    case ROLE_WORKER: run_worker(child_slot, child_expect, child_linger); break;
    case ROLE_NEST: run_nest(child_slot); break;
    case ROLE_SUB_CANCEL: run_submitter_cancel(); break;
    case ROLE_SUB_ECHO: run_submitter_echo(); break;
    case ROLE_SUB_WATCH_ABANDON: run_sub_watch_abandon(); break;
    case ROLE_WORKER_HOLD: run_worker_hold(child_slot); break;
    }
    _exit(2);
  }
  return pid;
}

/* Bounded waits: 60 s, then a hard kill — a wedged child fails the
   test, it does not hang the job. */
static int wait_exit(pid_t pid) {
  int st = 0;
  for (int i = 0; i < 600; i++) {
    pid_t r = waitpid(pid, &st, WNOHANG);
    assert(r >= 0);
    if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    struct timespec ts = { 0, 100 * 1000000L };
    nanosleep(&ts, NULL);
  }
  kill(pid, SIGKILL);
  assert(waitpid(pid, &st, 0) == pid);
  return 128;
}

static int wait_signalled(pid_t pid) {
  int st = 0;
  for (int i = 0; i < 600; i++) {
    pid_t r = waitpid(pid, &st, WNOHANG);
    assert(r >= 0);
    if (r == pid) return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
    struct timespec ts = { 0, 100 * 1000000L };
    nanosleep(&ts, NULL);
  }
  kill(pid, SIGKILL);
  assert(waitpid(pid, &st, 0) == pid);
  return 0;
}

// Harness ------------------------------------------------------------------------------

static mizu_pool *make_pool(uint32_t workers, uint32_t subs) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = workers;
  opts.max_submitters = subs;
  opts.injection_cap = 8;
  opts.per_worker_cap = 8;
  opts.result_slots = 8 * subs;
  opts.slot_size = 512;
  mizu_binding b;
  mizu_binding_bytes(&b);
  mizu_pool *p;
  assert(mizu_pool_create(&p, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(p, child_token, sizeof child_token) == MIZU_OK);
  return p;
}

// Scenarios ------------------------------------------------------------------------------

/* Worker kill -9 mid-task: the result fails DIED (the death watch's
   off-thread reap, or the collect wake-backstop, runs the verdict), and
   stop over the dead worker answers MIZU_OK — the slot is already reaped. */
static void test_worker_death(void) {
  mizu_pool *ctrl = make_pool(1, 2);
  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w = spawn(ROLE_WORKER, 0);
  uint32_t slot0 = 0;
  assert(mizu_pool_ready_wait(ctrl, &slot0, 1, 5000) == MIZU_OK);

  mizu_bytes tb = { (void *) "die", 3 };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 10000) == MIZU_ERR);
  assert(obj == NULL);
  assert(strcmp(mizu_pool_error(ctrl),
                "worker died while executing this task") == 0);
  assert(wait_signalled(w) == SIGKILL);

  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  mizu_pool_destroy(ctrl);
  puts("ok worker_death");
}

/* A killed worker's orphaned deque drains through a surviving peer: the
   four nested tasks' results publish into the dead worker's submitter
   subrange. */
static void test_orphan_deque_drain(void) {
  mizu_pool *ctrl = make_pool(2, 2);
  assert(pipe(go_pipe) == 0);
  pid_t w0 = spawn(ROLE_NEST, 0);
  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w1 = spawn(ROLE_WORKER, 1);
  uint32_t slots[2] = { 0, 1 };
  assert(mizu_pool_ready_wait(ctrl, slots, 2, 5000) == MIZU_OK);
  assert(write(go_pipe[1], "g", 1) == 1);   /* w0 dies with a queued deque */
  close(go_pipe[0]);
  close(go_pipe[1]);
  go_pipe[0] = go_pipe[1] = -1;
  assert(wait_signalled(w0) == SIGKILL);

  mizu_rs_row rows[16];
  int done = 0;
  for (int i = 0; i < 2000 && !done; i++) {
    uint32_t nrows = 0;
    assert(mizu_pool_tasks_get(ctrl, rows, 16, &nrows) == MIZU_OK);
    done = nrows == 4;
    for (uint32_t k = 0; k < nrows && k < 4; k++)
      done = done && rows[k].status == MIZU_RS_OK;
    if (!done) sleep_ms(5);
  }
  assert(done);

  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(wait_exit(w1) == 0);
  mizu_pool_destroy(ctrl);
  puts("ok orphan_deque_drain");
}

/* Owner death: the worker's owner watch ends its run OWNER_GONE and the
   first detector tears the orphan pool down — the region is unlinked, so
   a late attach fails. */
static void test_owner_death(void) {
  int tok[2], go[2], joined[2];
  assert(pipe(tok) == 0 && pipe(go) == 0 && pipe(joined) == 0);
  fflush(stdout);
  pid_t a = fork();
  assert(a >= 0);
  if (a == 0) {
    close(tok[0]);
    close(go[1]);
    close(joined[0]);
    close(joined[1]);
    mizu_pool_opts opts;
    mizu_pool_opts_init(&opts);
    opts.max_workers = 1;
    opts.max_submitters = 2;
    opts.injection_cap = 8;
    opts.per_worker_cap = 8;
    opts.result_slots = 16;
    opts.slot_size = 512;
    mizu_binding b;
    mizu_binding_bytes(&b);
    mizu_pool *p;
    if (mizu_pool_create(&p, &opts, &b) != MIZU_OK) _exit(3);
    char token[64];
    if (mizu_pool_token(p, token, sizeof token) != MIZU_OK) _exit(4);
    if (write(tok[1], token, sizeof token) != (ssize_t) sizeof token)
      _exit(5);
    char c;
    if (read(go[0], &c, 1) != 1) _exit(6);
    _exit(0);   /* the owner exits without stop: pool lifetime == creator */
  }
  close(tok[1]);
  close(go[0]);
  assert(read(tok[0], child_token, sizeof child_token) ==
         (ssize_t) sizeof child_token);
  close(tok[0]);

  child_expect = MIZU_EXIT_OWNER_GONE;
  child_linger = 0;
  joined_wr = joined[1];
  pid_t b_pid = spawn(ROLE_WORKER, 0);
  close(joined[1]);
  char c;
  assert(read(joined[0], &c, 1) == 1);   /* joined while the owner lives */
  close(joined[0]);
  joined_wr = -1;
  assert(write(go[1], "g", 1) == 1);     /* let the owner exit */
  close(go[1]);
  assert(wait_exit(a) == 0);
  assert(wait_exit(b_pid) == 0);

  mizu_binding bb;
  mizu_binding_bytes(&bb);
  mizu_pool *late;
  assert(mizu_pool_attach(&late, child_token, &bb) == MIZU_ERR);
  puts("ok owner_death");
}

static _Atomic int drain_fires;

static void drain_cb(void *ctx) {
  (void) ctx;
  atomic_fetch_add(&drain_fires, 1);
}

static int wait_drain_fire(void) {
  for (int i = 0; i < 1000; i++) {
    if (atomic_load(&drain_fires) > 0) return 1;
    sleep_ms(10);
  }
  return 0;
}

/* Owns a workerless pool until killed. */
static pid_t spawn_owner(void) {
  int tok[2];
  assert(pipe(tok) == 0);
  fflush(stdout);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(tok[0]);
    make_pool(1, 2);
    if (write(tok[1], child_token, sizeof child_token) !=
        (ssize_t) sizeof child_token)
      _exit(5);
    for (;;) pause();
  }
  close(tok[1]);
  assert(read(tok[0], child_token, sizeof child_token) ==
         (ssize_t) sizeof child_token);
  close(tok[0]);
  return pid;
}

/* An owner killed with no worker alive: the armed submitter is the only
   participant left to cancel its own tasks. One arm call suffices for a
   task announced before the death, one announce for a task after it. */
static void test_owner_death_notify(int announce_first) {
  pid_t owner = spawn_owner();
  mizu_binding b;
  mizu_binding_bytes(&b);
  mizu_pool *p;
  assert(mizu_pool_attach(&p, child_token, &b) == MIZU_OK);
  mizu_bytes tb = { (void *) "x", 1 };
  mizu_task t;
  assert(mizu_pool_submit(p, &tb, &t, 1000) == MIZU_OK);
  atomic_store(&drain_fires, 0);
  if (announce_first)
    assert(mizu_pool_task_notify(p, &t, 1, 1) == MIZU_OK);
  assert(mizu_pool_notify_arm(p, 1) == MIZU_OK);
  assert(mizu_pool_notify_watch(p, drain_cb, NULL) == MIZU_OK);

  assert(kill(owner, SIGKILL) == 0);
  assert(wait_signalled(owner) == SIGKILL);
  assert(wait_drain_fire());
  assert(mizu_pool_task_state(p, &t) == MIZU_RS_PENDING);
  if (announce_first)
    assert(mizu_pool_notify_arm(p, 1) == MIZU_OK);
  else
    assert(mizu_pool_task_notify(p, &t, 1, 1) == MIZU_OK);
  assert(mizu_pool_task_state(p, &t) == MIZU_RS_CANCEL);

  void *obj = NULL;
  assert(mizu_pool_collect(p, &t, &obj, 0) == MIZU_ERR);
  assert(mizu_pool_notify_unwatch(p) == MIZU_OK);
  mizu_pool_destroy(p);
  puts(announce_first ? "ok owner_death_notify (armed)"
                      : "ok owner_death_notify (late announce)");
}

/* Submitter death: the worker's CANCEL-consume probes and reaps the dead
   submitter in-line, freeing its registry slot for a fresh attach. */
static void test_submitter_death(void) {
  mizu_pool *ctrl = make_pool(1, 2);
  pid_t s = spawn(ROLE_SUB_CANCEL, 0);
  assert(wait_exit(s) == 0);

  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w = spawn(ROLE_WORKER, 0);
  uint32_t slot0 = 0;
  assert(mizu_pool_ready_wait(ctrl, &slot0, 1, 5000) == MIZU_OK);

  int freed = 0;
  for (int i = 0; i < 2000 && !freed; i++) {
    mizu_pool_info st = { .size = sizeof(mizu_pool_info) };
    assert(mizu_pool_info_get(ctrl, &st) == MIZU_OK);
    freed = st.sub_state[1] == MIZU_SUB_FREE;
    if (!freed) sleep_ms(5);
  }
  assert(freed);

  pid_t s2 = spawn(ROLE_SUB_ECHO, 0);
  assert(wait_exit(s2) == 0);

  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(wait_exit(w) == 0);
  mizu_pool_destroy(ctrl);
  puts("ok submitter_death");
}

/* Stop with live workers: a cross-process collect_all round trip, then a
   clean shutdown — both workers take their exit path inside the wait. */
static void test_stop_live_workers(void) {
  mizu_pool *ctrl = make_pool(2, 2);
  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w0 = spawn(ROLE_WORKER, 0);
  pid_t w1 = spawn(ROLE_WORKER, 1);
  uint32_t slots[2] = { 0, 1 };
  assert(mizu_pool_ready_wait(ctrl, slots, 2, 5000) == MIZU_OK);

  const char *words[4] = { "aa", "bb", "cc", "dd" };
  mizu_task ts[4];
  for (int i = 0; i < 4; i++) {
    mizu_bytes b = { (void *) words[i], 2 };
    assert(mizu_pool_submit(ctrl, &b, &ts[i], 5000) == MIZU_OK);
  }
  void *vals[4] = { NULL, NULL, NULL, NULL };
  size_t err = 99;
  assert(mizu_pool_collect_all(ctrl, ts, 4, vals, &err, NULL, 10000) ==
         MIZU_OK);
  assert(err == 4);
  for (int i = 0; i < 4; i++) {
    mizu_bytes *b = vals[i];
    assert(b->len == 2 && memcmp(b->data, words[i], 2) == 0);
    mizu_bytes_free(b);
  }

  for (int i = 0; i < 4; i++) {
    mizu_bytes b = { (void *) words[i], 2 };
    assert(mizu_pool_submit(ctrl, &b, &ts[i], 5000) == MIZU_OK);
  }
  for (int i = 0; i < 4; i++) {
    int ready = 0;
    for (int j = 0; j < 2000 && !ready; j++) {
      ready = mizu_pool_task_state(ctrl, &ts[i]) == MIZU_RS_OK;
      if (!ready) sleep_ms(5);
    }
    assert(ready);
  }
  size_t idx = 99;
  void *obj = NULL;
  assert(mizu_pool_collect_any(ctrl, ts, 4, &idx, &obj, 0) == MIZU_OK);
  assert(idx == 0);
  mizu_bytes_free(obj);
  assert(mizu_pool_collect_all(ctrl, ts + 1, 3, vals, &err, NULL, 0) ==
         MIZU_OK);
  assert(err == 3);
  for (int i = 0; i < 3; i++) mizu_bytes_free(vals[i]);

  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(wait_exit(w0) == 0);
  assert(wait_exit(w1) == 0);
  mizu_pool_destroy(ctrl);
  puts("ok stop_live_workers");
}

/* The lame-duck linger: a retired worker with an uncollected spilled
   result stays alive as its lifetime anchor until the collect frees the
   slot. */
static void test_lame_duck(void) {
  mizu_pool *ctrl = make_pool(1, 2);
  child_expect = MIZU_EXIT_RETIRED;
  child_linger = 1;
  pid_t w = spawn(ROLE_WORKER, 0);
  uint32_t slot0 = 0;
  assert(mizu_pool_ready_wait(ctrl, &slot0, 1, 5000) == MIZU_OK);

  mizu_bytes tb = { (void *) "big", 3 };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
  int ok = 0;
  for (int i = 0; i < 2000 && !ok; i++) {
    ok = mizu_pool_task_state(ctrl, &t) == MIZU_RS_OK;
    if (!ok) sleep_ms(5);
  }
  assert(ok);

  assert(mizu_pool_retire(ctrl, 0) == MIZU_OK);
  /* the worker retires and lingers — it cannot exit while the result is
     uncollected */
  sleep_ms(300);
  int st;
  assert(waitpid(w, &st, WNOHANG) == 0);

  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 5000) == MIZU_OK);
  mizu_bytes *b = obj;
  assert(b->len == 100 * 1024);
  assert(((unsigned char *) b->data)[0] == 0);
  assert(((unsigned char *) b->data)[99999] == (unsigned char) (99999 * 31u));
  mizu_bytes_free(b);

  assert(wait_exit(w) == 0);
  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  mizu_pool_destroy(ctrl);
  puts("ok lame_duck");
}

/* A forked child abandons its inherited handles (controller + worker):
   only the child's copies are released, no shared word moves, and the
   parent's pool runs on — a real worker echoes a task. */
static void test_fork_abandon(void) {
  mizu_pool *ctrl = make_pool(2, 2);
  mizu_binding wb;
  child_binding(&wb, 1);
  mizu_pool *wk;
  assert(mizu_pool_worker_join(&wk, child_token, 0, &wb) == MIZU_OK);

  fflush(stdout);
  pid_t a = fork();
  assert(a >= 0);
  if (a == 0) {
    /* every verb on an inherited handle refuses, the teardown verbs
       included: leave would free the parent's slot, stop would broadcast
       shutdown and unlink, the lame-duck beat would release */
    if (mizu_pool_leave(wk) != MIZU_ERR) _exit(9);
    if (mizu_pool_stop(ctrl, 0) != MIZU_ERR) _exit(10);
    if (mizu_pool_lame_duck(wk) != 1) _exit(11);
    mizu_pool_abandon(ctrl);
    mizu_pool_abandon(wk);
    _exit(0);
  }
  assert(wait_exit(a) == 0);

  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w = spawn(ROLE_WORKER, 1);
  uint32_t slot1 = 1;
  assert(mizu_pool_ready_wait(ctrl, &slot1, 1, 5000) == MIZU_OK);
  mizu_bytes tb = { (void *) "hi", 2 };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 5000) == MIZU_OK);
  mizu_bytes *rb = obj;
  assert(rb != NULL && rb->len == 2 && memcmp(rb->data, "hi", 2) == 0);
  mizu_bytes_free(rb);
  assert(mizu_pool_leave(wk) == MIZU_OK);   /* the in-process worker's clean exit */
  mizu_pool_destroy(wk);
  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(wait_exit(w) == 0);
  mizu_pool_destroy(ctrl);
  puts("ok fork_abandon");
}

/* A forked child abandons an inherited handle whose death watches are
   armed — the controller's per-worker watches (armed at ready_wait) and,
   one generation down, a submitter's owner watch. The abandons are
   platform-local: no shared word moves, and the pool runs on. */
static void test_abandon_watches(void) {
  mizu_pool *ctrl = make_pool(2, 2);
  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w = spawn(ROLE_WORKER, 0);
  uint32_t slot0 = 0;
  assert(mizu_pool_ready_wait(ctrl, &slot0, 1, 5000) == MIZU_OK);

  fflush(stdout);
  pid_t a = fork();
  assert(a >= 0);
  if (a == 0) {
    mizu_pool_abandon(ctrl);   /* the wk_watch abandon loop */
    _exit(0);
  }
  assert(wait_exit(a) == 0);

  pid_t sub = spawn(ROLE_SUB_WATCH_ABANDON, 0);   /* the owner-watch arm */
  assert(wait_exit(sub) == 0);

  mizu_bytes tb = { (void *) "hi", 2 };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 5000) == MIZU_OK);
  mizu_bytes *rb = obj;
  assert(rb != NULL && rb->len == 2 && memcmp(rb->data, "hi", 2) == 0);
  mizu_bytes_free(rb);
  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(wait_exit(w) == 0);
  mizu_pool_destroy(ctrl);
  puts("ok abandon_watches");
}

/* A worker killed while parked: the death watch's reap clears its park
   announce, so the submits that follow wake the live worker instead of
   the corpse. Before the fix, every other submit's wake was absorbed
   (the corpse's PARKED -> WAKING CAS "delivered" it) and the task sat
   unclaimed for the survivor's nominal park. */
static void test_parked_death(void) {
  mizu_pool *ctrl = make_pool(2, 2);
  child_expect = MIZU_EXIT_SHUTDOWN;
  child_linger = 0;
  pid_t w0 = spawn(ROLE_WORKER, 0);
  pid_t w1 = spawn(ROLE_WORKER, 1);
  uint32_t slots[2] = { 0, 1 };
  assert(mizu_pool_ready_wait(ctrl, slots, 2, 5000) == MIZU_OK);
  /* a warm-up round trip, then both workers park */
  {
    mizu_bytes tb = { (void *) "warm", 4 };
    mizu_task t;
    void *obj = NULL;
    assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
    assert(mizu_pool_collect(ctrl, &t, &obj, 5000) == MIZU_OK);
    mizu_bytes_free(obj);
  }
  mizu_pool_info info = { .size = sizeof(mizu_pool_info) };
  int both = 0;
  for (int i = 0; i < 500 && !both; i++) {
    assert(mizu_pool_info_get(ctrl, &info) == MIZU_OK);
    both = (info.parked_mask & 3ull) == 3ull;
    if (!both) sleep_ms(10);
  }
  assert(both);
  kill(w0, SIGKILL);
  assert(wait_signalled(w0) == SIGKILL);
  int reaped = 0;
  for (int i = 0; i < 500 && !reaped; i++) {
    assert(mizu_pool_info_get(ctrl, &info) == MIZU_OK);
    reaped = info.worker_state[0] == MIZU_WK_FREE;
    if (!reaped) sleep_ms(10);
  }
  assert(reaped);
  assert((info.parked_mask & 1ull) == 0);   /* the announce died with it */
  for (int round = 0; round < 4; round++) {
    mizu_bytes tb = { (void *) "hi", 2 };
    mizu_task t;
    void *obj = NULL;
    assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
    assert(mizu_pool_collect(ctrl, &t, &obj, 3000) == MIZU_OK);
    mizu_bytes *rb = obj;
    assert(rb->len == 2 && memcmp(rb->data, "hi", 2) == 0);
    mizu_bytes_free(rb);
  }
  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  assert(wait_exit(w1) == 0);
  mizu_pool_destroy(ctrl);
  puts("ok parked_death");
}

/* A worker that dies idle while holding a view on a region the
   controller lent it: the death watch's off-thread reap hands the
   force-reclaim to the controller's thread, whose next verb runs it —
   the lent-region ledger empties and the region rejoins the free list.
   Before the fix no path on the controller ever forced it. */
static void test_idle_death_force(void) {
  mizu_pool_opts opts;
  mizu_pool_opts_init(&opts);
  opts.max_workers = 1;
  opts.max_submitters = 2;
  opts.injection_cap = 8;
  opts.per_worker_cap = 8;
  opts.result_slots = 16;
  opts.slot_size = 512;
  mizu_binding b;
  mizu_binding_bytes(&b);
  b.stage = zc_loan_stage;
  mizu_pool *ctrl;
  assert(mizu_pool_create(&ctrl, &opts, &b) == MIZU_OK);
  assert(mizu_pool_token(ctrl, child_token, sizeof child_token) == MIZU_OK);
  pid_t w = spawn(ROLE_WORKER_HOLD, 0);
  uint32_t slot0 = 0;
  assert(mizu_pool_ready_wait(ctrl, &slot0, 1, 5000) == MIZU_OK);

  static unsigned char big[4096];
  memset(big, 0x5A, sizeof big);
  mizu_bytes tb = { big, sizeof big };
  mizu_task t;
  assert(mizu_pool_submit(ctrl, &tb, &t, 1000) == MIZU_OK);
  void *obj = NULL;
  assert(mizu_pool_collect(ctrl, &t, &obj, 5000) == MIZU_OK);
  mizu_bytes_free(obj);
  static mizu_pool_dump d = { .size = sizeof(mizu_pool_dump) };
  assert(mizu_pool_dump_get(ctrl, &d) == MIZU_OK);
  assert(d.ledger_entries == 1 && d.fl_entries == 0);   /* lent: the view */

  kill(w, SIGKILL);
  assert(wait_signalled(w) == SIGKILL);
  mizu_pool_info info = { .size = sizeof(mizu_pool_info) };
  int reaped = 0;
  for (int i = 0; i < 500 && !reaped; i++) {
    assert(mizu_pool_info_get(ctrl, &info) == MIZU_OK);
    reaped = info.worker_state[0] == MIZU_WK_FREE;
    if (!reaped) sleep_ms(10);
  }
  assert(reaped);
  mizu_bytes small = { (void *) "x", 1 };
  mizu_task t2;
  assert(mizu_pool_submit(ctrl, &small, &t2, 1000) == MIZU_OK);   /* drains */
  assert(mizu_pool_dump_get(ctrl, &d) == MIZU_OK);
  assert(d.ledger_entries == 0 && d.fl_entries == 1);
  assert(mizu_pool_cancel(ctrl, &t2) == 1);
  assert(mizu_pool_stop(ctrl, 5000) == MIZU_OK);
  mizu_pool_destroy(ctrl);
  puts("ok idle_death_force");
}

int main(void) {
  test_worker_death();
  test_parked_death();
  test_idle_death_force();
  test_orphan_deque_drain();
  test_owner_death();
  test_owner_death_notify(1);
  test_owner_death_notify(0);
  test_submitter_death();
  test_stop_live_workers();
  test_lame_duck();
  test_fork_abandon();
  test_abandon_watches();
  puts("test_pool integration: all passed");
  return 0;
}

#endif
