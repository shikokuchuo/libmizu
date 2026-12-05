#!/usr/bin/env bash
# Keep multi-writer parked/notify words behind the two internal RMW accessors.

set -euo pipefail

ROOT="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
STATUS=0
ATOMIC='atomic_(fetch_(or|and|xor|add|sub)|exchange|compare_exchange_(strong|weak)|store)(_explicit)?[[:space:]]*\('

reject() {
  local file=$1 pattern=$2 matches
  matches=$(grep -nE "$pattern" "$ROOT/$file" || true)
  if [ -n "$matches" ]; then
    printf 'check-rmw: direct multi-writer word write in %s\n%s\n' "$file" "$matches" >&2
    STATUS=1
  fi
}

reject src/channel.c "$ATOMIC[[:space:]]*&?[[:space:]]*c->(self_parked|peer_parked)"
reject src/notify.c "$ATOMIC[[:space:]]*&?[[:space:]]*word"
POOL_MATCHES=$(grep -nE "$ATOMIC[[:space:]]*([^,]*(\.|->)notify|&?[[:space:]]*word)" "$ROOT/src/pool.c" |
  grep -vF 'atomic_store_explicit(&me->notify, 0, memory_order_relaxed);' || true)
if [ -n "$POOL_MATCHES" ]; then
  printf 'check-rmw: direct pool submitter notify write (apart from the reviewed slot-claim reset)\n%s\n' \
    "$POOL_MATCHES" >&2
  STATUS=1
fi

if [ "$STATUS" -eq 0 ]; then
  echo "check-rmw: ok"
fi
exit "$STATUS"
