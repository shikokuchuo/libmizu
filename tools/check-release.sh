#!/usr/bin/env bash
# Prove test/debug-only internals stay out of the release archive while the
# production Arrow writer remains available to mizu_arrow_stage().

set -euo pipefail

ARCHIVE="${1:-libmizu.a}"

symbols() {
  nm "$ARCHIVE" | awk '{ sym = $NF; sub(/^_/, "", sym); print sym }'
}

if symbols | grep -E '^(mizu_assert_fail|mizu_pool_stop_test_hook|mizu_arrow_rows)$' >/dev/null; then
  echo "check-release: debug/test-only symbol in $ARCHIVE" >&2
  symbols | grep -E '^(mizu_assert_fail|mizu_pool_stop_test_hook|mizu_arrow_rows)$' >&2
  exit 1
fi

if ! symbols | grep -x 'mizu_arrow_write' >/dev/null; then
  echo "check-release: production mizu_arrow_write missing from $ARCHIVE" >&2
  exit 1
fi

echo "check-release: ok"
