/*
 * The runtime for programs built by the native backend (messer build --native).
 * It's the same runtime the C backend embeds (messer_rt.h), compiled once
 * when the compiler is built, plus a few plain functions the generated
 * assembly calls (Windows x64 calling convention). Built twice: with overflow
 * checks (native_rt.o) and without (native_rt_release.o).
 *
 * The generated code takes the Windows x64 convention on Linux and macOS too,
 * so every function it calls here is marked MSRN: __attribute__((ms_abi)),
 * and the compiler bridges to the system's convention inside the function.
 */
#ifdef _WIN32
#define MSRN
#else
#define MSRN __attribute__((ms_abi))
#endif

static const char *msrn_source = "<program>";
#define MSR_SOURCE_FILE msrn_source
#ifdef MSR_THREADS
static void msrn_thread_init(void); /* each thread: its own error slot, found by generated code */
static void msrn_threads_start(void);
#define MSR_THREAD_INIT() msrn_thread_init()
#define MSR_MT_LINK /* msr_mt: the generated code checks it before counting atomically */
#endif
#define MSR_NET /* the networking functions (lib/net.msr) */
#define MSR_CRYPTO /* hash and crypto (lib/hash.msr, lib/crypto.msr) */
#define MSR_SQLITE /* sqlite (lib/sqlite.msr) */
#define MSR_ZIP /* compression (lib/gzip.msr, lib/zip.msr) */
struct msr_frame;
static struct msr_frame *msrn_trace_top(void); /* the generated code links the frames (native.c) */
#define MSR_TRACE_TOP() msrn_trace_top()
#include "messer_rt.h"

MSRN void msrn_start(int argc, char **argv, const char *source) {
    msrn_source = source;
    msr_rt_init(argc, argv);
#ifdef MSR_THREADS
    msrn_threads_start();
#endif
}

MSRN int msrn_exit(int64_t code) { return msr_rt_exit((int)code); }

MSRN void msrn_panic(const char *msg, int64_t line) { msr_panic(msg, (int)line); }

/* messer test: is argv[1] this test's name; no test by that name */
MSRN int64_t msrn_test_is(const char *name) { return msr_test_is(name); }
MSRN void msrn_test_missing(void) { msr_test_missing(); }

/* print and text building: values are appended to one buffer, which is then
   written out (print) or becomes a txt (interpolation, txt(x)). Generated code
   computes every value first, so the buffer is never in use twice. */
static MSR_TLS msr_sb msrn_line;

MSRN void msrn_put_i64(int64_t v) { msr_sb_i64(&msrn_line, v); }
MSRN void msrn_put_f64(double v) { msr_sb_f64(&msrn_line, v); }
MSRN void msrn_put_fixed(double v, int64_t precision) { msr_sb_fixed(&msrn_line, v, (int)precision); }
MSRN void msrn_put_bool(int64_t v) { msr_sb_bool(&msrn_line, v != 0); }
MSRN void msrn_put_str(const char *s, int64_t n) { msr_sb_putn(&msrn_line, s, n); }
MSRN int64_t msrn_mark(void) { return msrn_line.len; }
MSRN void msrn_pad(int64_t start, int64_t width, int64_t align, int64_t zero, int64_t numeric) {
    msr_sb_pad(&msrn_line, start, (int)width, (char)align, zero != 0, numeric != 0);
}
MSRN void msrn_println(void) {
    msr_sb_println(&msrn_line);
    msrn_line = msr_sb_new();
}

/* arithmetic that's too long to write inline */
MSRN int64_t msrn_pow_i64(int64_t base, int64_t exp, int64_t line) { return msr_pow_i64(base, exp, (int)line); }
MSRN int64_t msrn_i64_from_f64(double v, int64_t line) { return msr_i64_from_f64(v, (int)line); }
MSRN double msrn_floordiv_f64(double a, double b) { return msr_floordiv_f64(a, b); }
MSRN double msrn_mod_f64(double a, double b) { return msr_mod_f64(a, b); }

/* ---- txt ----
   Generated code keeps each txt in memory and passes its address. Every
   function that produces a txt writes an owned value (+1 reference) to *out. */

typedef msr_txt T;

/* A txt result stored as two words: native code copies txt as two 8-byte
   words, and reading len+back as one word right after two 4-byte stores
   stalls (the store can't forward to the wider load). */
static inline void put_t(T *out, T v) {
    uint64_t hi = (uint32_t)v.len | (uint64_t)v.back << 32;
    out->ptr = v.ptr;
    memcpy((char *)out + 8, &hi, 8);
}

MSRN void msrn_txt_retain(const T *s) { msr_txt_retain(*s); }
MSRN void msrn_txt_release(T *s) { msr_txt_release(*s); }
MSRN void msrn_put_txt(const T *s) { msr_sb_txt(&msrn_line, *s); }
/* s += "{...}" / s += txt(x): the buffer takes over s's memory when nobody
   else holds it, and msrn_finish(&s) hands it back: no copy */
MSRN void msrn_take(T *s) {
    msr_free(msrn_line.b); /* scratch memory kept by msrn_finish_on */
    msrn_line = msr_sb_take(s);
}
MSRN void msrn_finish(T *out) {
    put_t(out, msr_sb_finish(&msrn_line));
    msrn_line = msr_sb_new();
}
/* Text that's only read (own.c): copied into the function's stack area of
   cap bytes, as a txt with no counted buffer; the buffer keeps its memory
   for the next text (heap memory only: a region frees its own). Longer text finishes on the heap as usual. */
MSRN void msrn_finish_on(T *out, char *area, int64_t cap) {
    int64_t n = msrn_line.len;
    if (n >= cap) {
        msrn_finish(out);
        return;
    }
    if (n) memcpy(area, msrn_line.b->data, (size_t)n);
    area[n] = '\0';
    T t = {area, (int32_t)n, 0};
    put_t(out, t);
    msrn_line.len = 0;
    if (msrn_line.b && ((msr_hdr *)msrn_line.b - 1)->in_region == 1) msrn_line = msr_sb_new(); /* region memory: freed with its region, so not kept */
}

MSRN void msrn_txt_concat(T *out, const T *a, const T *b) { put_t(out, msr_txt_concat(*a, *b)); }
MSRN void msrn_txt_append(T *s, const T *b) { msr_txt_append(s, *b); }
MSRN int64_t msrn_txt_eq(const T *a, const T *b) { return msr_txt_eq(*a, *b); }
MSRN int64_t msrn_txt_cmp(const T *a, const T *b) { return msr_txt_cmp(*a, *b); }
MSRN int64_t msrn_txt_len(const T *s) { return msr_txt_len(*s); }
MSRN int64_t msrn_txt_contains(const T *s, const T *sub) { return msr_txt_contains(*s, *sub); }
MSRN int64_t msrn_txt_starts_with(const T *s, const T *p) { return msr_txt_starts_with(*s, *p); }
MSRN int64_t msrn_txt_ends_with(const T *s, const T *p) { return msr_txt_ends_with(*s, *p); }
MSRN void msrn_txt_upper(T *out, const T *s) { put_t(out, msr_txt_upper(*s)); }
MSRN void msrn_txt_lower(T *out, const T *s) { put_t(out, msr_txt_lower(*s)); }
MSRN void msrn_txt_trim(T *out, const T *s) { put_t(out, msr_txt_trim(*s)); }
MSRN void msrn_txt_replace(T *out, const T *s, const T *old, const T *with) { put_t(out, msr_txt_replace(*s, *old, *with)); }
MSRN void msrn_txt_repeat(T *out, const T *s, int64_t n, int64_t line) { put_t(out, msr_txt_repeat(*s, n, (int)line)); }
MSRN void msrn_txt_char_at(T *out, const T *s, int64_t i, int64_t line) { /* a view: +1 for the caller */
    put_t(out, msr_txt_char_at(*s, i, (int)line));
    msr_txt_retain(*out);
}
MSRN void msrn_txt_slice(T *out, const T *s, int64_t a, int64_t b) {
    put_t(out, msr_txt_slice(*s, a, b));
    msr_txt_retain(*out);
}
MSRN int64_t msrn_ord(const T *s, int64_t line) { return msr_ord(*s, (int)line); }
MSRN void msrn_chr(T *out, int64_t n, int64_t line) { put_t(out, msr_chr(n, (int)line)); }
MSRN void msrn_input(T *out, const T *prompt) { put_t(out, msr_input(*prompt)); }
MSRN void msrn_assert_fail(const T *msg, int64_t line) {
    msr_panicf((int)line, "assertion failed: %.*s", (int)msg->len, msg->ptr);
}

/* ---- errors (T!) ----
   A function that fails stores its error (owned) in msrn_err, sets
   msrn_failing and returns; the caller tests msrn_failing right after the
   call. Nothing else runs between the raise and the code that handles it
   (try passes it up the same way, except takes it), so one slot is enough. */
#ifdef MSR_THREADS
/* Threads: every thread has its own error slot {failing, pad, err}. The
   generated code finds it through a Windows thread-local slot
   (gs:[0x1480 + 8 * msrn_tls_slot]), a macOS pthread key (gs:[8 * key]) or,
   on Linux, as the thread-local variable msrn_eb itself (native.c,
   err_slot_asm); the C code here through MSR_TLS. */
typedef struct {
    unsigned char failing, pad[7];
    T err;
    msr_frame *top; /* offset 24: the innermost function's frame (stack traces) */
} msrn_errblock;
#define msrn_failing (msrn_eb.failing)
#define msrn_err (msrn_eb.err)
#if defined(_WIN32)
static MSR_TLS msrn_errblock msrn_eb;
uint32_t msrn_tls_slot;
__declspec(dllimport) unsigned long __stdcall TlsAlloc(void);
__declspec(dllimport) int __stdcall TlsSetValue(unsigned long, void *);
static void msrn_thread_init(void) { TlsSetValue(msrn_tls_slot, &msrn_eb); }
static void msrn_tls_new(void) {
    msrn_tls_slot = (uint32_t)TlsAlloc();
    if (msrn_tls_slot >= 64) msr_panic("too many thread-local slots in use", 0);
}
#elif defined(__APPLE__)
static MSR_TLS msrn_errblock msrn_eb;
uint32_t msrn_tls_slot;
static void msrn_thread_init(void) { pthread_setspecific((pthread_key_t)msrn_tls_slot, &msrn_eb); }
static void msrn_tls_new(void) {
    pthread_key_t k;
    if (pthread_key_create(&k, NULL) || k >= 512) msr_panic("can't make a thread-local slot", 0);
    msrn_tls_slot = (uint32_t)k;
}
#else
/* Linux: msrn_eb sits at the same offset from the thread pointer (fs:0) in
   every thread; the generated code reads the offset from msrn_eb_off (NASM
   can't name a thread-local symbol of another file) */
static __attribute__((tls_model("initial-exec"))) MSR_TLS msrn_errblock msrn_eb;
int64_t msrn_eb_off;
static void msrn_thread_init(void) {}
static void msrn_tls_new(void) {
    uintptr_t tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    msrn_eb_off = (int64_t)((uintptr_t)&msrn_eb - tp);
}
#endif
static msr_frame *msrn_trace_top(void) { return msrn_eb.top; }
#else
T msrn_err;
unsigned char msrn_failing;
msr_frame *msrn_top; /* the innermost function's frame (stack traces) */
static msr_frame *msrn_trace_top(void) { return msrn_top; }
#endif

/* except e: the error moves into e (e's old value is released) */
MSRN void msrn_err_take(T *dst) {
    msr_txt_release(*dst);
    *dst = msrn_err;
    msrn_err = (T){0};
    msrn_failing = 0;
}
/* except without a name: the error is dropped */
MSRN void msrn_err_clear(void) {
    msr_txt_release(msrn_err);
    msrn_err = (T){0};
    msrn_failing = 0;
}
/* an error nobody handles: "error: ..." on stderr, exit code 1 */
/* A failure leaving a function runs its deferred blocks first; the pending
   error waits in the frame meanwhile, so calls in them start clean. */
