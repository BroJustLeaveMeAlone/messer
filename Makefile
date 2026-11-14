# Messer compiler build (GNU make; on Windows use mingw32-make)

CC     = gcc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -O2

ifeq ($(OS),Windows_NT)
    EXE = .exe
    LDFLAGS = -Wl,--stack,67108864
else
    EXE =
    LDFLAGS =
endif

CORE = src/token.c src/lexer.c src/common.c src/ast.c src/parser.c src/loader.c src/check.c src/consteval.c src/codegen.c src/process.c
HDR  = $(wildcard src/*.h)

MESSER  = build/messer$(EXE)
EMBED   = build/embed$(EXE)
RUNTIME = build/runtime_embed.c
TESTS   = build/test_lexer$(EXE)

.PHONY: all test test-lexer test-programs clean

all: $(MESSER)

$(MESSER): $(CORE) src/main.c $(HDR) $(RUNTIME) | build
	$(CC) $(CFLAGS) -Isrc -o $@ $(CORE) src/main.c $(RUNTIME) $(LDFLAGS)

# The runtime is compiled into the messer executable as a byte array.
$(RUNTIME): runtime/messer_rt.h $(EMBED) | build
	$(EMBED) runtime/messer_rt.h $@ messer_runtime

$(EMBED): tools/embed.c | build
	$(CC) -O2 -o $@ tools/embed.c

$(TESTS): src/token.c src/lexer.c tests/test_lexer.c $(HDR) | build
	$(CC) $(CFLAGS) -Isrc -o $@ src/token.c src/lexer.c tests/test_lexer.c

test: test-lexer test-programs

test-lexer: $(TESTS)
	$(TESTS)

test-programs: $(MESSER)
	$(MESSER) test tests/programs

build:
	mkdir build

clean:
	-rm -f build/*
