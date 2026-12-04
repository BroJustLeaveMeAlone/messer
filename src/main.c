/* messer: the Messer compiler driver. */

#define _DEFAULT_SOURCE  /* readlink (Linux) */
#define _DARWIN_C_SOURCE /* the same on macOS */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include "check.h"
#include "audit.h"
#include "codegen.h"
#include "ide.h"
#include "lexer.h"
#include "native.h"
#include "parser.h"
#include "process.h"
#include "pkg.h"
#include "fmt.h"

#define MESSER_VERSION "0.3.0"

/* --native writes x86-64 code for the system the compiler runs on */
#if defined(_WIN32)
#define NATIVE_HOST NT_WINDOWS
#elif defined(__APPLE__)
#define NATIVE_HOST NT_MACOS
#else
#define NATIVE_HOST NT_LINUX
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define NATIVE_CPU_OK 1
#else
#define NATIVE_CPU_OK 0 /* ARM: the native backend's code wouldn't run here */
#endif

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static bool write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

static const char *base_name(const char *path) {
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}

/* "dir/hello.msr" -> "dir/hello" + suffix */
static char *replace_ext(const char *path, const char *suffix) {
    StrBuf sb = {0};
    const char *dot = strrchr(path, '.');
    const char *base = base_name(path);
    size_t n = (dot && dot > base) ? (size_t)(dot - path) : strlen(path);
    sb_putn(&sb, path, n);
    sb_puts(&sb, suffix);
    return sb.data;
}

/* The standard library: , or lib/ next to the compiler (or one
   level up, as in this repository: build/messer + lib/). */
static char exe_dir[4096] = "."; /* where the compiler is (native_rt.o is next to it) */

static void find_lib_dir(const char *argv0) {
    char exe[4096];
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (n == 0 || n >= sizeof exe) snprintf(exe, sizeof exe, "%s", argv0);
#elif defined(__APPLE__)
    uint32_t size = sizeof exe;
    if (_NSGetExecutablePath(exe, &size) != 0) snprintf(exe, sizeof exe, "%s", argv0);
#else
    /* run from PATH, argv[0] is just "messer": ask the system where we are */
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) exe[n] = '\0';
    else snprintf(exe, sizeof exe, "%s", argv0);
#endif
    char *slash = NULL;
    for (char *p = exe; *p; p++)
        if (*p == '/' || *p == '\\') slash = p;
    const char *dir = ".";
    if (slash) {
        *slash = '\0';
        dir = exe;
    }
    snprintf(exe_dir, sizeof exe_dir, "%s", dir);
    const char *env = getenv("MESSER_LIB");
    if (env && *env) {
        loader_set_lib_dir(env);
        return;
    }
    /* next to the compiler, one level up (this repository: build/messer), or
       installed on Linux/macOS: <prefix>/bin/messer + <prefix>/share/messer/lib */
    const char *tries[3] = {"%s/lib", "%s/../lib", "%s/../share/messer/lib"};
    for (int i = 0; i < 3; i++) {
        char path[4200];
        snprintf(path, sizeof path, tries[i], dir);
        char probe[4300];
        snprintf(probe, sizeof probe, "%s/math.msr", path);
        FILE *f = fopen(probe, "rb");
        if (f) {
            fclose(f);
            loader_set_lib_dir(xstrdup(path));
            return;
        }
    }
}

/* The Windows download carries its own gcc and NASM in toolchain\bin, next to
   bin\ (the install folder, as trusted as messer.exe itself). Without one,
   the tool is looked up on PATH. */
static const char *bundled_tool(const char *name, char *buf, size_t size) {
#ifdef _WIN32
    snprintf(buf, size, "%s\\..\\toolchain\\bin\\%s.exe", exe_dir, name);
    FILE *f = fopen(buf, "rb");
    if (f) {
        fclose(f);
        return buf;
    }
#else
    (void)buf;
    (void)size;
#endif
    return name;
}

static const char *c_compiler(void) {
    static char buf[4300];
    const char *cc = getenv("MESSER_CC");
#ifdef _WIN32
    return cc && *cc ? cc : bundled_tool("gcc", buf, sizeof buf);
#else
    (void)buf;
    return cc && *cc ? cc : "cc"; /* the system's C compiler: gcc on Linux, clang on macOS */
#endif
}

/* ------------------------------------------------------------------ */
/* Compiling                                                           */
/* ------------------------------------------------------------------ */

typedef Vec(char *) StrList;

typedef struct {
    bool release;
    FILE *diag_out; /* where errors are printed */
    StrBuf *explain; /* --explain report, or NULL */
    bool native;     /* NASM assembly instead of C */
    bool *not_yet;   /* native: set when the program uses something the native backend lacks */
    StrList *tests;  /* messer test: the main file's test functions are put here (copies of their names), and
                        main runs the one named by argv[1]; none: an ordinary program */
} CompileOpts;

/* A test function: fn test_name() (or -> !) at the top level of the main
   file, taking nothing. */
static bool is_test_fn(const FnDecl *f) {
    return f->mod && f->mod->is_root && !f->owner && !f->is_lambda && !f->is_extern && !f->is_script && !f->generic_of &&
           !f->is_generic && f->params.len == 0 && !strncmp(f->name, "test_", 5) &&
           (f->ret->kind == TY_VOID || (f->ret->kind == TY_RESULT && f->ret->elem->kind == TY_VOID));
}

/* A program that couldn't be read: say why, and what probably went wrong
   (a file saved as name.msr.txt by Notepad, another folder, a missing .msr). */
static bool file_exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}
static void cannot_read(FILE *out, const char *path) {
    DIR *d = opendir(path);
    if (d) {
        closedir(d);
        fprintf(out, "messer: '%s' is a folder; give the .msr file in it, e.g. messer run %s/main.msr\n", path, path);
        return;
    }
    if (file_exists(path)) {
        fprintf(out, "messer: cannot read '%s' (is another program holding it, or is it not allowed to be read?)\n", path);
        return;
    }
    char cwd[1024] = "";
#ifdef _WIN32
    if (!GetCurrentDirectoryA(sizeof cwd, cwd)) cwd[0] = 0;
#else
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
#endif
    bool absolute = path[0] == '/' || path[0] == '\\' || (path[0] && path[1] == ':');
    if (absolute || !cwd[0]) fprintf(out, "messer: there's no file '%s'\n", path);
    else fprintf(out, "messer: there's no file '%s' in %s\n", path, cwd);
    size_t n = strlen(path);
    char *alt = malloc(n + 8);
    snprintf(alt, n + 8, "%s.txt", path);
    if (file_exists(alt)) {
        fprintf(out, "  but there is '%s': it was saved with .txt added (Notepad does that, and Windows hides it).\n"
                     "  Rename it:  %s \"%s\" \"%s\"\n"
                     "  (in Notepad, save with 'Save as type' set to 'All files')\n",
                alt,
#ifdef _WIN32
                "ren",
#else
                "mv",
#endif
                alt, path);
    } else if (n < 4 || strcmp(path + n - 4, ".msr") != 0) {
        snprintf(alt, n + 8, "%s.msr", path);
        if (file_exists(alt)) fprintf(out, "  but there is '%s': messer run %s\n", alt, alt);
        else fprintf(out, "  Messer programs end in .msr: messer run hello.msr\n");
    } else {
        fprintf(out, "  Go to the folder that holds it first (cd), or give its whole path, e.g.\n"
#ifdef _WIN32
                     "  messer run C:\\Users\\you\\Documents\\%s\n", path);
#else
                     "  messer run ~/code/%s\n", path);
#endif
    }
    free(alt);
}