MSRN void msrn_err_stash(T *slot) {
    *slot = msrn_err;
    msrn_err = (T){0};
    msrn_failing = 0;
}
MSRN void msrn_err_unstash(T *slot) {
    msrn_err = *slot;
    *slot = (T){0};
    msrn_failing = 1;
}
MSRN void msrn_fail_exit(void) { msr_fail_exit(msrn_err, 0); }

/* unsafe: alloc[T](n) and free(p), raw memory as in C */
MSRN void *msrn_raw_alloc(int64_t n, int64_t size, int64_t line) { return msr_raw_alloc(n, (size_t)size, (int)line); }
MSRN void msrn_raw_free(void *p) { msr_raw_free(p); }

/* a loop iteration's region (see msr_region_begin_budget): the loop's
   allocations are pointer bumps, freed together when the iteration ends */
MSRN void msrn_region_begin(void) { msr_region_begin_budget(262144); }
MSRN void msrn_region_end(void) { msr_region_end(); }

/* for c in s: the next character after byte offset `off` goes to *c (the old
   one is released); returns the next offset, or -1 at the end */
MSRN int64_t msrn_txt_next(T *c, const T *s, int64_t off) {
    if (off >= s->len) return -1;
    int64_t n = msr_char_bytes(s->ptr, s->len, off);
    if (off + n > s->len) n = s->len - off;
    msr_txt_release(*c);
    T v = {s->ptr + off, (int32_t)n, s->back ? s->back + (uint32_t)off : 0};
    msr_txt_retain(v);
    put_t(c, v);
    return off + n;
}
/* ---- lists ----
   A list is a pointer to one buffer (NULL when empty) that names its element
   kind, so these functions work for every element type, nested lists
   included. Copy on write: a list shared by several variables is copied
   before the first change. Generated code passes the address of the list
   variable (NL **) and reads elements in place at data + i * size. */

enum { EK_INT, EK_FLOAT, EK_BOOL, EK_TXT, EK_LIST, EK_DICT, EK_FN, EK_BOX,
       EK_I8, EK_I16, EK_I32, EK_U8, EK_U16, EK_U32, EK_U64, EK_F32, EK_TASK, EK_CHAN, /* the sized numbers: their own size in lists */
       EK_RBOX }; /* a boxed field (decision 154): an NF box of the field's value, NULL for none */

/* A kind is one of the numbers above, or the address of a descriptor made by
   the compiler in read-only data: the value's size, its form, its fields,
   whether any of them holds references.
    - a struct: its fields in declaration order
    - an enum: the variant's number is the value's first word; f[v].kind is
      variant v's own descriptor (form SD_VARIANT, named Enum.Variant, with
      that variant's fields at their offsets in the whole value)
    - an optional T?: the first word is 1 when it has a value, which is f[0]
      (at 8)
    - a tuple: its elements, like a struct's fields (printed (a, b)) */
enum { SD_STRUCT, SD_ENUM, SD_OPT, SD_VARIANT, SD_TUPLE };
typedef struct {
    int64_t off, kind;
    const char *name;
    int64_t name_len;
} SField;
typedef struct {
    int64_t size, form, nfields, managed;
    const char *name;
    int64_t name_len;
    SField f[];
} SDesc;
#define IS_SD(k) ((uint64_t)(k) > 255)
#define SD_OF(k) ((const SDesc *)(intptr_t)(k))
#define TAG(p) (*(const int64_t *)(p))
#define VARIANT(d, p) SD_OF((d)->f[TAG(p)].kind)

typedef struct NL {
    int64_t rc, len, cap, kind;
    _Alignas(8) char data[];
} NL;

static int64_t ek_size(int64_t k) {
    if (IS_SD(k)) return SD_OF(k)->size;
    switch (k) {
    case EK_BOOL: case EK_I8: case EK_U8: return 1;
    case EK_I16: case EK_U16: return 2;
    case EK_I32: case EK_U32: case EK_F32: return 4;
    case EK_TXT: return 16;
    default: return 8;
    }
}
/* A sized integer at p, as the generated code holds it: sign- or zero-extended to 64 bits. */
static int64_t ek_int(int64_t k, const void *p) {
    switch (k) {
    case EK_I8: return *(const int8_t *)p;
    case EK_I16: return *(const int16_t *)p;
    case EK_I32: return *(const int32_t *)p;
    case EK_U8: return *(const uint8_t *)p;
    case EK_U16: return *(const uint16_t *)p;
    case EK_U32: return *(const uint32_t *)p;
    default: return *(const int64_t *)p;
    }
}
static bool ek_rc(int64_t k) { return k == EK_TXT || k == EK_LIST || k == EK_DICT || k == EK_FN || k == EK_BOX || k == EK_TASK || k == EK_CHAN || k == EK_RBOX || (IS_SD(k) && SD_OF(k)->managed); }
#define NL_AT(b, i) ((b)->data + (i) * ek_size((b)->kind))

MSRN void msrn_list_release(NL **l);
typedef struct ND ND;

/* ---- function values ----
   A function value is a pointer to a closure: a reference count, the
   descriptor of its captured values (a tuple; NULL when it has none), the
   code, then the captured values. The code is called like any Messer
   function, with the closure's address in r10. Named functions and lambdas
   that capture nothing are static closures (rc -1: never counted, never
   freed). */
typedef struct NF {
    int64_t rc;
    const SDesc *caps;
    void *code;
    _Alignas(8) char data[];
} NF;
static void ev_release(int64_t k, void *p);
static void ev_retain(int64_t k, void *p);

MSRN NF *msrn_fn_new(void *code, const SDesc *caps) {
    NF *f = msr_alloc(sizeof(NF) + (size_t)caps->size);
    f->rc = 1;
    f->caps = caps;
    f->code = code;
    memset(f->data, 0, (size_t)caps->size);
    MSR_LIVE(1);
    return f;
}
/* An interface value is a pointer to a box with the same header: the
   struct's descriptor, its vtable (the struct's methods, in the
   interface's order), then a copy of the struct. Retained and released by
   the same two functions. */
MSRN NF *msrn_box_new(void *vt, const SDesc *d, const void *src) {
    NF *f = msr_alloc(sizeof(NF) + (size_t)d->size);
    f->rc = 1;
    f->caps = d;
    f->code = vt;
    memcpy(f->data, src, (size_t)d->size);
    if (d->managed) ev_retain((int64_t)(intptr_t)d, f->data);
    MSR_LIVE(1);
    return f;
}
MSRN void msrn_fn_retain(NF **f) {
    if (*f && (*f)->rc >= 0) MSR_RC_INC((*f)->rc);
}
/* Boxes close cycles of types (a linked list's next), so freeing one can
   free a chain as long as the data. One freed while another is being freed
   waits in a list (linked through its code pointer, no longer needed) that
   the outer release works through: a loop, not a recursion, so a list of a
   million nodes doesn't overflow the stack. */
static MSR_TLS NF *nf_pend;
static MSR_TLS bool nf_busy;
MSRN void msrn_fn_release(NF **f) {
    NF *c = *f;
    if (!c || c->rc < 0 || !MSR_RC_DROP(c->rc)) return;
    if (nf_busy) {
        c->code = nf_pend;
        nf_pend = c;
        return;
    }
    nf_busy = true;
    for (;;) {
        if (c->caps && c->caps->managed) ev_release((int64_t)(intptr_t)c->caps, c->data);
        msr_free(c);
        MSR_LIVE(-1);
        if (!(c = nf_pend)) break;
        nf_pend = c->code;
    }
    nf_busy = false;
}
/* ---- boxed fields (decision 154) ----
   A field that closes a cycle (left: Node? in Node) holds an NF box of the
   field's own value (d: the field type's descriptor, a T? included), or
   NULL for none: a box is never made for none. Nothing writes through a
   box, so boxes are shared freely; they compare and print by value. */
/* *dst = a box of the value at src, which is owned and moves in */
/* size bytes (a multiple of 8) word by word: values are small, and a memcpy call goes out to the C library */
__attribute__((optimize("no-tree-loop-distribute-patterns"))) static void rbox_copy(void *dst, const void *src, int64_t size) {
    uint64_t *o = dst;
    const uint64_t *i = src;
    for (int64_t k = 0; k < size / 8; k++) o[k] = i[k];
}
MSRN void msrn_rbox_new(NF **dst, void *src, const SDesc *d) {
    if (d->form == SD_OPT && !TAG(src)) { /* none: nothing to box (an empty optional holds nothing) */
        *dst = NULL;
        return;
    }
    NF *f = msr_alloc(sizeof(NF) + (size_t)d->size);
    f->rc = 1;
    f->caps = d;
    f->code = NULL;
    rbox_copy(f->data, src, d->size);
    MSR_LIVE(1);
    *dst = f;
}
/* dst (d->size bytes) = the value in the box at *slot, retained; all zero (none) for NULL */
MSRN void msrn_rbox_get(void *dst, NF **slot, const SDesc *d) {
    NF *f = *slot;
    if (!f) {
        memset(dst, 0, (size_t)d->size);
        return;
    }
    memcpy(dst, f->data, (size_t)d->size);
    if (d->managed) ev_retain((int64_t)(intptr_t)d, dst);
}
/* p.f = g(p.f) (own.c: Expr.take): dst = the value moved out of the box at
   *slot, the slot left empty; an unshared box is freed, a shared one gives
   up a reference (the value then gets one of its own) */
MSRN void msrn_rbox_take(void *dst, NF **slot, const SDesc *d) {
    NF *f = *slot;
    *slot = NULL;
    if (!f) {
        memset(dst, 0, (size_t)d->size);
        return;
    }
    memcpy(dst, f->data, (size_t)d->size);
    if (f->rc == 1) {
        msr_free(f);
        MSR_LIVE(-1);
        return;
    }
    if (d->managed) ev_retain((int64_t)(intptr_t)d, dst);
    msrn_fn_release(&f);
}
/* the inline take found box f shared: dst (its value, already copied out)
   gets a reference of its own, then f gives one up */
MSRN void msrn_rbox_unshare(NF *f, void *dst, const SDesc *d) {
    if (d->managed) ev_retain((int64_t)(intptr_t)d, dst);
    msrn_fn_release(&f);
}
/* a boxed field's box, its last reference gone and its value already released by the type's stub */
MSRN void msrn_rbox_free(NF *f) {
    msr_free(f);
    MSR_LIVE(-1);
}
/* A boxed field's box, its last reference gone: its value released by sx
   (the type's stub; NULL: nothing counted in it), then the box freed. One
   that goes while another is being let go waits in a list (linked through
   its code word, its stub in its descriptor's), as msrn_fn_release does:
   a long chain of boxes is let go in a loop, not a recursion. */
typedef void(MSRN *msrn_sx_fn)(void *);
static MSR_TLS NF *rb_pend;
static MSR_TLS bool rb_busy;
MSRN void msrn_rbox_last(NF *b, msrn_sx_fn sx) {
    if (rb_busy) {
        b->caps = (const SDesc *)(void *)sx;
        b->code = rb_pend;
        rb_pend = b;
        return;
    }
    rb_busy = true;
    for (;;) {
        if (sx) sx(b->data);
        msr_free(b);
        MSR_LIVE(-1);
        if (!(b = rb_pend)) break;
        rb_pend = b->code;
        sx = (msrn_sx_fn)(void *)b->caps;
    }
    rb_busy = false;
}
/* *slot = a box of the owned value at src (as msrn_rbox_new), the old box released */
MSRN void msrn_rbox_set(NF **slot, void *src, const SDesc *d) {
    NF *old = *slot;
    msrn_rbox_new(slot, src, d);
    msrn_fn_release(&old);
}

