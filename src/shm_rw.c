/* Writable attach and populated create — what the plain region layer
   (shm.c) deliberately does not provide. The plain consumer open maps
   read-only, right for write-once shared objects and SHM_RAW payloads;
   channel/pool control regions are mutable shared state (both sides
   write ring indices, parker epochs, the control block), so peers attach
   through here. */

#include <stdlib.h>
#include <stdio.h>
#include "internal.h"

/* Pre-fault touch stride: one store per 4 KiB never skips a page
   (16 KiB pages on arm64 macOS take four stores). */
#define MIZU_TOUCH_STRIDE 4096

/* View-open prefault gate (Linux): a bulk view (a pool task argument, a
   frame's columns) is read in full, and demand faulting there is a soft
   fault per page — 2,048 per 8 MB — where one MADV_POPULATE_READ installs
   the PTEs. Below the gate the mapping stays lazy: a partial read (a
   list-tree view's extracted elements) never pays for untouched pages,
   and the demand-fault total is bounded at 256 pages. */
#define MIZU_VIEW_PREFAULT_MIN ((size_t) 1 << 20)

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int mizu_shm_open_rw_stack(mizu_shm *shm, const char *name, int populate) {

  shm->addr = NULL;
  shm->size = 0;
  shm->handle = NULL;
  if (mizu_shm_set_name(shm, name) != 0) return -1;

  HANDLE h = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
  if (h == NULL) return -1;

  void *addr = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  if (addr == NULL) {
    CloseHandle(h);
    return -1;
  }

  MEMORY_BASIC_INFORMATION mbi;
  if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0) {
    UnmapViewOfFile(addr);
    CloseHandle(h);
    return -1;
  }

  /* RegionSize is the view's page-rounded span (a section's created
     size is not recoverable through a documented API); the excess is a
     bounded run of zero-filled mapped pages, and consumers validate the
     region's inner geometry against creator-stamped sizes. No
     mapping-time flag on Windows: read-touch to populate. Reads only —
     the region is live, creator-initialized state. */
  if (populate)
    for (size_t off = 0; off < mbi.RegionSize; off += MIZU_TOUCH_STRIDE)
      (void) ((const volatile unsigned char *) addr)[off];

  shm->addr = addr;
  shm->size = mbi.RegionSize;
  shm->handle = h;
  return 0;
}

#else /* POSIX */

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#ifndef MAP_POPULATE
#define MAP_POPULATE 0
#endif

int mizu_shm_open_rw_stack(mizu_shm *shm, const char *name, int populate) {
  /* Pre-fault when asked, unlike the plain read-only consumer open: the
     whole ring is hot on the peer, so one populate beats faulting on the
     hot path. Lazy attaches (map contexts) opt out. */
  if (mizu_shm_map_named(shm, name, O_RDWR, PROT_READ | PROT_WRITE,
                         /* NOLINTNEXTLINE(bugprone-branch-clone) */
                         MAP_SHARED | (populate ? MAP_POPULATE : 0)) != 0)
    return -1;
  void *addr = shm->addr;
  const size_t size = shm->size;

#ifndef __linux__
  /* No MAP_POPULATE here: read-touch is the pre-fault. Reads only — the
     creator's populated create already materialized the pages; each touch
     just fills this process's page table off the hot path. */
  if (populate)
    for (size_t off = 0; off < size; off += MIZU_TOUCH_STRIDE)
      (void) ((const volatile unsigned char *) addr)[off];
#endif

#if defined(__linux__)
  /* Collapse to huge folios (kernel >= 6.1): with the extent-aligned
     mapping this succeeds under the stock shmem_enabled=[never] — no
     PMD-mapping there, the win is the huge folio in the page cache (this
     attach's PTEs install extent-at-a-time, and every later mapper
     faults against it). Populated attaches only: a lazy attach must keep
     demand paging. Round down to whole extents: a partial tail extent
     EINVALs the call. Failure is benign. */
  if (populate && size >= MIZU_HUGE_EXTENT)
    (void) madvise(addr, size & ~(MIZU_HUGE_EXTENT - 1), MADV_COLLAPSE);
#endif
  return 0;
}

#ifdef __linux__
/* Linux-only: macOS has no mapping-time populate flag (the fallback below
   uses the plain open). */
