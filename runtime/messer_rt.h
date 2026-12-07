/*
 * Messer runtime. The compiler embeds this file at the top of every
 * generated C program, so compiled Messer programs depend on nothing but a
 * C compiler and the C standard library.
 *
 * Contents: panics, reference-counted text (txt), a text builder used by
 * print and string interpolation, checked integer arithmetic, conversions.
 */

#ifdef _WIN32
#define _CRT_RAND_S /* rand_s: the operating system's random numbers */
#endif
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wctype.h>
#ifdef __wasi__
#include <unistd.h> /* getentropy */
/* What WASI preview 1 lacks (starting programs, a terminal's keys and size)
   Messer's runner (runtime/messer_wasi.mjs) gives through one imported
   function, messer.sys. Only a program that uses them imports it, and such a
   program runs under that runner only. The same numbers are in the runner. */
__attribute__((import_module("messer"), import_name("sys"))) int32_t msr_ws_host(int32_t op, int32_t a, const void *in, int32_t inlen,
                                                                                    void *out, int32_t outcap);
enum { MSR_WS_RUN = 1, MSR_WS_TAKE, MSR_WS_KEY, MSR_WS_TERM };
#endif

#ifndef MSR_OVERFLOW_CHECKS
#define MSR_OVERFLOW_CHECKS 1
#endif
#ifndef MSR_SOURCE_FILE
#define MSR_SOURCE_FILE "<program>"
#endif

/* The integer helpers are shared by signed and unsigned types, so some
   "x < 0" checks are always false for unsigned ones. That's intended. */
#pragma GCC diagnostic ignored "-Wtype-limits"

#define MSR_FN static inline __attribute__((unused))
#define MSR_NORETURN __attribute__((noreturn, cold))

#ifdef _WIN32
__declspec(dllimport) int __stdcall SetConsoleOutputCP(unsigned int);
#endif

static int64_t msr_live_bufs; /* live text buffers, for the leak check */
static bool msr_panicked;     /* a panic ended a thread only (msr_net_panic_guard): what it held is gone for good */

/* Threads (MSR_THREADS: the compiler defines it for programs that spawn).
   Values are never changed while shared, so the only thing threads share is
   reference counts: those become atomic, and the runtime's own state
   (regions, the last error of a C call, the random generator) is per thread.
   Programs without spawn get the plain versions, at no cost.
   MSR_RC_DROP(x): give up one reference; true when it was the last one (the
   caller frees). A count of 1 means nobody else holds it, so no other
   thread can be changing it. */
#ifdef MSR_THREADS
/* Counts are atomic only while a second thread is running: msr_mt counts
   the started threads that haven't finished. It goes up before a thread
   starts (so the new thread and its starter both see it) and down as the
   thread's last step, after every count change it made; a thread that sees
   0 is the only one, and its plain changes can't race with anything. */
#ifndef MSR_MT_LINK
#define MSR_MT_LINK static /* the native runtime makes it visible to the generated code */
#endif
MSR_MT_LINK int msr_mt;
#define MSR_MT() __builtin_expect(__atomic_load_n(&msr_mt, __ATOMIC_ACQUIRE) != 0, 0)
#define MSR_TLS _Thread_local
#define MSR_RC_INC(x) (MSR_MT() ? (void)__atomic_add_fetch(&(x), 1, __ATOMIC_RELAXED) : (void)((x)++))
#define MSR_RC_ADD(x, n) (MSR_MT() ? (void)__atomic_add_fetch(&(x), (n), __ATOMIC_RELAXED) : (void)((x) += (n)))
#define MSR_RC_DROP(x) ((x) == 1 || (MSR_MT() ? __atomic_sub_fetch(&(x), 1, __ATOMIC_ACQ_REL) == 0 : ((x)--, 0)))
#define MSR_RC_DROPN(x, n) ((x) == (n) || (MSR_MT() ? __atomic_sub_fetch(&(x), (n), __ATOMIC_ACQ_REL) == 0 : ((x) -= (n), 0)))
#define MSR_LIVE(d) ((void)__atomic_add_fetch(&msr_live_bufs, (d), __ATOMIC_RELAXED))
#define MSR_SET_LAST(b, x) ((b)->rc == 1 ? ((b)->last = (x)) : (x)) /* a dict's lookup cache: only while unshared */
#else
#define MSR_TLS
#define MSR_RC_INC(x) ((void)((x)++))
#define MSR_RC_ADD(x, n) ((void)((x) += (n)))
#define MSR_RC_DROP(x) ((x) == 1 || ((x)--, 0))
#define MSR_RC_DROPN(x, n) ((x) == (n) || ((x) -= (n), 0))
#define MSR_LIVE(d) ((void)(msr_live_bufs += (d)))
#define MSR_SET_LAST(b, x) ((b)->last = (x))
#endif

/* Compiled with -DMSR_COUNT_RC, programs count the reference count changes
   they make and print the total at exit (for measuring the compiler). */
#ifdef MSR_COUNT_RC
static uint64_t msr_rc_ops, msr_frees;
#ifdef MSR_COUNT_RC_SITES
/* -DMSR_COUNT_RC_SITES too (build with -O0 -fno-inline -g): each change is
   also recorded by the address it was called from (and its caller's), and the
   busiest sites are printed at exit as "count function address caller" (addr2line turns the address
   into a line of the generated C). */
static struct { void *at; const char *fn; uint64_t n; void *up; } msr_rc_sites[8192];
static void msr_rc_site(void *at, void *up, const char *fn) {
    msr_rc_ops++;
    size_t h = ((uintptr_t)at >> 2) * 0x9E3779B97F4A7C15ull >> 51;
    while (msr_rc_sites[h].at && (msr_rc_sites[h].at != at || msr_rc_sites[h].fn != fn)) h = (h + 1) & 8191;
    msr_rc_sites[h].at = at;
    msr_rc_sites[h].up = up;
    msr_rc_sites[h].fn = fn;
    msr_rc_sites[h].n++;
}
static int msr_rc_site_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)((const char *)a + 16), y = *(const uint64_t *)((const char *)b + 16);
    return x < y ? 1 : x > y ? -1 : 0;
}
static void msr_rc_sites_print(void) {
    qsort(msr_rc_sites, 8192, sizeof msr_rc_sites[0], msr_rc_site_cmp);
    for (int i = 0; i < 40 && msr_rc_sites[i].n; i++)
        fprintf(stderr, "site %llu %s %p %p\n", (unsigned long long)msr_rc_sites[i].n, msr_rc_sites[i].fn, msr_rc_sites[i].at, msr_rc_sites[i].up);
}
#define MSR_RC_TICK() msr_rc_site(__builtin_return_address(0), __builtin_return_address(1), __func__)
#else
#define MSR_RC_TICK() (msr_rc_ops++)
#endif
#define MSR_FREE_TICK() (msr_frees++) /* a release that frees a value nobody else holds: not counting */
#else
#define MSR_RC_TICK() ((void)0)
#define MSR_FREE_TICK() ((void)0)
#endif

/* ------------------------------------------------------------------ */
/* Panics                                                              */
/* ------------------------------------------------------------------ */

/* A thread that serves one connection of a server (http, websocket) can
   ask that a panic end only that thread: msr_net_panic_guard(handle) arms it,
   and a panic then answers 500 on the connection (or just closes it),
   reports itself as usual and jumps back to the start of the thread, which
   ends. What the thread held is not released: a panic is still a bug. */
#ifdef MSR_THREADS
/* clang has no __builtin_setjmp for arm64 (macOS): the C library's there. */
#if defined(__wasi__) && defined(MSR_WASM_SJLJ) /* WebAssembly: wasi-libc's, on exception handling (-mllvm -wasm-enable-sjlj) */
#include <setjmp.h>
typedef jmp_buf msr_jmp_buf;
#define MSR_SETJMP(b) setjmp(b)
#define MSR_LONGJMP(b) longjmp(b, 1)
#elif defined(__wasi__) /* a C library without setjmp: a panic ends the whole program */
typedef int msr_jmp_buf;
#define MSR_SETJMP(b) 0
#define MSR_LONGJMP(b) __builtin_trap()
#elif defined(__clang__) && defined(__aarch64__)
#include <setjmp.h>
typedef jmp_buf msr_jmp_buf;
#define MSR_SETJMP(b) _setjmp(b)
#define MSR_LONGJMP(b) _longjmp(b, 1)
#else
typedef void *msr_jmp_buf[5];
#define MSR_SETJMP(b) __builtin_setjmp(b)
#define MSR_LONGJMP(b) __builtin_longjmp(b, 1)
#endif
static MSR_TLS msr_jmp_buf *msr_guard_jb; /* the thread's start (msr_task_main) */
static MSR_TLS int64_t msr_guard_conn;  /* the connection, 0: not armed */
static MSR_TLS bool msr_guard_answer;   /* a 500 first (no: just close it) */
static void (*msr_guard_end)(int64_t conn, bool answer);
#endif
/* Stack traces. Unless built with --release, every Messer function puts a
   frame in its own stack memory as it starts: the frame it was called from,
   its name and file, and the line it's at (set before each statement). The
   innermost is in the thread's error block (or the native runtime's); a
   panic walks them: where it happened, then each call that led there. */
typedef struct msr_fninfo {
    const char *name, *file;
} msr_fninfo;
typedef struct msr_frame {
    struct msr_frame *up;
    const msr_fninfo *fn;
    int64_t line;
} msr_frame;
static void msr_print_trace(int line);

static void msr_panicf(int line, const char *fmt, ...) MSR_NORETURN __attribute__((unused, format(printf, 2, 3)));
static void msr_panicf(int line, const char *fmt, ...) {
    va_list ap;
    fflush(stdout);
    fputs("panic: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputs("\n", stderr);
    msr_print_trace(line);
#if defined(MSR_THREADS) && (!defined(__wasi__) || defined(MSR_WASM_SJLJ))
    if (msr_guard_jb && msr_guard_conn && msr_guard_end) {
        fputs(msr_guard_answer ? "  (in a request: it got a 500; the server goes on)\n" : "  (in a connection: it was closed; the server goes on)\n", stderr);
        fflush(stderr);
        int64_t conn = msr_guard_conn;
        msr_guard_conn = 0;
        msr_panicked = true;
        msr_guard_end(conn, msr_guard_answer);
        MSR_LONGJMP(*msr_guard_jb);
    }
#endif
    exit(101);
}

static void msr_panic(const char *msg, int line) MSR_NORETURN __attribute__((unused));
static void msr_panic(const char *msg, int line) { msr_panicf(line, "%s", msg); }

/* ---- memory ----
   Every allocation has a 16-byte header. Inside with arena: blocks,
   allocations come from a region (a bump allocator): msr_free does nothing
   for them, and msr_region_end releases the whole region at once.
   Small heap blocks (up to 512 bytes, header included) come in classes of
   16-byte steps; a freed one goes on its class's list and the next
   allocation of that class takes it back, without malloc or free. The lists
   are only touched while no other thread runs (a pooled block is still a
   malloc block, so freeing it with free() is always right); each keeps at
   most MSR_POOL_MAX bytes. While other threads run, each thread uses lists
   of its own (a block may be freed by another thread than the one that made
   it: it simply joins that thread's list); a thread empties its lists when
   it finishes. */

typedef struct {
    uint64_t size;
    uint64_t in_region; /* 0: malloc, 1: a region, 2 + k: a pooled block of class k */
} msr_hdr;

#define MSR_POOL_CLASSES 32               /* 16, 32, ... 512 bytes */
#define MSR_POOL_MAX ((size_t)4 << 20)    /* bytes a class keeps for reuse */
typedef struct {
    void *head;
    size_t bytes;
} msr_pool_list;
static msr_pool_list msr_pool[MSR_POOL_CLASSES];
#ifdef MSR_THREADS
static MSR_TLS msr_pool_list msr_tpool[MSR_POOL_CLASSES];
#define MSR_POOL() (MSR_MT() ? msr_tpool : msr_pool) /* the shared lists belong to the only thread running */
static void msr_pool_drain(void) {
    for (int k = 0; k < MSR_POOL_CLASSES; k++) {
        for (void *b = msr_tpool[k].head; b;) {
            void *next = *(void **)b;
            free(b);
            b = next;
        }
        msr_tpool[k].head = NULL;
        msr_tpool[k].bytes = 0;
    }
}
#else
#define MSR_POOL() msr_pool
#endif

typedef struct msr_chunk {
    struct msr_chunk *next;
    size_t used, cap;
    _Alignas(16) char data[];
} msr_chunk;

typedef struct msr_region {
    msr_chunk *chunks;
    struct msr_region *outer;
    size_t used;   /* bytes handed out so far */
    size_t budget; /* 0: unlimited (with arena); otherwise past this, use the heap */
} msr_region;

#define MSR_CHUNK 65536

static MSR_TLS msr_region *msr_region_top;
static MSR_TLS msr_chunk *msr_chunk_pool;   /* finished regions keep their chunks for the next one */
static MSR_TLS int msr_chunk_pool_n;
static MSR_TLS msr_region *msr_region_pool;
#ifdef MSR_THREADS
/* regions open in any thread: while none is, an allocation doesn't look up
   this thread's region (a thread-local read costs a call with this compiler) */
static int64_t msr_regions_open;
#define MSR_REGION_TOP() (__atomic_load_n(&msr_regions_open, __ATOMIC_RELAXED) ? msr_region_top : NULL)
#define MSR_REGIONS(d) ((void)__atomic_add_fetch(&msr_regions_open, (d), __ATOMIC_RELAXED))
#else
#define MSR_REGION_TOP() msr_region_top
#define MSR_REGIONS(d) ((void)0)
#endif

/* Big heap blocks (MSR_BIG bytes and up) start at staggered places within a
   4 KB page. Equal-sized blocks made one after another (lists grown to the
   same capacity) otherwise sit a near multiple of 4 KB apart, and a loop
   reading a[i] and b[i] while writing c[i] then stalls: the processor matches
   loads against earlier stores by their low 12 address bits only. Each block
   gets the next of 64 cache-line offsets (in steps of 39 lines, so blocks
   made in a row land far apart within the page); the pad
   before its header (at most 4 KB, so under 7% of the block) is kept in
   in_region as MSR_BIG_TAG + pad. */
#define MSR_BIG ((size_t)60 << 10)
#define MSR_BIG_TAG ((uint64_t)1 << 32)
static uint32_t msr_big_color;
static void *msr_alloc_big(size_t n) {
    char *base = malloc(4096 + sizeof(msr_hdr) + n);
    if (!base) msr_panic("out of memory", 0);
    uintptr_t want = (uintptr_t)((__atomic_fetch_add(&msr_big_color, 39, __ATOMIC_RELAXED) & 63) * 64);
    size_t pad = (size_t)((want - ((uintptr_t)base + sizeof(msr_hdr))) & 4095);
    msr_hdr *h = (msr_hdr *)(base + pad);
    h->size = n;
    h->in_region = MSR_BIG_TAG + pad;
    return h + 1;
}

static void *msr_alloc(size_t n) {
    msr_region *r = MSR_REGION_TOP();
    if (r) {
        size_t need = (sizeof(msr_hdr) + n + 15) & ~(size_t)15;
        if (!r->budget || r->used + need <= r->budget) {
            msr_chunk *c = r->chunks;
            if (!c || c->used + need > c->cap) {
                if (need <= MSR_CHUNK && msr_chunk_pool) {
                    c = msr_chunk_pool;
                    msr_chunk_pool = c->next;
                    msr_chunk_pool_n--;
                } else {
                    size_t cap = need > MSR_CHUNK ? need : MSR_CHUNK;
                    c = malloc(sizeof(msr_chunk) + cap);
                    if (!c) msr_panic("out of memory", 0);
                    c->cap = cap;
                }
                c->next = r->chunks;
                c->used = 0;
                r->chunks = c;
            }
            msr_hdr *h = (msr_hdr *)(c->data + c->used);
            c->used += need;
            r->used += need;
            h->size = n;
            h->in_region = 1;
            return h + 1;
        }
    }
    size_t need = (sizeof(msr_hdr) + n + 15) & ~(size_t)15;
    msr_hdr *h;
    if (need <= 16 * MSR_POOL_CLASSES) {
        size_t k = need / 16 - 1;
        msr_pool_list *pl = &MSR_POOL()[k];
        if (pl->head) {
            h = pl->head;
            pl->head = *(void **)h;
            pl->bytes -= need;
        } else {
            h = malloc(need);
            if (!h) msr_panic("out of memory", 0);
        }
        h->size = n;
        h->in_region = 2 + k;
        return h + 1;
    }
    if (n >= MSR_BIG) return msr_alloc_big(n);
    h = malloc(sizeof(msr_hdr) + n);
    if (!h) msr_panic("out of memory", 0);
    h->size = n;
    h->in_region = 0;
    return h + 1;
}
MSR_FN void msr_free(void *p) {
    if (!p) return;
    msr_hdr *h = (msr_hdr *)p - 1;
    if (h->in_region == 1) return;
    if (h->in_region >= MSR_BIG_TAG) {
        free((char *)h - (h->in_region - MSR_BIG_TAG));
        return;
    }
    if (h->in_region >= 2) {
        size_t k = (size_t)h->in_region - 2, need = 16 * (k + 1);
        msr_pool_list *pl = &MSR_POOL()[k];
        if (pl->bytes + need <= MSR_POOL_MAX) {
            *(void **)h = pl->head;
            pl->head = h;
            pl->bytes += need;
            return;
        }
    }
    free(h);
}

MSR_FN void *msr_realloc(void *p, size_t n) {
    if (!p) return msr_alloc(n);
    msr_hdr *h = (msr_hdr *)p - 1;
    if (h->in_region >= MSR_BIG_TAG) { /* keeps its place within its 4 KB page */
        size_t pad = (size_t)(h->in_region - MSR_BIG_TAG);
        char *base = realloc((char *)h - pad, pad + sizeof(msr_hdr) + n);
        if (!base) msr_panic("out of memory", 0);
        h = (msr_hdr *)(base + pad);
        h->size = n;
        return h + 1;
    }
    if (!h->in_region && n < MSR_BIG) { /* heap memory stays on the heap */
        h = realloc(h, sizeof(msr_hdr) + n);
        if (!h) msr_panic("out of memory", 0);
        h->size = n;
        return h + 1;
    }
    if (h->in_region >= 2 && sizeof(msr_hdr) + n <= 16 * (h->in_region - 1)) { /* still fits its class */
        h->size = n;
        return p;
    }
    void *q = msr_alloc(n); /* region memory or an outgrown class: move to a bigger piece */
    memcpy(q, p, h->size < n ? h->size : n);
    msr_free(p);
    return q;
}

/* budget 0: everything until the end of the block (with arena). Otherwise
   (regions the compiler adds to loops) only the first `budget` bytes, so a
   long iteration can't pile up memory: the rest is freed as usual. */
MSR_FN void msr_region_begin_budget(size_t budget) {
    msr_region *r = msr_region_pool;
    if (r) msr_region_pool = r->outer;
    else if (!(r = malloc(sizeof(msr_region)))) msr_panic("out of memory", 0);
    r->chunks = NULL;
    r->used = 0;
    r->budget = budget;
    r->outer = msr_region_top;
    msr_region_top = r;
    MSR_REGIONS(1);
}

MSR_FN void msr_region_begin(void) { msr_region_begin_budget(0); }

MSR_FN void msr_region_end(void) {
    msr_region *r = msr_region_top;
    for (msr_chunk *c = r->chunks; c;) {
        msr_chunk *next = c->next;
        if (c->cap == MSR_CHUNK && msr_chunk_pool_n < 16) { /* keep it for the next region */
            c->next = msr_chunk_pool;
            msr_chunk_pool = c;
            msr_chunk_pool_n++;
        } else {
            free(c); /* chunks come from malloc, not msr_alloc */
        }
        c = next;
    }
    msr_region_top = r->outer;
    MSR_REGIONS(-1);
    r->outer = msr_region_pool;
    msr_region_pool = r;
}
/* Raw memory for unsafe blocks: alloc[T](n) / free(p). Plain zeroed C
   memory, outside regions and reference counting: the program frees it. */
MSR_FN void *msr_raw_alloc(int64_t n, size_t size, int line) {
    if (n < 0) msr_panicf(line, "alloc of %lld items: the count can't be negative", (long long)n);
    void *p = calloc(n ? (size_t)n : 1, size);
    if (!p) msr_panic("out of memory", line);
    return p;
}

MSR_FN void msr_raw_free(void *p) { free(p); }

/* ------------------------------------------------------------------ */
/* txt: immutable UTF-8 text, shared through reference counting        */
/* ------------------------------------------------------------------ */

typedef struct msr_strbuf {
    int64_t rc;
    int64_t len;   /* bytes of text in data */
    int64_t ascii; /* -1: not known yet, 0: has non-ASCII bytes, 1: all ASCII (then characters = bytes) */
    char data[];
} msr_strbuf;

/* A txt is a view (ptr, len) into either a literal or a reference-counted
   buffer; views can share a buffer (e.g. trim()). 16 bytes: back is how far
   ptr is past the start of its buffer (0: no buffer, a literal or stack
   text), so the buffer is ptr - back. All zero is the empty text. Texts are
   limited to 2 GB. */
typedef struct {
    const char *ptr;
    int32_t len;
    uint32_t back;
} msr_txt;

#define MSR_TXT_BUF(s) ((s).back ? (msr_strbuf *)((s).ptr - (s).back) : (msr_strbuf *)NULL)
#define MSR_LIT(s, n) ((msr_txt){(s), (int32_t)(n), 0})
#define MSR_TXT_MAX 0x7fffffffLL
static inline __attribute__((unused)) msr_txt msr_txt_make(const char *p, int64_t n, const msr_strbuf *b) {
    if (n > MSR_TXT_MAX) msr_panic("text longer than 2 GB", 0);
    msr_txt t = {p, (int32_t)n, b ? (uint32_t)(p - (const char *)b) : 0};
    return t;
}

/* The C backend's failures: a function that can fail (T!) returns T and,
   when it fails, puts the error here; the caller checks the flag right after
   the call. One block per thread: a global without threads; with threads on
   Windows a block of each thread's own, found through a TLS slot read
   straight from the thread's TEB (gs:[0x1480 + 8 * slot]: two loads, where
   this compiler's thread-locals cost a call); elsewhere a __thread block.
   (The native backend has its own, set up by its runtime.) */
typedef struct {
    int64_t failing;
    msr_txt err;
    msr_frame *top; /* the innermost function's frame (stack traces) */
} msr_errblk;
#if !defined(MSR_THREADS) || defined(MSR_THREAD_INIT)
static msr_errblk msr_eb;
#define MSR_EB() (&msr_eb)
#define MSR_EB_INIT() ((void)0)
#elif defined(_WIN32)
__declspec(dllimport) unsigned long __stdcall TlsAlloc(void);
__declspec(dllimport) int __stdcall TlsSetValue(unsigned long, void *);
static MSR_TLS msr_errblk msr_eb_own;
static uintptr_t msr_eb_at; /* 0x1480 + 8 * the slot */
static inline msr_errblk *msr_eb_get(void) {
    msr_errblk *b;
    __asm__("movq %%gs:(%1), %0" : "=r"(b) : "r"(msr_eb_at));
    return b;
}
#define MSR_EB() msr_eb_get()
static void msr_eb_thread_init(void) { TlsSetValue((unsigned long)((msr_eb_at - 0x1480) / 8), &msr_eb_own); }
static void msr_eb_init(void) {
    unsigned long slot = TlsAlloc();
    if (slot >= 64) {
        fputs("panic: too many thread-local slots in use\n", stderr);
        exit(101);
    }
    msr_eb_at = 0x1480 + 8 * (uintptr_t)slot;
    msr_eb_thread_init();
}
#define MSR_EB_INIT() msr_eb_init()
#define MSR_THREAD_INIT() msr_eb_thread_init()
#else
static __thread msr_errblk msr_eb_own;
#define MSR_EB() (&msr_eb_own)
#define MSR_EB_INIT() ((void)0)
#endif
#define MSR_FAILING() __builtin_expect(MSR_EB()->failing != 0, 0)
static inline void msr_fail(msr_txt e) {
    msr_errblk *b = MSR_EB();
    b->err = e;
    b->failing = 1;
}
static inline msr_txt msr_take_err(void) {
    msr_errblk *b = MSR_EB();
    b->failing = 0;
    return b->err;
}

/* The frames of a stack trace (see msr_frame). The C backend links them
   through its error block; the native runtime brings its own top. */
#ifndef MSR_TRACE_TOP
#define MSR_TRACE_TOP() (MSR_EB()->top)
static inline void msr_frame_pop(msr_frame *f) { MSR_EB()->top = f->up; }
/* first in a function: its frame, unlinked again however the function ends */
#define MSR_FRAME(info) \
    msr_frame msr_fr __attribute__((cleanup(msr_frame_pop))) = {MSR_EB()->top, &(info), 0}; \
    MSR_EB()->top = &msr_fr
#endif
static bool msr_same_call(const msr_frame *a, const msr_frame *b) {
    return a->line == b->line && (a->fn == b->fn || (!strcmp(a->fn->name, b->fn->name) && !strcmp(a->fn->file, b->fn->file)));
}
static void msr_trace_line(const char *how, const msr_frame *f, int64_t line) {
    fprintf(stderr, "  %s %s:%lld in %s\n", how, f->fn->file, (long long)line, f->fn->name);
}
/* where a panic happened (line: 0 when the runtime has no line to give, the
   frame's own then), and the calls that led there: a call repeated in place
   (recursion) is shown once with a count, and very long chains are cut */
static void msr_print_trace(int line) {
    msr_frame *f = MSR_TRACE_TOP();
    if (!f) { /* --release, or before the program started */
        if (line > 0) fprintf(stderr, "  at %s:%d\n", MSR_SOURCE_FILE, line);
        return;
    }
    msr_trace_line("at", f, line > 0 ? line : f->line);
    long shown = 0, hidden = 0;
    for (msr_frame *c = f->up; c;) {
        msr_frame *n = c->up;
        long same = 0;
        while (n && msr_same_call(n, c)) {
            same++;
            n = n->up;
        }
        if (shown < 30 || !n) {
            if (hidden) fprintf(stderr, "  ... %ld more calls\n", hidden);
            hidden = 0;
            msr_trace_line("called from", c, c->line);
            if (same) fprintf(stderr, "  ... the same call %ld more time%s\n", same, same == 1 ? "" : "s");
            shown++;
        } else hidden += 1 + same;
        c = n;
    }
    fflush(stderr);
}

MSR_FN void msr_txt_retain(msr_txt s) {
    if (s.back) { MSR_RC_TICK(); MSR_RC_INC(MSR_TXT_BUF(s)->rc); }
}

MSR_FN void msr_txt_release(msr_txt s) {
    if (!s.back) return;
    msr_strbuf *sbuf = MSR_TXT_BUF(s);
    if (!MSR_RC_DROP(sbuf->rc)) { /* shared: one holder fewer */
        MSR_RC_TICK();
        return;
    }
    MSR_FREE_TICK();
    msr_free(sbuf);
    MSR_LIVE(-1);
}

/* New buffer of `len` bytes (plus NUL); write the bytes through *out. */
MSR_FN msr_txt msr_txt_new(int64_t len, char **out) {
    msr_strbuf *b = msr_alloc(sizeof(msr_strbuf) + (size_t)len + 1);
    b->rc = 1;
    b->len = len;
    b->ascii = -1;
    b->data[len] = '\0';
    MSR_LIVE(1);
    *out = b->data;
    msr_txt t = msr_txt_make(b->data, len, b);
    return t;
}

/* Retain / release n texts in a row (a list's items): pieces of the same
   text (text.split's) sit next to each other, so each run of them changes
   its buffer's count once. */
MSR_FN void msr_txt_retain_n(const msr_txt *v, int64_t n) {
    for (int64_t i = 0; i < n;) {
        msr_strbuf *b = MSR_TXT_BUF(v[i]);
        int64_t j = i + 1;
        while (j < n && MSR_TXT_BUF(v[j]) == b) j++;
        if (b) {
            MSR_RC_TICK();
            MSR_RC_ADD(b->rc, j - i);
        }
        i = j;
    }
}
MSR_FN void msr_txt_release_n(const msr_txt *v, int64_t n) {
    for (int64_t i = 0; i < n;) {
        msr_strbuf *b = MSR_TXT_BUF(v[i]);
        int64_t j = i + 1;
        while (j < n && MSR_TXT_BUF(v[j]) == b) j++;
        if (b) {
            if (MSR_RC_DROPN(b->rc, j - i)) {
                MSR_FREE_TICK();
                msr_free(b);
                MSR_LIVE(-1);
            } else {
                MSR_RC_TICK();
            }
        }
        i = j;
    }
}

/* An error nobody handled reached the top of the program. */
static void msr_fail_exit(msr_txt err, int line) MSR_NORETURN __attribute__((unused));
static void msr_fail_exit(msr_txt err, int line) {
    (void)line;
    fflush(stdout);
    fprintf(stderr, "error: %.*s\n", (int)err.len, err.ptr);
    exit(1);
}

MSR_FN msr_txt msr_txt_concat(msr_txt a, msr_txt b) {
    if (a.len == 0) { msr_txt_retain(b); return b; }
    if (b.len == 0) { msr_txt_retain(a); return a; }
    char *p;
    msr_txt t = msr_txt_new(a.len + b.len, &p);
    memcpy(p, a.ptr, (size_t)a.len);
    memcpy(p + a.len, b.ptr, (size_t)b.len);
    return t;
}

/* s += b. When nobody else holds s's buffer it grows in place (doubling, so a
   loop of appends is linear); otherwise a new text is built, as usual. */
MSR_FN void msr_txt_append(msr_txt *s, msr_txt b) {
    if (b.len == 0) return;
    msr_strbuf *buf = MSR_TXT_BUF(*s);
    if (buf && buf->rc == 1 && s->ptr == buf->data && MSR_TXT_BUF(b) != buf) {
        msr_hdr *h = (msr_hdr *)buf - 1;
        int64_t cap = (int64_t)h->size - (int64_t)sizeof(msr_strbuf) - 1;
        int64_t need = s->len + b.len;
        if (need > cap) {
            int64_t nc = cap * 2 > need ? cap * 2 : need;
            if (nc < 16) nc = 16;
            buf = msr_realloc(buf, sizeof(msr_strbuf) + (size_t)nc + 1);
            s->ptr = buf->data;
            s->back = (uint32_t)offsetof(msr_strbuf, data);
        }
        memcpy(buf->data + s->len, b.ptr, (size_t)b.len);
        buf->data[need] = '\0';
        buf->len = need;
        if (buf->ascii == 1)
            for (int64_t i = 0; i < b.len; i++)
                if ((unsigned char)b.ptr[i] & 0x80) {
                    buf->ascii = 0;
                    break;
                }
        s->len = need;
        return;
    }
    msr_txt t = msr_txt_concat(*s, b);
    msr_txt_release(*s);
    *s = t;
}

/* always inlined: against a literal (op == "+"), the length is a constant and the compare a few instructions */
static inline __attribute__((always_inline, unused)) bool msr_txt_eq(msr_txt a, msr_txt b) {
    if (a.len != b.len) return false;
    if (a.ptr == b.ptr) return true;
    size_t n = (size_t)a.len;
    if (n <= 16) { /* short text (most dict keys): two overlapping loads, no call into the C library */
        if (n >= 8) {
            uint64_t x0, y0, x1, y1;
            memcpy(&x0, a.ptr, 8), memcpy(&y0, b.ptr, 8), memcpy(&x1, a.ptr + n - 8, 8), memcpy(&y1, b.ptr + n - 8, 8);
            return x0 == y0 && x1 == y1;
        }
        if (n >= 4) {
            uint32_t x0, y0, x1, y1;
            memcpy(&x0, a.ptr, 4), memcpy(&y0, b.ptr, 4), memcpy(&x1, a.ptr + n - 4, 4), memcpy(&y1, b.ptr + n - 4, 4);
            return x0 == y0 && x1 == y1;
        }
        return n == 0 || (a.ptr[0] == b.ptr[0] && a.ptr[n >> 1] == b.ptr[n >> 1] && a.ptr[n - 1] == b.ptr[n - 1]);
    }
    return memcmp(a.ptr, b.ptr, n) == 0;
}

/* Byte order of UTF-8 is code point order. */
MSR_FN int msr_txt_cmp(msr_txt a, msr_txt b) {
    int64_t n = a.len < b.len ? a.len : b.len;
    int c = n ? memcmp(a.ptr, b.ptr, (size_t)n) : 0;
    if (c) return c;
    return a.len < b.len ? -1 : a.len > b.len;
}

/* xs.sort(key=f): keys[i] = f(xs[i]), already computed. The keys are sorted
   (stable merge sort of positions) and the elements follow them; elements
   are moved as bytes, so no counts change. Key kinds: */
enum { MSR_KEY_I64, MSR_KEY_I32, MSR_KEY_I16, MSR_KEY_I8, MSR_KEY_U64, MSR_KEY_U32, MSR_KEY_U16, MSR_KEY_U8,
       MSR_KEY_F64, MSR_KEY_F32, MSR_KEY_BOOL, MSR_KEY_TXT };
MSR_FN int msr_key_cmp(const void *keys, int kk, int64_t i, int64_t j) {
#define MSR_KC(T) { T x = ((const T *)keys)[i], y = ((const T *)keys)[j]; return (x > y) - (x < y); }
    switch (kk) {
    case MSR_KEY_I64: MSR_KC(int64_t)
    case MSR_KEY_I32: MSR_KC(int32_t)
    case MSR_KEY_I16: MSR_KC(int16_t)
    case MSR_KEY_I8: MSR_KC(int8_t)
    case MSR_KEY_U64: MSR_KC(uint64_t)
    case MSR_KEY_U32: MSR_KC(uint32_t)
    case MSR_KEY_U16: MSR_KC(uint16_t)
    case MSR_KEY_U8: MSR_KC(uint8_t)
    case MSR_KEY_F64: MSR_KC(double)
    case MSR_KEY_F32: MSR_KC(float)
    case MSR_KEY_BOOL: MSR_KC(bool)
    default: return msr_txt_cmp(((const msr_txt *)keys)[i], ((const msr_txt *)keys)[j]);
    }
#undef MSR_KC
}
static __attribute__((unused)) void msr_sort_keyed(void *data, int64_t n, size_t esz, const void *keys, int kk, bool desc) {
    if (n < 2) return;
    int64_t *a = malloc((size_t)n * 2 * sizeof(int64_t)), *b = a ? a + n : NULL;
    char *moved = malloc((size_t)n * esz);
    if (!a || !moved) msr_panic("out of memory", 0);
    for (int64_t i = 0; i < n; i++) a[i] = i;
    for (int64_t lo = 0; lo < n; lo += 16) { /* short runs by insertion */
        int64_t hi = lo + 16 < n ? lo + 16 : n;
        for (int64_t i = lo + 1; i < hi; i++) {
            int64_t v = a[i], k = i;
            while (k > lo) {
                int c = msr_key_cmp(keys, kk, v, a[k - 1]);
                if (desc ? c <= 0 : c >= 0) break;
                a[k] = a[k - 1];
                k--;
            }
            a[k] = v;
        }
    }
    for (int64_t w = 16; w < n; w *= 2) { /* then merged, the left run winning ties */
        for (int64_t lo = 0; lo < n; lo += 2 * w) {
            int64_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            int64_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                int c = msr_key_cmp(keys, kk, a[j], a[i]);
                b[k++] = (desc ? c > 0 : c < 0) ? a[j++] : a[i++];
            }
            while (i < mid) b[k++] = a[i++];
            while (j < hi) b[k++] = a[j++];
        }
        int64_t *t = a;
        a = b;
        b = t;
    }
    for (int64_t i = 0; i < n; i++) memcpy(moved + (size_t)i * esz, (char *)data + (size_t)a[i] * esz, esz);
    memcpy(data, moved, (size_t)n * esz);
    free(a < b ? a : b);
    free(moved);
}

/* Characters are counted in code points, which in UTF-8 means walking the
   bytes. Most text is ASCII, where a character is a byte: each buffer finds
   that out once (ascii flag) and then lengths and positions are O(1). */
MSR_FN bool msr_bytes_ascii(const char *p, int64_t n) {
    unsigned char acc = 0;
    for (int64_t i = 0; i < n; i++) acc |= (unsigned char)p[i];
    return acc < 0x80;
}

