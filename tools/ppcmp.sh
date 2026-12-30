#!/bin/bash
# Compares fastcc -E with clang -E token by token.
#
#   tools/ppcmp.sh [flags] file...
#
# Flags go to both compilers and must be joined to their values (-Idir, not
# -I dir). Both get the same header search list: Clang's own headers, then
# the system's, so the compiler's headers are the same on both sides. Line
# markers are dropped and the rest is lexed by fastcc -dump-raw-tokens, so
# only the tokens are compared, not the spacing. Prints one line per file
# that differs, with its first differences, and exits 1 if any did.
#
# FASTCC and CLANG name the compilers; SOURCE_DATE_EPOCH is fixed so
# __DATE__ and __TIME__ agree.
set -u
FASTCC=${FASTCC:-build/release/fastcc}
CLANG=${CLANG:-clang}
export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1700000000}
RES=$("$CLANG" -print-resource-dir)
SYS=(-nostdinc -isystem"$RES/include")
case $(uname) in
Darwin)
  SDK=${SDKROOT:-$(xcrun --show-sdk-path)}
  SYS+=(-isystem"$SDK/usr/include" -iframework"$SDK/System/Library/Frameworks"
    -iframework"$SDK/System/Library/SubFrameworks")
  ;;
*)
  for d in /usr/local/include "/usr/include/$(uname -m)-linux-gnu" /usr/include; do
    [ -d "$d" ] && SYS+=(-isystem"$d")
  done
  ;;
esac

flags=()
files=()
std=()
for a in "$@"; do
  case $a in
  -std=*) flags+=("$a"); std=("$a") ;;
  -*) flags+=("$a") ;;
  *) files+=("$a") ;;
  esac
done

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# The tokens of preprocessed output, one spelling per line, lexed in the
# dialect it was made in
tokens() {
  grep -Ev '^# [0-9]+ "|^#line ' "$1" >"$1.nm"
  "$FASTCC" "${std[@]+"${std[@]}"}" -dump-raw-tokens "$1.nm" |
    grep -E '^[0-9]+:[0-9]+ ' | cut -d' ' -f4-
}

status=0
same=0
for f in "${files[@]}"; do
  "$CLANG" -E "${SYS[@]}" "${flags[@]+"${flags[@]}"}" "$f" >"$tmp/c" 2>"$tmp/ce"
  cs=$?
  "$FASTCC" -E "${SYS[@]}" "${flags[@]+"${flags[@]}"}" "$f" >"$tmp/f" 2>"$tmp/fe"
  fs=$?
  if [ $cs -ne 0 ] || [ $fs -ne 0 ]; then
    if [ $cs -ne $fs ] && { [ $cs -eq 0 ] || [ $fs -eq 0 ]; }; then
      echo "$f: clang exit $cs, fastcc exit $fs"
      head -3 "$tmp/fe" | sed 's/^/  fastcc: /'
      head -3 "$tmp/ce" | sed 's/^/  clang:  /'
      status=1
      continue
    fi
  fi
  tokens "$tmp/c" >"$tmp/ct"
  tokens "$tmp/f" >"$tmp/ft"
  if cmp -s "$tmp/ct" "$tmp/ft"; then
    same=$((same + 1))
  else
    echo "$f: tokens differ ($(wc -l <"$tmp/ct" | tr -d ' ') clang, $(wc -l <"$tmp/ft" | tr -d ' ') fastcc)"
    diff "$tmp/ct" "$tmp/ft" | head -${PPCMP_LINES:-6} | sed 's/^/  /'
    status=1
  fi
done
echo "same: $same of ${#files[@]}"
exit $status
