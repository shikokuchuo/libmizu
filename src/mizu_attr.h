/* Shared compiler attributes; no system-header dependencies. */

#ifndef MIZU_ATTR_H
#define MIZU_ATTR_H

/* Cold failure paths stay out of hot-verb layout and inline budgets. */
#if defined(_MSC_VER)
#  define MIZU_COLD
#else
#  define MIZU_COLD __attribute__((cold))
#endif

#endif /* MIZU_ATTR_H */