MSRN void msrn_dict_release(ND **d);
static void nd_retain(ND *d);
static bool nd_eq(ND *x, ND *y);
static void nd_repr(msr_sb *sb, ND *b);

static void ev_retain(int64_t k, void *p) {
    if (k == EK_TXT) {
        msr_txt_retain(*(T *)p);
    } else if (k == EK_LIST) {
        if (*(NL **)p) MSR_RC_INC((*(NL **)p)->rc);
    } else if (k == EK_DICT) {
        nd_retain(*(ND **)p);
    } else if (k == EK_FN || k == EK_BOX || k == EK_RBOX) {
        msrn_fn_retain((NF **)p);
#ifdef MSR_THREADS
    } else if (k == EK_TASK) {
        msr_task_retain((msr_task **)p);
#endif
    } else if (k == EK_CHAN) {
        msr_chan_retain((msr_chan **)p);
    } else if (IS_SD(k) && SD_OF(k)->managed) {
        const SDesc *d = SD_OF(k);
        if (d->form == SD_ENUM) ev_retain(d->f[TAG(p)].kind, p);
        else if (d->form == SD_OPT) {
            if (TAG(p)) ev_retain(d->f[0].kind, (char *)p + 8);
        } else
            for (int64_t i = 0; i < d->nfields; i++) ev_retain(d->f[i].kind, (char *)p + d->f[i].off);
    }
}
static void ev_release(int64_t k, void *p) {
    if (k == EK_TXT) {
        msr_txt_release(*(T *)p);
    } else if (k == EK_LIST) {
        msrn_list_release((NL **)p);
    } else if (k == EK_DICT) {
        msrn_dict_release((ND **)p);
    } else if (k == EK_FN || k == EK_BOX || k == EK_RBOX) {
        msrn_fn_release((NF **)p);
#ifdef MSR_THREADS
    } else if (k == EK_TASK) {
        msr_task_release((msr_task **)p);
#endif
    } else if (k == EK_CHAN) {
        msr_chan_release((msr_chan **)p);
    } else if (IS_SD(k) && SD_OF(k)->managed) {
        const SDesc *d = SD_OF(k);
        if (d->form == SD_ENUM) ev_release(d->f[TAG(p)].kind, p);
        else if (d->form == SD_OPT) {
            if (TAG(p)) ev_release(d->f[0].kind, (char *)p + 8);
        } else
            for (int64_t i = 0; i < d->nfields; i++) ev_release(d->f[i].kind, (char *)p + d->f[i].off);
    }
}

/* structs (and any kind): the generated code's retain / release */
MSRN void msrn_val_retain(void *p, int64_t k) { ev_retain(k, p); }
MSRN void msrn_val_release(void *p, int64_t k) { ev_release(k, p); }

static NL *nl_alloc(int64_t kind, int64_t cap) {
    NL *b = msr_alloc(sizeof(NL) + (size_t)(cap * ek_size(kind)));
    b->rc = 1;
    b->len = 0;
    b->cap = cap;
    b->kind = kind;
    MSR_LIVE(1);
    return b;
}

/* a new buffer with n elements from src (retained) */
static NL *nl_copy(int64_t kind, const char *src, int64_t n, int64_t cap) {
    NL *r = nl_alloc(kind, cap > n ? cap : n);
    int64_t sz = ek_size(kind);
    if (n) memcpy(r->data, src, (size_t)(n * sz));
    r->len = n;
    if (kind == EK_TXT) msr_txt_retain_n((const T *)r->data, n); /* pieces of one text: one change per run */
    else if (ek_rc(kind))
        for (int64_t i = 0; i < n; i++) ev_retain(kind, r->data + i * sz);
    return r;
}

/* a list buffer whose elements the generated code already released (its LX<n> stub) */
MSRN void msrn_list_free(NL *b) {
    msr_free(b);
    MSR_LIVE(-1);
}

MSRN void msrn_list_retain(NL **l) {
    if (*l) MSR_RC_INC((*l)->rc);
}
MSRN void msrn_list_release(NL **l) {
    NL *b = *l;
    if (!b || !MSR_RC_DROP(b->rc)) return;
    if (b->kind == EK_TXT) msr_txt_release_n((const T *)b->data, b->len);
    else if (IS_SD(b->kind) && (SD_OF(b->kind)->form == SD_STRUCT || SD_OF(b->kind)->form == SD_TUPLE) &&
             SD_OF(b->kind)->managed) { /* structs: their counted fields found once, then released per element */
        const SDesc *d = SD_OF(b->kind);
        int64_t offs[8], kinds[8], nf = 0;
        bool few = true;
        for (int64_t f = 0; f < d->nfields; f++)
            if (ek_rc(d->f[f].kind)) {
                if (nf == 8) {
                    few = false;
                    break;
                }
                offs[nf] = d->f[f].off;
                kinds[nf++] = d->f[f].kind;
            }
        for (int64_t i = 0; i < b->len; i++) {
            char *p = NL_AT(b, i);
            if (!few) {
                ev_release(b->kind, p);
                continue;
            }
            for (int64_t f = 0; f < nf; f++) {
                if (kinds[f] == EK_LIST) msrn_list_release((NL **)(p + offs[f]));
                else ev_release(kinds[f], p + offs[f]);
            }
        }
    } else if (ek_rc(b->kind))
        for (int64_t i = 0; i < b->len; i++) ev_release(b->kind, NL_AT(b, i));
    msr_free(b);
    MSR_LIVE(-1);
}

static void nl_unique(NL **l) {
    NL *b = *l;
    if (b && b->rc > 1) {
        NL *n = nl_copy(b->kind, b->data, b->len, b->cap);
        *l = n;
        msrn_list_release(&b); /* our reference to the shared one (another thread may drop the last) */
    }
}

static void nl_reserve(NL **l, int64_t kind, int64_t extra) {
    nl_unique(l);
    NL *b = *l;
    if (!b) {
        *l = nl_alloc(kind, extra > 4 ? extra : 4);
        return;
    }
    if (b->len + extra <= b->cap) return;
    int64_t cap = b->cap * 2;
    if (cap < b->len + extra) cap = b->len + extra;
    b = msr_realloc(b, sizeof(NL) + (size_t)(cap * ek_size(b->kind)));
    b->cap = cap;
    *l = b;
}

MSRN void msrn_list_reserve(NL **l, int64_t kind, int64_t n) { nl_reserve(l, kind, n); }
/* [a, b, c]: an empty buffer with room for exactly n (the caller fills it) */
MSRN void msrn_list_new(NL **out, int64_t kind, int64_t n) { *out = nl_alloc(kind, n); }

/* append: returns the new element's slot, for the caller to fill (owned) */
MSRN void *msrn_list_push(NL **l, int64_t kind) {
    nl_reserve(l, kind, 1);
    NL *b = *l;
    return NL_AT(b, b->len++);
}

/* [v for _ in a..b] with v a constant number or bool: n copies of v (its
   bits, as the generated code holds it) added at once */
MSRN void msrn_list_fill(NL **l, int64_t n, int64_t bits, int64_t kind) {
    if (n <= 0) return;
    nl_reserve(l, kind, n);
    NL *b = *l;
    char *p = NL_AT(b, b->len);
    switch (ek_size(kind)) {
    case 1:
        memset(p, (int)(bits & 0xff), (size_t)n);
        break;
    case 2:
        for (int64_t i = 0; i < n; i++) ((int16_t *)p)[i] = (int16_t)bits;
        break;
    case 4:
        for (int64_t i = 0; i < n; i++) ((int32_t *)p)[i] = (int32_t)bits;
        break;
    default:
        if (bits == 0) memset(p, 0, (size_t)n * 8);
        else for (int64_t i = 0; i < n; i++) ((int64_t *)p)[i] = bits;
        break;
    }
    b->len += n;
}

MSRN void msrn_index_fail(int64_t i, int64_t len, int64_t line) {
    msr_panicf((int)line, "index %" PRId64 " is out of range (length %" PRId64 ")", i, len);
}

/* the element xs[i] for reading (negative i counts from the end) */
MSRN void *msrn_list_at(NL **l, int64_t i, int64_t line) {
    NL *b = *l;
    int64_t k = msr_index(i, b ? b->len : 0, (int)line);
    return NL_AT(b, k);
}

/* the element xs[i] for writing: the list is made unshared first */
MSRN void *msrn_list_at_mut(NL **l, int64_t i, int64_t line) {
    int64_t k = msr_index(i, *l ? (*l)->len : 0, (int)line);
    nl_unique(l);
    return NL_AT(*l, k);
}

MSRN void msrn_list_pop(NL **l, int64_t i, int64_t has_index, int64_t line, void *out) {
    int64_t n = *l ? (*l)->len : 0;
    if (n == 0) msr_panic("pop() from an empty list", (int)line);
    int64_t k = has_index ? msr_index(i, n, (int)line) : n - 1;
    nl_unique(l);
    NL *b = *l;
    int64_t sz = ek_size(b->kind);
    memcpy(out, NL_AT(b, k), (size_t)sz);
    memmove(NL_AT(b, k), NL_AT(b, k + 1), (size_t)((n - k - 1) * sz));
    b->len--;
}

MSRN void *msrn_list_insert(NL **l, int64_t i, int64_t kind) {
    int64_t n = *l ? (*l)->len : 0;
    if (i < 0) i += n;
    if (i < 0) i = 0;
    if (i > n) i = n;
    nl_reserve(l, kind, 1);
    NL *b = *l;
    int64_t sz = ek_size(b->kind);
    memmove(NL_AT(b, i + 1), NL_AT(b, i), (size_t)((n - i) * sz));
    b->len++;
    return NL_AT(b, i);
}

MSRN void msrn_list_clear(NL **l) {
    msrn_list_release(l);
    *l = NULL;
}

MSRN void msrn_list_reverse(NL **l) {
    nl_unique(l);
    NL *b = *l;
    if (!b) return;
    int64_t sz = ek_size(b->kind);
    for (int64_t i = 0, j = b->len - 1; i < j; i++, j--) {
        char *x = NL_AT(b, i), *y = NL_AT(b, j);
        for (int64_t k = 0; k < sz; k++) {
            char c = x[k];
            x[k] = y[k];
            y[k] = c;
        }
    }
}

