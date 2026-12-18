#!/usr/bin/env bash

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SCRATCH="${PA_SCRATCH_DIR:-${TMPDIR:-/tmp}}"
[ -d "$SCRATCH" ] || { echo "test_check_release.sh: missing scratch directory $SCRATCH" >&2; exit 1; }
WORK=$(mktemp -d "$SCRATCH/libmizu-check-release.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM

CC=${CC:-cc}
AR=${AR:-ar}

fail() {
  echo "test_check_release.sh: $*" >&2
  exit 1
}

cat > "$WORK/valid.c" <<'EOF'
void mizu_arrow_write(void) {}
EOF
cat > "$WORK/undefined.c" <<'EOF'
extern void mizu_arrow_write(void);
void (*release_check_probe(void))(void) { return mizu_arrow_write; }
EOF
cat > "$WORK/forbidden.c" <<'EOF'
void mizu_arrow_write(void) {}
void mizu_assert_fail(void) {}
EOF
cat > "$WORK/forbidden_stage.c" <<'EOF'
void mizu_arrow_write(void) {}
int mizu_stage_bytes_test_fail;
EOF
cat > "$WORK/forbidden_log.c" <<'EOF'
void mizu_arrow_write(void) {}
long mizu_log_trunc_min(void) { return 256; }
EOF
cat > "$WORK/forbidden_view.c" <<'EOF'
void mizu_arrow_write(void) {}
int (*mizu_view_protect_test_hook)(void *, unsigned long);
EOF
cat > "$WORK/forbidden_release.c" <<'EOF'
void mizu_arrow_write(void) {}
void (*mizu_pool_release_test_hook)(void *);
EOF
cat > "$WORK/forbidden_rehome.c" <<'EOF'
void mizu_arrow_write(void) {}
void (*mizu_pool_rehome_test_hook)(void *, int);
EOF

for unit in valid undefined forbidden forbidden_stage forbidden_log forbidden_view forbidden_release forbidden_rehome; do
  "$CC" -c "$WORK/$unit.c" -o "$WORK/$unit.o"
  "$AR" rcs "$WORK/$unit.a" "$WORK/$unit.o"
done

expect_failure() {
  local archive=$1 message=$2 log
  log="$WORK/$(basename "$archive" .a).log"
  if "$ROOT/tools/check-release.sh" "$archive" >"$log" 2>&1; then
    fail "$(basename "$archive") passed unexpectedly"
  fi
  if ! grep -q "$message" "$log"; then
    cat "$log" >&2
    fail "$(basename "$archive") failed for the wrong reason"
  fi
}

"$ROOT/tools/check-release.sh" "$WORK/valid.a" >/dev/null
expect_failure "$WORK/undefined.a" "production mizu_arrow_write missing"
expect_failure "$WORK/forbidden.a" "debug/test-only symbol"
expect_failure "$WORK/forbidden_stage.a" "mizu_stage_bytes_test_fail"
expect_failure "$WORK/forbidden_log.a" "mizu_log_trunc_min"
expect_failure "$WORK/forbidden_release.a" "mizu_pool_release_test_hook"
expect_failure "$WORK/forbidden_rehome.a" "mizu_pool_rehome_test_hook"

echo "check-release regression tests: ok"
