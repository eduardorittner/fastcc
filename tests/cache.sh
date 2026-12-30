#!/bin/sh
# Black-box tests of the compile server's file cache. Each case runs a
# request through the server and checks two things: that its output is what
# an in-process run that lexes every file gives, and how many files came from
# the cache, from the "hits" of --fastcc-lex-bench. Files changed within 2
# seconds of being read are racy and are read again, so the test waits that
# long where a case needs a hit.
#
# The test runs servers of its own, named by FASTCC_SERVER_NAME, so no file
# is cached from before it starts. The eviction cases use one with a budget
# that holds one file per generation.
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
run=$$
FASTCC_SERVER_NAME=cache$run
FASTCC_SERVER_IDLE=20
export FASTCC_SERVER_NAME FASTCC_SERVER_IDLE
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
  stats=$(printf '%s\n' "$got" | sed -n 's/.* stats \([0-9]*\).*/\1/p')
  cached=$(printf '%s\n' "$got" | sed -n 's/.* cached_bytes \([0-9]*\).*/\1/p')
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

# expect LABEL GOT WANT: a check of a value from the last check's run
expect() {
  if [ "$2" = "$3" ]; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    echo "FAIL cache: $1 (got ${2:-none}, want $3)"
  fi
}

# Eviction. Every file lexes to an entry of the same size, which a server of
# the test's own measures first.
printf 'int s1;\n' > s1.c
printf 'int s2;\n' > s2.c
i=1
while [ $i -le 7 ]; do
  printf 'int v%d = %d;\n' $i $i > e$i.c
  i=$((i + 1))
done
awk 'BEGIN { for (i = 0; i < 400; i++) printf "int w%d = %d;\n", i, i }' \
  > big.c
sleep 2.1
check "files used several times in a request" 3 s1.c s2.c s1.c s2.c s1.c
expect "are stat'ed once each" "$stats" 2
check "and the next request" 5 s1.c s2.c s1.c s2.c s1.c
expect "stats them again" "$stats" 2

FASTCC_SERVER_NAME=probe$run check "probe" 0 e7.c
entry=$cached
FASTCC_SERVER_NAME=evict$run
FASTCC_CACHE_BUDGET=$((entry * 4 + entry / 2))
export FASTCC_CACHE_BUDGET
check "a file fills a generation" 0 e1.c
check "each further file starts one" 0 e2.c
check "up to four" 0 e3.c
check "of them" 0 e4.c
check "a file used since its generation" 1 e1.c
check "a fifth generation drops the first" 0 e5.c
check "and a sixth the second" 0 e6.c
check "an unused file is evicted" 0 e2.c
check "a used one is copied forward" 1 e1.c
check "and keeps hitting" 1 e1.c
check "a file larger than a generation is not kept" 0 big.c
check "so it is lexed each time" 0 big.c
expect "the generations hold at most the budget and a share" \
  "$((cached <= FASTCC_CACHE_BUDGET + FASTCC_CACHE_BUDGET / 4))" 1

cd / && rm -rf "$dir"
echo "cache: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