MSR_FN bool msr_txt_ascii(msr_txt s) {
    msr_strbuf *sbuf = MSR_TXT_BUF(s);
    if (!sbuf) return msr_bytes_ascii(s.ptr, s.len); /* literals and their views */
    if (sbuf->ascii < 0) sbuf->ascii = msr_bytes_ascii(sbuf->data, sbuf->len);
    return sbuf->ascii == 1;
}

/* Characters in text that may not be valid UTF-8 (a txt holds any bytes):
   one rule everywhere, so len, for, [i], slices and ord always agree. A
   character is a byte that isn't a continuation byte (10xxxxxx), or a
   continuation byte with three before it or none, together with the (up to
   three) continuation bytes that follow it. For valid UTF-8 that's exactly
   its characters; each stray byte of broken text is a character of its own
   (ord gives 0xFFFD, the replacement character, for one that isn't valid). */
static inline int64_t msr_char_bytes(const char *p, int64_t n, int64_t i) {
    int64_t k = 1;
    while (k < 4 && i + k < n && ((unsigned char)p[i + k] & 0xC0) == 0x80) k++;
    return k;
}
/* the characters in p[0..n), p starting a character */
static int64_t msr_count_chars(const char *p, int64_t n) {
    int64_t c = 0, run = 3;
    for (int64_t i = 0; i < n; i++) {
        if (((unsigned char)p[i] & 0xC0) != 0x80 || run >= 3) {
            c++;
            run = 0;
        } else {
            run++;
        }
    }
    return c;
}

/* Number of characters (code points). */
MSR_FN int64_t msr_txt_len(msr_txt s) {
    if (msr_txt_ascii(s)) return s.len;
    return msr_count_chars(s.ptr, s.len);
}

static int64_t msr_find(msr_txt s, msr_txt sub, int64_t from) {
    if (sub.len == 0) return from;
    if (sub.len == 1) { /* one byte (a comma, a newline): no compare call per candidate */
        char c = sub.ptr[0];
        for (int64_t i = from; i < s.len; i++)
            if (s.ptr[i] == c) return i;
        return -1;
    }
    for (int64_t i = from; i + sub.len <= s.len; i++)
        if (s.ptr[i] == sub.ptr[0] && memcmp(s.ptr + i, sub.ptr, (size_t)sub.len) == 0) return i;
    return -1;
}

MSR_FN bool msr_txt_contains(msr_txt s, msr_txt sub) { return msr_find(s, sub, 0) >= 0; }
MSR_FN bool msr_txt_starts_with(msr_txt s, msr_txt p) {
    return p.len <= s.len && memcmp(s.ptr, p.ptr, (size_t)p.len) == 0;
}
MSR_FN bool msr_txt_ends_with(msr_txt s, msr_txt p) {
    return p.len <= s.len && memcmp(s.ptr + s.len - p.len, p.ptr, (size_t)p.len) == 0;
}

/* One character of s at i, case-mapped: its new code point (or -1: copy the
   bytes as they are) and how many bytes it took. Letters beyond ASCII (é, Ω,
   Я...) change like Python's; Hebrew has no case and stays. */
static int32_t msr_case_at(const unsigned char *s, int64_t len, int64_t i, int upper, int *n) {
    unsigned char c = s[i];
    *n = 1;
    if (c < 0x80) return upper ? (c >= 'a' && c <= 'z' ? c - 32 : c) : (c >= 'A' && c <= 'Z' ? c + 32 : c);
    int k = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (k == 1 || i + k > len) return -1;
    for (int j = 1; j < k; j++)
        if ((s[i + j] & 0xC0) != 0x80) return -1;
    *n = k;
    if (k == 4) return -1; /* beyond the BMP: no case pairs that matter */
    int32_t cp = k == 2 ? ((c & 0x1F) << 6) | (s[i + 1] & 0x3F)
                        : ((c & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
    int32_t m;
    if (cp < 0x100) { /* Latin-1 (é, ö, Ç...): by rule; Windows' tables skip this range in UTF-8 */
        if (upper) m = cp == 0xB5 ? 0x39C : cp == 0xFF ? 0x178 : (cp >= 0xE0 && cp != 0xF7) ? cp - 32 : cp;
        else m = (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) ? cp + 32 : cp;
    } else {
        m = (int32_t)(upper ? towupper((wint_t)cp) : towlower((wint_t)cp));
    }
    if (m == cp || m < 0x80 || m >= 0x10000 || (m >= 0xD800 && m < 0xE000)) return -1;
    return m;
}

static msr_txt msr_txt_map(msr_txt s, int upper) {
    if (s.len == 0) return s;
    const unsigned char *u = (const unsigned char *)s.ptr;
    int64_t out = 0;
    bool ascii = true;
    for (int64_t i = 0; i < s.len;) {
        int n;
        int32_t m = msr_case_at(u, s.len, i, upper, &n);
        if (u[i] >= 0x80) ascii = false;
        out += m < 0x80 ? n : m < 0x800 ? 2 : 3;
        i += n;
    }
    char *p;
    msr_txt t = msr_txt_new(out, &p);
    if (ascii) {
        for (int64_t i = 0; i < s.len; i++) {
            char c = s.ptr[i];
            if (upper && c >= 'a' && c <= 'z') c = (char)(c - 32);
            else if (!upper && c >= 'A' && c <= 'Z') c = (char)(c + 32);
            p[i] = c;
        }
        return t;
    }
    int64_t o = 0;
    for (int64_t i = 0; i < s.len;) {
        int n;
        int32_t m = msr_case_at(u, s.len, i, upper, &n);
        if (m < 0) {
            memcpy(p + o, s.ptr + i, (size_t)n);
            o += n;
        } else if (m < 0x80) {
            p[o++] = (char)m;
        } else if (m < 0x800) {
            p[o++] = (char)(0xC0 | (m >> 6));
            p[o++] = (char)(0x80 | (m & 0x3F));
        } else {
            p[o++] = (char)(0xE0 | (m >> 12));
            p[o++] = (char)(0x80 | ((m >> 6) & 0x3F));
            p[o++] = (char)(0x80 | (m & 0x3F));
        }
        i += n;
    }
    return t;
}
MSR_FN msr_txt msr_txt_upper(msr_txt s) { return msr_txt_map(s, 1); }
MSR_FN msr_txt msr_txt_lower(msr_txt s) { return msr_txt_map(s, 0); }

/* trim() shares the original buffer: no copy. */
MSR_FN msr_txt msr_txt_trim(msr_txt s) {
    int64_t a = 0, b = s.len;
    while (a < b && (s.ptr[a] == ' ' || s.ptr[a] == '\t' || s.ptr[a] == '\n' || s.ptr[a] == '\r')) a++;
    while (b > a && (s.ptr[b - 1] == ' ' || s.ptr[b - 1] == '\t' || s.ptr[b - 1] == '\n' || s.ptr[b - 1] == '\r')) b--;
    msr_txt t = {s.ptr + a, (int32_t)(b - a), s.back ? s.back + (uint32_t)a : 0};
    msr_txt_retain(t);
    return t;
}

MSR_FN msr_txt msr_txt_replace(msr_txt s, msr_txt old, msr_txt with) {
    if (old.len == 0 || msr_find(s, old, 0) < 0) {
        msr_txt_retain(s);
        return s;
    }
    int64_t count = 0;
    for (int64_t i = msr_find(s, old, 0); i >= 0; i = msr_find(s, old, i + old.len)) count++;
    int64_t len = s.len + count * (with.len - old.len);
    if (len == 0) return MSR_LIT("", 0);
    char *p;
    msr_txt t = msr_txt_new(len, &p);
    int64_t from = 0;
    for (int64_t i = msr_find(s, old, 0); i >= 0; i = msr_find(s, old, i + old.len)) {
        memcpy(p, s.ptr + from, (size_t)(i - from));
        p += i - from;
        memcpy(p, with.ptr, (size_t)with.len);
        p += with.len;
        from = i + old.len;
    }
    memcpy(p, s.ptr + from, (size_t)(s.len - from));
    return t;
}

MSR_FN msr_txt msr_txt_repeat(msr_txt s, int64_t n, int line) {
    if (n <= 0 || s.len == 0) return MSR_LIT("", 0);
    if (n > INT64_MAX / s.len) msr_panic("repeat() result is too large", line);
    char *p;
    msr_txt t = msr_txt_new(s.len * n, &p);
    size_t total = (size_t)(s.len * n), done = (size_t)s.len;
    if (s.len == 1) { /* one character: a fill */
        memset(p, s.ptr[0], total);
        return t;
    }
    memcpy(p, s.ptr, (size_t)s.len); /* then the filled part doubles: log n copies, not n */
    while (done < total) {
        size_t c = done < total - done ? done : total - done;
        memcpy(p + done, p, c);
        done += c;
    }
    return t;
}

/* A lambda's captured variables live in a reference-counted environment;
   function values are { fn, env } (env is NULL when nothing is captured). */
typedef struct msr_env {
    int64_t rc;
    void (*drop)(struct msr_env *);
} msr_env;
MSR_FN void msr_env_retain(msr_env *e) {
    if (e) { MSR_RC_TICK(); MSR_RC_INC(e->rc); }
}
MSR_FN void msr_env_release(msr_env *e) {
    if (!e) return;
    if (!MSR_RC_DROP(e->rc)) {
        MSR_RC_TICK();
        return;
    }
    MSR_FREE_TICK();
    e->drop(e);
}

/* Hashing for dict keys. */
/* ---- Hashing for dicts ----
   Keys are hashed with a secret seed chosen at random when the program
   starts, so nobody can prepare keys that collide in advance. If a dict
   still sees a very long probe while inserting (someone found collisions
   anyway), that dict switches to SipHash-1-3 with a random 128-bit key: a
   hash designed for exactly this. The seed never changes what a program
   prints (dicts iterate in insertion order). MESSER_HASH_SEED=<number> fixes
   it, for tests and reproducible debugging (like Python's PYTHONHASHSEED). */

static uint64_t msr_hash_seed, msr_sip_k0, msr_sip_k1;

/* With a good hash and a half-empty table, a probe this long practically
   never happens by chance; when it does, the dict switches to SipHash. */
#define MSR_PROBE_LIMIT 100

#if defined(__x86_64__)
#include <cpuid.h>
/* The CPU's own random number generator: no system call, no DLL to load. */
__attribute__((target("rdrnd"))) static bool msr_rdrand(uint64_t *out) {
    unsigned long long v;
    for (int tries = 0; tries < 16; tries++)
        if (__builtin_ia32_rdrand64_step(&v)) {
            *out = v;
            return true;
        }
    return false;
}
static bool msr_cpu_random(void *p, size_t n) {
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !((c >> 30) & 1)) return false;
    unsigned char *out = p;
    for (size_t i = 0; i < n; i += 8) {
        uint64_t v;
        if (!msr_rdrand(&v)) return false;
        memcpy(out + i, &v, n - i < 8 ? n - i : 8);
    }
    return true;
}
#else
static bool msr_cpu_random(void *p, size_t n) { (void)p; (void)n; return false; }
#endif

static void msr_os_random(void *p, size_t n) {
    unsigned char *b = p;
    if (msr_cpu_random(p, n)) return;
#ifdef _WIN32
    for (size_t i = 0; i < n; i += 4) {
        unsigned int r = 0;
        rand_s(&r);
        for (size_t k = 0; k < 4 && i + k < n; k++) b[i + k] = (unsigned char)(r >> (8 * k));
    }
#elif defined(__wasi__)
    for (size_t i = 0; i < n; i += 256) getentropy(b + i, n - i < 256 ? n - i : 256); /* the host's random source */
#else
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(b, 1, n, f) : 0;
    if (f) fclose(f);
    for (size_t i = got; i < n; i++) b[i] = (unsigned char)(clock() * 2654435761u + (uintptr_t)&got * (i + 1) + i);
#endif
}

static bool msr_hash_ready; /* the seed is made when the first dict is (programs without dicts never pay for it) */

static void msr_hash_init(void) {
    msr_hash_ready = true;
    uint64_t k[3];
    msr_os_random(k, sizeof k);
    const char *fixed = getenv("MESSER_HASH_SEED");
    if (fixed && *fixed) {
        uint64_t v = strtoull(fixed, NULL, 10);
        k[0] = v;
        k[1] = v * 0x9E3779B97F4A7C15ull + 1;
        k[2] = v * 0xC2B2AE3D27D4EB4Full + 2;
    }
    msr_hash_seed = k[0];
    msr_sip_k0 = k[1];
    msr_sip_k1 = k[2];
}

MSR_FN uint64_t msr_mix64(uint64_t x) { /* splitmix64 finalizer */
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

/* The fast hashes (every dict starts with these). */
MSR_FN uint64_t msr_hash_u64(uint64_t x) { return msr_mix64(x ^ msr_hash_seed); }
/* Text: 8 bytes at a time, each step a 64x64 -> 128-bit multiply whose
   halves are folded (as wyhash does), seeded per run. Short text (most
   keys) is read with overlapping loads that stay inside it: one or two steps
   instead of a multiply per byte. */
static inline __attribute__((always_inline, unused)) uint64_t msr_fold_mul(uint64_t a, uint64_t b) {
    __uint128_t r = (__uint128_t)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}
MSR_FN uint64_t msr_hash_txt(msr_txt s) {
    const unsigned char *p = (const unsigned char *)s.ptr;
    uint64_t n = (uint64_t)s.len, a, b;
    uint64_t h = msr_hash_seed ^ (n * 0x9E3779B97F4A7C15ull);
    if (n <= 16) {
        if (n >= 8) {
            memcpy(&a, p, 8);
            memcpy(&b, p + n - 8, 8);
        } else if (n >= 4) {
            uint32_t x, y;
            memcpy(&x, p, 4);
            memcpy(&y, p + n - 4, 4);
            a = x;
            b = y;
        } else {
            a = n ? (uint64_t)p[0] | (uint64_t)p[n >> 1] << 8 | (uint64_t)p[n - 1] << 16 : 0;
            b = 0;
        }
    } else {
        uint64_t i = 0;
        for (; i + 16 < n; i += 16) {
            memcpy(&a, p + i, 8);
            memcpy(&b, p + i + 8, 8);
            h = msr_fold_mul(a ^ 0xA0761D6478BD642Full, b ^ h);
        }
        memcpy(&a, p + n - 16, 8);
        memcpy(&b, p + n - 8, 8);
    }
    return msr_fold_mul(a ^ 0xE7037ED1A0B428DBull ^ h, b ^ 0x8EBC6AF09C88C6E3ull ^ (h >> 17) ^ n);
}

/* SipHash-1-3 (Aumasson and Bernstein; the variant Rust uses for its maps). */
#define MSR_ROTL(x, b) (uint64_t)(((x) << (b)) | ((x) >> (64 - (b))))
#define MSR_SIPROUND                                                                   \
    do {                                                                               \
        v0 += v1; v1 = MSR_ROTL(v1, 13); v1 ^= v0; v0 = MSR_ROTL(v0, 32);              \
        v2 += v3; v3 = MSR_ROTL(v3, 16); v3 ^= v2;                                     \
        v0 += v3; v3 = MSR_ROTL(v3, 21); v3 ^= v0;                                     \
        v2 += v1; v1 = MSR_ROTL(v1, 17); v1 ^= v2; v2 = MSR_ROTL(v2, 32);              \
    } while (0)

static uint64_t msr_siphash13(const void *data, size_t len) {
    const unsigned char *in = data;
    uint64_t v0 = 0x736f6d6570736575ull ^ msr_sip_k0, v1 = 0x646f72616e646f6dull ^ msr_sip_k1;
    uint64_t v2 = 0x6c7967656e657261ull ^ msr_sip_k0, v3 = 0x7465646279746573ull ^ msr_sip_k1;
    size_t end = len - len % 8;
    for (size_t i = 0; i < end; i += 8) {
        uint64_t m;
        memcpy(&m, in + i, 8);
        v3 ^= m;
        MSR_SIPROUND;
        v0 ^= m;
    }
    uint64_t b = (uint64_t)len << 56;
    for (size_t i = 0; i < len % 8; i++) b |= (uint64_t)in[end + i] << (8 * i);
    v3 ^= b;
    MSR_SIPROUND;
    v0 ^= b;
    v2 ^= 0xff;
    MSR_SIPROUND;
    MSR_SIPROUND;
    MSR_SIPROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

/* The strong hashes (a dict switches to them under attack). */
MSR_FN uint64_t msr_hash_u64_strong(uint64_t x) { return msr_siphash13(&x, 8); }
MSR_FN uint64_t msr_hash_txt_strong(msr_txt s) { return msr_siphash13(s.ptr, (size_t)s.len); }

/* Python-style index: negative counts from the end. Panics if out of range. */
MSR_FN int64_t msr_index(int64_t i, int64_t len, int line) {
    int64_t k = i < 0 ? i + len : i;
    if (__builtin_expect((uint64_t)k >= (uint64_t)len, 0)) msr_panicf(line, "index %" PRId64 " is out of range (length %" PRId64 ")", i, len);
    return k;
}

/* Python-style slice bounds: negatives count from the end, then clamp. */
MSR_FN void msr_slice_bounds(int64_t *a, int64_t *b, int64_t len) {
    if (*a < 0) *a += len;
    if (*b < 0) *b += len;
    if (*a < 0) *a = 0;
    if (*b > len) *b = len;
    if (*a > len) *a = len;
}

/* Bytes in the UTF-8 character starting with byte c (valid text only:
   msr_char_bytes for text that may be broken). */
MSR_FN int64_t msr_utf8_len(unsigned char c) {
    return c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
}
/* Bytes in the character of s at byte off (for v in s). */
MSR_FN int64_t msr_txt_char_bytes(msr_txt s, int64_t off) { return msr_char_bytes(s.ptr, s.len, off); }

/* Byte offset of character number `ch` (clamped to the end). */
MSR_FN int64_t msr_char_offset(msr_txt s, int64_t ch) {
    if (msr_txt_ascii(s)) return ch < s.len ? ch : s.len;
    int64_t off = 0;
    while (ch > 0 && off < s.len) {
        off += msr_char_bytes(s.ptr, s.len, off);
        ch--;
    }
    return off < s.len ? off : s.len;
}

/* s[i] and s[a..b] count characters and return views that share s's buffer. */
MSR_FN msr_txt msr_txt_char_at(msr_txt s, int64_t i, int line) {
    int64_t k = msr_index(i, i < 0 ? msr_txt_len(s) : INT64_MAX, line);
    int64_t off = msr_char_offset(s, k);
    if (off >= s.len) msr_panicf(line, "index %" PRId64 " is out of range (length %" PRId64 ")", i, msr_txt_len(s));
    int64_t n = msr_char_bytes(s.ptr, s.len, off);
    msr_txt t = {s.ptr + off, (int32_t)n, s.back ? s.back + (uint32_t)off : 0};
    return t;
}

MSR_FN msr_txt msr_txt_slice(msr_txt s, int64_t a, int64_t b) {
    int64_t len = (a < 0 || b < 0) ? msr_txt_len(s) : INT64_MAX;
    if (a < 0) a += len;
    if (b < 0) b += len;
    if (a < 0) a = 0;
    if (b <= a) return MSR_LIT("", 0);
    int64_t start = msr_char_offset(s, a);
    int64_t end = msr_char_offset(s, b);
    msr_txt t = {s.ptr + start, (int32_t)(end - start), s.back ? s.back + (uint32_t)start : 0};
    return t;
}

/* ------------------------------------------------------------------ */
/* Text builder (print, interpolation, txt(x))                         */
/* ------------------------------------------------------------------ */

typedef struct {
    msr_strbuf *b; /* the builder's memory becomes the final txt buffer */
    int64_t len, cap;
    bool stack;    /* b is a stack area (msr_sb_on): moves to the heap if it fills up */
} msr_sb;

MSR_FN msr_sb msr_sb_new(void) {
    msr_sb sb = {NULL, 0, 0};
    return sb;
}

static void msr_sb_reserve(msr_sb *sb, int64_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return;
    int64_t cap = sb->cap ? sb->cap * 2 : 64;
    while (cap < sb->len + extra + 1) cap *= 2;
    if (sb->stack) { /* too long for its stack area: continue on the heap */
        msr_strbuf *h = msr_alloc(sizeof(msr_strbuf) + (size_t)cap);
        memcpy(h->data, sb->b->data, (size_t)sb->len);
        sb->b = h;
        sb->cap = cap;
        sb->stack = false;
        return;
    }
    msr_strbuf *b = msr_realloc(sb->b, sizeof(msr_strbuf) + (size_t)cap);
    if (!b) msr_panic("out of memory", 0);
    sb->b = b;
    sb->cap = cap;
}

MSR_FN void msr_sb_putn(msr_sb *sb, const char *s, int64_t n) {
    if (n <= 0) return;
    msr_sb_reserve(sb, n);
    memcpy(sb->b->data + sb->len, s, (size_t)n);
    sb->len += n;
}
MSR_FN void msr_sb_putc(msr_sb *sb, char c) { msr_sb_putn(sb, &c, 1); }
MSR_FN void msr_sb_cstr(msr_sb *sb, const char *s) { msr_sb_putn(sb, s, (int64_t)strlen(s)); }
MSR_FN void msr_sb_txt(msr_sb *sb, msr_txt s) { msr_sb_putn(sb, s.ptr, s.len); }
MSR_FN void msr_sb_bool(msr_sb *sb, bool v) { msr_sb_cstr(sb, v ? "true" : "false"); }

/* Numbers to text without snprintf: digits two at a time from a table. */
static const char msr_digit_pairs[201] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/* The digits of v, written backwards ending at end; returns where they start. */
MSR_FN char *msr_u64_digits(char *end, uint64_t v) {
    while (v >= 100) {
        unsigned k = (unsigned)(v % 100) * 2;
        v /= 100;
        *--end = msr_digit_pairs[k + 1];
        *--end = msr_digit_pairs[k];
    }
    if (v >= 10) {
        *--end = msr_digit_pairs[v * 2 + 1];
        *--end = msr_digit_pairs[v * 2];
    } else {
        *--end = (char)('0' + v);
    }
    return end;
}

MSR_FN void msr_sb_i64(msr_sb *sb, int64_t v) {
    char buf[24], *end = buf + sizeof buf;
    char *p = msr_u64_digits(end, v < 0 ? 0 - (uint64_t)v : (uint64_t)v);
    if (v < 0) *--p = '-';
    msr_sb_putn(sb, p, end - p);
}
MSR_FN void msr_sb_u64(msr_sb *sb, uint64_t v) {
    char buf[24], *end = buf + sizeof buf;
    char *p = msr_u64_digits(end, v);
    msr_sb_putn(sb, p, end - p);
}

/* Exact decimal digits of a double, for the common range, with 128-bit
   integers: v = M * 2^-s exactly, so v * 10^j = N / 2^s with N = M * 10^j.
   Rounding that to an integer (half to even, on the exact value) gives
   correctly rounded digits, and the remainder says exactly whether those
   digits read back as v. */
typedef unsigned __int128 msr_u128;
static const uint64_t msr_pow10_u64[20] = {1ull, 10ull, 100ull, 1000ull, 10000ull, 100000ull, 1000000ull,
    10000000ull, 100000000ull, 1000000000ull, 10000000000ull, 100000000000ull, 1000000000000ull,
    10000000000000ull, 100000000000000ull, 1000000000000000ull, 10000000000000000ull,
    100000000000000000ull, 1000000000000000000ull, 10000000000000000000ull};
MSR_FN msr_u128 msr_pow10_u128(int j) {
    return j < 20 ? (msr_u128)msr_pow10_u64[j] : (msr_u128)msr_pow10_u64[19] * msr_pow10_u64[j - 19];
}

/* |v| as M * 2^-s with M < 2^53; false if v isn't a normal number with
   0 < s <= 100 (then the caller uses the C library). */
MSR_FN bool msr_f64_parts(double v, uint64_t *m, int *s) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    int e = (int)((bits >> 52) & 0x7ff);
    if (e == 0 || e == 0x7ff) return false;
    *m = (bits & ((1ull << 52) - 1)) | (1ull << 52);
    *s = 1075 - e; /* v = M * 2^(e - 1075) */
    return *s > 0 && *s <= 100;
}

/* P correctly rounded significant digits of |v| (1e-5 <= |v| < 1e15) into
   *d, with *x the decimal exponent of the first digit; true if they read
   back as v. False with *x = 99 if v is out of this path's range. */
static bool msr_f64_digits(double v, int p, uint64_t *d, int *x) {
    uint64_t m;
    int s;
    *x = 99;
    double a = fabs(v);
    if (!(a >= 1e-5 && a < 1e15) || !msr_f64_parts(a, &m, &s)) return false;
    int ex = (int)floor(log10(a)); /* may be off by one: fixed below */
    for (int tries = 0; tries < 3; tries++) {
        int j = p - 1 - ex;
        if (j < 0 || j > 37) return false;
        msr_u128 pj = msr_pow10_u128(j), n = (msr_u128)m * pj, one = (msr_u128)1 << s;
        uint64_t q = (uint64_t)(n >> s);
        msr_u128 r = n & (one - 1);
        if (q >= msr_pow10_u64[p]) { ex++; continue; }
        if (q < msr_pow10_u64[p - 1]) { ex--; continue; }
        bool up = 2 * r > one || (2 * r == one && (q & 1));
        uint64_t dq = q + up;
        *x = ex;
        if (dq == msr_pow10_u64[p]) { /* 9.99... rounded up to 10.0... */
            dq /= 10;
            *x = ex + 1;
        }
        *d = dq;
        /* Read back: |D - v| = |dq * 2^s - N| / (2^s 10^j) must be under half
           the gap to the neighbouring double (a quarter below a power of
           two, where the gap below halves); a tie reads back if M is even. */
        msr_u128 diff = up ? one - r : r; /* the carry case is the same value, so the same check */
        bool below = !up && r != 0;
        int k = (below && m == (1ull << 52)) ? 2 : 1;
        msr_u128 lhs = diff << k; /* 2|diff| or 4|diff| */
        if (lhs < pj) return true;
        return lhs == pj && !(m & 1);
    }
    return false;
}

/* Shortest text that reads back as the same number, like Python's repr. */
static void msr_sb_float_shortest(msr_sb *sb, double v, int is_f32) {
    char buf[40];
    if (isnan(v)) { msr_sb_cstr(sb, "nan"); return; }
    if (isinf(v)) { msr_sb_cstr(sb, v < 0 ? "-inf" : "inf"); return; }
    if (!is_f32) { /* the same as %.15g, %.16g, %.17g in turn, without the C library */
        for (int p = 15; p <= 17; p++) {
            uint64_t d;
            int x;
            if (!msr_f64_digits(v, p, &d, &x)) {
                if (x == 99) break; /* out of range: the C library below */
                continue;
            }
            if (x < -4 || x >= p) break; /* %g would use an exponent */
            int nd = p;
            while (d % 10 == 0 && nd > 1) d /= 10, nd--; /* %g drops trailing zeros */
            char dig[24], *de = dig + sizeof dig, *ds = msr_u64_digits(de, d);
            char *o = buf;
            if (signbit(v)) *o++ = '-';
            if (x >= 0) {
                int ip = x + 1; /* digits before the point */
                for (int i = 0; i < ip; i++) *o++ = i < nd ? ds[i] : '0';
                *o++ = '.';
                if (nd > ip) for (int i = ip; i < nd; i++) *o++ = ds[i];
                else *o++ = '0';
            } else {
                *o++ = '0';
                *o++ = '.';
                for (int i = 0; i < -x - 1; i++) *o++ = '0';
                for (int i = 0; i < nd; i++) *o++ = ds[i];
            }
            msr_sb_putn(sb, buf, o - buf);
            return;
        }
        if (v == 0) {
            msr_sb_cstr(sb, signbit(v) ? "-0.0" : "0.0");
            return;
        }
    }
    int lo = is_f32 ? 6 : 15, hi = is_f32 ? 9 : 17;
    for (int prec = lo; prec <= hi; prec++) {
        snprintf(buf, sizeof buf, "%.*g", prec, v);
        if (is_f32 ? (float)strtod(buf, NULL) == (float)v : strtod(buf, NULL) == v) break;
    }
    msr_sb_cstr(sb, buf);
    if (!strpbrk(buf, ".en")) msr_sb_cstr(sb, ".0"); /* 3.0, not 3 */
}
MSR_FN void msr_sb_f64(msr_sb *sb, double v) { msr_sb_float_shortest(sb, v, 0); }
MSR_FN void msr_sb_f32(msr_sb *sb, float v) { msr_sb_float_shortest(sb, (double)v, 1); }
MSR_FN void msr_sb_fixed(msr_sb *sb, double v, int precision) {
    uint64_t m;
    int s;
    if (precision >= 0 && precision <= 17 && fabs(v) < 1e15 && msr_f64_parts(fabs(v), &m, &s)) {
        /* |v| * 10^precision = N / 2^s exactly: round it (an exact tie goes to the C library) */
        msr_u128 n = (msr_u128)m * msr_pow10_u64[precision], one = (msr_u128)1 << s, r = n & (one - 1);
        msr_u128 q = n >> s;
        if (q < ((msr_u128)1 << 63) && 2 * r != one) {
            uint64_t d = (uint64_t)q + (2 * r > one);
            char buf[48], *end = buf + sizeof buf, *p;
            if (precision) {
                uint64_t frac = d % msr_pow10_u64[precision];
                d /= msr_pow10_u64[precision];
                p = msr_u64_digits(end, frac);
                while (end - p < precision) *--p = '0';
                *--p = '.';
                p = msr_u64_digits(p, d);
            } else {
                p = msr_u64_digits(end, d);
            }
            if (signbit(v)) *--p = '-';
            msr_sb_putn(sb, p, end - p);
            return;
        }
    }
    char buf[400];
    int n = snprintf(buf, sizeof buf, "%.*f", precision, v);
    msr_sb_putn(sb, buf, n < (int)sizeof buf ? n : (int)sizeof buf - 1);
}

/* txt inside a struct prints quoted: Player(name="Amos") */
MSR_FN void msr_sb_txt_repr(msr_sb *sb, msr_txt s) {
    msr_sb_putc(sb, '"');
    for (int64_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        switch (c) {
        case '"': msr_sb_cstr(sb, "\\\""); break;
        case '\\': msr_sb_cstr(sb, "\\\\"); break;
        case '\n': msr_sb_cstr(sb, "\\n"); break;
        case '\t': msr_sb_cstr(sb, "\\t"); break;
        case '\r': msr_sb_cstr(sb, "\\r"); break;
        default: msr_sb_putc(sb, c);
        }
    }
    msr_sb_putc(sb, '"');
}

/* Pad what was written since `start` to `width` characters. */
MSR_FN void msr_sb_pad(msr_sb *sb, int64_t start, int width, char align, bool zero, bool numeric) {
    int64_t chars = msr_count_chars(sb->b->data + start, sb->len - start);
    if (chars >= width) return;
    int64_t pad = width - chars;
    if (!align) align = numeric ? '>' : '<';
    if (zero && numeric) align = '=';
    int64_t left = align == '<' ? 0 : align == '^' ? pad / 2 : pad;
    int64_t right = pad - left;
    msr_sb_reserve(sb, pad);
    char *d = sb->b->data;
    int64_t at = start;
    if (align == '=' && sb->len > start && (d[start] == '-' || d[start] == '+')) at++; /* zeros after the sign */
    memmove(d + at + left, d + at, (size_t)(sb->len - at));
    memset(d + at, align == '=' ? '0' : ' ', (size_t)left);
    sb->len += left;
    memset(d + sb->len, ' ', (size_t)right);
    sb->len += right;
}

MSR_FN msr_txt msr_sb_finish(msr_sb *sb) {
    if (sb->len == 0) {
        msr_free(sb->b);
        return MSR_LIT("", 0);
    }
    sb->b->rc = 1;
    sb->b->len = sb->len;
    sb->b->ascii = -1;
    sb->b->data[sb->len] = '\0';
    MSR_LIVE(1);
    msr_txt t = msr_txt_make(sb->b->data, sb->len, sb->b);
    return t;
}

/* Text that's only read (own.c): built in a stack area of `size` bytes
   (msr_strbuf header included), and finished as a txt with no counted
   buffer, so retaining and releasing it do nothing. Text too long for the
   area finishes on the heap as usual. */
MSR_FN msr_sb msr_sb_on(void *area, int64_t size) {
    msr_sb sb = {(msr_strbuf *)area, 0, size - (int64_t)sizeof(msr_strbuf), true};
    return sb;
}

MSR_FN msr_txt msr_sb_finish_on(msr_sb *sb) {
    if (!sb->stack) return msr_sb_finish(sb);
    sb->b->data[sb->len] = '\0';
    msr_txt t = msr_txt_make(sb->b->data, sb->len, NULL);
    return t;
}

/* s += "{a} {b}" / s += txt(x): write straight into s. When nobody else
   holds s's buffer, the builder takes it over (no copy); s is empty until
   msr_sb_finish hands the text back. */
MSR_FN msr_sb msr_sb_take(msr_txt *s) {
    msr_sb sb = {NULL, 0, 0};
    msr_strbuf *b = MSR_TXT_BUF(*s);
    if (b && b->rc == 1 && s->ptr == b->data) {
        msr_hdr *h = (msr_hdr *)b - 1;
        sb.b = b;
        sb.len = s->len;
        sb.cap = (int64_t)h->size - (int64_t)sizeof(msr_strbuf);
        MSR_LIVE(-1); /* counted again by msr_sb_finish */
    } else {
        msr_sb_putn(&sb, s->ptr, s->len);
        msr_txt_release(*s);
    }
    *s = MSR_LIT("", 0);
    return sb;
}

MSR_FN void msr_sb_println(msr_sb *sb) {
    msr_sb_putc(sb, '\n');
    fwrite(sb->b->data, 1, (size_t)sb->len, stdout);
    msr_free(sb->b);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

MSR_FN msr_txt msr_input(msr_txt prompt) {
    fwrite(prompt.ptr, 1, (size_t)prompt.len, stdout);
    fflush(stdout);
    msr_sb sb = msr_sb_new();
    int c;
    while ((c = getchar()) != EOF && c != '\n') msr_sb_putc(&sb, (char)c);
    if (sb.len > 0 && sb.b->data[sb.len - 1] == '\r') sb.len--;
    /* Windows PowerShell starts piped input with a byte order mark (EF BB BF):
       it isn't part of the text, so the first line drops it */
    static bool started = false;
    if (!started) {
        started = true;
        if (sb.len >= 3 && memcmp(sb.b->data, "\xEF\xBB\xBF", 3) == 0) {
            memmove(sb.b->data, sb.b->data + 3, (size_t)(sb.len - 3));
            sb.len -= 3;
        }
    }
    return msr_sb_finish(&sb);
}

/* ------------------------------------------------------------------ */
/* Checked integer arithmetic                                          */
/* ------------------------------------------------------------------ */

#if MSR_OVERFLOW_CHECKS
#define MSR_ARITH(NAME, BUILTIN, SYM, CT, UT)                                    \
    MSR_FN CT msr_##NAME(CT a, CT b, int line) {                                \
        CT r;                                                                    \
        if (BUILTIN(a, b, &r)) msr_panic("integer overflow in " SYM, line);       \
        return r;                                                                \
    }
#else
/* --release: no checks, wrap around (same result as the overflow builtins
   give, but plain arithmetic, which the C compiler can vectorize) */
#define MSR_ARITH(NAME, BUILTIN, SYM, CT, UT)                                    \
    MSR_FN CT msr_##NAME(CT a, CT b, int line) {                                \
        (void)line;                                                              \
        return (CT)((uint64_t)(a) MSR_OP_##BUILTIN (uint64_t)(b));               \
    }
#define MSR_OP___builtin_add_overflow +
#define MSR_OP___builtin_sub_overflow -
#define MSR_OP___builtin_mul_overflow *
#endif

/* int(x) of a float out of range: the number printed as print would show it */
static MSR_NORETURN __attribute__((unused)) void msr_float_fit_panic(double v, const char *type, int line) {
    msr_sb sb = msr_sb_new();
    if (isfinite(v) && (double)(float)v == v) msr_sb_f32(&sb, (float)v); /* an f32's value: as f32 prints */
    else msr_sb_f64(&sb, v);
    msr_sb_putc(&sb, '\0');
    msr_panicf(line, "%s doesn't fit in %s", sb.b->data, type);
}

#define MSR_INT_OPS(T, CT, UT, MIN, BITS, SIGNED)                                         \
    MSR_ARITH(add_##T, __builtin_add_overflow, "+", CT, UT)                                \
    MSR_ARITH(sub_##T, __builtin_sub_overflow, "-", CT, UT)                                \
    MSR_ARITH(mul_##T, __builtin_mul_overflow, "*", CT, UT)                                \
    MSR_FN CT msr_neg_##T(CT a, int line) {                                                \
        CT r;                                                                              \
        if (__builtin_sub_overflow((CT)0, a, &r) && MSR_OVERFLOW_CHECKS)                   \
            msr_panic("integer overflow in -", line);                                      \
        return r;                                                                          \
    }                                                                                      \
    MSR_FN CT msr_floordiv_##T(CT a, CT b, int line) {                                     \
        if (b == 0) msr_panic("division by zero", line);                                   \
        if (SIGNED && a == (CT)(MIN) && b == (CT)-1) {                                     \
            if (MSR_OVERFLOW_CHECKS) msr_panic("integer overflow in //", line);            \
            return a;                                                                      \
        }                                                                                  \
        CT q = (CT)(a / b);                                                                \
        if (SIGNED && (a % b != 0) && ((a < 0) != (b < 0))) q--;                           \
        return q;                                                                          \
    }                                                                                      \
    MSR_FN CT msr_mod_##T(CT a, CT b, int line) {                                          \
        if (b == 0) msr_panic("modulo by zero", line);                                     \
        if (SIGNED && b == (CT)-1) return 0;                                               \
        CT r = (CT)(a % b);                                                                \
        if (SIGNED && r != 0 && ((r < 0) != (b < 0))) r = (CT)(r + b);                     \
        return r;                                                                          \
    }                                                                                      \
    MSR_FN double msr_div_##T(CT a, CT b, int line) {                                      \
        if (b == 0) msr_panic("division by zero", line);                                   \
        return (double)a / (double)b;                                                      \
    }                                                                                      \
    MSR_FN CT msr_pow_##T(CT base, CT exp, int line) {                                     \
        if (SIGNED && exp < 0) msr_panic("negative exponent in ** on integers; use floats", line); \
        CT r = 1;                                                                          \
        while (exp) {                                                                      \
            if (exp & 1) r = msr_mul_##T(r, base, line);                                   \
            exp = (CT)(exp >> 1);                                                          \
            if (exp) base = msr_mul_##T(base, base, line);                                 \
        }                                                                                  \
        return r;                                                                          \
    }                                                                                      \
    MSR_FN CT msr_shl_##T(CT a, int64_t b, int line) {                                     \
        if (b < 0 || b >= BITS) msr_panic("shift amount out of range", line);              \
        return (CT)((UT)a << b);                                                           \
    }                                                                                      \
    MSR_FN CT msr_shr_##T(CT a, int64_t b, int line) {                                     \
        if (b < 0 || b >= BITS) msr_panic("shift amount out of range", line);              \
        return (CT)(a >> b);                                                               \
    }                                                                                      \
    MSR_FN CT msr_abs_##T(CT a, int line) {                                                \
        if (SIGNED && a < 0) return msr_neg_##T(a, line);                                  \
        return a;                                                                          \
    }                                                                                      \
    MSR_FN CT msr_min_##T(CT a, CT b) { return a < b ? a : b; }                            \
    MSR_FN CT msr_max_##T(CT a, CT b) { return a > b ? a : b; }                            \
    MSR_FN CT msr_##T##_from_i64(int64_t v, int line) {                                    \
        if (SIGNED ? (v < (int64_t)(MIN) || v > (int64_t)((UT)~(UT)0 >> 1))                \
                   : (v < 0 || (uint64_t)v > (uint64_t)(UT)~(UT)0))                        \
            msr_panicf(line, "%" PRId64 " doesn't fit in " #T, v);                          \
        return (CT)v;                                                                      \
    }                                                                                      \
    MSR_FN CT msr_##T##_from_u64(uint64_t v, int line) {                                   \
        if (v > (SIGNED ? (uint64_t)((UT)~(UT)0 >> 1) : (uint64_t)(UT)~(UT)0))             \
            msr_panicf(line, "%" PRIu64 " doesn't fit in " #T, v);                          \
        return (CT)v;                                                                      \
    }                                                                                      \
    MSR_FN CT msr_##T##_from_f64(double v, int line) {                                     \
        double t = trunc(v);                                                               \
        double lo = SIGNED ? -ldexp(1.0, BITS - 1) : 0.0;                                  \
        double hi = SIGNED ? ldexp(1.0, BITS - 1) : ldexp(1.0, BITS);                      \
        if (v != v) msr_panicf(line, "nan (not a number) can't be converted to " #T);         \
        if (!(t >= lo && t < hi)) msr_float_fit_panic(v, #T, line);                        \
        return (CT)t;                                                                      \
    }

MSR_INT_OPS(i8, int8_t, uint8_t, INT8_MIN, 8, 1)
MSR_INT_OPS(i16, int16_t, uint16_t, INT16_MIN, 16, 1)
MSR_INT_OPS(i32, int32_t, uint32_t, INT32_MIN, 32, 1)
MSR_INT_OPS(i64, int64_t, uint64_t, INT64_MIN, 64, 1)
MSR_INT_OPS(u8, uint8_t, uint8_t, 0, 8, 0)
MSR_INT_OPS(u16, uint16_t, uint16_t, 0, 16, 0)
MSR_INT_OPS(u32, uint32_t, uint32_t, 0, 32, 0)
MSR_INT_OPS(u64, uint64_t, uint64_t, 0, 64, 0)

/* Python-style float // and %: the result has the sign of the divisor. */
MSR_FN double msr_floordiv_f64(double a, double b) { return floor(a / b); }
MSR_FN float msr_floordiv_f32(float a, float b) { return floorf(a / b); }
MSR_FN double msr_mod_f64(double a, double b) {
    double r = fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}
MSR_FN float msr_mod_f32(float a, float b) {
    float r = fmodf(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}
MSR_FN double msr_min_f64(double a, double b) { return a < b ? a : b; }
MSR_FN double msr_max_f64(double a, double b) { return a > b ? a : b; }
MSR_FN float msr_min_f32(float a, float b) { return a < b ? a : b; }
MSR_FN float msr_max_f32(float a, float b) { return a > b ? a : b; }

/* ------------------------------------------------------------------ */
/* Natives for the standard library (lib/*.msr, declared with extern)  */
/*                                                                     */
/* A native that can fail sets an error; the Messer wrapper checks     */
/* msr_native_ok() and turns msr_native_error() into a raise.          */
/* ------------------------------------------------------------------ */

#include <errno.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

static int msr_argc;
static char **msr_argv;
static MSR_TLS bool msr_native_failed;
static MSR_TLS msr_txt msr_native_err;

MSR_FN void msr_native_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
MSR_FN void msr_native_fail(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    msr_txt_release(msr_native_err);
    char *p;
    int64_t n = (int64_t)strlen(buf);
    msr_region *saved = msr_region_top; /* kept across calls: never region memory */
    msr_region_top = NULL;
    msr_native_err = msr_txt_new(n, &p);
    msr_region_top = saved;
    memcpy(p, buf, (size_t)n);
    msr_native_failed = true;
}

MSR_FN bool msr_native_ok(void) { return !msr_native_failed; }

/* Hands the error message to the caller (+1) and clears it. */
MSR_FN msr_txt msr_native_error(void) {
    msr_txt e = msr_native_err;
    msr_native_err = MSR_LIT("", 0);
    msr_native_failed = false;
    return e;
}

/* A NUL-terminated copy of a txt (txt values are views, not C strings). */
MSR_FN char *msr_cstr(msr_txt s) {
    char *p = msr_alloc((size_t)s.len + 1);
    memcpy(p, s.ptr, (size_t)s.len);
    p[s.len] = '\0';
    return p;
}

MSR_FN msr_txt msr_txt_from(const char *s, int64_t n) {
    if (n <= 0) return MSR_LIT("", 0);
    char *p;
    msr_txt t = msr_txt_new(n, &p);
    memcpy(p, s, (size_t)n);
    return t;
}

/* ---- text ---- */

/* ord(ch): the code point of a one-character text. */
MSR_FN int64_t msr_ord(msr_txt s, int line) {
    if (s.len > 0) {
        const unsigned char *p = (const unsigned char *)s.ptr;
        int64_t n = msr_char_bytes(s.ptr, s.len, 0);
        if (n == s.len) {
            if (n == 1) return p[0] < 0x80 ? p[0] : 0xFFFD; /* a stray byte of broken text */
            if (msr_utf8_len(p[0]) != n) return 0xFFFD;
            uint32_t c = p[0] & (0x7Fu >> n);
            for (int64_t i = 1; i < n; i++) c = c << 6 | (p[i] & 0x3Fu);
            static const uint32_t least[5] = {0, 0, 0x80, 0x800, 0x10000};
            if (c < least[n] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return 0xFFFD; /* overlong, too big, a surrogate */
            return c;
        }
    }
    msr_panicf(line, "ord() needs one character, got a text of length %" PRId64, msr_txt_len(s));
    return 0;
}

/* chr(n): the one-character text of code point n (ASCII from a static
   table, so chr in a loop allocates nothing for it). */
MSR_FN msr_txt msr_chr(int64_t n, int line) {
    static const char ascii[129] =
        "\x00\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1a\x1b\x1c\x1d\x1e\x1f"
        " !\"#$%&'()*+,-./0123456789:;<=>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~\x7f";
    if (n >= 0 && n < 128) {
        msr_txt t = {ascii + n, 1, 0};
        return t;
    }
    if (n < 0 || n > 0x10FFFF || (n >= 0xD800 && n <= 0xDFFF))
        msr_panicf(line, "chr() needs a code point from 0 to 1114111 (not 55296-57343), got %" PRId64, n);
    char b[4];
    int k;
    if (n < 0x800) {
        b[0] = (char)(0xC0 | n >> 6);
        k = 1;
    } else if (n < 0x10000) {
        b[0] = (char)(0xE0 | n >> 12);
        b[1] = (char)(0x80 | (n >> 6 & 0x3F));
        k = 2;
    } else {
        b[0] = (char)(0xF0 | n >> 18);
        b[1] = (char)(0x80 | (n >> 12 & 0x3F));
        b[2] = (char)(0x80 | (n >> 6 & 0x3F));
        k = 3;
    }
    b[k++] = (char)(0x80 | (n & 0x3F));
    return msr_txt_from(b, k);
}

/* Byte-position helpers for the text library (split and friends work in
   bytes, so they stay linear on any text). Separators found by msr_find
   always start on a character boundary. */
MSR_FN int64_t msr_txt_find_byte(msr_txt s, msr_txt sub, int64_t from) {
    if (from < 0) from = 0;
    if (from > s.len) return -1;
    return msr_find(s, sub, from);
}
MSR_FN int64_t msr_txt_byte_len(msr_txt s) { return s.len; }
MSR_FN msr_txt msr_txt_bytes(msr_txt s, int64_t a, int64_t b) { /* a view: +1 for the caller */
    if (a < 0) a = 0;
    if (b > s.len) b = s.len;
    if (b <= a) return MSR_LIT("", 0);
    msr_txt_retain(s);
    msr_txt t = {s.ptr + a, (int32_t)(b - a), s.back ? s.back + (uint32_t)a : 0};
    return t;
}

/* text.split's pieces: a view of s that isn't counted yet; msr_txt_share
   then counts all of them at once (one change instead of one per piece). */
MSR_FN msr_txt msr_txt_view(msr_txt s, int64_t a, int64_t b) {
    if (a < 0) a = 0;
    if (b > s.len) b = s.len;
    if (b < a) b = a;
    msr_txt t = {s.ptr + a, (int32_t)(b - a), s.back ? s.back + (uint32_t)a : 0};
    return t;
}
MSR_FN void msr_txt_share(msr_txt s, int64_t n) {
    if (s.back && n > 0) {
        MSR_RC_TICK();
        MSR_RC_ADD(MSR_TXT_BUF(s)->rc, n);
    }
}

/* Character position of sub in s, searching from character `from`; -1 if absent. */
MSR_FN int64_t msr_txt_find(msr_txt s, msr_txt sub, int64_t from) {
    if (from < 0) from = 0;
    int64_t off = msr_char_offset(s, from);
    int64_t at = msr_find(s, sub, off);
    if (at < 0) return -1;
    if (msr_txt_ascii(s)) return at;
    return from + msr_count_chars(s.ptr + off, at - off);
}

/* The common shapes read in place (no copy): [spaces] [+-] digits [spaces].
   Anything else, errors included, goes the C library's way below. */
static inline bool msr_ws(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r'; }
MSR_FN bool msr_parse_int_fast(msr_txt s, int64_t *out) {
    const char *p = s.ptr, *e = s.ptr + s.len;
    while (p < e && msr_ws(*p)) p++;
    bool neg = false;
    if (p < e && (*p == '-' || *p == '+')) neg = *p++ == '-';
    if (p == e || *p < '0' || *p > '9') return false;
    uint64_t v = 0;
    while (p < e && *p >= '0' && *p <= '9') {
        if (v > (UINT64_MAX - 9) / 10) return false; /* near the limits: the slow way decides */
        v = v * 10 + (uint64_t)(*p++ - '0');
    }
    while (p < e && msr_ws(*p)) p++;
    if (p != e || v > (uint64_t)INT64_MAX) return false;
    *out = neg ? -(int64_t)v : (int64_t)v;
    return true;
}

MSR_FN int64_t msr_parse_int(msr_txt s) {
    msr_native_failed = false;
    int64_t fast;
    if (msr_parse_int_fast(s, &fast)) return fast;
    char *c = msr_cstr(s), *end;
    errno = 0;
    long long v = strtoll(c, &end, 10);
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    bool bad = end == c || *end != '\0' || errno == ERANGE;
    if (bad) msr_native_fail(errno == ERANGE ? "'%s' is too big for an int" : "'%s' is not a whole number", c);
    msr_free(c);
    return bad ? 0 : (int64_t)v;
}

/* [spaces] [+-] digits [. digits] [spaces], at most 15 significant digits:
   an exact integer over an exact power of ten, so one division rounds it
   exactly as strtod would. Anything else: strtod. */
MSR_FN bool msr_parse_float_fast(msr_txt s, double *out) {
    static const double p10[16] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    const char *p = s.ptr, *e = s.ptr + s.len;
    while (p < e && msr_ws(*p)) p++;
    bool neg = false;
    if (p < e && (*p == '-' || *p == '+')) neg = *p++ == '-';
    uint64_t m = 0;
    int digits = 0, frac = 0;
    bool any = false, dot = false;
    for (; p < e; p++) {
        if (*p >= '0' && *p <= '9') {
            any = true;
            if (m || *p != '0') digits++;
            if (digits > 15) return false;
            m = m * 10 + (uint64_t)(*p - '0');
            if (dot) frac++;
        } else if (*p == '.' && !dot) {
            dot = true;
        } else {
            break;
        }
    }
    while (p < e && msr_ws(*p)) p++;
    if (!any || p != e || frac > 15) return false;
    double v = (double)m / p10[frac];
    *out = neg ? -v : v;
    return true;
}

MSR_FN double msr_parse_float(msr_txt s) {
    msr_native_failed = false;
    double fast;
    if (msr_parse_float_fast(s, &fast)) return fast;
    char *c = msr_cstr(s), *end;
    double v = strtod(c, &end);
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    bool bad = end == c || *end != '\0';
    if (bad) msr_native_fail("'%s' is not a number", c);
    msr_free(c);
    return bad ? 0.0 : v;
}

/* ---- files ---- */

/* A path with a NUL byte in it would be cut short at the NUL by the system
   ("evil.bat\0.txt" passes a check for ".txt" and opens evil.bat): such a
   path is refused. */
static bool msr_nul_path(msr_txt path) {
    if (!path.len || !memchr(path.ptr, 0, (size_t)path.len)) return false;
    msr_native_fail("the path '%s' (and more after it) contains a NUL byte", path.ptr);
    return true;
}
#define MSR_NUL_PATH(t, ret) \
    if (msr_nul_path(t)) return ret

MSR_FN msr_txt msr_fs_read(msr_txt path) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, MSR_LIT("", 0));
    char *p = msr_cstr(path);
    FILE *f = fopen(p, "rb");
    if (!f) {
        msr_native_fail("can't read '%s': %s", p, strerror(errno));
        msr_free(p);
        return MSR_LIT("", 0);
    }
    msr_sb sb = msr_sb_new();
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) msr_sb_putn(&sb, buf, (int64_t)n);
    fclose(f);
    msr_free(p);
    return msr_sb_finish(&sb);
}

MSR_FN void msr_fs_write(msr_txt path, msr_txt data, bool append) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, );
    char *p = msr_cstr(path);
    FILE *f = fopen(p, append ? "ab" : "wb");
    if (!f || fwrite(data.ptr, 1, (size_t)data.len, f) != (size_t)data.len) msr_native_fail("can't write '%s': %s", p, strerror(errno));
    if (f) fclose(f);
    msr_free(p);
}

