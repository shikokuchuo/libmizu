#!/bin/sh
# The arm adapter for the managed benchmark driver (tools/bench.py). The
# driver never runs a bench executable itself: every call comes through
# here, so this file owns the build and the environment of each runner.
#
#   tools/bench-arm.sh list
#   tools/bench-arm.sh build <source-dir> <arm-dir>
#   tools/bench-arm.sh run <arm-dir> <runner-arguments...>
#
# An arm is <source-dir>'s static library, built by its own Makefile at
# the release profile with link-time optimisation added, plus one
# executable per registered bench source, compiled and linked the same way.
# Every arm of mizu, pymizu and libmizu is an LTO build.
# The bench sources always come from this working tree, never from the
# arm: a release archive has no bench/. A registered source is one that
# includes bench.h, and bench_<name>.c holds the groups <name> and
# <name>.<x>. A source that does not compile against an arm leaves
# bench_<name>.unavailable there, holding the first compiler error.

set -eu

root=$(cd "$(dirname "$0")/.." && pwd)
jobs=4
# The Makefile reads its CFLAGS default from the environment and appends the
# dialect, warning and visibility flags it ships with.
profile="-O2 -flto"

usage() {
  echo "usage: bench-arm.sh list | build <source-dir> <arm-dir> |" \
    "run <arm-dir> <runner-arguments...>" >&2
  exit 2
}

# Nothing ambient may alter an arm: compiler and linker overrides, make
# flags, search paths.
pin_environment() {
  unset CC AR CFLAGS CPPFLAGS LDFLAGS LDLIBS MAKEFLAGS MFLAGS MAKELEVEL \
    CPATH C_INCLUDE_PATH LIBRARY_PATH PREFIX DESTDIR
}

registered() {
  grep -l '^#include "bench\.h"' "$root"/bench/bench_*.c
}

json_string() {
  printf '%s' "$1" | sed -e 's/[\\"]/\\&/g' -e 's/[[:cntrl:]]/ /g'
}

build_arm() {
  src=$1
  arm=$2
  CFLAGS=$profile make -C "$src" -j"$jobs" libmizu.a \
    > "$arm/build.log" 2>&1 || {
    cat "$arm/build.log" >&2
    exit 1
  }
  if grep -q -e 'MIZU_DEBUG' -e 'MIZU_TEST_HOOKS' "$arm/build.log" ||
    grep -e ' -c ' "$arm/build.log" | grep -q -v -e ' -flto '; then
    echo "bench-arm.sh: the arm did not build at the release profile" \
      "with -flto" >&2
    exit 1
  fi
  cp "$src/libmizu.a" "$arm/libmizu.a"
  feature=
  libs=
  if [ "$(uname -s)" = Linux ]; then
    feature=-D_GNU_SOURCE
    libs="-pthread -lrt"
  fi
  for source in $(registered); do
    name=$(basename "$source" .c)
    # $profile, $feature and $libs are word lists
    # shellcheck disable=SC2086
    if ! cc -std=c11 $profile -Wall -Wextra $feature -I"$src/include" \
      -I"$root/bench" -DBENCH_ARM="\"$arm\"" -o "$arm/$name" "$source" \
      "$arm/libmizu.a" $libs -lm > "$arm/$name.log" 2>&1; then
      rm -f "$arm/$name"
      grep -m1 -e 'error' "$arm/$name.log" > "$arm/$name.unavailable" ||
        echo "compile failed" > "$arm/$name.unavailable"
    fi
  done
}

[ $# -ge 1 ] || usage
verb=$1
shift

case $verb in
list)
  [ $# -eq 0 ] || usage
  pin_environment
  # under the driver's run directory when there is one, so an interrupted
  # run's sweep removes it
  tmp=$(mktemp -d "${MIZU_BENCH_RUN:-${TMPDIR:-/tmp}}/list.XXXXXX")
  trap 'rm -rf "$tmp"' EXIT
  mkdir "$tmp/src" "$tmp/arm"
  cp -R "$root/Makefile" "$root/include" "$root/src" "$tmp/src/"
  find "$tmp/src" -name '*.o' -delete
  build_arm "$tmp/src" "$tmp/arm"
  for source in $(registered); do
    name=$(basename "$source" .c)
    if [ ! -x "$tmp/arm/$name" ]; then
      cat "$tmp/arm/$name.log" >&2
      exit 1
    fi
    "$tmp/arm/$name" --list > "$tmp/$name.list"
    # a group is named after its source: run finds the executable by it
    prefix=${name#bench_}
    if grep -v -e "\"group\":\"$prefix\"" -e "\"group\":\"$prefix\\." \
      "$tmp/$name.list" >&2; then
      echo "bench-arm.sh: $name.c registers a group not named $prefix" >&2
      exit 1
    fi
    cat "$tmp/$name.list"
  done
  ;;

build)
  [ $# -eq 2 ] || usage
  pin_environment
  build_arm "$1" "$2"
  # "Apple clang version 21.0.0 (clang-2100)", "cc (Ubuntu 13.3.0) 13.3.0"
  compiler=$(cc --version | sed -e 's/ version//' -e 's/ *([^)]*)//g' -e 1q)
  printf '{"language":"C11","compiler":"%s","flags":"%s","dependencies":{}}\n' \
    "$(json_string "$compiler")" "$profile" > "$2/toolchain.json"
  ;;

run)
  [ $# -ge 2 ] || usage
  arm=$1
  shift
  pin_environment
  if [ "$*" = "--selftest" ]; then
    for source in $(registered); do
      name=$(basename "$source" .c)
      [ -x "$arm/$name" ] && "$arm/$name" --selftest
    done
    exit 0
  fi
  [ $# -eq 3 ] && [ "$1" = "--group" ] && [ "$3" = "--json" ] || usage
  name=bench_${2%%.*}
  if [ -f "$arm/$name.unavailable" ]; then
    printf '{"group":"%s","unavailable":"%s"}\n' "$(json_string "$2")" \
      "$(json_string "$(cat "$arm/$name.unavailable")")"
    exit 0
  fi
  exec "$arm/$name" "$@"
  ;;

*)
  usage
  ;;
esac