static int nl_cmp_int(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}
static int nl_cmp_float(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static int nl_cmp_bool(const void *a, const void *b) {
    bool x = *(const bool *)a, y = *(const bool *)b;
    return (x > y) - (x < y);
}
static int nl_cmp_txt(const void *a, const void *b) { return msr_txt_cmp(*(const T *)a, *(const T *)b); }

#define NL_CMP(NAME, CT) \
    static int nl_cmp_##NAME(const void *a, const void *b) { CT x = *(const CT *)a, y = *(const CT *)b; return (x > y) - (x < y); }
NL_CMP(i8, int8_t)
NL_CMP(i16, int16_t)
NL_CMP(i32, int32_t)
NL_CMP(u8, uint8_t)
NL_CMP(u16, uint16_t)
NL_CMP(u32, uint32_t)
NL_CMP(u64, uint64_t)
NL_CMP(f32, float)

MSRN void msrn_list_sort(NL **l) {
    nl_unique(l);
    NL *b = *l;
    if (!b || b->len < 2) return;
    int (*cmp)(const void *, const void *) = b->kind == EK_INT     ? nl_cmp_int
                                             : b->kind == EK_FLOAT ? nl_cmp_float
                                             : b->kind == EK_BOOL  ? nl_cmp_bool
                                             : b->kind == EK_I8    ? nl_cmp_i8
                                             : b->kind == EK_I16   ? nl_cmp_i16
                                             : b->kind == EK_I32   ? nl_cmp_i32
                                             : b->kind == EK_U8    ? nl_cmp_u8
                                             : b->kind == EK_U16   ? nl_cmp_u16
                                             : b->kind == EK_U32   ? nl_cmp_u32
                                             : b->kind == EK_U64   ? nl_cmp_u64
                                             : b->kind == EK_F32   ? nl_cmp_f32
                                                                   : nl_cmp_txt;
    qsort(b->data, (size_t)b->len, (size_t)ek_size(b->kind), cmp);
}

/* xs.sort(key=f, reverse=desc): keys = xs.map(f), same length */
MSRN void msrn_list_sort_keyed(NL **l, NL **keys, int desc) {
    nl_unique(l);
    NL *b = *l, *k = *keys;
    if (!b || b->len < 2 || !k) return;
    int kk = k->kind == EK_INT     ? MSR_KEY_I64
             : k->kind == EK_FLOAT ? MSR_KEY_F64
             : k->kind == EK_BOOL  ? MSR_KEY_BOOL
             : k->kind == EK_I8    ? MSR_KEY_I8
             : k->kind == EK_I16   ? MSR_KEY_I16
             : k->kind == EK_I32   ? MSR_KEY_I32
             : k->kind == EK_U8    ? MSR_KEY_U8
             : k->kind == EK_U16   ? MSR_KEY_U16
             : k->kind == EK_U32   ? MSR_KEY_U32
             : k->kind == EK_U64   ? MSR_KEY_U64
             : k->kind == EK_F32   ? MSR_KEY_F32
                                   : MSR_KEY_TXT;
    msr_sort_keyed(b->data, b->len, (size_t)ek_size(b->kind), k->data, kk, desc != 0);
}

MSRN void msrn_list_slice(NL **out, NL **l, int64_t a, int64_t b) {
    NL *s = *l;
    msr_slice_bounds(&a, &b, s ? s->len : 0);
    *out = a >= b ? NULL : nl_copy(s->kind, NL_AT(s, a), b - a, 0);
}

MSRN void msrn_list_concat(NL **out, NL **x, NL **y) {
    NL *a = *x, *b = *y;
    int64_t nx = a ? a->len : 0, ny = b ? b->len : 0;
    if (nx + ny == 0) {
        *out = NULL;
        return;
    }
    NL *src = nx ? a : b;
    NL *r = nl_copy(src->kind, a ? a->data : NULL, nx, nx + ny);
    int64_t sz = ek_size(src->kind);
    for (int64_t i = 0; i < ny; i++) {
        memcpy(NL_AT(r, r->len), NL_AT(b, i), (size_t)sz);
        ev_retain(r->kind, NL_AT(r, r->len));
        r->len++;
    }
    *out = r;
}

MSRN int64_t msrn_list_eq(NL **x, NL **y);

static bool ev_eq(int64_t k, const void *a, const void *b) {
    if (IS_SD(k)) {
        const SDesc *d = SD_OF(k);
        if (d->form == SD_ENUM) return TAG(a) == TAG(b) && ev_eq(d->f[TAG(a)].kind, a, b);
        if (d->form == SD_OPT) return TAG(a) == TAG(b) && (!TAG(a) || ev_eq(d->f[0].kind, (const char *)a + 8, (const char *)b + 8));
        for (int64_t i = 0; i < d->nfields; i++)
            if (!ev_eq(d->f[i].kind, (const char *)a + d->f[i].off, (const char *)b + d->f[i].off)) return false;
        return true;
    }
    switch (k) {
    case EK_INT: return *(const int64_t *)a == *(const int64_t *)b;
    case EK_FLOAT: return *(const double *)a == *(const double *)b;
    case EK_BOOL: return *(const bool *)a == *(const bool *)b;
    case EK_TXT: return msr_txt_eq(*(const T *)a, *(const T *)b);
    case EK_DICT: return nd_eq(*(ND *const *)a, *(ND *const *)b);
    case EK_FN:
    case EK_TASK:
    case EK_CHAN:
    case EK_BOX: return *(NF *const *)a == *(NF *const *)b;
    case EK_RBOX: { /* by value: none only equals none */
        const NF *x = *(NF *const *)a, *y = *(NF *const *)b;
        if (x == y) return true;
        if (!x || !y) return false;
        return ev_eq((int64_t)(intptr_t)x->caps, x->data, y->data);
    }
    case EK_F32: return *(const float *)a == *(const float *)b;
    case EK_I8: case EK_I16: case EK_I32: case EK_U8: case EK_U16: case EK_U32: case EK_U64: return ek_int(k, a) == ek_int(k, b);
    default: return msrn_list_eq((NL **)a, (NL **)b);
    }
}

MSRN int64_t msrn_list_eq(NL **x, NL **y) {
    NL *a = *x, *b = *y;
    int64_t n = a ? a->len : 0;
    if (n != (b ? b->len : 0)) return 0;
    for (int64_t i = 0; i < n; i++)
        if (!ev_eq(a->kind, NL_AT(a, i), NL_AT(b, i))) return 0;
    return 1;
}

MSRN int64_t msrn_val_eq(const void *a, const void *b, int64_t k) { return ev_eq(k, a, b); }

MSRN int64_t msrn_list_contains(NL **l, const void *v) {
    NL *b = *l;
    for (int64_t i = 0; b && i < b->len; i++)
        if (ev_eq(b->kind, NL_AT(b, i), v)) return 1;
    return 0;
}

static void nl_repr(msr_sb *sb, NL *b);

/* a value as print shows it inside a list or struct (txt quoted) */
static void ev_repr(msr_sb *sb, int64_t k, const void *p) {
    if (IS_SD(k)) { /* Point(x=1, y=2), Shape.Circle(r=2.0), Color.Red, none */
        const SDesc *d = SD_OF(k);
        if (d->form == SD_ENUM) {
            ev_repr(sb, d->f[TAG(p)].kind, p);
            return;
        }
        if (d->form == SD_OPT) {
            if (TAG(p)) ev_repr(sb, d->f[0].kind, (const char *)p + 8);
            else msr_sb_cstr(sb, "none");
            return;
        }
        if (d->form == SD_TUPLE) { /* (1, "a") */
            msr_sb_putc(sb, '(');
            for (int64_t i = 0; i < d->nfields; i++) {
                if (i) msr_sb_cstr(sb, ", ");
                ev_repr(sb, d->f[i].kind, (const char *)p + d->f[i].off);
            }
            msr_sb_putc(sb, ')');
            return;
        }
        msr_sb_putn(sb, d->name, d->name_len);
        if (d->form == SD_VARIANT && d->nfields == 0) return;
        msr_sb_putc(sb, '(');
        for (int64_t i = 0; i < d->nfields; i++) {
            if (i) msr_sb_cstr(sb, ", ");
            msr_sb_putn(sb, d->f[i].name, d->f[i].name_len);
            msr_sb_putc(sb, '=');
            ev_repr(sb, d->f[i].kind, (const char *)p + d->f[i].off);
        }
        msr_sb_putc(sb, ')');
        return;
    }
    switch (k) {
    case EK_INT: msr_sb_i64(sb, *(const int64_t *)p); break;
    case EK_FLOAT: msr_sb_f64(sb, *(const double *)p); break;
    case EK_BOOL: msr_sb_bool(sb, *(const bool *)p); break;
    case EK_TXT: msr_sb_txt_repr(sb, *(const T *)p); break;
    case EK_DICT: nd_repr(sb, *(ND *const *)p); break;
    case EK_FN: msr_sb_cstr(sb, "<fn>"); break;
    case EK_F32: msr_sb_f32(sb, *(const float *)p); break;
    case EK_U64: msr_sb_u64(sb, *(const uint64_t *)p); break;
    case EK_I8: case EK_I16: case EK_I32: case EK_U8: case EK_U16: case EK_U32: msr_sb_i64(sb, ek_int(k, p)); break;
    case EK_BOX: ev_repr(sb, (int64_t)(intptr_t)(*(NF *const *)p)->caps, (*(NF *const *)p)->data); break;
    case EK_RBOX:
        if (*(NF *const *)p) ev_repr(sb, (int64_t)(intptr_t)(*(NF *const *)p)->caps, (*(NF *const *)p)->data);
        else msr_sb_cstr(sb, "none");
        break;
    case EK_TASK: msr_sb_cstr(sb, "<task>"); break;
    case EK_CHAN: msr_sb_cstr(sb, "<channel>"); break;
    default: nl_repr(sb, *(NL *const *)p); break;
    }
}

static void nl_repr(msr_sb *sb, NL *b) {
    msr_sb_putc(sb, '[');
    for (int64_t i = 0; b && i < b->len; i++) {
        if (i) msr_sb_cstr(sb, ", ");
        ev_repr(sb, b->kind, NL_AT(b, i));
    }
    msr_sb_putc(sb, ']');
}
MSRN void msrn_put_list(NL **l) { nl_repr(&msrn_line, *l); }
/* print(x): like inside a list, except that text (also an optional's) is
   written as it is, not quoted */
MSRN void msrn_put_val(const void *p, int64_t k) {
    while (IS_SD(k) && SD_OF(k)->form == SD_OPT && TAG(p)) {
        k = SD_OF(k)->f[0].kind;
        p = (const char *)p + 8;
    }
    if (k == EK_TXT) msr_sb_txt(&msrn_line, *(const T *)p);
    else ev_repr(&msrn_line, k, p);
}

MSRN int64_t msrn_list_sum_i64(NL **l, int64_t line) {
    NL *b = *l;
    int64_t s = 0;
    for (int64_t i = 0; b && i < b->len; i++) s = msr_add_i64(s, ((int64_t *)b->data)[i], (int)line);
    (void)line;
    return s;
}
MSRN double msrn_list_sum_f64(NL **l) {
    NL *b = *l;
    double s = 0;
    for (int64_t i = 0; b && i < b->len; i++) s += ((double *)b->data)[i];
    return s;
}
/* ---- dicts ----
   Like the C backend's: entries in insertion order in one array, and an
   open-addressing index (a slot is 0 empty, 1 removed, or the top half of
   the key's hash with the entry's position + 2). One implementation for
   every key and value kind; a dict is a pointer to its buffer (NULL when
   empty), copied on write like a list. An entry is {hash, key, value}, key
   and value each rounded up to 8 bytes; a live entry's hash has its top bit
   set and a removed one's is 0, so a text-to-number entry is 32 bytes (the
   128-byte header keeps a big dict's entries inside cache lines). */

struct ND {
    int64_t rc, len; /* same places as a list's, so len() is the same code */
    int64_t n, cap, icap, last, strong, kk, vk, ksz, vsz, esz;
    uint64_t *index;
    int64_t first; /* no live entry before this one (removing from the front is common) */
    int64_t pad[2]; /* the entries start 128 bytes in */
    _Alignas(8) char e[];
};
#define ND_E(b, i) ((b)->e + (i) * (b)->esz)
#define ND_KEY(b, i) (ND_E(b, i) + 8)
#define ND_VAL(b, i) (ND_E(b, i) + 8 + (b)->ksz)
#define ND_ALIVE(b, i) (ND_HASH(b, i) != 0)
#define ND_HASH(b, i) (*(uint64_t *)ND_E(b, i))

static int64_t round8(int64_t n) { return (n + 7) & ~(int64_t)7; }

#define ND_LIVE_BIT 0x8000000000000000ull
static uint64_t nd_hash(const ND *b, const void *k) {
    if (b->kk == EK_TXT) return (b->strong ? msr_hash_txt_strong(*(const T *)k) : msr_hash_txt(*(const T *)k)) | ND_LIVE_BIT;
    uint64_t x = b->kk == EK_BOOL ? (uint64_t) * (const bool *)k : *(const uint64_t *)k;
    return (b->strong ? msr_hash_u64_strong(x) : msr_hash_u64(x)) | ND_LIVE_BIT;
}

/* A new dict's index sits right after its entries (one allocation); one
   that grows gets an index of its own. */
static inline uint64_t *nd_inl(ND *b) { return (uint64_t *)((char *)b + sizeof(ND) + (size_t)(b->cap * b->esz)); }

static ND *nd_alloc(int64_t kk, int64_t vk, int64_t cap) {
    if (cap < 4) cap = 4;
    if (!msr_hash_ready) msr_hash_init();
    int64_t ksz = round8(ek_size(kk)), vsz = round8(ek_size(vk)), esz = 8 + ksz + vsz;
    int64_t icap = 8;
    while (icap < cap * 2) icap *= 2;
    ND *b = msr_alloc(sizeof(ND) + (size_t)(cap * esz) + (size_t)icap * sizeof(uint64_t));
    b->rc = 1;
    b->len = b->n = b->first = 0;
    b->cap = cap;
    b->last = -1;
    b->strong = 0;
    b->kk = kk;
    b->vk = vk;
    b->ksz = ksz;
    b->vsz = vsz;
    b->esz = esz;
    b->icap = icap;
    b->index = nd_inl(b);
    memset(b->index, 0, (size_t)b->icap * sizeof(uint64_t));
    MSR_LIVE(1);
    return b;
}

static void nd_retain(ND *d) {
    if (d) MSR_RC_INC(d->rc);
}
MSRN void msrn_dict_retain(ND **d) { nd_retain(*d); }
MSRN void msrn_dict_release(ND **d) {
    ND *b = *d;
    if (!b || !MSR_RC_DROP(b->rc)) return;
    for (int64_t i = 0; i < b->n; i++) {
        if (!ND_ALIVE(b, i)) continue;
        ev_release(b->kk, ND_KEY(b, i));
        ev_release(b->vk, ND_VAL(b, i));
    }
    if (b->index != nd_inl(b)) msr_free(b->index);
    msr_free(b);
    MSR_LIVE(-1);
}

/* Keys compared: text and whole numbers (most dicts' keys) without going
   through the generic comparison. */
static inline bool nd_key_eq(int64_t kk, const void *a, const void *b) {
    if (kk == EK_TXT) {
        const T *x = a, *y = b;
        if (x->len != y->len) return false;
        if (x->ptr == y->ptr) return true;
        for (int64_t i = 0; i < x->len; i++)
            if (x->ptr[i] != y->ptr[i]) return false;
        return true;
    }
    if (kk == EK_INT) return *(const int64_t *)a == *(const int64_t *)b;
    return ev_eq(kk, a, b);
}

static int64_t nd_find_h(ND *b, const void *k, uint64_t h) {
    uint64_t mask = (uint64_t)b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;
    int64_t kk = b->kk;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        uint64_t s = b->index[i];
        if (s == 0) return -1;
        if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {
            int64_t x = (int64_t)(uint32_t)s - 2;
            if (nd_key_eq(kk, ND_KEY(b, x), k)) return MSR_SET_LAST(b, x);
        }
    }
}