MSR_FN bool msr_fs_exists(msr_txt path) {
    if (path.len && memchr(path.ptr, 0, (size_t)path.len)) return false;
    char *p = msr_cstr(path);
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    msr_free(p);
    return f != NULL;
}

MSR_FN void msr_fs_remove(msr_txt path) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, );
    char *p = msr_cstr(path);
    if (remove(p) != 0) msr_native_fail("can't remove '%s': %s", p, strerror(errno));
    msr_free(p);
}

/* ---- time ---- */

#ifdef _WIN32
__declspec(dllimport) void __stdcall Sleep(unsigned long);
#endif

MSR_FN double msr_time_now(void) { /* seconds since 1970 */
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

MSR_FN void msr_time_sleep(double seconds) {
    if (seconds <= 0) return;
    fflush(stdout);
#ifdef _WIN32
    Sleep((unsigned long)(seconds * 1000.0));
#else
    struct timespec ts = {(time_t)seconds, (long)((seconds - (double)(time_t)seconds) * 1e9)};
    nanosleep(&ts, NULL);
#endif
}

/* ---- random (xoshiro256**, seeded from the clock unless seeded) ---- */

/* Each thread has its own generator (and its own seed: random.seed seeds
   the calling thread's). An unseeded thread seeds itself from the clock and
   a count of threads seeded so far, so threads started in the same
   microsecond still differ. */
static MSR_TLS uint64_t msr_rng[4];
static MSR_TLS bool msr_rng_ready;
static uint64_t msr_rng_threads;

MSR_FN void msr_random_seed(int64_t seed) {
    uint64_t x = (uint64_t)seed;
    for (int i = 0; i < 4; i++) {
        x += 0x9e3779b97f4a7c15ull;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        msr_rng[i] = z ^ (z >> 31);
    }
    msr_rng_ready = true;
}

MSR_FN uint64_t msr_random_u64(void) {
    if (!msr_rng_ready)
        msr_random_seed((int64_t)(msr_time_now() * 1e6) ^ (int64_t)(__atomic_add_fetch(&msr_rng_threads, 1, __ATOMIC_RELAXED) * 0xd1b54a32d192ed03ull));
    uint64_t *s = msr_rng;
    uint64_t r = s[1] * 5;
    r = ((r << 7) | (r >> 57)) * 9;
    uint64_t t = s[1] << 17;
    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = (s[3] << 45) | (s[3] >> 19);
    return r;
}

MSR_FN double msr_random_float(void) { return (double)(msr_random_u64() >> 11) / 9007199254740992.0; }

/* A whole number from lo to hi (both included). */
MSR_FN int64_t msr_random_between(int64_t lo, int64_t hi) {
    if (hi < lo) msr_panicf(0, "random range is empty (%" PRId64 " > %" PRId64 ")", lo, hi);
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;
    if (span == 0) return (int64_t)msr_random_u64(); /* the full 64-bit range */
    uint64_t limit = UINT64_MAX - UINT64_MAX % span, r; /* reject to avoid bias */
    do r = msr_random_u64(); while (r >= limit);
    return (int64_t)((uint64_t)lo + r % span);
}

/* ---- secure random: the system's generator, for keys, tokens and
   passwords (random.between is fast and repeatable, but guessable) ---- */
#ifdef _WIN32
int rand_s(unsigned int *); /* the C runtime's, from the system's RtlGenRandom */
#elif defined(__APPLE__)
void arc4random_buf(void *, size_t);
#endif
static void msr_secure_fill(unsigned char *buf, size_t n) {
#ifdef _WIN32
    for (size_t i = 0; i < n; i += 4) {
        unsigned int r = 0;
        if (rand_s(&r) != 0) msr_panic("the system's secure random generator failed", 0);
        memcpy(buf + i, &r, n - i < 4 ? n - i : 4);
    }
#elif defined(__APPLE__)
    arc4random_buf(buf, n);
#elif defined(__wasi__)
    for (size_t i = 0; i < n; i += 256)
        if (getentropy(buf + i, n - i < 256 ? n - i : 256) != 0) msr_panic("the system's secure random generator failed", 0);
#else
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(buf, 1, n, f) : 0;
    if (f) fclose(f);
    if (got != n) msr_panic("the system's secure random generator (/dev/urandom) can't be read", 0);
#endif
}
/* n secure random bytes */
MSR_FN msr_txt msr_random_secure(int64_t n) {
    if (n <= 0) return MSR_LIT("", 0);
    if (n > (1 << 24)) msr_panicf(0, "secure_bytes(%" PRId64 "): at most 16 MB at a time", n);
    unsigned char *b = msr_alloc((size_t)n);
    msr_secure_fill(b, (size_t)n);
    msr_txt t = msr_txt_from((const char *)b, n);
    msr_free(b);
    return t;
}
/* n secure random bytes as 2n hex digits */
MSR_FN msr_txt msr_random_token(int64_t n) {
    if (n <= 0) return MSR_LIT("", 0);
    if (n > (1 << 20)) msr_panicf(0, "token(%" PRId64 "): at most 1 MB at a time", n);
    unsigned char *b = msr_alloc((size_t)n);
    char *h = msr_alloc((size_t)n * 2);
    msr_secure_fill(b, (size_t)n);
    for (int64_t i = 0; i < n; i++) {
        h[2 * i] = "0123456789abcdef"[b[i] >> 4];
        h[2 * i + 1] = "0123456789abcdef"[b[i] & 15];
    }
    msr_txt t = msr_txt_from(h, 2 * n);
    msr_free(b);
    msr_free(h);
    return t;
}
/* bytes as lowercase hex digits (lib/hash.msr) */
MSR_FN msr_txt msr_txt_hex(msr_txt s) {
    if (s.len <= 0) return MSR_LIT("", 0);
    char *h = msr_alloc((size_t)s.len * 2);
    for (int64_t i = 0; i < s.len; i++) {
        unsigned char b = (unsigned char)s.ptr[i];
        h[2 * i] = "0123456789abcdef"[b >> 4];
        h[2 * i + 1] = "0123456789abcdef"[b & 15];
    }
    msr_txt t = msr_txt_from(h, 2 * (int64_t)s.len);
    msr_free(h);
    return t;
}
/* CRC-32 (the zip / gzip / PNG one), a byte at a time from a table */
MSR_FN int64_t msr_txt_crc32(msr_txt s) {
    static uint32_t table[256];
    static int ready; /* (the same table every time: a race only fills it twice) */
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (int32_t i = 0; i < s.len; i++) c = table[(c ^ (unsigned char)s.ptr[i]) & 0xFF] ^ (c >> 8);
    return (int64_t)(c ^ 0xFFFFFFFFu);
}
/* equal bytes, in a time that doesn't depend on where they differ (secrets) */
MSR_FN bool msr_txt_same(msr_txt a, msr_txt b) {
    if (a.len != b.len) return false;
    unsigned char d = 0;
    for (int32_t i = 0; i < a.len; i++) d |= (unsigned char)(a.ptr[i] ^ b.ptr[i]);
    return d == 0;
}

/* ---- bytes (lib/bytes.msr): numbers as bytes, and back ---- */
MSR_FN msr_txt msr_bytes_put_int(int64_t v, int64_t size, bool big) {
    unsigned char b[8];
    if (size < 1 || size > 8) size = 8;
    for (int64_t i = 0; i < size; i++) b[big ? size - 1 - i : i] = (unsigned char)((uint64_t)v >> (8 * i));
    return msr_txt_from((const char *)b, size);
}
MSR_FN int64_t msr_bytes_get_int(msr_txt d, int64_t pos, int64_t size, bool big, bool is_signed) {
    msr_native_failed = false;
    if (size < 1 || size > 8 || pos < 0 || pos + size > d.len) {
        msr_native_fail("can't read %" PRId64 " bytes at %" PRId64 ": the data has %d", size, pos, (int)d.len);
        return 0;
    }
    const unsigned char *b = (const unsigned char *)d.ptr + pos;
    uint64_t v = 0;
    for (int64_t i = 0; i < size; i++) v |= (uint64_t)b[big ? size - 1 - i : i] << (8 * i);
    if (is_signed && size < 8 && ((v >> (8 * size - 1)) & 1)) v |= ~0ull << (8 * size);
    return (int64_t)v;
}
MSR_FN msr_txt msr_bytes_put_float(double x, int64_t size, bool big) {
    uint64_t bits;
    if (size == 4) {
        float f = (float)x;
        uint32_t u;
        memcpy(&u, &f, 4);
        bits = u;
    } else {
        memcpy(&bits, &x, 8);
        size = 8;
    }
    return msr_bytes_put_int((int64_t)bits, size, big);
}
MSR_FN double msr_bytes_get_float(msr_txt d, int64_t pos, int64_t size, bool big) {
    if (size != 4) size = 8;
    uint64_t bits = (uint64_t)msr_bytes_get_int(d, pos, size, big, false);
    if (size == 4) {
        uint32_t u = (uint32_t)bits;
        float f;
        memcpy(&f, &u, 4);
        return f;
    }
    double x;
    memcpy(&x, &bits, 8);
    return x;
}

/* ---- term (lib/term.msr): the terminal ---- */
#ifdef _WIN32
typedef struct {
    short x, y;
} msr_coord;
typedef struct {
    msr_coord size, cursor;
    unsigned short attrs;
    short left, top, right, bottom;
    msr_coord max;
} msr_csbi;
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall GetConsoleMode(void *, unsigned long *);
__declspec(dllimport) int __stdcall SetConsoleMode(void *, unsigned long);
__declspec(dllimport) int __stdcall GetConsoleScreenBufferInfo(void *, msr_csbi *);
int __cdecl _isatty(int);
unsigned short __cdecl _getwch(void);
#elif !defined(__wasi__) /* WebAssembly (WASI) has no terminal control */
#include <sys/ioctl.h>
#include <termios.h>
#endif
/* Is fd (0 stdin, 1 stdout, 2 stderr) a terminal? On Windows an output
   terminal is also switched to understanding ANSI escapes (colors). */
MSR_FN bool msr_term_is_tty(int64_t fd) {
    if (fd < 0 || fd > 2) return false;
#ifdef _WIN32
    if (!_isatty((int)fd)) return false;
    if (fd > 0) {
        void *h = GetStdHandle(fd == 1 ? (unsigned long)-11 : (unsigned long)-12);
        unsigned long mode;
        if (GetConsoleMode(h, &mode)) SetConsoleMode(h, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
    }
    return true;
#else
    return isatty((int)fd) != 0;
#endif
}
/* s on stdout with no newline, at once (after what print wrote) */
MSR_FN void msr_term_write(msr_txt s) {
    if (s.len) fwrite(s.ptr, 1, (size_t)s.len, stdout);
    fflush(stdout);
}
/* the terminal's columns (or rows); 0 when stdout isn't one */
MSR_FN int64_t msr_term_size(bool rows) {
#ifdef _WIN32
    msr_csbi i;
    if (!GetConsoleScreenBufferInfo(GetStdHandle((unsigned long)-11), &i)) return 0;
    return rows ? i.bottom - i.top + 1 : i.right - i.left + 1;
#elif defined(__wasi__)
    return msr_ws_host(MSR_WS_TERM, rows, NULL, 0, NULL, 0);
#else
    struct winsize w;
    if (ioctl(1, TIOCGWINSZ, &w) != 0) return 0;
    return rows ? w.ws_row : w.ws_col;
#endif
}
/* One key pressed, without waiting for Enter or showing it: the character
   typed, or up down left right home end delete page_up page_down enter esc
   backspace tab, or ctrl+a ... ctrl+z; "" at the end of input. */
static msr_txt msr_key_name(const char *n) { return msr_txt_from(n, (int64_t)strlen(n)); }
static msr_txt msr_key_ctrl(int c) {
    if (c == 9) return msr_key_name("tab");
    if (c == 13 || c == 10) return msr_key_name("enter");
    if (c == 8 || c == 127) return msr_key_name("backspace");
    if (c == 27) return msr_key_name("esc");
    if (c >= 1 && c <= 26) {
        char n[8] = "ctrl+a";
        n[5] = (char)('a' + c - 1);
        return msr_key_name(n);
    }
    return MSR_LIT("", 0);
}
MSR_FN msr_txt msr_term_read_key(void) {
    fflush(stdout);
#ifdef _WIN32
    unsigned short c = _getwch();
    if (c == 0 || c == 0xE0) {
        unsigned short k = _getwch();
        const char *n = k == 72 ? "up" : k == 80 ? "down" : k == 75 ? "left" : k == 77 ? "right" : k == 71 ? "home" : k == 79 ? "end"
                      : k == 83 ? "delete" : k == 73 ? "page_up" : k == 81 ? "page_down" : "";
        return msr_key_name(n);
    }
    if (c < 32 || c == 127) return msr_key_ctrl(c);
    char u[4];
    int n = c < 0x80 ? (u[0] = (char)c, 1) : c < 0x800 ? (u[0] = (char)(0xC0 | c >> 6), u[1] = (char)(0x80 | (c & 63)), 2)
                                                        : (u[0] = (char)(0xE0 | c >> 12), u[1] = (char)(0x80 | ((c >> 6) & 63)), u[2] = (char)(0x80 | (c & 63)), 3);
    return msr_txt_from(u, n);
#elif defined(__wasi__)
    /* a terminal: the runner reads one key in raw mode, its bytes (a character, or an escape sequence) */
    unsigned char b[16];
    int32_t got = msr_ws_host(MSR_WS_KEY, 0, NULL, 0, b, (int32_t)sizeof b);
    if (got == -2) { /* not a terminal: one character as it comes */
        if (read(0, b, 1) != 1) return MSR_LIT("", 0);
        int more = b[0] >= 0xF0 ? 3 : b[0] >= 0xE0 ? 2 : b[0] >= 0xC0 ? 1 : 0;
        got = 1;
        while (more-- > 0 && read(0, b + got, 1) == 1) got++;
    }
    if (got <= 0) return MSR_LIT("", 0);
    if (b[0] == 27 && got == 1) return msr_key_name("esc");
    if (b[0] == 27) {
        char k = got >= 3 && (b[1] == '[' || b[1] == 'O') ? (char)b[2] : 0;
        const char *n = k == 'A' ? "up" : k == 'B' ? "down" : k == 'C' ? "right" : k == 'D' ? "left" : k == 'H' ? "home" : k == 'F' ? "end"
                      : k == '3' ? "delete" : k == '5' ? "page_up" : k == '6' ? "page_down" : k == '1' ? "home" : k == '4' ? "end" : "";
        return msr_key_name(n);
    }
    if (b[0] < 32 || b[0] == 127) return msr_key_ctrl(b[0]);
    int n = b[0] >= 0xF0 ? 4 : b[0] >= 0xE0 ? 3 : b[0] >= 0xC0 ? 2 : 1;
    return msr_txt_from((const char *)b, n < got ? n : got);
#else
    struct termios old, raw;
    bool tty = tcgetattr(0, &old) == 0;
    if (tty) {
        raw = old;
        raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
        raw.c_iflag &= ~(tcflag_t)(IXON | ICRNL);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(0, TCSANOW, &raw);
    }
    unsigned char b[8];
    msr_txt r = MSR_LIT("", 0);
    ssize_t got = read(0, b, 1);
    if (got == 1 && b[0] == 27 && tty) { /* an escape sequence, or Esc alone */
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 1; /* 0.1 s */
        tcsetattr(0, TCSANOW, &raw);
        ssize_t m = read(0, b + 1, 4);
        if (m <= 0) r = msr_key_name("esc");
        else if (b[1] == '[' || b[1] == 'O') {
            char k = m >= 2 ? (char)b[2] : 0;
            const char *n = k == 'A' ? "up" : k == 'B' ? "down" : k == 'C' ? "right" : k == 'D' ? "left" : k == 'H' ? "home" : k == 'F' ? "end"
                          : k == '3' ? "delete" : k == '5' ? "page_up" : k == '6' ? "page_down" : k == '1' ? "home" : k == '4' ? "end" : "";
            r = msr_key_name(n);
        }
    } else if (got == 1 && (b[0] < 32 || b[0] == 127)) {
        r = msr_key_ctrl(b[0]);
    } else if (got == 1) { /* a character: its other bytes too */
        int more = b[0] >= 0xF0 ? 3 : b[0] >= 0xE0 ? 2 : b[0] >= 0xC0 ? 1 : 0;
        int n = 1;
        while (more-- > 0 && read(0, b + n, 1) == 1) n++;
        r = msr_txt_from((const char *)b, n);
    }
    if (tty) tcsetattr(0, TCSANOW, &old);
    return r;
#endif
}

/* ---- compression (lib/gzip.msr, lib/zip.msr): DEFLATE, RFC 1951 ----
   Written for Messer: inflate reads any DEFLATE stream (stored, fixed and
   dynamic Huffman blocks); deflate finds repeats with hash chains (lazy
   matching, one step) and writes each block whichever way is smallest:
   its own Huffman codes, the fixed ones, or stored. Compiled into programs
   that use these modules (MSR_ZIP). */
#ifdef MSR_ZIP
static MSR_TLS int64_t msr_z_used; /* inflate: the input bytes the stream took */

/* ---- inflate ---- */
typedef struct {
    const uint8_t *in;
    int64_t n, pos;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    int64_t olen, ocap, limit;
    int err; /* 0, or why it stopped */
} msr_zi;
enum { MSR_ZE_EOF = 1, MSR_ZE_BAD, MSR_ZE_LIMIT };
typedef struct {
    short count[16];
    short symbol[320];
} msr_zhuff;

static int msr_zi_bits(msr_zi *z, int need) {
    uint32_t v = z->bitbuf;
    while (z->bitcnt < need) {
        if (z->pos >= z->n) {
            z->err = MSR_ZE_EOF;
            return 0;
        }
        v |= (uint32_t)z->in[z->pos++] << z->bitcnt;
        z->bitcnt += 8;
    }
    z->bitbuf = v >> need;
    z->bitcnt -= need;
    return (int)(v & ((1u << need) - 1));
}
/* canonical Huffman decoding, a bit at a time */
static int msr_zi_decode(msr_zi *z, const msr_zhuff *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= msr_zi_bits(z, 1);
        if (z->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    z->err = MSR_ZE_BAD;
    return -1;
}
/* the decoding table for n code lengths; < 0: over-subscribed, > 0: incomplete */
static int msr_zi_build(msr_zhuff *h, const short *length, int n) {
    short offs[16];
    for (int len = 0; len < 16; len++) h->count[len] = 0;
    for (int s = 0; s < n; s++) h->count[length[s]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len < 16; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (int s = 0; s < n; s++)
        if (length[s]) h->symbol[offs[length[s]]++] = (short)s;
    return left;
}
static void msr_zi_put(msr_zi *z, uint8_t b) {
    if (z->olen >= z->limit) {
        z->err = MSR_ZE_LIMIT;
        return;
    }
    if (z->olen == z->ocap) {
        int64_t cap = z->ocap ? z->ocap * 2 : 4096;
        if (cap > z->limit) cap = z->limit;
        z->out = msr_realloc(z->out, (size_t)cap);
        z->ocap = cap;
    }
    z->out[z->olen++] = b;
}
static const short msr_z_lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const short msr_z_lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const short msr_z_dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const short msr_z_dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void msr_zi_codes(msr_zi *z, const msr_zhuff *lc, const msr_zhuff *dc) {
    for (;;) {
        int sym = msr_zi_decode(z, lc);
        if (z->err) return;
        if (sym < 256) {
            msr_zi_put(z, (uint8_t)sym);
            if (z->err) return;
        } else if (sym == 256) {
            return;
        } else {
            sym -= 257;
            if (sym >= 29) {
                z->err = MSR_ZE_BAD;
                return;
            }
            int len = msr_z_lbase[sym] + msr_zi_bits(z, msr_z_lext[sym]);
            int ds = msr_zi_decode(z, dc);
            if (z->err) return;
            if (ds >= 30) {
                z->err = MSR_ZE_BAD;
                return;
            }
            int64_t dist = msr_z_dbase[ds] + msr_zi_bits(z, msr_z_dext[ds]);
            if (z->err) return;
            if (dist > z->olen) {
                z->err = MSR_ZE_BAD;
                return;
            }
            for (int i = 0; i < len; i++) {
                msr_zi_put(z, z->out[z->olen - dist]);
                if (z->err) return;
            }
        }
    }
}
static void msr_zi_dynamic(msr_zi *z) {
    static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    short lengths[320];
    msr_zhuff lc, dc;
    int nlen = msr_zi_bits(z, 5) + 257, ndist = msr_zi_bits(z, 5) + 1, ncode = msr_zi_bits(z, 4) + 4;
    if (z->err) return;
    if (nlen > 286 || ndist > 30) {
        z->err = MSR_ZE_BAD;
        return;
    }
    int i = 0;
    for (; i < ncode; i++) lengths[order[i]] = (short)msr_zi_bits(z, 3);
    for (; i < 19; i++) lengths[order[i]] = 0;
    if (z->err) return;
    if (msr_zi_build(&lc, lengths, 19) != 0) {
        z->err = MSR_ZE_BAD;
        return;
    }
    for (i = 0; i < nlen + ndist;) {
        int sym = msr_zi_decode(z, &lc);
        if (z->err) return;
        if (sym < 16) {
            lengths[i++] = (short)sym;
            continue;
        }
        short len = 0;
        int rep;
        if (sym == 16) {
            if (i == 0) {
                z->err = MSR_ZE_BAD;
                return;
            }
            len = lengths[i - 1];
            rep = 3 + msr_zi_bits(z, 2);
        } else if (sym == 17) {
            rep = 3 + msr_zi_bits(z, 3);
        } else {
            rep = 11 + msr_zi_bits(z, 7);
        }
        if (z->err) return;
        if (i + rep > nlen + ndist) {
            z->err = MSR_ZE_BAD;
            return;
        }
        while (rep--) lengths[i++] = len;
    }
    if (lengths[256] == 0) { /* no end-of-block code */
        z->err = MSR_ZE_BAD;
        return;
    }
    int e = msr_zi_build(&lc, lengths, nlen);
    if (e < 0 || (e > 0 && nlen - lc.count[0] != 1)) {
        z->err = MSR_ZE_BAD;
        return;
    }
    e = msr_zi_build(&dc, lengths + nlen, ndist);
    if (e < 0 || (e > 0 && ndist - dc.count[0] != 1)) {
        z->err = MSR_ZE_BAD;
        return;
    }
    msr_zi_codes(z, &lc, &dc);
}
static void msr_zi_fixed(msr_zi *z) {
    static msr_zhuff lc, dc;
    static int built; /* (the same tables every time: a race only writes them twice) */
    if (!built) {
        short l[320];
        int s = 0;
        for (; s < 144; s++) l[s] = 8;
        for (; s < 256; s++) l[s] = 9;
        for (; s < 280; s++) l[s] = 7;
        for (; s < 288; s++) l[s] = 8;
        msr_zi_build(&lc, l, 288);
        for (s = 0; s < 30; s++) l[s] = 5;
        msr_zi_build(&dc, l, 30);
        built = 1;
    }
    msr_zi_codes(z, &lc, &dc);
}
/* The DEFLATE stream at data[start..]: what it unpacks to (at most limit
   bytes). msr_z_used is set to the bytes the stream took. Fails on bad data. */
MSR_FN msr_txt msr_z_inflate(msr_txt data, int64_t start, int64_t limit) {
    msr_native_failed = false;
    msr_z_used = 0;
    if (start < 0 || start > data.len) start = data.len;
    msr_zi z = {(const uint8_t *)data.ptr + start, data.len - start, 0, 0, 0, NULL, 0, 0, limit > 0 ? limit : 1, 0};
    int last = 0;
    while (!last && !z.err) {
        last = msr_zi_bits(&z, 1);
        int type = msr_zi_bits(&z, 2);
        if (z.err) break;
        if (type == 0) { /* stored */
            z.bitbuf = 0;
            z.bitcnt = 0;
            if (z.pos + 4 > z.n) {
                z.err = MSR_ZE_EOF;
                break;
            }
            unsigned len = z.in[z.pos] | (unsigned)z.in[z.pos + 1] << 8, nlen = z.in[z.pos + 2] | (unsigned)z.in[z.pos + 3] << 8;
            z.pos += 4;
            if (len != (~nlen & 0xFFFF)) {
                z.err = MSR_ZE_BAD;
                break;
            }
            if (z.pos + len > z.n) {
                z.err = MSR_ZE_EOF;
                break;
            }
            for (unsigned k = 0; k < len && !z.err; k++) msr_zi_put(&z, z.in[z.pos + k]);
            z.pos += len;
        } else if (type == 1) {
            msr_zi_fixed(&z);
        } else if (type == 2) {
            msr_zi_dynamic(&z);
        } else {
            z.err = MSR_ZE_BAD;
        }
    }
    if (z.err) {
        msr_free(z.out);
        msr_native_fail(z.err == MSR_ZE_LIMIT ? "the data unpacks to more than %" PRId64 " bytes (raise the limit if that's expected)"
                        : z.err == MSR_ZE_EOF  ? "the compressed data is cut short"
                                               : "this isn't valid compressed data",
                        limit);
        return MSR_LIT("", 0);
    }
    msr_z_used = start + z.pos;
    msr_txt t = msr_txt_from((const char *)z.out, z.olen);
    msr_free(z.out);
    return t;
}
MSR_FN int64_t msr_z_used_bytes(void) { return msr_z_used; } /* where the last inflate stopped */

/* ---- deflate ---- */
typedef struct {
    uint8_t *buf;
    int64_t len, cap;
    uint64_t bits;
    int nbits;
} msr_zw;
static void msr_zw_put(msr_zw *w, uint32_t v, int n) {
    w->bits |= (uint64_t)v << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 4096;
            w->buf = msr_realloc(w->buf, (size_t)w->cap);
        }
        w->buf[w->len++] = (uint8_t)w->bits;
        w->bits >>= 8;
        w->nbits -= 8;
    }
}
static void msr_zw_align(msr_zw *w) {
    if (w->nbits) msr_zw_put(w, 0, 8 - w->nbits);
}
/* Huffman code lengths (at most maxlen bits) for n symbols with these
   frequencies: a Huffman tree's depths, then lengths past maxlen folded back
   so the code stays complete (the most frequent symbols get the shortest). */
static void msr_zw_lengths(const uint32_t *freq, int n, int maxlen, uint8_t *len) {
    int sym[320], m = 0;
    for (int i = 0; i < n; i++) {
        len[i] = 0;
        if (freq[i]) sym[m++] = i;
    }
    if (m == 0) return;
    if (m == 1) {
        len[sym[0]] = 1;
        return;
    }
    for (int i = 1; i < m; i++) { /* by frequency, rarest first (insertion sort: n <= 288) */
        int s = sym[i], j = i;
        while (j > 0 && freq[sym[j - 1]] > freq[s]) {
            sym[j] = sym[j - 1];
            j--;
        }
        sym[j] = s;
    }
    /* the two-queue Huffman construction: leaves (sorted) and internal nodes (made in order) */
    uint64_t w[640];
    int parent[640], nodes = m, li = 0, ni = m;
    for (int i = 0; i < m; i++) w[i] = freq[sym[i]];
    for (int k = 0; k < m - 1; k++) {
        int a, b;
        a = (li < m && (ni >= nodes || w[li] <= w[ni])) ? li++ : ni++;
        b = (li < m && (ni >= nodes || w[li] <= w[ni])) ? li++ : ni++;
        w[nodes] = w[a] + w[b];
        parent[a] = parent[b] = nodes;
        nodes++;
    }
    int depth[640], hist[64] = {0};
    depth[nodes - 1] = 0;
    for (int i = nodes - 2; i >= 0; i--) depth[i] = depth[parent[i]] + 1;
    for (int i = 0; i < m; i++) hist[depth[i] > maxlen ? maxlen : depth[i]]++;
    uint32_t total = 0;
    for (int i = 1; i <= maxlen; i++) total += (uint32_t)hist[i] << (maxlen - i);
    while (total > (1u << maxlen)) { /* over-full after clamping: lengthen a shorter code */
        hist[maxlen]--;
        for (int i = maxlen - 1; i > 0; i--)
            if (hist[i]) {
                hist[i]--;
                hist[i + 1] += 2;
                break;
            }
        total--;
    }
    int k = m; /* the most frequent (last) get the shortest */
    for (int l = 1; l <= maxlen; l++)
        for (int c = hist[l]; c > 0; c--) len[sym[--k]] = (uint8_t)l;
}
/* canonical codes for lengths, bit-reversed for writing LSB first */
static void msr_zw_codes(const uint8_t *len, int n, uint16_t *code) {
    int count[16] = {0}, next[16];
    for (int i = 0; i < n; i++) count[len[i]]++;
    count[0] = 0;
    int c = 0;
    for (int b = 1; b < 16; b++) {
        c = (c + count[b - 1]) << 1;
        next[b] = c;
    }
    for (int i = 0; i < n; i++) {
        int l = len[i];
        if (!l) continue;
        int v = next[l]++, r = 0;
        for (int b = 0; b < l; b++) r |= ((v >> b) & 1) << (l - 1 - b);
        code[i] = (uint16_t)r;
    }
}
static int msr_z_lcode(int len) { /* match length -> length symbol index (0..28) */
    int i = 0;
    while (i < 28 && msr_z_lbase[i + 1] <= len) i++;
    return i;
}
static int msr_z_dcode(int dist) {
    int i = 0;
    while (i < 29 && msr_z_dbase[i + 1] <= dist) i++;
    return i;
}
/* one block: syms (literal: <256, end; match: 256 + length index, with its
   length and distance), raw bytes [from, to) of the input */
typedef struct {
    uint16_t sym, len;
    uint16_t dist;
} msr_zsym;
static void msr_zw_block(msr_zw *w, const msr_zsym *s, int ns, const uint8_t *raw, int64_t from, int64_t to, bool last) {
    uint32_t lf[288] = {0}, df[30] = {0};
    for (int i = 0; i < ns; i++) {
        if (s[i].sym < 256) {
            lf[s[i].sym]++;
        } else {
            lf[257 + msr_z_lcode(s[i].len)]++;
            df[msr_z_dcode(s[i].dist)]++;
        }
    }
    lf[256] = 1;
    uint8_t ll[288], dl[30];
    msr_zw_lengths(lf, 286, 15, ll);
    msr_zw_lengths(df, 30, 15, dl);
    int used = 0;
    for (int i = 0; i < 30; i++) used += dl[i] != 0;
    if (used < 2) { /* a complete distance code (two codes of 1 bit), whatever decoder reads it: the one used, if any, and another */
        int one = -1;
        for (int i = 0; i < 30; i++)
            if (dl[i]) one = i;
        for (int i = 0; i < 30; i++) dl[i] = 0;
        if (one < 0) one = 0;
        dl[one] = 1;
        dl[one == 0 ? 1 : 0] = 1;
    }
    if (ll[256] == 0) ll[256] = 1; /* (never: the end is always counted) */
    int nl = 286, nd = 30;
    while (nl > 257 && !ll[nl - 1]) nl--;
    while (nd > 1 && !dl[nd - 1]) nd--;
    /* the code lengths, run-length coded (16 17 18) */
    uint8_t all[320], rl[320], rx[320];
    int na = 0, nr = 0;
    for (int i = 0; i < nl; i++) all[na++] = ll[i];
    for (int i = 0; i < nd; i++) all[na++] = dl[i];
    for (int i = 0; i < na;) {
        int v = all[i], run = 1;
        while (i + run < na && all[i + run] == v) run++;
        if (v == 0 && run >= 3) {
            int r = run > 138 ? 138 : run;
            rl[nr] = r >= 11 ? 18 : 17;
            rx[nr++] = (uint8_t)(r >= 11 ? r - 11 : r - 3);
            i += r;
        } else if (v != 0 && run >= 4) {
            rl[nr] = (uint8_t)v;
            rx[nr++] = 0;
            int r = run - 1 > 6 ? 6 : run - 1;
            rl[nr] = 16;
            rx[nr++] = (uint8_t)(r - 3);
            i += 1 + r;
        } else {
            rl[nr] = (uint8_t)v;
            rx[nr++] = 0;
            i++;
        }
    }
    uint32_t cf[19] = {0};
    for (int i = 0; i < nr; i++) cf[rl[i]]++;
    uint8_t cl[19];
    msr_zw_lengths(cf, 19, 7, cl);
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int nc = 19;
    while (nc > 4 && !cl[order[nc - 1]]) nc--;
    /* sizes in bits: dynamic, fixed, stored */
    uint64_t dyn = 3 + 14 + 3 * (uint64_t)nc, fix = 3;
    for (int i = 0; i < nr; i++) dyn += cl[rl[i]] + (rl[i] == 16 ? 2 : rl[i] == 17 ? 3 : rl[i] == 18 ? 7 : 0);
    for (int i = 0; i < 286; i++) {
        dyn += (uint64_t)lf[i] * ll[i];
        fix += (uint64_t)lf[i] * (i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
    }
    for (int i = 0; i < 30; i++) {
        uint64_t extra = (uint64_t)df[i] * (uint64_t)msr_z_dext[i];
        dyn += (uint64_t)df[i] * dl[i] + extra;
        fix += (uint64_t)df[i] * 5 + extra;
    }
    for (int i = 0; i < 29; i++) {
        dyn += (uint64_t)lf[257 + i] * (uint64_t)msr_z_lext[i];
        fix += (uint64_t)lf[257 + i] * (uint64_t)msr_z_lext[i];
    }
    uint64_t stored = 3 + 7 + 32 + 8 * (uint64_t)(to - from) + 32 * (uint64_t)((to - from) / 65535);
    if (stored < dyn && stored < fix) {
        for (int64_t p = from; p < to || p == from;) {
            int64_t n = to - p > 65535 ? 65535 : to - p;
            msr_zw_put(w, (last && p + n >= to) ? 1 : 0, 1);
            msr_zw_put(w, 0, 2);
            msr_zw_align(w);
            msr_zw_put(w, (uint32_t)n, 16);
            msr_zw_put(w, (uint32_t)(~n & 0xFFFF), 16);
            for (int64_t k = 0; k < n; k++) msr_zw_put(w, raw[p + k], 8);
            p += n;
            if (p >= to) break;
        }
        return;
    }
    uint16_t lcode[288], dcode[30];
    if (fix <= dyn) {
        for (int i = 0; i < 288; i++) ll[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        for (int i = 0; i < 30; i++) dl[i] = 5;
        msr_zw_codes(ll, 288, lcode);
        msr_zw_codes(dl, 30, dcode);
        msr_zw_put(w, last, 1);
        msr_zw_put(w, 1, 2);
    } else {
        uint16_t ccode[19];
        msr_zw_codes(ll, 286, lcode);
        msr_zw_codes(dl, 30, dcode);
        msr_zw_codes(cl, 19, ccode);
        msr_zw_put(w, last, 1);
        msr_zw_put(w, 2, 2);
        msr_zw_put(w, (uint32_t)(nl - 257), 5);
        msr_zw_put(w, (uint32_t)(nd - 1), 5);
        msr_zw_put(w, (uint32_t)(nc - 4), 4);
        for (int i = 0; i < nc; i++) msr_zw_put(w, cl[order[i]], 3);
        for (int i = 0; i < nr; i++) {
            msr_zw_put(w, ccode[rl[i]], cl[rl[i]]);
            if (rl[i] == 16) msr_zw_put(w, rx[i], 2);
            else if (rl[i] == 17) msr_zw_put(w, rx[i], 3);
            else if (rl[i] == 18) msr_zw_put(w, rx[i], 7);
        }
    }
    for (int i = 0; i < ns; i++) {
        if (s[i].sym < 256) {
            msr_zw_put(w, lcode[s[i].sym], ll[s[i].sym]);
        } else {
            int li = msr_z_lcode(s[i].len), di = msr_z_dcode(s[i].dist);
            msr_zw_put(w, lcode[257 + li], ll[257 + li]);
            if (msr_z_lext[li]) msr_zw_put(w, (uint32_t)(s[i].len - msr_z_lbase[li]), msr_z_lext[li]);
            msr_zw_put(w, dcode[di], dl[di]);
            if (msr_z_dext[di]) msr_zw_put(w, (uint32_t)(s[i].dist - msr_z_dbase[di]), msr_z_dext[di]);
        }
    }
    msr_zw_put(w, lcode[256], ll[256]);
}
#define MSR_Z_HASH (1 << 15)
#define MSR_Z_WINDOW 32768
#define MSR_Z_BLOCK 16384
/* data compressed as one DEFLATE stream; level 0 (stored) to 9 (smallest) */
MSR_FN msr_txt msr_z_deflate(msr_txt data, int64_t level) {
    const uint8_t *in = (const uint8_t *)data.ptr;
    int64_t n = data.len;
    if (level < 0) level = 0;
    if (level > 9) level = 9;
    static const int chains[10] = {0, 4, 8, 16, 32, 64, 128, 256, 1024, 4096};
    int chain = chains[level];
    int32_t *head = msr_alloc(sizeof(int32_t) * MSR_Z_HASH);
    int32_t *prev = msr_alloc(sizeof(int32_t) * MSR_Z_WINDOW);
    for (int i = 0; i < MSR_Z_HASH; i++) head[i] = -1;
    msr_zsym *syms = msr_alloc(sizeof(msr_zsym) * (MSR_Z_BLOCK + 2));
    msr_zw w = {0};
    int ns = 0;
    int64_t block_from = 0, p = 0;
#define MSR_Z_H(q) ((((uint32_t)in[q] << 10) ^ ((uint32_t)in[(q) + 1] << 5) ^ in[(q) + 2]) & (MSR_Z_HASH - 1))
    /* the longest match for position q (length, or 0), its distance in *dist */
    while (p < n) {
        int best = 0, bdist = 0;
        if (chain && p + 3 <= n) {
            uint32_t h = MSR_Z_H(p);
            int64_t c = head[h];
            int tries = chain;
            int64_t maxl = n - p > 258 ? 258 : n - p;
            while (c >= 0 && p - c <= MSR_Z_WINDOW && tries-- > 0) {
                if (in[c + best] == in[p + best] && in[c] == in[p]) {
                    int l = 0;
                    while (l < maxl && in[c + l] == in[p + l]) l++;
                    if (l > best) {
                        best = l;
                        bdist = (int)(p - c);
                        if (l == maxl) break;
                    }
                }
                int64_t nc = prev[c % MSR_Z_WINDOW];
                if (nc >= c) break;
                c = nc;
            }
            prev[p % MSR_Z_WINDOW] = head[h];
            head[h] = (int32_t)p;
        }
        if (best >= 3 && best < 32 && level >= 4 && p + 4 <= n) { /* lazy: is the match starting at the next byte longer? */
            uint32_t h = MSR_Z_H(p + 1);
            int64_t c = head[h];
            int tries = chain / 2 + 1, better = 0;
            int64_t maxl = n - p - 1 > 258 ? 258 : n - p - 1;
            while (c >= 0 && p + 1 - c <= MSR_Z_WINDOW && tries-- > 0 && !better) {
                if (c < p + 1 && in[c] == in[p + 1]) {
                    int l = 0;
                    while (l < maxl && in[c + l] == in[p + 1 + l]) l++;
                    if (l > best + 1) better = 1;
                }
                int64_t nc = prev[c % MSR_Z_WINDOW];
                if (nc >= c) break;
                c = nc;
            }
            if (better) best = 0;
        }
        if (best >= 3) {
            syms[ns].sym = 256;
            syms[ns].len = (uint16_t)best;
            syms[ns].dist = (uint16_t)bdist;
            ns++;
            for (int64_t k = p + 1; k < p + best && k + 3 <= n; k++) { /* the matched bytes go into the chains too */
                uint32_t h = MSR_Z_H(k);
                prev[k % MSR_Z_WINDOW] = head[h];
                head[h] = (int32_t)k;
            }
            p += best;
        } else {
            syms[ns].sym = in[p];
            syms[ns].len = 0;
            syms[ns].dist = 0;
            ns++;
            p++;
        }
        if (ns >= MSR_Z_BLOCK) {
            msr_zw_block(&w, syms, ns, in, block_from, p, p >= n);
            block_from = p;
            ns = 0;
        }
    }
#undef MSR_Z_H
    if (ns > 0 || n == 0 || block_from < n) msr_zw_block(&w, syms, ns, in, block_from, n, true);
    else if (w.len == 0) msr_zw_block(&w, syms, 0, in, n, n, true);
    msr_zw_align(&w);
    msr_txt t = msr_txt_from((const char *)w.buf, w.len);
    msr_free(w.buf);
    msr_free(head);
    msr_free(prev);
    msr_free(syms);
    return t;
}
/* Adler-32 (the zlib format's check) */
MSR_FN int64_t msr_z_adler32(msr_txt s) {
    uint32_t a = 1, b = 0;
    for (int32_t i = 0; i < s.len;) {
        int32_t end = s.len - i > 5552 ? i + 5552 : s.len;
        for (; i < end; i++) {
            a += (uint8_t)s.ptr[i];
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (int64_t)(b << 16 | a);
}
#endif

/* ---- hash and crypto (lib/hash.msr, lib/crypto.msr) ----
   mbedTLS, reached through the TLS library (runtime/messer_tls.c), which is
   linked into programs that use these and fills msr_crypto_hook in. */
#if defined(MSR_NET) || defined(MSR_CRYPTO)
typedef struct msr_crypto_api {
    int (*digest)(int alg, const unsigned char *d, size_t n, unsigned char *out);
    int (*hmac)(int alg, const unsigned char *k, size_t kn, const unsigned char *d, size_t n, unsigned char *out);
    int (*pbkdf2)(int alg, const unsigned char *pw, size_t pn, const unsigned char *salt, size_t sn, unsigned iterations,
                  unsigned char *out, size_t outn);
    int (*seal)(const unsigned char *key, const unsigned char *iv, const unsigned char *pt, size_t n, unsigned char *ct_tag);
    int (*open)(const unsigned char *key, const unsigned char *iv, const unsigned char *ct_tag, size_t n, unsigned char *pt);
} msr_crypto_api;
msr_crypto_api *msr_crypto_hook;
#if !defined(MSR_NET)
struct msr_tls_api *msr_tls_hook; /* the TLS library fills it in too (unused without the network) */
#endif
static bool msr_crypto_ready(void) {
    if (msr_crypto_hook) return true;
    msr_native_fail("hashing and encryption aren't available: this program was linked without Messer's crypto library");
    return false;
}
static const char *const msr_crypto_names[] = {"MD5", "SHA-1", "SHA-224", "SHA-256", "SHA-384", "SHA-512", "SHA3-256", "SHA3-512"};
/* the digest of data (raw bytes); alg: 0 MD5 ... 7 SHA3-512 (msr_crypto_api) */
MSR_FN msr_txt msr_crypto_digest(int64_t alg, msr_txt d) {
    msr_native_failed = false;
    unsigned char out[64];
    if (!msr_crypto_ready()) return MSR_LIT("", 0);
    int n = msr_crypto_hook->digest((int)alg, (const unsigned char *)d.ptr, (size_t)d.len, out);
    if (n < 0) {
        msr_native_fail("%s isn't available in this build", alg >= 0 && alg < 8 ? msr_crypto_names[alg] : "that hash");
        return MSR_LIT("", 0);
    }
    return msr_txt_from((const char *)out, n);
}
MSR_FN msr_txt msr_crypto_hmac(int64_t alg, msr_txt key, msr_txt d) {
    msr_native_failed = false;
    unsigned char out[64];
    if (!msr_crypto_ready()) return MSR_LIT("", 0);
    int n = msr_crypto_hook->hmac((int)alg, (const unsigned char *)key.ptr, (size_t)key.len, (const unsigned char *)d.ptr, (size_t)d.len, out);
    if (n < 0) {
        msr_native_fail("HMAC with %s isn't available in this build", alg >= 0 && alg < 8 ? msr_crypto_names[alg] : "that hash");
        return MSR_LIT("", 0);
    }
    return msr_txt_from((const char *)out, n);
}
/* PBKDF2-HMAC: len bytes from a password and a salt */
MSR_FN msr_txt msr_crypto_pbkdf2(int64_t alg, msr_txt pw, msr_txt salt, int64_t iterations, int64_t len) {
    msr_native_failed = false;
    if (!msr_crypto_ready()) return MSR_LIT("", 0);
    if (iterations < 1 || iterations > 100000000 || len < 1 || len > 1024) {
        msr_native_fail("PBKDF2 needs 1 to 100 million rounds and 1 to 1024 bytes");
        return MSR_LIT("", 0);
    }
    unsigned char out[1024];
    if (msr_crypto_hook->pbkdf2((int)alg, (const unsigned char *)pw.ptr, (size_t)pw.len, (const unsigned char *)salt.ptr, (size_t)salt.len,
                                (unsigned)iterations, out, (size_t)len) != 0) {
        msr_native_fail("PBKDF2 failed");
        return MSR_LIT("", 0);
    }
    return msr_txt_from((const char *)out, len);
}
/* AES-256-GCM with a fresh random nonce: nonce (12 bytes) + ciphertext + tag (16) */
MSR_FN msr_txt msr_crypto_seal(msr_txt key, msr_txt plain) {
    msr_native_failed = false;
    if (!msr_crypto_ready()) return MSR_LIT("", 0);
    if (key.len != 32) {
        msr_native_fail("a key is 32 bytes (crypto.new_key() makes one); this one has %d", (int)key.len);
        return MSR_LIT("", 0);
    }
    int64_t n = plain.len;
    unsigned char *out = msr_alloc((size_t)n + 28);
    msr_secure_fill(out, 12);
    if (msr_crypto_hook->seal((const unsigned char *)key.ptr, out, (const unsigned char *)plain.ptr, (size_t)n, out + 12) != 0) {
        msr_free(out);
        msr_native_fail("encryption failed");
        return MSR_LIT("", 0);
    }
    msr_txt t = msr_txt_from((const char *)out, n + 28);
    msr_free(out);
    return t;
}
MSR_FN msr_txt msr_crypto_open(msr_txt key, msr_txt sealed) {
    msr_native_failed = false;
    if (!msr_crypto_ready()) return MSR_LIT("", 0);
    if (key.len != 32) {
        msr_native_fail("a key is 32 bytes (crypto.new_key() makes one); this one has %d", (int)key.len);
        return MSR_LIT("", 0);
    }
    if (sealed.len < 28) {
        msr_native_fail("this isn't encrypted data (too short)");
        return MSR_LIT("", 0);
    }
    int64_t n = sealed.len - 28;
    unsigned char *out = msr_alloc((size_t)n + 1);
    const unsigned char *s = (const unsigned char *)sealed.ptr;
    if (msr_crypto_hook->open((const unsigned char *)key.ptr, s, s + 12, (size_t)n, out) != 0) {
        msr_free(out);
        msr_native_fail("can't decrypt: the key is wrong, or the data was changed");
        return MSR_LIT("", 0);
    }
    msr_txt t = msr_txt_from((const char *)out, n);
    msr_free(out);
    return t;
}
#endif

/* lo..hi (both included) from the secure generator, without bias */
MSR_FN int64_t msr_random_secure_between(int64_t lo, int64_t hi) {
    if (hi < lo) msr_panicf(0, "random range is empty (%" PRId64 " > %" PRId64 ")", lo, hi);
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1, r;
    if (span == 0) {
        msr_secure_fill((unsigned char *)&r, 8);
        return (int64_t)r;
    }
    uint64_t limit = UINT64_MAX - UINT64_MAX % span;
    do msr_secure_fill((unsigned char *)&r, 8);
    while (r >= limit);
    return (int64_t)((uint64_t)lo + r % span);
}

/* ---- the process ---- */

MSR_FN int64_t msr_arg_count(void) { return msr_argc; }
MSR_FN msr_txt msr_arg(int64_t i) {
    if (i < 0 || i >= msr_argc) return MSR_LIT("", 0);
    return msr_txt_from(msr_argv[i], (int64_t)strlen(msr_argv[i]));
}

MSR_FN msr_txt msr_getenv(msr_txt name) {
    msr_native_failed = false;
    char *n = msr_cstr(name);
    const char *v = getenv(n);
    if (!v) msr_native_fail("no environment variable '%s'", n);
    msr_free(n);
    return v ? msr_txt_from(v, (int64_t)strlen(v)) : MSR_LIT("", 0);
}

MSR_FN void msr_exit(int64_t code) {
    fflush(stdout);
    exit((int)code);
}

/* ---- JSON scanning (lib/json.msr): the byte loops, so the parser reads the
   text in place. Positions are byte offsets; errors come back as
   -(position + 2). ---- */

/* the byte at i (0..255), or -1 past the end */
MSR_FN int64_t msr_txt_byte_at(msr_txt s, int64_t i) {
    return i >= 0 && i < s.len ? (unsigned char)s.ptr[i] : -1;
}
/* a txt of one byte (0-255; url decoding, WebSocket frames): not chr(), which encodes a character */
MSR_FN msr_txt msr_txt_of_byte(int64_t b) {
    char c = (char)(unsigned char)(b & 0xff);
    char *p;
    msr_txt t = msr_txt_new(1, &p);
    p[0] = c;
    return t;
}

/* the first position at or after i that isn't JSON whitespace */
MSR_FN int64_t msr_json_ws(msr_txt s, int64_t i) {
    while (i < s.len) {
        char c = s.ptr[i];
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t') break;
        i++;
    }
    return i;
}

/* i is at a string's opening quote: the closing quote's position * 2, plus 1
   when the string has escapes; -1 if it never closes; -(pos + 2) for a raw
   control character at pos */
MSR_FN int64_t msr_json_str_end(msr_txt s, int64_t i) {
    int64_t esc = 0;
    const unsigned char *p = (const unsigned char *)s.ptr;
    for (int64_t j = i + 1; j < s.len; j++) {
        unsigned char c = p[j];
        if (c == '"') return j * 2 + esc;
        if (c == '\\') {
            esc = 1;
            j++;
            continue;
        }
        if (c < 0x20) return -(j + 2);
    }
    return -1;
}

/* i is at a number's first character: where it ends, or -(pos + 2) where it
   goes wrong (a leading zero followed by digits is wrong at the digits' end) */
MSR_FN int64_t msr_json_num_end(msr_txt s, int64_t i) {
    const char *p = s.ptr;
    int64_t n = s.len, j = i;
    if (j < n && p[j] == '-') j++;
    int64_t d = j;
    while (j < n && p[j] >= '0' && p[j] <= '9') j++;
    if (j == d || (j - d > 1 && p[d] == '0')) return -(j + 2);
    if (j < n && p[j] == '.') {
        j++;
        int64_t f = j;
        while (j < n && p[j] >= '0' && p[j] <= '9') j++;
        if (j == f) return -(j + 2);
    }
    if (j < n && (p[j] == 'e' || p[j] == 'E')) {
        j++;
        if (j < n && (p[j] == '+' || p[j] == '-')) j++;
        int64_t e = j;
        while (j < n && p[j] >= '0' && p[j] <= '9') j++;
        if (j == e) return -(j + 2);
    }
    return j;
}

static int msr_json_hex4(const char *p, int64_t n, int64_t at) {
    if (at + 4 > n) return -1;
    int v = 0;
    for (int k = 0; k < 4; k++) {
        char c = p[at + k];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        v = v * 16 + d;
    }
    return v;
}

/* The text between a and b (a string's inside) with its escapes undone. A
   bad escape fails (msr_native_fail) with its position as the message. */
MSR_FN msr_txt msr_json_unescape(msr_txt s, int64_t a, int64_t b) {
    msr_native_failed = false;
    const char *p = s.ptr;
    msr_sb sb = msr_sb_new();
    int64_t i = a;
    while (i < b) {
        int64_t run = i;
        while (i < b && p[i] != '\\') i++;
        if (i > run) msr_sb_putn(&sb, p + run, i - run);
        if (i >= b) break;
        char e = i + 1 < b ? p[i + 1] : 0;
        const char *one = NULL;
        switch (e) {
        case 'n': one = "\n"; break;
        case 't': one = "\t"; break;
        case 'r': one = "\r"; break;
        case 'b': one = "\b"; break;
        case 'f': one = "\f"; break;
        case '"': one = "\""; break;
        case '\\': one = "\\"; break;
        case '/': one = "/"; break;
        default: break;
        }
        if (one) {
            msr_sb_putn(&sb, one, 1);
            i += 2;
            continue;
        }
        if (e != 'u') {
            msr_native_fail("%" PRId64 " bad escape \\%c", i, e ? e : '?');
            msr_txt_release(msr_sb_finish(&sb));
            return MSR_LIT("", 0);
        }
        int c = msr_json_hex4(p, b, i + 2);
        if (c < 0) {
            msr_native_fail("%" PRId64 " bad \\u escape", i);
            msr_txt_release(msr_sb_finish(&sb));
            return MSR_LIT("", 0);
        }
        i += 6;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < b && p[i] == '\\' && p[i + 1] == 'u') {
            int lo = msr_json_hex4(p, b, i + 2);
            if (lo < 0xDC00 || lo > 0xDFFF) {
                msr_native_fail("%" PRId64 " bad surrogate pair", i);
                msr_txt_release(msr_sb_finish(&sb));
                return MSR_LIT("", 0);
            }
            c = 0x10000 + (c - 0xD800) * 1024 + (lo - 0xDC00);
            i += 6;
        }
        if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD; /* a lone surrogate: the replacement character */
        char u[4];
        int k;
        if (c < 0x80) { u[0] = (char)c; k = 1; }
        else if (c < 0x800) { u[0] = (char)(0xC0 | c >> 6); u[1] = (char)(0x80 | (c & 0x3F)); k = 2; }
        else if (c < 0x10000) { u[0] = (char)(0xE0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 0x3F)); u[2] = (char)(0x80 | (c & 0x3F)); k = 3; }
        else { u[0] = (char)(0xF0 | c >> 18); u[1] = (char)(0x80 | (c >> 12 & 0x3F)); u[2] = (char)(0x80 | (c >> 6 & 0x3F)); u[3] = (char)(0x80 | (c & 0x3F)); k = 4; }
        msr_sb_putn(&sb, u, k);
    }
    return msr_sb_finish(&sb);
}

/* s as a JSON string: quotes around it, and \" \\ \n \r \t \u00XX inside */
MSR_FN msr_txt msr_json_quote(msr_txt s) {
    msr_sb sb = msr_sb_new();
    msr_sb_putn(&sb, "\"", 1);
    const unsigned char *p = (const unsigned char *)s.ptr;
    int64_t run = 0;
    for (int64_t i = 0; i < s.len; i++) {
        unsigned char c = p[i];
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        if (i > run) msr_sb_putn(&sb, s.ptr + run, i - run);
        run = i + 1;
        char esc[8];
        int n = 2;
        esc[0] = '\\';
        if (c == '"' || c == '\\') esc[1] = (char)c;
        else if (c == '\n') esc[1] = 'n';
        else if (c == '\r') esc[1] = 'r';
        else if (c == '\t') esc[1] = 't';
        else n = snprintf(esc, sizeof esc, "\\u%04x", c);
        msr_sb_putn(&sb, esc, n);
    }
    if (s.len > run) msr_sb_putn(&sb, s.ptr + run, s.len - run);
    msr_sb_putn(&sb, "\"", 1);
    return msr_sb_finish(&sb);
}

/* ---- regular expressions (lib/regex.msr) ----
   A Pike VM (a Thompson NFA that carries captures): every search takes time
   proportional to pattern size × text length, never exponential, so no
   pattern or input can make a program hang (the "ReDoS" attacks backtracking
   engines suffer). The price: no backreferences and no lookaround.
   Patterns are compiled once and cached per thread. Matching works on UTF-8
   code points; positions are byte offsets. */

#include <wctype.h>

enum { RX_CHAR, RX_ANY, RX_CLASS, RX_SPLIT, RX_JMP, RX_SAVE, RX_MATCH, RX_BOL, RX_EOL, RX_WORDB, RX_NWORDB, RX_BEGIN, RX_END, RX_ENDZ };
enum { RXF_D = 1, RXF_ND = 2, RXF_W = 4, RXF_NW = 8, RXF_S = 16, RXF_NS = 32 };
enum { RXK_CHAR, RXK_ANY, RXK_CLASS, RXK_CAT, RXK_ALT, RXK_REP, RXK_GROUP, RXK_ASSERT, RXK_EMPTY };

#define MSR_RX_MAX_CODE 10000
#define MSR_RX_MAX_REPEAT 1000
#define MSR_RX_MAX_GROUPS 99

typedef struct { int op, x, y; } msr_rx_inst;
typedef struct { int32_t lo, hi; } msr_rx_range;
typedef struct {
    int start, count, flags;
    bool neg;
    bool ascii_ready;
    uint8_t ascii[16]; /* the answer for characters 0..127, one bit each (made after compiling) */
} msr_rx_class;
typedef struct { int kind, x, y, greedy, child, kids, nkids; } msr_rx_node;

typedef struct {
    char *pat;
    int64_t patlen;
    msr_rx_inst *code;
    int ncode, capcode;
    msr_rx_range *ranges;
    int nranges, capranges;
    msr_rx_class *classes;
    int nclasses, capclasses;
    msr_rx_node *nodes;
    int nnodes, capnodes;
    int *kids;
    int nkids, capkids;
    int ngroups;
    char *names[MSR_RX_MAX_GROUPS + 1];
    bool icase, multiline, dotall;
    bool has_first;      /* first[] is usable: a match must start with one of these bytes */
    int *work_pcs[2];    /* the matcher's thread lists, kept between searches */
    int64_t *work_caps[2];
    int *work_mark[2];
    int work_gen;
    bool first[256];
    const char *p, *end; /* parsing */
    char err[200];
    uint64_t used;
} msr_rx;

#define MSR_RX_GROW(arr, n, cap)                                                       \
    do {                                                                               \
        if ((n) >= (cap)) {                                                            \
            (cap) = (cap) ? (cap) * 2 : 16;                                            \
            (arr) = realloc((arr), (size_t)(cap) * sizeof *(arr));                     \
        }                                                                              \
    } while (0)

static int32_t msr_rx_decode(const char *s, int64_t len, int64_t i, int *n) {
    unsigned char c = (unsigned char)s[i];
    int k = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (i + k > len) k = 1;
    int32_t cp = k == 1 ? c : k == 2 ? c & 0x1F : k == 3 ? c & 0x0F : c & 0x07;
    for (int j = 1; j < k; j++) cp = cp << 6 | ((unsigned char)s[i + j] & 0x3F);
    *n = k;
    return cp;
}

static int32_t msr_rx_fold(int32_t c) {
    if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    return c < 0x10000 ? (int32_t)towlower((wint_t)c) : c;
}
static bool msr_rx_word(int32_t c) {
    if (c < 128) return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    return c < 0x10000 && iswalnum((wint_t)c);
}
static bool msr_rx_space(int32_t c) {
    if (c < 128) return c == ' ' || (c >= 9 && c <= 13);
    return c < 0x10000 && iswspace((wint_t)c);
}

static bool msr_rx_fail(msr_rx *rx, const char *what) {
    if (!rx->err[0])
        snprintf(rx->err, sizeof rx->err, "regex: %s at position %d in '%.*s'", what, (int)(rx->p - rx->pat), (int)(rx->patlen > 80 ? 80 : rx->patlen), rx->pat);
    return false;
}

static int msr_rx_node_new(msr_rx *rx, int kind, int x, int y) {
    MSR_RX_GROW(rx->nodes, rx->nnodes, rx->capnodes);
    msr_rx_node *n = &rx->nodes[rx->nnodes];
    n->kind = kind;
    n->x = x;
    n->y = y;
    n->greedy = 1;
    n->child = -1;
    n->kids = 0;
    n->nkids = 0;
    return rx->nnodes++;
}

static int msr_rx_list(msr_rx *rx, int kind, int *items, int n) {
    int node = msr_rx_node_new(rx, kind, 0, 0);
    rx->nodes[node].kids = rx->nkids;
    rx->nodes[node].nkids = n;
    for (int i = 0; i < n; i++) {
        MSR_RX_GROW(rx->kids, rx->nkids, rx->capkids);
        rx->kids[rx->nkids++] = items[i];
    }
    return node;
}

static void msr_rx_add_range(msr_rx *rx, int32_t lo, int32_t hi) {
    MSR_RX_GROW(rx->ranges, rx->nranges, rx->capranges);
    rx->ranges[rx->nranges].lo = lo;
    rx->ranges[rx->nranges].hi = hi;
    rx->nranges++;
}

static int msr_rx_class_new(msr_rx *rx, bool neg, int flags) {
    MSR_RX_GROW(rx->classes, rx->nclasses, rx->capclasses);
    msr_rx_class *c = &rx->classes[rx->nclasses];
    c->start = rx->nranges;
    c->count = 0;
    c->flags = flags;
    c->neg = neg;
    c->ascii_ready = false;
    return rx->nclasses++;
}

static int msr_rx_hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* After a backslash: a code point (>= 0), a class flag (-RXF_*), or -1000 on error. */
static int32_t msr_rx_escape(msr_rx *rx, bool in_class) {
    if (rx->p >= rx->end) return msr_rx_fail(rx, "a '\\' at the end"), -1000;
    char c = *rx->p++;
    switch (c) {
    case 'd': return -RXF_D;
    case 'D': return -RXF_ND;
    case 'w': return -RXF_W;
    case 'W': return -RXF_NW;
    case 's': return -RXF_S;
    case 'S': return -RXF_NS;
    case 'n': return '\n';
    case 't': return '\t';
    case 'r': return '\r';
    case 'f': return '\f';
    case 'v': return '\v';
    case '0': return 0;
    case 'x':
    case 'u': {
        int digits = c == 'x' ? 2 : 4;
        int32_t v = 0;
        if (rx->p < rx->end && *rx->p == '{') {
            rx->p++;
            int n = 0;
            while (rx->p < rx->end && *rx->p != '}' && msr_rx_hexval(*rx->p) >= 0 && n < 6) v = v * 16 + msr_rx_hexval(*rx->p++), n++;
            if (rx->p >= rx->end || *rx->p != '}' || n == 0) return msr_rx_fail(rx, "a bad \\u{...} escape"), -1000;
            rx->p++;
            return v;
        }
        for (int i = 0; i < digits; i++) {
            if (rx->p >= rx->end || msr_rx_hexval(*rx->p) < 0) return msr_rx_fail(rx, "a bad hex escape"), -1000;
            v = v * 16 + msr_rx_hexval(*rx->p++);
        }
        return v;
    }
    default: break;
    }
    if (c >= '1' && c <= '9') return msr_rx_fail(rx, "backreferences like \\1 aren't supported (this engine never backtracks)"), -1000;
    if (!in_class && (c == 'b' || c == 'B' || c == 'A' || c == 'Z' || c == 'z')) return -1000 - 1; /* handled by the caller */
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        rx->p--;
        return msr_rx_fail(rx, "an unknown escape"), -1000;
    }
    int n;
    rx->p--;
    int32_t cp = msr_rx_decode(rx->p, rx->end - rx->p, 0, &n);
    rx->p += n;
    return cp;
}

static int msr_rx_parse_alt(msr_rx *rx, int depth);

static int msr_rx_parse_class(msr_rx *rx) {
    bool neg = false;
    if (rx->p < rx->end && *rx->p == '^') neg = true, rx->p++;
    int ci = msr_rx_class_new(rx, neg, 0);
    bool first = true;
    for (;;) {
        if (rx->p >= rx->end) return msr_rx_fail(rx, "a '[' without its ']'"), -1;
        if (*rx->p == ']' && !first) {
            rx->p++;
            break;
        }
        first = false;
        int32_t lo;
        if (*rx->p == '\\') {
            rx->p++;
            lo = msr_rx_escape(rx, true);
            if (lo == -1000) return -1;
            if (lo < 0) {
                rx->classes[ci].flags |= -lo;
                continue;
            }
        } else {
            int n;
            lo = msr_rx_decode(rx->p, rx->end - rx->p, 0, &n);
            rx->p += n;
        }
        int32_t hi = lo;
        if (rx->p + 1 < rx->end && *rx->p == '-' && rx->p[1] != ']') {
            rx->p++;
            if (*rx->p == '\\') {
                rx->p++;
                hi = msr_rx_escape(rx, true);
                if (hi < 0) return hi == -1000 ? -1 : (msr_rx_fail(rx, "a class like \\d can't end a range"), -1);
            } else {
                int n;
                hi = msr_rx_decode(rx->p, rx->end - rx->p, 0, &n);
                rx->p += n;
            }
            if (hi < lo) return msr_rx_fail(rx, "a range that runs backwards"), -1;
        }
        msr_rx_add_range(rx, lo, hi);
        rx->classes[ci].count++;
    }
    return msr_rx_node_new(rx, RXK_CLASS, ci, 0);
}

static int msr_rx_parse_atom(msr_rx *rx, int depth) {
    char c = *rx->p;
    if (c == '(') {
        rx->p++;
        int group = -1;
        if (rx->p < rx->end && *rx->p == '?') {
            rx->p++;
            if (rx->p < rx->end && *rx->p == ':') {
                rx->p++;
            } else if (rx->p < rx->end && (*rx->p == 'P' || *rx->p == '<')) {
                if (*rx->p == 'P') rx->p++;
                if (rx->p >= rx->end || *rx->p != '<') return msr_rx_fail(rx, "expected '<' and a group name"), -1;
                if (rx->p + 1 < rx->end && (rx->p[1] == '=' || rx->p[1] == '!'))
                    return msr_rx_fail(rx, "lookbehind isn't supported"), -1;
                rx->p++;
                const char *name = rx->p;
                while (rx->p < rx->end && *rx->p != '>') rx->p++;
                if (rx->p >= rx->end || rx->p == name) return msr_rx_fail(rx, "a group name needs a closing '>'"), -1;
                if (rx->ngroups >= MSR_RX_MAX_GROUPS) return msr_rx_fail(rx, "too many groups"), -1;
                group = ++rx->ngroups;
                rx->names[group] = malloc((size_t)(rx->p - name) + 1);
                memcpy(rx->names[group], name, (size_t)(rx->p - name));
                rx->names[group][rx->p - name] = '\0';
                rx->p++;
            } else if (rx->p < rx->end && (*rx->p == '=' || *rx->p == '!')) {
                return msr_rx_fail(rx, "lookahead isn't supported"), -1;
            } else {
                bool any = false;
                while (rx->p < rx->end && (*rx->p == 'i' || *rx->p == 'm' || *rx->p == 's')) {
                    if (*rx->p == 'i') rx->icase = true;
                    if (*rx->p == 'm') rx->multiline = true;
                    if (*rx->p == 's') rx->dotall = true;
                    rx->p++;
                    any = true;
                }
                if (!any || rx->p >= rx->end || *rx->p != ')') return msr_rx_fail(rx, "an unknown (?...) group"), -1;
                rx->p++;
                return msr_rx_node_new(rx, RXK_EMPTY, 0, 0);
            }
        } else {
            if (rx->ngroups >= MSR_RX_MAX_GROUPS) return msr_rx_fail(rx, "too many groups"), -1;
            group = ++rx->ngroups;
        }
        int inner = msr_rx_parse_alt(rx, depth + 1);
        if (inner < 0) return -1;
        if (rx->p >= rx->end || *rx->p != ')') return msr_rx_fail(rx, "a '(' without its ')'"), -1;
        rx->p++;
        int g = msr_rx_node_new(rx, RXK_GROUP, group, 0);
        rx->nodes[g].child = inner;
        return g;
    }
    if (c == '[') {
        rx->p++;
        return msr_rx_parse_class(rx);
    }
    if (c == '*' || c == '+' || c == '?' || c == '{') return msr_rx_fail(rx, "nothing to repeat"), -1;
    rx->p++;
    if (c == '.') return msr_rx_node_new(rx, RXK_ANY, 0, 0);
    if (c == '^') return msr_rx_node_new(rx, RXK_ASSERT, RX_BOL, 0);
    if (c == '$') return msr_rx_node_new(rx, RXK_ASSERT, RX_EOL, 0);
    if (c == '\\') {
        int32_t e = msr_rx_escape(rx, false);
        if (e == -1000) return -1;
        if (e == -1001) {
            char k = rx->p[-1];
            return msr_rx_node_new(rx, RXK_ASSERT, k == 'b' ? RX_WORDB : k == 'B' ? RX_NWORDB : k == 'A' ? RX_BEGIN : k == 'Z' ? RX_ENDZ : RX_END, 0);
        }
        if (e < 0) return msr_rx_node_new(rx, RXK_CLASS, msr_rx_class_new(rx, false, -e), 0);
        return msr_rx_node_new(rx, RXK_CHAR, e, 0);
    }
    rx->p--;
    int n;
    int32_t cp = msr_rx_decode(rx->p, rx->end - rx->p, 0, &n);
    rx->p += n;
    return msr_rx_node_new(rx, RXK_CHAR, cp, 0);
}

static bool msr_rx_number(msr_rx *rx, int *out) {
    if (rx->p >= rx->end || *rx->p < '0' || *rx->p > '9') return false;
    int v = 0;
    while (rx->p < rx->end && *rx->p >= '0' && *rx->p <= '9') {
        v = v * 10 + (*rx->p++ - '0');
        if (v > 100000) v = 100000;
    }
    *out = v;
    return true;
}

static int msr_rx_parse_rep(msr_rx *rx, int depth) {
    int atom = msr_rx_parse_atom(rx, depth);
    if (atom < 0) return -1;
    bool repeated = false;
    while (rx->p < rx->end) {
        char c = *rx->p;
        const char *at = rx->p;
        int mn, mx;
        if (c == '*') mn = 0, mx = -1, rx->p++;
        else if (c == '+') mn = 1, mx = -1, rx->p++;
        else if (c == '?') mn = 0, mx = 1, rx->p++;
        else if (c == '{') {
            const char *save = rx->p;
            rx->p++;
            if (!msr_rx_number(rx, &mn)) { /* "{" that isn't a count: a plain brace */
                rx->p = save;
                break;
            }
            mx = mn;
            if (rx->p < rx->end && *rx->p == ',') {
                rx->p++;
                if (!msr_rx_number(rx, &mx)) mx = -1;
            }
            if (rx->p >= rx->end || *rx->p != '}') {
                rx->p = save;
                break;
            }
            rx->p++;
            if (mx >= 0 && mx < mn) return msr_rx_fail(rx, "a count {m,n} with n < m"), -1;
            if (mn > MSR_RX_MAX_REPEAT || mx > MSR_RX_MAX_REPEAT) return msr_rx_fail(rx, "a count over 1000"), -1;
        } else break;
        if (repeated) {
            rx->p = at;
            return msr_rx_fail(rx, "a repeat of a repeat (put the first in a group)"), -1;
        }
        repeated = true;
        int r = msr_rx_node_new(rx, RXK_REP, mn, mx);
        rx->nodes[r].child = atom;
        if (rx->p < rx->end && *rx->p == '?') rx->nodes[r].greedy = 0, rx->p++;
        atom = r;
    }
    return atom;
}

static int msr_rx_parse_cat(msr_rx *rx, int depth) {
    int buf[64], *items = buf, n = 0, cap = 64;
    while (rx->p < rx->end && *rx->p != '|' && *rx->p != ')') {
        int r = msr_rx_parse_rep(rx, depth);
        if (r < 0) {
            if (items != buf) free(items);
            return -1;
        }
        if (n == cap) {
            int *bigger = malloc(sizeof(int) * (size_t)cap * 2);
            memcpy(bigger, items, sizeof(int) * (size_t)n);
            if (items != buf) free(items);
            items = bigger;
            cap *= 2;
        }
        items[n++] = r;
    }
    int node = n == 1 ? items[0] : n == 0 ? msr_rx_node_new(rx, RXK_EMPTY, 0, 0) : msr_rx_list(rx, RXK_CAT, items, n);
    if (items != buf) free(items);
    return node;
}

static int msr_rx_parse_alt(msr_rx *rx, int depth) {
    if (depth > 200) return msr_rx_fail(rx, "groups nested too deeply"), -1;
    int buf[32], *items = buf, n = 0, cap = 32;
    for (;;) {
        int c = msr_rx_parse_cat(rx, depth);
        if (c < 0) {
            if (items != buf) free(items);
            return -1;
        }
        if (n == cap) {
            int *bigger = malloc(sizeof(int) * (size_t)cap * 2);
            memcpy(bigger, items, sizeof(int) * (size_t)n);
            if (items != buf) free(items);
            items = bigger;
            cap *= 2;
        }
        items[n++] = c;
        if (rx->p < rx->end && *rx->p == '|') {
            rx->p++;
            continue;
        }
        break;
    }
    int node = n == 1 ? items[0] : msr_rx_list(rx, RXK_ALT, items, n);
    if (items != buf) free(items);
    return node;
}

static int msr_rx_emit(msr_rx *rx, int op, int x, int y) {
    if (rx->ncode >= MSR_RX_MAX_CODE) {
        msr_rx_fail(rx, "a pattern that is too big (repeats of repeats?)");
        return -1;
    }
    MSR_RX_GROW(rx->code, rx->ncode, rx->capcode);
    rx->code[rx->ncode].op = op;
    rx->code[rx->ncode].x = x;
    rx->code[rx->ncode].y = y;
    return rx->ncode++;
}

static bool msr_rx_gen(msr_rx *rx, int node) {
    msr_rx_node n = rx->nodes[node];
    switch (n.kind) {
    case RXK_CHAR: return msr_rx_emit(rx, RX_CHAR, rx->icase ? msr_rx_fold(n.x) : n.x, 0) >= 0;
    case RXK_ANY: return msr_rx_emit(rx, RX_ANY, 0, 0) >= 0;
    case RXK_CLASS: return msr_rx_emit(rx, RX_CLASS, n.x, 0) >= 0;
    case RXK_EMPTY: return true;
    case RXK_ASSERT: return msr_rx_emit(rx, n.x, 0, 0) >= 0;
    case RXK_CAT:
        for (int i = 0; i < n.nkids; i++)
            if (!msr_rx_gen(rx, rx->kids[n.kids + i])) return false;
        return true;
    case RXK_GROUP:
        if (n.x > 0 && msr_rx_emit(rx, RX_SAVE, 2 * n.x, 0) < 0) return false;
        if (!msr_rx_gen(rx, n.child)) return false;
        return n.x <= 0 || msr_rx_emit(rx, RX_SAVE, 2 * n.x + 1, 0) >= 0;
    case RXK_ALT: {
        int jumps[256], nj = 0;
        for (int i = 0; i < n.nkids; i++) {
            int split = -1;
            if (i < n.nkids - 1) {
                split = msr_rx_emit(rx, RX_SPLIT, 0, 0);
                if (split < 0) return false;
                rx->code[split].x = split + 1;
            }
            if (!msr_rx_gen(rx, rx->kids[n.kids + i])) return false;
            if (i < n.nkids - 1) {
                int j = msr_rx_emit(rx, RX_JMP, 0, 0);
                if (j < 0) return false;
                if (nj < 256) jumps[nj++] = j;
                else return msr_rx_fail(rx, "too many alternatives");
                rx->code[split].y = rx->ncode;
            }
        }
        for (int i = 0; i < nj; i++) rx->code[jumps[i]].x = rx->ncode;
        return true;
    }
    case RXK_REP: {
        for (int i = 0; i < n.x; i++)
            if (!msr_rx_gen(rx, n.child)) return false;
        if (n.y < 0) { /* then any number more */
            int loop = msr_rx_emit(rx, RX_SPLIT, 0, 0);
            if (loop < 0) return false;
            if (!msr_rx_gen(rx, n.child)) return false;
            if (msr_rx_emit(rx, RX_JMP, loop, 0) < 0) return false;
            int out = rx->ncode;
            rx->code[loop].x = n.greedy ? loop + 1 : out;
            rx->code[loop].y = n.greedy ? out : loop + 1;
            return true;
        }
        int splits[MSR_RX_MAX_REPEAT + 1], ns = 0;
        for (int i = n.x; i < n.y; i++) { /* up to y - x more, each optional */
            int s = msr_rx_emit(rx, RX_SPLIT, 0, 0);
            if (s < 0) return false;
            splits[ns++] = s;
            if (!msr_rx_gen(rx, n.child)) return false;
        }
        for (int i = 0; i < ns; i++) {
            rx->code[splits[i]].x = n.greedy ? splits[i] + 1 : rx->ncode;
            rx->code[splits[i]].y = n.greedy ? rx->ncode : splits[i] + 1;
        }
        return true;
    }
    default: return false;
    }
}

static void msr_rx_free(msr_rx *rx) {
    if (!rx) return;
    free(rx->pat);
    free(rx->code);
    free(rx->ranges);
    free(rx->classes);
    free(rx->nodes);
    free(rx->kids);
    for (int i = 0; i <= MSR_RX_MAX_GROUPS; i++) free(rx->names[i]);
    for (int k = 0; k < 2; k++) {
        free(rx->work_pcs[k]);
        free(rx->work_caps[k]);
        free(rx->work_mark[k]);
    }
    free(rx);
}

static void msr_rx_first_set(msr_rx *rx);

/* Compile a pattern; on failure rx->err says why. */
static msr_rx *msr_rx_compile(const char *pat, int64_t len) {
    msr_rx *rx = calloc(1, sizeof *rx);
    rx->pat = malloc((size_t)len + 1);
    memcpy(rx->pat, pat, (size_t)len);
    rx->pat[len] = '\0';
    rx->patlen = len;
    rx->p = rx->pat;
    rx->end = rx->pat + len;
    if (len > 20000) {
        msr_rx_fail(rx, "a pattern over 20000 bytes");
        return rx;
    }
    int root = msr_rx_parse_alt(rx, 0);
    if (root >= 0 && rx->p < rx->end) msr_rx_fail(rx, "a ')' without its '('");
    if (rx->err[0]) return rx;
    if (msr_rx_emit(rx, RX_SAVE, 0, 0) < 0 || !msr_rx_gen(rx, root) || msr_rx_emit(rx, RX_SAVE, 1, 0) < 0 ||
        msr_rx_emit(rx, RX_MATCH, 0, 0) < 0)
        msr_rx_fail(rx, "a pattern that is too big");
    if (!rx->err[0]) msr_rx_first_set(rx);
    free(rx->nodes); /* the tree isn't needed once there is code */
    rx->nodes = NULL;
    free(rx->kids);
    rx->kids = NULL;
    return rx;
}

static MSR_TLS msr_rx *msr_rx_cache[16];
static MSR_TLS uint64_t msr_rx_clock;

/* The compiled pattern (cached: the last 16 patterns used). */
static msr_rx *msr_rx_get(msr_txt pat) {
    int slot = 0;
    for (int i = 0; i < 16; i++) {
        msr_rx *r = msr_rx_cache[i];
        if (r && r->patlen == pat.len && memcmp(r->pat, pat.ptr, (size_t)pat.len) == 0) {
            r->used = ++msr_rx_clock;
            return r;
        }
        if (!r) slot = i;
        else if (msr_rx_cache[slot] && r->used < msr_rx_cache[slot]->used) slot = i;
    }
    msr_rx_free(msr_rx_cache[slot]);
    msr_rx *r = msr_rx_compile(pat.ptr, pat.len);
    r->used = ++msr_rx_clock;
    msr_rx_cache[slot] = r;
    return r;
}

static bool msr_rx_in_class(const msr_rx *rx, const msr_rx_class *c, int32_t ch) {
    if (ch < 128 && c->ascii_ready) return (c->ascii[ch >> 3] >> (ch & 7)) & 1;
    bool in = false;
    for (int k = 0; k < 2 && !in; k++) {
        int32_t x = ch;
        if (k == 1) {
            if (!rx->icase) break;
            int32_t lower = msr_rx_fold(ch);
            x = lower != ch ? lower : (ch < 128 ? (ch >= 'a' && ch <= 'z' ? ch - 32 : ch) : (ch < 0x10000 ? (int32_t)towupper((wint_t)ch) : ch));
            if (x == ch) break;
        }
        for (int i = 0; i < c->count && !in; i++) in = x >= rx->ranges[c->start + i].lo && x <= rx->ranges[c->start + i].hi;
        int f = c->flags;
        if (!in && f) {
            bool d = x >= '0' && x <= '9', w = msr_rx_word(x), s = msr_rx_space(x);
            in = ((f & RXF_D) && d) || ((f & RXF_ND) && !d) || ((f & RXF_W) && w) || ((f & RXF_NW) && !w) || ((f & RXF_S) && s) ||
                 ((f & RXF_NS) && !s);
        }
    }
    return in != c->neg;
}

/* Which bytes can a match start with? Follows the program from its start
   through jumps, splits, saves and assertions to the instructions that read
   a character. Any path that can match without reading one turns it off. */
static void msr_rx_first_walk(msr_rx *rx, int pc, char *seen, bool *any) {
    if (*any || pc >= rx->ncode || seen[pc]) return;
    seen[pc] = 1;
    const msr_rx_inst *in = &rx->code[pc];
    switch (in->op) {
    case RX_JMP: msr_rx_first_walk(rx, in->x, seen, any); return;
    case RX_SPLIT:
        msr_rx_first_walk(rx, in->x, seen, any);
        msr_rx_first_walk(rx, in->y, seen, any);
        return;
    case RX_MATCH: *any = true; return;
    case RX_CHAR: {
        int32_t c = in->x;
        if (c >= 128 || rx->icase) { /* non-ASCII (or folded) letters: allow every lead byte */
            for (int b = 128; b < 256; b++) rx->first[b] = true;
        }
        if (c < 128) {
            rx->first[c] = true;
            if (rx->icase && c >= 'a' && c <= 'z') rx->first[c - 32] = true;
        }
        return;
    }
    case RX_ANY:
    case RX_CLASS:
        for (int b = 0; b < 128; b++)
            if (in->op == RX_ANY ? (rx->dotall || b != '\n') : msr_rx_in_class(rx, &rx->classes[in->x], b)) rx->first[b] = true;
        for (int b = 128; b < 256; b++) rx->first[b] = true;
        return;
    default: msr_rx_first_walk(rx, pc + 1, seen, any); return; /* saves and assertions read nothing */
    }
}

static void msr_rx_first_set(msr_rx *rx) {
    for (int i = 0; i < rx->nclasses; i++) { /* ASCII answers for each class, looked up instead of worked out */
        msr_rx_class *c = &rx->classes[i];
        memset(c->ascii, 0, sizeof c->ascii);
        for (int ch = 0; ch < 128; ch++)
            if (msr_rx_in_class(rx, c, ch)) c->ascii[ch >> 3] |= (uint8_t)(1 << (ch & 7));
        c->ascii_ready = true;
    }
    char *seen = calloc((size_t)rx->ncode + 1, 1);
    bool any = false;
    msr_rx_first_walk(rx, 0, seen, &any);
    free(seen);
    rx->has_first = !any;
}
typedef struct {
    int *pcs;
    int64_t *caps;
    int n;
    int *mark;
    int gen;
} msr_rx_list_t;

typedef struct {
    const msr_rx *rx;
    const char *s;
    int64_t len;
    int nsave;
} msr_rx_run_t;

static bool msr_rx_is_word_at(const char *s, int64_t len, int64_t pos, bool before) {
    if (before) {
        if (pos <= 0) return false;
        int64_t i = pos - 1;
        while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
        int n;
        return msr_rx_word(msr_rx_decode(s, len, i, &n));
    }
    if (pos >= len) return false;
    int n;
    return msr_rx_word(msr_rx_decode(s, len, pos, &n));
}

static void msr_rx_add(msr_rx_run_t *R, msr_rx_list_t *l, int pc, int64_t *caps, int64_t pos) {
    if (l->mark[pc] == l->gen) return;
    l->mark[pc] = l->gen;
    const msr_rx_inst *in = &R->rx->code[pc];
    const char *s = R->s;
    int64_t len = R->len;
    switch (in->op) {
    case RX_JMP: msr_rx_add(R, l, in->x, caps, pos); return;
    case RX_SPLIT:
        msr_rx_add(R, l, in->x, caps, pos);
        msr_rx_add(R, l, in->y, caps, pos);
        return;
    case RX_SAVE: {
        int64_t old = caps[in->x];
        caps[in->x] = pos;
        msr_rx_add(R, l, pc + 1, caps, pos);
        caps[in->x] = old;
        return;
    }
    case RX_BOL:
        if (pos == 0 || (R->rx->multiline && s[pos - 1] == '\n')) msr_rx_add(R, l, pc + 1, caps, pos);
        return;
    case RX_EOL:
        if (pos == len || (R->rx->multiline ? s[pos] == '\n' : (pos == len - 1 && s[pos] == '\n'))) msr_rx_add(R, l, pc + 1, caps, pos);
        return;
    case RX_BEGIN:
        if (pos == 0) msr_rx_add(R, l, pc + 1, caps, pos);
        return;
    case RX_END:
        if (pos == len) msr_rx_add(R, l, pc + 1, caps, pos);
        return;
    case RX_ENDZ:
        if (pos == len || (pos == len - 1 && s[pos] == '\n')) msr_rx_add(R, l, pc + 1, caps, pos);
        return;
    case RX_WORDB:
    case RX_NWORDB: {
        if (in->op == RX_NWORDB && len == 0) return; /* as Python: \B never matches empty text */
        bool b = msr_rx_is_word_at(s, len, pos, true) != msr_rx_is_word_at(s, len, pos, false);
        if (b == (in->op == RX_WORDB)) msr_rx_add(R, l, pc + 1, caps, pos);
        return;
    }
    default:
        l->pcs[l->n] = pc;
        int64_t *dst = l->caps + (size_t)l->n * R->nsave;
        for (int k = 0; k < R->nsave; k++) dst[k] = caps[k];
        l->n++;
        return;
    }
}

static MSR_TLS int64_t msr_rx_last[2 * (MSR_RX_MAX_GROUPS + 1)];
static MSR_TLS int msr_rx_last_n;

/* Run from byte `start`: mode 0 finds the leftmost match, 1 one that starts
   at `start`, 2 one that covers the whole rest of the text; + 8: not an empty
   match at `start` (after an empty match there, as Python's finditer). The
   match's start, or -1; its groups go to msr_rx_last. */
static int64_t msr_rx_run(msr_rx *rx, const char *s, int64_t len, int64_t start, int mode) {
    bool no_empty = (mode & 8) != 0;
    mode &= 3;
    int nsave = 2 * (rx->ngroups + 1), nc = rx->ncode;
    msr_rx_run_t R = {rx, s, len, nsave};
    if (!rx->work_pcs[0])
        for (int k = 0; k < 2; k++) {
            rx->work_pcs[k] = malloc(sizeof(int) * (size_t)nc);
            rx->work_caps[k] = malloc(sizeof(int64_t) * (size_t)nc * (size_t)nsave);
            rx->work_mark[k] = calloc((size_t)nc, sizeof(int));
        }
    if (rx->work_gen > 2000000000) { /* the marks restart before the counter overflows */
        memset(rx->work_mark[0], 0, sizeof(int) * (size_t)nc);
        memset(rx->work_mark[1], 0, sizeof(int) * (size_t)nc);
        rx->work_gen = 0;
    }
    msr_rx_list_t a = {rx->work_pcs[0], rx->work_caps[0], 0, rx->work_mark[0], 0};
    msr_rx_list_t b = {rx->work_pcs[1], rx->work_caps[1], 0, rx->work_mark[1], 0};
    msr_rx_list_t *cl = &a, *nl = &b;
    int64_t caps0[2 * (MSR_RX_MAX_GROUPS + 1)];
    for (int i = 0; i < nsave; i++) caps0[i] = -1;
    bool matched = false;
    int gen = rx->work_gen;
    cl->n = 0;
    cl->gen = ++gen;
    int64_t pos = start;
    for (;;) {
        if (!matched && mode == 0 && cl->n == 0 && rx->has_first) { /* nothing running: jump to a byte a match can start with */
            while (pos < len && !rx->first[(unsigned char)s[pos]]) pos++;
            if (pos >= len) break;
        }
        if (!matched && (mode == 0 || pos == start)) msr_rx_add(&R, cl, 0, caps0, pos);
        if (cl->n == 0 && (matched || mode != 0 || pos >= len)) break;
        int clen = 1;
        int32_t c = pos < len ? msr_rx_decode(s, len, pos, &clen) : -1;
        int32_t cf = rx->icase && c >= 0 ? msr_rx_fold(c) : c;
        nl->n = 0;
        nl->gen = ++gen;
        for (int i = 0; i < cl->n; i++) {
            int pc = cl->pcs[i];
            int64_t *caps = cl->caps + (size_t)i * nsave;
            const msr_rx_inst *in = &rx->code[pc];
            bool ok = false;
            switch (in->op) {
            case RX_MATCH:
                if (mode == 2 && pos != len) continue;
                if (no_empty && pos == start && caps[0] == start) continue; /* empty, where an empty match just was */
                matched = true;
                memcpy(msr_rx_last, caps, sizeof(int64_t) * (size_t)nsave);
                msr_rx_last_n = nsave;
                i = cl->n; /* lower-priority threads lose */
                continue;
            case RX_CHAR: ok = c >= 0 && cf == in->x; break;
            case RX_ANY: ok = c >= 0 && (rx->dotall || c != '\n'); break;
            case RX_CLASS: ok = c >= 0 && msr_rx_in_class(rx, &rx->classes[in->x], c); break;
            default: break;
            }
            if (ok) msr_rx_add(&R, nl, pc + 1, caps, pos + clen);
        }
        if (pos >= len) break;
        msr_rx_list_t *t = cl;
        cl = nl;
        nl = t;
        pos += clen;
    }
    rx->work_gen = gen;
    return matched ? msr_rx_last[0] : -1;
}

/* "" if the pattern is fine, else why not */
MSR_FN msr_txt msr_re_check(msr_txt pat) {
    msr_rx *rx = msr_rx_get(pat);
    return rx->err[0] ? msr_txt_from(rx->err, (int64_t)strlen(rx->err)) : MSR_LIT("", 0);
}

/* The match of pat in s from byte `start` (mode as msr_rx_run): its start
   byte or -1. A bad pattern stops the program with the reason. */
MSR_FN int64_t msr_re_find(msr_txt pat, msr_txt s, int64_t start, int64_t mode) {
    msr_rx *rx = msr_rx_get(pat);
    if (rx->err[0]) msr_panicf(0, "%s", rx->err);
    if (start < 0 || start > s.len) return -1;
    return msr_rx_run(rx, s.ptr, s.len, start, (int)mode);
}

/* the last match's group boundaries: 2 per group, group 0 first; -1 = not in the match */
MSR_FN int64_t msr_re_ncaps(void) { return msr_rx_last_n; }
MSR_FN int64_t msr_re_cap(int64_t i) { return i >= 0 && i < msr_rx_last_n ? msr_rx_last[i] : -1; }

/* the number of the group called name in pat, or -1 */
MSR_FN int64_t msr_re_group_index(msr_txt pat, msr_txt name) {
    msr_rx *rx = msr_rx_get(pat);
    for (int i = 1; i <= rx->ngroups; i++)
        if (rx->names[i] && (int64_t)strlen(rx->names[i]) == name.len && memcmp(rx->names[i], name.ptr, (size_t)name.len) == 0) return i;
    return -1;
}

/* s with every regex special character escaped */
MSR_FN msr_txt msr_re_escape(msr_txt s) {
    msr_sb sb = msr_sb_new();
    for (int64_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (strchr("\\.^$|?*+()[]{}-", c) && c) msr_sb_putn(&sb, "\\", 1);
        msr_sb_putn(&sb, &c, 1);
    }
    return msr_sb_finish(&sb);
}

/* ---- stderr and local time (lib/log.msr, lib/datetime.msr) ---- */

MSR_FN void msr_eprint(msr_txt s) { /* after what was printed so far, so the two streams read in order */
    fflush(stdout);
    fwrite(s.ptr, 1, (size_t)s.len, stderr);
    fflush(stderr);
}

/* Seconds the local time zone is ahead of UTC at time t (daylight saving included). */
MSR_FN int64_t msr_time_offset(double t) {
    time_t s = (time_t)floor(t);
    struct tm lt, gt;
#ifdef _WIN32
    localtime_s(&lt, &s);
    gmtime_s(&gt, &s);
#else
    localtime_r(&s, &lt);
    gmtime_r(&s, &gt);
#endif
    int64_t days = lt.tm_year != gt.tm_year ? (lt.tm_year > gt.tm_year ? 1 : -1) : lt.tm_yday - gt.tm_yday;
    return days * 86400 + (lt.tm_hour - gt.tm_hour) * 3600 + (lt.tm_min - gt.tm_min) * 60 + (lt.tm_sec - gt.tm_sec);
}

/* ---- the operating system (lib/os.msr) ---- */

#include <sys/stat.h>
#include <dirent.h>
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__wasi__)
#include <sys/resource.h> /* the stack limit (msr_rt_init) */
#endif
#ifdef _WIN32
#include <direct.h>
#endif

static int msr_os_stat(msr_txt path, struct stat *st) {
    if (path.len && memchr(path.ptr, 0, (size_t)path.len)) {
        errno = EINVAL; /* a NUL byte would cut the path short */
        return -1;
    }
    char *p = msr_cstr(path);
    int r = stat(p, st);
    msr_free(p);
    return r;
}

/* The names in a directory, one per line ("." and ".." left out). */
MSR_FN msr_txt msr_os_list(msr_txt path) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, MSR_LIT("", 0));
    char *p = msr_cstr(path);
    DIR *d = opendir(p);
    if (!d) {
        msr_native_fail("can't list '%s': %s", p, strerror(errno));
        msr_free(p);
        return MSR_LIT("", 0);
    }
    msr_sb sb = msr_sb_new();
    struct dirent *e;
    bool first = true;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!first) msr_sb_putn(&sb, "\n", 1);
        msr_sb_putn(&sb, e->d_name, (int64_t)strlen(e->d_name));
        first = false;
    }
    closedir(d);
    msr_free(p);
    return msr_sb_finish(&sb);
}

