#include "internal.h"

#include <stdarg.h>
#include <stdio.h>

MIZU_COLD void mizu_err_record(mizu_handle *h, mizu_errcat cat, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(h->errmsg, sizeof(h->errmsg), fmt, ap);
  va_end(ap);
  h->errcat = cat;
  mizu_err_shadow(h, h->id, cat, h->errmsg);
}

MIZU_COLD void mizu_err_record_const(const mizu_handle *h, mizu_errcat cat,
                                     const char *fmt, ...) {
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  mizu_err_record_tls(cat, "%s", msg);
  if (h != NULL) mizu_err_shadow(h, h->id, cat, msg);
}

uint64_t mizu_handle_next_id(void) {
  static _Atomic uint64_t next = 0;
  return atomic_fetch_add_explicit(&next, 1, memory_order_relaxed) + 1;
}

MIZU_COLD void mizu_err_record_create(mizu_errcat cat, const char *what,
                                     uint64_t size) {
  const char *summary, *hint;
  mizu_err_describe(cat, &summary, &hint);
  mizu_err_record_tls(cat, "cannot create %s (%llu bytes): %s%s%s", what,
                     (unsigned long long) size, summary,
                     hint[0] != '\0' ? ". " : "", hint);
}