/* Source -> C. Returns malloc'd C code, or NULL after printing errors. */
static char *compile_to_c(const char *path, const CompileOpts *o) {
    Diags diags = {0};
    Arena arena = {0};
    Module m;
    char *c = NULL;
    bool loaded = load_program(path, &arena, &diags, &m);
    if (m.modules.len == 0) {
        cannot_read(o->diag_out, path);
    } else if (loaded && check_module(&m, &arena, &diags)) {
        if (diags.warnings) diags_print(&diags, o->diag_out);
        for (int i = 0; o->tests && i < m.fns.len; i++)
            if (is_test_fn(m.fns.items[i])) {
                vec_push(&m.tests, m.fns.items[i]);
                vec_push(o->tests, xstrdup(m.fns.items[i]->name));
            }
        if (o->native && !NATIVE_CPU_OK) {
            fprintf(o->diag_out, "messer: --native makes x86-64 code, and this computer has an ARM processor; build without "
                                 "--native (the usual build already makes ARM code, through C)\n");
            if (o->not_yet) *o->not_yet = true;
        } else if (o->native) {
            NativeOptions no = {!o->release, base_name(path), NATIVE_HOST};
            const char *tgt = getenv("MESSER_NATIVE_TARGET"); /* for checking another system's assembly (--emit-asm) */
            if (tgt && !strcmp(tgt, "windows")) no.target = NT_WINDOWS;
            else if (tgt && !strcmp(tgt, "linux")) no.target = NT_LINUX;
            else if (tgt && !strcmp(tgt, "macos")) no.target = NT_MACOS;
            char *why = NULL;
            c = codegen_native(&m, &arena, &no, &why);
            if (!c) {
                fprintf(o->diag_out, "messer: the native backend can't compile %s; build without --native\n", why);
                if (o->not_yet) *o->not_yet = true;
                free(why);
            }
        } else {
            CodegenOptions co = {!o->release, base_name(path), o->explain};
            c = codegen_c(&m, &arena, &co);
        }
    } else {
        diags_print(&diags, o->diag_out);
    }
    diags_free(&diags);
    arena_free(&arena);
    return c;
}

/* The main thread's stack: 64 MB, for deep recursion (only what's used is
   memory; stack-trace frames make each call a little bigger). Linux has no
   linker option for it: the runtime raises the limit (msr_rt_init). */
#ifdef _WIN32
#define MAIN_STACK "-Wl,--stack,67108864"
#elif defined(__APPLE__)
#define MAIN_STACK "-Wl,-stack_size,0x4000000"
#endif

/* Hardening for every program built: stack canaries and checked libc calls
   catch memory bugs in C code (the runtime, extern functions, unsafe: blocks)
   before they can be exploited; address randomization and non-executable
   data make what slips through much harder to use. */
static const char *const harden_compile[] = {"-fstack-protector-strong", "-D_FORTIFY_SOURCE=2", NULL};
#ifdef _WIN32
/* -static: the threads library and gcc's helpers go inside the executable, so
   it runs on any Windows PC (only Windows' own C runtime DLL is used) */
static const char *const harden_link[] = {"-static", "-Wl,--dynamicbase", "-Wl,--nxcompat", "-Wl,--high-entropy-va", NULL};
#elif defined(__APPLE__)
static const char *const harden_link[] = {NULL}; /* macOS: position-independent, NX and ASLR by default */
#else
static const char *const harden_link[] = {"-fPIE", "-pie", "-Wl,-z,relro,-z,now", "-Wl,-z,noexecstack", NULL};
#endif

/* MESSER_CFLAGS: extra flags for the C compiler, separated by spaces */
static int extra_cflags(const char **out, int max) {
    static char buf[4096];
    const char *e = getenv("MESSER_CFLAGS");
    if (!e || !*e) return 0;
    snprintf(buf, sizeof buf, "%s", e);
    int n = 0;
    for (char *t = strtok(buf, " \t"); t && n < max; t = strtok(NULL, " \t")) out[n++] = t;
    return n;
}

/* NASM's name for the object format, and how to install NASM, per system */
#ifdef _WIN32
static const char *const nasm_format[] = {"-f", "win64", NULL};
#define NASM_HINT "Install NASM or set MESSER_NASM."
#elif defined(__APPLE__)
static const char *const nasm_format[] = {"-f", "macho64", "--gprefix", "_", NULL}; /* C names start with _ */
#define NASM_HINT "Install NASM (brew install nasm) or set MESSER_NASM."
#else
static const char *const nasm_format[] = {"-f", "elf64", NULL};
#define NASM_HINT "Install NASM (sudo apt install nasm, or your system's package) or set MESSER_NASM."
#endif

/* A prebuilt runtime file (native_rt.o, the TLS library) -> its path in out:
   next to the compiler (the build folder, a download), or where make install
   puts it, <prefix>/share/messer. False when it's in neither. */
static bool runtime_file(const char *name, char *out, size_t n) {
    snprintf(out, n, "%s/%s", exe_dir, name);
    FILE *f = fopen(out, "rb");
#ifndef _WIN32
    if (!f) {
        snprintf(out, n, "%s/../share/messer/%s", exe_dir, name);
        f = fopen(out, "rb");
    }
#endif
    if (f) fclose(f);
    else snprintf(out, n, "%s/%s", exe_dir, name);
    return f != NULL;
}

/* A program that uses the network links the TLS library (mbedTLS and its
   glue, runtime/messer_tls.c) and the system's libraries it needs. Adds
   them to argv at *n; false (after saying so) when the library is missing. */
static bool add_tls_libs(const char **argv, int *n) {
    static char glue[4200], lib[4200];
    if (!runtime_file("messer_tls.o", glue, sizeof glue) || !runtime_file("libmesser_mbedtls.a", lib, sizeof lib)) {
        fprintf(stderr, "messer: the TLS library '%s' is missing (run make)\n", glue);
        return false;
    }
    argv[(*n)++] = glue;
    argv[(*n)++] = lib;
#ifdef _WIN32
    argv[(*n)++] = "-lws2_32";
    argv[(*n)++] = "-lcrypt32"; /* the system's trusted certificates */
    argv[(*n)++] = "-lbcrypt";  /* the system's random numbers */
    argv[(*n)++] = "-pthread";
#elif !defined(__APPLE__)
    argv[(*n)++] = "-pthread";
#endif
    return true;
}

/* A program that uses sqlite links SQLite (build/sqlite3.o) and its glue
   (runtime/messer_sqlite.c). */
static bool add_sqlite_libs(const char **argv, int *n) {
    static char glue[4200], lib[4200];
    if (!runtime_file("messer_sqlite.o", glue, sizeof glue) || !runtime_file("sqlite3.o", lib, sizeof lib)) {
        fprintf(stderr, "messer: the SQLite library '%s' is missing (run make)\n", glue);
        return false;
    }
    argv[(*n)++] = glue;
    argv[(*n)++] = lib;
#if !defined(_WIN32) && !defined(__APPLE__)
    argv[(*n)++] = "-pthread";
#endif
    return true;
}

/* The C wrappers in an assembly file (NATIVE_C_SHIM lines, Linux / macOS)
   -> an object file next to it; NULL when there are none (or on failure,
   with *ok false). */
static char *compile_shim(const char *text, bool release, const char *log_path, bool *ok) {
    StrBuf c = {0};
    size_t pn = strlen(NATIVE_C_SHIM);
    for (const char *p = text; p && *p;) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n >= pn && !memcmp(p, NATIVE_C_SHIM, pn)) {
            sb_printf(&c, "%.*s\n", (int)(n - pn), p + pn);
        }
        p = e ? e + 1 : p + n;
    }
    if (!c.len) return NULL;
    char *src = temp_path(".c");
    char *obj = temp_path(".o");
    FILE *f = fopen(src, "wb");
    if (f) {
        fputs(sb_cstr(&c), f);
        fclose(f);
    }
    sb_free(&c);
    const char *argv[] = {c_compiler(), "-std=gnu11", release ? "-O2" : "-O1", "-w", "-fPIE", "-c", "-o", obj, src, NULL};
    int code = f ? run_process(argv, log_path, log_path) : -1;
    remove(src);
    free(src);
    if (code != 0) {
        if (code == -1) fprintf(stderr, "messer: couldn't run the C compiler '%s'\n", c_compiler());
        *ok = false;
        remove(obj);
        free(obj);
        return NULL;
    }
    return obj;
}