mizu_shm *mizu_shm_open_ro_heap(const char *name) {
  mizu_shm *shm = malloc(sizeof(mizu_shm));
  if (shm == NULL) return NULL;
  if (mizu_shm_map_named(shm, name, O_RDONLY, PROT_READ,
                         MAP_SHARED | MAP_POPULATE) != 0) {
    free(shm);
    return NULL;
  }
#ifdef MADV_HUGEPAGE
  if (shm->size >= MIZU_HUGE_EXTENT)
    (void) madvise(shm->addr, shm->size, MADV_HUGEPAGE);
#endif
  return shm;
}
#endif /* __linux__ */

#endif /* _WIN32 */

#ifdef MIZU_TEST_HOOKS
int (*mizu_view_protect_test_hook)(void *, size_t) = NULL;
#endif

static int mizu_view_protect_tail(void *addr, size_t size, int writable) {
#ifdef MIZU_TEST_HOOKS
  if (mizu_view_protect_test_hook != NULL)
    return mizu_view_protect_test_hook(addr, size);
#endif
#ifdef _WIN32
  DWORD old;
  return VirtualProtect(addr, size, writable ? PAGE_READWRITE : PAGE_READONLY,
                        &old) ? 0 : -1;
#else
  return mprotect(addr, size, writable ? PROT_READ | PROT_WRITE : PROT_READ);
#endif
}

static size_t mizu_view_page_size(void) {
#ifdef _WIN32
  static DWORD pagesz = 0;
  if (pagesz == 0) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    pagesz = si.dwPageSize;
  }
  return (size_t) pagesz;
#else
  static long pagesz = 0;
  if (pagesz == 0) pagesz = sysconf(_SC_PAGESIZE);
  return (size_t) pagesz;
#endif
}

#ifndef __linux__
mizu_shm *mizu_shm_open_ro_heap(const char *name) {
  return mizu_shm_open_heap(name);
}
#endif

mizu_shm *mizu_shm_open_rw_heap(const char *name, int populate) {
  mizu_shm *shm = malloc(sizeof(mizu_shm));
  if (shm == NULL) return NULL;
  if (mizu_shm_open_rw_stack(shm, name, populate) != 0) {
    free(shm);
    return NULL;
  }
  return shm;
}

/* Linux's plain create already maps MAP_POPULATE; macOS and Windows have
   no mmap-time flag, so touch one byte per page — the creator pays the
   zero-fill once, and every later first access on either side is a soft
   fault on a resident page. */
mizu_errcat mizu_shm_create_populate(mizu_shm *shm, size_t size) {
  mizu_errcat rc = mizu_shm_create_stack(shm, size);
#ifndef __linux__
  if (rc == MIZU_ERRCAT_NONE) {
    volatile unsigned char *b = (volatile unsigned char *) shm->addr;
    for (size_t off = 0; off < size; off += MIZU_TOUCH_STRIDE) b[off] = 0;
  }
#endif
#if defined(__linux__)
  /* The plain create's MADV_HUGEPAGE is inert under the stock
     shmem_enabled=[never]; a synchronous collapse works regardless (the
     mapping is extent-aligned), and the populated pages already exist.
     Round down to whole extents: control-region sizes are not extent
     multiples, and a partial tail extent EINVALs the call. Failure is
     benign. */
  if (rc == MIZU_ERRCAT_NONE && size >= MIZU_HUGE_EXTENT &&
      madvise(shm->addr, size & ~(MIZU_HUGE_EXTENT - 1), MADV_COLLAPSE) == 0)
    shm->collapsed = 1;
#endif
  return rc;
}

// Public writable / view opens and the zc protocol words (mizu.h) --------------

mizu_status mizu_shm_open_rw(mizu_shm **out, const char *name, int populate) {
  *out = mizu_shm_open_rw_heap(name, populate);
  if (*out != NULL) return MIZU_OK;
  mizu_err_record_tls(MIZU_ERRCAT_OTHER, "cannot open region '%s'", name);
  return MIZU_ERR;
}

