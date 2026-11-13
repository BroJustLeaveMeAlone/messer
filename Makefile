# Messer compiler build (GNU make; on Windows use mingw32-make)

CC     = gcc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -O2

SRC = src/token.c src/lexer.c src/common.c src/ast.c src/parser.c src/check.c
HDR = src/token.h src/lexer.h src/common.h src/ast.h src/parser.h src/check.h

ifeq ($(OS),Windows_NT)
    EXE = .exe
else
    EXE =
endif

MESSER = build/messer$(EXE)
TESTS  = build/test_lexer$(EXE)

.PHONY: all test clean

all: $(MESSER)

$(MESSER): $(SRC) src/main.c $(HDR) | build
	$(CC) $(CFLAGS) -o $@ $(SRC) src/main.c

$(TESTS): $(SRC) tests/test_lexer.c $(HDR) | build
	$(CC) $(CFLAGS) -Isrc -o $@ $(SRC) tests/test_lexer.c

test: $(TESTS)
	$(TESTS)

build:
	mkdir build

clean:
	-rm -f $(MESSER) $(TESTS)