/* Assembly -> executable: NASM, then link with the prebuilt native runtime
   (the C compiler is only the linker here, and compiles the C wrappers). */
static bool assemble(const char *asm_path, const char *exe_path, bool release, const char *log_path) {
    const char *nasm = getenv("MESSER_NASM");
    static char nasm_buf[4300];
    if (!nasm || !*nasm) nasm = bundled_tool("nasm", nasm_buf, sizeof nasm_buf);
    char *obj = temp_path(".obj");
    const char *nargv[12];
    int nn = 0;
    nargv[nn++] = nasm;
    for (int i = 0; nasm_format[i]; i++) nargv[nn++] = nasm_format[i];
    /* NASM's default, -Ox, sizes jumps over as many passes as it takes, which
       grows with the square of the program (a 1,000-function program: 3
       minutes); -O1 is one pass (2.5 seconds), its code a little larger */
    nargv[nn++] = "-O1";
    nargv[nn++] = "-o";
    nargv[nn++] = obj;
    nargv[nn++] = asm_path;
    nargv[nn] = NULL;
    int code = run_process(nargv, log_path, log_path);
    if (code == -1) {
        fprintf(stderr, "messer: couldn't run the assembler '%s'. " NASM_HINT "\n", nasm);
        free(obj);
        return false;
    }
    bool ok = code == 0;
    char *shim = NULL;
    if (ok) {
        char rt[4200];
        size_t asz;
        char *text = read_file(asm_path, &asz);
        bool threads = text && strstr(text, "; messer: threads") != NULL; /* the program spawns: the threaded runtime */
        bool net = text && (strstr(text, "msrn_lib_net_") != NULL || strstr(text, "msrn_lib_crypto_") != NULL);
        bool sql = text && strstr(text, "msrn_lib_sqlite_") != NULL;
        shim = compile_shim(text, release, log_path, &ok);
        free(text);
        const char *rt_name =
            threads ? (release ? "native_rt_mt_release.o" : "native_rt_mt.o") : (release ? "native_rt_release.o" : "native_rt.o");
        /* next to the compiler (the build folder, a download), or where make
           install puts it: <prefix>/share/messer, by the standard library */
        snprintf(rt, sizeof rt, "%s/%s", exe_dir, rt_name);
        FILE *f = ok ? fopen(rt, "rb") : NULL;
#ifndef _WIN32
        if (ok && !f) {
            char alt[4200];
            snprintf(alt, sizeof alt, "%s/../share/messer/%s", exe_dir, rt_name);
            f = fopen(alt, "rb");
            if (f) snprintf(rt, sizeof rt, "%s", alt);
        }
#endif
        if (!ok) {
            /* the wrappers didn't compile (the log says why) */
        } else if (!f) {
            fprintf(stderr, "messer: the native runtime '%s' is missing (run make)\n", rt);
            ok = false;
        } else {
            fclose(f);
            const char *largv[32];
            int ln = 0;
            largv[ln++] = c_compiler();
            largv[ln++] = "-o";
            largv[ln++] = exe_path;
            largv[ln++] = obj;
            largv[ln++] = rt;
            if (shim) largv[ln++] = shim;
            if ((net && !add_tls_libs(largv, &ln)) || (sql && !add_sqlite_libs(largv, &ln))) {
                remove(obj);
                free(obj);
                if (shim) {
                    remove(shim);
                    free(shim);
                }
                return false;
            }
            largv[ln++] = "-lm";
#ifdef _WIN32
            largv[ln++] = MAIN_STACK;
#elif defined(__APPLE__)
            largv[ln++] = MAIN_STACK;
#else
            if (threads) largv[ln++] = "-pthread";
#endif
            for (int i = 0; harden_link[i]; i++) largv[ln++] = harden_link[i];
            largv[ln] = NULL;
            code = run_process(largv, log_path, log_path);
            if (code == -1) fprintf(stderr, "messer: couldn't run the linker '%s'\n", c_compiler());
            ok = code == 0;
        }
    }
    if (shim) {
        remove(shim);
        free(shim);
    }
    remove(obj);
    free(obj);
    return ok;
}