MSR_FN bool msr_os_is_dir(msr_txt path) {
    struct stat st;
    return msr_os_stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

MSR_FN bool msr_os_is_file(msr_txt path) {
    struct stat st;
    return msr_os_stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

MSR_FN int64_t msr_os_size(msr_txt path) {
    msr_native_failed = false;
    struct stat st;
    if (msr_os_stat(path, &st) != 0) {
        msr_native_fail("can't read the size of '%.*s': %s", (int)path.len, path.ptr, strerror(errno));
        return 0;
    }
    return (int64_t)st.st_size;
}

MSR_FN double msr_os_mtime(msr_txt path) {
    msr_native_failed = false;
    struct stat st;
    if (msr_os_stat(path, &st) != 0) {
        msr_native_fail("can't read the time of '%.*s': %s", (int)path.len, path.ptr, strerror(errno));
        return 0;
    }
    return (double)st.st_mtime;
}

MSR_FN void msr_os_mkdir(msr_txt path) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, );
    char *p = msr_cstr(path);
#ifdef _WIN32
    int r = _mkdir(p);
#else
    int r = mkdir(p, 0777);
#endif
    if (r != 0) msr_native_fail("can't make the folder '%s': %s", p, strerror(errno));
    msr_free(p);
}

MSR_FN void msr_os_rmdir(msr_txt path) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, );
    char *p = msr_cstr(path);
