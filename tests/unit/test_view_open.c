/* Unit tier: the zc consumer opens (mizu_shm_open_view and its flags
   form). The default open performs the counted add fused; NOCOUNT skips
   it, leaving the mizu_zc_ref timing to the caller (a binding whose wrap
   can fail between map and count). Assert-based; run via `make test`. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include "internal.h"

#ifdef MIZU_TEST_HOOKS
static int fail_view_protect(void *addr, size_t size) {
  (void) addr;
  (void) size;
  return -1;
}
#endif

#ifndef _WIN32
static void expect_tail_store(mizu_shm *view, int succeeds) {
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    /* a sanitizer's own handler turns the fault into a plain exit */
    signal(SIGSEGV, SIG_DFL);
    signal(SIGBUS, SIG_DFL);
    ((volatile unsigned char *) mizu_shm_addr(view))[mizu_shm_size(view) - 1] =
      0x5C;
    _exit(0);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  if (succeeds) {
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  } else {
    assert(WIFSIGNALED(status) &&
           (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS));
  }
}
#endif

static void write_scalar_tensor(mizu_shm *shm) {
  mizu_tensor_desc desc;
  memset(&desc, 0, sizeof desc);
  desc.code = MIZU_DL_FLOAT;
  desc.bits = 32;
  desc.lanes = 1;
  desc.device_type = MIZU_DL_CPU;
  unsigned char *data = mizu_mizt_write(mizu_shm_addr(shm), &desc);
  assert(data != NULL);
  memset(data, 0xA5, 4);
}

