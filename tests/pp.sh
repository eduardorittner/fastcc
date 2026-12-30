#!/bin/sh
# Black-box preprocessor tests. tests/pp/NAME.expected holds the output of
# fastcc -E for tests/pp/NAME.c, its diagnostics included, run in tests/pp
# with no system headers. A "// flags:" first line in the source gives more
# flags. Each case runs in-process and through the server, which must agree.
#
#   tests/pp.sh FASTCC          run the tests
#   tests/pp.sh FASTCC --update rewrite the expected files from FASTCC
#   tests/pp.sh FASTCC --clang  compare the tokens with clang -E instead, in
#                               every dialect
set -u
fastcc=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
mode=${2:-}
cd "$(dirname "$0")/pp" || exit 1
export SOURCE_DATE_EPOCH=1700000000
pass=0
fail=0

flags_of() {
  sed -n '1s|^// flags: ||p' "$1"
}

if [ "$mode" = "--clang" ]; then
  root=$(cd ../.. && pwd)
  for src in *.c; do
    for std in c89 gnu89 c99 c11 gnu17 c23 gnu23; do
      # ppcmp takes joined flags only; -include gets its value joined too
      flags=$(flags_of "$src" | sed 's/-include /-include/g')
      if FASTCC="$fastcc" "$root/tools/ppcmp.sh" -std=$std $flags "$src" \
          > /dev/null; then
        pass=$((pass + 1))
      else
        fail=$((fail + 1))
        echo "DIFF $src -std=$std"
      fi
    done
  done
  echo "pp --clang: $pass same, $fail differ"
  [ "$fail" -eq 0 ]
  exit
fi

for src in *.c; do
  expected=${src%.c}.expected
  flags=$(flags_of "$src")
  if [ "$mode" = "--update" ]; then
    FASTCC_NO_SERVER=1 "$fastcc" -E -nostdinc $flags "$src" > "$expected" 2>&1
    continue
  fi
  for run in in-process server; do
    if [ $run = in-process ]; then
      got=$(FASTCC_NO_SERVER=1 "$fastcc" -E -nostdinc $flags "$src" 2>&1)
    else
      got=$("$fastcc" -E -nostdinc $flags "$src" 2>&1)
    fi
    if [ "$got" = "$(cat "$expected")" ]; then
      pass=$((pass + 1))
    else
      fail=$((fail + 1))
      echo "FAIL pp/$src $run"
    fi
  done
done
[ "$mode" = "--update" ] && exit 0

# --fastcc-time leaves the output alone and reports every stage on stderr.
# recursion.c has no diagnostics, so its expected file is stdout alone.
for run in in-process server; do
  if [ $run = in-process ]; then
    export FASTCC_NO_SERVER=1
  fi
  "$fastcc" --fastcc-time -E -nostdinc recursion.c > time.out 2> time.err
  ok=true
  cmp -s time.out recursion.expected || ok=false
  for stage in "fastcc: time: 1 input" "  files " "  lex " "  preprocess " \
      "  print " "  jobs " "  setup " "  write " "  request " "  process "; do
    grep -q "^$stage" time.err || ok=false
  done
  if $ok; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    echo "FAIL pp --fastcc-time $run"
    diff time.out recursion.expected | head -5
    cat time.err
  fi
  rm -f time.out time.err
  unset FASTCC_NO_SERVER
done
echo "pp: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