#ifdef _WIN32
    int r = _rmdir(p);
#else
    int r = rmdir(p);
#endif
    if (r != 0) msr_native_fail("can't remove the folder '%s': %s", p, strerror(errno));
    msr_free(p);
}

MSR_FN void msr_os_rename(msr_txt from, msr_txt to) {
    msr_native_failed = false;
    MSR_NUL_PATH(from, );
    MSR_NUL_PATH(to, );
    char *a = msr_cstr(from), *b = msr_cstr(to);
#ifdef _WIN32
    remove(b); /* rename doesn't replace on Windows */
#endif
    if (rename(a, b) != 0) msr_native_fail("can't rename '%s' to '%s': %s", a, b, strerror(errno));
    msr_free(a);
    msr_free(b);
}

MSR_FN msr_txt msr_os_cwd(void) {
    char buf[4096];
#ifdef _WIN32
    char *r = _getcwd(buf, sizeof buf);
#else
    char *r = getcwd(buf, sizeof buf);
#endif
    if (!r) return MSR_LIT("", 0);
    return msr_txt_from(buf, (int64_t)strlen(buf));
}

/* For the compiler written in Messer (compiler/), which must do what the C
   compiler does: a path made absolute (as given when it can't be), the
   running program's own path, C's strtod and %.*g. */