/* C file -> executable. Returns true on success. */
static bool compile_c(const char *c_path, const char *exe_path, bool release, const char *log_path) {
#if defined(_WIN32) || defined(__APPLE__)
    const char *stack = MAIN_STACK;
#else
    const char *stack = "-lm"; /* Linux: the runtime raises the stack limit as it starts */
#endif
    const char *argv[64];
    int n = 0;
    argv[n++] = c_compiler();
    argv[n++] = "-std=gnu11";
    argv[n++] = release ? "-O3" : "-O1";
    argv[n++] = "-w";
    argv[n++] = "-pipe"; /* the compiler's stages hand on in memory, not through temporary files */
    for (int i = 0; harden_compile[i]; i++) argv[n++] = harden_compile[i];
    n += extra_cflags(argv + n, 24);
    argv[n++] = "-o";
    argv[n++] = exe_path;
    argv[n++] = c_path;
    size_t csz;
    char *ctext = read_file(c_path, &csz);
    bool net = ctext && (strstr(ctext, "\n#define MSR_NET 1\n") != NULL || strstr(ctext, "\n#define MSR_CRYPTO 1\n") != NULL);
    bool sql = ctext && strstr(ctext, "\n#define MSR_SQLITE 1\n") != NULL;
    free(ctext);
    if (net && !add_tls_libs(argv, &n)) return false;
    if (sql && !add_sqlite_libs(argv, &n)) return false;
    argv[n++] = "-lm";
    argv[n++] = stack;
    for (int i = 0; harden_link[i]; i++) argv[n++] = harden_link[i];
    argv[n] = NULL;
    int code = run_process(argv, log_path, log_path);
    if (code == -1) {
        fprintf(stderr, "messer: couldn't run the C compiler '%s'. Install gcc or set MESSER_CC.\n", c_compiler());
        return false;
    }
    return code == 0;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static int cmd_lex(const char *path) {
    size_t len;
    char *src = read_file(path, &len);
    if (!src) {
        cannot_read(stderr, path);
        return 1;
    }
    static Lexer L;
    lexer_init(&L, src, len);
    for (;;) {
        Token t = lexer_next(&L);
        printf("%5d:%-4d %-14s ", t.line, t.col, token_kind_name(t.kind));
        bool quoted = t.kind == TOK_STRING || t.kind == TOK_INTERP_START || t.kind == TOK_INTERP_MID ||
                      t.kind == TOK_INTERP_END;
        if (quoted) putchar('"');
        if (t.kind == TOK_FORMAT_SPEC) putchar(':');
        if (t.kind != TOK_NEWLINE && t.kind != TOK_INDENT && t.kind != TOK_DEDENT && t.kind != TOK_EOF) {
            for (int i = 0; i < t.length; i++) {
                char c = t.start[i];
                if (c == '\n') fputs("\\n", stdout);
                else if (c == '\t') fputs("\\t", stdout);
                else if (c == '\r') fputs("\\r", stdout);
                else putchar(c);
            }
        }
        if (quoted) putchar('"');
        putchar('\n');
        if (t.kind == TOK_EOF) break;
    }
    Source s = {path, src, len, 0};
    Diags d = {0};
    d.src = &s;
    int n = L.error_count < LEXER_MAX_ERRORS ? L.error_count : LEXER_MAX_ERRORS;
    for (int i = 0; i < n; i++) diag_error(&d, L.errors[i].line, L.errors[i].col, "%s", L.errors[i].msg);
    if (d.errors) diags_print(&d, stderr);
    int rc = d.errors ? 1 : 0;
    diags_free(&d);
    free(src);
    return rc;
}

static int cmd_parse(const char *path, bool check_only, bool dump) {
    Diags diags = {0};
    Arena arena = {0};
    Module m;
    bool ok = load_program(path, &arena, &diags, &m);
    if (m.modules.len == 0) {
        cannot_read(stderr, path);
        return 1;
    }
    if (check_only) {
        bool checked = ok;
        if (ok) ok = check_module(&m, &arena, &diags);
        if (dump && checked) ast_dump_typed(&m, stdout); /* --dump: the checked tree, even with errors */
        else if (ok) printf("%s: no errors\n", path);
    } else {
        ast_dump(&m, stdout);
    }
    if (!ok || diags.warnings) diags_print(&diags, stderr);
    diags_free(&diags);
    arena_free(&arena);
    return ok ? 0 : 1;
}

/* messer audit: the program's security-relevant spots (audit.c). */
static int cmd_audit(const char *path, bool all, bool release) {
    Diags diags = {0};
    Arena arena = {0};
    Module m;
    bool ok = load_program(path, &arena, &diags, &m);
    if (m.modules.len == 0) {
        cannot_read(stderr, path);
        return 1;
    }
    if (ok) ok = check_module(&m, &arena, &diags);
    if (!ok) {
        diags_print(&diags, stderr);
        fprintf(stderr, "messer: fix the errors first; audit looks at programs that compile\n");
        diags_free(&diags);
        arena_free(&arena);
        return 2;
    }
    int rc = audit_report(&m, all, release, stdout);
    diags_free(&diags);
    arena_free(&arena);
    return rc;
}

/* messer ide: the checked program's names as JSON on stdout, errors on stderr. */
static int cmd_ide(const char *path, bool from_stdin) {
    char *text = NULL;
    if (from_stdin) {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
#endif
        size_t cap = 65536, len = 0, n;
        text = malloc(cap);
        while ((n = fread(text + len, 1, cap - len, stdin)) > 0) {
            len += n;
            if (len == cap) text = realloc(text, cap *= 2);
        }
        loader_set_override(path, text, len);
    }
    Diags diags = {0};
    Arena arena = {0};
    Module m;
    bool ok = load_program(path, &arena, &diags, &m);
    if (m.modules.len == 0) {
        cannot_read(stderr, path);
        return 1;
    }
    if (ok) {
        ok = check_module(&m, &arena, &diags);
        ide_report(&m, &arena, stdout);
    } else {
        puts("{\"symbols\": [], \"types\": {}, \"modules\": {}}");
    }
    if (!ok || diags.warnings) diags_print(&diags, stderr);
    diags_free(&diags);
    arena_free(&arena);
    free(text);
    return ok ? 0 : 1;
}

typedef struct {
    const char *input;
    const char *output;
    bool release;
    bool emit_c;
    bool explain;
    bool native;
    const char *const *run_args;
    int run_argc;
} BuildArgs;

/* The name quoted after `pat` in the C compiler's or linker's message
   (quotes '', `', or gcc's curly ones), or NULL. */
static char *quoted_after(const char *msg, const char *pat) {
    const char *p = strstr(msg, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ') p++;
    if (!strncmp(p, "\xE2\x80\x98", 3)) p += 3; /* ‘ */
    else if (*p == '\'' || *p == '`' || *p == '"') p++;
    const char *e = p;
    while (*e && (isalnum((unsigned char)*e) || *e == '_' || *e == '.')) e++;
    if (e == p) return NULL;
    char *name = xmalloc((size_t)(e - p) + 1);
    memcpy(name, p, (size_t)(e - p));
    name[e - p] = 0;
    return name;
}

/* A failure that comes from an extern declaration in the program, not from
   Messer: a C function that doesn't exist, or one declared with other types
   than the C library's own declaration. Says so (true) instead of blaming
   Messer. The runtime's and the generated code's own names (msr..., fn_...)
   don't count. */
static bool explain_extern_failure(const char *msg) {
    static const char *const missing[] = {"implicit declaration of function", "undefined reference to", "undefined symbol:",
                                          "unresolved external symbol", "call to undeclared function", NULL};
    for (int i = 0; missing[i]; i++) {
        char *name = quoted_after(msg, missing[i]);
        if (!name) continue;
        const char *n = name[0] == '_' && strncmp(name, "_t", 2) ? name + 1 : name; /* macOS puts _ in front */
        bool ours = !strncmp(n, "msr", 3) || !strncmp(n, "fn_", 3) || !strncmp(n, "__", 2);
        if (!ours)
            fprintf(stderr, "messer: there's no C function '%s' to link with: check the name in its extern declaration (and that its library is linked)\n", n);
        free(name);
        if (!ours) return true;
    }
    static const char *const clash[] = {"conflicting types for", "too many arguments to function", "too few arguments to function", NULL};
    char *name = NULL;
    for (int i = 0; clash[i] && !name; i++) name = quoted_after(msg, clash[i]);
    /* "passing argument 1 of 'puts' makes pointer from integer", "incompatible type for argument 1 of 'f'" */
    for (const char *a = strstr(msg, "argument "); a && !name; a = strstr(a + 1, "argument ")) {
        const char *of = strstr(a, " of ");
        if (of && of - a < 16 && (strstr(a, "error") == NULL || strstr(a, "error") > of)) name = quoted_after(of, " of ");
    }
    if (!name) return false;
    bool ours = !strncmp(name, "msr", 3) || !strncmp(name, "fn_", 3);
    if (!ours)
        fprintf(stderr, "messer: the extern declaration of '%s' doesn't match the C library's own declaration of it: "
                        "give it the same parameters and return type (the compiler's message below says which differ)\n%s",
                name, msg);
    free(name);
    return !ours;
}

/* ---- the build cache ----
   An executable is kept under a hash of everything that made it: the
   generated C or assembly (which holds the program, the libraries it uses
   and the runtime), the build's options, the C compiler or assembler it went
   through and this compiler itself. Building a program that hasn't changed
   then takes the kept executable instead of running gcc or NASM again (half
   a second or more). The folder: MESSER_CACHE, or the user's cache folder
   (%LOCALAPPDATA%\messer\cache, ~/.cache/messer); MESSER_CACHE=off turns it
   off. It keeps the newest CACHE_KEEP executables. */
#define CACHE_KEEP 64

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
static uint64_t fnv_str(uint64_t h, const char *s) { return fnv(h, s ? s : "", strlen(s ? s : "") + 1); }

static void make_dir(const char *p) {
#ifdef _WIN32
    CreateDirectoryA(p, NULL);
#else
    mkdir(p, 0755);
#endif
}

/* the cache folder (made if missing), or NULL when it's off or can't be made */
static const char *cache_dir(void) {
    static char dir[4200];
    static int state; /* 0: not looked yet, 1: dir, -1: none */
    if (state) return state > 0 ? dir : NULL;
    state = -1;
    const char *env = getenv("MESSER_CACHE");
    if (env && (!strcmp(env, "off") || !strcmp(env, "0"))) return NULL;
    if (env && *env) {
        snprintf(dir, sizeof dir, "%s", env);
        make_dir(dir);
    } else {
#ifdef _WIN32
        const char *base = getenv("LOCALAPPDATA");
        if (!base || !*base) return NULL;
        snprintf(dir, sizeof dir, "%s\\messer", base);
        make_dir(dir);
        snprintf(dir, sizeof dir, "%s\\messer\\cache", base);
#else
        const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
        if (xdg && *xdg) snprintf(dir, sizeof dir, "%s", xdg);
        else if (home && *home) snprintf(dir, sizeof dir, "%s/.cache", home);
        else return NULL;
        make_dir(dir);
        size_t n = strlen(dir);
        snprintf(dir + n, sizeof dir - n, "/messer");
#endif
        make_dir(dir);
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return NULL;
    state = 1;
    return dir;
}

/* where the executable for this generated code would be kept, or NULL */
static char *cache_path(const char *code, bool native, bool release) {
    const char *dir = cache_dir();
    if (!dir) return NULL;
    uint64_t h = 0xcbf29ce484222325ull;
    h = fnv_str(h, MESSER_VERSION);
    h = fnv_str(h, native ? "native" : "c");
    h = fnv_str(h, release ? "release" : "debug");
    h = fnv_str(h, c_compiler());
    h = fnv_str(h, getenv("MESSER_NASM"));
    h = fnv_str(h, getenv("MESSER_CFLAGS"));
    h = fnv_str(h, exe_dir);
    char self[4300]; /* this compiler, as built: a new build of it makes new executables */
    snprintf(self, sizeof self, "%s/messer" EXE_SUFFIX, exe_dir);
    struct stat st;
    if (stat(self, &st) == 0) {
        long long stamp[2] = {(long long)st.st_size, (long long)st.st_mtime};
        h = fnv(h, stamp, sizeof stamp);
    }
    h = fnv(h, code, strlen(code));
    char *p = xmalloc(strlen(dir) + 40);
    sprintf(p, "%s/%016llx" EXE_SUFFIX, dir, (unsigned long long)h);
    return p;
}

static bool copy_file(const char *from, const char *to) {
    size_t n;
    char *data = read_file(from, &n);
    if (!data) return false;
    bool ok = write_file(to, data, n);
    free(data);
#ifndef _WIN32
    if (ok) chmod(to, 0755);
#endif
    return ok;
}

/* the oldest kept executables go, past CACHE_KEEP */
static void cache_prune(void) {
    const char *dir = cache_dir();
    DIR *d = dir ? opendir(dir) : NULL;
    if (!d) return;
    typedef struct {
        char *path;
        time_t t;
    } Ent;
    Vec(Ent) es = {0};
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char *p = xmalloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(p, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) vec_push(&es, ((Ent){p, st.st_mtime}));
        else free(p);
    }
    closedir(d);
    while (es.len > CACHE_KEEP) { /* drop the oldest, one at a time (the list is short) */
        int old = 0;
        for (int i = 1; i < es.len; i++)
            if (es.items[i].t < es.items[old].t) old = i;
        remove(es.items[old].path);
        free(es.items[old].path);
        es.items[old] = es.items[--es.len];
    }
    for (int i = 0; i < es.len; i++) free(es.items[i].path);
    vec_free(&es);
}

static int cmd_build(const BuildArgs *a, bool run) {
    if (!pkg_ensure(a->input)) return 1;
    StrBuf report = {0};
    CompileOpts co = {a->release, stderr, a->explain ? &report : NULL, a->native, NULL, NULL};
    char *c = compile_to_c(a->input, &co);
    if (c && a->explain) fputs(sb_cstr(&report), stdout);
    sb_free(&report);
    if (!c) return 1;

    const char *ext = a->native ? ".asm" : ".c";
    char *c_path = a->emit_c ? replace_ext(a->output ? a->output : a->input, ext) : temp_path(ext);
    char *exe = run ? temp_path(EXE_SUFFIX)
                    : (a->output ? xstrdup(a->output) : replace_ext(a->input, EXE_SUFFIX));
    char *log = temp_path(".log");
    int rc = 1;
    char *cached = a->emit_c ? NULL : cache_path(c, a->native, a->release);
    bool exe_cached = false; /* exe is the kept executable itself */
    struct stat cst;
    if (cached && stat(cached, &cst) == 0 && cst.st_size > 0) { /* built before: no compiler or assembler this time */
        if (run) {
            free(exe);
            exe = cached;
            cached = NULL;
            exe_cached = true;
            goto have_exe;
        }
        if (copy_file(cached, exe)) {
            rc = 0;
            goto done;
        }
    }

    if (!write_file(c_path, c, strlen(c))) {
        fprintf(stderr, "messer: cannot write '%s'\n", c_path);
        goto done;
    }
    if (!(a->native ? assemble(c_path, exe, a->release, log) : compile_c(c_path, exe, a->release, log))) {
        size_t n;
        char *msg = read_file(log, &n);
        if (msg && explain_extern_failure(msg)) {
            free(msg);
            goto done;
        }
        fprintf(stderr, a->native ? "messer: assembling or linking the generated code failed. This is a bug in Messer.\n"
                                  : "messer: the C compiler failed on the generated code. This is a bug in Messer.\n");
        if (msg) {
            fprintf(stderr, "%s", msg);
            free(msg);
        }
        if (!a->emit_c) fprintf(stderr, "(generated %s kept at %s)\n", a->native ? "assembly" : "C", c_path);
        free(c_path);
        c_path = NULL;
        goto done;
    }
    if (cached) { /* kept for next time: copied in under a temporary name, then renamed (another build may be at it too) */
        char *part = xmalloc(strlen(cached) + 24);
        sprintf(part, "%s.%d.part", cached, (int)(clock() & 0xffff) ^ (int)(intptr_t)&part);
        if (copy_file(exe, part) && rename(part, cached) == 0) cache_prune();
        else remove(part);
        free(part);
    }
have_exe:
    if (run) {
        const char **argv = xmalloc(sizeof(char *) * (size_t)(a->run_argc + 2));
        argv[0] = exe;
        for (int i = 0; i < a->run_argc; i++) argv[i + 1] = a->run_args[i];
        argv[a->run_argc + 1] = NULL;
        fflush(stdout);
        rc = run_process(argv, NULL, NULL);
        free(argv);
        if (!exe_cached) remove(exe); /* a temporary; a kept one stays */
    } else {
        rc = 0;
    }

done:
    if (c_path && !a->emit_c) remove(c_path);
    remove(log);
    free(cached);
    free(c_path);
    free(exe);
    free(log);
    free(c);
    return rc;
}

/* ------------------------------------------------------------------ */
/* messer test <dir>: run every .msr file and compare with expectations */
/*                                                                     */
/*   # expect: <line>          expected line of output, in order       */
/*   # expect-error: <text>    compiling must fail with this message   */
/*   # expect-warning: <text>  compiling must warn with this message    */
/*   # expect-panic: <text>    the program must panic with this message */
/* ------------------------------------------------------------------ */

typedef struct {
    StrBuf out;
    StrList errors;
    StrList warnings;
    StrList panics;
    StrList stderr_has;
    StrList explain_has; /* # expect-explain: lines the --explain report must contain */
    int exit_code; /* expected exit code when not panicking (default 0) */
} Expectations;

static char *copy_n(const char *s, size_t n) {
    char *r = xmalloc(n + 1);
    memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

static void read_expectations(const char *text, Expectations *ex) {
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t n = eol ? (size_t)(eol - p) : strlen(p);
        if (n && p[n - 1] == '\r') n--;
        const char *hash = NULL;
        for (size_t i = 0; i + 1 < n; i++)
            if (p[i] == '#' && p[i + 1] == ' ') {
                hash = p + i + 2;
                break;
            }
        if (hash) {
            size_t rest = n - (size_t)(hash - p);
            if (rest >= 7 && strncmp(hash, "expect:", 7) == 0) {
                const char *v = hash + 7;
                size_t vn = rest - 7;
                if (vn && *v == ' ') v++, vn--;
                sb_putn(&ex->out, v, vn);
                sb_putc(&ex->out, '\n');
            } else if (rest >= 14 && strncmp(hash, "expect-error: ", 14) == 0) {
                vec_push(&ex->errors, copy_n(hash + 14, rest - 14));
            } else if (rest >= 16 && strncmp(hash, "expect-warning: ", 16) == 0) {
                vec_push(&ex->warnings, copy_n(hash + 16, rest - 16));
            } else if (rest >= 14 && strncmp(hash, "expect-panic: ", 14) == 0) {
                vec_push(&ex->panics, copy_n(hash + 14, rest - 14));
            } else if (rest >= 15 && strncmp(hash, "expect-stderr: ", 15) == 0) {
                vec_push(&ex->stderr_has, copy_n(hash + 15, rest - 15));
            } else if (rest >= 16 && strncmp(hash, "expect-explain: ", 16) == 0) {
                vec_push(&ex->explain_has, copy_n(hash + 16, rest - 16));
            } else if (rest >= 13 && strncmp(hash, "expect-exit: ", 13) == 0) {
                ex->exit_code = atoi(hash + 13);
            }
        }
        p = eol ? eol + 1 : p + n;
    }
}

/* Read a whole file with \r\n turned into \n. */
static char *read_normalized(const char *path) {
    size_t n;
    char *s = read_file(path, &n);
    if (!s) return xstrdup("");
    char *w = s;
    for (size_t i = 0; i < n; i++)
        if (!(s[i] == '\r' && i + 1 < n && s[i + 1] == '\n')) *w++ = s[i];
    *w = '\0';
    return s;
}

static void show_text(const char *label, const char *s) {
    printf("    %s:\n", label);
    if (!*s) {
        printf("      (nothing)\n");
        return;
    }
    const char *p = s;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t n = eol ? (size_t)(eol - p) : strlen(p);
        printf("      | %.*s\n", (int)n, p);
        p = eol ? eol + 1 : p + n;
    }
}

static char *fmt_msg(const char *fmt, const char *arg) {
    StrBuf sb = {0};
    sb_printf(&sb, fmt, arg);
    return sb.data;
}

/* Returns NULL on pass, or a failure description. */
static char *run_one_test(const char *path, char **got_out, char **want_out, bool native, bool *skipped) {
    size_t len;
    char *text = read_file(path, &len);
    if (!text) return xstrdup("cannot read file");
    Expectations ex = {0};
    read_expectations(text, &ex);
    free(text);
    char *fail = NULL;
    bool not_yet = false;
    if (native) ex.explain_has.len = 0; /* --explain reports come from the C backend; the output is still checked */

    char *diag_path = temp_path(".diag");
    FILE *df = fopen(diag_path, "wb");
    StrBuf report = {0};
    CompileOpts co = {false, df ? df : stderr, ex.explain_has.len ? &report : NULL, native, &not_yet, NULL};
    char *c = compile_to_c(path, &co);
    for (int i = 0; i < ex.explain_has.len && c && !fail; i++)
        if (!strstr(sb_cstr(&report), ex.explain_has.items[i])) {
            fail = fmt_msg("missing in the --explain report: %s", ex.explain_has.items[i]);
            *got_out = xstrdup(sb_cstr(&report));
        }
    sb_free(&report);
    if (df) fclose(df);
    char *diag = read_normalized(diag_path);
    remove(diag_path);
    free(diag_path);

    for (int i = 0; i < ex.warnings.len && !fail; i++)
        if (!strstr(diag, ex.warnings.items[i])) {
            fail = fmt_msg("missing warning: %s", ex.warnings.items[i]);
            *got_out = xstrdup(diag);
        }
    if (fail) {
        /* the warnings were wrong */
    } else if (not_yet && !ex.errors.len) {
        *skipped = true;
    } else if (ex.errors.len) {
        if (c) {
            fail = xstrdup("expected a compile error, but it compiled");
        } else {
            for (int i = 0; i < ex.errors.len && !fail; i++)
                if (!strstr(diag, ex.errors.items[i])) {
                    fail = fmt_msg("missing error: %s", ex.errors.items[i]);
                    *got_out = xstrdup(diag);
                }
        }
    } else if (fail) {
        /* the report was wrong */
    } else if (!c) {
        fail = xstrdup("compile errors");
        *got_out = xstrdup(diag);
    } else {
        char *c_path = temp_path(native ? ".asm" : ".c"), *exe = temp_path(EXE_SUFFIX), *log = temp_path(".log");
        char *out_path = temp_path(".out"), *err_path = temp_path(".err");
        if (!write_file(c_path, c, strlen(c)) ||
            !(native ? assemble(c_path, exe, false, log) : compile_c(c_path, exe, false, log))) {
            fail = xstrdup(native ? "assembling or linking failed" : "the C compiler failed on the generated code");
            *got_out = read_normalized(log);
        } else {
            const char *argv[] = {exe, NULL};
            int code = run_process(argv, out_path, err_path);
            char *out = read_normalized(out_path), *err = read_normalized(err_path);
            if (ex.panics.len) {
                if (code != 101) {
                    char num[32];
                    snprintf(num, sizeof num, "%d", code);
                    fail = fmt_msg("expected a panic, but the exit code was %s", num);
                    *got_out = xstrdup(err);
                }
                for (int i = 0; i < ex.panics.len && !fail; i++)
                    if (!strstr(err, ex.panics.items[i])) {
                        fail = fmt_msg("missing panic message: %s", ex.panics.items[i]);
                        *got_out = xstrdup(err);
                    }
            } else if (code != ex.exit_code) {
                char num[32];
                snprintf(num, sizeof num, "%d", code);
                fail = fmt_msg(code == 102 ? "exit code %s (memory leak)" : "exit code %s", num);
                *got_out = xstrdup(err);
            }
            for (int i = 0; i < ex.stderr_has.len && !fail; i++)
                if (!strstr(err, ex.stderr_has.items[i])) {
                    fail = fmt_msg("missing on stderr: %s", ex.stderr_has.items[i]);
                    *got_out = xstrdup(err);
                }
            if (!fail && strcmp(out, sb_cstr(&ex.out)) != 0) {
                fail = xstrdup("wrong output");
                *got_out = xstrdup(out);
                *want_out = xstrdup(sb_cstr(&ex.out));
            }
            free(out);
            free(err);
        }
        remove(c_path);
        remove(exe);
        remove(log);
        remove(out_path);
        remove(err_path);
        free(c_path);
        free(exe);
        free(log);
        free(out_path);
        free(err_path);
    }

    free(c);
    free(diag);
    sb_free(&ex.out);
    for (int i = 0; i < ex.errors.len; i++) free(ex.errors.items[i]);
    for (int i = 0; i < ex.warnings.len; i++) free(ex.warnings.items[i]);
    vec_free(&ex.warnings);
    for (int i = 0; i < ex.panics.len; i++) free(ex.panics.items[i]);
    for (int i = 0; i < ex.stderr_has.len; i++) free(ex.stderr_has.items[i]);
    for (int i = 0; i < ex.explain_has.len; i++) free(ex.explain_has.items[i]);
    vec_free(&ex.explain_has);
    vec_free(&ex.errors);
    vec_free(&ex.panics);
    vec_free(&ex.stderr_has);
    return fail;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Does the file define a test function (fn test_... at the start of a line)?
   A quick look before compiling it as a file of tests. */
static bool has_test_fns(const char *path) {
    size_t n;
    char *text = read_file(path, &n);
    if (!text) return false;
    const char *start = n >= 3 && !memcmp(text, "\xEF\xBB\xBF", 3) ? text + 3 : text; /* a byte order mark (Notepad, PowerShell) */
    bool yes = !strncmp(start, "fn test_", 8) || strstr(start, "\nfn test_");
    free(text);
    return yes;
}

/* A file of test functions: built once, then each test runs in a process of
   its own (a panic or crash fails that test only). Prints a line per test;
   returns the failures, or -1 when the file has no test functions after all
   (an ordinary program). *count: the tests run. */
static int run_test_fns(const char *path, const char *filter, bool native, int *count) {
    StrList tests = {0};
    char *diag_path = temp_path(".diag");
    FILE *df = fopen(diag_path, "wb");
    CompileOpts co = {false, df ? df : stderr, NULL, native, NULL, &tests};
    char *c = compile_to_c(path, &co);
    if (df) fclose(df);
    char *diag = read_normalized(diag_path);
    remove(diag_path);
    free(diag_path);
    const char *base = base_name(path);
    int failed = 0;
    *count = 0;
    if (c && !tests.len) {
        free(c);
        free(diag);
        vec_free(&tests);
        return -1;
    }
    if (!c) {
        *count = 1;
        printf("FAIL  %s: doesn't compile\n", base);
        show_text("errors", diag);
        free(diag);
        return 1;
    }
    free(diag);
    char *c_path = temp_path(native ? ".asm" : ".c"), *exe = temp_path(EXE_SUFFIX), *log = temp_path(".log");
    if (!write_file(c_path, c, strlen(c)) || !(native ? assemble(c_path, exe, false, log) : compile_c(c_path, exe, false, log))) {
        *count = 1;
        failed = 1;
        printf("FAIL  %s: %s\n", base, native ? "assembling or linking failed" : "the C compiler failed on the generated code");
        char *msg = read_normalized(log);
        show_text("details", msg);
        free(msg);
    } else {
        bool whole_file = !filter || strstr(base, filter); /* a filter that names the file runs all its tests */
        for (int i = 0; i < tests.len; i++) {
            const char *name = tests.items[i];
            if (!whole_file && !strstr(name, filter)) continue;
            (*count)++;
            char *out_path = temp_path(".out"), *err_path = temp_path(".err");
            const char *argv[] = {exe, name, NULL};
            int code = run_process(argv, out_path, err_path);
            if (code == 0) {
                printf("ok    %s: %s\n", base, name);
            } else {
                failed++;
                printf("FAIL  %s: %s%s\n", base, name, code == 102 ? " (memory leak)" : "");
                char *out = read_normalized(out_path), *err = read_normalized(err_path);
                if (*out) show_text("output", out);
                show_text(code == 101 ? "panic" : code == 1 ? "error" : "stderr", err);
                free(out);
                free(err);
            }
            fflush(stdout);
            remove(out_path);
            remove(err_path);
            free(out_path);
            free(err_path);
        }
    }
    remove(c_path);
    remove(exe);
    remove(log);
    free(c_path);
    free(exe);
    free(log);
    free(c);
    for (int i = 0; i < tests.len; i++) free(tests.items[i]);
    vec_free(&tests);
    return failed;
}

/* messer test with no folder: test_*.msr and *_test.msr files anywhere under
   dir (not in hidden folders or build output). */
static void find_test_files(const char *dir, StrList *out, int depth) {
    DIR *d = opendir(dir);
    if (!d || depth > 20) {
        if (d) closedir(d);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d))) {
        const char *nm = ent->d_name;
        if (nm[0] == '.' || !strcmp(nm, "build") || !strcmp(nm, "node_modules")) continue;
        StrBuf sb = {0};
        sb_printf(&sb, "%s/%s", dir, nm);
        struct stat st;
        size_t n = strlen(nm);
        if (stat(sb.data, &st) == 0 && S_ISDIR(st.st_mode)) {
            find_test_files(sb.data, out, depth + 1);
            sb_free(&sb);
        } else if (n > 4 && !strcmp(nm + n - 4, ".msr") && (!strncmp(nm, "test_", 5) || (n > 9 && !strcmp(nm + n - 9, "_test.msr")))) {
            vec_push(out, sb.data);
        } else {
            sb_free(&sb);
        }
    }
    closedir(d);
}