/* Text keys (most dicts): the same steps without asking the key kind at
   every comparison, the hash computed here. */
static inline __attribute__((always_inline)) int64_t nd_find_txt(ND *b, const T *k) {
    uint64_t h = (b->strong ? msr_hash_txt_strong(*k) : msr_hash_txt(*k)) | ND_LIVE_BIT;
    /* the key found last time (a variable read twice in a row), tried only when
       its hash matches: a miss costs one compare, not a text comparison */
    if (b->last >= 0 && b->last < b->n && ND_HASH(b, b->last) == h && msr_txt_eq(*(const T *)ND_KEY(b, b->last), *k)) return b->last;
    uint64_t mask = (uint64_t)b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        uint64_t s = b->index[i];
        if (s == 0) return -1;
        if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {
            int64_t x = (int64_t)(uint32_t)s - 2;
            if (msr_txt_eq(*(const T *)ND_KEY(b, x), *k)) return MSR_SET_LAST(b, x);
        }
    }
}

static inline __attribute__((always_inline)) int64_t nd_find(ND *b, const void *k) {
    if (!b) return -1;
    if (b->kk == EK_TXT) return nd_find_txt(b, (const T *)k);
    if (b->last >= 0 && b->last < b->n && ND_ALIVE(b, b->last) && nd_key_eq(b->kk, ND_KEY(b, b->last), k)) return b->last;
    return nd_find_h(b, k, nd_hash(b, k));
}

/* The lean lookups (d.get(k), k in d, d[k]): a text key in a dict on the
   fast hash, with nothing called on the way, so the function keeps its
   values in scratch registers and saves none. Long keys are compared 8
   bytes at a time here instead of through memcmp. Everything else goes to
   nd_find_any, a call of its own. */
static inline __attribute__((always_inline)) bool nd_txt_eq_lean(const T *a, const T *b) {
    if (a->len != b->len) return false;
    if (a->ptr == b->ptr) return true;
    size_t n = (size_t)a->len;
    if (n <= 16) return msr_txt_eq(*a, *b);
    uint64_t x, y;
    for (size_t i = 0; i + 8 < n; i += 8) {
        memcpy(&x, a->ptr + i, 8), memcpy(&y, b->ptr + i, 8);
        if (x != y) return false;
    }
    memcpy(&x, a->ptr + n - 8, 8), memcpy(&y, b->ptr + n - 8, 8);
    return x == y;
}
static inline __attribute__((always_inline)) bool nd_lean(const ND *b) { return b && b->kk == EK_TXT && !b->strong; }
static inline __attribute__((always_inline)) int64_t nd_find_lean(ND *b, const T *k) {
    uint64_t h = msr_hash_txt(*k) | ND_LIVE_BIT;
    int64_t l = b->last;
    if (l >= 0 && l < b->n && ND_HASH(b, l) == h && nd_txt_eq_lean((const T *)ND_KEY(b, l), k)) return l;
    uint64_t mask = (uint64_t)b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        uint64_t s = b->index[i];
        if (s == 0) return -1;
        if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {
            int64_t x = (int64_t)(uint32_t)s - 2;
            if (nd_txt_eq_lean((const T *)ND_KEY(b, x), k)) return MSR_SET_LAST(b, x);
        }
    }
}
static __attribute__((noinline)) int64_t nd_find_any(ND *b, const void *k) { return nd_find(b, k); }
static __attribute__((noinline)) void *nd_val_any(ND *b, const void *k) { /* (a tail call: nothing to keep across it) */
    int64_t x = nd_find(b, k);
    return x < 0 ? NULL : ND_VAL(b, x);
}

static int64_t nd_index_put(ND *b, int64_t x) {
    uint64_t mask = (uint64_t)b->icap - 1, h = ND_HASH(b, x);
    uint64_t i = h & mask;
    int64_t steps = 0;
    while (b->index[i] >= 2) {
        i = (i + 1) & mask;
        steps++;
    }
    b->index[i] = (h & 0xFFFFFFFF00000000ull) | (uint64_t)(x + 2);
    return steps;
}

/* Small word copies and clears (sizes are multiples of 8): inline, where a
   memset/memcpy call would go out to the C library. */
__attribute__((optimize("no-tree-loop-distribute-patterns"))) static inline void nd_wcopy(void *dst, const void *src, int64_t n) {
    uint64_t *o = dst;
    const uint64_t *i = src;
    for (int64_t k = 0; k < n / 8; k++) o[k] = i[k];
}
__attribute__((optimize("no-tree-loop-distribute-patterns"))) static inline void nd_wzero(void *dst, int64_t n) {
    uint64_t *o = dst;
    for (int64_t k = 0; k < n / 8; k++) o[k] = 0;
}

static void nd_rebuild(ND *b) {
    int64_t j = 0;
    for (int64_t i = 0; i < b->n; i++)
        if (ND_ALIVE(b, i)) {
            if (i != j) nd_wcopy(ND_E(b, j), ND_E(b, i), b->esz);
            j++;
        }
    b->n = j;
    b->first = 0;
    b->last = -1;
    int64_t icap = 8;
    while (icap < b->cap * 2) icap *= 2;
    if (icap != b->icap) {
        if (b->index != nd_inl(b)) msr_free(b->index);
        b->index = msr_alloc((size_t)icap * sizeof(uint64_t));
        b->icap = icap;
    }
    memset(b->index, 0, (size_t)b->icap * sizeof(uint64_t));
    for (int64_t i = 0; i < b->n; i++) nd_index_put(b, i);
}

/* Under attack (keys that collide on purpose): SipHash from now on. */
static void nd_harden(ND *b) {
    b->strong = 1;
    for (int64_t i = 0; i < b->n; i++)
        if (ND_ALIVE(b, i)) ND_HASH(b, i) = nd_hash(b, ND_KEY(b, i));
    nd_rebuild(b);
}

static void nd_unique(ND **d) {
    ND *b = *d;
    if (!b || b->rc == 1) return;
    ND *c = nd_alloc(b->kk, b->vk, b->cap);
    c->strong = b->strong; /* the copied hashes were made with it */
    for (int64_t i = 0; i < b->n; i++) {
        if (!ND_ALIVE(b, i)) continue;
        memcpy(ND_E(c, c->n), ND_E(b, i), (size_t)b->esz);
        ev_retain(c->kk, ND_KEY(c, c->n));
        ev_retain(c->vk, ND_VAL(c, c->n));
        nd_index_put(c, c->n++);
    }
    c->len = b->len;
    *d = c;
    msrn_dict_release(&b);
}

/* A key that isn't there yet, put in with hash h (unshared dict): the new
   value's slot (zeroed). Apart from nd_put, so the found-key paths stay
   small. */
static __attribute__((noinline)) void *nd_insert(ND **d, const void *k, int64_t kk, uint64_t h) {
    ND *b = *d;
    if (b->n == b->cap) {
        if (b->len < b->cap / 2) {
            nd_rebuild(b);
        } else {
            int64_t cap = b->cap * 2;
            bool inl = b->index == nd_inl(b);
            b = msr_realloc(b, sizeof(ND) + (size_t)(cap * b->esz));
            if (inl) { /* it was inside the old block: nd_rebuild makes one of its own */
                b->index = NULL;
                b->icap = 0;
            }
            b->cap = cap;
            *d = b;
            nd_rebuild(b);
        }
    }
    int64_t n = b->n++;
    nd_wzero(ND_E(b, n), b->esz);
    if (kk == EK_INT || kk == EK_TXT) nd_wcopy(ND_KEY(b, n), k, kk == EK_TXT ? 16 : 8);
    else memcpy(ND_KEY(b, n), k, (size_t)ek_size(kk));
    if (ek_rc(kk)) ev_retain(kk, ND_KEY(b, n));
    ND_HASH(b, n) = h;
    b->len++;
    if (nd_index_put(b, n) > MSR_PROBE_LIMIT && !b->strong) nd_harden(b);
    return ND_VAL(b, n);
}

/* d[k] = v: the value's slot, for the caller to fill (owned). An existing
   value is released first; a new key is copied in (+1). */
static __attribute__((noinline)) void *nd_put(ND **d, const void *k, int64_t kk, int64_t vk, int64_t *found) {
    if (*d && (*d)->rc != 1) nd_unique(d);
    if (!*d) *d = nd_alloc(kk, vk, 4);
    ND *b = *d;
    int64_t x = nd_find(b, k);
    *found = x >= 0;
    if (x >= 0) {
        if (ek_rc(vk)) ev_release(vk, ND_VAL(b, x));
        return ND_VAL(b, x);
    }
    return nd_insert(d, k, kk, nd_hash(b, k));
}

/* The text-key lookup of an unshared dict with the hash known: the entry, or
   -1. The last-found entry first (a key read and then written), then the
   index. */
