#!/bin/sh
# Black-box tests of the compile server's file cache. Each case runs a
# request through the server and checks two things: that its output is what
# an in-process run that lexes every file gives, and how many files came from
# the cache, from the "hits" of --fastcc-lex-bench. Files changed within 2
# seconds of being read are racy and are read again, so the test waits that
# long where a case needs a hit.
#
#   tests/cache.sh FASTCC

# The test runs in a directory of its own, so fastcc's path must not be
# relative
case $1 in
/*) fastcc=$1 ;;
*) fastcc=$(pwd)/$1 ;;
esac
pass=0
fail=0
dir=$(mktemp -d)
cd "$dir" || exit 1

# check LABEL HITS ARGS...: HITS is the expected hit count, or "-" for a
# request that must fail
check() {
  label=$1
  want=$2
  shift 2
  got=$("$fastcc" --fastcc-lex-bench "$@" 2>/dev/null)
  hits=$(printf '%s\n' "$got" | sed -n 's/.* hits \([0-9]*\).*/\1/p')
  "$fastcc" -dump-raw-tokens "$@" > served 2>&1
  served_status=$?
  FASTCC_NO_SERVER=1 "$fastcc" --fastcc-no-cache -dump-raw-tokens "$@" \
    > direct 2>&1
  direct_status=$?
  ok=true
  cmp -s served direct || ok=false
  [ "$served_status" = "$direct_status" ] || ok=false
  if [ "$want" = - ]; then
    [ "$served_status" != 0 ] || ok=false
  else
    [ "$hits" = "$want" ] || ok=false
  fi
  if $ok; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    echo "FAIL cache: $label (hits ${hits:-none}, want $want)"
  fi
}

printf 'int a = 1;\n' > a.c
printf 'x // y\ny ??= z\n' > d.c
sleep 2.1
check "first read" 0 a.c d.c
check "unchanged files hit" 2 a.c d.c
# d.c has // and ??=, which c89, c99 and gnu17 each lex differently
check "a dialect gets its own variant" 0 -std=c89 d.c
check "then hits it" 1 -std=c89 d.c
check "c99 differs from both in some construct" 0 -std=c99 d.c
check "gnu11 shares gnu17's variant" 1 -std=gnu11 d.c
check "a file without such constructs has one variant" 1 -std=c89 a.c
printf 'int b = 2;\n' > a.c
check "a rewrite of the same size is seen" 0 a.c
check "and the file stays racy" 0 a.c
cp d.c b.c
check "a copy at a new path is read" 0 b.c
rm b.c
check "a deleted file is an error" - b.c

cd / && rm -rf "$dir"
echo "cache: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