#ifdef _WIN32
__declspec(dllimport) unsigned long __stdcall GetModuleFileNameA(void *, char *, unsigned long);
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
MSR_FN msr_txt msr_os_abs(msr_txt path) {
    if (path.len && memchr(path.ptr, 0, (size_t)path.len)) return msr_txt_from(path.ptr, path.len);
    char *p = msr_cstr(path), buf[4096];
#ifdef _WIN32
    char *r = _fullpath(buf, p, sizeof buf);
    if (r)
        for (char *c = buf; *c; c++)
            if (*c == '/') *c = '\\';
#else
    char *r = realpath(p, buf);
#endif
    msr_free(p);
    if (!r) return msr_txt_from(path.ptr, path.len);
    return msr_txt_from(buf, (int64_t)strlen(buf));
}

MSR_FN msr_txt msr_os_exe(void) {
    char exe[4096];
#ifdef _WIN32
    unsigned long n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (n == 0 || n >= sizeof exe) return MSR_LIT("", 0);
#elif defined(__APPLE__)
    uint32_t size = sizeof exe;
    if (_NSGetExecutablePath(exe, &size) != 0) return MSR_LIT("", 0);
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return MSR_LIT("", 0);
    exe[n] = '\0';
#endif
    return msr_txt_from(exe, (int64_t)strlen(exe));
}

MSR_FN double msr_c_strtod(msr_txt s) {
    char *p = msr_cstr(s);
    double v = strtod(p, NULL);
    msr_free(p);
    return v;
}

MSR_FN msr_txt msr_c_fmt_g(double v, int64_t prec) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.*g", (int)(prec < 0 ? 0 : prec > 40 ? 40 : prec), v);
    return msr_txt_from(buf, (int64_t)strlen(buf));
}

MSR_FN void msr_os_chdir(msr_txt path) {
    msr_native_failed = false;
    MSR_NUL_PATH(path, );
    char *p = msr_cstr(path);
#ifdef _WIN32
    int r = _chdir(p);
#else
    int r = chdir(p);
#endif
    if (r != 0) msr_native_fail("can't change to the folder '%s': %s", p, strerror(errno));
    msr_free(p);
}

/* why the last msr_run_argv refused to start a program ("" if it didn't) */
static MSR_TLS char msr_run_refused[300];

#ifdef __wasi__
/* Start a program through the runner (messer.sys): a shell command, or with
   argv a program and its arguments (NUL between them), in the program's
   current folder with its environment; to[0], to[1] as msr_run_argv_to's;
   what it printed into out. Its exit code, -1 if it couldn't start. */
static int64_t msr_ws_run(bool argv, const char *body, int64_t blen, msr_sb *out, const char *const *to) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
    msr_sb in = msr_sb_new();
    msr_sb_putn(&in, cwd, (int64_t)strlen(cwd) + 1);
    for (int s = 0; s < 2; s++) {
        const char *t = to && to[s] ? to[s] : "";
        msr_sb_putn(&in, t, (int64_t)strlen(t) + 1);
    }
    extern char **environ; /* the program's, with what it set */
    for (char **e = environ; e && *e; e++) msr_sb_putn(&in, *e, (int64_t)strlen(*e) + 1);
    msr_sb_putn(&in, "", 1);
    msr_sb_putn(&in, body, blen);
    msr_txt t = msr_sb_finish(&in);
    int32_t code = msr_ws_host(MSR_WS_RUN, (argv ? 2 : 0) | (out ? 1 : 0), t.ptr, (int32_t)t.len, NULL, 0);
    msr_txt_release(t);
    if (code == -3) { /* refused (a batch file's argument cmd.exe would run): why */
        int32_t n = msr_ws_host(MSR_WS_TAKE, 0, NULL, 0, NULL, 0);
        char why[sizeof msr_run_refused];
        if (n > 0 && n < (int32_t)sizeof why) {
            msr_ws_host(MSR_WS_TAKE, 0, NULL, 0, why, n);
            why[n] = 0;
            snprintf(msr_run_refused, sizeof msr_run_refused, "%s", why);
        }
        return -1;
    }
    if (out) { /* what it printed: its size, then the bytes */
        int32_t n = msr_ws_host(MSR_WS_TAKE, 0, NULL, 0, NULL, 0);
        char *b = n > 0 ? malloc((size_t)n) : NULL;
        if (b) {
            msr_ws_host(MSR_WS_TAKE, 0, NULL, 0, b, n);
            msr_sb_putn(out, b, n);
            free(b);
        }
    }
    return code;
}
#endif

/* Run a shell command; its exit code (-1 if it couldn't start). */
MSR_FN int64_t msr_os_run(msr_txt cmd) {
    fflush(stdout);
    fflush(stderr);
#ifdef __wasi__
    int r = (int)msr_ws_run(false, cmd.ptr, cmd.len, NULL, NULL);
#else
    char *c = msr_cstr(cmd);
    int r = system(c);
    msr_free(c);
#endif
#if !defined(_WIN32) && !defined(__wasi__)
    if (r != -1 && WIFEXITED(r)) r = WEXITSTATUS(r);
#endif
    return r;
}

/* Run a shell command and give back what it printed. */
MSR_FN msr_txt msr_os_output(msr_txt cmd) {
    msr_native_failed = false;
    fflush(stdout);
    char *c = msr_cstr(cmd);
#ifdef __wasi__
    msr_sb out = msr_sb_new();
    if (msr_ws_run(false, cmd.ptr, cmd.len, &out, NULL) == -1) {
        msr_native_fail("can't run '%s': the shell couldn't start", c);
        msr_free(c);
        msr_txt_release(msr_sb_finish(&out));
        return MSR_LIT("", 0);
    }
    msr_free(c);
    return msr_sb_finish(&out);
#else
#ifdef _WIN32
    FILE *f = _popen(c, "rb");
#else
    FILE *f = popen(c, "r");
#endif
    if (!f) {
        msr_native_fail("can't run '%s': %s", c, strerror(errno));
        msr_free(c);
        return MSR_LIT("", 0);
    }
    msr_sb sb = msr_sb_new();
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) msr_sb_putn(&sb, buf, (int64_t)n);
#ifdef _WIN32
    _pclose(f);
#else
    pclose(f);
#endif
    msr_free(c);
    return msr_sb_finish(&sb);
#endif
}

/* ---- running a program without a shell (os.run_args / os.output_args) ----
   The arguments arrive joined by NUL bytes. Each one reaches the program as
   it is: no shell sees them, so text from users can't add commands. A
   program named without a folder is looked up on PATH (never the current
   folder). Returns the exit code (-1: couldn't start); with `out`, what the
   program printed is collected there. */
#ifdef _WIN32
#include <io.h>
#include <process.h>

/* one argument quoted the way the C runtime splits a command line */
static void msr_quote_warg(msr_sb *sb, const char *a, int64_t n) {
    bool plain = n > 0;
    for (int64_t i = 0; i < n; i++)
        if (a[i] == ' ' || a[i] == '\t' || a[i] == '\n' || a[i] == '\v' || a[i] == '"') plain = false;
    if (plain) {
        msr_sb_putn(sb, a, n);
        return;
    }
    msr_sb_putn(sb, "\"", 1);
    for (int64_t i = 0;; i++) {
        int64_t bs = 0;
        while (i < n && a[i] == '\\') bs++, i++;
        if (i >= n) {
            for (int64_t k = 0; k < bs * 2; k++) msr_sb_putn(sb, "\\", 1);
            break;
        }
        int64_t times = a[i] == '"' ? bs * 2 + 1 : bs;
        for (int64_t k = 0; k < times; k++) msr_sb_putn(sb, "\\", 1);
        msr_sb_putn(sb, a + i, 1);
    }
    msr_sb_putn(sb, "\"", 1);
}

/* UTF-8 -> UTF-16 (wchar_t), NUL-terminated */
static wchar_t *msr_widen(const char *s, int64_t n) {
    wchar_t *out = malloc(sizeof(wchar_t) * ((size_t)n * 2 + 1));
    int64_t k = 0;
    for (int64_t i = 0; i < n;) {
        int len;
        int32_t cp = msr_rx_decode(s, n, i, &len);
        i += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[k++] = (wchar_t)(0xD800 + (cp >> 10));
            out[k++] = (wchar_t)(0xDC00 + (cp & 0x3FF));
        } else {
            out[k++] = (wchar_t)cp;
        }
    }
    out[k] = 0;
    return out;
}

/* the program's full path, found on PATH, or NULL (only when named without a folder) */
static wchar_t *msr_find_program(const wchar_t *name) {
    if (wcspbrk(name, L"\\/:")) return NULL;
    const wchar_t *p = _wgetenv(L"PATH");
    if (!p) return NULL;
    size_t plen = wcslen(p);
    wchar_t *path = malloc(sizeof(wchar_t) * (plen + 1));
    memcpy(path, p, sizeof(wchar_t) * (plen + 1));
    bool has_ext = wcschr(name, L'.') != NULL;
    const wchar_t *exts[] = {L"", L".exe", L".com", L".bat", L".cmd"};
    wchar_t *found = NULL;
    wchar_t *dir = path;
    while (dir && !found) {
        wchar_t *semi = wcschr(dir, L';');
        if (semi) *semi = 0;
        if (*dir)
            for (int k = has_ext ? 0 : 1; k < 5 && !found; k++) {
                size_t len = wcslen(dir) + wcslen(name) + 8;
                wchar_t *cand = malloc(sizeof(wchar_t) * len);
                _snwprintf(cand, len, L"%ls%ls%ls%ls", dir, dir[wcslen(dir) - 1] == L'\\' ? L"" : L"\\", name, exts[k]);
                cand[len - 1] = 0;
                if (_waccess(cand, 0) == 0) found = cand;
                else free(cand);
                if (has_ext) break;
            }
        dir = semi ? semi + 1 : NULL;
    }
    free(path);
    return found;
}
#elif !defined(__wasi__)
#include <fcntl.h>
#include <sys/wait.h>
#endif


/* to[0], to[1]: files the program's output and errors go to (NULL: where
   ours go; the same path twice: one file for both) */
static int64_t msr_run_argv_to(msr_txt joined, msr_sb *out, const char *const *to);
static int64_t msr_run_argv(msr_txt joined, msr_sb *out) { return msr_run_argv_to(joined, out, NULL); }

static int64_t msr_run_argv_to(msr_txt joined, msr_sb *out, const char *const *to) {
    msr_run_refused[0] = 0;
    fflush(stdout);
    fflush(stderr);
    if (joined.len == 0) return -1;
#ifdef _WIN32
    int argc = 1;
    for (int64_t i = 0; i < joined.len; i++) argc += joined.ptr[i] == '\0';
    wchar_t **wargv = malloc(sizeof(wchar_t *) * ((size_t)argc + 1));
    int k = 0;
    for (int64_t i = 0, start = 0; i <= joined.len; i++) {
        if (i < joined.len && joined.ptr[i] != '\0') continue;
        msr_sb q = msr_sb_new();
        msr_quote_warg(&q, joined.ptr + start, i - start);
        msr_txt qt = msr_sb_finish(&q);
        wargv[k++] = msr_widen(qt.ptr, qt.len);
        msr_txt_release(qt);
        start = i + 1;
    }
    wargv[k] = NULL;
    int64_t n0 = 0;
    while (n0 < joined.len && joined.ptr[n0]) n0++;
    wchar_t *wname = msr_widen(joined.ptr, n0);
    wchar_t *exe = msr_find_program(wname);
    bool has_dir = wcspbrk(wname, L"\\/:") != NULL;
    int64_t code = -1;
    /* A .bat or .cmd file runs in cmd.exe, which reads its arguments again
       with its own rules: & | < > ^ % ! and quotes in them could start other
       commands (no quoting is safe for every case), so such arguments are
       refused. */
    const wchar_t *target = exe ? exe : wname;
    size_t tl = wcslen(target);
    if ((exe || has_dir) && tl >= 4 && (!_wcsicmp(target + tl - 4, L".bat") || !_wcsicmp(target + tl - 4, L".cmd"))) {
        for (int64_t i = n0 + 1, start = n0 + 1; i <= joined.len && !msr_run_refused[0]; i++) {
            if (i < joined.len && joined.ptr[i] != '\0') continue;
            for (int64_t j = start; j < i; j++)
                if (strchr("&|<>^%!\"()\r\n", joined.ptr[j])) {
                    snprintf(msr_run_refused, sizeof msr_run_refused,
                             "can't pass '%.*s' to the batch file '%.*s': cmd.exe would read the %c in it as part of a command",
                             (int)(i - start > 60 ? 60 : i - start), joined.ptr + start, (int)n0, joined.ptr, joined.ptr[j]);
                    break;
                }
            start = i + 1;
        }
    }
    if ((exe || has_dir) && !msr_run_refused[0]) { /* never from the current folder */
        int fds[2] = {-1, -1}, saved = -1;
        if (out && _pipe(fds, 65536, 0x8000 /* _O_BINARY */ | 0x0080 /* _O_NOINHERIT */) == 0) {
            saved = _dup(1);
            _dup2(fds[1], 1);
        }
        int tf[2] = {-1, -1}, tsaved[2] = {-1, -1};
        for (int s = 0; to && s < 2; s++) {
            if (!to[s]) continue;
            if (s == 1 && to[0] && !strcmp(to[0], to[1])) tf[1] = _dup(tf[0]); /* one file for both */
            else tf[s] = _open(to[s], 0x0001 /* _O_WRONLY */ | 0x0100 /* _O_CREAT */ | 0x0200 /* _O_TRUNC */ | 0x8000 /* _O_BINARY */, 0600);
            if (tf[s] < 0) continue;
            tsaved[s] = _dup(s + 1);
            _dup2(tf[s], s + 1);
        }
        intptr_t h = _wspawnv(_P_NOWAIT, exe ? exe : wname, (const wchar_t *const *)wargv);
        for (int s = 0; s < 2; s++) {
            if (tsaved[s] >= 0) {
                _dup2(tsaved[s], s + 1);
                _close(tsaved[s]);
            }
            if (tf[s] >= 0) _close(tf[s]);
        }
        if (saved >= 0) {
            _dup2(saved, 1);
            _close(saved);
            _close(fds[1]);
            char buf[4096];
            int got;
            while (h != -1 && (got = _read(fds[0], buf, sizeof buf)) > 0) msr_sb_putn(out, buf, got);
            _close(fds[0]);
        }
        if (h != -1) {
            int status = 0;
            if (_cwait(&status, h, 0) != -1) code = status;
        }
    }
    free(wname);
    free(exe);
    for (int i = 0; i < k; i++) free(wargv[i]);
    free(wargv);
    return code;
#elif defined(__wasi__)
    return msr_ws_run(true, joined.ptr, joined.len, out, to);
#else
    int argc = 1;
    for (int64_t i = 0; i < joined.len; i++) argc += joined.ptr[i] == '\0';
    char *copy = malloc((size_t)joined.len + 1);
    memcpy(copy, joined.ptr, (size_t)joined.len);
    copy[joined.len] = '\0';
    char **argv = malloc(sizeof(char *) * ((size_t)argc + 1));
    int k = 0;
    argv[k++] = copy;
    for (int64_t i = 0; i < joined.len; i++)
        if (copy[i] == '\0') argv[k++] = copy + i + 1;
    argv[k] = NULL;
    int fds[2] = {-1, -1};
    if (out && pipe(fds) != 0) {
        free(copy);
        free(argv);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (out) {
            dup2(fds[1], 1);
            close(fds[0]);
            close(fds[1]);
        }
        for (int s = 0; to && s < 2; s++) {
            if (!to[s]) continue;
            if (s == 1 && to[0] && !strcmp(to[0], to[1])) {
                dup2(1, 2); /* one file for both */
                continue;
            }
            int fd = open(to[s], O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd >= 0) dup2(fd, s + 1);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    free(copy);
    free(argv);
    if (out) {
        close(fds[1]);
        char buf[4096];
        ssize_t got;
        while (pid > 0 && (got = read(fds[0], buf, sizeof buf)) > 0) msr_sb_putn(out, buf, got);
        close(fds[0]);
    }
    if (pid < 0) return -1;
    int status;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status) == 127 ? -1 : WEXITSTATUS(status);
    if (to && WIFSIGNALED(status)) return 128 + WTERMSIG(status); /* the compiler's test runner: as the C one counts it */
    return -1;
#endif
}

/* For the compiler written in Messer (compiler/driver.msr): what the C
   compiler's process.c does. Run a program (no shell) with its output and
   errors in files ("" for ours; the same path twice: one file); set an
   environment variable for the programs it runs; a temporary file's path
   (on Linux and macOS in a folder only this user can open). */
MSR_FN int64_t msr_os_run_to(msr_txt joined, msr_txt out_path, msr_txt err_path) {
    char *o = out_path.len ? msr_cstr(out_path) : NULL, *e = err_path.len ? msr_cstr(err_path) : NULL;
    const char *to[2] = {o, e};
    int64_t code = msr_run_argv_to(joined, NULL, to);
    if (o) msr_free(o);
    if (e) msr_free(e);
    return code;
}

MSR_FN void msr_os_make_exe(msr_txt path) { /* a copied executable stays one (Linux, macOS) */
#ifndef _WIN32
    char *p = msr_cstr(path);
    chmod(p, 0755);
    msr_free(p);
#else
    (void)path;
#endif
}

MSR_FN void msr_os_setenv(msr_txt name, msr_txt value) {
    char *n = msr_cstr(name), *v = msr_cstr(value);
#ifdef _WIN32
    _putenv_s(n, v);
#else
    setenv(n, v, 1);
#endif
    msr_free(n);
    msr_free(v);
}

#ifndef _WIN32
static char *msr_private_tmp;
static void msr_private_tmp_remove(void) {
    if (msr_private_tmp) rmdir(msr_private_tmp); /* empty by now: the files were removed */
}
#else
__declspec(dllimport) unsigned long __stdcall GetTempPathA(unsigned long, char *);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId(void);
#endif

MSR_FN msr_txt msr_os_temp_path(msr_txt suffix) {
    static int counter;
    char buf[4400];
    char *sfx = msr_cstr(suffix);
#ifdef _WIN32
    char dir[300];
    unsigned long n = GetTempPathA(sizeof dir, dir);
    if (n == 0 || n >= sizeof dir) strcpy(dir, ".\\");
    snprintf(buf, sizeof buf, "%smesser-%lu-%d%s", dir, GetCurrentProcessId(), ++counter, sfx);
#elif defined(__wasi__) /* no private folders: TMPDIR (or the current folder), named by the time */
    const char *dir = getenv("TMPDIR");
    snprintf(buf, sizeof buf, "%s/messer-%lld-%d%s", dir && *dir ? dir : ".", (long long)time(NULL), ++counter, sfx);
#else
    if (!msr_private_tmp) {
        const char *dir = getenv("TMPDIR");
        if (!dir || !*dir) dir = "/tmp";
        char *t = malloc(strlen(dir) + 20);
        sprintf(t, "%s/messer-XXXXXX", dir);
        if (mkdtemp(t)) {
            msr_private_tmp = t;
            atexit(msr_private_tmp_remove);
        } else {
            free(t);
            msr_private_tmp = ".";
        }
    }
    snprintf(buf, sizeof buf, "%s/%d%s", msr_private_tmp, ++counter, sfx);
#endif
    msr_free(sfx);
    return msr_txt_from(buf, (int64_t)strlen(buf));
}

MSR_FN int64_t msr_os_run_args(msr_txt joined) { return msr_run_argv(joined, NULL); }

MSR_FN msr_txt msr_os_output_args(msr_txt joined) {
    msr_native_failed = false;
    msr_sb sb = msr_sb_new();
    int64_t code = msr_run_argv(joined, &sb);
    if (code == -1) {
        msr_txt_release(msr_sb_finish(&sb));
        int64_t n = 0;
        while (n < joined.len && joined.ptr[n]) n++;
        if (msr_run_refused[0]) msr_native_fail("%s", msr_run_refused);
        else msr_native_fail("can't run '%.*s'", (int)n, joined.ptr);
        return MSR_LIT("", 0);
    }
    return msr_sb_finish(&sb);
}

/* Bytes to stdout exactly as they are (no \r added before \n on Windows),
   after what was printed so far: messer fmt --stdout / --stdin in the
   compiler written in Messer. */
MSR_FN void msr_io_write_raw(msr_txt s) {
    fflush(stdout);
#ifdef _WIN32
    int old = _setmode(_fileno(stdout), 0x8000 /* _O_BINARY */);
#endif
    fwrite(s.ptr, 1, (size_t)s.len, stdout);
    fflush(stdout);
#ifdef _WIN32
    if (old != -1) _setmode(_fileno(stdout), old);
#endif
}

/* A file that can be removed: Windows refuses to delete a read-only file
   (git's objects are), so the attribute goes; elsewhere nothing to do. */
MSR_FN void msr_os_writable(msr_txt path) {
#ifdef _WIN32
    MSR_NUL_PATH(path, );
    char *p = msr_cstr(path);
    _chmod(p, 0x0080 /* _S_IWRITE */ | 0x0100 /* _S_IREAD */);
    msr_free(p);
#else
    (void)path;
#endif
}
/* All of stdin, as bytes (an editor's text for messer fmt --stdin). */
MSR_FN msr_txt msr_io_read_stdin(void) {
#ifdef _WIN32
    _setmode(_fileno(stdin), 0x8000 /* _O_BINARY */);
#endif
    msr_sb sb = msr_sb_new();
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) msr_sb_putn(&sb, buf, (int64_t)n);
    return msr_sb_finish(&sb);
}

/* messer lsp reads the editor's messages from stdin: a header line at a time,
   then exactly n bytes, and asks whether more is waiting (to let the typing
   settle before checking). Its own buffer over the file descriptor, so what
   is waiting is known: stdio's buffer would hide it. */
#if !defined(__wasi__)
#ifdef _WIN32
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall ReadFile(void *, void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) int __stdcall PeekNamedPipe(void *, void *, unsigned long, unsigned long *, unsigned long *, unsigned long *);
__declspec(dllimport) void __stdcall Sleep(unsigned long);
#else
#include <poll.h>
#endif
static char msr_in_buf[65536];
static int msr_in_at, msr_in_end;
static bool msr_in_eof;
static bool msr_in_fill(void) {
    if (msr_in_eof) return false;
#ifdef _WIN32
    unsigned long n = 0;
    if (!ReadFile(GetStdHandle((unsigned long)-10 /* STD_INPUT_HANDLE */), msr_in_buf, sizeof msr_in_buf, &n, NULL) || n == 0) {
        msr_in_eof = true;
        return false;
    }
#else
    ssize_t n;
    do n = read(0, msr_in_buf, sizeof msr_in_buf);
    while (n < 0 && errno == EINTR);
    if (n <= 0) {
        msr_in_eof = true;
        return false;
    }
#endif
    msr_in_at = 0;
    msr_in_end = (int)n;
    return true;
}
/* a line without its \r\n */
MSR_FN msr_txt msr_io_stdin_line(void) {
    msr_sb sb = msr_sb_new();
    for (;;) {
        if (msr_in_at == msr_in_end && !msr_in_fill()) break;
        char c = msr_in_buf[msr_in_at++];
        if (c == '\n') break;
        msr_sb_putc(&sb, c);
    }
    if (sb.len > 0 && sb.b->data[sb.len - 1] == '\r') sb.len--;
    return msr_sb_finish(&sb);
}
/* n bytes (fewer at the end of the input) */
MSR_FN msr_txt msr_io_stdin_bytes(int64_t n) {
    msr_sb sb = msr_sb_new();
    while (n > 0) {
        if (msr_in_at == msr_in_end && !msr_in_fill()) break;
        int64_t k = msr_in_end - msr_in_at;
        if (k > n) k = n;
        msr_sb_putn(&sb, msr_in_buf + msr_in_at, k);
        msr_in_at += (int)k;
        n -= k;
    }
    return msr_sb_finish(&sb);
}
MSR_FN bool msr_io_stdin_ended(void) { return msr_in_eof && msr_in_at == msr_in_end; }
/* whether input comes within ms milliseconds (or the input ended) */
MSR_FN bool msr_io_stdin_waiting(int64_t ms) {
    if (msr_in_at < msr_in_end || msr_in_eof) return true;
#ifdef _WIN32
    void *h = GetStdHandle((unsigned long)-10);
    for (int64_t waited = 0;; waited += 10) {
        unsigned long avail = 0;
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) return true; /* not a pipe, or it closed: let the read say */
        if (avail > 0) return true;
        if (waited >= ms) return false;
        Sleep(10);
    }
#else
    struct pollfd p = {0, POLLIN, 0};
    int r;
    do r = poll(&p, 1, (int)ms);
    while (r < 0 && errno == EINTR);
    return r != 0;
#endif
}
#endif
/* The processor the program runs on: "x86_64", "arm64" or "other" (the
   compiler written in Messer checks it before --native, as main.c does) */
MSR_FN msr_txt msr_os_arch(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return MSR_LIT("x86_64", 6);
#elif defined(__aarch64__) || defined(_M_ARM64)
    return MSR_LIT("arm64", 5);
#else
    return MSR_LIT("other", 5);
#endif
}

MSR_FN msr_txt msr_os_name(void) {
#if defined(_WIN32)
    return MSR_LIT("windows", 7);
#elif defined(__APPLE__)
    return MSR_LIT("macos", 5);
#elif defined(__linux__)
    return MSR_LIT("linux", 5);
#elif defined(__wasi__) /* the system the runner runs on: the programs it starts are that system's */
    const char *s = getenv("MESSER_WASI_OS");
    return s && *s ? msr_txt_from(s, (int64_t)strlen(s)) : MSR_LIT("unix", 4);
#else
    return MSR_LIT("unix", 4);
#endif
}

/* ------------------------------------------------------------------ */
/* Crashes: recursion that's too deep, or a bad pointer in unsafe code. */
/* Instead of dying silently (and losing buffered output), flush what  */
/* the program printed and panic with a message.                       */
/* ------------------------------------------------------------------ */

static void msr_crash(const char *what) {
    fflush(stdout);
    fputs("panic: ", stderr);
    fputs(what, stderr);
    fputs("\n", stderr);
    msr_print_trace(0);
    fflush(stderr);
    _exit(101);
}

#ifdef _WIN32
typedef struct { unsigned long code; } msr_exc_record; /* the start of EXCEPTION_RECORD */
typedef struct { msr_exc_record *rec; void *ctx; } msr_exc_pointers;
__declspec(dllimport) void *__stdcall AddVectoredExceptionHandler(unsigned long, long(__stdcall *)(msr_exc_pointers *));
__declspec(dllimport) int __stdcall SetThreadStackGuarantee(unsigned long *);

static long __stdcall msr_on_exception(msr_exc_pointers *ep) {
    unsigned long code = ep->rec->code;
    if (code == 0xC00000FDul) msr_crash("stack overflow: the recursion is too deep (or never ends)");
    if (code == 0xC0000005ul) msr_crash("invalid memory access (a bad pointer in unsafe code, or a bug in Messer)");
    return 0; /* not ours: keep looking */
}

static void msr_install_crash_handler(void) {
    unsigned long reserve = 64 * 1024; /* stack kept free for the handler after an overflow */
    SetThreadStackGuarantee(&reserve);
    AddVectoredExceptionHandler(1, msr_on_exception);
}
#elif defined(__wasi__)
/* WebAssembly traps on bad memory by itself. At the start: wasi-libc's
   current folder is "/", so relative paths would land at the root; the
   runner says where the program really is (MESSER_WASI_CWD) */
static void msr_install_crash_handler(void) {
    const char *d = getenv("MESSER_WASI_CWD");
    if (d && *d) (void)chdir(d);
}
/* for the runner after a trap: what the program printed, still in the buffers */
__attribute__((export_name("msr_flush"))) void msr_wasi_flush(void) {
    fflush(stdout);
    fflush(stderr);
}
#else
#include <signal.h>

static void msr_on_signal(int sig) {
    (void)sig;
    msr_crash("stack overflow (the recursion is too deep) or invalid memory access (a bad pointer in unsafe code)");
}

static void msr_install_crash_handler(void) {
    static char alt[64 * 1024]; /* the handler runs here, since the normal stack may be full */
    stack_t ss;
    ss.ss_sp = alt;
    ss.ss_size = sizeof alt;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = msr_on_signal;
    sa.sa_flags = SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}
#endif

/* ------------------------------------------------------------------ */
/* Program start and end                                               */
/* ------------------------------------------------------------------ */

/* MESSER_PROFILE=1 (for measuring the compiler): a thread samples where the
   program is about every 0.1 ms and prints the busiest addresses at exit
   ("prof <count> <address>", relative to where the program was loaded; nm
   on the program names them). Both backends. */
#ifdef _WIN32
__declspec(dllimport) unsigned long __stdcall SuspendThread(void *);
__declspec(dllimport) unsigned long __stdcall ResumeThread(void *);
__declspec(dllimport) int __stdcall GetThreadContext(void *, void *);
__declspec(dllimport) void *__stdcall CreateThread(void *, size_t, unsigned long(__stdcall *)(void *), void *, unsigned long, unsigned long *);
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) void *__stdcall GetCurrentThread(void);
__declspec(dllimport) int __stdcall DuplicateHandle(void *, void *, void *, void **, unsigned long, int, unsigned long);
__declspec(dllimport) void *__stdcall GetModuleHandleA(const char *);
static void *msr_prof_main;
static volatile long msr_prof_stop;
static struct { uintptr_t at; uint64_t n; } msr_prof[16384];
static unsigned long __stdcall msr_prof_thread(void *unused) {
    (void)unused;
    static _Alignas(16) unsigned char ctx[1232]; /* CONTEXT (x64): flags at 0x30, Rip at 0xF8 */
    while (!msr_prof_stop) {
        for (volatile int k = 0; k < 100000; k++) /* about 0.1 ms (Sleep(1) waits ~15 ms on Windows) */
            ;
        if (SuspendThread(msr_prof_main) == (unsigned long)-1) continue;
        *(uint32_t *)(ctx + 0x30) = 0x100001; /* CONTEXT_CONTROL */
        if (GetThreadContext(msr_prof_main, ctx)) {
            uintptr_t at = *(uint64_t *)(ctx + 0xF8);
            size_t h = (at >> 2) * 0x9E3779B97F4A7C15ull >> 50;
            while (msr_prof[h].at && msr_prof[h].at != at) h = (h + 1) & 16383;
            msr_prof[h].at = at;
            msr_prof[h].n++;
        }
        ResumeThread(msr_prof_main);
    }
    return 0;
}
static int msr_prof_cmp(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[1], y = ((const uint64_t *)b)[1];
    return x < y ? 1 : x > y ? -1 : 0;
}
#endif

/* ---- threads: spawn f(...) and t.wait() (programs with MSR_THREADS) ----
   A task is one block the generated code lays out: this header, then the
   result (struct TK_...), then the arguments (one struct per spawn site).
   run (on the new thread) calls the function with the arguments, stores the
   result and releases the arguments; drop releases the result. The handle
   is counted like any value; the last release waits for the thread, so no
   thread outlives every handle to it. */
#ifdef MSR_THREADS
#ifndef MSR_THREAD_INIT
#define MSR_THREAD_INIT() ((void)0) /* the native runtime sets up each thread's error slot here */
#endif
#ifndef _WIN32
#include <pthread.h>
#endif
typedef struct msr_task {
    int64_t rc;
    void (*run)(struct msr_task *);
    void (*drop)(struct msr_task *);
#ifdef _WIN32
    void *thread;
#else
    pthread_t tid;
    pthread_mutex_t lock;
    int joined;
    int finished; /* set as the thread ends (t.done()); fits the padding after joined */
#endif
} msr_task;
typedef msr_task *msr_taskp; /* task[R] values */

MSR_FN msr_task *msr_task_new(size_t size) {
    msr_task *t = calloc(1, size);
    if (!t) msr_panic("out of memory", 0);
    t->rc = 1;
    MSR_LIVE(1);
    return t;
}