static inline __attribute__((always_inline)) int64_t nd_find_txt_h(ND *b, const T *k, uint64_t h) {
    if (b->last >= 0 && b->last < b->n && ND_HASH(b, b->last) == h && msr_txt_eq(*(const T *)ND_KEY(b, b->last), *k)) return b->last;
    uint64_t mask = (uint64_t)b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        uint64_t s = b->index[i];
        if (s == 0) return -1;
        if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {
            int64_t x = (int64_t)(uint32_t)s - 2;
            if (msr_txt_eq(*(const T *)ND_KEY(b, x), *k)) return b->last = x;
        }
    }
}

MSRN void *msrn_dict_put(ND **d, const void *k, int64_t kk, int64_t vk) {
    ND *b = *d;
    if (b && b->rc == 1 && kk == EK_INT && !b->strong) { /* an int key: hash and compare inline */
        int64_t key = *(const int64_t *)k;
        uint64_t h = msr_hash_u64((uint64_t)key) | ND_LIVE_BIT, mask = (uint64_t)b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;
        for (uint64_t i = h & mask;; i = (i + 1) & mask) {
            uint64_t s = b->index[i];
            if (s == 0) return nd_insert(d, k, kk, h);
            if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {
                int64_t x = (int64_t)(uint32_t)s - 2;
                if (*(const int64_t *)ND_KEY(b, x) == key) {
                    if (ek_rc(vk)) ev_release(vk, ND_VAL(b, x));
                    return ND_VAL(b, x);
                }
            }
        }
    }
    if (__builtin_expect(b && b->rc == 1 && kk == EK_TXT, 1)) { /* most puts: no copy, no new buffer */
        uint64_t h = nd_hash(b, k);
        int64_t x = nd_find_txt_h(b, (const T *)k, h);
        if (x < 0) return nd_insert(d, k, kk, h);
        if (ek_rc(vk)) ev_release(vk, ND_VAL(b, x));
        return ND_VAL(b, x);
    }
    int64_t found;
    return nd_put(d, k, kk, vk, &found);
}
/* d[k] = f(d.get(k) ?? x) with a number or bool value: the value's slot
   (a new key's is zero), and whether the key was there. One lookup. */
MSRN void *msrn_dict_upsert(ND **d, const void *k, int64_t kk, int64_t vk, int64_t *found) { return nd_put(d, k, kk, vk, found); }

/* The same for a text key (every number or bool value is 8 bytes, so an
   entry is 32): only the common path here, with few registers to save. An
   empty or shared dict goes to nd_put. */
MSRN void *msrn_dict_upsert_t8(ND **d, const T *k, int64_t vk, int64_t *found) {
    ND *b = *d;
    if (__builtin_expect(!b || b->rc != 1, 0)) return nd_put(d, k, EK_TXT, vk, found);
    uint64_t h = (__builtin_expect(b->strong, 0) ? msr_hash_txt_strong(*k) : msr_hash_txt(*k)) | ND_LIVE_BIT;
    uint64_t mask = (uint64_t)b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;
    for (uint64_t i = h & mask;; i = (i + 1) & mask) {
        uint64_t s = b->index[i];
        if (s == 0) {
            *found = 0;
            return nd_insert(d, k, EK_TXT, h);
        }
        if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {
            int64_t x = (int64_t)(uint32_t)s - 2;
            char *e = b->e + x * 32;
            if (msr_txt_eq(*(const T *)(e + 8), *k)) {
                b->last = x;
                *found = 1;
                return e + 24;
            }
        }
    }
}
/* var l = d.get(k) ?? ... about to be put back (own.c's take): the value's
   slot in the (now unshared) dict, for the caller to take out, or NULL when
   k is missing. */
MSRN void *msrn_dict_take_at(ND **d, const void *k) {
    if (!*d) return NULL;
    if ((*d)->rc != 1) nd_unique(d);
    int64_t x = nd_find(*d, k);
    return x >= 0 ? ND_VAL(*d, x) : NULL;
}

static void nd_missing(int64_t kk, const void *k, int64_t line) {
    msr_sb sb = msr_sb_new();
    ev_repr(&sb, kk, k);
    msr_sb_putc(&sb, '\0');
    msr_panicf((int)line, "key not found: %s", sb.b->data);
}

/* d[k] for reading */
MSRN void *msrn_dict_at(ND **d, const void *k, int64_t kk, int64_t line) {
    ND *b = *d;
    int64_t x = nd_lean(b) ? nd_find_lean(b, k) : nd_find_any(b, k);
    if (x < 0) nd_missing(kk, k, line);
    return ND_VAL(*d, x);
}

/* d[k] for changing (the key must be there): the dict is made unshared first */
MSRN void *msrn_dict_at_mut(ND **d, const void *k, int64_t kk, int64_t line) {
    ND *b = *d;
    if (nd_lean(b) && b->rc == 1) { /* unshared already: one lookup */
        int64_t x = nd_find_lean(b, k);
        if (x >= 0) return ND_VAL(b, x);
    }
    if (nd_find_any(*d, k) < 0) nd_missing(kk, k, line);
    nd_unique(d);
    return ND_VAL(*d, nd_find(*d, k));
}

MSRN int64_t msrn_dict_contains(ND **d, const void *k) {
    ND *b = *d;
    if (!nd_lean(b)) return nd_val_any(b, k) != NULL;
    return nd_find_lean(b, k) >= 0;
}

/* d.get(k) ?? x: the value's address, or NULL */
MSRN void *msrn_dict_find(ND **d, const void *k) {
    ND *b = *d;
    if (!nd_lean(b)) return nd_val_any(b, k);
    int64_t x = nd_find_lean(b, k);
    return x < 0 ? NULL : ND_VAL(b, x);
}

MSRN int64_t msrn_dict_remove(ND **d, const void *k) {
    ND *b = *d;
    if (!b || !b->len) return 0;
    int64_t x = -1;
    uint64_t mask = (uint64_t)b->icap - 1, slot = 0;
    if (b->rc == 1) { /* unshared: one walk finds the entry and its index slot */
        uint64_t h = b->kk == EK_INT && !b->strong ? msr_hash_u64(*(const uint64_t *)k) | ND_LIVE_BIT : nd_hash(b, k);
        uint64_t tag = h & 0xFFFFFFFF00000000ull;
        for (uint64_t i = h & mask;; i = (i + 1) & mask) {
            uint64_t s = b->index[i];
            if (s == 0) return 0;
            if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2 && nd_key_eq(b->kk, ND_KEY(b, (int64_t)(uint32_t)s - 2), k)) {
                x = (int64_t)(uint32_t)s - 2;
                slot = i;
                break;
            }
        }
    } else {
        if (nd_find(b, k) < 0) return 0;
        nd_unique(d);
        b = *d;
        mask = (uint64_t)b->icap - 1;
        x = nd_find(b, k);
        for (uint64_t i = ND_HASH(b, x) & mask;; i = (i + 1) & mask)
            if ((uint32_t)b->index[i] == (uint32_t)(x + 2)) {
                slot = i;
                break;
            }
    }
    b->index[slot] = 1;
    if (b->last == x) b->last = -1;
    if (ek_rc(b->kk)) ev_release(b->kk, ND_KEY(b, x));
    if (ek_rc(b->vk)) ev_release(b->vk, ND_VAL(b, x));
    ND_HASH(b, x) = 0;
    if (x == b->first)
        while (b->first < b->n && !ND_ALIVE(b, b->first)) b->first++;
    b->len--;
    return 1;
}

MSRN void msrn_dict_clear(ND **d) {
    msrn_dict_release(d);
    *d = NULL;
}

/* d.keys() / d.values(): new lists, insertion order */
MSRN void msrn_dict_list(NL **out, ND **d, int64_t values) {
    ND *b = *d;
    *out = NULL;
    if (!b || !b->len) return;
    int64_t k = values ? b->vk : b->kk, sz = ek_size(k);
    NL *l = nl_alloc(k, b->len);
    for (int64_t i = 0; i < b->n; i++) {
        if (!ND_ALIVE(b, i)) continue;
        memcpy(NL_AT(l, l->len), values ? ND_VAL(b, i) : ND_KEY(b, i), (size_t)sz);
        ev_retain(k, NL_AT(l, l->len));
        l->len++;
    }
    *out = l;
}

/* enumerate(xs) (which 0), zip(xs, ys) (1), d.items() (2): a new list of
   2-tuples laid out as the descriptor t says, each element retained */
MSRN void msrn_tuple_list(NL **out, int64_t which, void *x, void *y, const SDesc *t) {
    int64_t tk = (int64_t)(intptr_t)t, sz = t->size;
    const SField *a = &t->f[0], *b = &t->f[1];
    *out = NULL;
    if (which == 2) {
        ND *d = *(ND **)x;
        if (!d || !d->len) return;
        NL *l = nl_alloc(tk, d->len);
        for (int64_t i = 0; i < d->n; i++) {
            if (!ND_ALIVE(d, i)) continue;
            char *slot = NL_AT(l, l->len);
            memset(slot, 0, (size_t)sz);
            memcpy(slot + a->off, ND_KEY(d, i), (size_t)ek_size(a->kind));
            memcpy(slot + b->off, ND_VAL(d, i), (size_t)ek_size(b->kind));
            ev_retain(tk, slot);
            l->len++;
        }
        *out = l;
        return;
    }
    NL *xs = *(NL **)x, *ys = which == 1 ? *(NL **)y : NULL;
    int64_t n = xs ? xs->len : 0;
    if (which == 1 && (ys ? ys->len : 0) < n) n = ys ? ys->len : 0;
    if (!n) return;
    NL *l = nl_alloc(tk, n);
    for (int64_t i = 0; i < n; i++) {
        char *slot = NL_AT(l, i);
        memset(slot, 0, (size_t)sz);
        if (which == 0) {
            *(int64_t *)(slot + a->off) = i;
            memcpy(slot + b->off, NL_AT(xs, i), (size_t)ek_size(b->kind));
        } else {
            memcpy(slot + a->off, NL_AT(xs, i), (size_t)ek_size(a->kind));
            memcpy(slot + b->off, NL_AT(ys, i), (size_t)ek_size(b->kind));
        }
        ev_retain(tk, slot);
    }
    l->len = n;
    *out = l;
}

/* for k in d: the next live entry at or after pos (-1: done); *key = its key */
MSRN int64_t msrn_dict_next(ND **d, int64_t pos, void **key) {
    ND *b = *d;
    if (b && pos < b->first) pos = b->first;
    for (; b && pos < b->n; pos++)
        if (ND_ALIVE(b, pos)) {
            *key = ND_KEY(b, pos);
            return pos;
        }
    return -1;
}

static bool nd_eq(ND *x, ND *y) {
    if ((x ? x->len : 0) != (y ? y->len : 0)) return false;
    for (int64_t i = 0; x && i < x->n; i++) {
        if (!ND_ALIVE(x, i)) continue;
        int64_t j = nd_find(y, ND_KEY(x, i));
        if (j < 0 || !ev_eq(x->vk, ND_VAL(x, i), ND_VAL(y, j))) return false;
    }
    return true;
}
MSRN int64_t msrn_dict_eq(ND **x, ND **y) { return nd_eq(*x, *y); }

static void nd_repr(msr_sb *sb, ND *b) {
    msr_sb_putc(sb, '{');
    bool first = true;
    for (int64_t i = 0; b && i < b->n; i++) {
        if (!ND_ALIVE(b, i)) continue;
        if (!first) msr_sb_cstr(sb, ", ");
        first = false;
        ev_repr(sb, b->kk, ND_KEY(b, i));
        msr_sb_cstr(sb, ": ");
        ev_repr(sb, b->vk, ND_VAL(b, i));
    }
    msr_sb_putc(sb, '}');
}
MSRN void msrn_put_dict(ND **d) { nd_repr(&msrn_line, *d); }
/* ---- sized numbers ----
   The generated code keeps every integer sign- or zero-extended to 64 bits
   and an f32 as the double with the same value; the rare operations go
   through the C runtime's own functions, so results and panic messages
   are the same. */
