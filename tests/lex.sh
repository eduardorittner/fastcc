#!/bin/sh
# Black-box lexer tests. tests/lex/NAME.STD.expected holds the
# -dump-raw-tokens output for tests/lex/NAME.c under -std=STD, and
# tests/tokens/NAME.STD.expected the -dump-tokens output for
# tests/tokens/NAME.c. Every case runs three ways, which must all match the
# expected file: with the default window; with a 1-byte window, which forces a
# refill at every token; and with the file read whole and lexed from memory,
# as the preprocessor lexes the text it makes.
#
# Then every gnu17 case of tests/lex runs in one invocation, twice over, so
# that the second copy finds its identifiers already in the table: in-process
# with one job in flight and with the default, and through the server, whose
# identifier table outlives the request. The output must be the expected
# files in order, each under a "# FILE" line.
#
#   tests/lex.sh FASTCC          run the tests
#   tests/lex.sh FASTCC --update rewrite the expected files from FASTCC

fastcc=$1
root=$(dirname "$0")
pass=0
fail=0
for dir in lex tokens; do
  dump=-dump-raw-tokens
  [ "$dir" = tokens ] && dump=-dump-tokens
  for expected in "$root/$dir"/*.expected; do
    base=${expected%.expected}
    std=${base##*.}
    src=${base%.*}.c
    if [ "$2" = "--update" ]; then
      FASTCC_NO_SERVER=1 "$fastcc" -std="$std" $dump "$src" > "$expected"
      continue
    fi
    for mode in default window=1 memory; do
      flag=
      [ "$mode" = window=1 ] && flag=--fastcc-lex-window=1
      [ "$mode" = memory ] && flag=--fastcc-lex-memory
      if FASTCC_NO_SERVER=1 "$fastcc" -std="$std" $dump $flag "$src" |
          cmp -s - "$expected"; then
        pass=$((pass + 1))
      else
        fail=$((fail + 1))
        echo "FAIL $dir/$(basename "$src") -std=$std $mode"
      fi
    done
  done
done
[ "$2" = "--update" ] && exit 0

files=
want=$(mktemp)
for round in 1 2; do
  for expected in "$root"/lex/*.gnu17.expected; do
    src=${expected%.gnu17.expected}.c
    files="$files $src"
    printf '# %s\n' "$src" >> "$want"
    cat "$expected" >> "$want"
  done
done
got=$(mktemp)
for mode in jobs=1 default server; do
  if [ "$mode" = server ]; then
    "$fastcc" -std=gnu17 -dump-raw-tokens $files > "$got"
  elif [ "$mode" = jobs=1 ]; then
    FASTCC_NO_SERVER=1 "$fastcc" -std=gnu17 -dump-raw-tokens \
      --fastcc-jobs=1 $files > "$got"
  else
    FASTCC_NO_SERVER=1 "$fastcc" -std=gnu17 -dump-raw-tokens $files > "$got"
  fi
  if cmp -s "$got" "$want"; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    echo "FAIL lex/*.c together -std=gnu17 $mode"
  fi
done
rm -f "$want" "$got"

echo "lex: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