#ifdef _WIN32
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void *, unsigned long);
__declspec(dllimport) int __stdcall CloseHandle(void *);
static unsigned long __stdcall msr_task_main(void *p) {
    unsigned long reserve = 64 * 1024; /* as the main thread: room for the stack overflow message */
    SetThreadStackGuarantee(&reserve);
    MSR_THREAD_INIT();
    msr_task *volatile t = p;
    msr_jmp_buf jb;
    if (MSR_SETJMP(jb) == 0) {
        msr_guard_jb = &jb;
        t->run(t);
    }
    msr_guard_jb = NULL;
    msr_guard_conn = 0;
    msr_pool_drain();
    __atomic_sub_fetch(&msr_mt, 1, __ATOMIC_RELEASE); /* the last thing this thread does with values */
    return 0;
}
MSR_FN void msr_task_start(msr_task *t) {
    __atomic_add_fetch(&msr_mt, 1, __ATOMIC_SEQ_CST);
    t->thread = CreateThread(NULL, (size_t)8 << 20, msr_task_main, t, 0x00010000 /* the size reserves the stack */, NULL);
    if (!t->thread) msr_panic("can't start a thread", 0);
}
MSR_FN void msr_task_join(msr_task *t) { WaitForSingleObject(t->thread, 0xFFFFFFFFul); }
MSR_FN bool msr_task_finished(msr_task *t) { return WaitForSingleObject(t->thread, 0) == 0; }
static void msr_task_close(msr_task *t) { CloseHandle(t->thread); }
#else
static void *msr_task_main(void *p) {
    MSR_THREAD_INIT();
    msr_task *volatile t = p;
    msr_jmp_buf jb;
    if (MSR_SETJMP(jb) == 0) {
        msr_guard_jb = &jb;
        t->run(t);
    }
    msr_guard_jb = NULL;
    msr_guard_conn = 0;
    msr_pool_drain();
    __atomic_sub_fetch(&msr_mt, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&t->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}
MSR_FN bool msr_task_finished(msr_task *t) { return __atomic_load_n(&t->finished, __ATOMIC_ACQUIRE) != 0; }
MSR_FN void msr_task_start(msr_task *t) {
    __atomic_add_fetch(&msr_mt, 1, __ATOMIC_SEQ_CST);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, (size_t)8 << 20);
    pthread_mutex_init(&t->lock, NULL);
    if (pthread_create(&t->tid, &a, msr_task_main, t)) msr_panic("can't start a thread", 0);
    pthread_attr_destroy(&a);
}
MSR_FN void msr_task_join(msr_task *t) {
    pthread_mutex_lock(&t->lock);
    if (!t->joined) {
        pthread_join(t->tid, NULL);
        t->joined = 1;
    }
    pthread_mutex_unlock(&t->lock);
}
static void msr_task_close(msr_task *t) { pthread_mutex_destroy(&t->lock); }
#endif

MSR_FN void msr_task_retain(msr_task **t) {
    if (*t) MSR_RC_INC((*t)->rc);
}
MSR_FN void msr_task_release(msr_task **t) {
    msr_task *k = *t;
    if (!k || !MSR_RC_DROP(k->rc)) return;
    msr_task_join(k);
    msr_task_close(k);
    k->drop(k);
    free(k);
    MSR_LIVE(-1);
}
#endif

/* ---- channels: channel[T](), send, recv, close, for v in ch ----
   A counted handle to a queue of values with no size limit, so send never
   waits; a value sent is the channel's (the generated code passes it owned)
   until recv hands it on. recv waits for a value and gives false once the
   channel is closed and empty. A recv that could only wait forever (nothing
   queued, not closed, and no other thread running that could send) panics
   instead: it rechecks every 50 ms while it waits, so it also notices the
   last other thread finishing without closing the channel. The queue's
   memory is plain malloc (it outlives any region). */
#ifdef _WIN32
__declspec(dllimport) void __stdcall InitializeSRWLock(void *);
__declspec(dllimport) void __stdcall AcquireSRWLockExclusive(void *);
__declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(void *);
__declspec(dllimport) void __stdcall InitializeConditionVariable(void *);
__declspec(dllimport) int __stdcall SleepConditionVariableSRW(void *, void *, unsigned long, unsigned long);
__declspec(dllimport) void __stdcall WakeAllConditionVariable(void *);
typedef struct { void *p; } msr_lock_t;
typedef struct { void *p; } msr_cond_t;
#define msr_lock_init(l) InitializeSRWLock(l)
#define msr_lock_free(l) ((void)0)
#define msr_lock(l) AcquireSRWLockExclusive(l)
#define msr_unlock(l) ReleaseSRWLockExclusive(l)
#define msr_cond_init(c) InitializeConditionVariable(c)
#define msr_cond_free(c) ((void)0)
#define msr_cond_wait_ms(c, l, ms) ((void)SleepConditionVariableSRW((c), (l), (ms), 0))
#define msr_cond_wake(c) WakeAllConditionVariable(c)
#else
#include <pthread.h>
typedef pthread_mutex_t msr_lock_t;
typedef pthread_cond_t msr_cond_t;
#define msr_lock_init(l) pthread_mutex_init((l), NULL)
#define msr_lock_free(l) pthread_mutex_destroy(l)
#define msr_lock(l) pthread_mutex_lock(l)
#define msr_unlock(l) pthread_mutex_unlock(l)
#define msr_cond_init(c) pthread_cond_init((c), NULL)
#define msr_cond_free(c) pthread_cond_destroy(c)
static void msr_cond_wait_ms(msr_cond_t *c, msr_lock_t *l, long ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += ms * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(c, l, &ts);
}
#define msr_cond_wake(c) pthread_cond_broadcast(c)
#endif

typedef struct msr_chan {
    int64_t rc;
    msr_lock_t lock;
    msr_cond_t cond;
    char *buf;                /* a ring of cap elements of esz bytes; n of them from head on */
    int64_t esz, cap, head, n;
    int closed;
    int64_t kind;             /* the native runtime's element kind (unused by C code) */
    void (*drop)(struct msr_chan *, void *); /* releases one element (NULL: plain numbers) */
} msr_chan;
typedef msr_chan *msr_chanp; /* channel[T] values */

MSR_FN msr_chan *msr_chan_new(int64_t esz, void (*drop)(msr_chan *, void *)) {
    msr_chan *c = calloc(1, sizeof(msr_chan));
    if (!c) msr_panic("out of memory", 0);
    c->rc = 1;
    c->esz = esz ? esz : 1;
    c->drop = drop;
    msr_lock_init(&c->lock);
    msr_cond_init(&c->cond);
    MSR_LIVE(1);
    return c;
}
MSR_FN void msr_chan_retain(msr_chan **c) {
    if (*c) MSR_RC_INC((*c)->rc);
}
MSR_FN void msr_chan_release(msr_chan **cp) {
    msr_chan *c = *cp;
    if (!c || !MSR_RC_DROP(c->rc)) return;
    if (c->drop)
        for (int64_t i = 0; i < c->n; i++) c->drop(c, c->buf + ((c->head + i) % c->cap) * c->esz);
    free(c->buf);
    msr_cond_free(&c->cond);
    msr_lock_free(&c->lock);
    free(c);
    MSR_LIVE(-1);
}
/* Can another thread still send? (A spawned thread counts itself in msr_mt,
   so 0 means the caller is the only thread.) */
static inline bool msr_others_running(void) {
#ifdef MSR_THREADS
    return __atomic_load_n(&msr_mt, __ATOMIC_ACQUIRE) != 0;
#else
    return false;
#endif
}
MSR_FN void msr_chan_send(msr_chan *c, const void *v, int line) {
    msr_lock(&c->lock);
    if (c->closed) {
        msr_unlock(&c->lock);
        msr_panic("send() on a closed channel", line);
    }
    if (c->n == c->cap) { /* grow, keeping the order */
        int64_t cap = c->cap ? c->cap * 2 : 8;
        char *b = malloc((size_t)(cap * c->esz));
        if (!b) msr_panic("out of memory", line);
        for (int64_t i = 0; i < c->n; i++) memcpy(b + i * c->esz, c->buf + ((c->head + i) % c->cap) * c->esz, (size_t)c->esz);
        free(c->buf);
        c->buf = b;
        c->cap = cap;
        c->head = 0;
    }
    memcpy(c->buf + ((c->head + c->n) % c->cap) * c->esz, v, (size_t)c->esz);
    c->n++;
    msr_cond_wake(&c->cond);
    msr_unlock(&c->lock);
}
MSR_FN bool msr_chan_recv(msr_chan *c, void *out, int line) {
    msr_lock(&c->lock);
    while (c->n == 0 && !c->closed) {
        if (!msr_others_running()) {
            msr_unlock(&c->lock);
            msr_panic("recv() would wait forever: the channel is empty, not closed, and no other thread is running "
                      "(close() it when the senders are done)",
                      line);
        }
        msr_cond_wait_ms(&c->cond, &c->lock, 50);
    }
    if (c->n == 0) {
        msr_unlock(&c->lock);
        return false;
    }
    memcpy(out, c->buf + c->head * c->esz, (size_t)c->esz);
    c->head = (c->head + 1) % c->cap;
    c->n--;
    msr_unlock(&c->lock);
    return true;
}
MSR_FN void msr_chan_close(msr_chan *c) {
    msr_lock(&c->lock);
    c->closed = 1;
    msr_cond_wake(&c->cond);
    msr_unlock(&c->lock);
}

/* ---- networking (lib/net.msr): TCP, UDP, host names ----
   Only in programs that import net (the C backend defines MSR_NET for them;
   the native runtime always has it). The C side only moves bytes: URLs,
   HTTP and WebSocket framing are written in Messer.
   A socket is a handle into a table: (generation << 24) | (slot + 1), so a
   closed or made-up handle is an error, never someone else's socket.
   Every wait has a timeout in seconds (0 or less: wait as long as it takes).
   Windows: ws2_32.dll is loaded on the first call, so programs that don't
   use the network don't load it (and nothing extra is linked). */
#ifdef MSR_NET
#ifdef _WIN32
typedef uintptr_t msr_sock;
#define MSR_NO_SOCK (~(uintptr_t)0)
struct msr_addrinfo { /* Windows' ADDRINFOA */
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    size_t ai_addrlen;
    char *ai_canonname;
    void *ai_addr;
    struct msr_addrinfo *ai_next;
};
struct msr_pollfd {
    msr_sock fd;
    short events, revents;
};
#define MSR_AF_UNSPEC 0
#define MSR_AF_INET 2
#define MSR_AF_INET6 23
#define MSR_SOCK_STREAM 1
#define MSR_SOCK_DGRAM 2
#define MSR_SOL_SOCKET 0xffff
#define MSR_SO_REUSEADDR 0
#define MSR_SO_ERROR 0x1007
#define MSR_IPPROTO_TCP 6
#define MSR_TCP_NODELAY 1
#define MSR_AI_PASSIVE 1
#define MSR_NI_NUMERIC 10 /* NI_NUMERICHOST | NI_NUMERICSERV */
#define MSR_POLLIN 0x0300
#define MSR_POLLOUT 0x0010
#define MSR_E_WOULDBLOCK 10035
#define MSR_E_INPROGRESS 10036
#define MSR_E_ADDRINUSE 10048
#define MSR_E_RESET 10054
#define MSR_E_TIMEDOUT 10060
#define MSR_E_REFUSED 10061
#define MSR_E_ACCESS 10013
#define MSR_E_HOSTUNREACH 10065
#define MSR_E_NETUNREACH 10051
__declspec(dllimport) void *__stdcall LoadLibraryA(const char *);
__declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
static struct {
    int (*WSAStartup)(unsigned short, void *);
    msr_sock (*socket)(int, int, int);
    int (*connect)(msr_sock, const void *, int);
    int (*bind)(msr_sock, const void *, int);
    int (*listen)(msr_sock, int);
    msr_sock (*accept)(msr_sock, void *, int *);
    int (*send)(msr_sock, const char *, int, int);
    int (*recv)(msr_sock, char *, int, int);
    int (*sendto)(msr_sock, const char *, int, int, const void *, int);
    int (*recvfrom)(msr_sock, char *, int, int, void *, int *);
    int (*closesocket)(msr_sock);
    int (*setsockopt)(msr_sock, int, int, const char *, int);
    int (*getsockopt)(msr_sock, int, int, char *, int *);
    int (*getsockname)(msr_sock, void *, int *);
    int (*getpeername)(msr_sock, void *, int *);
    int (*getaddrinfo)(const char *, const char *, const struct msr_addrinfo *, struct msr_addrinfo **);
    void (*freeaddrinfo)(struct msr_addrinfo *);
    int (*getnameinfo)(const void *, int, char *, unsigned long, char *, unsigned long, int);
    int (*ioctlsocket)(msr_sock, long, unsigned long *);
    int (*WSAPoll)(struct msr_pollfd *, unsigned long, int);
    int (*WSAGetLastError)(void);
} msr_wsock;
#define MSR_NET_CALL(f) msr_wsock.f
static int msr_net_errno(void) { return msr_wsock.WSAGetLastError(); }
static bool msr_net_load(void) {
    static volatile int state; /* 0 not yet, 1 ready, 2 failed */
    if (state) return state == 1;
    void *dll = LoadLibraryA("ws2_32.dll");
    bool ok = dll != NULL;
#define MSR_WS(name) if (ok && !(*(void **)&msr_wsock.name = GetProcAddress(dll, #name))) ok = false;
    MSR_WS(WSAStartup) MSR_WS(socket) MSR_WS(connect) MSR_WS(bind) MSR_WS(listen) MSR_WS(accept) MSR_WS(send)
    MSR_WS(recv) MSR_WS(sendto) MSR_WS(recvfrom) MSR_WS(closesocket) MSR_WS(setsockopt) MSR_WS(getsockopt)
    MSR_WS(getsockname) MSR_WS(getpeername) MSR_WS(getaddrinfo) MSR_WS(freeaddrinfo) MSR_WS(getnameinfo)
    MSR_WS(ioctlsocket) MSR_WS(WSAPoll) MSR_WS(WSAGetLastError)
#undef MSR_WS
    char wsa[512];
    if (ok && msr_wsock.WSAStartup(0x0202, wsa) != 0) ok = false;
    state = ok ? 1 : 2; /* threads racing here load the same functions: harmless */
    return ok;
}
static void msr_net_close_sock(msr_sock s) { msr_wsock.closesocket(s); }
static void msr_net_blocking(msr_sock s, bool on) {
    unsigned long nb = on ? 0 : 1;
    msr_wsock.ioctlsocket(s, (long)0x8004667eL /* FIONBIO */, &nb);
}
static const char *msr_net_strerror(int e) {
    switch (e) {
    case MSR_E_REFUSED: return "connection refused";
    case MSR_E_RESET: return "connection reset by the other side";
    case MSR_E_TIMEDOUT: return "timed out";
    case MSR_E_ADDRINUSE: return "address already in use";
    case MSR_E_ACCESS: return "permission denied";
    case MSR_E_HOSTUNREACH: return "no route to host";
    case MSR_E_NETUNREACH: return "network unreachable";
    case 10053: return "connection aborted";
    case 10057: return "not connected";
    case 10040: return "message too long";
    case 10049: return "address not available";
    default: return "network error";
    }
}
#elif defined(__wasi__)
/* WebAssembly: sockets through Messer's runner (runtime/messer_wasi_net.h,
   found with -I by the compiler) */
#include "messer_wasi_net.h"
typedef int msr_sock;
#define MSR_NO_SOCK (-1)
#define msr_addrinfo msr_wn_addrinfo
#define msr_pollfd msr_wn_pollfd
#define MSR_AF_UNSPEC 0
#define MSR_AF_INET MSR_WN_AF_INET
#define MSR_AF_INET6 MSR_WN_AF_INET6
#define MSR_SOCK_STREAM 1
#define MSR_SOCK_DGRAM 2
#define MSR_SOL_SOCKET 1
#define MSR_SO_REUSEADDR 2
#define MSR_SO_ERROR 4
#define MSR_IPPROTO_TCP 6
#define MSR_TCP_NODELAY 1
#define MSR_AI_PASSIVE 1
#define MSR_NI_NUMERIC 0
#define MSR_POLLIN MSR_WN_POLLIN
#define MSR_POLLOUT MSR_WN_POLLOUT
#define MSR_E_WOULDBLOCK MSR_WN_EWOULDBLOCK
#define MSR_E_INPROGRESS MSR_WN_EINPROGRESS
#define MSR_E_ADDRINUSE MSR_WN_EADDRINUSE
#define MSR_E_TIMEDOUT MSR_WN_ETIMEDOUT
#define MSR_E_REFUSED MSR_WN_ECONNREFUSED
#define MSR_NET_CALL(f) msr_wn_##f
#define msr_wn_WSAPoll msr_wn_poll
static int msr_net_errno(void) { return msr_wn_errno(); }
static bool msr_net_load(void) { return true; }
static void msr_net_close_sock(msr_sock s) { msr_wn_close(s); }
static void msr_net_blocking(msr_sock s, bool on) { (void)s, (void)on; } /* the runner's sockets never block */
static const char *msr_net_strerror(int e) { return msr_wn_strerror(e); }
#else
#include <sys/socket.h>
#include <sys/types.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
typedef int msr_sock;
#define MSR_NO_SOCK (-1)
#define msr_addrinfo addrinfo
#define msr_pollfd pollfd
#define MSR_AF_UNSPEC AF_UNSPEC
#define MSR_AF_INET AF_INET
#define MSR_AF_INET6 AF_INET6
#define MSR_SOCK_STREAM SOCK_STREAM
#define MSR_SOCK_DGRAM SOCK_DGRAM
#define MSR_SOL_SOCKET SOL_SOCKET
#define MSR_SO_REUSEADDR SO_REUSEADDR
#define MSR_SO_ERROR SO_ERROR
#define MSR_IPPROTO_TCP IPPROTO_TCP
#define MSR_TCP_NODELAY TCP_NODELAY
#define MSR_AI_PASSIVE AI_PASSIVE
#define MSR_NI_NUMERIC (NI_NUMERICHOST | NI_NUMERICSERV)
#define MSR_POLLIN POLLIN
#define MSR_POLLOUT POLLOUT
#define MSR_E_WOULDBLOCK EWOULDBLOCK
#define MSR_E_INPROGRESS EINPROGRESS
#define MSR_E_ADDRINUSE EADDRINUSE
#define MSR_E_TIMEDOUT ETIMEDOUT
#define MSR_E_REFUSED ECONNREFUSED
#define MSR_NET_CALL(f) f
#define WSAPoll poll
#ifdef MSG_NOSIGNAL
#define MSR_SEND_FLAGS MSG_NOSIGNAL /* a closed peer is an error, not SIGPIPE */
#else
#define MSR_SEND_FLAGS 0
#endif
static int msr_net_errno(void) { return errno; }
static bool msr_net_load(void) { return true; }
static void msr_net_close_sock(msr_sock s) { close(s); }
static void msr_net_blocking(msr_sock s, bool on) {
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, on ? (fl & ~O_NONBLOCK) : (fl | O_NONBLOCK));
}
static const char *msr_net_strerror(int e) { return strerror(e); }
#endif
#ifndef MSR_SEND_FLAGS
#define MSR_SEND_FLAGS 0
#endif

enum { MSR_NK_FREE, MSR_NK_TCP, MSR_NK_LISTEN, MSR_NK_UDP };
typedef struct {
    msr_sock s;
    int32_t gen;
    int32_t kind;
    void *tls; /* a TLS connection, or a TLS server's settings (runtime/messer_tls.c) */
    int32_t hs_wait; /* a TLS server's connection whose handshake hasn't run yet */
    int64_t hs_ms;   /* ... and the time it gets */
} msr_net_slot;

/* TLS: runtime/messer_tls.c (mbedTLS), linked into programs that use the
   network, fills this in as it loads; without it tls=true is an error. The
   same struct is in messer_tls.c. */
typedef struct msr_tls_api {
    void *(*client)(intptr_t sock, const char *host, const char *ca_file, int verify, int64_t timeout_ms, char *err, size_t errn);
    void *(*server_conf)(const char *cert_file, const char *key_file, char *err, size_t errn);
    void *(*server)(void *conf, intptr_t sock, int64_t timeout_ms, char *err, size_t errn);
    int (*read)(void *c, char *buf, int n, int64_t timeout_ms, char *err, size_t errn);
    int (*write)(void *c, const char *buf, int n, int64_t timeout_ms, char *err, size_t errn);
    void (*close)(void *c);
    void (*free_conf)(void *conf);
    int (*handshake)(void *c, int64_t timeout_ms, char *err, size_t errn);
} msr_tls_api;
msr_tls_api *msr_tls_hook;
static bool msr_tls_ready(void) {
    if (msr_tls_hook) return true;
    msr_native_fail("TLS isn't available: this program was linked without Messer's TLS library");
    return false;
}
static msr_net_slot *msr_net_tab;
static int64_t msr_net_cap;
#ifdef MSR_THREADS
#ifdef _WIN32
static msr_lock_t msr_net_mu; /* an SRW lock: all zero is unlocked */
#else
static msr_lock_t msr_net_mu = PTHREAD_MUTEX_INITIALIZER;
#endif
#define MSR_NET_LOCK() msr_lock(&msr_net_mu)
#define MSR_NET_UNLOCK() msr_unlock(&msr_net_mu)
#else
#define MSR_NET_LOCK() ((void)0)
#define MSR_NET_UNLOCK() ((void)0)
#endif

/* a new handle for socket s */
static int64_t msr_net_add(msr_sock s, int kind, void *tls) {
    MSR_NET_LOCK();
    int64_t i = 0;
    while (i < msr_net_cap && msr_net_tab[i].kind != MSR_NK_FREE) i++;
    if (i == msr_net_cap) {
        int64_t cap = msr_net_cap ? msr_net_cap * 2 : 16;
        msr_net_slot *t = realloc(msr_net_tab, sizeof *t * (size_t)cap);
        if (!t) msr_panic("out of memory", 0);
        for (int64_t k = msr_net_cap; k < cap; k++) t[k] = (msr_net_slot){MSR_NO_SOCK, 0, MSR_NK_FREE, NULL, 0, 0};
        msr_net_tab = t;
        msr_net_cap = cap;
    }
    if (i >= (1 << 24) - 1) {
        MSR_NET_UNLOCK();
        msr_net_close_sock(s);
        msr_native_fail("too many open connections");
        return 0;
    }
    msr_net_tab[i].s = s;
    msr_net_tab[i].kind = kind;
    msr_net_tab[i].tls = tls;
    msr_net_tab[i].hs_wait = 0;
    msr_net_tab[i].gen = (msr_net_tab[i].gen + 1) & 0x7fffff;
    int64_t h = ((int64_t)msr_net_tab[i].gen << 24) | (i + 1);
    MSR_NET_UNLOCK();
    return h;
}
MSR_FN void msr_net_close(int64_t h);
/* the socket behind handle h (and its TLS state in *tls), or MSR_NO_SOCK
   after failing with "what is closed". A TLS server's connection does its
   handshake here, on its first read or write: on the thread serving it. */
static msr_sock msr_net_get(int64_t h, int kind, const char *what, void **tls) {
    int64_t i = (h & 0xffffff) - 1;
    msr_sock s = MSR_NO_SOCK;
    bool hs = false;
    int64_t hs_ms = 0;
    MSR_NET_LOCK();
    if (i >= 0 && i < msr_net_cap && msr_net_tab[i].gen == (int32_t)(h >> 24) && msr_net_tab[i].kind == kind) {
        s = msr_net_tab[i].s;
        if (tls) *tls = msr_net_tab[i].tls;
        if (tls && msr_net_tab[i].hs_wait) {
            hs = true;
            hs_ms = msr_net_tab[i].hs_ms;
            msr_net_tab[i].hs_wait = 0;
        }
    }
    MSR_NET_UNLOCK();
    if (s == MSR_NO_SOCK) msr_native_fail("the %s is closed", what);
    else if (hs) {
        char terr[700];
        if (!msr_tls_hook->handshake(*tls, hs_ms, terr, sizeof terr)) {
            msr_net_close(h);
            msr_native_fail("%s", terr);
            return MSR_NO_SOCK;
        }
    }
    return s;
}

static int64_t msr_net_ms(double timeout) { return timeout <= 0 ? -1 : (int64_t)(timeout * 1000.0 + 0.5); }
/* waits until s can be read (or written); false after a timeout */
static int msr_net_wait(msr_sock s, bool for_write, int64_t ms) {
    struct msr_pollfd p = {0};
    p.fd = s;
    p.events = for_write ? MSR_POLLOUT : MSR_POLLIN;
    for (;;) {
        int r = MSR_NET_CALL(WSAPoll)(&p, 1, ms < 0 ? -1 : (int)(ms > 2000000000 ? 2000000000 : ms));
#ifndef _WIN32
        if (r < 0 && errno == EINTR) continue;
#endif
        return r; /* 1 ready, 0 timed out, -1 failed */
    }
}
static char *msr_net_secs(double timeout, char *buf, size_t n) {
    snprintf(buf, n, "%g second%s", timeout, timeout == 1 ? "" : "s");
    return buf;
}

/* host names: "" or "*" means any address (servers) */
static struct msr_addrinfo *msr_net_resolve(msr_txt host, int64_t port, int socktype, bool passive) {
    if (port < 0 || port > 65535) {
        msr_native_fail("%" PRId64 " isn't a port number (0 to 65535)", port);
        return NULL;
    }
    if (!msr_net_load()) {
        msr_native_fail("the network isn't available (ws2_32.dll didn't load)");
        return NULL;
    }
    char *h = msr_cstr(host);
    char ps[16];
    snprintf(ps, sizeof ps, "%" PRId64, port);
    struct msr_addrinfo hints = {0}, *res = NULL;
    hints.ai_family = MSR_AF_UNSPEC;
    hints.ai_socktype = socktype;
    if (passive) hints.ai_flags = MSR_AI_PASSIVE;
    bool any = !h[0] || !strcmp(h, "*");
    int r = MSR_NET_CALL(getaddrinfo)(any ? NULL : h, ps, &hints, &res);
    if (r != 0 || !res) msr_native_fail("couldn't find the host '%s'", h);
    msr_free(h);
    return r == 0 ? res : NULL;
}

/* "ip:port" of an address (IPv6 in brackets) */
static void msr_net_addr_text(const void *sa, int len, char *out, size_t n, char *host_out, size_t hn, int64_t *port_out) {
    char host[128] = "?", serv[16] = "0";
    MSR_NET_CALL(getnameinfo)(sa, len, host, sizeof host, serv, sizeof serv, MSR_NI_NUMERIC);
    if (out) snprintf(out, n, strchr(host, ':') ? "[%s]:%s" : "%s:%s", host, serv);
    if (host_out) snprintf(host_out, hn, "%s", host);
    if (port_out) *port_out = atoll(serv);
}

/* tls: a TLS connection to host, its certificate checked (verify) against
   the system's roots or the certificates in ca_file */
