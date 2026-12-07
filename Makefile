# Messer build (GNU make; on Windows use mingw32-make)
#
# Messer is written in Messer (compiler/) and built from C in two steps:
#   1. stage 0: a release's compiler as C (messer-bootstrap.c, fetched once
#      into build/stage0.c and checked against its SHA-256), which the C
#      compiler alone turns into build/stage0;
#   2. build/stage0 writes compiler/ as C (build/messer.c), which the C
#      compiler turns into build/messer.
# Offline: put a messer-bootstrap.c at build/stage0.c (make then uses it as is).

CC     = gcc
CFLAGS = -O2

BOOTSTRAP_TAG    = v0.5.0
BOOTSTRAP_SHA256 = 53ca318320535871ee290496abbc7feaf87cfd229f4e4f13fe9c0226fa16fb26
BOOTSTRAP_URL    = https://github.com/BroJustLeaveMeAlone/messer/releases/download/$(BOOTSTRAP_TAG)/messer-bootstrap.c

# generated C: gnu11, hardened like the programs messer builds
MSR_CFLAGS = -std=gnu11 -w -fstack-protector-strong -D_FORTIFY_SOURCE=2

ifeq ($(OS),Windows_NT)
    EXE = .exe
    # a 64 MB main stack, as messer gives the programs it builds
    LDFLAGS = -Wl,--stack,67108864
    ICON_RES = build/messer_res.o
else
    EXE =
    UNAME_S := $(shell uname -s)
    UNAME_M := $(shell uname -m)
    ifeq ($(UNAME_S),Darwin)
        LDFLAGS = -lm -Wl,-stack_size,0x4000000
    else
        LDFLAGS = -lm
    endif
    ICON_RES =
endif
STAGE0_LDFLAGS := $(LDFLAGS)

MESSER = build/messer$(EXE)
STAGE0 = build/stage0$(EXE)
ifeq ($(OS),Windows_NT)
    # quoted: works whether make runs recipes in cmd or in sh (where \ escapes)
    SHELL_MESSER = "build\messer$(EXE)"
    SHELL_STAGE0 = "build\stage0$(EXE)"
    SHELL_BOOT0  = "build\boot0$(EXE)"
else
    SHELL_MESSER = $(MESSER)
    SHELL_STAGE0 = $(STAGE0)
    SHELL_BOOT0  = build/boot0$(EXE)
endif

.PHONY: all wasm-libs test-wasm test-vscode bootstrap test test-programs test-native test-examples test-examples-c test-audit test-fmt test-doc test-bench test-selfhost test-selfhost-native test-bootstrap install uninstall clean

# the native runtime is hardened like the programs that link it (see compile_c in compiler/driver.msr)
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

# --- messer itself ---------------------------------------------------------

# Stage 0, fetched once and checked (a download that doesn't match is removed).
build/stage0.c: | build
	curl -fsSL --retry 3 -o build/stage0.download $(BOOTSTRAP_URL)
ifeq ($(OS),Windows_NT)
	powershell -NoProfile -Command "if ((Get-FileHash -Algorithm SHA256 build/stage0.download).Hash -ne '$(BOOTSTRAP_SHA256)') { Remove-Item build/stage0.download; Write-Error 'messer-bootstrap.c: wrong SHA-256'; exit 1 }; Move-Item -Force build/stage0.download build/stage0.c"
else ifeq ($(UNAME_S),Darwin)
	echo "$(BOOTSTRAP_SHA256)  build/stage0.download" | shasum -a 256 -c - || { rm -f build/stage0.download; exit 1; }
	mv build/stage0.download build/stage0.c
else
	echo "$(BOOTSTRAP_SHA256)  build/stage0.download" | sha256sum -c - || { rm -f build/stage0.download; exit 1; }
	mv build/stage0.download build/stage0.c
endif

# for the machine doing the build, whatever CFLAGS asks of build/messer
$(STAGE0): build/stage0.c
	$(CC) $(MSR_CFLAGS) -O1 -o $@ build/stage0.c $(STAGE0_LDFLAGS)

