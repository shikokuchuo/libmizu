#!/usr/bin/env bash

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SCRATCH="${PA_SCRATCH_DIR:-${TMPDIR:-/tmp}}"
[ -d "$SCRATCH" ] || { echo "test_check_rmw.sh: missing scratch directory $SCRATCH" >&2; exit 1; }
WORK=$(mktemp -d "$SCRATCH/libmizu-check-rmw.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM

fail() {
  echo "test_check_rmw.sh: $*" >&2
  exit 1
}

make_root() {
  local dir=$1
  mkdir -p "$dir/src"
  cat > "$dir/src/channel.c" <<'EOF'
void f(void) { mizu_wait_or(c->self_parked, bits, memory_order_relaxed); }
EOF
  cat > "$dir/src/notify.c" <<'EOF'
void f(void) { mizu_wait_and(word, bits, memory_order_seq_cst); }
EOF
  cat > "$dir/src/pool.c" <<'EOF'
/* Reviewed one-writer exception: slot-claim reset. */
void f(void) { atomic_store_explicit(&me->notify, 0, memory_order_relaxed); }
EOF
}

expect_failure() {
  local dir=$1 log="$WORK/failure.log"
  if "$ROOT/tools/check-rmw.sh" "$dir" >"$log" 2>&1; then
    fail "$(basename "$dir") passed unexpectedly"
  fi
  if ! grep -q 'check-rmw:' "$log"; then
    cat "$log" >&2
    fail "$(basename "$dir") failed for the wrong reason"
  fi
}

make_root "$WORK/valid"
"$ROOT/tools/check-rmw.sh" "$WORK/valid" >/dev/null

for kind in channel notify pool_rmw pool_alias pool_store; do
  dir="$WORK/$kind"
  make_root "$dir"
  case "$kind" in
    channel)
      echo 'void g(void) { atomic_fetch_or_explicit(c->peer_parked, 1, memory_order_relaxed); }' >> "$dir/src/channel.c"
      ;;
    notify)
      echo 'void g(void) { atomic_fetch_and_explicit(word, ~1u, memory_order_seq_cst); }' >> "$dir/src/notify.c"
      ;;
    pool_rmw)
      echo 'void g(void) { atomic_fetch_and_explicit(&p->sub[j].notify, ~1u, memory_order_acq_rel); }' >> "$dir/src/pool.c"
      ;;
    pool_alias)
      echo 'void g(void) { atomic_fetch_and_explicit(word, ~1u, memory_order_acq_rel); }' >> "$dir/src/pool.c"
      ;;
    pool_store)
      echo 'void g(void) { atomic_store_explicit(&s->notify, 0, memory_order_relaxed); }' >> "$dir/src/pool.c"
      ;;
  esac
  expect_failure "$dir"
done

echo "check-rmw regression tests: ok"
