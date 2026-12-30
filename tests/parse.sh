#!/bin/sh
# Black-box parser tests. tests/parse/NAME.expected holds the diagnostics of
# fastcc -fsyntax-only for tests/parse/NAME.c, and its exit status, run in
# tests/parse with no system headers. A "// flags:" first line in the source
# gives more flags. Each case runs in-process and through the server, which
# must agree.
#
#   tests/parse.sh FASTCC          run the tests
#   tests/parse.sh FASTCC --update rewrite the expected files from FASTCC
#   tests/parse.sh FASTCC --clang  compare with clang -fsyntax-only instead:
#                                  the exit status, and where each error is
#                                  and how severe; the words may differ
set -u
fastcc=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
mode=${2:-}
cd "$(dirname "$0")/parse" || exit 1
pass=0
fail=0

flags_of() {
  sed -n '1s|^// flags: ||p' "$1"
}

# file:line:col: severity of each error, from diagnostics on stdin
errors() {
  grep -E '^[^ :]+:[0-9]+:[0-9]+: (error|fatal error): ' |
    sed -E 's/^([^ :]+:[0-9]+:[0-9]+: (error|fatal error)): .*/\1/'
}

run() {
  "$@" 2>&1
  echo "exit $?"
}

for src in *.c; do
  expected=${src%.c}.expected
  flags=$(flags_of "$src")
  case $mode in
  --update)
    FASTCC_NO_SERVER=1 run "$fastcc" -fsyntax-only -nostdinc $flags "$src" > "$expected"
    continue
    ;;
  --clang)
    want=$(run clang -fsyntax-only -nostdinc -fno-color-diagnostics $flags "$src")
    got=$(FASTCC_NO_SERVER=1 run "$fastcc" -fsyntax-only -nostdinc $flags "$src")
    want_errors=$(printf '%s\n' "$want" | errors)
    got_errors=$(printf '%s\n' "$got" | errors)
    want_exit=$(printf '%s\n' "$want" | tail -1)
    got_exit=$(printf '%s\n' "$got" | tail -1)
    if [ "$want_errors" = "$got_errors" ] && [ "$want_exit" = "$got_exit" ]; then
      pass=$((pass + 1))
    else
      fail=$((fail + 1))
      echo "DIFF parse/$src"
      printf '%s\n' "$want_errors" "$want_exit" > clang.out
      printf '%s\n' "$got_errors" "$got_exit" | diff - clang.out | head -10
      rm -f clang.out
    fi
    continue
    ;;
  esac
  for how in in-process server; do
    if [ $how = in-process ]; then
      got=$(FASTCC_NO_SERVER=1 run "$fastcc" -fsyntax-only -nostdinc $flags "$src")
    else
      got=$(run "$fastcc" -fsyntax-only -nostdinc $flags "$src")
    fi
    if [ "$got" = "$(cat "$expected")" ]; then
      pass=$((pass + 1))
    else
      fail=$((fail + 1))
      echo "FAIL parse/$src $how"
      printf '%s\n' "$got" | diff - "$expected" | head -10
    fi
  done
done
[ "$mode" = "--update" ] && exit 0
echo "parse${mode:+ $mode}: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
