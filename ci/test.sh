#!/bin/sh
# Builds the compiler and its tools with warnings as errors, then runs the
# black-box tests, of the lexer, the server's cache, the preprocessor and the
# parser, on the debug and the release build. CI runs this; it runs the same
# way locally:
#
#   ci/test.sh
set -eu
cd "$(dirname "$0")/.."

make -B CFLAGS_EXTRA=-Werror build/debug/fastcc build/release/fastcc \
  build/tools/refs build/tools/unicode build/tools/neon
for build in debug release; do
  tests/lex.sh build/$build/fastcc
  tests/cache.sh build/$build/fastcc
  tests/pp.sh build/$build/fastcc
  tests/parse.sh build/$build/fastcc
done