mizu_status mizu_shm_open_view_flags(mizu_shm **out, const char *name,
                                   uint32_t flags) {
  /* the name is wire-carried: the exact grammar gate keeps a "/../"
     traversal out of the open (whose counted add writes offset 24) */
  if (!mizu_name_valid(name)) {
    mizu_err_record_tls(MIZU_ERRCAT_OTHER, "malformed region name");
    return MIZU_ERR;
  }
  mizu_shm *shm = mizu_shm_open_rw_heap(name, 0);
  if (shm == NULL) {
    mizu_err_record_tls(MIZU_ERRCAT_OTHER, "cannot open region '%s'", name);
    return MIZU_ERR;
  }
  size_t size = shm->size;
  /* the counted add writes offset 24: a region too small for the header
     band is refused in both forms, and the default form also refuses a
     region that is not a layout region at all — a control region (the
     pool header, a channel preamble) named by a torn or hostile REF
     would otherwise take the add on its own word at that offset. NOCOUNT
     callers validate the layout before their own add. */
  if (size < MIZU_HEADER_SIZE) {
    mizu_shm_close(shm, 0);
    mizu_err_record_tls(MIZU_ERRCAT_OTHER, "region '%s' too small for a view",
                        name);
    return MIZU_ERR;
  }
  uint32_t magic;
  memcpy(&magic, shm->addr, sizeof magic);
  if (!(flags & MIZU_OPEN_VIEW_NOCOUNT) && magic != MIZU_MAGIC_VEC &&
      magic != MIZU_MAGIC_STR && magic != MIZU_MAGIC_LIST &&
      magic != MIZU_MAGIC_TENSOR) {
    mizu_shm_close(shm, 0);
    mizu_err_record_tls(MIZU_ERRCAT_OTHER,
                        "region '%s' is not a layout region", name);
    return MIZU_ERR;
  }
  shm->view_rw = magic == MIZU_MAGIC_TENSOR;
  const size_t pagesz = mizu_view_page_size();
  /* MapViewOfFile offsets must be 64 KiB allocation-granularity aligned,
     so a second view starting at page 1 fails: one RW view, then protect
     the tail. MIZT consumers instead get the existing RW mapping. */
  if (!shm->view_rw && size > pagesz &&
      mizu_view_protect_tail((unsigned char *) shm->addr + pagesz,
                             size - pagesz, 0) != 0) {
    mizu_shm_close(shm, 0);
    mizu_err_record_tls(MIZU_ERRCAT_OTHER,
                        "cannot protect view region '%s'", name);
    return MIZU_ERR;
  }
#if defined(__linux__)
  /* Prefault the view tail past the gate (MIZU_VIEW_PREFAULT_MIN):
     bulk readers skip the per-page fault loop. Any failure (EINVAL on a
     pre-5.14 kernel) leaves the mapping lazy — an optimization, never a
     failure mode. Page 0 sits out: the counted add faults it RW anyway. */
  if (size >= MIZU_VIEW_PREFAULT_MIN && size > (size_t) pagesz)
    (void) madvise((unsigned char *) shm->addr + pagesz, size - pagesz,
                   MADV_POPULATE_READ);
#endif
  if (!(flags & MIZU_OPEN_VIEW_NOCOUNT))
    atomic_fetch_add_explicit(mizu_zc_rc(shm->addr), 1, memory_order_acq_rel);
  *out = shm;
  return MIZU_OK;
}

mizu_status mizu_shm_open_view(mizu_shm **out, const char *name) {
  return mizu_shm_open_view_flags(out, name, 0);
}

mizu_status mizu_shm_view_rw(mizu_shm *shm) {
  if (shm->view_rw) return MIZU_OK;
  const size_t pagesz = mizu_view_page_size();
  if (shm->size > pagesz &&
      mizu_view_protect_tail((unsigned char *) shm->addr + pagesz,
                             shm->size - pagesz, 1) != 0) {
    mizu_err_record_tls(MIZU_ERRCAT_OTHER,
                        "cannot protect view region '%s' read-write", shm->name);
    return MIZU_ERR;
  }
  shm->view_rw = 1;
  return MIZU_OK;
}

void mizu_zc_ref(mizu_shm *shm) {
#ifdef MIZU_DEBUG
  uint32_t magic;
  memcpy(&magic, shm->addr, sizeof magic);
  MIZU_ASSERT(magic == MIZU_MAGIC_VEC || magic == MIZU_MAGIC_STR ||
              magic == MIZU_MAGIC_LIST || magic == MIZU_MAGIC_TENSOR);
#endif
  atomic_fetch_add_explicit(mizu_zc_rc(shm->addr), 1, memory_order_acq_rel);
}

void mizu_zc_unref(mizu_shm *shm) {
  atomic_fetch_sub_explicit(mizu_zc_rc(shm->addr), 1, memory_order_acq_rel);
}

uint32_t mizu_zc_refcount(const mizu_shm *shm) {
  return atomic_load_explicit(mizu_zc_rc(shm->addr), memory_order_acquire);
}

uint32_t mizu_zc_flags(const mizu_shm *shm) {
  return atomic_load_explicit(mizu_zc_flags_(shm->addr), memory_order_acquire);
}

void mizu_zc_flag_refheld(mizu_shm *shm) {
  atomic_fetch_or_explicit(mizu_zc_flags_(shm->addr), MIZU_ZC_FLAG_REFHELD,
                           memory_order_acq_rel);
}
