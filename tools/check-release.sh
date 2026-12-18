#!/usr/bin/env bash
# Prove test/debug-only internals stay out of the release archive while the
# production Arrow writer remains available to mizu_arrow_stage().

set -euo pipefail

ARCHIVE="${1:-libmizu.a}"
SYMBOLS=$(nm "$ARCHIVE" | awk 'NF >= 2 {
  type = $(NF - 1)
  sym = $NF
  sub(/^_/, "", sym)
  print type, sym
}')

forbidden=$(printf '%s\n' "$SYMBOLS" | awk '$2 ~ /^(mizu_assert_fail|mizu_pool_stop_test_hook|mizu_pool_release_test_hook|mizu_pool_rehome_test_hook|mizu_stage_bytes_test_fail|mizu_arrow_rows|mizu_log_trunc_min|mizu_view_protect_test_hook)$/ { print $2 }')
if [ -n "$forbidden" ]; then
  echo "check-release: debug/test-only symbol in $ARCHIVE" >&2
  printf '%s\n' "$forbidden" >&2
  exit 1
fi

# An undefined reference proves only that a caller remains in the archive.
if ! printf '%s\n' "$SYMBOLS" | awk '$1 ~ /^[Tt]$/ && $2 == "mizu_arrow_write" { found = 1 } END { exit !found }'; then
  echo "check-release: production mizu_arrow_write missing from $ARCHIVE" >&2
  exit 1
fi

echo "check-release: ok"