MSR_FN int64_t msr_net_connect(msr_txt host, int64_t port, double timeout, bool tls, bool verify, msr_txt ca_file) {
    msr_native_failed = false;
    if (tls && !msr_tls_ready()) return 0;
    struct msr_addrinfo *res = msr_net_resolve(host, port, MSR_SOCK_STREAM, false);
    if (!res) return 0;
    char *hn = msr_cstr(host), tb[64];
    int64_t ms = msr_net_ms(timeout);
    int err = 0;
    bool timed_out = false;
    msr_sock s = MSR_NO_SOCK;
    for (struct msr_addrinfo *a = res; a && s == MSR_NO_SOCK; a = a->ai_next) {
        msr_sock t = MSR_NET_CALL(socket)(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (t == MSR_NO_SOCK) {
            err = msr_net_errno();
            continue;
        }
        msr_net_blocking(t, false);
        int r = MSR_NET_CALL(connect)(t, a->ai_addr, (int)a->ai_addrlen);
        if (r != 0) {
            int e = msr_net_errno();
            if (e == MSR_E_WOULDBLOCK || e == MSR_E_INPROGRESS) {
                int w = msr_net_wait(t, true, ms);
                if (w == 0) {
                    timed_out = true;
                } else {
                    int so = 0, sl = (int)sizeof so;
                    MSR_NET_CALL(getsockopt)(t, MSR_SOL_SOCKET, MSR_SO_ERROR, (char *)&so, (void *)&sl);
                    if (w > 0 && so == 0) r = 0;
                    else err = so ? so : msr_net_errno();
                }
            } else {
                err = e;
            }
        }
        if (r == 0) {
            msr_net_blocking(t, true);
            int one = 1;
            MSR_NET_CALL(setsockopt)(t, MSR_IPPROTO_TCP, MSR_TCP_NODELAY, (const char *)&one, sizeof one);
#ifdef SO_NOSIGPIPE
            setsockopt(t, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); /* macOS: no SIGPIPE */
#endif
            s = t;
        } else {
            msr_net_close_sock(t);
        }
    }
    MSR_NET_CALL(freeaddrinfo)(res);
    int64_t h = 0;
    if (s != MSR_NO_SOCK && tls) {
        char *ca = msr_cstr(ca_file), terr[700];
        void *c = msr_tls_hook->client((intptr_t)s, hn, ca, verify, ms, terr, sizeof terr);
        msr_free(ca);
        if (c) {
            h = msr_net_add(s, MSR_NK_TCP, c);
        } else {
            msr_net_close_sock(s);
            msr_native_fail("%s", terr);
        }
    } else if (s != MSR_NO_SOCK) h = msr_net_add(s, MSR_NK_TCP, NULL);
    else if (timed_out && err == 0) msr_native_fail("timed out after %s connecting to %s:%" PRId64, msr_net_secs(timeout, tb, sizeof tb), hn, port);
    else if (err == MSR_E_REFUSED) msr_native_fail("connection refused by %s:%" PRId64 " (is a server listening there?)", hn, port);
    else msr_native_fail("couldn't connect to %s:%" PRId64 ": %s", hn, port, msr_net_strerror(err));
    msr_free(hn);
    return h;
}

/* cert_file and key_file (PEM): a TLS server */
MSR_FN int64_t msr_net_listen(msr_txt host, int64_t port, int64_t backlog, msr_txt cert_file, msr_txt key_file) {
    msr_native_failed = false;
    void *conf = NULL;
    if (cert_file.len) {
        if (!msr_tls_ready()) return 0;
        char *cf = msr_cstr(cert_file), *kf = msr_cstr(key_file), terr[700];
        conf = msr_tls_hook->server_conf(cf, kf, terr, sizeof terr);
        msr_free(cf);
        msr_free(kf);
        if (!conf) {
            msr_native_fail("%s", terr);
            return 0;
        }
    }
    struct msr_addrinfo *res = msr_net_resolve(host, port, MSR_SOCK_STREAM, true);
    if (!res) return 0;
    int err = 0;
    msr_sock s = MSR_NO_SOCK;
    for (struct msr_addrinfo *a = res; a && s == MSR_NO_SOCK; a = a->ai_next) {
        msr_sock t = MSR_NET_CALL(socket)(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (t == MSR_NO_SOCK) {
            err = msr_net_errno();
            continue;
        }
#if !defined(_WIN32) && !defined(__wasi__)
        int one = 1; /* restart a server right away (Windows' version of this lets others take the port) */
        setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
        if (MSR_NET_CALL(bind)(t, a->ai_addr, (int)a->ai_addrlen) == 0 &&
            MSR_NET_CALL(listen)(t, backlog > 0 ? (int)backlog : 128) == 0) {
            s = t;
        } else {
            err = msr_net_errno();
            msr_net_close_sock(t);
        }
    }
    MSR_NET_CALL(freeaddrinfo)(res);
    if (s == MSR_NO_SOCK) {
        if (err == MSR_E_ADDRINUSE) msr_native_fail("port %" PRId64 " is already in use", port);
        else msr_native_fail("can't listen on port %" PRId64 ": %s", port, msr_net_strerror(err));
        if (conf) msr_tls_hook->free_conf(conf);
        return 0;
    }
    return msr_net_add(s, MSR_NK_LISTEN, conf);
}

/* the next client; on a TLS server, its handshake gets handshake_timeout */
MSR_FN int64_t msr_net_accept(int64_t h, double timeout, double handshake_timeout) {
    msr_native_failed = false;
    void *conf = NULL;
    msr_sock l = msr_net_get(h, MSR_NK_LISTEN, "server", &conf);
    if (l == MSR_NO_SOCK) return 0;
    char tb[64];
    int w = msr_net_wait(l, false, msr_net_ms(timeout));
    if (w == 0) {
        msr_native_fail("timed out after %s waiting for a connection", msr_net_secs(timeout, tb, sizeof tb));
        return 0;
    }
    /* closed by another thread meanwhile? Its socket number may belong to a
       new socket by now: look the handle up again */
    if (msr_net_get(h, MSR_NK_LISTEN, "server", &conf) == MSR_NO_SOCK) return 0;
    msr_sock s = w < 0 ? MSR_NO_SOCK : MSR_NET_CALL(accept)(l, NULL, NULL);
    if (s == MSR_NO_SOCK) {
        msr_native_fail("couldn't accept a connection: %s", msr_net_strerror(msr_net_errno()));
        return 0;
    }
    msr_net_blocking(s, true);
    int one = 1;
    MSR_NET_CALL(setsockopt)(s, MSR_IPPROTO_TCP, MSR_TCP_NODELAY, (const char *)&one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    if (conf) { /* the handshake waits for the connection's first read or write (msr_net_get) */
        char terr[700];
        void *c = msr_tls_hook->server(conf, (intptr_t)s, msr_net_ms(handshake_timeout), terr, sizeof terr);
        if (!c) {
            msr_net_close_sock(s);
            msr_native_fail("%s", terr);
            return 0;
        }
        int64_t ch = msr_net_add(s, MSR_NK_TCP, c);
        if (ch) {
            MSR_NET_LOCK();
            msr_net_tab[(ch & 0xffffff) - 1].hs_wait = 1;
            msr_net_tab[(ch & 0xffffff) - 1].hs_ms = msr_net_ms(handshake_timeout);
            MSR_NET_UNLOCK();
        }
        return ch;
    }
    return msr_net_add(s, MSR_NK_TCP, NULL);
}

/* up to max bytes, waiting for the first; "" when the other side closed */
MSR_FN msr_txt msr_net_read(int64_t h, int64_t max, double timeout) {
    msr_native_failed = false;
    void *tls = NULL;
    msr_sock s = msr_net_get(h, MSR_NK_TCP, "connection", &tls);
    if (s == MSR_NO_SOCK) return MSR_LIT("", 0);
    if (max <= 0) max = 65536;
    if (max > (1 << 24)) max = 1 << 24;
    char tb[64];
    if (tls) { /* mbedTLS may hold decrypted bytes already: no wait on the socket first */
        char *buf = msr_alloc((size_t)max), terr[300];
        int n = msr_tls_hook->read(tls, buf, (int)max, msr_net_ms(timeout), terr, sizeof terr);
        msr_txt r = MSR_LIT("", 0);
        if (n >= 0) r = msr_txt_from(buf, n);
        else if (!strcmp(terr, "timed out")) msr_native_fail("timed out after %s waiting to read", msr_net_secs(timeout, tb, sizeof tb));
        else msr_native_fail("%s", terr);
        msr_free(buf);
        return r;
    }
    int w = msr_net_wait(s, false, msr_net_ms(timeout));
    if (w == 0) {
        msr_native_fail("timed out after %s waiting to read", msr_net_secs(timeout, tb, sizeof tb));
        return MSR_LIT("", 0);
    }
    char *buf = msr_alloc((size_t)max);
    int n = w < 0 ? -1 : MSR_NET_CALL(recv)(s, buf, (int)max, 0);
    msr_txt r = MSR_LIT("", 0);
    if (n < 0) msr_native_fail("reading failed: %s", msr_net_strerror(msr_net_errno()));
    else r = msr_txt_from(buf, n);
    msr_free(buf);
    return r;
}

/* all of data, waiting while the other side catches up */
MSR_FN void msr_net_write(int64_t h, msr_txt data, double timeout) {
    msr_native_failed = false;
    void *tls = NULL;
    msr_sock s = msr_net_get(h, MSR_NK_TCP, "connection", &tls);
    if (s == MSR_NO_SOCK) return;
    int64_t ms = msr_net_ms(timeout), done = 0;
    char tb[64];
    if (tls) {
        char terr[300];
        for (int64_t at = 0; at < data.len;) {
            int64_t left = data.len - at;
            int n = msr_tls_hook->write(tls, data.ptr + at, (int)(left > (1 << 30) ? (1 << 30) : left), ms, terr, sizeof terr);
            if (n < 0) {
                if (!strcmp(terr, "timed out")) msr_native_fail("timed out after %s waiting to write", msr_net_secs(timeout, tb, sizeof tb));
                else msr_native_fail("%s", terr);
                return;
            }
            at += n;
        }
        return;
    }
    while (done < data.len) {
        int w = msr_net_wait(s, true, ms);
        if (w == 0) {
            msr_native_fail("timed out after %s waiting to write", msr_net_secs(timeout, tb, sizeof tb));
            return;
        }
        int64_t left = data.len - done;
        int n = w < 0 ? -1 : MSR_NET_CALL(send)(s, data.ptr + done, (int)(left > (1 << 30) ? (1 << 30) : left), MSR_SEND_FLAGS);
        if (n < 0) {
            int e = msr_net_errno();
#ifndef _WIN32
            if (e == EINTR) continue;
#endif
            msr_native_fail("writing failed: %s", e == 32 /* EPIPE */ ? "the other side closed the connection" : msr_net_strerror(e));
            return;
        }
        done += n;
    }
}

MSR_FN void msr_net_close(int64_t h) {
    int64_t i = (h & 0xffffff) - 1;
    msr_sock s = MSR_NO_SOCK;
    void *tls = NULL;
    int kind = MSR_NK_FREE;
    MSR_NET_LOCK();
    if (i >= 0 && i < msr_net_cap && msr_net_tab[i].gen == (int32_t)(h >> 24) && msr_net_tab[i].kind != MSR_NK_FREE) {
        s = msr_net_tab[i].s;
        tls = msr_net_tab[i].tls;
        kind = msr_net_tab[i].kind;
        msr_net_tab[i].kind = MSR_NK_FREE;
        msr_net_tab[i].s = MSR_NO_SOCK;
        msr_net_tab[i].tls = NULL;
        msr_net_tab[i].hs_wait = 0;
    }
    MSR_NET_UNLOCK();
#ifdef __wasi__
    if (kind == MSR_NK_LISTEN && s != MSR_NO_SOCK) msr_wn_shutdown(s);
#elif !defined(_WIN32)
    if (kind == MSR_NK_LISTEN && s != MSR_NO_SOCK) shutdown(s, SHUT_RDWR); /* Linux: wakes threads waiting in accept (Windows' close does) */
#endif
    if (tls && kind == MSR_NK_LISTEN) msr_tls_hook->free_conf(tls);
    else if (tls) msr_tls_hook->close(tls); /* a goodbye over the socket: before closing it */
    if (s != MSR_NO_SOCK) msr_net_close_sock(s); /* closing twice is fine */
}

/* A socket closes itself when nothing holds it any more: net's structs
   (Conn, Listener, Udp) keep a counted keeper next to their handle, a
   channel holding the handle whose drop closes it. Copies of the struct
   share the keeper, so the last copy to go closes the socket; an earlier
   close() makes that a no-op (the handle's generation no longer matches). */
static void msr_net_keeper_drop(msr_chan *c, void *p) {
    (void)c;
    msr_net_close(*(int64_t *)p);
}
MSR_FN msr_chanp msr_net_keeper(int64_t h) {
    msr_chan *c = msr_chan_new(8, msr_net_keeper_drop);
    c->kind = 0; /* the native runtime's int kind: nothing to release but the handle */
    c->closed = 1;
    c->buf = malloc(8);
    if (!c->buf) msr_panic("out of memory", 0);
    memcpy(c->buf, &h, 8);
    c->cap = 1;
    c->n = 1;
    return c;
}

static msr_sock msr_net_any(int64_t h) {
    int64_t i = (h & 0xffffff) - 1;
    msr_sock s = MSR_NO_SOCK;
    MSR_NET_LOCK();
    if (i >= 0 && i < msr_net_cap && msr_net_tab[i].gen == (int32_t)(h >> 24) && msr_net_tab[i].kind != MSR_NK_FREE) s = msr_net_tab[i].s;
    MSR_NET_UNLOCK();
    return s;
}
#ifdef MSR_THREADS
static void msr_guard_close(int64_t h, bool answer) {
    static const char e500[] = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nContent-Length: 22\r\nConnection: close\r\n\r\ninternal server error\n";
    if (answer) msr_net_write(h, MSR_LIT(e500, sizeof e500 - 1), 5.0);
    msr_net_close(h);
}
#endif
/* On a spawned thread: a panic from here on ends only this thread, after
   answering 500 on connection h (answer) or just closing it. 0: disarm. */
MSR_FN void msr_net_panic_guard(int64_t h, bool answer) {
#ifdef MSR_THREADS
    msr_guard_end = msr_guard_close;
    msr_guard_conn = h;
    msr_guard_answer = answer;
#else
    (void)h, (void)answer;
#endif
}
/* the local port (a server on port 0 gets one from the system) */
MSR_FN bool msr_net_is_open(int64_t h) { return msr_net_any(h) != MSR_NO_SOCK; }
MSR_FN int64_t msr_net_local_port(int64_t h) {
    msr_sock s = msr_net_any(h);
    if (s == MSR_NO_SOCK) return 0;
    char sa[128];
    int len = (int)sizeof sa;
    if (MSR_NET_CALL(getsockname)(s, (void *)sa, (void *)&len) != 0) return 0;
    int64_t port = 0;
    msr_net_addr_text(sa, len, NULL, 0, NULL, 0, &port);
    return port;
}
/* "ip:port" of the other side */
MSR_FN msr_txt msr_net_peer(int64_t h) {
    msr_sock s = msr_net_any(h);
    if (s == MSR_NO_SOCK) return MSR_LIT("", 0);
    char sa[128], out[160];
    int len = (int)sizeof sa;
    if (MSR_NET_CALL(getpeername)(s, (void *)sa, (void *)&len) != 0) return MSR_LIT("", 0);
    msr_net_addr_text(sa, len, out, sizeof out, NULL, 0, NULL);
    return msr_txt_from(out, (int64_t)strlen(out));
}

/* the addresses of a host name, one per line */
MSR_FN msr_txt msr_net_lookup(msr_txt host) {
    msr_native_failed = false;
    struct msr_addrinfo *res = msr_net_resolve(host, 0, MSR_SOCK_STREAM, false);
    if (!res) return MSR_LIT("", 0);
    msr_sb sb = msr_sb_new();
    for (struct msr_addrinfo *a = res; a; a = a->ai_next) {
        char ip[128];
        msr_net_addr_text(a->ai_addr, (int)a->ai_addrlen, NULL, 0, ip, sizeof ip, NULL);
        bool seen = false; /* each address once (one per socket type) */
        for (int64_t at = 0; at < sb.len && !seen;) {
            int64_t e = at;
            while (e < sb.len && sb.b->data[e] != '\n') e++;
            if ((size_t)(e - at) == strlen(ip) && !memcmp(sb.b->data + at, ip, (size_t)(e - at))) seen = true;
            at = e + 1;
        }
        if (seen) continue;
        if (sb.len) msr_sb_putn(&sb, "\n", 1);
        msr_sb_putn(&sb, ip, (int64_t)strlen(ip));
    }
    MSR_NET_CALL(freeaddrinfo)(res);
    return msr_sb_finish(&sb);
}

/* ---- UDP ---- */
MSR_FN int64_t msr_net_udp(msr_txt host, int64_t port) {
    msr_native_failed = false;
    struct msr_addrinfo *res = msr_net_resolve(host, port, MSR_SOCK_DGRAM, true);
    if (!res) return 0;
    int err = 0;
    msr_sock s = MSR_NO_SOCK;
    for (struct msr_addrinfo *a = res; a && s == MSR_NO_SOCK; a = a->ai_next) {
        if (a->ai_family != MSR_AF_INET && res->ai_next) continue; /* IPv4 first: it reaches 127.0.0.1 and most hosts */
        msr_sock t = MSR_NET_CALL(socket)(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (t == MSR_NO_SOCK) {
            err = msr_net_errno();
            continue;
        }
        if (MSR_NET_CALL(bind)(t, a->ai_addr, (int)a->ai_addrlen) == 0) s = t;
        else {
            err = msr_net_errno();
            msr_net_close_sock(t);
        }
    }
    MSR_NET_CALL(freeaddrinfo)(res);
    if (s == MSR_NO_SOCK) {
        if (err == MSR_E_ADDRINUSE) msr_native_fail("UDP port %" PRId64 " is already in use", port);
        else msr_native_fail("can't open UDP port %" PRId64 ": %s", port, msr_net_strerror(err));
        return 0;
    }
    return msr_net_add(s, MSR_NK_UDP, NULL);
}

MSR_FN void msr_net_send_to(int64_t h, msr_txt data, msr_txt host, int64_t port) {
    msr_native_failed = false;
    msr_sock s = msr_net_get(h, MSR_NK_UDP, "UDP socket", NULL);
    if (s == MSR_NO_SOCK) return;
    struct msr_addrinfo *res = msr_net_resolve(host, port, MSR_SOCK_DGRAM, false);
    if (!res) return;
    char own[128];
    int ol = (int)sizeof own;
    int fam = MSR_NET_CALL(getsockname)(s, (void *)own, (void *)&ol) == 0 ? ((unsigned short *)own)[0] : MSR_AF_INET;
#ifdef __APPLE__
    fam = ((unsigned char *)own)[1]; /* BSD: sa_len, then sa_family */
#endif
    struct msr_addrinfo *a = res;
    while (a && a->ai_family != fam) a = a->ai_next;
    if (!a) {
        msr_native_fail("can't send to %.*s from this socket (IPv4 and IPv6 differ)", (int)host.len, host.ptr);
    } else if (MSR_NET_CALL(sendto)(s, data.ptr, (int)data.len, MSR_SEND_FLAGS, a->ai_addr, (int)a->ai_addrlen) < 0) {
        msr_native_fail("sending failed: %s", msr_net_strerror(msr_net_errno()));
    }
    MSR_NET_CALL(freeaddrinfo)(res);
}

static MSR_TLS char msr_net_from_host_buf[128];
static MSR_TLS int64_t msr_net_from_port_v;
/* one packet (up to max bytes); its sender in msr_net_from_host / _port */
MSR_FN msr_txt msr_net_recv_from(int64_t h, int64_t max, double timeout) {
    msr_native_failed = false;
    msr_sock s = msr_net_get(h, MSR_NK_UDP, "UDP socket", NULL);
    if (s == MSR_NO_SOCK) return MSR_LIT("", 0);
    if (max <= 0 || max > 65536) max = 65536;
    char tb[64];
    int w = msr_net_wait(s, false, msr_net_ms(timeout));
    if (w == 0) {
        msr_native_fail("timed out after %s waiting for a packet", msr_net_secs(timeout, tb, sizeof tb));
        return MSR_LIT("", 0);
    }
    char *buf = msr_alloc((size_t)max), sa[128];
    int len = (int)sizeof sa;
    int n = w < 0 ? -1 : MSR_NET_CALL(recvfrom)(s, buf, (int)max, 0, (void *)sa, (void *)&len);
    msr_txt r = MSR_LIT("", 0);
    if (n < 0) {
        msr_native_fail("receiving failed: %s", msr_net_strerror(msr_net_errno()));
    } else {
        r = msr_txt_from(buf, n);
        msr_net_addr_text(sa, len, NULL, 0, msr_net_from_host_buf, sizeof msr_net_from_host_buf, &msr_net_from_port_v);
    }
    msr_free(buf);
    return r;
}
MSR_FN msr_txt msr_net_from_host(void) { return msr_txt_from(msr_net_from_host_buf, (int64_t)strlen(msr_net_from_host_buf)); }
MSR_FN int64_t msr_net_from_port(void) { return msr_net_from_port_v; }

/* ---- for WebSockets (lib/websocket.msr) ---- */

/* n bytes from the operating system's random number generator */
#ifdef _WIN32
__declspec(dllimport) unsigned char __stdcall SystemFunction036(void *, unsigned long); /* RtlGenRandom (advapi32) */
#endif
MSR_FN msr_txt msr_net_random(int64_t n) {
    if (n <= 0) return MSR_LIT("", 0);
    if (n > 4096) n = 4096;
    char *p;
    msr_txt t = msr_txt_new(n, &p);
#ifdef _WIN32
    if (!SystemFunction036(p, (unsigned long)n)) msr_panic("the system gave no random numbers", 0);
#elif defined(__wasi__)
    for (int64_t i = 0; i < n; i += 256)
        if (getentropy(p + i, (size_t)(n - i < 256 ? n - i : 256)) != 0) msr_panic("the system gave no random numbers", 0);
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(p, 1, (size_t)n, f) != (size_t)n) msr_panic("the system gave no random numbers", 0);
    fclose(f);
#endif
    return t;
}

/* data XOR the 4-byte key, repeated (a WebSocket frame's masking) */
MSR_FN msr_txt msr_net_mask(msr_txt data, msr_txt key) {
    if (data.len == 0 || key.len < 4) return msr_txt_from(data.ptr, data.len);
    char *p;
    msr_txt t = msr_txt_new(data.len, &p);
    for (int64_t i = 0; i < data.len; i++) p[i] = (char)(data.ptr[i] ^ key.ptr[i & 3]);
    return t;
}

/* the 20-byte SHA-1 of data (the WebSocket handshake's accept key; SHA-1 is
   broken for signatures, so it's here for that protocol only) */
MSR_FN msr_txt msr_net_sha1(msr_txt data) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint64_t bits = (uint64_t)data.len * 8;
    int64_t total = ((data.len + 8) / 64 + 1) * 64;
    unsigned char *m = msr_alloc((size_t)total);
    memset(m, 0, (size_t)total);
    memcpy(m, data.ptr, (size_t)data.len);
    m[data.len] = 0x80;
    for (int i = 0; i < 8; i++) m[total - 1 - i] = (unsigned char)(bits >> (8 * i));
    for (int64_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)m[off + 4 * i] << 24 | (uint32_t)m[off + 4 * i + 1] << 16 | (uint32_t)m[off + 4 * i + 2] << 8 | m[off + 4 * i + 3];
        for (int i = 16; i < 80; i++) {
            uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = x << 1 | x >> 31;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
            else f = b ^ c ^ d, k = 0xCA62C1D6u;
            uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = d;
            d = c;
            c = b << 30 | b >> 2;
            b = a;
            a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    msr_free(m);
    char out[20];
    for (int i = 0; i < 20; i++) out[i] = (char)(h[i / 4] >> (24 - 8 * (i % 4)));
    return msr_txt_from(out, 20);
}
#endif /* MSR_NET */

/* ---- sqlite (lib/sqlite.msr) ----
   SQLite, reached through runtime/messer_sqlite.c, which is linked into
   programs that use the sqlite module and fills msr_sqlite_hook in.
   Databases and statements are handles into a table, like sockets: a closed
   one is an error, never someone else's. */
#ifdef MSR_SQLITE
typedef struct msr_sqlite_api {
    void *(*open)(const char *path, char *err, size_t errn);
    void (*close)(void *db);
    int (*exec)(void *db, const char *sql, char *err, size_t errn);
    void *(*prepare)(void *db, const char *sql, int n, char *err, size_t errn);
    int (*bind_null)(void *st, int i);
    int (*bind_int)(void *st, int i, int64_t v);
    int (*bind_float)(void *st, int i, double v);
    int (*bind_text)(void *st, int i, const char *s, int n);
    int (*bind_blob)(void *st, int i, const char *s, int n);
    int (*bind_count)(void *st);
    int (*step)(void *st);
    int (*columns)(void *st);
    const char *(*column_name)(void *st, int i);
    int (*column_type)(void *st, int i);
    int64_t (*column_int)(void *st, int i);
    double (*column_float)(void *st, int i);
    const char *(*column_bytes)(void *st, int i, int *n);
    void (*finalize)(void *st);
    const char *(*errmsg)(void *db);
    int64_t (*last_id)(void *db);
    int64_t (*changes)(void *db);
} msr_sqlite_api;
msr_sqlite_api *msr_sqlite_hook;
typedef struct {
    void *p;    /* sqlite3 * or sqlite3_stmt *; NULL: free */
    int64_t db; /* a statement: its database's handle; a database: 0 */
} msr_sql_slot;
static msr_sql_slot *msr_sql_tab;
static int64_t msr_sql_cap;
#ifdef MSR_THREADS
#ifdef _WIN32
static msr_lock_t msr_sql_mu;
#else
static msr_lock_t msr_sql_mu = PTHREAD_MUTEX_INITIALIZER;
#endif
#define MSR_SQL_LOCK() msr_lock(&msr_sql_mu)
#define MSR_SQL_UNLOCK() msr_unlock(&msr_sql_mu)
#else
#define MSR_SQL_LOCK() ((void)0)
#define MSR_SQL_UNLOCK() ((void)0)
#endif
static bool msr_sql_ready(void) {
    msr_native_failed = false;
    if (msr_sqlite_hook) return true;
    msr_native_fail("sqlite isn't available: this program was linked without Messer's SQLite library");
    return false;
}
static int64_t msr_sql_add(void *p, int64_t db) {
    MSR_SQL_LOCK();
    int64_t h = 1;
    while (h < msr_sql_cap && msr_sql_tab[h].p) h++;
    if (h >= msr_sql_cap) {
        int64_t cap = msr_sql_cap ? msr_sql_cap * 2 : 16;
        msr_sql_tab = realloc(msr_sql_tab, sizeof(msr_sql_slot) * (size_t)cap);
        if (!msr_sql_tab) msr_panic("out of memory", 0);
        memset(msr_sql_tab + msr_sql_cap, 0, sizeof(msr_sql_slot) * (size_t)(cap - msr_sql_cap));
        msr_sql_cap = cap;
    }
    msr_sql_tab[h].p = p;
    msr_sql_tab[h].db = db;
    MSR_SQL_UNLOCK();
    return h;
}
/* the database (want_stmt false) or statement h, or NULL after failing */
static void *msr_sql_get(int64_t h, bool want_stmt, int64_t *db) {
    void *p = NULL;
    MSR_SQL_LOCK();
    if (h > 0 && h < msr_sql_cap && msr_sql_tab[h].p && (msr_sql_tab[h].db != 0) == want_stmt) {
        p = msr_sql_tab[h].p;
        if (db) *db = msr_sql_tab[h].db;
    }
    MSR_SQL_UNLOCK();
    if (!p) msr_native_fail(want_stmt ? "this statement is finished" : "this database is closed");
    return p;
}
static char *msr_sql_cstr(msr_txt s) { /* a NUL-terminated copy */
    char *c = msr_alloc((size_t)s.len + 1);
    if (s.len) memcpy(c, s.ptr, (size_t)s.len);
    c[s.len] = '\0';
    return c;
}
MSR_FN int64_t msr_sqlite_open(msr_txt path) {
    if (!msr_sql_ready()) return 0;
    if (memchr(path.ptr, '\0', (size_t)path.len)) {
        msr_native_fail("a database's path can't contain a NUL byte");
        return 0;
    }
    char *c = msr_sql_cstr(path), err[400];
    void *db = msr_sqlite_hook->open(c, err, sizeof err);
    msr_free(c);
    if (!db) {
        msr_native_fail("%s", err);
        return 0;
    }
    return msr_sql_add(db, 0);
}
MSR_FN void msr_sqlite_close(int64_t h) {
    if (!msr_sql_ready()) return;
    void *db = msr_sql_get(h, false, NULL);
    if (!db) {
        msr_native_failed = false; /* closing twice is fine */
        return;
    }
    MSR_SQL_LOCK();
    for (int64_t i = 1; i < msr_sql_cap; i++) /* its statements first */
        if (msr_sql_tab[i].p && msr_sql_tab[i].db == h) {
            msr_sqlite_hook->finalize(msr_sql_tab[i].p);
            msr_sql_tab[i].p = NULL;
        }
    msr_sql_tab[h].p = NULL;
    MSR_SQL_UNLOCK();
    msr_sqlite_hook->close(db);
}
MSR_FN void msr_sqlite_exec(int64_t h, msr_txt sql) {
    if (!msr_sql_ready()) return;
    void *db = msr_sql_get(h, false, NULL);
    if (!db) return;
    char *c = msr_sql_cstr(sql), err[600];
    if (msr_sqlite_hook->exec(db, c, err, sizeof err) != 0) msr_native_fail("%s", err);
    msr_free(c);
}
MSR_FN int64_t msr_sqlite_prepare(int64_t h, msr_txt sql) {
    if (!msr_sql_ready()) return 0;
    void *db = msr_sql_get(h, false, NULL);
    if (!db) return 0;
    char err[600];
    void *st = msr_sqlite_hook->prepare(db, sql.ptr, (int)sql.len, err, sizeof err);
    if (!st) {
        msr_native_fail("%s", err);
        return 0;
    }
    return msr_sql_add(st, h);
}
/* a bind's result: SQLite's error for its database */
static void msr_sql_bound(int rc, int64_t st_h, int64_t i) {
    if (rc == 0) return;
    if (rc == 25 /* SQLITE_RANGE */) msr_native_fail("there's no ? number %" PRId64 " in this statement", i);
    else {
        int64_t db_h = 0;
        msr_sql_get(st_h, true, &db_h);
        void *db = msr_sql_get(db_h, false, NULL);
        msr_native_fail("%s", db ? msr_sqlite_hook->errmsg(db) : "can't bind a value");
    }
}
MSR_FN void msr_sqlite_bind_null(int64_t st, int64_t i) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    if (s) msr_sql_bound(msr_sqlite_hook->bind_null(s, (int)i), st, i);
}
MSR_FN void msr_sqlite_bind_int(int64_t st, int64_t i, int64_t v) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    if (s) msr_sql_bound(msr_sqlite_hook->bind_int(s, (int)i, v), st, i);
}
MSR_FN void msr_sqlite_bind_float(int64_t st, int64_t i, double v) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    if (s) msr_sql_bound(msr_sqlite_hook->bind_float(s, (int)i, v), st, i);
}
MSR_FN void msr_sqlite_bind_text(int64_t st, int64_t i, msr_txt v) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    if (s) msr_sql_bound(msr_sqlite_hook->bind_text(s, (int)i, v.ptr ? v.ptr : "", (int)v.len), st, i);
}
MSR_FN void msr_sqlite_bind_blob(int64_t st, int64_t i, msr_txt v) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    if (s) msr_sql_bound(msr_sqlite_hook->bind_blob(s, (int)i, v.ptr ? v.ptr : "", (int)v.len), st, i);
}
MSR_FN int64_t msr_sqlite_bind_count(int64_t st) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    return s ? msr_sqlite_hook->bind_count(s) : 0;
}
/* the next row: true; done: false; an error fails */
MSR_FN bool msr_sqlite_step(int64_t st) {
    int64_t db_h = 0;
    void *s = msr_sql_ready() ? msr_sql_get(st, true, &db_h) : NULL;
    if (!s) return false;
    int r = msr_sqlite_hook->step(s);
    if (r < 0) {
        void *db = msr_sql_get(db_h, false, NULL);
        msr_native_fail("%s", db ? msr_sqlite_hook->errmsg(db) : "the statement failed");
        return false;
    }
    return r == 1;
}
MSR_FN int64_t msr_sqlite_columns(int64_t st) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    return s ? msr_sqlite_hook->columns(s) : 0;
}
MSR_FN msr_txt msr_sqlite_column_name(int64_t st, int64_t i) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    const char *n = s ? msr_sqlite_hook->column_name(s, (int)i) : NULL;
    return n ? msr_txt_from(n, (int64_t)strlen(n)) : MSR_LIT("", 0);
}
MSR_FN int64_t msr_sqlite_column_type(int64_t st, int64_t i) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    return s ? msr_sqlite_hook->column_type(s, (int)i) : 0;
}
MSR_FN int64_t msr_sqlite_column_int(int64_t st, int64_t i) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    return s ? msr_sqlite_hook->column_int(s, (int)i) : 0;
}
MSR_FN double msr_sqlite_column_float(int64_t st, int64_t i) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    return s ? msr_sqlite_hook->column_float(s, (int)i) : 0.0;
}
MSR_FN msr_txt msr_sqlite_column_bytes(int64_t st, int64_t i) {
    void *s = msr_sql_ready() ? msr_sql_get(st, true, NULL) : NULL;
    if (!s) return MSR_LIT("", 0);
    int n = 0;
    const char *p = msr_sqlite_hook->column_bytes(s, (int)i, &n);
    return msr_txt_from(p, n);
}
MSR_FN void msr_sqlite_finalize(int64_t st) {
    if (!msr_sql_ready()) return;
    void *s = msr_sql_get(st, true, NULL);
    msr_native_failed = false;
    if (!s) return;
    MSR_SQL_LOCK();
    msr_sql_tab[st].p = NULL;
    MSR_SQL_UNLOCK();
    msr_sqlite_hook->finalize(s);
}
MSR_FN int64_t msr_sqlite_last_id(int64_t h) {
    void *db = msr_sql_ready() ? msr_sql_get(h, false, NULL) : NULL;
    return db ? msr_sqlite_hook->last_id(db) : 0;
}
MSR_FN int64_t msr_sqlite_changes(int64_t h) {
    void *db = msr_sql_ready() ? msr_sql_get(h, false, NULL) : NULL;
    return db ? msr_sqlite_hook->changes(db) : 0;
}
#endif

/* messer test: main runs the test function named by argv[1] */
static __attribute__((unused)) bool msr_test_is(const char *name) { return msr_argc > 1 && !strcmp(msr_argv[1], name); }
static __attribute__((unused)) void msr_test_missing(void) {
    fprintf(stderr, "messer: there's no test named '%s' in this program\n", msr_argc > 1 ? msr_argv[1] : "");
    exit(2);
}

/* ---- a clock for measuring: nanoseconds from an arbitrary start ---- */

#ifdef _WIN32
__declspec(dllimport) int __stdcall QueryPerformanceCounter(long long *);
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(long long *);
#endif
static __attribute__((unused)) int64_t msr_clock_ns(void) {
#ifdef _WIN32
    static long long freq;
    long long c;
    if (!freq) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (int64_t)((double)c * (1e9 / (double)freq));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#endif
}

static __attribute__((unused)) void msr_print_duration(FILE *to, double ns) {
    if (ns < 1e3) fprintf(to, "%7.1f ns", ns);
    else if (ns < 1e6) fprintf(to, "%7.2f us", ns / 1e3);
    else if (ns < 1e9) fprintf(to, "%7.2f ms", ns / 1e6);
    else fprintf(to, "%7.3f s ", ns / 1e9);
}

/* ---- messer bench: a bench_ function run many times, timed ---- */

/* Runs f in rounds of n calls, n grown until a round takes 50 ms or more;
   then 5 rounds of that size, and prints the best round's time per call
   (the least disturbed by the rest of the computer). */
static __attribute__((unused)) void msr_bench_run(const char *name, void (*f)(void)) {
    void (*volatile call)(void) = f; /* called through a pointer the optimizer can't see through */
    int64_t n = 1;
    for (;;) {
        int64_t t = msr_clock_ns();
        for (int64_t i = 0; i < n; i++) call();
        int64_t dt = msr_clock_ns() - t;
        if (dt >= 50000000 || n >= ((int64_t)1 << 40)) break;
        n *= dt < 5000000 ? 10 : 2;
    }
    double best = 1e300;
    for (int r = 0; r < 5; r++) {
        int64_t t = msr_clock_ns();
        for (int64_t i = 0; i < n; i++) call();
        double per = (double)(msr_clock_ns() - t) / (double)n;
        if (per < best) best = per;
    }
    printf("%-32s ", name);
    msr_print_duration(stdout, best);
    printf(" per call   (%" PRId64 " calls a round, best of 5)\n", n);
    fflush(stdout);
}

/* ---- window: lib/window.msr, through runtime/messer_window.c ---- */

#ifdef MSR_WINDOW
int msrw_open(const char *title, int w, int h, int scale, char *err, int errn);
int msrw_poll(int id);
void msrw_present(int id, const uint32_t *px, int w, int h);
void msrw_set_title(int id, const char *title);
void msrw_close(int id);
int msrw_key(int id, int k);
int msrw_key_hit(int id, int k);
int msrw_mouse_x(int id);
int msrw_mouse_y(int id);
int msrw_mouse_buttons(int id);
/* the new window's number, or -1 (and the error for msr_native_error) */
MSR_FN int64_t msr_win_open(msr_txt title, int64_t w, int64_t h, int64_t scale) {
    char *t = msr_cstr(title), err[256];
    int id = msrw_open(t, (int)w, (int)h, (int)scale, err, (int)sizeof err);
    msr_free(t);
    if (id < 0) msr_native_fail("window: %s", err);
    return id;
}
MSR_FN bool msr_win_poll(int64_t id) { return msrw_poll((int)id) != 0; }
MSR_FN void msr_win_present(int64_t id, uint32_t *px, int64_t w, int64_t h) { msrw_present((int)id, px, (int)w, (int)h); }
MSR_FN void msr_win_set_title(int64_t id, msr_txt title) {
    char *t = msr_cstr(title);
    msrw_set_title((int)id, t);
    msr_free(t);
}
MSR_FN void msr_win_close(int64_t id) { msrw_close((int)id); }
MSR_FN bool msr_win_key(int64_t id, int64_t k) { return msrw_key((int)id, (int)k) != 0; }
MSR_FN bool msr_win_key_hit(int64_t id, int64_t k) { return msrw_key_hit((int)id, (int)k) != 0; }
MSR_FN int64_t msr_win_mouse_x(int64_t id) { return msrw_mouse_x((int)id); }
MSR_FN int64_t msr_win_mouse_y(int64_t id) { return msrw_mouse_y((int)id); }
MSR_FN int64_t msr_win_mouse_buttons(int64_t id) { return msrw_mouse_buttons((int)id); }
#endif

/* ---- --profile: the time spent in each function ---- */

#ifdef MSR_PROFILE
typedef struct msr_pf_fn {
    const char *name, *file;
    int64_t line;
    int64_t calls, self, total;  /* total: counted for the outermost call of a recursion */
    int64_t depth;
    struct msr_pf_fn *next;
    int listed;
} msr_pf_fn;
typedef struct msr_pf_frame {
    msr_pf_fn *fn;
    int64_t start, child;
    struct msr_pf_frame *up;
} msr_pf_frame;
static msr_pf_fn *msr_pf_all;
static int64_t msr_pf_start;
static _Thread_local msr_pf_frame *msr_pf_cur;
static int msr_pf_cmp(const void *a, const void *b) {
    int64_t x = (*(msr_pf_fn *const *)a)->self, y = (*(msr_pf_fn *const *)b)->self;
    return x < y ? 1 : x > y ? -1 : 0;
}
static void msr_pf_report(void) {
    double all = (double)(msr_clock_ns() - msr_pf_start);
    int n = 0;
    for (msr_pf_fn *p = msr_pf_all; p; p = p->next) n++;
    msr_pf_fn **v = malloc(sizeof *v * (size_t)(n ? n : 1));
    int i = 0;
    for (msr_pf_fn *p = msr_pf_all; p; p = p->next) v[i++] = p;
    qsort(v, (size_t)n, sizeof *v, msr_pf_cmp);
    fflush(stdout);
    fprintf(stderr, "\n--profile: ");
    msr_print_duration(stderr, all);
    fprintf(stderr, " in all; the functions by the time spent in their own code\n");
    fprintf(stderr, "        self     %%         total        calls  function\n");
    for (i = 0; i < n && i < 40; i++) {
        msr_pf_fn *p = v[i];
        fprintf(stderr, "  ");
        msr_print_duration(stderr, (double)p->self);
        fprintf(stderr, " %5.1f%%  ", all > 0 ? 100.0 * (double)p->self / all : 0.0);
        msr_print_duration(stderr, (double)p->total);
        fprintf(stderr, " %12" PRId64 "  %s (%s:%" PRId64 ")\n", p->calls, p->name, p->file, p->line);
    }
    if (n > 40) fprintf(stderr, "  ... and %d more\n", n - 40);
    free(v);
}
static msr_pf_frame msr_pf_enter(msr_pf_fn *fn) {
    if (!__atomic_load_n(&fn->listed, __ATOMIC_ACQUIRE)) {
        static int lock;
        while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) {}
        if (!fn->listed) {
            if (!msr_pf_all && !msr_pf_start) {
                msr_pf_start = msr_clock_ns();
                atexit(msr_pf_report);
            }
            fn->next = msr_pf_all;
            msr_pf_all = fn;
            __atomic_store_n(&fn->listed, 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&fn->calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&fn->depth, 1, __ATOMIC_RELAXED);
    msr_pf_frame f = {fn, 0, 0, msr_pf_cur};
    f.start = msr_clock_ns();
    return f;
}
static void msr_pf_leave(msr_pf_frame *f) {
    int64_t dt = msr_clock_ns() - f->start;
    __atomic_add_fetch(&f->fn->self, dt - f->child, __ATOMIC_RELAXED);
    if (__atomic_sub_fetch(&f->fn->depth, 1, __ATOMIC_RELAXED) == 0)
        __atomic_add_fetch(&f->fn->total, dt, __ATOMIC_RELAXED);
    if (f->up) f->up->child += dt;
    msr_pf_cur = f->up;
}
/* first in a function: its time, counted however the function ends */
#define MSR_PROF(info) \
    msr_pf_frame msr_pf __attribute__((cleanup(msr_pf_leave))) = msr_pf_enter(&(info)); \
    msr_pf_cur = &msr_pf
#endif

MSR_FN void msr_rt_init(int argc, char **argv) {
    MSR_EB_INIT();
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__wasi__)
    { /* 64 MB of stack for deep recursion, as on Windows and macOS (where the
         linker sets it): Linux grows the main stack up to the limit at the
         time it grows, so raising it now is enough */
        struct rlimit rl;
        const rlim_t want = (rlim_t)64 << 20;
        if (!getrlimit(RLIMIT_STACK, &rl) && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur < want) {
            rl.rlim_cur = rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= want ? want : rl.rlim_max;
            setrlimit(RLIMIT_STACK, &rl);
        }
    }
#endif
    msr_argc = argc;
    msr_argv = argv;
#ifdef MSR_THREADS
    msr_hash_init(); /* the seed is made before any thread can race to make it */
#endif
    /* letters beyond ASCII (é, Ω, Hebrew...) for upper/lower and regex \w, \s:
       the C library's Unicode character tables (only LC_CTYPE: numbers still
       print with a '.') */
#ifdef _WIN32
    SetConsoleOutputCP(65001); /* UTF-8 */
    setlocale(LC_CTYPE, ".UTF-8");
#else
    if (!setlocale(LC_CTYPE, "C.UTF-8") && !setlocale(LC_CTYPE, "en_US.UTF-8")) setlocale(LC_CTYPE, "");
#endif
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    msr_install_crash_handler();
#ifdef _WIN32
    if (getenv("MESSER_PROFILE")) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &msr_prof_main, 0, 0, 2 /* SAME_ACCESS */);
        CreateThread(NULL, 0, msr_prof_thread, NULL, 0, NULL);
    }
#endif
}

MSR_FN int msr_rt_exit(int code) {
    fflush(stdout);
#ifdef _WIN32
    if (msr_prof_main) {
        msr_prof_stop = 1;
        Sleep(5);
        qsort(msr_prof, 16384, sizeof msr_prof[0], msr_prof_cmp);
        uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
        for (int i = 0; i < 2000 && msr_prof[i].n; i++)
            fprintf(stderr, "prof %llu %llx\n", (unsigned long long)msr_prof[i].n, (unsigned long long)(msr_prof[i].at - base));
    }
#endif
#ifdef MSR_COUNT_RC
    fprintf(stderr, "rc ops: %llu\nfrees: %llu\n", (unsigned long long)msr_rc_ops, (unsigned long long)msr_frees);
#ifdef MSR_COUNT_RC_SITES
    msr_rc_sites_print();
#endif
#endif
    msr_txt_release(msr_native_err); /* the last library error nobody asked for: the runtime's, not a leak */
    msr_native_err = MSR_LIT("", 0);
    if (getenv("MESSER_CHECK_LEAKS") && msr_live_bufs != 0 && !msr_panicked) {
        fprintf(stderr, "leak check: %" PRId64 " text buffer(s) still alive at exit\n", msr_live_bufs);
        return 102;
    }
    return code;
}
