#!/bin/sh
# Builds the compiler and its tools with warnings as errors, then runs the
# black-box tests on the debug and the release build. CI runs this; it runs
# the same way locally:
#
#   ci/test.sh
set -eu
cd "$(dirname "$0")/.."

make -B CFLAGS_EXTRA=-Werror build/debug/fastcc build/release/fastcc \
  build/tools/refs build/tools/unicode
tests/lex.sh build/debug/fastcc
tests/lex.sh build/release/fastcc
