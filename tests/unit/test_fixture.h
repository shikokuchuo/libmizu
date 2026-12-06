#ifndef MIZU_TEST_FIXTURE_H
#define MIZU_TEST_FIXTURE_H

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int test_fixture_hex(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static size_t test_layout_fixture(const char *id, unsigned char *out,
                                  size_t cap) {
  FILE *f = fopen("tests/interop/layout.txt", "r");
  assert(f != NULL);
  char line[4096];
  const size_t idn = strlen(id);
  size_t n = 0;
  int found = 0;
  while (fgets(line, sizeof line, f) != NULL) {
    if (strncmp(line, id, idn) != 0 || strncmp(line + idn, " | ", 3) != 0)
      continue;
    assert(!found);
    found = 1;
    const char *s = line + idn + 3;
    while (*s != '\0' && *s != '\n' && *s != ' ') {
      const int hi = test_fixture_hex((unsigned char) s[0]);
      const int lo = test_fixture_hex((unsigned char) s[1]);
      assert(hi >= 0 && lo >= 0 && n < cap);
      out[n++] = (unsigned char) ((hi << 4) | lo);
      s += 2;
    }
  }
  assert(found && fclose(f) == 0);
  return n;
}

#endif