MSRN void msrn_put_u64(uint64_t v) { msr_sb_u64(&msrn_line, v); }
MSRN void msrn_put_f32(double v) { msr_sb_f32(&msrn_line, (float)v); }
#define MSRN_EACH_INT(X) X(EK_I8, i8) X(EK_I16, i16) X(EK_I32, i32) X(EK_INT, i64) X(EK_U8, u8) X(EK_U16, u16) X(EK_U32, u32) X(EK_U64, u64)
MSRN int64_t msrn_int_from_i64(int64_t v, int64_t line, int64_t k) {
#define X(K, T) if (k == K) return (int64_t)msr_##T##_from_i64(v, (int)line);
    MSRN_EACH_INT(X)
#undef X
    return v;
}
MSRN int64_t msrn_int_from_u64(uint64_t v, int64_t line, int64_t k) {
#define X(K, T) if (k == K) return (int64_t)msr_##T##_from_u64(v, (int)line);
    MSRN_EACH_INT(X)
#undef X
    return (int64_t)v;
}
MSRN int64_t msrn_int_from_f64(double v, int64_t line, int64_t k) {
#define X(K, T) if (k == K) return (int64_t)msr_##T##_from_f64(v, (int)line);
    MSRN_EACH_INT(X)
#undef X
    return (int64_t)v;
}
MSRN int64_t msrn_pow_int(int64_t a, int64_t b, int64_t line, int64_t k) {
#define X(K, T) if (k == K) return (int64_t)msr_pow_##T(a, b, (int)line);
    MSRN_EACH_INT(X)
#undef X
    return 0;
}
MSRN double msrn_div_u64(uint64_t a, uint64_t b, int64_t line) { return msr_div_u64(a, b, (int)line); }
MSRN double msrn_u64_to_f64(uint64_t v) { return (double)v; }
MSRN double msrn_u64_to_f32(uint64_t v) { return (double)(float)v; }
MSRN double msrn_floordiv_f32(double a, double b) { return (double)msr_floordiv_f32((float)a, (float)b); }
MSRN double msrn_mod_f32(double a, double b) { return (double)msr_mod_f32((float)a, (float)b); }
MSRN double msrn_pow_f32(double a, double b) { return (double)powf((float)a, (float)b); }
MSRN double msrn_pow_f64(double a, double b) { return pow(a, b); } /* Linux / macOS (Windows calls pow itself) */
MSRN int64_t msrn_list_sum_int(NL **l, int64_t line, int64_t k) {
    NL *b = *l;
    int64_t s = 0;
    for (int64_t i = 0; b && i < b->len; i++) {
        int64_t v = ek_int(k, NL_AT(b, i));
#define X(K, T) if (k == K) s = (int64_t)msr_add_##T(s, v, (int)line);
        MSRN_EACH_INT(X)
#undef X
    }
    return s;
}
MSRN double msrn_list_sum_f32(NL **l) {
    NL *b = *l;
    float s = 0;
    for (int64_t i = 0; b && i < b->len; i++) s += *(const float *)NL_AT(b, i);
    return s;
}
/* The standard library's functions written in C (lib/*.msr, extern "msr_..."):
   msrn_lib_X wraps msr_X in the native calling convention, txt arguments by
   address (borrowed) and a txt result written to the address in the first
   argument, like a Messer function's. */
#define TXT_OUT(name, call) MSRN void msrn_lib_##name call
TXT_OUT(fs_read, (T *out, const T *path)) { put_t(out, msr_fs_read(*path)); }
MSRN void msrn_lib_fs_write(const T *path, const T *data, bool append) { msr_fs_write(*path, *data, append); }
MSRN void msrn_lib_fs_remove(const T *path) { msr_fs_remove(*path); }
MSRN bool msrn_lib_fs_exists(const T *path) { return msr_fs_exists(*path); }
MSRN bool msrn_lib_native_ok(void) { return msr_native_ok(); }
/* runtime/native_window.c (linked when a program imports window): why the window didn't open */
void msrn_window_failed(const char *msg) { msr_native_fail("%s", msg); }
TXT_OUT(native_error, (T *out)) { put_t(out, msr_native_error()); }
MSRN void msrn_lib_random_seed(int64_t seed) { msr_random_seed(seed); }
MSRN double msrn_lib_random_float(void) { return msr_random_float(); }
MSRN int64_t msrn_lib_random_between(int64_t lo, int64_t hi) { return msr_random_between(lo, hi); }
MSRN int64_t msrn_lib_random_secure_between(int64_t lo, int64_t hi) { return msr_random_secure_between(lo, hi); }
TXT_OUT(random_secure, (T *out, int64_t n)) { put_t(out, msr_random_secure(n)); }
TXT_OUT(random_token, (T *out, int64_t n)) { put_t(out, msr_random_token(n)); }
TXT_OUT(txt_hex, (T *out, const T *s)) { put_t(out, msr_txt_hex(*s)); }
TXT_OUT(bytes_put_int, (T *out, int64_t v, int64_t size, bool big)) { put_t(out, msr_bytes_put_int(v, size, big)); }
MSRN int64_t msrn_lib_bytes_get_int(const T *d, int64_t pos, int64_t size, bool big, bool sign) { return msr_bytes_get_int(*d, pos, size, big, sign); }
TXT_OUT(bytes_put_float, (T *out, double x, int64_t size, bool big)) { put_t(out, msr_bytes_put_float(x, size, big)); }
MSRN double msrn_lib_bytes_get_float(const T *d, int64_t pos, int64_t size, bool big) { return msr_bytes_get_float(*d, pos, size, big); }
MSRN bool msrn_lib_term_is_tty(int64_t fd) { return msr_term_is_tty(fd); }
MSRN void msrn_lib_term_write(const T *s) { msr_term_write(*s); }
MSRN int64_t msrn_lib_term_size(bool rows) { return msr_term_size(rows); }
TXT_OUT(term_read_key, (T *out)) { put_t(out, msr_term_read_key()); }
MSRN int64_t msrn_lib_txt_crc32(const T *s) { return msr_txt_crc32(*s); }
MSRN bool msrn_lib_txt_same(const T *a, const T *b) { return msr_txt_same(*a, *b); }
TXT_OUT(crypto_digest, (T *out, int64_t alg, const T *d)) { put_t(out, msr_crypto_digest(alg, *d)); }
TXT_OUT(z_inflate, (T *out, const T *d, int64_t start, int64_t limit)) { put_t(out, msr_z_inflate(*d, start, limit)); }
TXT_OUT(z_deflate, (T *out, const T *d, int64_t level)) { put_t(out, msr_z_deflate(*d, level)); }
MSRN int64_t msrn_lib_z_used_bytes(void) { return msr_z_used_bytes(); }
MSRN int64_t msrn_lib_z_adler32(const T *s) { return msr_z_adler32(*s); }
MSRN int64_t msrn_lib_sqlite_open(const T *path) { return msr_sqlite_open(*path); }
MSRN void msrn_lib_sqlite_close(int64_t h) { msr_sqlite_close(h); }
MSRN void msrn_lib_sqlite_exec(int64_t h, const T *sql) { msr_sqlite_exec(h, *sql); }
MSRN int64_t msrn_lib_sqlite_prepare(int64_t h, const T *sql) { return msr_sqlite_prepare(h, *sql); }
MSRN void msrn_lib_sqlite_bind_null(int64_t st, int64_t i) { msr_sqlite_bind_null(st, i); }
MSRN void msrn_lib_sqlite_bind_int(int64_t st, int64_t i, int64_t v) { msr_sqlite_bind_int(st, i, v); }
MSRN void msrn_lib_sqlite_bind_float(int64_t st, int64_t i, double v) { msr_sqlite_bind_float(st, i, v); }
MSRN void msrn_lib_sqlite_bind_text(int64_t st, int64_t i, const T *v) { msr_sqlite_bind_text(st, i, *v); }
MSRN void msrn_lib_sqlite_bind_blob(int64_t st, int64_t i, const T *v) { msr_sqlite_bind_blob(st, i, *v); }
MSRN int64_t msrn_lib_sqlite_bind_count(int64_t st) { return msr_sqlite_bind_count(st); }
MSRN bool msrn_lib_sqlite_step(int64_t st) { return msr_sqlite_step(st); }
MSRN int64_t msrn_lib_sqlite_columns(int64_t st) { return msr_sqlite_columns(st); }
TXT_OUT(sqlite_column_name, (T *out, int64_t st, int64_t i)) { put_t(out, msr_sqlite_column_name(st, i)); }
MSRN int64_t msrn_lib_sqlite_column_type(int64_t st, int64_t i) { return msr_sqlite_column_type(st, i); }
MSRN int64_t msrn_lib_sqlite_column_int(int64_t st, int64_t i) { return msr_sqlite_column_int(st, i); }
MSRN double msrn_lib_sqlite_column_float(int64_t st, int64_t i) { return msr_sqlite_column_float(st, i); }
TXT_OUT(sqlite_column_bytes, (T *out, int64_t st, int64_t i)) { put_t(out, msr_sqlite_column_bytes(st, i)); }
MSRN void msrn_lib_sqlite_finalize(int64_t st) { msr_sqlite_finalize(st); }
MSRN int64_t msrn_lib_sqlite_last_id(int64_t h) { return msr_sqlite_last_id(h); }
MSRN int64_t msrn_lib_sqlite_changes(int64_t h) { return msr_sqlite_changes(h); }
TXT_OUT(crypto_hmac, (T *out, int64_t alg, const T *k, const T *d)) { put_t(out, msr_crypto_hmac(alg, *k, *d)); }
TXT_OUT(crypto_pbkdf2, (T *out, int64_t alg, const T *pw, const T *salt, int64_t it, int64_t len)) {
    put_t(out, msr_crypto_pbkdf2(alg, *pw, *salt, it, len));
}
TXT_OUT(crypto_seal, (T *out, const T *key, const T *plain)) { put_t(out, msr_crypto_seal(*key, *plain)); }
TXT_OUT(crypto_open, (T *out, const T *key, const T *sealed)) { put_t(out, msr_crypto_open(*key, *sealed)); }
MSRN int64_t msrn_lib_arg_count(void) { return msr_arg_count(); }
TXT_OUT(arg, (T *out, int64_t i)) { put_t(out, msr_arg(i)); }
TXT_OUT(getenv, (T *out, const T *name)) { put_t(out, msr_getenv(*name)); }
MSRN void msrn_lib_exit(int64_t code) { msr_exit(code); }
MSRN int64_t msrn_lib_txt_find(const T *s, const T *sub, int64_t from) { return msr_txt_find(*s, *sub, from); }
MSRN int64_t msrn_lib_txt_find_byte(const T *s, const T *sub, int64_t from) { return msr_txt_find_byte(*s, *sub, from); }
MSRN int64_t msrn_lib_txt_byte_len(const T *s) { return msr_txt_byte_len(*s); }
TXT_OUT(txt_bytes, (T *out, const T *s, int64_t a, int64_t b)) { put_t(out, msr_txt_bytes(*s, a, b)); }
TXT_OUT(txt_view, (T *out, const T *s, int64_t a, int64_t b)) { put_t(out, msr_txt_view(*s, a, b)); }
MSRN void msrn_lib_eprint(const T *s) { msr_eprint(*s); }
MSRN void msrn_lib_io_write_raw(const T *s) { msr_io_write_raw(*s); }
TXT_OUT(io_read_stdin, (T *out)) { put_t(out, msr_io_read_stdin()); }
MSRN int64_t msrn_lib_txt_byte_at(const T *s, int64_t i) { return msr_txt_byte_at(*s, i); }
MSRN int64_t msrn_lib_json_ws(const T *s, int64_t i) { return msr_json_ws(*s, i); }
MSRN int64_t msrn_lib_json_str_end(const T *s, int64_t i) { return msr_json_str_end(*s, i); }
MSRN int64_t msrn_lib_json_num_end(const T *s, int64_t i) { return msr_json_num_end(*s, i); }
TXT_OUT(re_check, (T *out, const T *pat)) { put_t(out, msr_re_check(*pat)); }
MSRN int64_t msrn_lib_re_find(const T *pat, const T *s, int64_t start, int64_t mode) { return msr_re_find(*pat, *s, start, mode); }
MSRN int64_t msrn_lib_re_ncaps(void) { return msr_re_ncaps(); }
MSRN int64_t msrn_lib_re_cap(int64_t i) { return msr_re_cap(i); }
MSRN int64_t msrn_lib_re_group_index(const T *pat, const T *name) { return msr_re_group_index(*pat, *name); }
TXT_OUT(re_escape, (T *out, const T *s)) { put_t(out, msr_re_escape(*s)); }
TXT_OUT(json_quote, (T *out, const T *s)) { put_t(out, msr_json_quote(*s)); }
TXT_OUT(json_unescape, (T *out, const T *s, int64_t a, int64_t b)) { put_t(out, msr_json_unescape(*s, a, b)); }
MSRN int64_t msrn_lib_time_offset(double t) { return msr_time_offset(t); }
TXT_OUT(os_list, (T *out, const T *path)) { put_t(out, msr_os_list(*path)); }
MSRN bool msrn_lib_os_is_dir(const T *path) { return msr_os_is_dir(*path); }
MSRN bool msrn_lib_os_is_file(const T *path) { return msr_os_is_file(*path); }
MSRN int64_t msrn_lib_os_size(const T *path) { return msr_os_size(*path); }
MSRN double msrn_lib_os_mtime(const T *path) { return msr_os_mtime(*path); }
MSRN void msrn_lib_os_mkdir(const T *path) { msr_os_mkdir(*path); }
MSRN void msrn_lib_os_rmdir(const T *path) { msr_os_rmdir(*path); }
MSRN void msrn_lib_os_writable(const T *path) { msr_os_writable(*path); }
MSRN void msrn_lib_os_rename(const T *from, const T *to) { msr_os_rename(*from, *to); }
TXT_OUT(os_cwd, (T *out)) { put_t(out, msr_os_cwd()); }
TXT_OUT(os_abs, (T *out, const T *path)) { put_t(out, msr_os_abs(*path)); }
TXT_OUT(os_exe, (T *out)) { put_t(out, msr_os_exe()); }
MSRN int64_t msrn_lib_os_run_to(const T *j, const T *o, const T *e) { return msr_os_run_to(*j, *o, *e); }
MSRN void msrn_lib_os_setenv(const T *n, const T *v) { msr_os_setenv(*n, *v); }
TXT_OUT(os_temp_path, (T *out, const T *suffix)) { put_t(out, msr_os_temp_path(*suffix)); }
MSRN void msrn_lib_os_make_exe(const T *path) { msr_os_make_exe(*path); }
MSRN double msrn_lib_c_strtod(const T *s) { return msr_c_strtod(*s); }
TXT_OUT(c_fmt_g, (T *out, double v, int64_t prec)) { put_t(out, msr_c_fmt_g(v, prec)); }
MSRN void msrn_lib_os_chdir(const T *path) { msr_os_chdir(*path); }
MSRN int64_t msrn_lib_os_run(const T *cmd) { return msr_os_run(*cmd); }
TXT_OUT(os_output, (T *out, const T *cmd)) { put_t(out, msr_os_output(*cmd)); }
TXT_OUT(os_name, (T *out)) { put_t(out, msr_os_name()); }
TXT_OUT(os_arch, (T *out)) { put_t(out, msr_os_arch()); }
MSRN int64_t msrn_lib_os_run_args(const T *j) { return msr_os_run_args(*j); }
TXT_OUT(os_output_args, (T *out, const T *j)) { put_t(out, msr_os_output_args(*j)); }
MSRN void msrn_lib_txt_share(const T *s, int64_t n) { msr_txt_share(*s, n); }
MSRN int64_t msrn_lib_parse_int(const T *s) { return msr_parse_int(*s); }
MSRN double msrn_lib_parse_float(const T *s) { return msr_parse_float(*s); }
MSRN double msrn_lib_time_now(void) { return msr_time_now(); }
MSRN void msrn_lib_time_sleep(double seconds) { msr_time_sleep(seconds); }
TXT_OUT(txt_of_byte, (T *out, int64_t b)) { put_t(out, msr_txt_of_byte(b)); }
/* net (sockets are handles: plain ints) */
MSRN int64_t msrn_lib_net_connect(const T *host, int64_t port, double timeout, bool tls, bool verify, const T *ca_file) {
    return msr_net_connect(*host, port, timeout, tls, verify, *ca_file);
}
MSRN int64_t msrn_lib_net_listen(const T *host, int64_t port, int64_t backlog, const T *cert, const T *key) {
    return msr_net_listen(*host, port, backlog, *cert, *key);
}
MSRN int64_t msrn_lib_net_accept(int64_t h, double timeout, double handshake_timeout) { return msr_net_accept(h, timeout, handshake_timeout); }
TXT_OUT(net_read, (T *out, int64_t h, int64_t max, double timeout)) { put_t(out, msr_net_read(h, max, timeout)); }
MSRN void msrn_lib_net_write(int64_t h, const T *data, double timeout) { msr_net_write(h, *data, timeout); }
MSRN void msrn_lib_net_close(int64_t h) { msr_net_close(h); }
MSRN void msrn_lib_net_keeper(msr_chan **out, int64_t h) { *out = msr_net_keeper(h); }
MSRN int64_t msrn_lib_net_local_port(int64_t h) { return msr_net_local_port(h); }
MSRN bool msrn_lib_net_is_open(int64_t h) { return msr_net_is_open(h); }
MSRN void msrn_lib_net_panic_guard(int64_t h, bool answer) { msr_net_panic_guard(h, answer); }
TXT_OUT(net_peer, (T *out, int64_t h)) { put_t(out, msr_net_peer(h)); }
TXT_OUT(net_lookup, (T *out, const T *host)) { put_t(out, msr_net_lookup(*host)); }
MSRN int64_t msrn_lib_net_udp(const T *host, int64_t port) { return msr_net_udp(*host, port); }
MSRN void msrn_lib_net_send_to(int64_t h, const T *data, const T *host, int64_t port) { msr_net_send_to(h, *data, *host, port); }
TXT_OUT(net_recv_from, (T *out, int64_t h, int64_t max, double timeout)) { put_t(out, msr_net_recv_from(h, max, timeout)); }
TXT_OUT(net_from_host, (T *out)) { put_t(out, msr_net_from_host()); }
MSRN int64_t msrn_lib_net_from_port(void) { return msr_net_from_port(); }
TXT_OUT(net_random, (T *out, int64_t n)) { put_t(out, msr_net_random(n)); }
TXT_OUT(net_mask, (T *out, const T *data, const T *key)) { put_t(out, msr_net_mask(*data, *key)); }
TXT_OUT(net_sha1, (T *out, const T *data)) { put_t(out, msr_net_sha1(*data)); }