build/messer.c: $(STAGE0) $(wildcard compiler/*.msr) runtime/messer_rt.h $(wildcard lib/*.msr)
	$(SHELL_STAGE0) emit-c compiler/messerc.msr -o $@

$(MESSER): build/messer.c $(ICON_RES)
	$(CC) $(MSR_CFLAGS) $(CFLAGS) -o $@ build/messer.c $(ICON_RES) $(LDFLAGS)

# Windows: messer.exe carries the Messer icon.
build/messer_res.o: assets/logo/messer.rc assets/logo/messer.ico | build
	windres -i assets/logo/messer.rc -o $@

# --- the runtime's prebuilt parts -------------------------------------------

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

# The same libraries for --wasm programs: WebAssembly, so one build serves
# every system. build/wasm/ is for programs without threads, build/wasm-mt/
# for those that spawn (shared memory: the WASI SDK's C library for threads).
# messer_tls_net.o is the TLS glue with sockets (the runner's: see
# runtime/messer_wasi_net.h), messer_tls.o the one for hashing only.
# make all leaves them out; make wasm-libs builds them (clang with wasi-libc,
# or the WASI SDK at WASI_SDK_PATH, which the -mt ones need).
WASI_SYSROOT ?= $(if $(WASI_SDK_PATH),$(WASI_SDK_PATH)/share/wasi-sysroot,/usr)
WASM_CLANG ?= $(if $(WASI_SDK_PATH),$(WASI_SDK_PATH)/bin/clang,clang) --sysroot=$(WASI_SYSROOT)
# the SDK names it wasm32-wasip1; Debian's and Ubuntu's clang, wasm32-wasi
WASM_TARGET ?= $(if $(WASI_SDK_PATH),wasm32-wasip1,wasm32-wasi)
WASM_AR ?= $(if $(WASI_SDK_PATH),$(WASI_SDK_PATH)/bin/llvm-ar,llvm-ar)
WASM_TLS_CFLAGS = -std=gnu11 -O2 -w -include runtime/messer_tls_pre.h -Iruntime -I$(TLS_DIR)/include -I$(TLS_DIR)/library
WASM_SQL_CFLAGS = -std=gnu11 -O2 -w -I$(SQL_DIR) -DSQLITE_OMIT_LOAD_EXTENSION \
	-DSQLITE_DQS=0 -DSQLITE_DEFAULT_FOREIGN_KEYS=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_MATH_FUNCTIONS
WASM_FILES = libmesser_mbedtls.a messer_tls.o messer_tls_net.o sqlite3.o messer_sqlite.o
WASM_LIBS = $(addprefix build/wasm/,$(WASM_FILES)) $(addprefix build/wasm-mt/,$(WASM_FILES))

wasm-libs: $(WASM_LIBS)

build/wasm build/wasm-mt: | build
	mkdir -p $@

# $(1): the folder, $(2): the target and its flags
define WASM_RULES
$(1)/tls_%.o: $$(TLS_DIR)/library/%.c runtime/messer_tls_config.h runtime/messer_tls_pre.h | $(1)
	$$(WASM_CLANG) $(2) $$(WASM_TLS_CFLAGS) -c -o $$@ $$<
$(1)/libmesser_mbedtls.a: $$(patsubst $$(TLS_DIR)/library/%.c,$(1)/tls_%.o,$$(wildcard $$(TLS_DIR)/library/*.c))
	$$(WASM_AR) rcs $$@ $$^
$(1)/messer_tls.o: runtime/messer_tls.c runtime/messer_wasi_net.h runtime/messer_tls_config.h runtime/messer_tls_pre.h | $(1)
	$$(WASM_CLANG) $(2) $$(WASM_TLS_CFLAGS) -DMSR_WN_NO_HOST -c -o $$@ runtime/messer_tls.c
$(1)/messer_tls_net.o: runtime/messer_tls.c runtime/messer_wasi_net.h runtime/messer_tls_config.h runtime/messer_tls_pre.h | $(1)
	$$(WASM_CLANG) $(2) $$(WASM_TLS_CFLAGS) -c -o $$@ runtime/messer_tls.c
$(1)/sqlite3.o: $$(SQL_DIR)/sqlite3.c | $(1)
	$$(WASM_CLANG) $(2) $$(WASM_SQL_CFLAGS) -c -o $$@ $$(SQL_DIR)/sqlite3.c
$(1)/messer_sqlite.o: runtime/messer_sqlite.c $$(SQL_DIR)/sqlite3.h | $(1)
	$$(WASM_CLANG) $(2) $$(WASM_SQL_CFLAGS) -c -o $$@ runtime/messer_sqlite.c
endef
$(eval $(call WASM_RULES,build/wasm,--target=$(WASM_TARGET) -DSQLITE_THREADSAFE=0))
$(eval $(call WASM_RULES,build/wasm-mt,--target=wasm32-wasip1-threads -pthread -DSQLITE_THREADSAFE=1))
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

# --- tests -------------------------------------------------------------------

ifeq ($(NATIVE_TESTS),yes)
test: test-programs test-native test-examples test-audit test-fmt test-doc test-bench test-selfhost test-selfhost-native test-bootstrap
else
# ARM: the C backend only (the native one makes x86-64 code)
test: test-programs test-examples-c test-audit test-fmt test-doc test-bench test-selfhost test-bootstrap
endif

test-programs: $(MESSER) $(TLS_LIB) $(SQL_LIB)
	$(SHELL_MESSER) test tests/programs

test-native: $(MESSER) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)
	$(SHELL_MESSER) test tests/programs --native

# messer fmt: a messy file comes out as tests/fmt/tidy.txt, which stays as it is;
# a comment hanging under a block's first line stays put when formatted again;
# a file that starts with a byte order mark and a string; a raw string over
# several lines inside brackets.
test-fmt: $(MESSER)
	$(SHELL_MESSER) fmt --stdout tests/fmt/messy.txt > build/fmt1.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/tidy.txt > build/fmt2.out
	$(SHELL_MESSER) run tools/same.msr -- tests/fmt/tidy.txt build/fmt1.out build/fmt2.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/hang_messy.txt > build/fmt3.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/hang.txt > build/fmt4.out
	$(SHELL_MESSER) run tools/same.msr -- tests/fmt/hang.txt build/fmt3.out build/fmt4.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/bom.txt > build/fmt5.out
	$(SHELL_MESSER) run tools/same.msr -- tests/fmt/bom.txt build/fmt5.out
	$(SHELL_MESSER) fmt --stdout tests/fmt/raw.txt > build/fmt6.out
	$(SHELL_MESSER) run tools/same.msr -- tests/fmt/raw.txt build/fmt6.out

# messer doc: a module with one of each kind of declaration comes out as tests/doc/sample.md.
test-doc: $(MESSER)
	$(SHELL_MESSER) doc tests/doc/sample.msr -o build/doc.out
	$(SHELL_MESSER) run tools/same.msr -- tests/doc/sample.md build/doc.out

# messer bench runs each bench_ function; run --profile reports each function's time.
test-bench: $(MESSER)
	$(SHELL_MESSER) bench tests/bench/sample.msr > build/bench.out
	grep -q 'bench_sort .* per call' build/bench.out
	$(SHELL_MESSER) run tests/bench/profile.msr --profile > build/profile.out 2> build/profile.err
	grep -q '17711 332833500' build/profile.out
	grep -q 'fib (profile.msr:4)' build/profile.err

# The test programs as WebAssembly (needs clang with wasi-libc, or the WASI
# SDK at WASI_SDK_PATH for those with threads, and Node.js).
test-wasm: $(MESSER) $(WASM_LIBS)
	$(SHELL_MESSER) test tests/programs --wasm

# The VS Code extension's hover, rename, signature help, hints and quick fixes,
# under Node with a stand-in for VS Code (CI runs it; needs Node.js).
test-vscode: $(MESSER)
	node editors/vscode/test/test.js $(MESSER)

# messer audit on a program with one of everything it reports (exit code 1 is expected).
test-audit: $(MESSER)
	-$(SHELL_MESSER) audit tests/audit/sample.msr --all > build/audit.out
	$(SHELL_MESSER) run tools/same.msr -- tests/audit/sample.expected build/audit.out

# A real program (examples/tiny: an interpreter for a small language), with both backends.
test-examples: $(MESSER) $(NATIVE_RT)
	$(SHELL_MESSER) run examples/tiny/tiny.msr -- examples/tiny/bench.tiny > build/tiny_c.out
	$(SHELL_MESSER) run examples/tiny/tiny.msr --native -- examples/tiny/bench.tiny > build/tiny_n.out
	$(SHELL_MESSER) run tools/same.msr -- examples/tiny/bench.expected build/tiny_c.out build/tiny_n.out
	$(SHELL_MESSER) run examples/tiny/tiny_par.msr -- examples/tiny/bench.tiny examples/tiny/bench.tiny > build/tiny_par.out
	$(SHELL_MESSER) run examples/tiny/tiny_par.msr --native -- examples/tiny/bench.tiny examples/tiny/bench.tiny > build/tiny_par_n.out
	$(SHELL_MESSER) run tools/same.msr -- examples/tiny/bench_par.expected build/tiny_par.out build/tiny_par_n.out

test-examples-c: $(MESSER)
	$(SHELL_MESSER) run examples/tiny/tiny.msr -- examples/tiny/bench.tiny > build/tiny_c.out
	$(SHELL_MESSER) run tools/same.msr -- examples/tiny/bench.expected build/tiny_c.out
	$(SHELL_MESSER) run examples/tiny/tiny_par.msr -- examples/tiny/bench.tiny examples/tiny/bench.tiny > build/tiny_par.out
	$(SHELL_MESSER) run tools/same.msr -- examples/tiny/bench_par.expected build/tiny_par.out

# The bootstrap: messer's own C (attached to each release). A compiler built
# from it (build/boot0) must write the same C again.
BOOT_C = build/messer-bootstrap.c

bootstrap: $(BOOT_C)

$(BOOT_C): $(MESSER) runtime/messer_rt.h $(wildcard lib/*.msr)
	$(SHELL_MESSER) emit-c compiler/messerc.msr -o $@

build/boot0$(EXE): $(BOOT_C)
	$(CC) $(MSR_CFLAGS) -O2 -o $@ $(BOOT_C) $(STAGE0_LDFLAGS)

test-bootstrap: build/boot0$(EXE)
	$(SHELL_BOOT0) emit-c compiler/messerc.msr -o build/messer-bootstrap2.c
	$(SHELL_MESSER) run tools/same.msr -- $(BOOT_C) build/messer-bootstrap2.c

# build/messer was compiled by stage 0 (the last release's compiler) and
# build/boot0 by build/messer itself: the two must do exactly the same on
# every .msr file here (stdout, stderr and exit code), and build/boot0 must
# pass the test programs.
SELFHOST = $(SHELL_MESSER) run tools/selfhost.msr --
test-selfhost: build/boot0$(EXE) $(TLS_LIB) $(SQL_LIB)
	$(SELFHOST) lex $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) parse $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) "check --dump" $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) emit-c $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) "emit-c --release" $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) explain $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) "fmt --stdout" $(MESSER) build/boot0$(EXE) lib tests examples compiler tools
	$(SELFHOST) "audit {} --all" $(MESSER) build/boot0$(EXE) lib tests examples tools
	$(SELFHOST) ide $(MESSER) build/boot0$(EXE) lib tests examples tools
	$(SHELL_BOOT0) test tests/programs

# ... and the native backend (x86-64): the same assembly on every file (not
# compiler/, whose assembly takes minutes), and the test programs built with it.
test-selfhost-native: build/boot0$(EXE) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)
	$(SELFHOST) "emit-c --native" $(MESSER) build/boot0$(EXE) lib tests examples tools
	$(SHELL_BOOT0) test tests/programs --native

# Linux and macOS: make install [PREFIX=/usr/local]
#   $(PREFIX)/bin/messer, and in $(PREFIX)/share/messer the standard library
#   (lib/), the runtime (runtime/messer_rt.h) and the prebuilt libraries
PREFIX ?= /usr/local
install: $(MESSER) $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB)
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/messer/lib $(DESTDIR)$(PREFIX)/share/messer/runtime
	install -m 755 $(MESSER) $(DESTDIR)$(PREFIX)/bin/messer
	install -m 644 lib/*.msr $(DESTDIR)$(PREFIX)/share/messer/lib/
	install -m 644 runtime/messer_rt.h runtime/messer_window.c runtime/messer_window_mac.c runtime/native_window.c runtime/messer_wasi.mjs runtime/messer_wasi_net.h $(DESTDIR)$(PREFIX)/share/messer/runtime/
	for o in $(NATIVE_RT) $(TLS_LIB) $(SQL_LIB); do install -m 644 $$o $(DESTDIR)$(PREFIX)/share/messer/; done
	for d in wasm wasm-mt; do if [ -f build/$$d/messer_tls.o ]; then install -d $(DESTDIR)$(PREFIX)/share/messer/$$d && for f in $(WASM_FILES); do install -m 644 build/$$d/$$f $(DESTDIR)$(PREFIX)/share/messer/$$d/; done; fi; done

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/messer
	rm -rf $(DESTDIR)$(PREFIX)/share/messer

build:
	mkdir build

# keeps build/stage0.c (the download)
clean:
	-rm -f build/*.o build/*.a build/*.out build/messer* build/boot0* build/stage0$(EXE)
