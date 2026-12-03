# Messer compiler build (GNU make; on Windows use mingw32-make)

CC     = gcc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -O2

ifeq ($(OS),Windows_NT)
    EXE = .exe
    LDFLAGS = -Wl,--stack,67108864
    ICON_RES = build/messer_res.o
else
    EXE =
    LDFLAGS = -lm
    ICON_RES =
endif

CORE = src/token.c src/lexer.c src/common.c src/ast.c src/parser.c src/loader.c src/check.c src/consteval.c src/own.c src/hoist.c src/codegen.c src/native.c src/ide.c src/audit.c src/process.c src/pkg.c src/fmt.c
HDR  = $(wildcard src/*.h)

MESSER  = build/messer$(EXE)
ifeq ($(OS),Windows_NT)
    # quoted: works whether make runs recipes in cmd or in sh (where \ escapes)
    SHELL_MESSER = "build\messer$(EXE)"
else
    SHELL_MESSER = $(MESSER)
endif
EMBED   = build/embed$(EXE)
RUNTIME = build/runtime_embed.c
TESTS   = build/test_lexer$(EXE)

.PHONY: all bootstrap test test-bootstrap test-selfhost test-selfhost-native test-lexer test-programs test-native test-examples test-examples-c test-audit install uninstall clean

# the native runtime is hardened like the programs that link it (see compile_c in main.c)
RT_HARDEN = -fstack-protector-strong -D_FORTIFY_SOURCE=2

# --native makes x86-64 code: its runtime is built on Windows, on x86-64
# Linux, and on macOS (as x86-64 even on an ARM Mac, so a universal download
# can build native programs on Intel Macs). The native tests run where the
# processor is x86-64.
ALL_NATIVE_RT = build/native_rt.o build/native_rt_release.o build/native_rt_mt.o build/native_rt_mt_release.o
ifeq ($(OS),Windows_NT)
NATIVE_RT = $(ALL_NATIVE_RT)
NATIVE_TESTS = yes
RT_ARCH =
else
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)
ifeq ($(UNAME_S),Darwin)
NATIVE_RT = $(ALL_NATIVE_RT)
RT_ARCH = -arch x86_64 -mmacosx-version-min=11.0
else ifeq ($(UNAME_M),x86_64)
NATIVE_RT = $(ALL_NATIVE_RT)
RT_ARCH = -fPIE
else
NATIVE_RT =
endif
ifeq ($(UNAME_M),x86_64)
NATIVE_TESTS = yes
endif
endif

# TLS (net's tls=true, https://, wss://): mbedTLS (runtime/vendor/mbedtls) and
# Messer's glue, linked only into programs that use the network. One build
# serves both backends; on macOS it holds both processors (a universal
# download links it with programs for either).
TLS_DIR = runtime/vendor/mbedtls
TLS_OBJ = $(patsubst $(TLS_DIR)/library/%.c,build/tls_%.o,$(wildcard $(TLS_DIR)/library/*.c))
TLS_CFLAGS = -std=gnu11 -O2 -w $(RT_HARDEN) $(TLS_ARCH) -include runtime/messer_tls_pre.h -Iruntime -I$(TLS_DIR)/include -I$(TLS_DIR)/library
TLS_LIB = build/libmesser_mbedtls.a build/messer_tls.o
ifeq ($(OS),Windows_NT)
TLS_ARCH =
else ifeq ($(UNAME_S),Darwin)
TLS_ARCH = -arch arm64 -arch x86_64 -mmacosx-version-min=11.0
else
TLS_ARCH = -fPIE
endif

# SQLite (lib/sqlite.msr): the official amalgamation (runtime/vendor/sqlite,
# public domain) and its glue, linked only into programs that use sqlite.
SQL_DIR = runtime/vendor/sqlite
SQL_CFLAGS = -std=gnu11 -O2 -w $(RT_HARDEN) $(TLS_ARCH) -I$(SQL_DIR) -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION \
	-DSQLITE_DQS=0 -DSQLITE_DEFAULT_FOREIGN_KEYS=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_MATH_FUNCTIONS
SQL_LIB = build/sqlite3.o build/messer_sqlite.o

all: $(MESSER) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)

build/sqlite3.o: $(SQL_DIR)/sqlite3.c | build
	$(CC) $(SQL_CFLAGS) -c -o $@ $(SQL_DIR)/sqlite3.c

build/messer_sqlite.o: runtime/messer_sqlite.c $(SQL_DIR)/sqlite3.h | build
	$(CC) $(SQL_CFLAGS) -c -o $@ runtime/messer_sqlite.c

build/tls_%.o: $(TLS_DIR)/library/%.c runtime/messer_tls_config.h runtime/messer_tls_pre.h | build
	$(CC) $(TLS_CFLAGS) -c -o $@ $<

build/libmesser_mbedtls.a: $(TLS_OBJ)
ifeq ($(UNAME_S),Darwin)
	libtool -static -o $@ $(TLS_OBJ)
else
	ar rcs $@ $(TLS_OBJ)
endif

build/messer_tls.o: runtime/messer_tls.c runtime/messer_tls_config.h runtime/messer_tls_pre.h | build
	$(CC) $(TLS_CFLAGS) -c -o $@ runtime/messer_tls.c

# The runtime for --native programs, prebuilt (with and without overflow checks).
build/native_rt.o: runtime/native_rt.c runtime/messer_rt.h | build
	$(CC) -std=gnu11 -O2 -w $(RT_HARDEN) $(RT_ARCH) -Iruntime -c -o $@ runtime/native_rt.c

build/native_rt_release.o: runtime/native_rt.c runtime/messer_rt.h | build
	$(CC) -std=gnu11 -O2 -w $(RT_HARDEN) $(RT_ARCH) -Iruntime -DMSR_OVERFLOW_CHECKS=0 -c -o $@ runtime/native_rt.c

# The same for programs that spawn threads (atomic counts, state per thread).
build/native_rt_mt.o: runtime/native_rt.c runtime/messer_rt.h | build
	$(CC) -std=gnu11 -O2 -w $(RT_HARDEN) $(RT_ARCH) -Iruntime -DMSR_THREADS -c -o $@ runtime/native_rt.c

build/native_rt_mt_release.o: runtime/native_rt.c runtime/messer_rt.h | build
	$(CC) -std=gnu11 -O2 -w $(RT_HARDEN) $(RT_ARCH) -Iruntime -DMSR_THREADS -DMSR_OVERFLOW_CHECKS=0 -c -o $@ runtime/native_rt.c

$(MESSER): $(CORE) src/main.c $(HDR) $(RUNTIME) $(ICON_RES) | build
	$(CC) $(CFLAGS) -Isrc -o $@ $(CORE) src/main.c $(RUNTIME) $(ICON_RES) $(LDFLAGS)

# Windows: messer.exe carries the Messer icon.
build/messer_res.o: src/messer.rc assets/logo/messer.ico | build
	windres -i src/messer.rc -o $@

# The runtime is compiled into the messer executable as a byte array.
$(RUNTIME): runtime/messer_rt.h $(EMBED) | build
	$(EMBED) runtime/messer_rt.h $@ messer_runtime

$(EMBED): tools/embed.c | build
	$(CC) -O2 -o $@ tools/embed.c

$(TESTS): src/token.c src/lexer.c tests/test_lexer.c $(HDR) | build
	$(CC) $(CFLAGS) -Isrc -o $@ src/token.c src/lexer.c tests/test_lexer.c

ifeq ($(NATIVE_TESTS),yes)
test: test-lexer test-programs test-native test-examples test-audit test-fmt test-selfhost test-selfhost-native test-bootstrap
else
# ARM: the C backend only (the native one makes x86-64 code)
test: test-lexer test-programs test-examples-c test-audit test-fmt test-selfhost test-bootstrap
endif

test-lexer: $(TESTS)
	$(TESTS)

test-programs: $(MESSER) $(TLS_LIB) $(SQL_LIB)
	$(MESSER) test tests/programs

test-native: $(MESSER) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)
	$(MESSER) test tests/programs --native

# messer fmt: a messy file comes out as tests/fmt/tidy.txt, which stays as it is;
# a comment hanging under a block's first line stays put when formatted again;
# a file that starts with a byte order mark and a string.
test-fmt: $(MESSER)
	$(SHELL_MESSER) fmt --stdout tests/fmt/messy.txt > build/fmt1.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/tidy.txt > build/fmt2.out
	$(MESSER) run tools/same.msr -- tests/fmt/tidy.txt build/fmt1.out build/fmt2.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/hang_messy.txt > build/fmt3.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/hang.txt > build/fmt4.out
	$(MESSER) run tools/same.msr -- tests/fmt/hang.txt build/fmt3.out build/fmt4.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/bom.txt > build/fmt5.out
	$(MESSER) run tools/same.msr -- tests/fmt/bom.txt build/fmt5.out

# The compiler written in Messer (compiler/, phase 7): each finished stage
# must print exactly what the C compiler prints, on every .msr file here.
MESSERC = build/messerc$(EXE)
ifeq ($(OS),Windows_NT)
    SHELL_MESSERC = "build\messerc$(EXE)"
else
    SHELL_MESSERC = $(MESSERC)
endif
$(MESSERC): $(MESSER) $(wildcard compiler/*.msr)
	$(SHELL_MESSER) build compiler/messerc.msr -o $(MESSERC)

# ... and then the driver: messerc runs the test programs itself, and builds
# itself (build/messerc2), which must make the same C again (bootstrapping).
test-selfhost: $(MESSERC) $(TLS_LIB) $(SQL_LIB)
	$(SHELL_MESSER) run tools/selfhost.msr -- lex $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- parse $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- "check --dump" $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- emit-c $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- "emit-c --release" $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- explain $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- "fmt --stdout" $(MESSER) $(MESSERC) lib tests examples compiler tools
	$(SHELL_MESSER) run tools/selfhost.msr -- "audit {} --all" $(MESSER) $(MESSERC) lib tests examples tools
	$(SHELL_MESSER) run tools/selfhost.msr -- ide $(MESSER) $(MESSERC) lib tests examples tools
	$(SHELL_MESSERC) test tests/programs
	$(SHELL_MESSERC) build compiler/messerc.msr -o build/messerc2$(EXE)
	$(SHELL_MESSER) run tools/selfhost.msr -- emit-c $(MESSER) build/messerc2$(EXE) compiler

# The bootstrap: the compiler's own C, which a C compiler alone turns into
# messer (attached to each release). A compiler built from it must give the
# same C again.
BOOT_C = build/messer-bootstrap.c
BOOT_CFLAGS = -std=gnu11 -O2 -w
ifeq ($(OS),Windows_NT)
    BOOT_LDFLAGS = -Wl,--stack,67108864
    SHELL_BOOT0 = "build\boot0$(EXE)"
else ifeq ($(UNAME_S),Darwin)
    BOOT_LDFLAGS = -lm -Wl,-stack_size,0x4000000
    SHELL_BOOT0 = build/boot0$(EXE)
else
    BOOT_LDFLAGS = -lm
    SHELL_BOOT0 = build/boot0$(EXE)
endif

bootstrap: $(BOOT_C)

$(BOOT_C): $(MESSERC) runtime/messer_rt.h $(wildcard lib/*.msr)
	$(SHELL_MESSERC) emit-c compiler/messerc.msr -o $@

test-bootstrap: $(BOOT_C)
	$(CC) $(BOOT_CFLAGS) -o build/boot0$(EXE) $(BOOT_C) $(BOOT_LDFLAGS)
	$(SHELL_BOOT0) emit-c compiler/messerc.msr -o build/messer-bootstrap2.c
	$(MESSER) run tools/same.msr -- $(BOOT_C) build/messer-bootstrap2.c

# ... and the native backend (x86-64): the same assembly on every file (not
# compiler/, whose assembly takes minutes), and the test programs built with it.
test-selfhost-native: $(MESSERC) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)
	$(SHELL_MESSER) run tools/selfhost.msr -- "emit-c --native" $(MESSER) $(MESSERC) lib tests examples tools
	$(SHELL_MESSERC) test tests/programs --native

# messer audit on a program with one of everything it reports (exit code 1 is expected).
test-audit: $(MESSER)
	-$(SHELL_MESSER) audit tests/audit/sample.msr --all > build/audit.out
	$(SHELL_MESSER) run tools/same.msr -- tests/audit/sample.expected build/audit.out

# A real program (examples/tiny: an interpreter for a small language), with both backends.
test-examples: $(MESSER) $(NATIVE_RT)
	$(SHELL_MESSER) run examples/tiny/tiny.msr -- examples/tiny/bench.tiny > build/tiny_c.out
	$(SHELL_MESSER) run examples/tiny/tiny.msr --native -- examples/tiny/bench.tiny > build/tiny_n.out
	$(MESSER) run tools/same.msr -- examples/tiny/bench.expected build/tiny_c.out build/tiny_n.out
	$(SHELL_MESSER) run examples/tiny/tiny_par.msr -- examples/tiny/bench.tiny examples/tiny/bench.tiny > build/tiny_par.out
	$(SHELL_MESSER) run examples/tiny/tiny_par.msr --native -- examples/tiny/bench.tiny examples/tiny/bench.tiny > build/tiny_par_n.out
	$(MESSER) run tools/same.msr -- examples/tiny/bench_par.expected build/tiny_par.out build/tiny_par_n.out

test-examples-c: $(MESSER)
	$(SHELL_MESSER) run examples/tiny/tiny.msr -- examples/tiny/bench.tiny > build/tiny_c.out
	$(MESSER) run tools/same.msr -- examples/tiny/bench.expected build/tiny_c.out
	$(SHELL_MESSER) run examples/tiny/tiny_par.msr -- examples/tiny/bench.tiny examples/tiny/bench.tiny > build/tiny_par.out
	$(MESSER) run tools/same.msr -- examples/tiny/bench_par.expected build/tiny_par.out

# Linux and macOS: make install [PREFIX=/usr/local]
#   $(PREFIX)/bin/messer and the standard library in $(PREFIX)/share/messer/lib
PREFIX ?= /usr/local
install: $(MESSER) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/messer/lib $(DESTDIR)$(PREFIX)/share/messer/runtime
	install -m 755 $(MESSER) $(DESTDIR)$(PREFIX)/bin/messer
	install -m 644 lib/*.msr $(DESTDIR)$(PREFIX)/share/messer/lib/
	install -m 644 runtime/messer_rt.h $(DESTDIR)$(PREFIX)/share/messer/runtime/
	for o in $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB); do install -m 644 $$o $(DESTDIR)$(PREFIX)/share/messer/; done

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/messer
	rm -rf $(DESTDIR)$(PREFIX)/share/messer

build:
	mkdir build

clean:
	-rm -f build/*