int main(void) {
  mizu_shm *shm = NULL;
  assert(mizu_shm_create(&shm, 65536) == MIZU_OK);   /* > any page size:
     the view open mprotects the tail */
  /* a fresh region is zero-filled: the refcount word starts at 0 */
  assert(mizu_zc_refcount(shm) == 0);

  /* NOCOUNT: the open leaves the count untouched until the explicit
     ref, and the split protection still applies (page 0 writable). */
  mizu_shm *v1 = NULL;
  assert(mizu_shm_open_view_flags(&v1, mizu_shm_name(shm),
                                 MIZU_OPEN_VIEW_NOCOUNT) == MIZU_OK);
  assert(mizu_zc_refcount(shm) == 0);
#ifndef _WIN32
  expect_tail_store(v1, 0);
#endif

  /* the default form keeps the fused counted add — behind a layout
     gate: a region without a layout magic (a control region named by a
     torn REF would be one) takes no add on its offset 24 */
  mizu_shm *v2 = NULL;
  assert(mizu_shm_open_view(&v2, mizu_shm_name(shm)) == MIZU_ERR);
  assert(strstr(mizu_last_error_message(), "not a layout region") != NULL);
  assert(mizu_zc_refcount(shm) == 0);
  mizu_mizh_write(mizu_shm_addr(shm), MIZU_TYPE_RAW, 0);
  mizu_zc_ref(v1);
  assert(mizu_zc_refcount(shm) == 1);
  assert(mizu_shm_open_view(&v2, mizu_shm_name(shm)) == MIZU_OK);
  assert(mizu_zc_refcount(shm) == 2);

#ifdef MIZU_TEST_HOOKS
  mizu_shm *rejected = NULL;
  const uint32_t count_before = mizu_zc_refcount(shm);
  mizu_view_protect_test_hook = fail_view_protect;
  mizu_status protect_rc = mizu_shm_open_view(&rejected, mizu_shm_name(shm));
  mizu_view_protect_test_hook = NULL;
  if (protect_rc == MIZU_OK) {
    mizu_zc_unref(rejected);
    mizu_shm_close(rejected, 0);
  }
  assert(protect_rc == MIZU_ERR);
  assert(rejected == NULL);
  assert(mizu_zc_refcount(shm) == count_before);
  assert(strstr(mizu_last_error_message(), "cannot protect view region") != NULL);
  const uint32_t upgrade_count = mizu_zc_refcount(shm);
  mizu_view_protect_test_hook = fail_view_protect;
  const mizu_status upgrade_rc = mizu_shm_view_rw(v1);
  mizu_view_protect_test_hook = NULL;
  assert(upgrade_rc == MIZU_ERR);
  assert(v1->view_rw == 0 && mizu_zc_refcount(shm) == upgrade_count);
#ifndef _WIN32
  expect_tail_store(v1, 0);
#endif
#endif
  assert(mizu_shm_view_rw(v2) == MIZU_OK);
  assert(mizu_shm_view_rw(v2) == MIZU_OK);
  assert(mizu_zc_refcount(shm) == 2);
#ifndef _WIN32
  expect_tail_store(v2, 1);
#else
  ((unsigned char *) mizu_shm_addr(v2))[mizu_shm_size(v2) - 1] = 0x5C;
#endif

  /* a vanished name fails the flags form with the thread-local slot set.
     PID-keyed: no stray region from another run ever matches. */
  char gname[64];
  int gn = snprintf(gname, sizeof(gname), "/mizu_0_%ld", mizu_self_pid());
  assert(gn > 0 && (size_t) gn < sizeof(gname));
  mizu_shm *gone = NULL;
  assert(mizu_shm_open_view_flags(&gone, gname,
                                 MIZU_OPEN_VIEW_NOCOUNT) == MIZU_ERR);
  assert(mizu_last_error_category() != MIZU_ERRCAT_NONE);

  /* the wire-name grammar gate: a traversal or malformed name is
     refused before the open (whose counted add writes offset 24) */
  const char *bad_names[] = {
    "/mizu_../x", "/mizu_1", "/mizu_1_2x", "/mizu__1", "/etc/mizu_1_2"
  };
  for (size_t i = 0; i < sizeof bad_names / sizeof *bad_names; i++) {
    mizu_shm *bad = NULL;
    assert(mizu_shm_open_view_flags(&bad, bad_names[i], 0) == MIZU_ERR);
    assert(bad == NULL);
  }

  /* Past the prefault gate (MIZU_VIEW_PREFAULT_MIN, 1 MiB): the open's
     MADV_POPULATE_READ leaves the read-only tail resident where the
     kernel has it (>= 5.14), and the view reads exactly what the creator
     wrote. */
  mizu_shm *big = NULL;
  assert(mizu_shm_create(&big, 2 << 20) == MIZU_OK);
  unsigned char *baddr = mizu_shm_addr(big);
  mizu_mizh_write(baddr, MIZU_TYPE_RAW, 0);
  atomic_store(mizu_zc_rc(baddr), 1);
  const size_t bsize = mizu_shm_size(big);
  baddr[bsize / 2] = 0x5A;
  baddr[bsize - 1] = 0xA5;
  mizu_shm *bv = NULL;
  assert(mizu_shm_open_view(&bv, mizu_shm_name(big)) == MIZU_OK);
  const unsigned char *vaddr = mizu_shm_addr(bv);
  assert(vaddr[bsize / 2] == 0x5A && vaddr[bsize - 1] == 0xA5);
  assert(mizu_zc_refcount(big) == 2);
#if defined(__linux__)
  /* Residency is asserted only where POPULATE_READ works (the pre-5.14
     fallback leaves the mapping lazy by design). */
  const long ps = sysconf(_SC_PAGESIZE);
  void *probe = mmap(NULL, (size_t) ps, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(probe != MAP_FAILED);
  const int has_populate = madvise(probe, (size_t) ps, MADV_POPULATE_READ) == 0;
  munmap(probe, (size_t) ps);
  if (has_populate) {
    const size_t npages = (bsize + (size_t) ps - 1) / (size_t) ps;
    unsigned char *res = malloc(npages);
    assert(res != NULL);
    assert(mincore(mizu_shm_addr(bv), bsize, res) == 0);
    assert((res[npages / 2] & 1) && (res[npages - 1] & 1));
    free(res);
  }
#endif
  mizu_zc_unref(bv);
  mizu_shm_close(bv, 0);
  mizu_shm_close(big, 1);

  mizu_shm *tensor = NULL;
  assert(mizu_shm_create(&tensor, 65536) == MIZU_OK);
  write_scalar_tensor(tensor);
  mizu_shm *tensor_counted = NULL, *tensor_nocount = NULL;
  assert(mizu_shm_open_view(&tensor_counted, mizu_shm_name(tensor)) == MIZU_OK);
  assert(mizu_zc_refcount(tensor) == 1 && tensor_counted->view_rw == 1);
  assert(mizu_shm_open_view_flags(&tensor_nocount, mizu_shm_name(tensor),
                                 MIZU_OPEN_VIEW_NOCOUNT) == MIZU_OK);
  assert(mizu_zc_refcount(tensor) == 1 && tensor_nocount->view_rw == 1);
  ((unsigned char *) mizu_shm_addr(tensor_counted))[mizu_shm_size(tensor) - 1] =
    0x31;
  ((unsigned char *) mizu_shm_addr(tensor_nocount))[mizu_shm_size(tensor) - 1] =
    0x32;
  assert(mizu_shm_view_rw(tensor_counted) == MIZU_OK);
  assert(mizu_shm_view_rw(tensor_nocount) == MIZU_OK);
  mizu_zc_ref(tensor_nocount);
  assert(mizu_zc_refcount(tensor) == 2);
  mizu_zc_unref(tensor_counted);
  mizu_zc_unref(tensor_nocount);
  mizu_shm_close(tensor_counted, 0);
  mizu_shm_close(tensor_nocount, 0);
  mizu_shm_close(tensor, 1);

  mizu_shm *recycled = NULL;
  assert(mizu_shm_create(&recycled, 65536) == MIZU_OK);
  mizu_mizh_write(mizu_shm_addr(recycled), MIZU_TYPE_RAW, 0);
  mizu_shm *held = NULL;
  assert(mizu_shm_open_view(&held, mizu_shm_name(recycled)) == MIZU_OK);
  assert(held->view_rw == 0);
  mizu_zc_unref(held);
  write_scalar_tensor(recycled);
  mizu_mizt_geom geom;
  assert(mizu_mizt_check(mizu_shm_addr(held), mizu_shm_size(held), &geom) == 0);
  assert(mizu_shm_view_rw(held) == MIZU_OK);
  ((unsigned char *) geom.data)[0] = 0x5A;
  assert(((unsigned char *) mizu_shm_addr(recycled))[64] == 0x5A);
  mizu_shm_close(held, 0);
  mizu_shm_close(recycled, 1);

  mizu_zc_unref(v1);
  mizu_zc_unref(v2);
  mizu_shm_close(v1, 0);
  mizu_shm_close(v2, 0);
  mizu_shm_close(shm, 1);

  mizu_shm *counted = NULL;
  assert(mizu_shm_create(&counted, 4096) == MIZU_OK);
  const uint32_t layout_magics[] = {
    MIZU_MAGIC_VEC, MIZU_MAGIC_STR, MIZU_MAGIC_LIST, MIZU_MAGIC_TENSOR
  };
  for (size_t i = 0; i < sizeof layout_magics / sizeof *layout_magics; i++) {
    memcpy(mizu_shm_addr(counted), &layout_magics[i], sizeof layout_magics[i]);
    mizu_zc_ref(counted);
    assert(mizu_zc_refcount(counted) == 1);
    mizu_zc_unref(counted);
  }
#if defined(MIZU_DEBUG) && !defined(_WIN32)
  mizu_morsel_hdr mh;
  assert(mizu_morsel_layout(&mh, 1, 1, 1, 0, 0, 0, 0, 1) != 0);
  memcpy(mizu_shm_addr(counted), &mh, sizeof mh);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    mizu_zc_ref(counted);
    _exit(0);
  }
  int status;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
  assert(mizu_zc_refcount(counted) == 0);
#endif
  mizu_shm_close(counted, 1);

  printf("test_view_open: OK\n");
  return 0;
}