/* messer test [folder | file] [filter] [--native]: every .msr file in the
   folder (or the one file): a file with test functions runs each of them; any
   other is a program checked against its # expect comments. With no folder:
   the test files under the current one. */
static int cmd_test(const char *target, const char *filter, bool native) {
    StrList files = {0};
    struct stat tst;
    char ens[4200]; /* the project the tests are in: its packages first */
    snprintf(ens, sizeof ens, "%s", !target ? "./." : target);
    if (target && stat(target, &tst) == 0 && S_ISDIR(tst.st_mode)) snprintf(ens, sizeof ens, "%s/.", target);
    if (!pkg_ensure(ens)) return 1;
    if (!target) {
        find_test_files(".", &files, 0);
        if (!files.len) {
            fprintf(stderr, "messer: no test files here (test_*.msr or *_test.msr, with fn test_...() functions); "
                            "give a folder or a file: messer test tests\n");
            return 1;
        }
    } else if (stat(target, &tst) == 0 && !S_ISDIR(tst.st_mode)) {
        vec_push(&files, xstrdup(target));
    } else {
        DIR *d = opendir(target);
        if (!d) {
            fprintf(stderr, "messer: cannot open directory '%s'\n", target);
            return 1;
        }
        struct dirent *ent;
        while ((ent = readdir(d))) {
            size_t n = strlen(ent->d_name);
            if (n > 4 && strcmp(ent->d_name + n - 4, ".msr") == 0) {
                StrBuf sb = {0};
                sb_printf(&sb, "%s/%s", target, ent->d_name);
                if (!filter || strstr(ent->d_name, filter) || has_test_fns(sb.data)) vec_push(&files, sb.data);
                else sb_free(&sb);
            }
        }
        closedir(d);
    }
    qsort(files.items, (size_t)files.len, sizeof(char *), cmp_str);

    set_env("MESSER_CHECK_LEAKS", "1");
    set_env("MESSER_HASH_SEED", "0"); /* fixed: tests can hold keys that collide on purpose */
    int failed = 0, skipped = 0, total = 0;
    for (int i = 0; i < files.len; i++) {
        if (has_test_fns(files.items[i])) {
            int n = 0, f = run_test_fns(files.items[i], filter, native, &n);
            if (f >= 0) {
                failed += f;
                total += n;
                free(files.items[i]);
                continue;
            }
        }
        if (filter && !strstr(base_name(files.items[i]), filter)) {
            free(files.items[i]);
            continue;
        }
        total++;
        char *got = NULL, *want = NULL;
        bool skip = false;
        char *fail = run_one_test(files.items[i], &got, &want, native, &skip);
        if (skip) {
            skipped++;
            printf("skip  %s\n", base_name(files.items[i]));
        } else if (fail) {
            failed++;
            printf("FAIL  %s: %s\n", base_name(files.items[i]), fail);
            if (want) show_text("expected", want);
            if (got) show_text(want ? "got" : "details", got);
        } else {
            printf("ok    %s\n", base_name(files.items[i]));
        }
        fflush(stdout);
        free(fail);
        free(got);
        free(want);
        free(files.items[i]);
    }
    if (skipped) printf("\n%d/%d tests passed, %d skipped (not supported by the native backend yet)\n", total - failed - skipped, total - skipped, skipped);
    else printf("\n%d/%d tests passed\n", total - failed, total);
    vec_free(&files);
    return failed ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static void usage(FILE *out) {
    fputs("Messer " MESSER_VERSION " - write like Python, run like C\n"
          "\n"
          "usage:\n"
          "  messer run <file.msr> [--release] [--native] [args...]\n"
          "                                     compile and run a program\n"
          "  messer build <file.msr> [options]  compile to an executable\n"
          "      -o <path>      output file (default: next to the source)\n"
          "      --release      optimize; integer overflow is not checked\n"
          "      --emit-c       keep the generated C code (<output>.c)\n"
          "      --native       generate x86-64 assembly instead of C (needs NASM;\n"
          "                     Windows, Linux and Intel Macs)\n"
          "      --emit-asm     with --native: keep the assembly (<output>.asm)\n"
          "      --explain      report memory and performance decisions\n"
          "  messer explain <file.msr>          only the --explain report\n"
          "  messer check <file.msr>            report errors without compiling\n"
           "  messer check <file.msr> --dump     the checked tree, with each expression's type\n"
          "  messer ide <file.msr> [--stdin]    names, types and docs as JSON (for editors; --stdin: unsaved text)\n"
          "  messer audit <file.msr> [--all]    security report: shell commands built from data, unsafe, extern, secrets\n"
          "  messer fmt [files | dirs] [--check | --stdout]\n"
          "                                     one layout for the code (no files: the whole project)\n"
          "  messer new <name>                  make a project: messer.toml, main.msr, a module, a test\n"
          "  messer init                        make this folder a project (messer.toml)\n"
          "  messer add <git url> [name] [--tag T | --branch B | --rev R]\n"
          "                                     use a package (fetched into .messer/packages, pinned in messer.lock)\n"
          "  messer remove <name>               stop using a package\n"
          "  messer install                     fetch the packages messer.lock names\n"
          "  messer update [name]               move packages to their newest commit\n"
          "  messer run / build                 in a project: its main file\n"
          "  messer test [dir | file] [filter] [--native]\n"
          "                                     run the test_ functions of test files (each on its own),\n"
          "                                     and programs with # expect: comments; no dir: the test\n"
          "                                     files (test_*.msr, *_test.msr) under this folder\n"
          "  messer lex <file.msr>              show tokens\n"
          "  messer parse <file.msr>            show the syntax tree\n"
          "  messer version\n"
          "\n"
          "The C compiler is gcc; set MESSER_CC to use another (e.g. clang).\n",
          out);
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    find_lib_dir(argv[0]);
    if (argc < 2) {
        usage(stderr);
        return 1;
    }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) {
        usage(stdout);
        return 0;
    }
    if (!strcmp(cmd, "version") || !strcmp(cmd, "--version")) {
        puts("messer " MESSER_VERSION);
        return 0;
    }
    if (!strcmp(cmd, "fmt")) return fmt_cmd(argc - 2, argv + 2);
    if (!strcmp(cmd, "init")) return pkg_cmd_init("", false);
    if (!strcmp(cmd, "install")) return pkg_cmd_install();
    if (!strcmp(cmd, "update")) return pkg_cmd_update(argc > 2 ? argv[2] : NULL);
    if (!strcmp(cmd, "new")) {
        if (argc < 3) {
            fprintf(stderr, "messer: new what? messer new <name>\n");
            return 1;
        }
        return pkg_cmd_new(argv[2]);
    }
    if (!strcmp(cmd, "add")) return pkg_cmd_add(argc - 2, argv + 2);
    if (!strcmp(cmd, "remove")) {
        if (argc < 3) {
            fprintf(stderr, "messer: remove which package? messer remove <name>\n");
            return 1;
        }
        return pkg_cmd_remove(argv[2]);
    }
    char *project_main = NULL; /* messer run / build in a project, with no file */
    if ((!strcmp(cmd, "run") || !strcmp(cmd, "build")) && (argc < 3 || argv[2][0] == '-')) {
        project_main = pkg_default_main();
        if (!project_main) return 1;
        char **nargv = xmalloc(sizeof(char *) * (size_t)(argc + 2));
        nargv[0] = argv[0];
        nargv[1] = argv[1];
        nargv[2] = project_main;
        for (int i = 2; i < argc; i++) nargv[i + 1] = argv[i];
        nargv[argc + 1] = NULL;
        argv = nargv;
        argc++;
    }
    if (!strcmp(cmd, "test")) {
        bool native = false;
        const char *target = NULL, *filter = NULL;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--native")) native = true;
            else if (!target) target = argv[i];
            else filter = argv[i];
        }
        return cmd_test(target, filter, native);
    }
    if (argc < 3) {
        fprintf(stderr, "messer: '%s' needs a file (try 'messer help')\n", cmd);
        return 1;
    }
    if (!strcmp(cmd, "lex")) return cmd_lex(argv[2]);
    if (!strcmp(cmd, "parse")) return cmd_parse(argv[2], false, false);
    if (!strcmp(cmd, "check")) { /* --dump before or after the file */
        bool first = argc > 3 && !strcmp(argv[2], "--dump");
        return cmd_parse(first ? argv[3] : argv[2], true, first || (argc > 3 && !strcmp(argv[3], "--dump")));
    }
    if (!strcmp(cmd, "ide")) return cmd_ide(argv[2], argc > 3 && !strcmp(argv[3], "--stdin"));
    if (!strcmp(cmd, "audit")) {
        bool all = false, release = false;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "--all")) all = true;
            else if (!strcmp(argv[i], "--release")) release = true;
        }
        return cmd_audit(argv[2], all, release);
    }
    if (!strcmp(cmd, "emit-c")) { /* the generated C on stdout, no C compiler run (the compiler in Messer is compared with it) */
        bool release = false, native = false; /* --release / --native (the assembly) before or after the file */
        const char *file = NULL;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--release")) release = true;
            else if (!strcmp(argv[i], "--native")) native = true;
            else if (!file) file = argv[i];
        }
        if (!file) {
            fprintf(stderr, "usage: messer emit-c <file.msr> [--release] [--native]\n");
            return 2;
        }
        CompileOpts co = {release, stderr, NULL, native, NULL, NULL};
        char *c = compile_to_c(file, &co);
        if (c) fputs(c, stdout);
        int rc = c ? 0 : 1;
        free(c);
        return rc;
    }
    if (!strcmp(cmd, "explain")) { /* the report alone: no C compiler needed */
        StrBuf report = {0};
        CompileOpts co = {argc > 3 && !strcmp(argv[3], "--release"), stderr, &report, false, NULL, NULL};
        char *c = compile_to_c(argv[2], &co);
        if (c) fputs(sb_cstr(&report), stdout);
        sb_free(&report);
        int rc = c ? 0 : 1;
        free(c);
        return rc;
    }

    if (!strcmp(cmd, "build") || !strcmp(cmd, "run")) {
        bool run = !strcmp(cmd, "run");
        BuildArgs a = {0};
        a.input = argv[2];
        int i = 3;
        if (run) {
            for (; i < argc && (!strcmp(argv[i], "--release") || !strcmp(argv[i], "--native")); i++) {
                if (!strcmp(argv[i], "--release")) a.release = true;
                else a.native = true;
            }
            if (i < argc && !strcmp(argv[i], "--")) i++;
            a.run_args = (const char *const *)argv + i;
            a.run_argc = argc - i;
        } else {
            for (; i < argc; i++) {
                if (!strcmp(argv[i], "--release")) a.release = true;
                else if (!strcmp(argv[i], "--emit-c") || !strcmp(argv[i], "--emit-asm")) a.emit_c = true;
                else if (!strcmp(argv[i], "--native")) a.native = true;
                else if (!strcmp(argv[i], "--explain")) a.explain = true;
                else if (!strcmp(argv[i], "-o") && i + 1 < argc) a.output = argv[++i];
                else {
                    fprintf(stderr, "messer: unknown option '%s'\n", argv[i]);
                    return 1;
                }
            }
        }
        return cmd_build(&a, run);
    }

    fprintf(stderr, "messer: unknown command '%s' (try 'messer help')\n", cmd);
    return 1;
}
