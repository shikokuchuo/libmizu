#!/usr/bin/env bash

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SCRATCH="${PA_SCRATCH_DIR:-${TMPDIR:-/tmp}}"
[ -d "$SCRATCH" ] || { echo "test_amalgamation_stale.sh: missing scratch directory $SCRATCH" >&2; exit 1; }
WORK=$(mktemp -d "$SCRATCH/libmizu-amalgamation-stale.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
trap 'exit 1' HUP INT TERM

CC=${CC:-cc}
CFLAGS=(-std=c11 -Wall -Wextra -Wpedantic -Werror -fvisibility=hidden)
LDLIBS=()
if [ "$(uname -s)" = Linux ]; then
  LDLIBS=(-pthread -lrt)
fi

fail() {
  echo "test_amalgamation_stale.sh: $*" >&2
  exit 1
}

digest_macro() {
  case "$1" in
    mizu.c) echo MIZU_AMALGAMATION_DIGEST_MIZU_C ;;
    mizu.h) echo MIZU_AMALGAMATION_DIGEST_MIZU_H ;;
    mizu_ext.h) echo MIZU_AMALGAMATION_DIGEST_MIZU_EXT_H ;;
    mizu_ext.c) echo MIZU_AMALGAMATION_DIGEST_MIZU_EXT_C ;;
    *) return 1 ;;
  esac
}

read_digest() {
  local macro
  macro=$(digest_macro "$1")
  sed -n "s/^#define $macro \(0x[0-9a-f][0-9a-f]*ULL\)$/\1/p" "$2/$1"
}

expect_digest_failure() {
  local label=$1 log
  shift
  log="$WORK/$label.log"
  echo "== $label (must fail on digest #error)"
  if "$@" > "$log" 2>&1; then
    cat "$log" >&2
    fail "$label compiled with a stale file"
  fi
  if ! grep -q 'libmizu amalgamation digest mismatch:' "$log"; then
    cat "$log" >&2
    fail "$label did not fail on a digest #error"
  fi
}

PRISTINE="$WORK/pristine"
CURRENT="$WORK/current"
"$ROOT/tools/amalgamate.sh" "$PRISTINE" >/dev/null

shared_digest=
for file in mizu.c mizu.h mizu_ext.h mizu_ext.c; do
  value=$(read_digest "$file" "$PRISTINE")
  case "$value" in
    0x[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]ULL) ;;
    *) fail "$file has no 64-bit numeric digest" ;;
  esac
  if [ -z "$shared_digest" ]; then
    shared_digest=$value
  elif [ "$value" != "$shared_digest" ]; then
    fail "$file does not carry the shared digest"
  fi
  grep -q 'Version: libmizu ' "$PRISTINE/$file" || fail "$file lost its Version record"
done
grep -q '^#if defined(__linux__) && !defined(_GNU_SOURCE)$' "$PRISTINE/mizu.c" ||
  fail "mizu.c lost its Linux feature prologue"

VARIANT_SRC="$WORK/variant-src"
VARIANT_OUT="$WORK/variant-out"
mkdir -p "$VARIANT_SRC/tools"
cp "$ROOT/tools/amalgamate.sh" "$VARIANT_SRC/tools/amalgamate.sh"
cp -R "$ROOT/src" "$VARIANT_SRC/src"
cp -R "$ROOT/include" "$VARIANT_SRC/include"
cp "$ROOT/LICENSE" "$ROOT/LICENSE.note" "$VARIANT_SRC/"
printf '\n/* deliberately stale amalgamation fixture */\n' >> "$VARIANT_SRC/include/mizu.h"
"$VARIANT_SRC/tools/amalgamate.sh" "$VARIANT_OUT" >/dev/null
for file in mizu.c mizu.h mizu_ext.h mizu_ext.c; do
  [ "$(read_digest "$file" "$VARIANT_OUT")" != "$shared_digest" ] ||
    fail "$file digest did not change with its source payload"
done

cat > "$WORK/public_only.c" <<'EOF'
#include "mizu.h"
int main(void) { return mizu_version() == 0; }
EOF

"$CC" -I"$PRISTINE" "${CFLAGS[@]}" \
  -c "$PRISTINE/mizu.c" -o "$WORK/mizu.o"

echo "== no-defines public consumer"
"$CC" -I"$PRISTINE" "${CFLAGS[@]}" \
  -o "$WORK/public_only" "$WORK/public_only.c" "$WORK/mizu.o" ${LDLIBS[@]+"${LDLIBS[@]}"}
"$WORK/public_only"

echo "== no-defines inline ext consumer"
"$CC" -I"$PRISTINE" "${CFLAGS[@]}" \
  -o "$WORK/ext_inline" "$ROOT/tests/ext_surface.c" "$WORK/mizu.o" \
  ${LDLIBS[@]+"${LDLIBS[@]}"}
"$WORK/ext_inline"

"$CC" -I"$PRISTINE" "${CFLAGS[@]}" \
  -c "$PRISTINE/mizu_ext.c" -o "$WORK/mizu_ext.o"
echo "== exported ext consumer"
"$CC" -I"$PRISTINE" "${CFLAGS[@]}" -DEXT_PROBE_EXPORTS \
  -o "$WORK/ext_exported" "$ROOT/tests/ext_surface.c" \
  "$WORK/mizu.o" "$WORK/mizu_ext.o" ${LDLIBS[@]+"${LDLIBS[@]}"}
"$WORK/ext_exported"

for file in mizu.c mizu.h mizu_ext.h mizu_ext.c; do
  rm -rf "$CURRENT"
  cp -R "$PRISTINE" "$CURRENT"
  cp "$VARIANT_OUT/$file" "$CURRENT/$file"
  case "$file" in
    mizu.c) targets=(core) ;;
    mizu.h | mizu_ext.h) targets=(core ext) ;;
    mizu_ext.c) targets=(ext) ;;
  esac
  for target in "${targets[@]}"; do
    label="stale-$file-$target"
    if [ "$target" = core ]; then
      expect_digest_failure "$label" \
        "$CC" -I"$CURRENT" "${CFLAGS[@]}" -E "$CURRENT/mizu.c" \
        -o /dev/null
    else
      expect_digest_failure "$label" \
        "$CC" -I"$CURRENT" "${CFLAGS[@]}" -E "$CURRENT/mizu_ext.c" \
        -o /dev/null
    fi
  done
done

echo "amalgamation stale-mixture guards: ok"