/* ---- threads (programs that spawn: built with MSR_THREADS) ----
   A task block: the runtime's task header, the result's kind, whether the
   function failed and its error, then the result and the arguments (laid
   out by the generated code). The thread runs the generated SP<n> code with
   the block in rcx: it calls the function and then msrn_task_done. */
#ifdef MSR_THREADS
typedef void (MSRN *msrn_run_fn)(msr_task *); /* the generated SP<n> */
typedef struct {
    msr_task h;
    int64_t rk; /* the result's kind, -1 for none */
    int64_t failed;
    T err;
#ifndef _WIN32
    msrn_run_fn run; /* h.run is ntask_run, which calls this the Windows x64 way */
#endif
} NTask;
#define NT_RES(k) ((char *)(k) + sizeof(NTask))
/* where the generated code puts the result (native.c, TASK_HEAD) */
#if defined(_WIN32)
_Static_assert(sizeof(NTask) == 64, "native.c's TASK_HEAD");
#elif defined(__APPLE__)
_Static_assert(sizeof(NTask) == 144, "native.c's TASK_HEAD");
#else
_Static_assert(sizeof(NTask) == 120, "native.c's TASK_HEAD");
#endif
#ifndef _WIN32
static void ntask_run(msr_task *t) { ((NTask *)t)->run(t); }
#endif

static void ntask_drop(msr_task *t) {
    NTask *k = (NTask *)t;
    if (k->failed) msr_txt_release(k->err);
    else if (k->rk >= 0 && ek_rc(k->rk)) ev_release(k->rk, NT_RES(k));
}
MSRN void *msrn_task_new(int64_t size, msrn_run_fn run, int64_t rk) {
    NTask *k = (NTask *)msr_task_new((size_t)size);
#ifdef _WIN32
    k->h.run = run;
#else
    k->run = run;
    k->h.run = ntask_run;
#endif
    k->h.drop = ntask_drop;
    k->rk = rk;
    return k;
}
MSRN void msrn_task_start(NTask *k) { msr_task_start(&k->h); }
/* on the task's thread, after the call: a failure moves into the block */
MSRN void msrn_task_done(NTask *k) {
    if (!msrn_failing) return;
    k->err = msrn_err;
    msrn_err = (T){0};
    msrn_failing = 0;
    k->failed = 1;
}
/* t.wait(): the result copied to out (+1), or the task's error made this
   thread's (the generated code then checks for it like after a call) */
MSRN void msrn_task_wait(NTask **t, void *out) {
    NTask *k = *t;
    msr_task_join(&k->h);
    if (k->failed) {
        msrn_err = k->err;
        msr_txt_retain(msrn_err);
        msrn_failing = 1;
        return;
    }
    if (out && k->rk >= 0) {
        memcpy(out, NT_RES(k), (size_t)ek_size(k->rk));
        if (ek_rc(k->rk)) ev_retain(k->rk, out);
    }
}
MSRN int64_t msrn_task_finished(NTask **t) { return msr_task_finished(&(*t)->h) ? 1 : 0; }
MSRN void msrn_task_retain(NTask **t) { msr_task_retain((msr_task **)t); }
MSRN void msrn_task_release(NTask **t) { msr_task_release((msr_task **)t); }

static void msrn_threads_start(void) {
    msrn_tls_new();
    msrn_thread_init();
}
#endif

/* ---- channels (messer_rt.h's msr_chan): each element is stored as its
   kind's own layout, at least a word (numbers keep their full 64-bit
   value, as in a home); the kind tells the drop function how to release
   what's left when the channel goes away. ---- */
static int64_t nchan_esz(int64_t kind) {
    int64_t s = ek_size(kind);
    return s < 8 ? 8 : s;
}
static void nchan_drop(msr_chan *c, void *p) { ev_release(c->kind, p); }
MSRN msr_chan *msrn_chan_new(int64_t kind) {
    msr_chan *c = msr_chan_new(nchan_esz(kind), ek_rc(kind) ? nchan_drop : NULL);
    c->kind = kind;
    return c;
}
MSRN void msrn_chan_send(msr_chan **c, const void *v, int64_t line) { msr_chan_send(*c, v, (int)line); }
MSRN int64_t msrn_chan_recv(msr_chan **c, void *out, int64_t line) { return msr_chan_recv(*c, out, (int)line) ? 1 : 0; }
MSRN void msrn_chan_close(msr_chan **c) { msr_chan_close(*c); }
MSRN void msrn_chan_retain(msr_chan **c) { msr_chan_retain(c); }
MSRN void msrn_chan_release(msr_chan **c) { msr_chan_release(c); }