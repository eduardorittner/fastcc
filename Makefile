# Unity build: src/main.c includes every other source file, so the compiler
# is one translation unit and one compiler invocation.

CC ?= cc

CFLAGS_COMMON  = -std=c11 -Wall -Wextra -Wpedantic -pthread
CFLAGS_DEBUG   = -O0 -g
CFLAGS_RELEASE = -O2 -DNDEBUG
# Added to every compile, such as -Werror in CI
CFLAGS_EXTRA   ?=

SRC = $(wildcard src/*.c)

# The build id names the compile server's socket, so a client only talks to a
# server built from the same sources. It is a checksum of the sources and this
# file, plus the configuration.
BUILD_ID := $(shell cat $(SRC) Makefile | cksum | cut -d' ' -f1)

.PHONY: all debug release refs test clean unicode

all: debug

debug: build/debug/fastcc
release: build/release/fastcc

# Every source file is a prerequisite, since main.c includes them all
build/debug/fastcc: $(SRC) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_COMMON) $(CFLAGS_EXTRA) $(CFLAGS_DEBUG) -DFASTCC_BUILD_ID='"$(BUILD_ID)-debug"' -o $@ src/main.c

build/release/fastcc: $(SRC) Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_COMMON) $(CFLAGS_EXTRA) $(CFLAGS_RELEASE) -DFASTCC_BUILD_ID='"$(BUILD_ID)-release"' -o $@ src/main.c

# The reference-project runner: fetches real C projects into build/refs on
# first use and runs the release compiler over them. Pass project names or
# --runs N in REFS_ARGS.
build/tools/refs: tools/refs.c src/base.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_COMMON) $(CFLAGS_EXTRA) $(CFLAGS_RELEASE) -o $@ tools/refs.c

refs: build/tools/refs build/release/fastcc
	build/tools/refs $(REFS_ARGS)

# The identifier tables in src/unicode.c, from the latest Unicode data. Run by
# hand when Unicode publishes a new version; the result is checked in.
build/tools/unicode: tools/unicode.c Makefile
	@mkdir -p $(@D)
	$(CC) $(CFLAGS_COMMON) $(CFLAGS_EXTRA) $(CFLAGS_RELEASE) -o $@ tools/unicode.c

unicode: build/tools/unicode
	@mkdir -p build/unicode
	curl -sSf -o build/unicode/DerivedCoreProperties.txt \
		https://www.unicode.org/Public/UCD/latest/ucd/DerivedCoreProperties.txt
	build/tools/unicode build/unicode/DerivedCoreProperties.txt > src/unicode.c

# Black-box tests of the debug build
test: build/debug/fastcc
	tests/lex.sh build/debug/fastcc
	tests/cache.sh build/debug/fastcc
	tests/pp.sh build/debug/fastcc

# Keeps the fetched reference projects in build/refs
clean:
	rm -rf build/debug build/release build/tools
