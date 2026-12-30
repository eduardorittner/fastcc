#!/bin/sh
# Runs the release compiler over the reference projects (lua, sqlite, stb,
# libuv, curl, postgres), fetching them into build/refs on first use, and
# prints the timings three ways: through the compile server with its cache,
# through it lexing every file, and without it. CI runs this; it runs the
# same way locally:
#
#   ci/refs.sh            best of 5 runs
#   ci/refs.sh --runs 1   arguments go to build/tools/refs
#
# Under GitHub Actions the tables also go to the job's summary page.
set -eu
cd "$(dirname "$0")/.."

make CFLAGS_EXTRA=-Werror build/release/fastcc build/tools/refs
build/tools/refs --fetch-only

[ $# -eq 0 ] && set -- --runs 5
out=$(mktemp)
{
  echo "host: $(uname -sm), $(getconf _NPROCESSORS_ONLN 2>/dev/null ||
    sysctl -n hw.ncpu) cpus"
  echo
  echo "with the compile server, its cache warm after the first run:"
  build/tools/refs "$@"
  echo
  echo "with the compile server, lexing every file (--no-cache):"
  build/tools/refs --no-cache "$@"
  echo
  echo "without the server (FASTCC_NO_SERVER=1), lexing every file:"
  FASTCC_NO_SERVER=1 build/tools/refs "$@"
} | tee "$out"

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
  {
    echo '```'
    cat "$out"
    echo '```'
  } >> "$GITHUB_STEP_SUMMARY"
fi
rm -f "$out"
