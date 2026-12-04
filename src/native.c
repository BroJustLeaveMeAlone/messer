/*
 * The native backend (phase 6): a checked module -> NASM x86-64 assembly for
 * the Windows x64 calling convention. NASM assembles it; the result is linked
 * with the runtime (runtime/native_rt.c, prebuilt when the compiler is built).
 *
 * Covered so far: int, float and bool values; txt values (literals, +, +=,
 * comparisons, in, len, indexing, slicing, methods, interpolation, txt(x),
 * for c in s); lists of those and of lists (literals, comprehensions,
 * indexing and element assignment, slices, +, ==, in, append / insert / pop /
 * clear / reverse / sort / sum, for x in xs, var list parameters); structs
 * of those (constructors, fields at any depth, methods with a hidden self,
 * ==, printing, lists of structs; one runtime descriptor per struct); dicts
 * with int, bool or txt keys (one runtime dict for every kind, d.get(k) ?? x);
 * enums and match; optionals (none, if p:, ?., ??), laid out like structs
 * with a tag word in front; errors (T!, raise, try, except: the error waits
 * in a runtime slot and callers test a flag after the call); tuples (laid
 * out like structs; unpacking, enumerate / zip / items); lambdas and
 * function values (a pointer to a counted closure, called with the closure
 * in r10; map / filter / any / all); defer (each way out of a block
 * generates the pending deferred blocks, newest first); interfaces (a
 * pointer to a counted box holding the struct; vtables of the struct's own
 * methods); i8-u64 and f32 (integers held extended to 64 bits and fitted
 * after each operation, f32 as an exactly-f32 double; their own width in
 * lists); raw pointers (alloc / free / p[i], an address held like an int);
 * the standard library (its C functions through msrn_lib_* wrappers);
 * functions (recursion, extern C functions, parameters and results of all
 * these, var parameters: numbers through a word slot written back after the
 * call); if / while / for, break / continue / return, constants, unsafe blocks, and
 * print with format specs. Anything else stops the build with a
 * clear message instead of producing wrong code.
 *
 * txt and list values ("managed") live in memory and are passed by address:
 * a txt is the runtime's {ptr, len, buf}, a list a pointer to a buffer that
 * names its element kind, so one runtime handles every list type. Every txt local owns one reference (assignment: make the new
 * value owned, release the old one, copy); parameters are borrowed; results
 * come back through a hidden first argument. Temporaries are released at the
 * end of their statement, and conditions that make them are decided first,
 * so no jump can skip a release.
 *
 * Code shape (no separate optimizer pass, so the generator itself avoids waste):
 *  - range loops over lists that the body only indexes are versioned: the
 *    lists are checked once, then xs[i] is a load from a pointer that moves
 *    with i (the ordinary loop runs if a check fails)
 *  - each function's most used scalar locals live in callee-saved registers
 *    (rbx, rsi, rdi, r12-r15 for ints and bools; xmm6-xmm15 for floats),
 *    picked by a use count weighted by loop depth; the rest live in stack slots
 *  - an expression leaves its value in rax (int, bool) or xmm0 (float);
 *    operands that are literals or locals are used in place, other
 *    intermediate values go to stack slots, so calls inside expressions are safe
 *  - conditions compile to compare-and-jump, never to a 0/1 value first
 *  - integer overflow, division by zero and bad shifts jump to cold stubs at
 *    the end of the function that call msrn_panic with the same messages the C
 *    backend uses
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "codegen.h"
#include "own.h"
#include "hoist.h"
#include "native.h"

#include <limits.h>

#define N_IREGS 7
#define N_FREGS 10
static const char *IREG[N_IREGS] = {"rbx", "rsi", "rdi", "r12", "r13", "r14", "r15"};
static const char *ARG_I[4] = {"rcx", "rdx", "r8", "r9"};

struct NScope { Block *b; int parent, depth; };
struct NScopeRun { int sc, x, y; };

typedef struct {
    const void *key; /* a Local, or a hidden value (a for loop's end and step) */
    bool isf;
    int mk;   /* a managed value, never in a register: MK_TXT (16 bytes {ptr, int32 len, uint32 back}: the buffer, if any, is at ptr - back) or MK_LIST (an 8-byte buffer pointer) */
    bool ptr; /* a managed parameter: the slot holds the caller's address (borrowed, or var) */
    double weight;
    int reg; /* -1: a stack slot */
    int off; /* the slot: [rbp - off] */
    bool bits; /* own.c's borrowed x = d.get(k): the optional holds a copy of the value without a
                  reference of its own (made on the spot, never released) */
    int first, last; /* live range in statement positions (the scan's order), widened over loops */
    int depth;       /* nesting of the statement that made it: it lives at least to that statement's end */
    const Stmt *dies; /* the statement its live range ends with (its last reader, or a loop it lives through) */
    const void *co;   /* a float made by x = v op y where v dies: it may share v's register */
    int scope;        /* the scan: the innermost scope (see NScope) holding every mention of it */
    bool inl;         /* an inlined function's local: each place it's inlined starts it anew (see g->inl_at) */
    int sc;           /* a counted local of its own: the scope that empties it on the way in and releases it on the way out (0: the function) */
} Home;

struct NCoal {
    Stmt *s;
    const void *x;
    const void *v;
};

/* Managed values: txt, lists and structs (MK_STRUCT + the struct's number).
   They live in memory and are passed by address. */
enum { MK_NONE, MK_TXT, MK_LIST, MK_DICT, MK_FN, MK_BOX, MK_TASK, MK_CHAN, MK_STRUCT };

/* Where a managed value is. Owned temporaries are released at the end of the
   statement unless something takes them over (moved). */
enum { TV_LOCAL, TV_PARAM, TV_STATIC, TV_TEMP };
typedef struct {
    int kind;
    int off;    /* TV_LOCAL, TV_PARAM: the slot */
    int k;      /* TV_STATIC: string index; TV_TEMP: temporary number */
    bool owned; /* TV_TEMP holds a reference of its own (false: a part of one, borrowed) */
    int mk;     /* MK_TXT, MK_LIST, MK_STRUCT + i */
    int disp;   /* TV_PARAM, TV_TEMP: a field at this offset inside the value */
    bool mv;    /* TV_LOCAL: a variable at its last use (own.c), so storing it moves it */
} TV;

typedef struct {
    const char *s;
    int n;
} Bytes;

/* A number passed to a var parameter: the callee gets the address of a word
   slot holding it (temporary w), and the caller copies the slot back to the
   variable after the call. A local's home is copied directly; any other
   place (a field, an element) has its address kept in temporary a and is
   stored at its own width (ek). */
typedef struct {
    const void *key; /* the local, or NULL for a place */
    int a, w, ek;
} VarWB;

/* Loop versioning: in for i in a..b, a list that the body only indexes (it
   isn't resized, replaced or shared there) is checked once before the loop:
   not empty, b within its length, and unshared if the body writes to it.
   Then xs[i] is the address of its first element (kept in a home of its own,
   keyed by this entry) plus i times the element size, with no checks; if a
   check fails, the ordinary loop runs instead. */
typedef struct {
    Stmt *loop;
    Local *list, *var;
    bool written;
} VList;
static Vec(VList *) fast_on; /* the entries of the loops being generated in their fast form */

static VList *fast_of(Expr *e) {
    if (e->kind != EX_INDEX || !fast_on.len) return NULL;
    Expr *o = e->as.index.object, *ix = e->as.index.index;
    if (o->kind != EX_NAME || o->as.name.ref != REF_LOCAL || ix->kind != EX_NAME || ix->as.name.ref != REF_LOCAL) return NULL;
    for (int i = fast_on.len - 1; i >= 0; i--)
        if (fast_on.items[i]->list == o->as.name.local && fast_on.items[i]->var == ix->as.name.local) return fast_on.items[i];
    return NULL;
}

/* A loop whose iterations each get a memory region (the checker found that
   nothing made in an iteration outlives it, and the body allocates): the
   region starts with each iteration, and every way out of the iteration
   releases the body's own managed locals (their homes, keys) and then ends
   it, freeing everything the iteration allocated at once. */
struct NRegion {
    Stmt *loop;
    Vec(const void *) keys;
};

typedef struct {
    Arena *arena;
    const NativeOptions *o;
    StrBuf out;  /* finished functions */
    StrBuf body; /* the function being generated */
    StrBuf cold; /* its panic stubs */
    int label;
    char *why; /* the first thing that can't be compiled */
    Vec(FnDecl *) fns;
    Vec(const char *) externs;
    Vec(const char *) shimmed; /* Linux / macOS: C functions with a wrapper in shim */
    StrBuf shim;               /* their wrappers, in C (NATIVE_C_SHIM lines) */
    Vec(uint64_t) floats;
    Vec(uint64_t) vcs; /* packed constants: both halves the same */
    Vec(uint64_t) vps; /* packed constants with two halves, low then high, two words each */
    /* inlining: the calls whose callee's body goes in their place (chosen by
       the scan), and while one is generated, its function, end label and the
       temporaries' mark when it began, and where a counted result goes */
    Vec(Expr *) inl;
    FnDecl *inl_fn;
    int inl_end, inl_tt;
    TV inl_out;
    int cold_calls; /* scanning a raise's message: its calls stay calls */
    Vec(Bytes) strs;

    /* the current function */
    FnDecl *fn;
    Vec(Home) homes;
    int locals_top; /* bytes below rbp for saved registers and local slots */
    int stk_base;   /* stack text and list areas (own.c): one ends at rbp-(stk_base + Expr.slot) */
    int tmp, tmp_max;
    int stack_args;
    bool unsafe;
    Vec(int) brk;
    Vec(int) cont;
    int ret_label;
    double weight;
    int iscratch, fscratch; /* temporaries held in r10-r11 / xmm2-xmm4 */
    int fn_id;              /* names this function's TT symbol (where txt temporaries start) */
    Vec(bool) tlive;        /* per temporary: holds a reference to release */
    Vec(int) tkind;         /* per temporary: MK_TXT or MK_LIST */
    Vec(int) tsize;         /* per temporary slot: the bytes of the largest kind it ever holds */
    int tt, tt_max;         /* txt temporaries in use / most at once */
    int tstride;            /* bytes per temporary: the largest kind this function uses */
    int out_off;            /* txt-returning function: slot with the caller's result address */
    Expr *out_into;         /* store_call_into / return_call_into: this call writes its result straight into out_tv */
    TV out_tv;
    bool out_used;
    int save_off;           /* slot that keeps rax/xmm0 while txt locals are released */
    Vec(int) tslits;        /* strings that need a static txt {ptr, len, NULL} (label TS<n>) */
    Home extra[4];          /* short-lived homes for values computed ahead (fixed: pointers stay valid) */
    int nextra;
    int pos, sdepth;        /* the scan: statement position (live ranges), nesting of the statement scanned */
    Vec(int) touched;       /* the scan: homes mentioned by the statements being scanned (they live to its end) */
    bool no_share;          /* a deferred block runs at the way out: every local keeps its own register */
    /* scopes: the function's body (0) and, outside loops, each if branch and
       match case. A counted local mentioned only inside one is emptied when
       it begins and released when it's left, instead of on every call. */
    Vec(struct NScope) scopes;
    int scope;              /* the scan: the scope being scanned */
    int scope_off;          /* the scan: inside a loop (or a comprehension), blocks make no scopes */
    bool scopes_off;        /* a deferred block may read any local at the way out: one scope */
    Vec(struct NScopeRun) sruns; /* generating: the scopes entered, innermost last; their way out (x keeps rax / xmm0 first, y releases), once a return or failure needs it */
    Vec(int) inl_at;        /* the scan: pairs (home, scope) for each mention of an inlined function's local */
    Vec(int) sc_isave, sc_fsave; /* per scope: the callee-saved registers (bit per IREG / xmm6+) it saves on the way in and restores on the way out */
    int isave[N_IREGS], fsave[N_FREGS]; /* their slots */
    Block *scope_pre;       /* a match case whose scope began before its names were bound */
    int gsc;                /* generating: the innermost scope the code is in */
    /* x = d.get(k) just stored x's found flag (store_bits): where its two
       ways meet ("jmp L<done>" at flag_jmp, "L<done>:" at flag_done, the
       body's end at flag_end), so an "if x:" right after jumps from each */
    size_t flag_jmp, flag_done, flag_end;
    int flag_off, flag_l;
    Vec(int) tuse;          /* generating: pairs (temporary slot, scope) for each temporary made */
    Vec(int) sentry;        /* generating: pairs (scope, body offset) where each scope's code begins */
    int ret_y;              /* the function's way out after rax / xmm0 are kept */
    bool ret_kept;          /* a scope's way out goes on to ret_y: rax / xmm0 come back from their slot */
    Vec(VarWB) wbs;         /* numbers passed to var parameters, until their call returns */
    Vec(VList *) vls;       /* this function's versioned loops' lists */
    Vec(struct NRegion *) rls;     /* this function's loops with a region per iteration */
    Vec(struct NRegion *) loop_rg; /* per loop being generated: its region, or NULL */
    Vec(int) loop_tt;              /* per loop being generated: the temporaries in use before its body */
    const bool *sink_of;           /* the next pass_args: which arguments go to kept parameters (own.c) */
    bool borrow_args;              /* the next pass_args: the callee changes nothing of the caller's, so places pass by address */
    bool changes_recv;             /* the next pass_args: a method that changes its receiver (arguments are pinned) */
    bool threads;                  /* the program spawns: counts change with lock, the error slot is per thread */
    int nspawn;                    /* spawn sites so far (SP<n>) */
    StrBuf spawns;                 /* the code each spawned thread runs */
    Vec(TV) sinks;                 /* arguments passed owned, to empty right after their call */

    /* x = f() except e: ...  while its statement is generated: the call whose
       failure jumps to the except block (label), and which temporaries hold
       a reference at that moment (they are released before the block runs) */
    Expr *except_call;
    int except_label;
    int except_tt;
    Vec(int) except_live; /* per live temporary: its number and kind */

    /* function values */
    Vec(Expr *) lams; /* lambdas whose code is (or will be) generated as a function */
    Vec(int) fvs;     /* functions (by number) that need a static closure FV<n> */
    Expr *lam;        /* the lambda being generated (its captured values come from r10) */

    /* defer: the blocks registered so far in the enclosing blocks (newest
       last), and where each loop's body started in that list */
    Vec(struct NDefer { Block *body; bool unsafe; }) defers;
    Vec(int) loop_defers;

    /* interfaces: vtables made so far (one per struct and interface) */
    Vec(const void *) vt_keys; /* pairs: the struct's type, the interface */
    StrBuf vts;
    StrBuf kls; /* constant lists (own.c): static buffers in .data, labels KL<n> */
    int nkl;
    Expr *subst;          /* gen_int / gen_flt give subst_op for this node (d[k] = f(d.get(k) ?? x)) */
    const char *subst_op;
    Stmt *cur;            /* the simple statement (x = e, var x = e) being generated, else NULL: floats that die in it can be worked on in place */
    Vec(struct NCoal) coal; /* the scan: x = v op y, x a new float (Home.co if v dies there) */
    /* stack traces (not with --release): the function's frame {up, info,
       line} at [rbp-tr_off], an inlined call's at [rbp-tri_off] (0: none);
       the infos FI<n>: dq name, file */
    int tr_off, tri_off;
    StrBuf fis;
    int nfi;
} N;

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

static void emit(N *g, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_puts(&g->body, "    ");
    size_t at = g->body.len;
    sb_vprintf(&g->body, fmt, ap);
    va_end(ap);
    /* movsd between registers keeps the destination's upper half, so it waits
       for the destination's last value: a chain through xmm0 across a whole
       loop. movapd copies the register and depends on the source only. */
    char *l = g->body.data + at;
    if (!strncmp(l, "movsd xmm", 9)) {
        char *c = strchr(l, ',');
        if (c && !strncmp(c, ", xmm", 5)) {
            char line[64];
            snprintf(line, sizeof line, "movapd%s", l + 5);
            g->body.len = at;
            g->body.data[at] = '\0';
            sb_puts(&g->body, line);
        }
    } else if (!strncmp(l, "cvtsi2sd xmm", 12) || !strncmp(l, "cvtsi2ss xmm", 12)) { /* the same, from an integer */
        char reg[8] = {0}, line[96];
        sscanf(l + 9, "%7[^,]", reg);
        snprintf(line, sizeof line, "xorps %s, %s\n    %s", reg, reg, l);
        g->body.len = at;
        g->body.data[at] = '\0';
        sb_puts(&g->body, line);
    }
    sb_putc(&g->body, '\n');
}

static int new_label(N *g) { return ++g->label; }
static void put_label(N *g, int l) { sb_printf(&g->body, "L%d:\n", l); }
/* A loop's first instruction: on a 16-byte boundary (long NOPs before it, run
   once on the way in), so how fast a loop runs doesn't depend on where the
   code before it happens to end. */
static void put_loop_label(N *g, int l) { sb_printf(&g->body, "align 16\nL%d:\n", l); }

static const char *F(N *g, const char *fmt, ...) {
    StrBuf sb = {0};
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(&sb, fmt, ap);
    va_end(ap);
    char *s = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return s;
}

static void unsupported(N *g, int line, const char *fmt, ...) {
    if (g->why) return;
    StrBuf sb = {0};
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(&sb, fmt, ap);
    va_end(ap);
    const char *path = g->fn && g->fn->mod && g->fn->mod->src ? g->fn->mod->src->path : g->o->source_name;
    sb_printf(&sb, " yet (%s:%d)", path, line);
    g->why = sb.data;
}

static bool checks(N *g) { return g->o->overflow_checks && !g->unsafe; }

/* ------------------------------------------------------------------ */
/* Types and constants                                                 */
/* ------------------------------------------------------------------ */

/* Every integer type is held sign- or zero-extended to 64 bits (u64 as its
   bits); an f32 is held as the double with the same value, rounded to f32
   after each operation (for + - * / that gives exactly f32 arithmetic). */
static bool is_int(const Type *t) { return t && t->kind == TY_INT; }
static bool is_i64(const Type *t) { return t && t->kind == TY_INT && t->bits == 64 && t->is_signed; }
static bool is_u64(const Type *t) { return t && t->kind == TY_INT && t->bits == 64 && !t->is_signed; }
static bool is_narrow(const Type *t) { return t && t->kind == TY_INT && t->bits < 64; } /* results must be fitted */
static bool is_flt(const Type *t) { return t && t->kind == TY_FLOAT; }
static bool is_f32(const Type *t) { return t && t->kind == TY_FLOAT && t->bits == 32; }
static bool is_bool(const Type *t) { return t && t->kind == TY_BOOL; }
static bool is_ptr(const Type *t) { return t && t->kind == TY_PTR; } /* ptr[T] (unsafe): an address, held like an int */
static bool is_intlike(const Type *t) { return is_int(t) || is_bool(t) || is_ptr(t); }
static bool is_scalar(const Type *t) { return is_int(t) || is_flt(t) || is_bool(t) || is_ptr(t); }
static bool is_txt(const Type *t) { return t && (t->kind == TY_TXT || t->kind == TY_ERRVAL); } /* an Error is its message */
static bool is_fnv(const Type *t) { return t && t->kind == TY_FN; } /* a function value: a pointer to a closure */
static bool is_task(const Type *t) { return t && t->kind == TY_TASK; } /* spawn: a pointer to the runtime's task block */
static bool is_iface(const Type *t) { return t && t->kind == TY_INTERFACE; } /* a pointer to a box: a struct and its vtable */
static int elem_kind(const Type *t);
static bool is_chan(const Type *t) { return t && t->kind == TY_CHAN && elem_kind(t->elem) >= 0; } /* a pointer to the runtime's msr_chan */

/* What a function gives back when it succeeds: T for T!, nothing for !. */
static Type *ret_of(const FnDecl *fn) { return fn->ret && fn->ret->kind == TY_RESULT ? fn->ret->elem : fn->ret; }
static bool can_fail(const FnDecl *fn) { return fn->ret && fn->ret->kind == TY_RESULT; }

/* Value kinds, as the runtime numbers list elements (runtime/native_rt.c):
   EK_STRUCT + i is the struct with registry number i (the runtime gets the
   address of its descriptor SD<i> instead). -1: not handled yet. */
enum { EK_INT, EK_FLOAT, EK_BOOL, EK_TXT, EK_LIST, EK_DICT, EK_FN, EK_BOX,
       EK_I8, EK_I16, EK_I32, EK_U8, EK_U16, EK_U32, EK_U64, EK_F32, EK_TASK, EK_CHAN,
       EK_RBOX, /* a boxed field (Field.boxed, decision 154): an NF box of the field's value, NULL for none */
       EK_STRUCT };

/* Structs, enums and optionals live in memory, laid out by the registry
   (per program). A struct: its fields in declaration order, each at a
   multiple of 8 (a bool uses the first byte of its 8). An enum: the variant's
   number in the first 8 bytes, then that variant's fields the same way (the
   variants overlap). An optional T?: 1 or 0 (has a value) in the first 8
   bytes, then the T. All zero is a valid value of each (an empty struct of
   empty fields, the first variant without data, none), which is what
   temporaries start as. A tuple is laid out like a struct whose fields are
   its elements. */
enum { FORM_STRUCT, FORM_ENUM, FORM_OPT, FORM_VARIANT, FORM_TUPLE };
typedef struct {
    Type *t;
    int state; /* 0 being laid out, 1 ok, 2 has a field this backend can't handle */
    int form;  /* FORM_STRUCT, FORM_ENUM, FORM_OPT, FORM_TUPLE */
    int size;
    bool managed; /* holds txt or lists somewhere: copies need retain / release */
    int *off;     /* struct, tuple: per field; optional: off[0] = 8, where the value is */
    int **voff;   /* enum: per variant, per field */
    int nv;       /* enum: variants */
} SInfo;
static Vec(SInfo) sts;
static int rbz_size; /* bytes of RBZ, the zeros a match name of an empty boxed field points at */

static int elem_kind(const Type *t);
static int elem_size(int ek);
static bool ek_rc(int ek);

/* Fields of these types from byte *size on; false if one has a type this
   backend can't handle. */
static bool lay_types(Type **ts, int n, int *off, int *size, bool *managed) {
    for (int f = 0; f < n; f++) {
        int ek = elem_kind(ts[f]); /* a struct inside is laid out first (it can't contain this one) */
        if (ek < 0) return false;
        off[f] = *size;
        *size += ek < EK_TXT || (ek >= EK_I8 && ek <= EK_F32) ? 8 : elem_size(ek);
        *managed |= ek_rc(ek);
    }
    return true;
}

/* A field's kind: a boxed one is a pointer to its box (its own type is laid
   out later, when it's used: it contains the type being laid out). */
static int field_ek(const Field *f) { return f->boxed ? EK_RBOX : elem_kind(f->type); }

static bool lay_fields(FieldList *fl, int *off, int *size, bool *managed) {
    for (int f = 0; f < fl->len; f++) {
        int ek = field_ek(&fl->items[f]); /* a struct inside is laid out first (it can't contain this one) */
        if (ek < 0) return false;
        off[f] = *size;
        *size += ek < EK_TXT || (ek >= EK_I8 && ek <= EK_F32) ? 8 : elem_size(ek);
        *managed |= ek_rc(ek);
    }
    return true;
}

static int struct_id(Type *t) {
    if (!t || (t->kind != TY_STRUCT && t->kind != TY_ENUM && t->kind != TY_OPTIONAL && t->kind != TY_TUPLE)) return -1;
    for (int i = 0; i < sts.len; i++)
        if (sts.items[i].t == t) return sts.items[i].state == 2 ? -1 : i;
    int form = t->kind == TY_STRUCT ? FORM_STRUCT : t->kind == TY_ENUM ? FORM_ENUM : t->kind == TY_TUPLE ? FORM_TUPLE : FORM_OPT;
    SInfo si = {t, 0, form, 0, false, NULL, NULL, 0};
    vec_push(&sts, si);
    int id = sts.len - 1, size = 0, nv = 0;
    int *off = NULL, **voff = NULL;
    bool managed = false, ok = true;
    if (form == FORM_STRUCT) {
        StructDecl *sd = t->decl;
        ok = sd != NULL;
        off = xmalloc(sizeof(int) * (size_t)((sd ? sd->fields.len : 0) + 1));
        if (ok) ok = lay_fields(&sd->fields, off, &size, &managed);
    } else if (form == FORM_TUPLE) {
        off = xmalloc(sizeof(int) * (size_t)(t->nelems + 1));
        ok = lay_types(t->elems, t->nelems, off, &size, &managed);
    } else if (form == FORM_ENUM) {
        EnumDecl *ed = t->enum_decl;
        nv = ed->variants.len;
        voff = xmalloc(sizeof(int *) * (size_t)(nv + 1));
        size = 8;
        for (int v = 0; v < nv; v++) {
            FieldList *fl = &ed->variants.items[v].fields;
            voff[v] = xmalloc(sizeof(int) * (size_t)(fl->len + 1));
            int s = 8;
            if (ok) ok = lay_fields(fl, voff[v], &s, &managed);
            if (s > size) size = s;
        }
    } else {
        off = xmalloc(sizeof(int) * 2);
        off[0] = 8;
        int ek = elem_kind(t->elem);
        if (ek < 0) ok = false;
        else {
            size = 8 + (ek < EK_TXT || (ek >= EK_I8 && ek <= EK_F32) ? 8 : elem_size(ek));
            managed = ek_rc(ek);
        }
    }
    SInfo *s = &sts.items[id];
    s->state = ok ? 1 : 2;
    s->size = size ? size : 8;
    s->managed = managed;
    s->off = off;
    s->voff = voff;
    s->nv = nv;
    return ok ? id : -1;
}

static bool is_struct(const Type *t) { return t && t->kind == TY_STRUCT && struct_id((Type *)t) >= 0; }
static bool is_agg(const Type *t) { return struct_id((Type *)t) >= 0; } /* a struct, enum or optional */
static bool is_opt(const Type *t) { return t && t->kind == TY_OPTIONAL && struct_id((Type *)t) >= 0; }
static bool is_enum(const Type *t) { return t && t->kind == TY_ENUM && struct_id((Type *)t) >= 0; }
static bool is_tuple(const Type *t) { return t && t->kind == TY_TUPLE && struct_id((Type *)t) >= 0; }
static int mk_form(int mk);
static SInfo *sinfo(const Type *t) { return &sts.items[struct_id((Type *)t)]; }
static int field_off(const Type *t, int field) { return sinfo(t)->off[field]; }

static int elem_kind(const Type *t) {
    if (is_int(t)) {
        if (t->bits == 64) return t->is_signed ? EK_INT : EK_U64;
        int w = t->bits == 8 ? 0 : t->bits == 16 ? 1 : 2;
        return (t->is_signed ? EK_I8 : EK_U8) + w;
    }
    if (is_flt(t)) return t->bits == 32 ? EK_F32 : EK_FLOAT;
    if (is_bool(t)) return EK_BOOL;
    if (is_txt(t)) return EK_TXT;
    if (is_fnv(t)) return EK_FN;
    if (is_iface(t)) return EK_BOX;
    if (is_task(t)) return EK_TASK;
    if (is_chan(t)) return EK_CHAN;
    if (t && t->kind == TY_LIST && elem_kind(t->elem) >= 0) return EK_LIST;
    if (t && t->kind == TY_DICT && (is_i64(t->key) || is_bool(t->key) || is_txt(t->key)) && elem_kind(t->elem) >= 0) return EK_DICT;
    if (t && (t->kind == TY_STRUCT || t->kind == TY_ENUM || t->kind == TY_OPTIONAL || t->kind == TY_TUPLE)) {
        int id = struct_id((Type *)t);
        return id < 0 ? -1 : EK_STRUCT + id;
    }
    return -1;
}
static int elem_size(int ek) {
    if (ek >= EK_STRUCT) return sts.items[ek - EK_STRUCT].size;
    switch (ek) {
    case EK_BOOL: case EK_I8: case EK_U8: return 1;
    case EK_I16: case EK_U16: return 2;
    case EK_I32: case EK_U32: case EK_F32: return 4;
    case EK_TXT: return 16;
    default: return 8;
    }
}
static bool ek_flt(int ek) { return ek == EK_FLOAT || ek == EK_F32; }
static bool is_list(const Type *t) { return t && t->kind == TY_LIST && elem_kind(t->elem) >= 0; }
static bool is_dict(const Type *t) { return t && t->kind == TY_DICT && elem_kind(t) == EK_DICT; }

/* Managed kinds: MK_STRUCT + i for struct i. */
static int ek_mk(int ek) {
    return ek == EK_TXT    ? MK_TXT
           : ek == EK_LIST ? MK_LIST
           : ek == EK_DICT ? MK_DICT
           : ek == EK_FN   ? MK_FN
           : ek == EK_BOX || ek == EK_RBOX ? MK_BOX /* a counted NF pointer either way */
           : ek == EK_TASK ? MK_TASK
           : ek == EK_CHAN ? MK_CHAN
           : ek >= EK_STRUCT ? MK_STRUCT + (ek - EK_STRUCT)
                             : MK_NONE;
}
static int mkind(const Type *t) {
    if (is_txt(t)) return MK_TXT;
    if (is_list(t)) return MK_LIST;
    if (is_dict(t)) return MK_DICT;
    if (is_fnv(t)) return MK_FN;
    if (is_iface(t)) return MK_BOX;
    if (is_task(t)) return MK_TASK;
    if (is_chan(t)) return MK_CHAN;
    if (is_agg(t)) return MK_STRUCT + struct_id((Type *)t);
    return MK_NONE;
}
static int mk_form(int mk) { return mk >= MK_STRUCT ? sts.items[mk - MK_STRUCT].form : -1; }
static int mk_size(int mk) { return mk == MK_TXT ? 16 : mk < MK_STRUCT ? 8 : sts.items[mk - MK_STRUCT].size; }
static bool mk_rc(int mk) { return (mk > MK_NONE && mk < MK_STRUCT) || (mk >= MK_STRUCT && sts.items[mk - MK_STRUCT].managed); }
static bool ek_rc(int ek) { return mk_rc(ek_mk(ek)); }
static bool is_value(const Type *t) { return is_scalar(t) || mkind(t); } /* what this backend handles */
static bool is_mem(const char *op) { return op && op[0] == 'q'; }

static int float_index(N *g, double v) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    for (int i = 0; i < g->floats.len; i++)
        if (g->floats.items[i] == bits) return i;
    vec_push(&g->floats, bits);
    return g->floats.len - 1;
}
static const char *fconst(N *g, double v) { return F(g, "qword [rel F%d]", float_index(g, v)); }

static int str_index(N *g, const char *s, int n) {
    for (int i = 0; i < g->strs.len; i++)
        if (g->strs.items[i].n == n && memcmp(g->strs.items[i].s, s, (size_t)n) == 0) return i;
    Bytes b = {s, n};
    vec_push(&g->strs, b);
    return g->strs.len - 1;
}

static void need_extern(N *g, const char *name) {
    for (int i = 0; i < g->externs.len; i++)
        if (!strcmp(g->externs.items[i], name)) return;
    vec_push(&g->externs, name);
}

/* A C type for a scalar Messer type, as a wrapper declares it. */
static const char *shim_ctype(N *g, const Type *t) {
    if (!t || t->kind == TY_VOID) return "void";
    if (t->kind == TY_BOOL) return "_Bool";
    if (t->kind == TY_PTR) return "void *";
    if (t->kind == TY_FLOAT) return t->bits == 32 ? "float" : "double";
    return F(g, "%sint%d_t", t->is_signed ? "" : "u", t->bits ? t->bits : 64);
}

/* Linux / macOS: the symbol to call for the C function c (an extern fn of
   these parameter types): msrx_<c>, a wrapper that takes the Windows x64
   convention, like all of the generated code, and calls c the system's way
   (written once per C function, as C, for main.c to compile). */
static const char *c_shim(N *g, const char *c, Type **types, int n, const Type *ret) {
    const char *w = F(g, "msrx_%s", c);
    for (int i = 0; i < g->shimmed.len; i++)
        if (!strcmp(g->shimmed.items[i], c)) return w;
    vec_push(&g->shimmed, c);
    StrBuf ps = {0}, as = {0};
    for (int i = 0; i < n; i++) {
        sb_printf(&ps, "%s%s a%d", i ? ", " : "", shim_ctype(g, types[i]), i);
        sb_printf(&as, "%sa%d", i ? ", " : "", i);
    }
    const char *rt = shim_ctype(g, ret);
    const char *params = n ? sb_cstr(&ps) : "void";
    sb_printf(&g->shim, NATIVE_C_SHIM "%s %s(%s);\n", rt, c, params);
    sb_printf(&g->shim, NATIVE_C_SHIM "__attribute__((ms_abi)) %s %s(%s) { %s%s(%s); }\n", rt, w, params,
              strcmp(rt, "void") ? "return " : "", c, n ? sb_cstr(&as) : "");
    sb_free(&ps);
    sb_free(&as);
    return w;
}

/* A name that stands for a constant computed at compile time -> its value. */
static Expr *folded(Expr *e) {
    while (e->kind == EX_NAME && e->as.name.ref == REF_CONST && e->as.name.cnst->folded) e = e->as.name.cnst->folded;
    return e;
}

static bool lit_int(Expr *e, int64_t *v) {
    if (!is_intlike(e->type)) return false;
    Expr *x = folded(e);
    if (x->kind == EX_INT) {
        *v = (int64_t)x->as.int_lit.value;
        return true;
    }
    if (x->kind == EX_BOOL) {
        *v = x->as.bool_lit;
        return true;
    }
    if (x->kind == EX_UNARY && x->as.unary.op == TOK_MINUS && x->as.unary.operand->kind == EX_INT) {
        *v = (int64_t)(0 - x->as.unary.operand->as.int_lit.value);
        return true;
    }
    return false;
}

static bool lit_flt(Expr *e, double *v) {
    if (!is_flt(e->type)) return false;
    Expr *x = folded(e);
    bool neg = false;
    if (x->kind == EX_UNARY && x->as.unary.op == TOK_MINUS) {
        neg = true;
        x = x->as.unary.operand;
    }
    if (x->kind == EX_FLOAT) *v = x->as.float_lit.value;
    else if (x->kind == EX_INT) *v = (double)x->as.int_lit.value;
    else return false;
    if (neg) *v = -*v;
    if (is_f32(e->type)) *v = (double)(float)*v;
    return true;
}

static bool fits32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

static bool f64t(const Type *t) { return is_flt(t) && !is_f32(t); }

/* ------------------------------------------------------------------ */
/* Where values live                                                   */
/* ------------------------------------------------------------------ */

static Home *home_of(N *g, const void *key) {
    for (int i = 0; i < g->homes.len; i++)
        if (g->homes.items[i].key == key) return &g->homes.items[i];
    for (int i = 0; i < g->nextra; i++)
        if (g->extra[i].key == key) return &g->extra[i];
    return NULL;
}

static void add_home(N *g, const void *key, Type *t) {
    if (!is_value(t) || home_of(g, key)) return;
    Home h = {key, is_flt(t), mkind(t), false, 0, -1, 0, false, 0, 0, 0, NULL, NULL, 0, false, 0};
    h.first = h.last = g->pos;
    h.depth = g->sdepth;
    h.scope = g->scope;
    h.inl = g->inl_fn != NULL;
    vec_push(&g->homes, h);
    if (h.inl) {
        vec_push(&g->inl_at, g->homes.len - 1);
        vec_push(&g->inl_at, g->scope);
    }
}

/* The innermost scope holding both. */
static int scope_meet(N *g, int a, int b) {
    while (g->scopes.items[a].depth > g->scopes.items[b].depth) a = g->scopes.items[a].parent;
    while (g->scopes.items[b].depth > g->scopes.items[a].depth) b = g->scopes.items[b].parent;
    while (a != b) {
        a = g->scopes.items[a].parent;
        b = g->scopes.items[b].parent;
    }
    return a;
}

static void use(N *g, const void *key, double times) {
    Home *h = home_of(g, key);
    if (!h) return;
    if (h >= g->homes.items && h < g->homes.items + g->homes.len && g->scope < g->scopes.len) {
        h->scope = scope_meet(g, h->scope, g->scope);
        if (h->inl && g->inl_fn) {
            vec_push(&g->inl_at, (int)(h - g->homes.items));
            vec_push(&g->inl_at, g->scope);
        }
    }
    h->weight += g->weight * times;
    if (g->pos < h->first) h->first = g->pos;
    if (g->pos > h->last) h->last = g->pos;
    if (h >= g->homes.items && h < g->homes.items + g->homes.len) vec_push(&g->touched, (int)(h - g->homes.items));
}

/* for i in a..n with n a local that never changes, of i's type: the loop
   compares with n's own home instead of a copy of it */
static Local *hi_local(Stmt *s) {
    Expr *h = s->as.for_.hi;
    if (s->as.for_.iter_kind != FOR_RANGE || h->kind != EX_NAME || h->as.name.ref != REF_LOCAL) return NULL;
    Local *l = h->as.name.local;
    return l && !l->is_var && l->type == s->as.for_.local->type ? l : NULL;
}

static const char *home_op(N *g, Home *h) {
    if (h->reg >= 0) return h->isf ? F(g, "xmm%d", 6 + h->reg) : IREG[h->reg];
    return F(g, "qword [rbp-%d]", h->off);
}

/* ---- struct fields ---- */

/* t[0]: an element of a tuple, always at a constant position */
static bool is_tuple_part(Expr *e) {
    return e->kind == EX_INDEX && is_tuple(e->as.index.object->type) && e->as.index.index->kind == EX_INT;
}

/* A struct field, or a tuple element (laid out the same way). */
static bool is_field(Expr *e) {
    return (e->kind == EX_FIELD && !e->as.field.variant_of && is_struct(e->as.field.object->type)) ||
           (e->kind == EX_NAME && e->as.name.ref == REF_FIELD) || is_tuple_part(e);
}

/* A field chain a.b.c (or a field of self named alone): the expression it
   starts from, with the fields' total offset in *disp. Anything else: e. */
static Expr *field_root(N *g, Expr *e, int *disp) {
    *disp = 0;
    for (;;) {
        if (e->kind == EX_FIELD && !e->as.field.variant_of && is_struct(e->as.field.object->type)) {
            *disp += field_off(e->as.field.object->type, e->as.field.field);
            e = e->as.field.object;
        } else if (is_tuple_part(e)) {
            *disp += field_off(e->as.index.object->type, (int)e->as.index.index->as.int_lit.value);
            e = e->as.index.object;
        } else {
            break;
        }
    }
    if (e->kind == EX_NAME && e->as.name.ref == REF_FIELD) *disp += field_off(g->fn->owner->type, e->as.name.field);
    return e;
}

/* The home of a local, or of self (a method's hidden first parameter, keyed
   by the method itself). */
static Home *root_home(N *g, Expr *r) {
    if (r->kind != EX_NAME) return NULL;
    if (r->as.name.ref == REF_LOCAL) return home_of(g, r->as.name.local);
    if (r->as.name.ref == REF_SELF || r->as.name.ref == REF_FIELD) return home_of(g, g->fn);
    return NULL;
}

/* A field of a struct local (not a parameter): its fixed slot [rbp - off], or 0. */
static int local_field_off(N *g, Expr *e) {
    if (!is_field(e)) return 0;
    int disp;
    Home *h = root_home(g, field_root(g, e, &disp));
    if (!h || h->ptr || h->mk < MK_STRUCT) return 0;
    return h->off - disp;
}

/* An int or float field of a struct local: its slot as an operand. */
static const char *local_field_op(N *g, Expr *e) {
    int off = local_field_off(g, e);
    return off ? F(g, "qword [rbp-%d]", off) : NULL;
}

static VList *fast_place(N *g, Expr *e, int *disp);

/* An 8-byte xs[i] (or field of one) in a versioned loop whose element
   address is in a register: an operand, with nothing to emit. */
static const char *fast_op(N *g, Expr *e) {
    int d;
    VList *v = fast_on.len ? fast_place(g, e, &d) : NULL;
    if (!v || home_of(g, v)->reg < 0) return NULL;
    const char *r = home_op(g, home_of(g, v));
    return d ? F(g, "qword [%s+%d]", r, d) : F(g, "qword [%s]", r);
}

static int push_tmp(N *g) {
    if (++g->tmp > g->tmp_max) g->tmp_max = g->tmp;
    return g->tmp;
}
static const char *tmp_op(N *g, int t) { return F(g, "qword [rbp-%d]", g->locals_top + 8 * t); }

/* An int or bool operand usable in place: a literal or a local. With alu,
   literals must fit an instruction's 32-bit immediate. */
static const char *iop(N *g, Expr *e, bool alu) {
    int64_t v;
    if (lit_int(e, &v)) {
        if (alu && !fits32(v)) return NULL;
        return F(g, "%lld", (long long)v);
    }
    if (is_intlike(e->type) && e->kind == EX_NAME && e->as.name.ref == REF_LOCAL) {
        Home *h = home_of(g, e->as.name.local);
        if (h) return home_op(g, h);
    }
    if (is_i64(e->type) || is_u64(e->type)) { /* narrower fields: load_ek */
        const char *f = fast_op(g, e);
        return f ? f : local_field_op(g, e);
    }
    return NULL;
}

static bool is_imm(const char *op) { return op && (op[0] == '-' || (op[0] >= '0' && op[0] <= '9')); }

static const char *fop(N *g, Expr *e) {
    double v;
    if (lit_flt(e, &v)) return fconst(g, v);
    if (is_flt(e->type) && e->kind == EX_NAME && e->as.name.ref == REF_LOCAL) {
        Home *h = home_of(g, e->as.name.local);
        if (h) return home_op(g, h);
    }
    if (is_flt(e->type) && !is_f32(e->type)) {
        const char *f = fast_op(g, e);
        return f ? f : local_field_op(g, e);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Managed values (txt, lists) in memory                               */
/* ------------------------------------------------------------------ */

static int static_txt(N *g, const char *s, int n) {
    int k = str_index(g, s, n);
    for (int i = 0; i < g->tslits.len; i++)
        if (g->tslits.items[i] == k) return k;
    vec_push(&g->tslits, k);
    return k;
}

static TV txt_lit(N *g, const char *s, int n) {
    TV v = {TV_STATIC, 0, static_txt(g, s, n), false, MK_TXT, 0, false};
    return v;
}

/* Count changes on the count at [rax]. In a program that spawns they are
   atomic ("lock") only while another thread runs (msr_mt, the runtime's
   count of running threads, isn't 0): a thread that is the only one changes
   counts like any program. Labels .ia<id> / .da<id> are local to the stub. */
static void txt_inc(StrBuf *a, bool threads, int id) {
    if (!threads) {
        sb_puts(a, "    inc qword [rax]\n");
        return;
    }
    sb_printf(a, "    cmp dword [rel msr_mt], 0\n    jne .ia%d\n    inc qword [rax]\n    jmp .ib%d\n.ia%d:\n    lock inc qword [rax]\n.ib%d:\n", id,
              id, id, id);
}
/* One reference fewer, the count known not to be 1: falls through, or (when
   another thread let go meanwhile, making ours the last) goes to last with
   the count back at 1. */
static void txt_dec(StrBuf *a, bool threads, int id, const char *last, int last_id) {
    if (!threads) {
        sb_puts(a, "    dec qword [rax]\n");
        return;
    }
    sb_printf(a, "    cmp dword [rel msr_mt], 0\n    jne .da%d\n    dec qword [rax]\n    jmp .db%d\n.da%d:\n    lock dec qword [rax]\n"
                 "    jnz .db%d\n    mov qword [rax], 1\n    jmp %s",
              id, id, id, id, last);
    if (last_id >= 0) sb_printf(a, "%d", last_id);
    sb_printf(a, "\n.db%d:\n", id);
}

/* One counted field at [rbx+off] (kind k): retained or released. Labels are
   local to the stub (.f<n>). */
static void stub_field(StrBuf *a, int k, int off, bool retain, int *lbl, bool threads, int box_id) {
    int l = (*lbl)++;
    if (k == EK_FN || k == EK_BOX || k == EK_RBOX) { /* an NF box or closure: its count is its first word (-1: static) */
        sb_printf(a, "    mov rax, qword [rbx+%d]\n    test rax, rax\n    jz .f%d\n", off, l);
        if (retain) {
            sb_printf(a, "    cmp qword [rax], 0\n    jl .f%d\n", l);
            txt_inc(a, threads, l);
            sb_printf(a, ".f%d:\n", l);
            return;
        }
        sb_printf(a, "    cmp qword [rax], 1\n    je .g%d\n    jl .f%d\n", l, l);
        txt_dec(a, threads, l, ".g", l);
        sb_printf(a, "    jmp .f%d\n.g%d:\n", l, l);
        if (k == EK_RBOX && box_id >= 0) { /* the last reference to a boxed field: its value released by its own stub, then the box freed */
            /* through the runtime, which lets a chain of boxes go in a loop (no recursion) */
            if (sts.items[box_id].managed) sb_printf(a, "    mov rcx, rax\n    lea rdx, [rel SX%d]\n    call msrn_rbox_last\n.f%d:\n", box_id, l);
            else sb_printf(a, "    mov rcx, rax\n    call msrn_rbox_free\n.f%d:\n", l);
        } else {
            sb_printf(a, "    lea rcx, [rbx+%d]\n    call msrn_fn_release\n.f%d:\n", off, l);
        }
        return;
    }
    if (k == EK_TXT || k == EK_LIST) {
        if (k == EK_TXT) /* a txt's count is in its buffer, at ptr - back */
            sb_printf(a, "    mov eax, dword [rbx+%d]\n    test eax, eax\n    jz .f%d\n    neg rax\n    add rax, qword [rbx+%d]\n", off + 12, l, off);
        else
            sb_printf(a, "    mov rax, qword [rbx+%d]\n    test rax, rax\n    jz .f%d\n", off, l);
        if (retain) {
            txt_inc(a, threads, l);
            sb_printf(a, ".f%d:\n", l);
        } else {
            sb_printf(a, "    cmp qword [rax], 1\n    je .g%d\n", l);
            txt_dec(a, threads, l, ".g", l);
            sb_printf(a, "    jmp .f%d\n.g%d:\n", l, l);
            sb_printf(a, "    lea rcx, [rbx+%d]\n    call %s\n.f%d:\n", off, k == EK_TXT ? "msrn_txt_release" : "msrn_list_release", l);
        }
        return;
    }
    const char *fn;
    if (k >= EK_STRUCT) fn = NULL;
    else if (k == EK_DICT) fn = retain ? "msrn_dict_retain" : "msrn_dict_release";
    else if (k == EK_TASK) fn = retain ? "msrn_task_retain" : "msrn_task_release";
    else if (k == EK_CHAN) fn = retain ? "msrn_chan_retain" : "msrn_chan_release";
    else fn = retain ? "msrn_fn_retain" : "msrn_fn_release"; /* EK_FN, EK_BOX */
    sb_printf(a, "    lea rcx, [rbx+%d]\n", off);
    if (fn) sb_printf(a, "    call %s\n", fn);
    else sb_printf(a, "    call S%c%d\n", retain ? 'R' : 'X', k - EK_STRUCT);
}

static unsigned long long enum_rc_mask(SInfo *si);
/* SR<i> / SX<i>: retain / release the struct, tuple, enum or optional i at rcx. */
static void stub_rc(N *g, StrBuf *a, int i, bool retain) {
    SInfo *si = &sts.items[i];
    int lbl = 0;
    sb_printf(a, "\nS%c%d:\n", retain ? 'R' : 'X', i);
    /* nothing counted in this variant (an empty optional, a plain enum
       variant): return before setting up a frame */
    if (si->form == FORM_OPT) {
        sb_puts(a, "    cmp qword [rcx], 0\n    jne .go\n    ret\n.go:\n");
    } else if (enum_rc_mask(si)) {
        sb_printf(a, "    mov rax, qword [rcx]\n    mov rdx, 0x%llx\n    bt rdx, rax\n    jc .go\n    ret\n.go:\n", enum_rc_mask(si));
    }
    sb_puts(a, "    push rbx\n    sub rsp, 32\n    mov rbx, rcx\n");
    if (si->form == FORM_STRUCT || si->form == FORM_TUPLE) {
        int nf = si->form == FORM_STRUCT ? ((StructDecl *)si->t->decl)->fields.len : si->t->nelems;
        for (int f = 0; f < nf; f++) {
            int k = si->form == FORM_STRUCT ? field_ek(&((StructDecl *)si->t->decl)->fields.items[f]) : elem_kind(si->t->elems[f]);
            int bid = si->form == FORM_STRUCT && ((StructDecl *)si->t->decl)->fields.items[f].boxed ? struct_id(((StructDecl *)si->t->decl)->fields.items[f].type) : -1;
            if (ek_rc(k)) stub_field(a, k, si->off[f], retain, &lbl, g->threads, bid);
        }
    } else if (si->form == FORM_OPT) {
        int k = elem_kind(si->t->elem);
        if (ek_rc(k)) {
            sb_puts(a, "    cmp qword [rbx], 0\n    je .done\n");
            stub_field(a, k, 8, retain, &lbl, g->threads, -1);
        }
    } else if (si->form == FORM_ENUM) {
        EnumDecl *ed = si->t->enum_decl;
        sb_puts(a, "    mov rax, qword [rbx]\n");
        for (int v = 0; v < si->nv; v++) {
            FieldList *fl = &ed->variants.items[v].fields;
            bool any = false;
            for (int f = 0; f < fl->len; f++) any |= ek_rc(field_ek(&fl->items[f]));
            if (!any) continue;
            sb_printf(a, "    cmp rax, %d\n    jne .v%d\n", v, v);
            for (int f = 0; f < fl->len; f++) {
                int k = field_ek(&fl->items[f]);
                if (ek_rc(k)) stub_field(a, k, si->voff[v][f], retain, &lbl, g->threads, fl->items[f].boxed ? struct_id(fl->items[f].type) : -1);
            }
            sb_printf(a, "    jmp .done\n.v%d:\n    mov rax, qword [rbx]\n", v);
        }
    }
    sb_puts(a, ".done:\n    add rsp, 32\n    pop rbx\n    ret\n");
}
static const char *release_name(N *g, int mk) {
    if (mk >= MK_STRUCT) return F(g, "SX%d", mk - MK_STRUCT);
    return mk == MK_LIST ? "msrn_list_release" : mk == MK_DICT ? "msrn_dict_release" : (mk == MK_FN || mk == MK_BOX) ? "msrn_fn_release" : mk == MK_TASK ? "msrn_task_release" : mk == MK_CHAN ? "msrn_chan_release" : "msrn_txt_release";
}

/* Retaining and releasing a managed value whose address is in rcx. Structs
   go through two small stubs per struct (SR<i> / SX<i>) that hand the
   runtime the struct's descriptor; structs of plain numbers need neither. */
/* In a program that spawns, counts change atomically while another thread
   runs: "lock inc", and a release that isn't the last ("lock dec") may find
   that another thread let go meanwhile, making ours the last: then the count
   goes back to 1 and the runtime frees it as usual. */
/* The count at [rax] one up; atomically only while another thread runs
   (the atomic form out of line). */
static void emit_inc(N *g) {
    if (!g->threads) {
        emit(g, "inc qword [rax]");
        return;
    }
    int c = new_label(g), back = new_label(g);
    emit(g, "cmp dword [rel msr_mt], 0");
    emit(g, "jne L%d", c);
    emit(g, "inc qword [rax]");
    put_label(g, back);
    sb_printf(&g->cold, "L%d:\n    lock inc qword [rax]\n    jmp L%d\n", c, back);
}
static void dec_or_last(N *g, int last) {
    if (!g->threads) {
        emit(g, "dec qword [rax]");
        return;
    }
    int c = new_label(g), back = new_label(g);
    emit(g, "cmp dword [rel msr_mt], 0");
    emit(g, "jne L%d", c);
    emit(g, "dec qword [rax]");
    put_label(g, back);
    sb_printf(&g->cold, "L%d:\n    lock dec qword [rax]\n    jnz L%d\n    mov qword [rax], 1\n    jmp L%d\n", c, back, last);
}
/* The instructions that put the address of this thread's error slot
   {failing, pad, err} in reg64 (threads only), touching nothing else:
   Windows: the thread-local slot msrn_tls_slot, in the thread's TEB at
   gs:[0x1480 + 8 * slot]. Linux: the thread-local variable msrn_eb, at the
   same offset (msrn_eb_off) from the thread pointer at fs:0 in every
   thread. macOS: the pthread key msrn_tls_slot, whose values sit at
   gs:[8 * key]. */
static const char *err_slot_asm(NativeTarget t, const char *reg32, const char *reg64) {
    static char buf[160];
    if (t == NT_LINUX)
        snprintf(buf, sizeof buf, "mov %s, qword [rel msrn_eb_off]\n    add %s, qword [abs fs:0]", reg64, reg64);
    else
        snprintf(buf, sizeof buf, "mov %s, dword [rel msrn_tls_slot]\n    mov %s, qword [gs:%s*8%s]", reg32, reg64, reg64,
                 t == NT_MACOS ? "" : "+0x1480");
    return buf;
}
static void err_slot(N *g, const char *reg32, const char *reg64) { emit(g, "%s", err_slot_asm(g->o->target, reg32, reg64)); }
/* flags = msrn_failing compared with 0 (clobbers r11 when threaded) */
static void cmp_failing(N *g) {
    if (!g->threads) {
        emit(g, "cmp byte [rel msrn_failing], 0");
        return;
    }
    err_slot(g, "r11d", "r11");
    emit(g, "cmp byte [r11], 0");
}

/* An enum's variants that hold counted data, as a bit mask (0: all of them,
   or too many variants). */
static unsigned long long enum_rc_mask(SInfo *si) {
    if (si->form != FORM_ENUM || si->nv > 64) return 0;
    EnumDecl *ed = si->t->enum_decl;
    unsigned long long mask = 0;
    for (int v = 0; v < si->nv; v++) {
        FieldList *fl = &ed->variants.items[v].fields;
        for (int f = 0; f < fl->len; f++)
            if (ek_rc(field_ek(&fl->items[f]))) mask |= 1ull << v;
    }
    return mask == (si->nv == 64 ? ~0ull : (1ull << si->nv) - 1) ? 0 : mask;
}
/* Structs, enums and optionals at rcx go through their stub; an enum value
   of a variant with nothing counted (or an empty optional) skips the call. */
static void call_stub(N *g, int mk, bool retain) {
    SInfo *si = &sts.items[mk - MK_STRUCT];
    unsigned long long mask = enum_rc_mask(si);
    int l = -1;
    if (mask) {
        l = new_label(g);
        emit(g, "mov rax, qword [rcx]");
        if (mask <= 0x7fffffff) emit(g, "mov edx, %llu", mask);
        else emit(g, "mov rdx, 0x%llx", mask);
        emit(g, "bt rdx, rax");
        emit(g, "jnc L%d", l);
    } else if (si->form == FORM_OPT) {
        l = new_label(g);
        emit(g, "cmp qword [rcx], 0");
        emit(g, "je L%d", l);
    }
    emit(g, "call S%c%d", retain ? 'R' : 'X', mk - MK_STRUCT);
    if (l >= 0) put_label(g, l);
}

/* rax = the address of the count of the list or txt at rcx; to L<none> when
   it has none (an empty list, a literal or stack text). Only rax changes. */
static void load_rc_ptr(N *g, int mk, int none) {
    if (mk == MK_TXT) { /* the buffer is at ptr - back (back 0: no buffer) */
        emit(g, "mov eax, dword [rcx+12]");
        emit(g, "test eax, eax");
        emit(g, "jz L%d", none);
        emit(g, "neg rax");
        emit(g, "add rax, qword [rcx]");
        return;
    }
    emit(g, "mov rax, qword [rcx]");
    emit(g, "test rax, rax");
    emit(g, "jz L%d", none);
}

static void call_retain(N *g, int mk) {
    if (!mk_rc(mk)) return;
    if (mk == MK_LIST || mk == MK_TXT) { /* inline: one more reference (clobbers rax, like a call); a txt's count is in its buffer */
        int l = new_label(g);
        load_rc_ptr(g, mk, l);
        emit_inc(g);
        put_label(g, l);
        return;
    }
    if (mk == MK_FN || mk == MK_BOX) { /* inline: a closure or box counts in its first word (-1: static, never counted) */
        int l = new_label(g);
        load_rc_ptr(g, MK_LIST, l);
        emit(g, "cmp qword [rax], 0");
        emit(g, "jl L%d", l);
        emit_inc(g);
        put_label(g, l);
        return;
    }
    if (mk >= MK_STRUCT) call_stub(g, mk, true);
    else emit(g, "call %s", mk == MK_LIST ? "msrn_list_retain" : mk == MK_DICT ? "msrn_dict_retain" : (mk == MK_FN || mk == MK_BOX) ? "msrn_fn_retain" : mk == MK_TASK ? "msrn_task_retain" : mk == MK_CHAN ? "msrn_chan_retain" : "msrn_txt_retain");
}
static void call_release(N *g, int mk) {
    if (!mk_rc(mk)) return;
    if (mk == MK_LIST || mk == MK_TXT) { /* inline unless it's the last reference: then the runtime frees it */
        int l = new_label(g), last = new_label(g);
        load_rc_ptr(g, mk, l);
        emit(g, "cmp qword [rax], 1");
        emit(g, "je L%d", last);
        dec_or_last(g, last);
        put_label(g, l);
        sb_printf(&g->cold, "L%d:\n    call %s\n    jmp L%d\n", last, release_name(g, mk), l);
        return;
    }
    if (mk == MK_FN || mk == MK_BOX) { /* inline unless it's the last reference (or static: -1) */
        int l = new_label(g), last = new_label(g);
        load_rc_ptr(g, MK_LIST, l);
        emit(g, "cmp qword [rax], 1");
        emit(g, "je L%d", last);
        emit(g, "jl L%d", l);
        dec_or_last(g, last);
        put_label(g, l);
        sb_printf(&g->cold, "L%d:\n    call msrn_fn_release\n    jmp L%d\n", last, l);
        return;
    }
    if (mk >= MK_STRUCT) call_stub(g, mk, false);
    else emit(g, "call %s", release_name(g, mk));
}


/* Put a value kind where the runtime expects one (an element kind number, or
   a struct's descriptor address). */
static void kind_to(N *g, const char *reg64, int ek) {
    if (ek >= EK_STRUCT) emit(g, "lea %s, [rel SD%d]", reg64, ek - EK_STRUCT);
    else emit(g, "mov %s, %d", reg64, ek);
}

/* rax = the address of a new last element of the list whose variable's
   address is in rcx (for put_elem to fill). Inline when the list is unshared
   and has room ({rc, len, cap, kind} then the elements); otherwise
   msrn_list_push, which grows it, copies a shared one or makes a new one. */
static int elem_size(int ek);
static void push_slot(N *g, int ek) {
    int slow = new_label(g), done = new_label(g), sz = elem_size(ek);
    emit(g, "mov rax, qword [rcx]");
    emit(g, "test rax, rax");
    emit(g, "jz L%d", slow);
    emit(g, "cmp qword [rax], 1");
    emit(g, "jne L%d", slow);
    emit(g, "mov rdx, qword [rax+8]");
    emit(g, "cmp rdx, qword [rax+16]");
    emit(g, "jae L%d", slow);
    emit(g, "lea r8, [rdx+1]");
    emit(g, "mov qword [rax+8], r8");
    if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
        emit(g, "lea rax, [rax+rdx*%d+32]", sz);
    } else {
        emit(g, "imul rdx, rdx, %d", sz);
        emit(g, "lea rax, [rax+rdx+32]");
    }
    put_label(g, done);
    sb_printf(&g->cold, "L%d:\n", slow);
    if (ek >= EK_STRUCT) sb_printf(&g->cold, "    lea rdx, [rel SD%d]\n", ek - EK_STRUCT);
    else sb_printf(&g->cold, "    mov rdx, %d\n", ek);
    sb_printf(&g->cold, "    call msrn_list_push\n    jmp L%d\n", done);
}

/* Temporary k sits at [rbp - TQ<fn>_<k>]; the symbols are defined after the
   function, once the largest kind it uses is known. */
static const char *temp_addr_d(N *g, int k, int disp) {
    if (disp) return F(g, "[rbp-TQ%d_%d+%d]", g->fn_id, k, disp);
    return F(g, "[rbp-TQ%d_%d]", g->fn_id, k);
}
static const char *temp_addr(N *g, int k) { return temp_addr_d(g, k, 0); }

/* Empty a temporary's slot: all zero, which releases as nothing whatever
   kind it holds next (a txt with buf == NULL, a NULL list, a struct of those). */
static void empty_slot(N *g, int k) {
    int n = mk_size(g->tkind.items[k]);
    for (int i = 0; i < n; i += 8) emit(g, "mov qword [rbp-TQ%d_%d+%d], 0", g->fn_id, k, i);
}

/* A new temporary; it starts empty, so releasing it is harmless even on a
   path that never filled it. */
static TV new_temp(N *g, int mk) {
    TV t = {TV_TEMP, 0, g->tt, true, mk, 0, false};
    if (g->tt == g->tlive.len) {
        vec_push(&g->tlive, false);
        vec_push(&g->tkind, 0);
    }
    g->tlive.items[g->tt] = true;
    g->tkind.items[g->tt] = mk;
    if (mk_size(mk) > g->tstride) g->tstride = (mk_size(mk) + 7) & ~7;
    while (g->tsize.len <= g->tt) vec_push(&g->tsize, 8);
    if (mk_size(mk) > g->tsize.items[g->tt]) g->tsize.items[g->tt] = (mk_size(mk) + 7) & ~7;
    vec_push(&g->tuse, g->tt);
    vec_push(&g->tuse, g->gsc);
    if (++g->tt > g->tt_max) g->tt_max = g->tt;
    return t;
}

/* Put the address of a managed value in reg. */
static void tv_addr(N *g, TV v, const char *reg) {
    switch (v.kind) {
    case TV_LOCAL: emit(g, "lea %s, [rbp-%d]", reg, v.off); return;
    case TV_PARAM:
        if (v.off < 0) { /* the address is in a register */
            if (v.disp) emit(g, "lea %s, [%s+%d]", reg, IREG[-v.off - 1], v.disp);
            else if (strcmp(reg, IREG[-v.off - 1])) emit(g, "mov %s, %s", reg, IREG[-v.off - 1]);
            return;
        }
        emit(g, "mov %s, qword [rbp-%d]", reg, v.off);
        if (v.disp) emit(g, "add %s, %d", reg, v.disp);
        return;
    case TV_STATIC: emit(g, "lea %s, [rel TS%d]", reg, v.k); return;
    default: emit(g, "lea %s, %s", reg, temp_addr_d(g, v.k, v.disp)); return;
    }
}

/* The address of a managed local or parameter. */
static void home_addr(N *g, Home *h, const char *reg) {
    if (h->ptr) emit(g, "mov %s, %s", reg, home_op(g, h));
    else emit(g, "lea %s, [rbp-%d]", reg, h->off);
}

static TV home_tv(Home *h) {
    TV v = {h->ptr ? TV_PARAM : TV_LOCAL, h->ptr && h->reg >= 0 ? -(h->reg + 1) : h->off, 0, false, h->mk, 0, false};
    return v;
}

/* A field (at disp) inside the value v: borrowed from it. */
static TV part_of(TV v, int disp, int mk) {
    if (v.kind == TV_LOCAL) v.off -= disp;
    else v.disp += disp;
    v.owned = false;
    v.mk = mk;
    return v;
}

/* Release the temporaries made since mark; their slots go back to empty. */
static void release_temps(N *g, int mark) {
    for (int k = g->tt - 1; k >= mark; k--) {
        if (g->tlive.items[k]) {
            if (mk_rc(g->tkind.items[k])) {
                emit(g, "lea rcx, %s", temp_addr(g, k));
                call_release(g, g->tkind.items[k]);
            }
            empty_slot(g, k);
        }
    }
    g->tt = mark;
}

/* Copy n bytes from the address in r10 to the address in r11 (uses rax). */
static void copy_bytes(N *g, int n) {
    for (int i = 0; i < n; i += 8) {
        emit(g, "mov rax, qword [r10+%d]", i);
        emit(g, "mov qword [r11+%d], rax", i);
    }
}

/* Copy src's bytes to the address in r11 (uses r10, rax). */
static void copy_to_r11(N *g, TV src) {
    tv_addr(g, src, "r10");
    copy_bytes(g, mk_size(src.mk));
}

/* A temporary handed over to its new owner: no release, and its slot is
   emptied so a later release of it does nothing. */
static void moved(N *g, TV v) {
    if (v.mv) { /* a variable moved out: its home is left empty */
        for (int k = 0; k < mk_size(v.mk); k += 8) emit(g, "mov qword [rbp-%d], 0", v.off - k);
        return;
    }
    if (v.kind != TV_TEMP || !v.owned) return;
    g->tlive.items[v.k] = false;
    empty_slot(g, v.k);
}

/* Make v owned: borrowed values get +1. */
static void own(N *g, TV v) {
    if ((v.kind == TV_TEMP && v.owned) || v.mv || !mk_rc(v.mk)) return;
    tv_addr(g, v, "rcx");
    call_retain(g, v.mk);
}

/* A borrowed value read now, before code that might change the variable
   runs (print(m, m.pop()) prints m as it was): its own reference in a new
   temporary. Calls are what can change it, so only then. */
static bool calls(Expr *e);
static TV stable(N *g, TV v, Expr *later) {
    if ((v.kind != TV_LOCAL && v.kind != TV_PARAM) || !later || !calls(later)) return v;
    TV t = new_temp(g, v.mk);
    emit(g, "lea r11, %s", temp_addr(g, t.k));
    copy_to_r11(g, v);
    tv_addr(g, t, "rcx");
    call_retain(g, v.mk);
    return t;
}

/* A borrowed value given a reference of its own in a new temporary, so a
   call that changes where it was borrowed from (a method changing its
   receiver: b.reset(b.nums)) can't change or free it under the callee. */
static TV pin(N *g, TV v) {
    if ((v.kind == TV_TEMP && v.owned) || v.mv || v.kind == TV_STATIC || !mk_rc(v.mk)) return v;
    TV t = new_temp(g, v.mk);
    emit(g, "lea r11, %s", temp_addr(g, t.k));
    copy_to_r11(g, v);
    tv_addr(g, t, "rcx");
    call_retain(g, v.mk);
    return t;
}

/* Store v, owned, at the address dst_lea puts in r11. */
static void give(N *g, TV v, const char *dst_lea) {
    own(g, v);
    emit(g, "%s", dst_lea);
    copy_to_r11(g, v);
    moved(g, v);
}

/* A panic stub at the end of the function; returns its label. */
static int panic_label(N *g, const char *msg, int line) {
    int l = new_label(g);
    int s = str_index(g, msg, (int)strlen(msg));
    sb_printf(&g->cold, "L%d:\n    lea rcx, [rel S%d]\n    mov edx, %d\n    call msrn_panic\n", l, s, line);
    return l;
}

/* A scalar of kind ek at mem ("[rax+8]"): into rax (integers, bools,
   extended to 64 bits) or xmm0 (floats, as a double). */
static void load_ek(N *g, int ek, const char *mem) {
    switch (ek) {
    case EK_FLOAT: emit(g, "movsd xmm0, qword %s", mem); return;
    case EK_F32: emit(g, "cvtss2sd xmm0, dword %s", mem); return;
    case EK_BOOL:
    case EK_U8: emit(g, "movzx eax, byte %s", mem); return;
    case EK_I8: emit(g, "movsx rax, byte %s", mem); return;
    case EK_U16: emit(g, "movzx eax, word %s", mem); return;
    case EK_I16: emit(g, "movsx rax, word %s", mem); return;
    case EK_U32: emit(g, "mov eax, dword %s", mem); return;
    case EK_I32: emit(g, "movsxd rax, dword %s", mem); return;
    default: emit(g, "mov rax, qword %s", mem); return;
    }
}

/* Store rcx (integers, bools) or xmm0 (floats) as kind ek at mem. */
static void store_ek(N *g, int ek, const char *mem) {
    switch (ek) {
    case EK_FLOAT: emit(g, "movsd qword %s, xmm0", mem); return;
    case EK_F32:
        emit(g, "cvtsd2ss xmm0, xmm0");
        emit(g, "movss dword %s, xmm0", mem);
        return;
    case EK_BOOL:
    case EK_U8:
    case EK_I8: emit(g, "mov byte %s, cl", mem); return;
    case EK_U16:
    case EK_I16: emit(g, "mov word %s, cx", mem); return;
    case EK_U32:
    case EK_I32: emit(g, "mov dword %s, ecx", mem); return;
    default: emit(g, "mov qword %s, rcx", mem); return;
    }
}

/* rax holds the 64-bit result of an operation on integer type t: make it a
   value of t. With check (checks(g), or overflow_checks for //), a result that doesn't fit panics
   with msg; otherwise it wraps around, like the C backend's. */
static void fit(N *g, Type *t, bool check, const char *msg, int line) {
    if (!is_narrow(t)) return;
    int b = t->bits;
    bool s = t->is_signed;
    if (check) {
        emit(g, s ? (b == 8 ? "movsx rcx, al" : b == 16 ? "movsx rcx, ax" : "movsxd rcx, eax")
                  : (b == 8 ? "movzx ecx, al" : b == 16 ? "movzx ecx, ax" : "mov ecx, eax"));
        emit(g, "cmp rcx, rax");
        emit(g, "jne L%d", panic_label(g, msg, line));
        return;
    }
    emit(g, s ? (b == 8 ? "movsx rax, al" : b == 16 ? "movsx rax, ax" : "movsxd rax, eax")
              : (b == 8 ? "movzx eax, al" : b == 16 ? "movzx eax, ax" : "mov eax, eax"));
}

/* xmm0 holds a double: round it to the nearest f32 (kept as a double). */
static void round32(N *g) {
    emit(g, "cvtsd2ss xmm0, xmm0");
    emit(g, "cvtss2sd xmm0, xmm0");
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static void gen_int(N *g, Expr *e);
static void gen_flt(N *g, Expr *e);
static bool flt_to(N *g, Expr *e, int d);
static bool int_to(N *g, Expr *e, const char *d);
static void cond_jump(N *g, Expr *e, int label, bool when);
static void gen_call(N *g, Expr *e);
static TV gen_txt(N *g, Expr *e);
static TV gen_list(N *g, Expr *e);
static TV gen_managed(N *g, Expr *e);
static TV gen_managed_call(N *g, Expr *e);
static void wait_call(N *g, Expr *e, const char *out_lea);
static TV gen_struct(N *g, Expr *e);
static TV gen_construct(N *g, Expr *e);
static TV gen_as_mk(N *g, Expr *e, int mk);
static bool is_coalesce(Expr *e);
static TV gen_coalesce(N *g, Expr *e);
static void gen_coalesce_scalar(N *g, Expr *e);
static void struct_compare(N *g, TokenKind op, Expr *l, Expr *r);
static void dict_compare(N *g, TokenKind op, Expr *l, Expr *r);
static bool gen_dict_builtin(N *g, Expr *e);
static TV gen_dict(N *g, Expr *e);
static void field_load(N *g, Expr *e);
static void fast_addr(N *g, Expr *e, VList *v);
static const char *fast_mem(N *g, VList *v, int disp);
static TV field_tv(N *g, Expr *e);
static void elem_read_addr(N *g, Expr *e);
static bool is_elem_index(Expr *e);
static bool lvalue_addr(N *g, Expr *t);
static TV elem_to_temp(N *g, int mk);
static bool gen_list_builtin(N *g, Expr *e);
static void list_compare(N *g, TokenKind op, Expr *l, Expr *r);
static void gen_block(N *g, Block *b);
static void copy_val(N *g, int ek);
static TV gen_value_call(N *g, Expr *e);
static TV gen_map(N *g, Expr *e);
static TV gen_iface_call(N *g, Expr *e);
static bool inl_marked(N *g, Expr *e);
static void gen_inline(N *g, Expr *e, FnDecl *fn, Expr **args, Type **types, bool *var, int n, TV out);
static void gen_inline_return(N *g, Stmt *s);

/* (f() except e: fallback): the checker made it __exN = f() except e:
   fallback (comp.loop); run that statement, then take its variable's value:
   numbers into rax / xmm0, managed values moved into a temporary. */
static void gen_stmt(N *g, Stmt *s);
static bool is_value_comp(Expr *e) { return e && e->kind == EX_COMP && e->as.comp.is_value; }
/* x = match c: ...: the match sets the hidden variable (empty first, so
   the case's assignment has nothing to release) */
static void value_comp_run(N *g, Expr *e) {
    if (e->as.comp.match) {
        Home *h = home_of(g, e->as.comp.result);
        if (h && h->mk && !h->ptr && !h->bits)
            for (int k = 0; k < mk_size(h->mk); k += 8) emit(g, "mov qword [rbp-%d], 0", h->off - k);
    }
    for (int i = 0; i < e->as.comp.loop->len; i++) gen_stmt(g, e->as.comp.loop->items[i]); /* sorted(): two */
}
static void value_comp_scalar(N *g, Expr *e) {
    value_comp_run(g, e);
    Home *h = home_of(g, e->as.comp.result);
    if (!h) {
        unsupported(g, e->line, "except here");
        return;
    }
    if (h->isf) emit(g, "movsd xmm0, %s", home_op(g, h));
    else emit(g, "mov rax, %s", home_op(g, h));
}
static TV value_comp_tv(N *g, Expr *e) {
    TV none = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    value_comp_run(g, e);
    Home *h = home_of(g, e->as.comp.result);
    if (!h || !h->mk || h->ptr || h->bits) {
        unsupported(g, e->line, "except here");
        return none;
    }
    TV t = new_temp(g, h->mk);
    emit(g, "lea r11, %s", temp_addr(g, t.k));
    for (int k = 0; k < mk_size(h->mk); k += 8) {
        emit(g, "mov rax, qword [rbp-%d]", h->off - k);
        emit(g, "mov qword [r11+%d], rax", k);
        emit(g, "mov qword [rbp-%d], 0", h->off - k);
    }
    return t;
}

/* Two txt operands, then rcx = &a, rdx = &b. */
static void txt_pair(N *g, Expr *a, Expr *b) {
    TV x = stable(g, gen_txt(g, a), b);
    TV y = gen_txt(g, b);
    tv_addr(g, x, "rcx");
    tv_addr(g, y, "rdx");
}

/* A text literal short enough to compare inline (length, then each byte). */
static bool short_lit(Expr *e) {
    return e && e->kind == EX_STRING && e->as.str.len <= 8;
}

/* The txt at [reg] equals the literal: falls through if it does, jumps to
   L<miss> if not (clobbers rax, rdx). */
static void lit_eq(N *g, const char *reg, Expr *lit, int miss) {
    emit(g, "cmp dword [%s+8], %d", reg, lit->as.str.len);
    emit(g, "jne L%d", miss);
    if (lit->as.str.len == 0) return;
    emit(g, "mov rdx, qword [%s]", reg);
    for (int k = 0; k < lit->as.str.len; k++) {
        emit(g, "cmp byte [rdx+%d], %d", k, (unsigned char)lit->as.str.bytes[k]);
        emit(g, "jne L%d", miss);
    }
}

/* rax = (l <op> r) for txt operands, as 0 or 1 */
static void txt_compare(N *g, TokenKind op, Expr *l, Expr *r) {
    if (op == TOK_IN) { /* "ab" in s */
        txt_pair(g, r, l);
        emit(g, "call msrn_txt_contains");
        return;
    }
    if ((op == TOK_EQEQ || op == TOK_BANGEQ) && (short_lit(folded(r)) || short_lit(folded(l)))) { /* s == "+": inline */
        Expr *lit = short_lit(folded(r)) ? folded(r) : folded(l), *other = lit == folded(r) ? l : r;
        TV v = gen_txt(g, other);
        tv_addr(g, v, "rcx");
        int miss = new_label(g), done = new_label(g);
        lit_eq(g, "rcx", lit, miss);
        emit(g, "mov eax, %d", op == TOK_EQEQ ? 1 : 0);
        emit(g, "jmp L%d", done);
        put_label(g, miss);
        emit(g, "mov eax, %d", op == TOK_EQEQ ? 0 : 1);
        put_label(g, done);
        return;
    }
    Expr *fl = folded(l), *fr = folded(r);
    bool lit_r = fr && fr->kind == EX_STRING && fr->as.str.len == 1, lit_l = !lit_r && fl && fl->kind == EX_STRING && fl->as.str.len == 1;
    if (op != TOK_EQEQ && op != TOK_BANGEQ && (lit_r || lit_l)) { /* ch >= "0": one byte, inline (msr_txt_cmp's order) */
        Expr *lit = lit_r ? fr : fl, *other = lit_r ? l : r;
        TV v = gen_txt(g, other);
        tv_addr(g, v, "rcx");
        int empty = new_label(g), done = new_label(g);
        emit(g, "mov edx, dword [rcx+8]");
        emit(g, "test edx, edx");
        emit(g, "jz L%d", empty);
        emit(g, "mov r8, qword [rcx]");
        emit(g, "movzx eax, byte [r8]");
        emit(g, "sub eax, %d", (unsigned char)lit->as.str.bytes[0]);
        emit(g, "jnz L%d", done);
        emit(g, "cmp edx, 1"); /* the same first byte: longer is greater */
        emit(g, "seta al");
        emit(g, "movzx eax, al");
        emit(g, "jmp L%d", done);
        put_label(g, empty);
        emit(g, "mov eax, -1");
        put_label(g, done);
        if (lit_l) emit(g, "neg eax"); /* "0" <= ch: the other way round */
        emit(g, "cmp eax, 0");
        emit(g, "set%s al", op == TOK_LT ? "l" : op == TOK_LE ? "le" : op == TOK_GT ? "g" : "ge");
        emit(g, "movzx eax, al");
        return;
    }
    txt_pair(g, l, r);
    if (op == TOK_EQEQ || op == TOK_BANGEQ) {
        emit(g, "call msrn_txt_eq");
        if (op == TOK_BANGEQ) emit(g, "xor eax, 1");
        return;
    }
    emit(g, "call msrn_txt_cmp");
    emit(g, "cmp rax, 0");
    emit(g, "set%s al", op == TOK_LT ? "l" : op == TOK_LE ? "le" : op == TOK_GT ? "g" : "ge");
    emit(g, "movzx eax, al");
}

static const char *expr_what(Expr *e) {
    switch (e->kind) {
    case EX_STRING:
    case EX_INTERP: return "text values";
    case EX_NONE: return "none";
    case EX_LIST: return "lists";
    case EX_DICT: return "dicts";
    case EX_FIELD:
    case EX_SAFE_FIELD: return "struct fields";
    case EX_INDEX: return "indexing";
    case EX_TRY: return "try";
    case EX_COMP: return "comprehensions";
    case EX_TUPLE: return "tuples";
    case EX_LAMBDA: return "lambdas";
    case EX_BOX: return "interfaces";
    default: return "this expression";
    }
}

static void unsupported_expr(N *g, Expr *e) {
    if (e->type && !is_value(e->type) && e->type->kind != TY_VOID && e->type->kind != TY_ERROR)
        unsupported(g, e->line, "values of type %s", e->type->name);
    else
        unsupported(g, e->line, "%s", expr_what(e));
}

/* Can evaluating e call a function (which changes rcx-r11 and xmm0-xmm5)?
   If not, a temporary can wait in a scratch register instead of memory. */
static bool widening(const Type *from, const Type *to);
static bool calls(Expr *e) {
    if (!e) return false;
    if (e->kind == EX_NAME || e->kind == EX_STRING) return false; /* read where it is: no code runs */
    if (mkind(e->type)) return true; /* txt and list work goes through the runtime */
    if (e->kind == EX_BINARY && (mkind(e->as.binary.operand_type) || mkind(e->as.binary.right->type))) return true;
    switch (e->kind) {
    case EX_UNARY: return calls(e->as.unary.operand);
    case EX_COND: return calls(e->as.cond.cond) || calls(e->as.cond.then) || calls(e->as.cond.els);
    case EX_BINARY: {
        TokenKind op = e->as.binary.op;
        if (op == TOK_STARSTAR) return true;
        if (is_flt(e->as.binary.operand_type) && (op == TOK_SLASHSLASH || op == TOK_PERCENT)) return true;
        return calls(e->as.binary.left) || calls(e->as.binary.right);
    }
    case EX_CALL: {
        bool inline_call = false;
        if (e->as.call.kind == CALL_CONVERT && e->as.call.args.len) {
            Type *to = e->as.call.conv, *from = e->as.call.args.items[0].value->type;
            inline_call = is_flt(to) ? !is_u64(from) : is_int(to) && (is_bool(from) || (is_int(from) && widening(from, to)));
        }
        else if (e->as.call.kind == CALL_BUILTIN)
            inline_call = e->as.call.builtin == BI_ABS || e->as.call.builtin == BI_MIN || e->as.call.builtin == BI_MAX;
        else if (e->as.call.kind == CALL_FN && e->as.call.fn && e->as.call.fn->is_extern) {
            const char *c = e->as.call.fn->c_name;
            inline_call = !strcmp(c, "sqrt") || !strcmp(c, "isnan") || !strcmp(c, "isinf");
        }
        if (!inline_call) return true;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (calls(e->as.call.args.items[i].value)) return true;
        return false;
    }
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NAME: return false;
    case EX_FIELD: /* a field of a variable is a load; of anything else, maybe not */
        while (e->kind == EX_FIELD) e = e->as.field.object;
        return e->kind != EX_NAME && !fast_of(e);
    case EX_INDEX: return !fast_of(e); /* xs[i] in a versioned loop: a load */
    default: return true; /* list reads may call the runtime */
    }
}

/* rax = l, rcx = r */
static void load2(N *g, Expr *l, Expr *r) {
    const char *rop = iop(g, r, false);
    if (rop) {
        gen_int(g, l);
        emit(g, "mov rcx, %s", rop);
        return;
    }
    const char *lop = iop(g, l, false);
    if (lop) {
        gen_int(g, r);
        emit(g, "mov rcx, rax");
        emit(g, "mov rax, %s", lop);
        return;
    }
    if (!calls(l) && !calls(r) && g->iscratch < 2) { /* nothing to keep in order: r first, kept aside */
        const char *reg = g->iscratch++ ? "r11" : "r10";
        if (!int_to(g, r, reg)) {
            gen_int(g, r);
            emit(g, "mov %s, rax", reg);
        }
        gen_int(g, l);
        g->iscratch--;
        emit(g, "mov rcx, %s", reg);
        return;
    }
    gen_int(g, l);
    if (!calls(r) && g->iscratch < 2) {
        const char *reg = g->iscratch++ ? "r11" : "r10";
        emit(g, "mov %s, rax", reg);
        gen_int(g, r);
        emit(g, "mov rcx, rax");
        emit(g, "mov rax, %s", reg);
        g->iscratch--;
        return;
    }
    int t = push_tmp(g);
    emit(g, "mov %s, rax", tmp_op(g, t));
    gen_int(g, r);
    emit(g, "mov rcx, rax");
    emit(g, "mov rax, %s", tmp_op(g, t));
    g->tmp--;
}

/* xmm0 = l, xmm1 = r */
static void load2_flt(N *g, Expr *l, Expr *r) {
    const char *rop = fop(g, r);
    if (rop) {
        gen_flt(g, l);
        emit(g, "movsd xmm1, %s", rop);
        return;
    }
    const char *lop = fop(g, l);
    if (lop) {
        gen_flt(g, r);
        emit(g, "movsd xmm1, xmm0");
        emit(g, "movsd xmm0, %s", lop);
        return;
    }
    if (!calls(l) && !calls(r) && g->fscratch < 3) { /* nothing to keep in order: r first, kept aside */
        int reg = 2 + g->fscratch++;
        if (!flt_to(g, r, reg)) {
            gen_flt(g, r);
            emit(g, "movsd xmm%d, xmm0", reg);
        }
        gen_flt(g, l);
        g->fscratch--;
        emit(g, "movsd xmm1, xmm%d", reg);
        return;
    }
    gen_flt(g, l);
    if (!calls(r) && g->fscratch < 3) {
        int reg = 2 + g->fscratch++;
        emit(g, "movsd xmm%d, xmm0", reg);
        gen_flt(g, r);
        emit(g, "movsd xmm1, xmm0");
        emit(g, "movsd xmm0, xmm%d", reg);
        g->fscratch--;
        return;
    }
    int t = push_tmp(g);
    emit(g, "movsd %s, xmm0", tmp_op(g, t));
    gen_flt(g, r);
    emit(g, "movsd xmm1, xmm0");
    emit(g, "movsd xmm0, %s", tmp_op(g, t));
    g->tmp--;
}

static bool is_cmp(TokenKind op) {
    return op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE || op == TOK_EQEQ || op == TOK_BANGEQ;
}

/* The same for u64 (unsigned) comparisons. */
static const char *cc_u(TokenKind op, bool when) {
    switch (op) {
    case TOK_LT: return when ? "b" : "ae";
    case TOK_LE: return when ? "be" : "a";
    case TOK_GT: return when ? "a" : "be";
    case TOK_GE: return when ? "ae" : "b";
    case TOK_EQEQ: return when ? "e" : "ne";
    default: return when ? "ne" : "e";
    }
}
static const char *cc_of(TokenKind op, bool when);
static const char *cc_t(Type *ot, TokenKind op, bool when) { return is_u64(ot) ? cc_u(op, when) : cc_of(op, when); }

static const char *cc_of(TokenKind op, bool when) {
    switch (op) {
    case TOK_LT: return when ? "l" : "ge";
    case TOK_LE: return when ? "le" : "g";
    case TOK_GT: return when ? "g" : "le";
    case TOK_GE: return when ? "ge" : "l";
    case TOK_EQEQ: return when ? "e" : "ne";
    default: return when ? "ne" : "e";
    }
}

/* Set the flags for l <op> r (ints and bools). */
static void cmp_int(N *g, Expr *l, Expr *r) {
    const char *lop = iop(g, l, false), *rop = iop(g, r, true);
    if (lop && !is_imm(lop) && rop && !(is_mem(lop) && is_mem(rop))) {
        emit(g, "cmp %s, %s", lop, rop);
        return;
    }
    if (rop) {
        gen_int(g, l);
        emit(g, "cmp rax, %s", rop);
        return;
    }
    load2(g, l, r);
    emit(g, "cmp rax, rcx");
}

/* Floats: jump to label when (l <op> r) == when. Comparisons with nan are
   false, like in C. */
static void cmp_flt_jump(N *g, TokenKind op, Expr *l, Expr *r, int label, bool when) {
    const char *rop = fop(g, r);
    bool direct = rop && (op == TOK_GT || op == TOK_GE || op == TOK_EQEQ || op == TOK_BANGEQ);
    if (direct) {
        gen_flt(g, l);
    } else {
        load2_flt(g, l, r);
        rop = "xmm1";
    }
    switch (op) {
    case TOK_LT:
    case TOK_LE:
        emit(g, "ucomisd xmm1, xmm0");
        emit(g, "j%s L%d", op == TOK_LT ? (when ? "a" : "be") : (when ? "ae" : "b"), label);
        return;
    case TOK_GT:
    case TOK_GE:
        emit(g, "ucomisd xmm0, %s", rop);
        emit(g, "j%s L%d", op == TOK_GT ? (when ? "a" : "be") : (when ? "ae" : "b"), label);
        return;
    default: {
        emit(g, "ucomisd xmm0, %s", rop);
        bool equal_jumps = (op == TOK_EQEQ) == when; /* jump when they're equal */
        if (equal_jumps) {
            int skip = new_label(g);
            emit(g, "jp L%d", skip);
            emit(g, "je L%d", label);
            put_label(g, skip);
        } else {
            emit(g, "jp L%d", label);
            emit(g, "jne L%d", label);
        }
        return;
    }
    }
}

static void cond_jump(N *g, Expr *e, int label, bool when) {
    if (g->why) return;
    int64_t v;
    if (lit_int(e, &v)) {
        if ((v != 0) == when) emit(g, "jmp L%d", label);
        return;
    }
    if (e->kind == EX_UNARY && e->as.unary.op == TOK_NOT) {
        cond_jump(g, e->as.unary.operand, label, !when);
        return;
    }
    if (e->kind == EX_BINARY) {
        TokenKind op = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        if (op == TOK_IN) {
            gen_int(g, e);
            emit(g, "test rax, rax");
            emit(g, "j%s L%d", when ? "nz" : "z", label);
            return;
        }
        if (op == TOK_AND || op == TOK_OR) {
            if ((op == TOK_AND) != when) { /* and-false / or-true: either side decides */
                cond_jump(g, l, label, when);
                cond_jump(g, r, label, when);
            } else {
                int skip = new_label(g);
                cond_jump(g, l, skip, !when);
                cond_jump(g, r, label, when);
                put_label(g, skip);
            }
            return;
        }
        if ((op == TOK_EQEQ || op == TOK_BANGEQ) && (l->kind == EX_NONE) != (r->kind == EX_NONE) &&
            (l->kind == EX_NONE ? r : l)->type->kind == TY_OPTIONAL) {
            /* x == none / x != none (if x:): its first word against 0, then the jump */
            TV a = gen_struct(g, l->kind == EX_NONE ? r : l);
            if (g->why) return;
            bool present = (op == TOK_BANGEQ) == when; /* jump when x holds a value */
            char jmp_l[32], done_l[32];
            snprintf(jmp_l, sizeof jmp_l, "    jmp L%d\n", g->flag_l);
            snprintf(done_l, sizeof done_l, "L%d:\n", g->flag_l);
            size_t jl = strlen(jmp_l);
            if (a.kind == TV_LOCAL && a.off == g->flag_off && g->flag_end && g->body.len == g->flag_end &&
                !strncmp(g->body.data + g->flag_jmp, jmp_l, jl) && !strcmp(g->body.data + g->flag_done, done_l)) {
                /* right after x = d.get(k): each way jumps (or falls) where it goes */
                StrBuf mid = {0};
                sb_putn(&mid, g->body.data + g->flag_jmp + jl, g->flag_done - g->flag_jmp - jl);
                g->body.len = g->flag_jmp;
                g->body.data[g->body.len] = 0;
                emit(g, "jmp L%d", present ? label : g->flag_l);
                sb_putn(&g->body, mid.data, mid.len);
                sb_free(&mid);
                if (!present) emit(g, "jmp L%d", label);
                put_label(g, g->flag_l);
                g->flag_end = 0;
                return;
            }
            if (a.kind == TV_LOCAL) {
                emit(g, "cmp qword [rbp-%d], 0", a.off);
            } else {
                tv_addr(g, a, "rax");
                emit(g, "cmp qword [rax], 0");
            }
            emit(g, "j%s L%d", (op == TOK_BANGEQ) == when ? "ne" : "e", label);
            return;
        }
        if (is_cmp(op)) {
            Type *ot = e->as.binary.operand_type;
            if (is_intlike(ot)) {
                cmp_int(g, l, r);
                emit(g, "j%s L%d", cc_t(ot, op, when), label);
            } else if (is_flt(ot)) {
                cmp_flt_jump(g, op, l, r, label, when);
            } else if (is_txt(ot) || is_list(ot) || ((is_agg(ot) || is_dict(ot)) && (op == TOK_EQEQ || op == TOK_BANGEQ))) {
                if (is_txt(ot)) txt_compare(g, op, l, r);
                else if (is_list(ot)) list_compare(g, op, l, r);
                else if (is_dict(ot)) dict_compare(g, op, l, r);
                else struct_compare(g, op, l, r);
                emit(g, "test rax, rax");
                emit(g, "j%s L%d", when ? "nz" : "z", label);
            } else {
                unsupported(g, e->line, "comparing %s values", ot ? ot->name : "these");
            }
            return;
        }
    }
    gen_int(g, e);
    emit(g, "test rax, rax");
    emit(g, "j%s L%d", when ? "nz" : "z", label);
}

/* Signed division by a constant d >= 2 (not a power of two) as a multiply:
   q = (n * M) >> (64 + s), plus n when M came out negative, plus one for a
   negative n (Hacker's Delight, 10-1). */
static void magic_s64(int64_t d, int64_t *m, int *shift) {
    const uint64_t two63 = 1ull << 63;
    uint64_t ad = (uint64_t)d, t = two63, anc = t - 1 - t % ad;
    int p = 63;
    uint64_t q1 = two63 / anc, r1 = two63 - q1 * anc, q2 = two63 / ad, r2 = two63 - q2 * ad, delta;
    do {
        p++;
        q1 *= 2;
        r1 *= 2;
        if (r1 >= anc) {
            q1++;
            r1 -= anc;
        }
        q2 *= 2;
        r2 *= 2;
        if (r2 >= ad) {
            q2++;
            r2 -= ad;
        }
        delta = ad - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0));
    *m = (int64_t)(q2 + 1);
    *shift = p - 64;
}

/* rax = rax // d or rax % d (rounding toward minus infinity, like Python)
   for a constant d > 0. Clobbers rcx, rdx, r8. */
static void div_by_const(N *g, int64_t d, bool mod) {
    if ((d & (d - 1)) == 0) { /* a power of two: an arithmetic shift floors, a mask gives the floored remainder */
        int k = 0;
        while ((1ll << k) != d) k++;
        if (mod) {
            if (fits32(d - 1)) emit(g, "and rax, %lld", (long long)(d - 1));
            else {
                emit(g, "mov rcx, %lld", (long long)(d - 1));
                emit(g, "and rax, rcx");
            }
        } else if (k) {
            emit(g, "sar rax, %d", k);
        }
        return;
    }
    int64_t m;
    int s;
    magic_s64(d, &m, &s);
    emit(g, "mov rcx, rax");
    emit(g, "mov rax, %lld", (long long)m);
    emit(g, "imul rcx"); /* rdx = the high half of n * M */
    if (m < 0) emit(g, "add rdx, rcx");
    if (s) emit(g, "sar rdx, %d", s);
    emit(g, "mov rax, rcx");
    emit(g, "shr rax, 63");
    emit(g, "add rdx, rax"); /* rdx = n / d, rounded toward zero */
    if (fits32(d)) emit(g, "imul r8, rdx, %lld", (long long)d);
    else {
        emit(g, "mov r8, %lld", (long long)d);
        emit(g, "imul r8, rdx");
    }
    int ok = new_label(g);
    if (mod) {
        emit(g, "mov rax, rcx");
        emit(g, "sub rax, r8"); /* n - q * d */
        emit(g, "jns L%d", ok);
        if (fits32(d)) emit(g, "add rax, %lld", (long long)d);
        else {
            emit(g, "mov r8, %lld", (long long)d);
            emit(g, "add rax, r8");
        }
    } else {
        emit(g, "mov rax, rdx");
        emit(g, "cmp rcx, r8"); /* a negative remainder: one less */
        emit(g, "jge L%d", ok);
        emit(g, "dec rax");
    }
    put_label(g, ok);
}

static void int_div(N *g, Expr *e) {
    TokenKind op = e->as.binary.op;
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    bool mod = op == TOK_PERCENT;
    if (is_u64(e->as.binary.operand_type)) { /* unsigned: div, no sign fix-ups */
        load2(g, l, r);
        emit(g, "test rcx, rcx");
        emit(g, "jz L%d", panic_label(g, mod ? "modulo by zero" : "division by zero", e->line));
        emit(g, "xor edx, edx");
        emit(g, "div rcx");
        if (mod) emit(g, "mov rax, rdx");
        return;
    }
    int64_t c;
    bool positive = lit_int(r, &c) && c > 0; /* no zero / -1 / sign checks needed */
    if (positive) { /* a constant divisor: no divide instruction (about 40 cycles) */
        gen_int(g, l);
        div_by_const(g, c, mod);
        return;
    }
    load2(g, l, r);
    int done = new_label(g);
    if (!positive) {
        emit(g, "test rcx, rcx");
        emit(g, "jz L%d", panic_label(g, mod ? "modulo by zero" : "division by zero", e->line));
        int div = new_label(g);
        emit(g, "cmp rcx, -1");
        emit(g, "jne L%d", div);
        if (mod) {
            emit(g, "xor eax, eax");
        } else {
            emit(g, "neg rax");
            if (g->o->overflow_checks) emit(g, "jo L%d", panic_label(g, "integer overflow in //", e->line));
        }
        emit(g, "jmp L%d", done);
        put_label(g, div);
    }
    emit(g, "cqo");
    emit(g, "idiv rcx");
    if (mod) { /* the result takes the divisor's sign, like Python */
        int ok = new_label(g);
        emit(g, "test rdx, rdx");
        if (positive) {
            emit(g, "jns L%d", ok);
        } else {
            emit(g, "jz L%d", ok);
            emit(g, "mov r8, rdx");
            emit(g, "xor r8, rcx");
            emit(g, "jns L%d", ok);
        }
        emit(g, "add rdx, rcx");
        put_label(g, ok);
        emit(g, "mov rax, rdx");
    } else { /* round toward minus infinity */
        emit(g, "test rdx, rdx");
        if (positive) {
            emit(g, "jns L%d", done);
        } else {
            emit(g, "jz L%d", done);
            emit(g, "xor rdx, rcx");
            emit(g, "jns L%d", done);
        }
        emit(g, "dec rax");
    }
    put_label(g, done);
}

static bool is_get_or(Expr *e);
static void gen_get_or_scalar(N *g, Expr *e);
static TV gen_get_or(N *g, Expr *e);

static void gen_int_binary(N *g, Expr *e) {
    TokenKind op = e->as.binary.op;
    if (is_get_or(e)) {
        gen_get_or_scalar(g, e);
        return;
    }
    if (is_coalesce(e)) {
        gen_coalesce_scalar(g, e);
        return;
    }
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    Type *ot = e->as.binary.operand_type;
    if ((is_cmp(op) && is_txt(ot)) || (op == TOK_IN && is_txt(r->type))) {
        txt_compare(g, op, l, r);
        return;
    }
    if (((op == TOK_EQEQ || op == TOK_BANGEQ) && is_list(ot)) || (op == TOK_IN && is_list(r->type))) {
        list_compare(g, op, l, r);
        return;
    }
    if ((op == TOK_EQEQ || op == TOK_BANGEQ) && is_agg(ot)) {
        struct_compare(g, op, l, r);
        return;
    }
    if (((op == TOK_EQEQ || op == TOK_BANGEQ) && is_dict(ot)) || (op == TOK_IN && is_dict(r->type))) {
        dict_compare(g, op, l, r);
        return;
    }
    if (op == TOK_IN) {
        unsupported(g, e->line, "'in' on %s", r->type->name);
        return;
    }
    if (op == TOK_AND || op == TOK_OR || (is_cmp(op) && !is_intlike(ot))) {
        int f = new_label(g), end = new_label(g);
        cond_jump(g, e, f, false);
        emit(g, "mov eax, 1");
        emit(g, "jmp L%d", end);
        put_label(g, f);
        emit(g, "xor eax, eax");
        put_label(g, end);
        return;
    }
    if (is_cmp(op)) {
        cmp_int(g, l, r);
        emit(g, "set%s al", cc_t(ot, op, true));
        emit(g, "movzx eax, al");
        return;
    }
    if (!is_int(ot)) {
        unsupported(g, e->line, "this operator on %s values", ot ? ot->name : "these");
        return;
    }
    bool ck = checks(g) && !e->as.binary.wrap; /* +% -% *% wrap around: no check */
    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_AMP:
    case TOK_PIPE:
    case TOK_CARET: {
        const char *ins = op == TOK_PLUS ? "add" : op == TOK_MINUS ? "sub" : op == TOK_AMP ? "and" : op == TOK_PIPE ? "or" : "xor";
        const char *rop = iop(g, r, true), *lop = iop(g, l, true);
        if (rop) {
            gen_int(g, l);
            emit(g, "%s rax, %s", ins, rop);
        } else if (lop && op != TOK_MINUS) { /* commutative: the simple side in place */
            gen_int(g, r);
            emit(g, "%s rax, %s", ins, lop);
        } else {
            load2(g, l, r);
            emit(g, "%s rax, rcx", ins);
        }
        if (op != TOK_PLUS && op != TOK_MINUS) return; /* & | ^ keep values in their type's range */
        const char *msg = op == TOK_PLUS ? "integer overflow in +" : "integer overflow in -";
        if (is_u64(ot)) {
            if (ck) emit(g, "jc L%d", panic_label(g, msg, e->line));
        } else if (is_narrow(ot)) {
            fit(g, ot, ck, msg, e->line); /* can't overflow 64 bits: only the type's range */
        } else if (ck) {
            emit(g, "jo L%d", panic_label(g, msg, e->line));
        }
        return;
    }
    case TOK_STAR: {
        const char *rop = iop(g, r, true);
        if (is_u64(ot) && ck) { /* unsigned: mul sets OF when the high half isn't 0 */
            load2(g, l, r);
            emit(g, "mul rcx");
            emit(g, "jo L%d", panic_label(g, "integer overflow in *", e->line));
            return;
        }
        if (rop && is_imm(rop)) {
            gen_int(g, l);
            emit(g, "imul rax, rax, %s", rop);
        } else if (rop) {
            gen_int(g, l);
            emit(g, "imul rax, %s", rop);
        } else {
            load2(g, l, r);
            emit(g, "imul rax, rcx");
        }
        if (is_narrow(ot)) fit(g, ot, ck, "integer overflow in *", e->line); /* a 64-bit overflow is out of range too */
        else if (ck && !is_u64(ot)) emit(g, "jo L%d", panic_label(g, "integer overflow in *", e->line));
        return;
    }
    case TOK_SLASHSLASH:
    case TOK_PERCENT:
        int_div(g, e);
        if (op == TOK_SLASHSLASH) fit(g, ot, g->o->overflow_checks, "integer overflow in //", e->line); /* i8: -128 // -1 */
        return;
    case TOK_SHL:
    case TOK_SHR: {
        const char *ins = op == TOK_SHL ? "shl" : e->type->is_signed ? "sar" : "shr";
        int bits = e->type->bits;
        int64_t c;
        if (!is_int(r->type)) {
            unsupported(g, r->line, "shifting by a %s", r->type->name);
            return;
        }
        if (lit_int(r, &c) && c >= 0 && c < bits) {
            gen_int(g, l);
            emit(g, "%s rax, %lld", ins, (long long)c);
        } else {
            load2(g, l, r);
            emit(g, "cmp rcx, %d", bits - 1);
            emit(g, "ja L%d", panic_label(g, "shift amount out of range", e->line));
            emit(g, "%s rax, cl", ins);
        }
        if (op == TOK_SHL) fit(g, e->type, false, NULL, e->line); /* << wraps around, unchecked as in C */
        return;
    }
    case TOK_STARSTAR:
        load2(g, l, r);
        emit(g, "mov rdx, rcx");
        emit(g, "mov rcx, rax");
        emit(g, "mov r8d, %d", e->line);
        if (is_i64(ot)) {
            emit(g, "call msrn_pow_i64");
        } else {
            emit(g, "mov r9d, %d", elem_kind(ot));
            emit(g, "call msrn_pow_int");
        }
        return;
    default: unsupported(g, e->line, "this operator"); return;
    }
}

/* ---- int expressions computed in any register ----

   The same for i64 expressions made only of operands, + - * & | ^, shifts
   by a constant and unary minus: partial results wait in r10/r11. */

static const char *ileaf(N *g, Expr *e) {
    if (g->subst && e == g->subst) return g->subst_op;
    return is_i64(e->type) ? iop(g, e, false) : NULL;
}

static const char *itree_ins(TokenKind op) {
    switch (op) {
    case TOK_PLUS: return "add";
    case TOK_MINUS: return "sub";
    case TOK_AMP: return "and";
    case TOK_PIPE: return "or";
    case TOK_CARET: return "xor";
    case TOK_STAR: return "imul";
    case TOK_SHL: return "shl";
    case TOK_SHR: return "sar";
    default: return NULL;
    }
}

static bool op_reads(const char *op, const char *reg) { return op && strstr(op, reg); }

static bool int_tree(N *g, Expr *e, const char *d, bool *reads) {
    if (!is_i64(e->type)) return false;
    const char *op = ileaf(g, e);
    if (op) {
        if (op_reads(op, d)) *reads = true;
        return true;
    }
    if (is_value_comp(e)) return false;
    switch (e->kind) {
    case EX_UNARY: return e->as.unary.op == TOK_MINUS && int_tree(g, e->as.unary.operand, d, reads);
    case EX_BINARY: {
        TokenKind o = e->as.binary.op;
        if (!itree_ins(o) || !is_i64(e->as.binary.operand_type) || is_get_or(e) || is_coalesce(e)) return false;
        if (e->as.binary.wrap && checks(g)) return false; /* +% -% *%: gen_int_binary leaves out the check */
        if (o == TOK_SHL || o == TOK_SHR) {
            int64_t c;
            return lit_int(e->as.binary.right, &c) && c >= 0 && c < 64 && int_tree(g, e->as.binary.left, d, reads);
        }
        return int_tree(g, e->as.binary.left, d, reads) && int_tree(g, e->as.binary.right, d, reads);
    }
    default: return false;
    }
}

static void int_check(N *g, TokenKind o, int line) {
    if (!checks(g) || o == TOK_AMP || o == TOK_PIPE || o == TOK_CARET || o == TOK_SHL || o == TOK_SHR) return;
    const char *msg = o == TOK_PLUS ? "integer overflow in +" : o == TOK_MINUS ? "integer overflow in -" : "integer overflow in *";
    emit(g, "jo L%d", panic_label(g, msg, line));
}

/* One step d = d op y (y an operand), checked like gen_int_binary. */
static void int_step(N *g, TokenKind o, const char *d, const char *y, int line) {
    if (o == TOK_STAR && is_imm(y)) emit(g, "imul %s, %s, %s", d, d, y);
    else emit(g, "%s %s, %s", itree_ins(o), d, y);
    int_check(g, o, line);
}

/* Compute such an expression e, which doesn't read register d, into d. */
static void int_into(N *g, Expr *e, const char *d) {
    const char *op = ileaf(g, e);
    if (op) {
        if (!strcmp(op, "0") && !strcmp(d, "rax")) emit(g, "xor eax, eax");
        else emit(g, "mov %s, %s", d, op);
        return;
    }
    if (e->kind == EX_UNARY) {
        int_into(g, e->as.unary.operand, d);
        emit(g, "neg %s", d);
        if (checks(g)) emit(g, "jo L%d", panic_label(g, "integer overflow in -", e->line));
        return;
    }
    TokenKind o = e->as.binary.op;
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    int64_t c;
    if (o == TOK_SHL || o == TOK_SHR) {
        lit_int(r, &c);
        int_into(g, l, d);
        emit(g, "%s %s, %lld", itree_ins(o), d, (long long)c);
        return;
    }
    const char *rop = ileaf(g, r), *lop = ileaf(g, l);
    if (rop && is_imm(rop) && !fits32(atoll(rop))) rop = NULL;
    if (lop && is_imm(lop) && !fits32(atoll(lop))) lop = NULL;
    bool comm = o != TOK_MINUS;
    if (o == TOK_STAR && rop && is_imm(rop) && lop && !is_imm(lop)) { /* x * 3 in one instruction */
        emit(g, "imul %s, %s, %s", d, lop, rop);
        int_check(g, o, e->line);
    } else if (o == TOK_STAR && comm && lop && is_imm(lop) && rop && !is_imm(rop)) {
        emit(g, "imul %s, %s, %s", d, rop, lop);
        int_check(g, o, e->line);
    } else if (rop) {
        int_into(g, l, d);
        int_step(g, o, d, rop, e->line);
    } else if (lop && comm) {
        int_into(g, r, d);
        int_step(g, o, d, lop, e->line);
    } else if (g->iscratch < 2) {
        const char *s = g->iscratch++ ? "r11" : "r10";
        int_into(g, r, s);
        int_into(g, l, d);
        g->iscratch--;
        int_step(g, o, d, s, e->line);
    } else {
        int t = push_tmp(g);
        int_into(g, r, d);
        emit(g, "mov %s, %s", tmp_op(g, t), d);
        int_into(g, l, d);
        int_step(g, o, d, tmp_op(g, t), e->line);
        g->tmp--;
    }
}

/* e into register d if it is such an expression (x = x op y in place). */
static bool int_to(N *g, Expr *e, const char *d) {
    bool rd = false;
    if (!int_tree(g, e, d, &rd)) return false;
    if (!rd) {
        int_into(g, e, d);
        return true;
    }
    if (e->kind == EX_BINARY && e->as.binary.op != TOK_SHL && e->as.binary.op != TOK_SHR) {
        TokenKind o = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right, *y = NULL;
        bool rl = false, rr = false;
        int_tree(g, l, d, &rl);
        int_tree(g, r, d, &rr);
        const char *lop = ileaf(g, l), *rop = ileaf(g, r);
        if (lop && !strcmp(lop, d) && !rr) y = r;
        else if (o != TOK_MINUS && rop && !strcmp(rop, d) && !rl) y = l;
        if (y) {
            const char *yop = ileaf(g, y);
            if (yop && !(is_imm(yop) && !fits32(atoll(yop)))) {
                int_step(g, o, d, yop, e->line);
                return true;
            }
            if (g->iscratch < 2) {
                const char *s = g->iscratch++ ? "r11" : "r10";
                int_into(g, y, s);
                g->iscratch--;
                int_step(g, o, d, s, e->line);
                return true;
            }
        }
    }
    int_into(g, e, "rax");
    emit(g, "mov %s, rax", d);
    return true;
}

static void gen_int(N *g, Expr *e) {
    if (g->subst && e == g->subst) {
        emit(g, "mov rax, %s", g->subst_op);
        return;
    }
    if (is_value_comp(e)) {
        value_comp_scalar(g, e);
        return;
    }
    if (g->why) return;
    if (!is_intlike(e->type)) {
        if (is_flt(e->type)) unsupported(g, e->line, "a float where an int is needed");
        else unsupported_expr(g, e);
        return;
    }
    const char *op = iop(g, e, false);
    if (op) {
        if (!strcmp(op, "0")) emit(g, "xor eax, eax");
        else emit(g, "mov rax, %s", op);
        return;
    }
    bool rd = false;
    if ((e->kind == EX_BINARY || e->kind == EX_UNARY) && int_tree(g, e, "rax", &rd)) {
        int_into(g, e, "rax");
        return;
    }
    switch (e->kind) {
    case EX_UNARY: {
        Expr *x = e->as.unary.operand;
        gen_int(g, x);
        switch (e->as.unary.op) {
        case TOK_MINUS:
            if (!e->type->is_signed) { /* -x of an unsigned x: only 0 fits */
                if (checks(g)) {
                    emit(g, "test rax, rax");
                    emit(g, "jnz L%d", panic_label(g, "integer overflow in -", e->line));
                }
                emit(g, "neg rax");
                fit(g, e->type, false, NULL, e->line);
                break;
            }
            emit(g, "neg rax");
            if (is_narrow(e->type)) fit(g, e->type, checks(g), "integer overflow in -", e->line);
            else if (checks(g)) emit(g, "jo L%d", panic_label(g, "integer overflow in -", e->line));
            break;
        case TOK_NOT: emit(g, "xor eax, 1"); break;
        case TOK_TILDE:
            emit(g, "not rax");
            if (!e->type->is_signed) fit(g, e->type, false, NULL, e->line);
            break;
        default: break;
        }
        return;
    }
    case EX_BINARY: gen_int_binary(g, e); return;
    case EX_INDEX:
        if (is_tuple_part(e)) {
            field_load(g, e);
            return;
        }
        if (is_elem_index(e)) { /* xs[i] */
            VList *fv = fast_of(e);
            if (fv) {
                load_ek(g, elem_kind(e->type), fast_mem(g, fv, 0));
                return;
            }
            elem_read_addr(g, e);
            load_ek(g, elem_kind(e->type), "[rax]");
            return;
        }
        unsupported_expr(g, e);
        return;
    case EX_NAME:
    case EX_FIELD:
        if (is_field(e)) field_load(g, e);
        else unsupported_expr(g, e);
        return;
    case EX_COND: {
        int f = new_label(g), end = new_label(g);
        cond_jump(g, e->as.cond.cond, f, false);
        gen_int(g, e->as.cond.then);
        emit(g, "jmp L%d", end);
        put_label(g, f);
        gen_int(g, e->as.cond.els);
        put_label(g, end);
        return;
    }
    case EX_CALL:
    case EX_TRY: gen_call(g, e); return;
    default: unsupported_expr(g, e); return;
    }
}

/* ---- float expressions computed in any register ----

   A float expression made only of operands (locals, literals, fields and
   elements that are loads), + - * /, unary minus and sqrt calls nothing,
   branches nowhere and never rounds to f32, so it can be computed straight
   into whichever register wants it (a variable's own, a scratch register),
   with partial results in the free scratch registers xmm2-xmm5, instead of
   always in xmm0 and copied from there. */

static const char *fleaf(N *g, Expr *e) {
    if (g->subst && e == g->subst) return g->subst_op;
    return is_flt(e->type) && !is_f32(e->type) ? fop(g, e) : NULL;
}

static bool is_sqrt_call(Expr *e) {
    return e->kind == EX_CALL && e->as.call.kind == CALL_FN && e->as.call.fn && e->as.call.fn->is_extern &&
           !strcmp(e->as.call.fn->c_name, "sqrt") && e->as.call.args.len == 1;
}

static const char *ftree_ins(TokenKind op) {
    return op == TOK_PLUS ? "addsd" : op == TOK_MINUS ? "subsd" : op == TOK_STAR ? "mulsd" : op == TOK_SLASH ? "divsd" : NULL;
}

/* Is e such an expression? *reads: whether it reads register xmm<d>. */
static bool flt_tree(N *g, Expr *e, int d, bool *reads) {
    if (is_intlike(e->type)) { /* an int where a float is needed: a literal, or converted from its operand */
        int64_t v;
        return lit_int(e, &v) || (!is_u64(e->type) && iop(g, e, false));
    }
    if (!is_flt(e->type) || is_f32(e->type)) return false;
    const char *op = fleaf(g, e);
    if (op) {
        char me[16];
        snprintf(me, sizeof me, "xmm%d", d);
        if (!strcmp(op, me)) *reads = true;
        return true;
    }
    if (is_value_comp(e)) return false;
    switch (e->kind) {
    case EX_UNARY: return e->as.unary.op == TOK_MINUS && flt_tree(g, e->as.unary.operand, d, reads);
    case EX_BINARY: {
        Type *ot = e->as.binary.operand_type;
        if (!ftree_ins(e->as.binary.op) || !is_flt(ot) || is_f32(ot) || !is_flt(e->as.binary.left->type)) return false;
        return flt_tree(g, e->as.binary.left, d, reads) && flt_tree(g, e->as.binary.right, d, reads);
    }
    case EX_CALL: return is_sqrt_call(e) && is_flt(e->as.call.args.items[0].value->type) && flt_tree(g, e->as.call.args.items[0].value, d, reads);
    default: return false;
    }
}

/* How many times e reads local l (99: can't tell). */
static int reads_of(Expr *e, Local *l) {
    if (!e) return 0;
    switch (e->kind) {
    case EX_NAME: return e->as.name.ref == REF_LOCAL && e->as.name.local == l;
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_STRING:
    case EX_NONE: return 0;
    case EX_UNARY: return reads_of(e->as.unary.operand, l);
    case EX_BINARY: return reads_of(e->as.binary.left, l) + reads_of(e->as.binary.right, l);
    case EX_INDEX: return reads_of(e->as.index.object, l) + reads_of(e->as.index.index, l);
    case EX_FIELD: return e->as.field.object ? reads_of(e->as.field.object, l) : 0;
    case EX_CALL:
        if (!is_sqrt_call(e)) return 99;
        return reads_of(e->as.call.args.items[0].value, l);
    default: return 99;
    }
}

/* A float variable in a register that the statement being generated reads
   only here and that dies with it: its register can be worked on in place.
   Its number (as in xmm<n>), or -1. */
static int dying_reg(N *g, Expr *e) {
    Stmt *s = g->cur;
    if (!s || e->kind != EX_NAME || e->as.name.ref != REF_LOCAL || !f64t(e->type) || (g->subst && e == g->subst)) return -1;
    Local *l = e->as.name.local;
    Home *h = home_of(g, l);
    if (!h || h->reg < 0 || !h->isf || h->mk || h->ptr || h->bits || h->dies != s) return -1;
    int n = s->kind == ST_LET ? reads_of(s->as.let.init, l) : reads_of(s->as.assign.target, l) + reads_of(s->as.assign.value, l);
    return n == 1 ? 6 + h->reg : -1;
}

/* Compute such an expression e, which doesn't read xmm<d>, into xmm<d> or
   into a dying variable's register (dying_reg) it reads: the register that
   holds the result. */
static void flt_into(N *g, Expr *e, int d);
static int flt_some(N *g, Expr *e, int d) {
    if (is_intlike(e->type)) {
        int64_t v;
        if (lit_int(e, &v)) emit(g, "movsd xmm%d, %s", d, fconst(g, is_u64(e->type) ? (double)(uint64_t)v : (double)v));
        else emit(g, "cvtsi2sd xmm%d, %s", d, iop(g, e, false));
        return d;
    }
    int dr = dying_reg(g, e);
    if (dr >= 0) return dr;
    const char *op = fleaf(g, e);
    if (op) {
        emit(g, "movsd xmm%d, %s", d, op);
        return d;
    }
    int x;
    switch (e->kind) {
    case EX_UNARY:
        x = flt_some(g, e->as.unary.operand, d);
        emit(g, "xorpd xmm%d, [rel NEGMASK]", x);
        return x;
    case EX_CALL: /* sqrt: copied in first, so it doesn't wait for xmm<d>'s old value */
        x = flt_some(g, e->as.call.args.items[0].value, d);
        emit(g, "sqrtsd xmm%d, xmm%d", x, x);
        return x;
    case EX_BINARY: {
        TokenKind o = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        if ((o == TOK_PLUS || o == TOK_STAR) && dying_reg(g, r) >= 0 && dying_reg(g, l) < 0) { /* the dying side works in place */
            Expr *t = l;
            l = r;
            r = t;
        }
        const char *ins = ftree_ins(o), *rop = fleaf(g, r), *lop = fleaf(g, l);
        if (rop && dying_reg(g, r) < 0) {
            x = flt_some(g, l, d);
            emit(g, "%s xmm%d, %s", ins, x, rop);
        } else if (lop && dying_reg(g, l) < 0 && (o == TOK_PLUS || o == TOK_STAR)) { /* commutative: the simple side in place */
            x = flt_some(g, r, d);
            emit(g, "%s xmm%d, %s", ins, x, lop);
        } else if (rop) { /* r dies here (l does too, or isn't commutative with it): read where it is */
            x = flt_some(g, l, d);
            emit(g, "%s xmm%d, %s", ins, x, rop);
        } else if (g->fscratch < 4) { /* r in a scratch register, l in xmm<d> */
            int s = 2 + g->fscratch++;
            int y = flt_some(g, r, s);
            x = flt_some(g, l, d);
            g->fscratch--;
            emit(g, "%s xmm%d, xmm%d", ins, x, y);
        } else {
            int t = push_tmp(g);
            flt_into(g, r, d);
            emit(g, "movsd %s, xmm%d", tmp_op(g, t), d);
            x = flt_some(g, l, d);
            emit(g, "%s xmm%d, %s", ins, x, tmp_op(g, t));
            g->tmp--;
        }
        return x;
    }
    default: return d;
    }
}

static void flt_into(N *g, Expr *e, int d) {
    int x = flt_some(g, e, d);
    if (x != d) emit(g, "movapd xmm%d, xmm%d", d, x);
}

/* e into xmm<d> (d >= 6: a variable's register) if it is such an expression.
   x = x op y works on x's register in place; anything else that reads
   xmm<d> is computed in xmm0 first. */
static bool flt_to(N *g, Expr *e, int d) {
    bool rd = false;
    if (!flt_tree(g, e, d, &rd)) return false;
    if (!rd) {
        flt_into(g, e, d);
        return true;
    }
    if (e->kind == EX_BINARY) {
        TokenKind o = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right, *y = NULL;
        bool rl = false, rr = false;
        flt_tree(g, l, d, &rl);
        flt_tree(g, r, d, &rr);
        char me[16];
        snprintf(me, sizeof me, "xmm%d", d);
        const char *lop = fleaf(g, l), *rop = fleaf(g, r);
        if (lop && !strcmp(lop, me) && !rr) y = r;
        else if ((o == TOK_PLUS || o == TOK_STAR) && rop && !strcmp(rop, me) && !rl) y = l;
        if (y) {
            const char *yop = fleaf(g, y);
            if (yop) {
                emit(g, "%s xmm%d, %s", ftree_ins(o), d, yop);
                return true;
            }
            if (g->fscratch < 4) {
                int s = 2 + g->fscratch++;
                int x = flt_some(g, y, s);
                g->fscratch--;
                emit(g, "%s xmm%d, xmm%d", ftree_ins(o), d, x);
                return true;
            }
        }
    }
    flt_into(g, e, 0);
    emit(g, "movsd xmm%d, xmm0", d);
    return true;
}

static void gen_flt(N *g, Expr *e) {
    if (g->subst && e == g->subst) {
        emit(g, "movsd xmm0, %s", g->subst_op);
        return;
    }
    if (is_value_comp(e) && !is_intlike(e->type)) { /* an int one is converted below */
        value_comp_scalar(g, e);
        return;
    }
    if (g->why) return;
    if (is_intlike(e->type)) { /* an int where a float is needed: convert */
        int64_t v;
        if (lit_int(e, &v)) {
            emit(g, "movsd xmm0, %s", fconst(g, is_u64(e->type) ? (double)(uint64_t)v : (double)v));
            return;
        }
        if (is_u64(e->type)) {
            gen_int(g, e);
            emit(g, "mov rcx, rax");
            emit(g, "call msrn_u64_to_f64");
            return;
        }
        const char *op = iop(g, e, false);
        if (op) {
            emit(g, "cvtsi2sd xmm0, %s", op);
            return;
        }
        gen_int(g, e);
        emit(g, "cvtsi2sd xmm0, rax");
        return;
    }
    if (!is_flt(e->type)) {
        unsupported_expr(g, e);
        return;
    }
    const char *op = fop(g, e);
    if (op) {
        emit(g, "movsd xmm0, %s", op);
        return;
    }
    bool rd = false;
    if ((e->kind == EX_BINARY || e->kind == EX_UNARY || e->kind == EX_CALL) && flt_tree(g, e, 0, &rd)) {
        flt_into(g, e, 0);
        return;
    }
    switch (e->kind) {
    case EX_UNARY:
        gen_flt(g, e->as.unary.operand);
        if (e->as.unary.op == TOK_MINUS) emit(g, "xorpd xmm0, [rel NEGMASK]");
        return;
    case EX_BINARY: {
        TokenKind op2 = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        Type *ot = e->as.binary.operand_type;
        if (is_get_or(e)) {
            gen_get_or_scalar(g, e);
            return;
        }
        if (is_coalesce(e)) {
            gen_coalesce_scalar(g, e);
            return;
        }
        if (is_u64(ot) && op2 == TOK_SLASH) {
            load2(g, l, r);
            emit(g, "mov rdx, rcx");
            emit(g, "mov rcx, rax");
            emit(g, "mov r8d, %d", e->line);
            emit(g, "call msrn_div_u64");
            return;
        }
        if (is_int(ot) && op2 == TOK_SLASH) { /* int / int is a float */
            load2(g, l, r);
            emit(g, "test rcx, rcx");
            emit(g, "jz L%d", panic_label(g, "division by zero", e->line));
            emit(g, "cvtsi2sd xmm0, rax");
            emit(g, "cvtsi2sd xmm1, rcx");
            emit(g, "divsd xmm0, xmm1");
            return;
        }
        if (!is_flt(ot)) {
            unsupported(g, e->line, "this operator on %s values", ot ? ot->name : "these");
            return;
        }
        switch (op2) {
        case TOK_PLUS:
        case TOK_MINUS:
        case TOK_STAR:
        case TOK_SLASH: {
            const char *ins = op2 == TOK_PLUS ? "addsd" : op2 == TOK_MINUS ? "subsd" : op2 == TOK_STAR ? "mulsd" : "divsd";
            const char *rop = fop(g, r), *lop = fop(g, l);
            if (rop) {
                gen_flt(g, l);
                emit(g, "%s xmm0, %s", ins, rop);
            } else if (lop && (op2 == TOK_PLUS || op2 == TOK_STAR)) { /* commutative: the simple side in place */
                gen_flt(g, r);
                emit(g, "%s xmm0, %s", ins, lop);
            } else if (!calls(l) && !calls(r) && g->fscratch < 3) { /* nothing to keep in order: r first, kept aside */
                int reg = 2 + g->fscratch++;
                if (!flt_to(g, r, reg)) {
                    gen_flt(g, r);
                    emit(g, "movsd xmm%d, xmm0", reg);
                }
                gen_flt(g, l);
                g->fscratch--;
                emit(g, "%s xmm0, xmm%d", ins, reg);
            } else {
                load2_flt(g, l, r);
                emit(g, "%s xmm0, xmm1", ins);
            }
            if (is_f32(ot)) round32(g);
            return;
        }
        case TOK_SLASHSLASH:
            load2_flt(g, l, r);
            emit(g, "call %s", is_f32(ot) ? "msrn_floordiv_f32" : "msrn_floordiv_f64");
            return;
        case TOK_PERCENT:
            load2_flt(g, l, r);
            emit(g, "call %s", is_f32(ot) ? "msrn_mod_f32" : "msrn_mod_f64");
            return;
        case TOK_STARSTAR:
            load2_flt(g, l, r);
            if (is_f32(ot)) {
                emit(g, "call msrn_pow_f32");
                return;
            }
            if (g->o->target != NT_WINDOWS) { /* the C library's pow takes the other convention: the runtime's wrapper */
                need_extern(g, "msrn_pow_f64");
                emit(g, "call msrn_pow_f64");
                return;
            }
            need_extern(g, "pow");
            emit(g, "call $pow");
            return;
        default: unsupported(g, e->line, "this operator on floats"); return;
        }
    }
    case EX_INDEX:
        if (is_tuple_part(e)) {
            field_load(g, e);
            return;
        }
        if (is_elem_index(e)) {
            VList *fv = fast_of(e);
            if (fv) {
                load_ek(g, elem_kind(e->type), fast_mem(g, fv, 0));
                return;
            }
            elem_read_addr(g, e);
            load_ek(g, elem_kind(e->type), "[rax]");
            return;
        }
        unsupported_expr(g, e);
        return;
    case EX_NAME:
    case EX_FIELD:
        if (is_field(e)) field_load(g, e);
        else unsupported_expr(g, e);
        return;
    case EX_COND: {
        int f = new_label(g), end = new_label(g);
        cond_jump(g, e->as.cond.cond, f, false);
        gen_flt(g, e->as.cond.then);
        emit(g, "jmp L%d", end);
        put_label(g, f);
        gen_flt(g, e->as.cond.els);
        put_label(g, end);
        return;
    }
    case EX_CALL:
    case EX_TRY: gen_call(g, e); return;
    default: unsupported_expr(g, e); return;
    }
}

/* Evaluate e as a value of type t (into rax or xmm0). */
static void gen_as(N *g, Expr *e, Type *t) {
    if (!is_flt(t)) {
        gen_int(g, e);
        return;
    }
    if (is_f32(t) && is_int(e->type) && !lit_int(e, &(int64_t){0})) { /* rounded once, straight from the integer */
        gen_int(g, e);
        if (is_u64(e->type)) {
            emit(g, "mov rcx, rax");
            emit(g, "call msrn_u64_to_f32");
        } else {
            emit(g, "cvtsi2ss xmm0, rax");
            emit(g, "cvtss2sd xmm0, xmm0");
        }
        return;
    }
    gen_flt(g, e);
    if (is_f32(t) && !is_f32(e->type)) round32(g);
}

/* ------------------------------------------------------------------ */
/* Calls                                                               */
/* ------------------------------------------------------------------ */

static const char *call_name(Expr *e) {
    Expr *c = e->as.call.callee;
    if (c && c->kind == EX_NAME) return c->as.name.name;
    if (c && c->kind == EX_FIELD) return c->as.field.name;
    return "this function";
}

static const char *fn_symbol(N *g, FnDecl *fn) {
    int i = 0;
    while (i < g->fns.len && g->fns.items[i] != fn) i++;
    if (i == g->fns.len) vec_push(&g->fns, fn);
    StrBuf sb = {0};
    sb_printf(&sb, "f%d_", i);
    for (const char *p = fn->name; *p; p++) {
        char ch = *p;
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
        sb_putc(&sb, ok ? ch : '_');
    }
    const char *s = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return s;
}

/* An int operand for a runtime call: a literal or local in place, anything
   else computed now into a stack slot (counted in *pushed). */
static const char *int_src(N *g, Expr *e, int *pushed) {
    const char *s = iop(g, e, false);
    if (s) return s;
    gen_int(g, e);
    int t = push_tmp(g);
    (*pushed)++;
    s = tmp_op(g, t);
    emit(g, "mov %s, rax", s);
    return s;
}

/* Arguments in the Windows x64 convention: the first four in rcx, rdx, r8,
   r9 or xmm0-xmm3 (by position), the rest on the stack above the 32-byte
   shadow space. A txt goes as the address of the caller's value (borrowed).
   A function returning txt gets the address of the result's temporary first
   (out). Arguments that aren't literals or locals are computed first, so
   later arguments can't disturb them. */
/* A method's receiver, passed as the hidden self argument (after out). */
enum { RECV_SELF = 1, RECV_MUT, RECV_PLACE, RECV_TV, RECV_BOX };
typedef struct {
    int mode; /* RECV_SELF: this method's own self; RECV_MUT: a variable or element to change;
                 RECV_PLACE: one only read; RECV_TV: a value computed before the arguments */
    Expr *e;
    TV tv;
} Recv;

static void place_read_addr(N *g, Expr *e);

static void read_place_addr(N *g, Expr *place);
static bool read_place_ok(N *g, Expr *e, int depth);
static bool lend_ok(N *g, Expr *e);
static bool has_call(Expr *e);

/* A place nothing in a call can change or free (the C backend's fixed_name):
   rooted at an immutable local or a parameter, through struct fields, tuple
   parts and list elements (indexes without calls), or self in a method that
   doesn't change self. Callers of methods that change their receiver copy
   anything else first, so a parameter is out of the callee's reach. */
static bool fixed_place(N *g, Expr *e) {
    switch (e->kind) {
    case EX_FIELD:
        return e->as.field.object->type && e->as.field.object->type->kind == TY_STRUCT && fixed_place(g, e->as.field.object);
    case EX_INDEX:
        return e->as.index.index->kind != EX_RANGE && e->as.index.object->type &&
               (e->as.index.object->type->kind == TY_LIST || e->as.index.object->type->kind == TY_TUPLE) &&
               !has_call(e->as.index.index) && fixed_place(g, e->as.index.object);
    case EX_NAME: {
        if (e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD) return g->fn && g->fn->owner && !g->fn->is_mutating;
        if (e->as.name.ref != REF_LOCAL) return false;
        Local *l = e->as.name.local;
        return l && !l->is_var && !l->by_ref && !l->take && !l->sink;
    }
    default: return false;
    }
}
static int pass_args(N *g, Expr **args, Type **types, const bool *var, int n, const TV *out, const Recv *recv) {
    const bool *sink = g->sink_of; /* kept parameters: their arguments are passed owned */
    g->sink_of = NULL;
    bool borrow = g->borrow_args;
    g->borrow_args = false;
    bool pin_args = g->changes_recv && recv;
    g->changes_recv = false;
    const char **src = arena_alloc(g->arena, sizeof(char *) * (size_t)(n + 1));
    memset(src, 0, sizeof(char *) * (size_t)(n + 1));
    TV *tv = arena_alloc(g->arena, sizeof(TV) * (size_t)(n + 1));
    int pushed = 0, shift = (out ? 1 : 0) + (recv ? 1 : 0), nwb = 0;
    /* the slots of numbers passed as var come first: they outlive the others
       (write_back frees them after the call) */
    int *wslot = arena_alloc(g->arena, sizeof(int) * (size_t)(n + 1));
    for (int i = 0; i < n; i++)
        if (var && var[i] && !mkind(types[i])) {
            wslot[i] = push_tmp(g);
            push_tmp(g);
            nwb++;
        }
    for (int i = 0; i < n && !g->why; i++) {
        if (var && var[i] && !mkind(types[i])) { /* a var number: the address of a word slot holding it */
            VarWB wb = {NULL, wslot[i], wslot[i] + 1, elem_kind(types[i])};
            bool f = is_flt(types[i]);
            Expr *a = args[i];
            Home *h = a->kind == EX_NAME && a->as.name.ref == REF_LOCAL ? home_of(g, a->as.name.local) : NULL;
            if (h && !h->mk) {
                wb.key = h->key;
                emit(g, f ? "movsd xmm5, %s" : "mov rax, %s", home_op(g, h));
            } else {
                if (!lvalue_addr(g, a)) return 0;
                emit(g, "mov %s, rax", tmp_op(g, wb.a));
                load_ek(g, wb.ek, "[rax]");
                if (f) emit(g, "movsd xmm5, xmm0");
            }
            emit(g, f ? "movsd %s, xmm5" : "mov %s, rax", tmp_op(g, wb.w));
            vec_push(&g->wbs, wb);
            int t = push_tmp(g);
            pushed++;
            src[i] = tmp_op(g, t);
            emit(g, "lea rax, [rbp-%d]", g->locals_top + 8 * wb.w);
            emit(g, "mov %s, rax", src[i]);
            continue;
        }
        if (var && var[i]) { /* var: the address of the caller's variable */
            if (!lvalue_addr(g, args[i])) return 0;
            int t = push_tmp(g);
            pushed++;
            src[i] = tmp_op(g, t);
            emit(g, "mov %s, rax", src[i]);
            continue;
        }
        if (mkind(types[i]) && (borrow || fixed_place(g, args[i])) && !(sink && sink[i]) && args[i]->kind != EX_NAME && args[i]->type == types[i] &&
            lend_ok(g, args[i])) { /* xs[i], p.f: passed where it is (the callee only reads it), as C does */
            read_place_addr(g, args[i]);
            int t = push_tmp(g);
            pushed++;
            emit(g, "mov %s, rax", tmp_op(g, t));
            TV b = {TV_PARAM, g->locals_top + 8 * t, 0, false, mkind(types[i]), 0, false};
            tv[i] = b;
            for (int j = i + 1; j < n; j++) tv[i] = stable(g, tv[i], args[j]);
            continue;
        }
        if (mkind(types[i])) {
            tv[i] = gen_as_mk(g, args[i], mkind(types[i]));
            if (pin_args) tv[i] = pin(g, tv[i]);
            for (int j = i + 1; j < n; j++) tv[i] = stable(g, tv[i], args[j]);
            if (sink && sink[i]) { /* +1 now (a temporary or a variable at its last use already is); emptied after the call */
                own(g, tv[i]);
                vec_push(&g->sinks, tv[i]);
            }
            continue;
        }
        bool f = is_flt(types[i]);
        src[i] = f ? (is_flt(args[i]->type) ? fop(g, args[i]) : NULL) : iop(g, args[i], false);
        if (!src[i] && i == n - 1 && (!recv || recv->mode == RECV_SELF) && i + shift < 4) {
            /* the last argument, in a register: it can stay in rax / xmm0
               (moving the others into place doesn't touch them, and self
               is read from its home) */
            gen_as(g, args[i], types[i]);
            src[i] = f ? "xmm0" : "rax";
            continue;
        }
        if (!src[i]) {
            gen_as(g, args[i], types[i]);
            int t = push_tmp(g);
            pushed++;
            src[i] = tmp_op(g, t);
            emit(g, f ? "movsd %s, xmm0" : "mov %s, rax", src[i]);
        }
    }
    const char *self_src = NULL; /* like C, a receiver that names a place is found after the arguments */
    if (recv && !g->why) {
        if (recv->mode == RECV_SELF) {
            self_src = home_op(g, home_of(g, g->fn));
        } else {
            if (recv->mode == RECV_MUT) {
                if (!lvalue_addr(g, recv->e)) return 0;
            } else if (recv->mode == RECV_PLACE) {
                place_read_addr(g, recv->e);
            } else {
                tv_addr(g, recv->tv, "rax");
                if (recv->mode == RECV_BOX) { /* an interface value: the struct inside its box */
                    emit(g, "mov rax, qword [rax]");
                    emit(g, "add rax, 24");
                }
            }
            int t = push_tmp(g);
            pushed++;
            self_src = tmp_op(g, t);
            emit(g, "mov %s, rax", self_src);
        }
    }
    if (n + shift > g->stack_args) g->stack_args = n + shift;
    for (int i = 0; i < n; i++) {
        int pos = i + shift;
        if (pos < 4) continue;
        if (mkind(types[i]) && !(var && var[i])) {
            tv_addr(g, tv[i], "rax");
            emit(g, "mov qword [rsp+%d], rax", 8 * pos);
        } else if (is_flt(types[i]) && !(var && var[i])) {
            emit(g, "movsd xmm5, %s", src[i]);
            emit(g, "movsd qword [rsp+%d], xmm5", 8 * pos);
        } else {
            emit(g, "mov rax, %s", src[i]);
            emit(g, "mov qword [rsp+%d], rax", 8 * pos);
        }
    }
    for (int k = 0; k < n; k++) {
        int i = n > 0 && src[n - 1] && (!strcmp(src[n - 1], "rax") || !strcmp(src[n - 1], "xmm0")) ? (k + n - 1) % n : k; /* a last argument in rax / xmm0 goes first */
        int pos = i + shift;
        if (pos >= 4) continue;
        if (mkind(types[i]) && !(var && var[i])) tv_addr(g, tv[i], ARG_I[pos]);
        else if (is_flt(types[i]) && !(var && var[i])) emit(g, "movsd xmm%d, %s", pos, src[i]);
        else emit(g, "mov %s, %s", ARG_I[pos], src[i]);
    }
    if (recv) emit(g, "mov %s, %s", ARG_I[out ? 1 : 0], self_src);
    if (out) tv_addr(g, *out, "rcx");
    g->tmp -= pushed;
    return nwb;
}

/* Right after the call: the numbers passed as var go back where they came
   from (the newest nwb entries of g->wbs). rax and xmm0 (the result) are kept. */
static void write_back(N *g, int nwb) {
    for (int j = g->wbs.len - nwb; j < g->wbs.len; j++) {
        VarWB *wb = &g->wbs.items[j];
        bool f = ek_flt(wb->ek);
        const char *w = tmp_op(g, wb->w);
        if (wb->key) {
            Home *h = home_of(g, wb->key);
            if (f) {
                emit(g, "movsd xmm4, %s", w);
                emit(g, "movsd %s, xmm4", home_op(g, h));
            } else {
                emit(g, "mov rcx, %s", w);
                emit(g, "mov %s, rcx", home_op(g, h));
            }
            continue;
        }
        emit(g, "mov r11, %s", tmp_op(g, wb->a));
        if (f) {
            emit(g, "movsd xmm4, xmm0");
            emit(g, "movsd xmm0, %s", w);
            store_ek(g, wb->ek, "[r11]");
            emit(g, "movsd xmm0, xmm4");
        } else {
            emit(g, "mov rcx, %s", w);
            store_ek(g, wb->ek, "[r11]");
        }
    }
    g->wbs.len -= nwb;
    g->tmp -= 2 * nwb;
}

static bool is_root_name(Expr *t);

/* A variable, a field or element of one... (something with an address) */
static bool is_place(Expr *e) {
    if (field_boxed(e)) return false; /* read out of a box: a value */
    if (is_root_name(e)) return true;
    if (e->kind == EX_FIELD && is_field(e)) return is_place(e->as.field.object);
    if (is_tuple_part(e)) return is_place(e->as.index.object);
    if (is_elem_index(e)) return is_place(e->as.index.object);
    return false;
}

/* ---- errors ----
   Leaving the function with the pending error (msrn_err / msrn_failing set):
   a stub at the end of the function that releases the temporaries holding
   a reference right now, then takes the normal way out (the epilogue
   releases the locals). In a function that can't fail (top-level code,
   main without !) the error ends the program instead, as in C. */
static void run_defers(N *g, int from, bool keep);
static int exit_label(N *g);
static int fail_stub(N *g) {
    int l = new_label(g);
    if (g->inl_fn) { /* in an inlined body: its temporaries, released and emptied (the caller's frame goes on),
                        then its end, where the call's own check takes the error on */
        sb_printf(&g->cold, "L%d:\n", l);
        for (int k = g->tt - 1; k >= g->inl_tt; k--) {
            if (!g->tlive.items[k]) continue;
            if (mk_rc(g->tkind.items[k])) sb_printf(&g->cold, "    lea rcx, %s\n    call %s\n", temp_addr(g, k), release_name(g, g->tkind.items[k]));
            for (int b = 0; b < mk_size(g->tkind.items[k]); b += 8) sb_printf(&g->cold, "    mov qword [rbp-TQ%d_%d+%d], 0\n", g->fn_id, k, b);
        }
        sb_printf(&g->cold, "    jmp L%d\n", g->inl_end);
        return l;
    }
    if (g->defers.len) { /* deferred blocks run on the way out: generated here, jumped over */
        int over = new_label(g);
        emit(g, "jmp L%d", over);
        put_label(g, l);
        for (int k = g->tt - 1; k >= 0; k--)
            if (g->tlive.items[k] && mk_rc(g->tkind.items[k])) {
                emit(g, "lea rcx, %s", temp_addr(g, k));
                call_release(g, g->tkind.items[k]);
            }
        TV slot = new_temp(g, MK_TXT); /* the pending error, while they run */
        tv_addr(g, slot, "rcx");
        emit(g, "call msrn_err_stash");
        run_defers(g, 0, false);
        tv_addr(g, slot, "rcx");
        emit(g, "call msrn_err_unstash");
        if (can_fail(g->fn)) emit(g, "jmp L%d", exit_label(g));
        else emit(g, "call msrn_fail_exit");
        put_label(g, over);
        return l;
    }
    sb_printf(&g->cold, "L%d:\n", l);
    if (!can_fail(g->fn)) {
        sb_puts(&g->cold, "    call msrn_fail_exit\n");
        return l;
    }
    for (int k = g->tt - 1; k >= 0; k--)
        if (g->tlive.items[k] && mk_rc(g->tkind.items[k]))
            sb_printf(&g->cold, "    lea rcx, %s\n    call %s\n", temp_addr(g, k), release_name(g, g->tkind.items[k]));
    sb_printf(&g->cold, "    jmp L%d\n", exit_label(g));
    return l;
}

/* Right after calling a function that can fail: on failure, go to the
   except block handling this call, or pass the error up (try). */
static void fail_check(N *g, Expr *call) {
    if (call != g->except_call) {
        int l = fail_stub(g);
        cmp_failing(g);
        emit(g, "jne L%d", l);
        return;
    }
    cmp_failing(g);
    emit(g, "jne L%d", g->except_label);
    g->except_live.len = 0; /* what the except block must release first */
    for (int k = g->except_tt; k < g->tt; k++)
        if (g->tlive.items[k]) {
            vec_push(&g->except_live, k);
            vec_push(&g->except_live, g->tkind.items[k]);
        }
}

/* Is t laid out in memory as C lays it out? Numbers and bools are; a struct
   is when each field is a word (8-byte numbers, or such structs), since this
   backend gives every field a word and C packs smaller ones. */
static bool c_layout(Type *t) {
    if (is_scalar(t)) return true;
    if (!is_struct(t)) return false;
    FieldList *fl = &((StructDecl *)t->decl)->fields;
    for (int f = 0; f < fl->len; f++) {
        Type *ft = fl->items[f].type;
        if (is_struct(ft) ? !c_layout(ft) : !(is_scalar(ft) && elem_size(elem_kind(ft)) == 8)) return false;
    }
    return true;
}

/* The standard library's functions written in C (extern "msr_..." in lib/),
   which runtime/native_rt.c wraps as msrn_lib_<name> with txt passed and
   returned by address, like Messer functions. */
static bool lib_fn(const char *c) {
    static const char *names[] = {
        "msr_fs_read", "msr_fs_write", "msr_fs_remove", "msr_fs_exists", "msr_native_ok", "msr_native_error",
        "msr_random_seed", "msr_random_float", "msr_random_between", "msr_random_secure", "msr_random_token", "msr_random_secure_between", "msr_arg_count", "msr_arg", "msr_getenv",
        "msr_exit", "msr_txt_find", "msr_txt_find_byte", "msr_txt_byte_len", "msr_txt_bytes", "msr_txt_view", "msr_txt_share", "msr_parse_int",
        "msr_parse_float", "msr_time_now", "msr_time_sleep", "msr_eprint", "msr_time_offset", "msr_os_list", "msr_os_is_dir",
        "msr_os_is_file", "msr_os_size", "msr_os_mtime", "msr_os_mkdir", "msr_os_rmdir", "msr_os_rename", "msr_os_cwd",
        "msr_os_chdir", "msr_os_run", "msr_os_output", "msr_os_name", "msr_os_arch", "msr_io_write_raw", "msr_io_read_stdin", "msr_os_writable", "msr_txt_byte_at", "msr_json_ws", "msr_json_str_end",
        "msr_json_num_end", "msr_json_unescape", "msr_json_quote",
        "msr_re_check", "msr_re_find", "msr_re_ncaps", "msr_re_cap", "msr_re_group_index", "msr_re_escape",
        "msr_os_run_args", "msr_os_output_args", "msr_txt_of_byte", "msr_txt_hex", "msr_txt_crc32", "msr_txt_same",
        "msr_bytes_put_int", "msr_bytes_get_int", "msr_bytes_put_float", "msr_bytes_get_float", "msr_term_is_tty", "msr_term_size",
        "msr_term_read_key", "msr_term_write", "msr_os_abs", "msr_os_exe", "msr_c_strtod", "msr_c_fmt_g",
        "msr_os_run_to", "msr_os_setenv", "msr_os_temp_path", "msr_os_make_exe"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcmp(c, names[i])) return true;
    return !strncmp(c, "msr_net_", 8) || !strncmp(c, "msr_crypto_", 11) || !strncmp(c, "msr_sqlite_", 11) ||
           !strncmp(c, "msr_z_", 6); /* each has its msrn_lib_ wrapper */
}

/* A call of a Messer or extern function. A txt result comes back in a new
   temporary (returned); other results in rax / xmm0. */
static TV gen_fn_call(N *g, Expr *e) {
    TV none = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    FnDecl *fn = e->as.call.fn;
    int n = e->as.call.args.len;
    if (!fn) {
        unsupported(g, e->line, "calling %s", call_name(e));
        return none;
    }
    Recv rv = {0, NULL, {0}}, *recv = NULL;
    if (e->as.call.kind == CALL_METHOD) {
        Expr *r = e->as.call.receiver;
        if (!fn->owner || (r && !is_struct(r->type))) {
            unsupported(g, e->line, "calling %s", call_name(e));
            return none;
        }
        if (!r) {
            rv.mode = RECV_SELF;
        } else if (fn->is_mutating) {
            rv.mode = RECV_MUT;
            rv.e = r;
        } else if (is_place(r)) {
            rv.mode = RECV_PLACE;
            rv.e = r;
        } else {
            rv.mode = RECV_TV;
            rv.tv = gen_managed(g, r);
        }
        recv = &rv;
    }
    Expr **args = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
    Type **types = arena_alloc(g->arena, sizeof(Type *) * (size_t)(n + 1));
    bool *var = arena_alloc(g->arena, sizeof(bool) * (size_t)(n + 1));
    bool any_txt = mkind(ret_of(fn)) != MK_NONE;
    for (int i = 0; i < n; i++) {
        Param *p = &fn->params.items[i];
        args[i] = e->as.call.args.items[i].value;
        types[i] = p->local ? p->local->type : args[i]->type;
        var[i] = p->is_var;
        if (!is_value(types[i]) || (p->is_var && !mkind(types[i]) && !is_scalar(types[i]))) {
            unsupported(g, args[i]->line, p->is_var ? "var parameters of type %s" : "passing %s values", types[i]->name);
            return none;
        }
        any_txt |= mkind(types[i]) != MK_NONE;
    }
    if (ret_of(fn)->kind != TY_VOID && !is_value(ret_of(fn))) {
        unsupported(g, e->line, "functions that return %s", fn->ret->name);
        return none;
    }
    if (fn->is_extern) {
        const char *c = fn->c_name;
        if (!strcmp(c, "sqrt") && n == 1) { /* one instruction, same result as the C function */
            gen_flt(g, args[0]);
            emit(g, "sqrtsd xmm0, xmm0");
            return none;
        }
        if (!strcmp(c, "isnan") && n == 1) {
            gen_flt(g, args[0]);
            emit(g, "ucomisd xmm0, xmm0");
            emit(g, "setp al");
            emit(g, "movzx eax, al");
            return none;
        }
        if (!strcmp(c, "isinf") && n == 1) {
            gen_flt(g, args[0]);
            emit(g, "andpd xmm0, [rel ABSMASK]");
            emit(g, "ucomisd xmm0, %s", fconst(g, __builtin_inf()));
            emit(g, "sete al");
            emit(g, "setnp cl");
            emit(g, "and al, cl");
            emit(g, "movzx eax, al");
            return none;
        }
        if (!strncmp(c, "msr_", 4) && lib_fn(c)) { /* the standard library's C functions: runtime wrappers */
            const char *w = F(g, "msrn_lib_%s", c + 4);
            need_extern(g, w);
            TV r = none, *out = NULL;
            if (mkind(ret_of(fn))) {
                r = new_temp(g, mkind(ret_of(fn)));
                out = &r;
            }
            g->borrow_args = true; /* the library only reads its arguments: places pass by address, uncounted */
            pass_args(g, args, types, var, n, out, NULL);
            if (!strcmp(c, "msr_txt_byte_len")) { /* s at rcx: its length field */
                emit(g, "mov eax, dword [rcx+8]");
                return r;
            }
            if (!strcmp(c, "msr_txt_view")) {
                /* msr_txt_view inline (out at rcx, s at rdx, a in r8, b in r9):
                   a clamped to >= 0, b to <= len and >= a; the view shares s's
                   buffer uncounted (back + a when s has one) */
                emit(g, "xor eax, eax");
                emit(g, "test r8, r8");
                emit(g, "cmovs r8, rax");
                emit(g, "mov eax, dword [rdx+8]");
                emit(g, "cmp r9, rax");
                emit(g, "cmovg r9, rax");
                emit(g, "cmp r9, r8");
                emit(g, "cmovl r9, r8");
                emit(g, "mov rax, qword [rdx]");
                emit(g, "add rax, r8");
                emit(g, "mov qword [rcx], rax");
                emit(g, "sub r9d, r8d");
                emit(g, "mov eax, dword [rdx+12]");
                emit(g, "lea r10d, [rax+r8]");
                emit(g, "test eax, eax");
                emit(g, "cmovz r10d, eax");
                emit(g, "shl r10, 32"); /* len and back in one store: the copy that reads them as one word forwards from it */
                emit(g, "or r9, r10");
                emit(g, "mov qword [rcx+8], r9");
                return r;
            }
            emit(g, "call %s", w);
            if (is_bool(fn->ret)) emit(g, "movzx eax, al");
            return r;
        }
        if (!strncmp(c, "msr_", 4) || any_txt) {
            unsupported(g, e->line, "the library function %s", fn->name);
            return none;
        }
        for (int i = 0; i <= n; i++) { /* C reads structs behind a pointer with its own layout */
            Type *t = i < n ? types[i] : fn->ret;
            if (is_ptr(t) && !c_layout(t->elem)) {
                unsupported(g, e->line, "passing ptr[%s] to C (its fields aren't laid out as C lays them out)", t->elem->name);
                return none;
            }
        }
        pass_args(g, args, types, var, n, NULL, NULL);
        if (g->o->target != NT_WINDOWS) {
            const char *w = c_shim(g, c, types, n, fn->ret);
            need_extern(g, w);
            emit(g, "call %s", w);
        } else {
            need_extern(g, c);
            emit(g, "call $%s", c);
        }
        if (is_bool(fn->ret)) emit(g, "movzx eax, al");
        if (is_narrow(fn->ret)) fit(g, fn->ret, false, NULL, e->line);
        if (is_f32(fn->ret)) emit(g, "cvtss2sd xmm0, xmm0");
        return none;
    }
    if (inl_marked(g, e) && !g->inl_fn) {
        TV r = none; /* a counted result: where the body's return puts it, as a call's would */
        if (mkind(ret_of(fn))) {
            if (g->out_into == e) {
                r = g->out_tv;
                g->out_into = NULL;
                g->out_used = true;
            } else {
                r = new_temp(g, mkind(ret_of(fn)));
            }
        }
        gen_inline(g, e, fn, args, types, var, n, r);
        if (can_fail(fn)) fail_check(g, e); /* the body ends as a call returns: failing or not */
        return r;
    }
    const char *sym = fn_symbol(g, fn);
    bool *sink = NULL; /* own.c: kept parameters take their argument over */
    for (int i = 0; i < n && (e->as.call.kind == CALL_FN || e->as.call.kind == CALL_METHOD); i++) {
        Local *pl = fn->params.items[i].local;
        if (pl && pl->sink) {
            if (!sink) sink = arena_alloc(g->arena, sizeof(bool) * (size_t)(n + 1));
            sink[i] = true;
        }
    }
    int sm = g->sinks.len;
    bool lends = !fn->is_mutating; /* nothing of the caller's can change during the call */
    for (int i = 0; i < n; i++) lends &= !var[i];
    if (mkind(ret_of(fn))) {
        TV r;
        if (g->out_into == e) { /* the result goes straight into a new variable (store_call_into) */
            r = g->out_tv;
            g->out_into = NULL;
            g->out_used = true;
        } else {
            r = new_temp(g, mkind(ret_of(fn)));
        }
        g->sink_of = sink;
        g->borrow_args = lends;
        g->changes_recv = fn->is_mutating;
        int nwb = pass_args(g, args, types, var, n, &r, recv);
        emit(g, "call %s", sym);
        for (int k = sm; k < g->sinks.len; k++) moved(g, g->sinks.items[k]);
        g->sinks.len = sm;
        write_back(g, nwb);
        if (can_fail(fn)) fail_check(g, e);
        return r;
    }
    g->sink_of = sink;
    g->borrow_args = lends;
    g->changes_recv = fn->is_mutating;
    int nwb = pass_args(g, args, types, var, n, NULL, recv);
    emit(g, "call %s", sym);
    for (int k = sm; k < g->sinks.len; k++) moved(g, g->sinks.items[k]);
    g->sinks.len = sm;
    write_back(g, nwb);
    if (can_fail(fn)) fail_check(g, e);
    return none;
}

/* ---- function values ----
   A function value is a pointer to a closure (runtime/native_rt.c): a
   reference count, the descriptor of its captured values, its code, then the
   captured values. The code is a function like any other, called with the
   closure's address in r10 (not an argument register, so a named function
   can be the code of a closure as it is). A lambda copies the variables it
   uses into a new closure when it's made; one that uses none, and a named
   function, is a static closure that is never counted. */

static int fn_index(N *g, FnDecl *fn) {
    fn_symbol(g, fn);
    int i = 0;
    while (g->fns.items[i] != fn) i++;
    return i;
}

static bool has_sink(FnDecl *fn) {
    for (int k = 0; k < fn->params.len; k++)
        if (fn->params.items[k].local && fn->params.items[k].local->sink) return true;
    return false;
}

/* The static closure of a function: its label. */
static const char *static_closure(N *g, FnDecl *fn) {
    int i = fn_index(g, fn);
    bool have = false;
    for (int k = 0; k < g->fvs.len; k++) have |= g->fvs.items[k] == i;
    if (!have) vec_push(&g->fvs, i);
    return F(g, "FV%d", i);
}

/* A lambda's captured values, laid out like a tuple (registry number, or -1). */
static int caps_id(N *g, Expr *lam) {
    int nc = lam->as.lambda.captures.len;
    static Vec(Expr *) seen;
    static Vec(Type *) made;
    for (int i = 0; i < seen.len; i++)
        if (seen.items[i] == lam) return struct_id(made.items[i]);
    Type *t = arena_alloc(g->arena, sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_TUPLE;
    t->name = "captures";
    t->nelems = nc;
    t->elems = arena_alloc(g->arena, sizeof(Type *) * (size_t)(nc + 1));
    for (int i = 0; i < nc; i++) t->elems[i] = lam->as.lambda.captures.items[i]->type;
    vec_push(&seen, lam);
    vec_push(&made, t);
    return struct_id(t);
}

static Expr *lambda_of(N *g, FnDecl *fn) {
    for (int i = 0; i < g->lams.len; i++)
        if (g->lams.items[i]->as.lambda.fn == fn) return g->lams.items[i];
    return NULL;
}

/* Can a function of this type be called here? */
static bool fn_type_ok(N *g, Type *ft, int line) {
    for (int i = 0; i < ft->nelems; i++)
        if (!is_value(ft->elems[i])) {
            unsupported(g, line, "function values that take %s", ft->elems[i]->name);
            return false;
        }
    Type *r = ft->elem && ft->elem->kind == TY_RESULT ? ft->elem->elem : ft->elem;
    if (r && r->kind != TY_VOID && !is_value(r)) {
        unsupported(g, line, "function values that return %s", ft->elem->name);
        return false;
    }
    return true;
}

static TV gen_fnv(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, MK_FN, 0, false};
    if (g->why) return none;
    if (!fn_type_ok(g, e->type, e->line)) return none;
    if (e->kind == EX_NAME && e->as.name.ref == REF_FN) { /* a named function: its static closure */
        FnDecl *fn = e->as.name.fn;
        if (!fn || fn->is_extern || fn->owner) {
            unsupported(g, e->line, "using %s as a value", e->as.name.name);
            return none;
        }
        TV t = new_temp(g, MK_FN);
        emit(g, "lea rax, [rel %s]", static_closure(g, fn));
        emit(g, "mov qword %s, rax", temp_addr(g, t.k));
        return t;
    }
    if (e->kind == EX_LAMBDA) {
        FnDecl *fn = e->as.lambda.fn;
        bool have = false;
        for (int i = 0; i < g->lams.len; i++) have |= g->lams.items[i] == e;
        if (!have) vec_push(&g->lams, e);
        int nc = e->as.lambda.captures.len;
        TV t = new_temp(g, MK_FN);
        if (!nc) {
            emit(g, "lea rax, [rel %s]", static_closure(g, fn));
            emit(g, "mov qword %s, rax", temp_addr(g, t.k));
            return t;
        }
        int id = caps_id(g, e);
        if (id < 0) {
            unsupported(g, e->line, "lambdas that capture these values");
            return none;
        }
        emit(g, "lea rcx, [rel %s]", fn_symbol(g, fn));
        emit(g, "lea rdx, [rel SD%d]", id);
        emit(g, "call msrn_fn_new");
        emit(g, "mov qword %s, rax", temp_addr(g, t.k));
        for (int k = 0; k < nc && !g->why; k++) { /* each captured variable, copied in */
            Local *l = e->as.lambda.captures.items[k];
            Home *h = home_of(g, l);
            int off = 24 + sts.items[id].off[k];
            if (!h) {
                unsupported(g, e->line, "capturing '%s'", l->name);
                return none;
            }
            if (h->mk) {
                give(g, home_tv(h), F(g, "mov r11, qword %s\n    add r11, %d", temp_addr(g, t.k), off));
            } else {
                emit(g, "mov r11, qword %s", temp_addr(g, t.k));
                if (h->isf && h->reg >= 0) {
                    emit(g, "movsd qword [r11+%d], %s", off, home_op(g, h));
                } else {
                    emit(g, "mov rax, %s", home_op(g, h));
                    emit(g, "mov qword [r11+%d], rax", off);
                }
            }
        }
        return t;
    }
    if (e->kind == EX_CALL && e->as.call.kind == CALL_VALUE) return gen_value_call(g, e);
    return gen_struct(g, e); /* variables, fields, elements, f() results, a if c else b */
}

/* f(x) where f is a function value: the closure in r10, then a call of its code. */
static TV gen_value_call(N *g, Expr *e) {
    Expr *callee = e->as.call.callee;
    Type *ft = callee->type;
    bool fails = ft->elem->kind == TY_RESULT;
    Type *rt = fails ? ft->elem->elem : ft->elem;
    TV none = {TV_STATIC, 0, 0, false, mkind(rt) ? mkind(rt) : MK_TXT, 0, false};
    int n = e->as.call.args.len;
    if (!fn_type_ok(g, ft, e->line)) return none;
    Expr **args = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) args[i] = e->as.call.args.items[i].value;
    TV f = gen_fnv(g, callee); /* first, as in C */
    for (int i = 0; i < n; i++) f = stable(g, f, args[i]);
    TV r = none, *out = NULL;
    if (mkind(rt)) {
        r = new_temp(g, mkind(rt));
        out = &r;
    }
    pass_args(g, args, ft->elems, NULL, n, out, NULL);
    if (g->why) return none;
    tv_addr(g, f, "r10");
    emit(g, "mov r10, qword [r10]");
    emit(g, "call qword [r10+16]");
    if (fails) fail_check(g, e);
    return r;
}

/* xs.map(f), xs.filter(f), xs.any(f), xs.all(f): a loop that calls f on
   each element (borrowed from the list). map and filter give a new list;
   any and all leave 1 or 0 in rax. */
static TV gen_map(N *g, Expr *e) {
    TV none = {TV_STATIC, 0, 0, false, MK_LIST, 0, false};
    Builtin b = e->as.call.builtin;
    Expr *recv = e->as.call.receiver, *f = e->as.call.args.items[0].value;
    Type *lt = recv ? recv->type : NULL, *ft = f->type;
    if (!is_list(lt) || !is_fnv(ft) || ft->elem->kind == TY_RESULT || (b == BI_MAP && !is_list(e->type))) {
        unsupported(g, e->line, "%s(...)", call_name(e));
        return none;
    }
    if (!fn_type_ok(g, ft, e->line)) return none;
    int ek = elem_kind(lt->elem), size = elem_size(ek);
    int rek = b == BI_MAP ? elem_kind(ft->elem) : ek;
    TV xs = stable(g, gen_list(g, recv), f);
    TV fv = gen_fnv(g, f);
    TV out = none, r = none;
    if (b == BI_MAP || b == BI_FILTER) out = new_temp(g, MK_LIST);
    bool managed_r = b == BI_MAP && ek_mk(rek);
    if (managed_r) r = new_temp(g, ek_mk(rek)); /* each call's result, moved into the list */
    const char *it = tmp_op(g, push_tmp(g));
    const char *sav = tmp_op(g, push_tmp(g));
    const char *acc = tmp_op(g, push_tmp(g));
    int top = new_label(g), next = new_label(g), end = new_label(g);
    emit(g, "mov qword %s, 0", it);
    if (b == BI_ANY || b == BI_ALL) emit(g, "mov qword %s, %d", acc, b == BI_ALL);
    put_loop_label(g, top);
    tv_addr(g, xs, "rax");
    emit(g, "mov rax, qword [rax]");
    emit(g, "test rax, rax");
    emit(g, "jz L%d", end);
    emit(g, "mov rcx, %s", it);
    emit(g, "cmp rcx, qword [rax+8]");
    emit(g, "jge L%d", end);
    emit(g, "imul rcx, rcx, %d", size);
    emit(g, "lea rax, [rax+rcx+32]");
    int shift = managed_r ? 1 : 0;
    if (ek_mk(ek)) {
        emit(g, "mov %s, rax", ARG_I[shift]);
    } else {
        load_ek(g, ek, "[rax]");
        if (ek_flt(ek)) emit(g, "movsd xmm%d, xmm0", shift);
        else emit(g, "mov %s, rax", ARG_I[shift]);
    }
    if (managed_r) tv_addr(g, r, "rcx");
    tv_addr(g, fv, "r10");
    emit(g, "mov r10, qword [r10]");
    emit(g, "call qword [r10+16]");
    if (b == BI_MAP) {
        if (!managed_r) emit(g, ek_flt(rek) ? "movsd %s, xmm0" : "mov %s, rax", sav);
        tv_addr(g, out, "rcx");
        push_slot(g, rek);
        if (managed_r) {
            emit(g, "mov r11, rax");
            copy_to_r11(g, r);
            empty_slot(g, r.k); /* moved into the list */
        } else if (ek_flt(rek)) {
            emit(g, "movsd xmm0, %s", sav);
            store_ek(g, rek, "[rax]");
        } else {
            emit(g, "mov rcx, %s", sav);
            store_ek(g, rek, "[rax]");
        }
    } else if (b == BI_FILTER) {
        emit(g, "test al, al");
        emit(g, "jz L%d", next);
        tv_addr(g, out, "rcx");
        push_slot(g, ek);
        emit(g, "mov r11, rax");
        tv_addr(g, xs, "r10");
        emit(g, "mov r10, qword [r10]");
        emit(g, "mov rcx, %s", it);
        emit(g, "imul rcx, rcx, %d", size);
        emit(g, "lea r10, [r10+rcx+32]");
        copy_val(g, ek);
    } else {
        emit(g, "test al, al");
        emit(g, b == BI_ANY ? "jz L%d" : "jnz L%d", next);
        emit(g, "mov qword %s, %d", acc, b == BI_ANY);
        emit(g, "jmp L%d", end);
    }
    put_label(g, next);
    emit(g, "inc qword %s", it);
    emit(g, "jmp L%d", top);
    put_label(g, end);
    if (b == BI_ANY || b == BI_ALL) emit(g, "mov rax, %s", acc);
    g->tmp -= 3;
    return out;
}
/* ---- interfaces ----
   An interface value is a pointer to a counted box (runtime/native_rt.c):
   the same header as a closure (rc, the struct's descriptor, then the
   vtable), then a copy of the struct. The vtable is the struct's own
   methods in the interface's order: a method already takes self as an
   address, and self is the box + 24, so no thunks are needed; the vtable
   is found again at [self - 8]. */

/* The vtable of struct type st as interface id: its label. */
static const char *vtable(N *g, Type *st, IfaceDecl *id, int line) {
    for (int i = 0; i + 1 < g->vt_keys.len; i += 2)
        if (g->vt_keys.items[i] == st && g->vt_keys.items[i + 1] == id) return F(g, "VT%d", i / 2);
    int n = g->vt_keys.len / 2;
    StructDecl *sd = st->decl;
    sb_printf(&g->vts, "VT%d: dq ", n);
    for (int k = 0; k < id->methods.len; k++) {
        FnDecl *m = id->methods.items[k], *have = NULL;
        for (int j = 0; j < sd->methods.len; j++)
            if (sd->methods.items[j]->name == m->name) have = sd->methods.items[j];
        if (!have) {
            unsupported(g, line, "%s as %s", sd->name, id->name);
            return "VT0";
        }
        sb_printf(&g->vts, "%s%s", k ? ", " : "", fn_symbol(g, have));
    }
    if (!id->methods.len) sb_puts(&g->vts, "0");
    sb_putc(&g->vts, '\n');
    vec_push(&g->vt_keys, st);
    vec_push(&g->vt_keys, id);
    return F(g, "VT%d", n);
}

/* Circle -> Shape: a new box holding a copy of the struct. */
static TV gen_box(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, MK_BOX, 0, false};
    Expr *x = e->as.box.operand;
    if (!is_struct(x->type)) {
        unsupported(g, e->line, "%s as %s", x->type->name, e->type->name);
        return none;
    }
    TV v = gen_struct(g, x);
    const char *vt = vtable(g, x->type, e->type->iface, e->line);
    if (g->why) return none;
    TV t = new_temp(g, MK_BOX);
    emit(g, "lea rcx, [rel %s]", vt);
    emit(g, "lea rdx, [rel SD%d]", struct_id(x->type));
    tv_addr(g, v, "r8");
    emit(g, "call msrn_box_new");
    emit(g, "mov qword %s, rax", temp_addr(g, t.k));
    return t;
}

/* shape.area(): the receiver's struct as self, then a call through its vtable. */
static TV gen_iface_call(N *g, Expr *e) {
    FnDecl *m = e->as.call.fn;
    Expr *r = e->as.call.receiver;
    Type *rt = ret_of(m);
    TV none = {TV_STATIC, 0, 0, false, mkind(rt) ? mkind(rt) : MK_TXT, 0, false};
    IfaceDecl *id = r->type->iface;
    int k = 0;
    while (k < id->methods.len && id->methods.items[k] != m) k++;
    int n = e->as.call.args.len;
    Expr **args = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
    Type **types = arena_alloc(g->arena, sizeof(Type *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        args[i] = e->as.call.args.items[i].value;
        types[i] = m->params.items[i].local ? m->params.items[i].local->type : args[i]->type;
        if (!is_value(types[i])) {
            unsupported(g, args[i]->line, "passing %s values", types[i]->name);
            return none;
        }
    }
    if (k == id->methods.len || (rt->kind != TY_VOID && !is_value(rt))) {
        unsupported(g, e->line, "calling %s", call_name(e));
        return none;
    }
    Recv rv = {RECV_BOX, NULL, gen_managed(g, r)};
    for (int i = 0; i < n; i++) rv.tv = stable(g, rv.tv, args[i]);
    TV res = none, *out = NULL;
    if (mkind(rt)) {
        res = new_temp(g, mkind(rt));
        out = &res;
    }
    pass_args(g, args, types, NULL, n, out, &rv);
    if (g->why) return none;
    emit(g, "mov r10, qword [%s-8]", ARG_I[out ? 1 : 0]);
    emit(g, "call qword [r10+%d]", 8 * k);
    if (can_fail(m)) fail_check(g, e);
    return res;
}
/* ---- print, interpolation, txt(x): a list of pieces written to the
   runtime's text buffer. Every value is computed before the first piece is
   written (a call inside could print or build text too). */

typedef struct {
    int kind; /* 0 literal bytes, 1 scalar, 2 txt */
    const char *bytes;
    int len;
    Expr *e;
    const char *src; /* scalar: where the value is */
    TV tv;           /* txt */
    const char *spec;
} Piece;
typedef Vec(Piece) Pieces;

/* later: the expressions computed after this one (see stable()) */
static bool add_piece(N *g, Pieces *ps, Expr *x, const char *spec, int *pushed, Expr **later, int nlater) {
    if (x->kind == EX_STRING && !spec) {
        Piece t = {0, x->as.str.bytes, x->as.str.len, NULL, NULL, {0}, NULL};
        vec_push(ps, t);
        return true;
    }
    if (x->kind == EX_INTERP && !spec) { /* nested: its parts go straight in */
        int np = x->as.interp.parts.len;
        Expr **rest = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(np + nlater + 1));
        for (int k = 0; k < np; k++) {
            InterpPart *ip = &x->as.interp.parts.items[k];
            if (ip->text) {
                Piece t = {0, ip->text, ip->len, NULL, NULL, {0}, NULL};
                vec_push(ps, t);
                continue;
            }
            int nr = 0;
            for (int j = k + 1; j < np; j++)
                if (x->as.interp.parts.items[j].expr) rest[nr++] = x->as.interp.parts.items[j].expr;
            for (int j = 0; j < nlater; j++) rest[nr++] = later[j];
            if (!add_piece(g, ps, ip->expr, ip->spec, pushed, rest, nr)) return false;
        }
        return true;
    }
    if (mkind(x->type)) {
        FormatSpec fs = {0, false, 0, -1};
        if (spec && (!parse_format_spec(spec, &fs) || fs.precision >= 0) && is_agg(x->type)) {
            unsupported(g, x->line, "a precision for %s values", x->type->name);
            return false;
        }
        TV tv = gen_managed(g, x);
        for (int j = 0; j < nlater; j++) tv = stable(g, tv, later[j]);
        Piece v = {2, NULL, 0, x, NULL, tv, spec};
        vec_push(ps, v);
        return true;
    }
    if (!is_scalar(x->type)) {
        unsupported(g, x->line, "printing or formatting %s values", x->type->name);
        return false;
    }
    const char *src = is_flt(x->type) ? fop(g, x) : iop(g, x, false);
    if (!src) {
        gen_as(g, x, x->type);
        int t = push_tmp(g);
        (*pushed)++;
        src = tmp_op(g, t);
        emit(g, is_flt(x->type) ? "movsd %s, xmm0" : "mov %s, rax", src);
    }
    Piece v = {1, NULL, 0, x, src, {0}, spec};
    vec_push(ps, v);
    return true;
}

static void emit_pieces(N *g, Pieces *ps, int *pushed) {
    for (int i = 0; i < ps->len; i++) {
        Piece *p = &ps->items[i];
        if (p->kind == 0) {
            if (p->len == 0) continue;
            emit(g, "lea rcx, [rel S%d]", str_index(g, p->bytes, p->len));
            emit(g, "mov edx, %d", p->len);
            emit(g, "call msrn_put_str");
            continue;
        }
        FormatSpec fs = {0, false, 0, -1};
        if (p->spec) parse_format_spec(p->spec, &fs);
        const char *start = NULL;
        if (fs.width > 0) {
            emit(g, "call msrn_mark");
            int t = push_tmp(g);
            (*pushed)++;
            start = tmp_op(g, t);
            emit(g, "mov %s, rax", start);
        }
        Type *t = p->e->type;
        if (p->kind == 2) {
            tv_addr(g, p->tv, "rcx");
            if (p->tv.mk >= MK_STRUCT || p->tv.mk == MK_FN || p->tv.mk == MK_BOX || p->tv.mk == MK_TASK || p->tv.mk == MK_CHAN) {
                kind_to(g, "rdx", p->tv.mk == MK_FN ? EK_FN : p->tv.mk == MK_BOX ? EK_BOX : p->tv.mk == MK_TASK ? EK_TASK : p->tv.mk == MK_CHAN ? EK_CHAN : EK_STRUCT + (p->tv.mk - MK_STRUCT));
                emit(g, "call msrn_put_val");
            } else {
                emit(g, "call %s", p->tv.mk == MK_LIST ? "msrn_put_list" : p->tv.mk == MK_DICT ? "msrn_put_dict" : "msrn_put_txt");
            }
        } else if (is_flt(t)) {
            emit(g, "movsd xmm0, %s", p->src);
            if (fs.precision >= 0) {
                emit(g, "mov edx, %d", fs.precision);
                emit(g, "call msrn_put_fixed");
            } else {
                emit(g, "call %s", is_f32(t) ? "msrn_put_f32" : "msrn_put_f64");
            }
        } else {
            emit(g, "mov rcx, %s", p->src);
            emit(g, "call %s", is_bool(t) ? "msrn_put_bool" : is_u64(t) ? "msrn_put_u64" : "msrn_put_i64");
        }
        if (start) {
            if (g->stack_args < 5) g->stack_args = 5;
            emit(g, "mov rcx, %s", start);
            emit(g, "mov edx, %d", fs.width);
            emit(g, "mov r8d, %d", fs.align);
            emit(g, "mov r9d, %d", fs.zero ? 1 : 0);
            emit(g, "mov qword [rsp+32], %d", type_is_numeric(t) ? 1 : 0);
            emit(g, "call msrn_pad");
        }
    }
}

static void gen_print(N *g, Expr *e) {
    Pieces ps = {0};
    int pushed = 0;
    bool ok = true;
    for (int i = 0; i < e->as.call.args.len && ok; i++) {
        if (i) {
            Piece sp = {0, " ", 1, NULL, NULL, {0}, NULL};
            vec_push(&ps, sp);
        }
        int na = e->as.call.args.len;
        Expr **later = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(na + 1));
        for (int j = i + 1; j < na; j++) later[j - i - 1] = e->as.call.args.items[j].value;
        ok = add_piece(g, &ps, e->as.call.args.items[i].value, NULL, &pushed, later, na - i - 1);
    }
    if (ok) {
        emit_pieces(g, &ps, &pushed);
        emit(g, "call msrn_println");
    }
    g->tmp -= pushed;
    vec_free(&ps);
}

/* "a {x} b" or txt(x) as a value: a new temporary. */
/* Bytes of the stack area own.c's Expr.stack value needs. */
static int stack_size(Expr *e) { return e->kind == EX_LIST ? 32 + 8 * e->as.list.items.len : OWN_STACK_TXT; }

/* Finish the text in the shared buffer into temporary t: into the stack
   area of site (own.c: only read) or a new buffer. */
static void finish_txt(N *g, TV t, Expr *site) {
    tv_addr(g, t, "rcx");
    if (site && site->stack) {
        emit(g, "lea rdx, [rbp-%d]", g->stk_base + site->slot);
        emit(g, "mov r8d, %d", OWN_STACK_TXT);
        emit(g, "call msrn_finish_on");
    } else {
        emit(g, "call msrn_finish");
    }
}

static TV gen_built_txt_at(N *g, Expr *x, Expr *site);
static TV gen_built_txt(N *g, Expr *x) { return gen_built_txt_at(g, x, x); }

static TV gen_built_txt_at(N *g, Expr *x, Expr *site) {
    Pieces ps = {0};
    int pushed = 0;
    TV t = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    if (add_piece(g, &ps, x, NULL, &pushed, NULL, 0)) {
        emit_pieces(g, &ps, &pushed);
        t = new_temp(g, MK_TXT);
        finish_txt(g, t, site);
    }
    g->tmp -= pushed;
    vec_free(&ps);
    return t;
}

/* Builtins with an int, float or bool result (or none). */
static void chan_send(N *g, Expr *e);
static void gen_builtin(N *g, Expr *e) {
    int n = e->as.call.args.len;
    Expr *recv = e->as.call.receiver;
    Expr *a0 = n > 0 ? e->as.call.args.items[0].value : NULL;
    Expr *a1 = n > 1 ? e->as.call.args.items[1].value : NULL;
    if (gen_list_builtin(g, e) || gen_dict_builtin(g, e)) return;
    switch (e->as.call.builtin) {
    case BI_WAIT: { /* t.wait() with a number, a bool or nothing: through a word slot */
        Type *vt = recv->type->elem->kind == TY_RESULT ? recv->type->elem->elem : recv->type->elem;
        if (vt->kind == TY_VOID) {
            wait_call(g, e, NULL);
            return;
        }
        int slot = push_tmp(g);
        wait_call(g, e, tmp_op(g, slot) + 6); /* "qword [..]" -> "[..]" */
        emit(g, is_flt(vt) ? "movsd xmm0, %s" : "mov rax, %s", tmp_op(g, slot));
        g->tmp--;
        return;
    }
    case BI_PRINT: gen_print(g, e); return;
    case BI_DONE: { /* t.done(): rax = whether the thread has finished */
        need_extern(g, "msrn_task_finished");
        TV t = gen_managed(g, recv);
        tv_addr(g, t, "rcx");
        emit(g, "call msrn_task_finished");
        return;
    }
    case BI_CLOSE: {
        TV ch = gen_managed(g, recv);
        tv_addr(g, ch, "rcx");
        emit(g, "call msrn_chan_close");
        return;
    }
    case BI_SEND: chan_send(g, e); return;
    case BI_ALLOC: { /* alloc[T](n): n zeroed T values; the runtime panics on a negative count, as in C */
        int ek = elem_kind(e->as.call.conv);
        if (ek < 0 || ek_rc(ek)) {
            unsupported(g, e->line, "alloc of %s", e->as.call.conv->name);
            return;
        }
        gen_int(g, a0);
        emit(g, "mov rcx, rax");
        emit(g, "mov edx, %d", elem_size(ek));
        emit(g, "mov r8d, %d", e->line);
        emit(g, "call msrn_raw_alloc");
        return;
    }
    case BI_FREE:
        gen_int(g, a0);
        emit(g, "mov rcx, rax");
        emit(g, "call msrn_raw_free");
        return;
    case BI_LEN:
        if (a0 && is_txt(a0->type)) {
            TV s = gen_txt(g, a0);
            tv_addr(g, s, "rcx");
            /* a buffer known to be ASCII (msr_strbuf.ascii, at +16): characters
               are bytes, the length is the view's; else the runtime counts */
            int slow = new_label(g), done = new_label(g);
            emit(g, "mov eax, dword [rcx+12]");
            emit(g, "test eax, eax");
            emit(g, "jz L%d", slow);
            emit(g, "neg rax");
            emit(g, "add rax, qword [rcx]");
            emit(g, "cmp qword [rax+16], 1");
            emit(g, "jne L%d", slow);
            emit(g, "mov eax, dword [rcx+8]");
            emit(g, "jmp L%d", done);
            put_label(g, slow);
            emit(g, "call msrn_txt_len");
            put_label(g, done);
            return;
        }
        break;
    case BI_CONTAINS:
    case BI_STARTS_WITH:
    case BI_ENDS_WITH:
        if (recv && is_txt(recv->type) && a0 && is_txt(a0->type)) {
            txt_pair(g, recv, a0);
            emit(g, "call %s", e->as.call.builtin == BI_CONTAINS ? "msrn_txt_contains"
                              : e->as.call.builtin == BI_STARTS_WITH ? "msrn_txt_starts_with" : "msrn_txt_ends_with");
            return;
        }
        break;
    case BI_ORD: {
        TV s = gen_txt(g, a0);
        tv_addr(g, s, "rcx");
        emit(g, "mov edx, %d", e->line);
        emit(g, "call msrn_ord");
        return;
    }
    case BI_ABS:
        if (is_flt(e->type)) {
            gen_flt(g, a0);
            emit(g, "andpd xmm0, [rel ABSMASK]");
            return;
        }
        if (is_int(e->type)) {
            int ok = new_label(g);
            gen_int(g, a0);
            if (!e->type->is_signed) return; /* already >= 0 */
            emit(g, "test rax, rax");
            emit(g, "jns L%d", ok);
            emit(g, "neg rax");
            if (is_narrow(e->type)) fit(g, e->type, g->o->overflow_checks, "integer overflow in -", e->line);
            else if (g->o->overflow_checks) emit(g, "jo L%d", panic_label(g, "integer overflow in -", e->line));
            put_label(g, ok);
            return;
        }
        break;
    case BI_MIN:
    case BI_MAX: {
        bool mn = e->as.call.builtin == BI_MIN;
        if (n != 2) break;
        if (is_flt(e->type)) { /* minsd/maxsd pick like a < b ? a : b / a > b ? a : b */
            load2_flt(g, a0, a1);
            emit(g, "%s xmm0, xmm1", mn ? "minsd" : "maxsd");
            return;
        }
        if (is_int(e->type)) {
            load2(g, a0, a1);
            emit(g, "cmp rax, rcx");
            if (is_u64(e->type)) emit(g, "%s rax, rcx", mn ? "cmova" : "cmovb");
            else emit(g, "%s rax, rcx", mn ? "cmovg" : "cmovl");
            return;
        }
        break;
    }
    case BI_ASSERT: {
        int ok = new_label(g);
        cond_jump(g, a0, ok, true);
        if (a1 && a1->kind != EX_STRING) { /* a computed message */
            TV m = gen_txt(g, a1);
            tv_addr(g, m, "rcx");
            emit(g, "mov edx, %d", e->line);
            emit(g, "call msrn_assert_fail");
        } else {
            const char *msg = a1 ? F(g, "assertion failed: %.*s", a1->as.str.len, a1->as.str.bytes) : "assertion failed";
            emit(g, "lea rcx, [rel S%d]", str_index(g, msg, (int)strlen(msg)));
            emit(g, "mov edx, %d", e->line);
            emit(g, "call msrn_panic");
        }
        put_label(g, ok);
        return;
    }
    default: break;
    }
    unsupported(g, e->line, "%s(...)", call_name(e));
}

/* Can every value of integer type from be held by to? (no check needed) */
static bool widening(const Type *from, const Type *to) {
    return (from->is_signed == to->is_signed && to->bits >= from->bits) || (!from->is_signed && to->is_signed && to->bits > from->bits);
}

static void gen_convert(N *g, Expr *e) {
    Type *to = e->as.call.conv;
    Expr *a = e->as.call.args.items[0].value;
    if (is_flt(to) && is_scalar(a->type)) { /* as C converts: rounds, never fails */
        gen_as(g, a, to);
        return;
    }
    if (is_int(to) && is_flt(a->type)) { /* truncates; panics on nan and out-of-range values */
        gen_flt(g, a);
        emit(g, "mov edx, %d", e->line);
        if (is_i64(to)) {
            emit(g, "call msrn_i64_from_f64");
        } else {
            emit(g, "mov r8d, %d", elem_kind(to));
            emit(g, "call msrn_int_from_f64");
        }
        return;
    }
    if (is_int(to) && is_intlike(a->type)) {
        gen_int(g, a);
        if (is_bool(a->type) || widening(a->type, to)) return;
        emit(g, "mov rcx, rax"); /* "300 doesn't fit in u8" */
        emit(g, "mov edx, %d", e->line);
        emit(g, "mov r8d, %d", elem_kind(to));
        emit(g, "call %s", a->type->is_signed ? "msrn_int_from_i64" : "msrn_int_from_u64");
        return;
    }
    unsupported(g, e->line, "converting %s to %s", a->type->name, to->name);
}

/* Calls with an int, float or bool result, or none. */
static void gen_call(N *g, Expr *e) {
    if (g->why) return;
    if (e->kind == EX_TRY) { /* try f(): the call, as a T (it checks for failure itself) */
        Expr *x = e->as.try_.operand;
        Type *t = x->type;
        x->type = e->type;
        gen_call(g, x);
        x->type = t;
        return;
    }
    switch (e->as.call.kind) {
    case CALL_FN: gen_fn_call(g, e); return;
    case CALL_BUILTIN: gen_builtin(g, e); return;
    case CALL_CONVERT: gen_convert(g, e); return;
    case CALL_METHOD: gen_fn_call(g, e); return;
    case CALL_CONSTRUCT: gen_construct(g, e); return;
    case CALL_VARIANT: unsupported(g, e->line, "enums"); return;
    case CALL_IFACE: gen_iface_call(g, e); return;
    case CALL_VALUE: gen_value_call(g, e); return;
    }
}

/* ------------------------------------------------------------------ */
/* txt expressions: each returns where its value is                    */
/* ------------------------------------------------------------------ */

/* Calls whose result is managed (txt or a list): a temporary. */
static TV gen_managed_call(N *g, Expr *e) {
    if (e->kind == EX_TRY) { /* see gen_call */
        Expr *x = e->as.try_.operand;
        Type *t = x->type;
        x->type = e->type;
        TV r = gen_managed_call(g, x);
        x->type = t;
        return r;
    }
    TV none = {TV_STATIC, 0, 0, false, mkind(e->type) ? mkind(e->type) : MK_TXT, 0, false};
    int n = e->as.call.args.len;
    Expr *recv = e->as.call.receiver;
    Expr *a0 = n > 0 ? e->as.call.args.items[0].value : NULL;
    Expr *a1 = n > 1 ? e->as.call.args.items[1].value : NULL;
    if (e->as.call.kind == CALL_FN || e->as.call.kind == CALL_METHOD) return gen_fn_call(g, e);
    if (e->as.call.kind == CALL_CONSTRUCT) return gen_construct(g, e);
    if (e->as.call.kind == CALL_CONVERT) { /* txt(x): formatted like print */
        if (is_txt(a0->type)) return gen_txt(g, a0);
        return gen_built_txt_at(g, a0, e);
    }
    if (e->as.call.kind == CALL_VALUE) return gen_value_call(g, e);
    if (e->as.call.kind == CALL_IFACE) return gen_iface_call(g, e);
    if (e->as.call.kind == CALL_BUILTIN && (e->as.call.builtin == BI_MAP || e->as.call.builtin == BI_FILTER)) return gen_map(g, e);
    if (e->as.call.kind != CALL_BUILTIN) {
        gen_call(g, e); /* reports what isn't supported */
        return none;
    }
    if (e->as.call.builtin == BI_CHAN_NEW) { /* channel[T](): the runtime knows T's kind (its size, how to release one) */
        TV t = new_temp(g, MK_CHAN);
        kind_to(g, "rcx", elem_kind(e->type->elem));
        emit(g, "call msrn_chan_new");
        emit(g, "mov qword %s, rax", temp_addr(g, t.k));
        return t;
    }
    if (e->as.call.builtin == BI_RECV) { /* ch.recv(): the optional's value is written in place, rax = whether there was one */
        TV ch = gen_managed(g, recv);
        TV t = new_temp(g, mkind(e->type));
        tv_addr(g, ch, "rcx");
        emit(g, "lea rdx, %s", temp_addr(g, t.k));
        emit(g, "add rdx, 8");
        emit(g, "mov r8d, %d", e->line);
        emit(g, "call msrn_chan_recv");
        emit(g, "mov qword %s, rax", temp_addr(g, t.k));
        return t;
    }
    if (e->as.call.builtin == BI_WAIT) { /* t.wait() with a managed result: into a new temporary */
        Type *vt = recv->type->elem->kind == TY_RESULT ? recv->type->elem->elem : recv->type->elem;
        TV r = new_temp(g, mkind(vt));
        wait_call(g, e, temp_addr(g, r.k));
        return r;
    }
    if (e->as.call.builtin == BI_POP && recv && is_list(recv->type)) { /* a txt or list element comes out */
        int pushed = 0;
        const char *i = a0 ? int_src(g, a0, &pushed) : "0";
        TV t = new_temp(g, mkind(e->type));
        if (!lvalue_addr(g, recv)) return t;
        if (g->stack_args < 5) g->stack_args = 5;
        emit(g, "mov rcx, rax");
        emit(g, "mov rdx, %s", i);
        emit(g, "mov r8d, %d", a0 ? 1 : 0);
        emit(g, "mov r9d, %d", e->line);
        emit(g, "lea rax, %s", temp_addr(g, t.k));
        emit(g, "mov qword [rsp+32], rax");
        emit(g, "call msrn_list_pop");
        g->tmp -= pushed;
        return t;
    }
    if (e->as.call.builtin == BI_ENUMERATE || e->as.call.builtin == BI_ZIP || e->as.call.builtin == BI_ITEMS) {
        /* a new list of 2-tuples, made by the runtime from the tuple's descriptor */
        Builtin b = e->as.call.builtin;
        Expr *x = b == BI_ITEMS ? recv : a0, *y = b == BI_ZIP ? a1 : NULL;
        int ek = is_list(e->type) ? elem_kind(e->type->elem) : -1;
        if (ek < EK_STRUCT || !x || (b == BI_ITEMS ? !is_dict(x->type) : !is_list(x->type)) || (y && !is_list(y->type))) {
            unsupported(g, e->line, "%s(...)", call_name(e));
            return none;
        }
        TV xs = b == BI_ITEMS ? gen_dict(g, x) : gen_list(g, x);
        TV ys = xs;
        if (y) {
            xs = stable(g, xs, y);
            ys = gen_list(g, y);
        }
        TV t = new_temp(g, MK_LIST);
        if (g->stack_args < 5) g->stack_args = 5;
        kind_to(g, "rax", ek);
        emit(g, "mov qword [rsp+32], rax");
        tv_addr(g, t, "rcx");
        emit(g, "mov edx, %d", b == BI_ENUMERATE ? 0 : b == BI_ZIP ? 1 : 2);
        tv_addr(g, xs, "r8");
        tv_addr(g, ys, "r9");
        emit(g, "call msrn_tuple_list");
        return t;
    }
    if ((e->as.call.builtin == BI_KEYS || e->as.call.builtin == BI_VALUES) && recv && is_dict(recv->type)) {
        TV d = gen_dict(g, recv);
        TV t = new_temp(g, MK_LIST);
        tv_addr(g, t, "rcx");
        tv_addr(g, d, "rdx");
        emit(g, "mov r8d, %d", e->as.call.builtin == BI_VALUES);
        emit(g, "call msrn_dict_list");
        return t;
    }
    switch (e->as.call.builtin) {
    case BI_UPPER:
    case BI_LOWER:
    case BI_TRIM: {
        TV s = gen_txt(g, recv);
        TV t = new_temp(g, MK_TXT);
        tv_addr(g, t, "rcx");
        tv_addr(g, s, "rdx");
        Builtin b = e->as.call.builtin;
        emit(g, "call %s", b == BI_UPPER ? "msrn_txt_upper" : b == BI_LOWER ? "msrn_txt_lower" : "msrn_txt_trim");
        return t;
    }
    case BI_REPLACE: {
        TV s = gen_txt(g, recv);
        s = stable(g, s, a0);
        s = stable(g, s, a1);
        TV x = stable(g, gen_txt(g, a0), a1), y = gen_txt(g, a1);
        TV t = new_temp(g, MK_TXT);
        tv_addr(g, t, "rcx");
        tv_addr(g, s, "rdx");
        tv_addr(g, x, "r8");
        tv_addr(g, y, "r9");
        emit(g, "call msrn_txt_replace");
        return t;
    }
    case BI_REPEAT: {
        TV s = gen_txt(g, recv);
        int pushed = 0;
        const char *k = int_src(g, a0, &pushed);
        TV t = new_temp(g, MK_TXT);
        emit(g, "mov r8, %s", k);
        tv_addr(g, t, "rcx");
        tv_addr(g, s, "rdx");
        emit(g, "mov r9d, %d", e->line);
        emit(g, "call msrn_txt_repeat");
        g->tmp -= pushed;
        return t;
    }
    case BI_CHR: {
        gen_int(g, a0);
        TV t = new_temp(g, MK_TXT);
        emit(g, "mov rdx, rax");
        tv_addr(g, t, "rcx");
        emit(g, "mov r8d, %d", e->line);
        emit(g, "call msrn_chr");
        return t;
    }
    case BI_INPUT: {
        TV p = a0 ? gen_txt(g, a0) : txt_lit(g, "", 0);
        TV t = new_temp(g, MK_TXT);
        tv_addr(g, t, "rcx");
        tv_addr(g, p, "rdx");
        emit(g, "call msrn_input");
        return t;
    }
    default: unsupported(g, e->line, "%s(...)", call_name(e)); return none;
    }
}

static TV gen_txt(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    if (g->why) return none;
    if (!is_txt(e->type)) {
        unsupported_expr(g, e);
        return none;
    }
    Expr *x = folded(e);
    switch (x->kind) {
    case EX_STRING: {
        return txt_lit(g, x->as.str.bytes, x->as.str.len);
    }
    case EX_NAME: {
        if (x->as.name.ref == REF_FIELD) return field_tv(g, x);
        Home *h = x->as.name.ref == REF_LOCAL ? home_of(g, x->as.name.local) : NULL;
        if (!h) {
            unsupported(g, x->line, "the name '%s' here", x->as.name.name);
            return none;
        }
        return home_tv(h);
    }
    case EX_FIELD:
        if (is_field(x)) return field_tv(g, x);
        if (x->as.field.object->type && x->as.field.object->type->kind == TY_ERRVAL) return gen_txt(g, x->as.field.object); /* e.message */
        break;
    case EX_INTERP: return gen_built_txt(g, x);
    case EX_BINARY: {
        if (is_get_or(x)) return gen_get_or(g, x);
        if (is_coalesce(x)) return gen_coalesce(g, x);
        if (x->as.binary.op != TOK_PLUS) break;
        TV a = stable(g, gen_txt(g, x->as.binary.left), x->as.binary.right), b = gen_txt(g, x->as.binary.right);
        if (x->stack) { /* own.c: only read: both parts copied into a stack area */
            tv_addr(g, a, "rcx");
            emit(g, "call msrn_put_txt");
            tv_addr(g, b, "rcx");
            emit(g, "call msrn_put_txt");
            TV t = new_temp(g, MK_TXT);
            finish_txt(g, t, x);
            return t;
        }
        TV t = new_temp(g, MK_TXT);
        tv_addr(g, t, "rcx");
        tv_addr(g, a, "rdx");
        tv_addr(g, b, "r8");
        emit(g, "call msrn_txt_concat");
        return t;
    }
    case EX_COND: {
        TV t = new_temp(g, MK_TXT);
        int f = new_label(g), end = new_label(g);
        cond_jump(g, x->as.cond.cond, f, false);
        TV a = gen_txt(g, x->as.cond.then);
        give(g, a, F(g, "lea r11, %s", temp_addr(g, t.k)));
        emit(g, "jmp L%d", end);
        put_label(g, f);
        TV b = gen_txt(g, x->as.cond.els);
        give(g, b, F(g, "lea r11, %s", temp_addr(g, t.k)));
        put_label(g, end);
        return t;
    }
    case EX_INDEX: {
        Expr *obj = x->as.index.object, *ix = x->as.index.index;
        if (is_tuple_part(x)) return field_tv(g, x);
        if (is_elem_index(x)) { /* names[i] */
            elem_read_addr(g, x);
            return elem_to_temp(g, MK_TXT);
        }
        if (!is_txt(obj->type)) break;
        TV s = gen_txt(g, obj);
        int pushed = 0;
        if (ix->kind == EX_RANGE) { /* s[a..b]: a view of s */
            const char *a = ix->as.range.lo ? int_src(g, ix->as.range.lo, &pushed) : "0";
            const char *b = ix->as.range.hi ? int_src(g, ix->as.range.hi, &pushed) : "0x7fffffffffffffff";
            TV t = new_temp(g, MK_TXT);
            emit(g, "mov r8, %s", a);
            emit(g, "mov r9, %s", b);
            tv_addr(g, t, "rcx");
            tv_addr(g, s, "rdx");
            emit(g, "call msrn_txt_slice");
            g->tmp -= pushed;
            return t;
        }
        const char *i = int_src(g, ix, &pushed);
        TV t = new_temp(g, MK_TXT);
        emit(g, "mov r8, %s", i);
        tv_addr(g, t, "rcx");
        tv_addr(g, s, "rdx");
        /* inline for a buffer known to be ASCII and 0 <= i < len: a one-byte
           view into the same buffer, +1; anything else (negative, out of
           range, non-ASCII, a literal) goes to the runtime */
        int slow = new_label(g), done = new_label(g);
        emit(g, "mov r9d, dword [rdx+12]");
        emit(g, "test r9d, r9d");
        emit(g, "jz L%d", slow);
        emit(g, "mov r10, qword [rdx]");
        emit(g, "mov rax, r10");
        emit(g, "sub rax, r9");
        emit(g, "cmp qword [rax+16], 1");
        emit(g, "jne L%d", slow);
        emit(g, "mov r11d, dword [rdx+8]");
        emit(g, "cmp r8, r11");
        emit(g, "jae L%d", slow);
        emit(g, "add r10, r8");
        emit(g, "mov qword [rcx], r10");
        emit(g, "add r9d, r8d");
        emit(g, "mov dword [rcx+8], 1");
        emit(g, "mov dword [rcx+12], r9d");
        emit_inc(g);
        emit(g, "jmp L%d", done);
        put_label(g, slow);
        emit(g, "mov r9d, %d", x->line);
        emit(g, "call msrn_txt_char_at");
        put_label(g, done);
        g->tmp -= pushed;
        return t;
    }
    case EX_CALL:
    case EX_TRY: return gen_managed_call(g, x);
    default: break;
    }
    unsupported_expr(g, x);
    return none;
}

/* ------------------------------------------------------------------ */
/* Lists                                                               */
/*                                                                     */
/* A list variable holds a pointer to a runtime buffer {rc, len, cap,  */
/* kind, data[]} (NULL when empty); elements sit at data + i * size.   */
/* Reads and writes of an element check bounds inline and fall back to */
/* the runtime (msrn_list_at / _at_mut) for a shared buffer, a         */
/* negative index or an index out of range, which then panics with the */
/* C backend's message.                                                */
/* ------------------------------------------------------------------ */

static TV gen_dict(N *g, Expr *e);

static TV gen_fnv(N *g, Expr *e);
static TV gen_box(N *g, Expr *e);
/* ---- threads: spawn f(args) and t.wait() ----
   A task block (runtime NTask): the task header and the result's kind,
   whether f failed and its error (64 bytes), then the result, then the
   arguments, each in a slot of its own. The new thread runs SP<n> with the
   block in rcx: it passes the arguments the way gen_fn_call does (managed
   ones by address), stores the result, hands a failure to the block
   (msrn_task_done) and releases the arguments that aren't kept parameters. */
/* runtime NTask: the task header, result kind, failed, error (16). The
   header is 32 bytes on Windows; with pthreads it holds a thread id and a
   mutex (80 bytes on Linux, 104 on macOS) and NTask adds the code to run
   (native_rt.c checks these sizes). */
#define TASK_HEAD (g->o->target == NT_WINDOWS ? 64 : g->o->target == NT_LINUX ? 120 : 144)
static int task_rsize(Type *rt) {
    if (rt->kind == TY_VOID) return 0;
    int mk = mkind(rt);
    return mk ? (mk_size(mk) + 7) & ~7 : 8;
}
static TV gen_spawn(N *g, Expr *x) {
    TV none = {TV_STATIC, 0, 0, false, MK_TASK, 0, false};
    Expr *call = x->as.spawn.call;
    FnDecl *fn = call->as.call.fn;
    int n = call->as.call.args.len;
    Type *rt = ret_of(fn);
    int rk = rt->kind == TY_VOID ? -1 : elem_kind(rt);
    if (rt->kind != TY_VOID && rk < 0) {
        unsupported(g, x->line, "spawning a function that returns %s", rt->name);
        return none;
    }
    int *off = arena_alloc(g->arena, sizeof(int) * (size_t)(n + 1));
    int end = TASK_HEAD + task_rsize(rt);
    for (int i = 0; i < n; i++) {
        Type *pt = fn->params.items[i].local->type;
        if (!is_value(pt)) {
            unsupported(g, x->line, "passing %s to a spawned function", pt->name);
            return none;
        }
        off[i] = end;
        end += mkind(pt) ? (mk_size(mkind(pt)) + 7) & ~7 : 8;
    }
    int id = ++g->nspawn;
    need_extern(g, "msrn_task_new");
    need_extern(g, "msrn_task_start");
    need_extern(g, "msrn_task_done");
    int slot = push_tmp(g);
    const char *sp = tmp_op(g, slot);
    emit(g, "mov rcx, %d", end);
    emit(g, "lea rdx, [rel SP%d]", id);
    if (rk < 0) emit(g, "mov r8, -1");
    else kind_to(g, "r8", rk);
    emit(g, "call msrn_task_new");
    emit(g, "mov %s, rax", sp);
    for (int i = 0; i < n && !g->why; i++) { /* the arguments, handed to the block */
        Expr *a = call->as.call.args.items[i].value;
        Type *pt = fn->params.items[i].local->type;
        if (mkind(pt)) {
            TV v = gen_as_mk(g, a, mkind(pt));
            give(g, v, F(g, "mov r11, %s\n    add r11, %d", sp, off[i]));
        } else {
            gen_as(g, a, pt);
            emit(g, "mov r11, %s", sp);
            emit(g, is_flt(pt) ? "movsd qword [r11+%d], xmm0" : "mov qword [r11+%d], rax", off[i]);
        }
    }
    emit(g, "mov rcx, %s", sp);
    emit(g, "call msrn_task_start");
    TV t = new_temp(g, MK_TASK);
    emit(g, "mov rax, %s", sp);
    emit(g, "mov qword %s, rax", temp_addr(g, t.k));
    g->tmp--;

    /* SP<n>: what the thread runs */
    StrBuf *o = &g->spawns;
    int shift = mkind(rt) ? 1 : 0, nargs = n + shift;
    int frame = 8 + 32 + 8 * (nargs > 4 ? nargs - 4 : 0);
    if (frame % 16 != 8) frame += 8; /* rsp is 16-aligned at the call */
    sb_printf(o, "\nSP%d:\n    push rbp\n    mov rbp, rsp\n    push rbx\n    sub rsp, %d\n    mov rbx, rcx\n", id, frame);
    static const char *REG[4] = {"rcx", "rdx", "r8", "r9"};
    for (int i = 0; i < n; i++) { /* arguments past the fourth: on the stack */
        int pos = i + shift;
        if (pos < 4) continue;
        Type *pt = fn->params.items[i].local->type;
        if (mkind(pt)) sb_printf(o, "    lea rax, [rbx+%d]\n    mov qword [rsp+%d], rax\n", off[i], 8 * pos);
        else sb_printf(o, "    mov rax, qword [rbx+%d]\n    mov qword [rsp+%d], rax\n", off[i], 8 * pos);
    }
    for (int i = 0; i < n; i++) {
        int pos = i + shift;
        if (pos >= 4) continue;
        Type *pt = fn->params.items[i].local->type;
        if (mkind(pt)) sb_printf(o, "    lea %s, [rbx+%d]\n", REG[pos], off[i]);
        else if (is_flt(pt)) sb_printf(o, "    movsd xmm%d, qword [rbx+%d]\n", pos, off[i]);
        else sb_printf(o, "    mov %s, qword [rbx+%d]\n", REG[pos], off[i]);
    }
    if (shift) sb_printf(o, "    lea rcx, [rbx+%d]\n", TASK_HEAD);
    sb_printf(o, "    call %s\n", fn_symbol(g, fn));
    if (rt->kind != TY_VOID && !mkind(rt)) {
        if (is_flt(rt)) sb_printf(o, "    movsd qword [rbx+%d], xmm0\n", TASK_HEAD);
        else {
            if (is_bool(rt)) sb_puts(o, "    movzx eax, al\n");
            sb_printf(o, "    mov qword [rbx+%d], rax\n", TASK_HEAD);
        }
    }
    sb_puts(o, "    mov rcx, rbx\n    call msrn_task_done\n");
    for (int i = 0; i < n; i++) { /* the thread's arguments, done with (kept parameters took theirs) */
        Local *p = fn->params.items[i].local;
        int mk = mkind(p->type);
        if (!mk || !mk_rc(mk) || p->sink) continue;
        sb_printf(o, "    lea rcx, [rbx+%d]\n    call %s\n", off[i], release_name(g, mk));
    }
    sb_printf(o, "    add rsp, %d\n    pop rbx\n    pop rbp\n    ret\n", frame);
    return t;
}

/* t.wait(): rcx = the task, rdx = where its result goes (or 0); on a failure
   of its function, this thread's error is set and checked as after a call. */
static void wait_call(N *g, Expr *e, const char *out_lea) {
    Expr *recv = e->as.call.receiver;
    need_extern(g, "msrn_task_wait");
    TV t = gen_managed(g, recv);
    tv_addr(g, t, "rcx");
    if (out_lea) emit(g, "lea rdx, %s", out_lea);
    else emit(g, "xor edx, edx");
    emit(g, "call msrn_task_wait");
    if (recv->type->elem->kind == TY_RESULT) fail_check(g, e);
}

static TV gen_task(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, mkind(e->type), 0, false}; /* a task or a channel: a counted pointer */
    Expr *x = folded(e);
    switch (x->kind) {
    case EX_SPAWN: return gen_spawn(g, x);
    case EX_NAME: {
        if (x->as.name.ref == REF_FIELD) return field_tv(g, x);
        Home *h = x->as.name.ref == REF_LOCAL ? home_of(g, x->as.name.local) : NULL;
        if (h) return home_tv(h);
        break;
    }
    case EX_FIELD:
        if (is_field(x)) return field_tv(g, x);
        break;
    case EX_INDEX:
        if (is_elem_index(x)) {
            elem_read_addr(g, x);
            return elem_to_temp(g, mkind(x->type));
        }
        break;
    case EX_CALL:
    case EX_TRY: return gen_managed_call(g, x);
    default: break;
    }
    unsupported_expr(g, x);
    return none;
}

static TV gen_managed(N *g, Expr *e) {
    if (is_task(e->type) || is_chan(e->type)) return gen_task(g, e);
    if (is_fnv(e->type)) return gen_fnv(g, e);
    if (is_iface(e->type)) return e->kind == EX_BOX ? gen_box(g, e) : gen_struct(g, e);
    if (is_list(e->type)) return gen_list(g, e);
    if (is_dict(e->type)) return gen_dict(g, e);
    if (is_agg(e->type)) return gen_struct(g, e);
    return gen_txt(g, e);
}

/* rax = the address of element r8 in the buffer at rdx */
static void elem_addr(N *g, int size) {
    if (size == 1 || size == 2 || size == 4 || size == 8) {
        emit(g, "lea rax, [rdx+r8*%d+32]", size);
    } else {
        emit(g, "imul rax, r8, %d", size);
        emit(g, "lea rax, [rdx+rax+32]");
    }
}

/* rax = the address of element idx of the list whose variable's address is
   in r9. For writing (mut), the list is made unshared first. */
static void elem_at(N *g, const char *idx, int size, bool mut, int line) {
    int slow = new_label(g), done = new_label(g);
    if (strcmp(idx, "r8")) emit(g, "mov r8, %s", idx);
    emit(g, "mov rdx, qword [r9]");
    emit(g, "test rdx, rdx");
    emit(g, "jz L%d", slow);
    emit(g, "test r8, r8");
    emit(g, "js L%d", slow);
    emit(g, "cmp r8, qword [rdx+8]");
    emit(g, "jae L%d", slow);
    if (mut) {
        emit(g, "cmp qword [rdx], 1");
        emit(g, "jne L%d", slow);
    }
    elem_addr(g, size);
    put_label(g, done);
    /* the slow path sits with the panic stubs, out of the way */
    sb_printf(&g->cold, "L%d:\n    mov rcx, r9\n    mov rdx, r8\n    mov r8d, %d\n    call %s\n    jmp L%d\n", slow, line,
              mut ? "msrn_list_at_mut" : "msrn_list_at", done);
}

static bool is_dict_index(Expr *e) { return e->kind == EX_INDEX && is_dict(e->as.index.object->type); }

/* p[i] for a raw pointer p */
static bool is_ptr_index(Expr *e) { return e->kind == EX_INDEX && is_ptr(e->as.index.object->type); }

/* xs[i], d[k] or p[i]: an element (not a slice) */
static bool is_elem_index(Expr *e) {
    return is_dict_index(e) || is_ptr_index(e) ||
           (e->kind == EX_INDEX && is_list(e->as.index.object->type) && e->as.index.index->kind != EX_RANGE);
}

/* rax = the pointer in rax + the index in rcx times the size of one T. Raw
   memory: no bounds check (p[-1] is the T before p, as in C). */
static void ptr_scale(N *g, Expr *e) {
    int sz = elem_size(elem_kind(e->type));
    if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
        emit(g, "lea rax, [rax+rcx*%d]", sz);
    } else {
        emit(g, "imul rcx, rcx, %d", sz);
        emit(g, "add rax, rcx");
    }
}

/* A dict key, computed now and kept where the runtime can be given its
   address: a txt where it is, a number or bool in a stack slot. */
typedef struct {
    bool is_tv;
    TV tv;
    const char *mem; /* "qword [...]" */
} KeySrc;

static KeySrc key_src(N *g, Expr *k, int *pushed) {
    KeySrc r = {false, {0}, NULL};
    if (is_txt(k->type)) {
        r.is_tv = true;
        r.tv = gen_txt(g, k);
        return r;
    }
    const char *op = iop(g, k, false);
    if (op && is_mem(op)) {
        r.mem = op;
        return r;
    }
    gen_int(g, k);
    int t = push_tmp(g);
    (*pushed)++;
    r.mem = tmp_op(g, t);
    emit(g, "mov %s, rax", r.mem);
    return r;
}

static void key_to(N *g, KeySrc *k, const char *reg) {
    if (k->is_tv) tv_addr(g, k->tv, reg);
    else emit(g, "lea %s, %s", reg, k->mem + 6); /* "qword [..]" -> "[..]" */
}

/* rcx = the dict variable's address (from rax), rdx = the key, then a
   runtime call that gives the value's address in rax. */
static void dict_call(N *g, const char *fn, KeySrc *k, Type *dt, int line) {
    emit(g, "mov rcx, rax");
    key_to(g, k, "rdx");
    kind_to(g, "r8", elem_kind(dt->key));
    emit(g, "mov r9d, %d", line);
    emit(g, "call %s", fn);
}

/* The indices of an lvalue like grid[i][j] (and the keys of d[k][i]),
   computed in order (innermost first, as the C backend does) before
   anything else touches the lists. */
#define MAX_DEPTH 16
typedef struct {
    const char *src[MAX_DEPTH];
    KeySrc ks[MAX_DEPTH];
    int n, pos, pushed;
} Indices;

static bool is_root_name(Expr *t) {
    return t->kind == EX_NAME && (t->as.name.ref == REF_LOCAL || t->as.name.ref == REF_SELF || t->as.name.ref == REF_FIELD);
}

static bool lvalue_indices(N *g, Expr *t, Indices *ix) {
    if (is_root_name(t)) return true;
    if (t->kind == EX_FIELD && is_field(t)) return lvalue_indices(g, t->as.field.object, ix);
    if (fast_of(t)) return true; /* xs[i] in a versioned loop: nothing to compute ahead */
    if (is_ptr_index(t) && ix->n < MAX_DEPTH) { /* p[i]: the chain starts at the pointer */
        ix->src[ix->n++] = int_src(g, t->as.index.index, &ix->pushed);
        return true;
    }
    if (is_elem_index(t) && ix->n < MAX_DEPTH) {
        if (!lvalue_indices(g, t->as.index.object, ix)) return false;
        if (is_dict_index(t)) ix->ks[ix->n++] = key_src(g, t->as.index.index, &ix->pushed);
        else ix->src[ix->n++] = int_src(g, t->as.index.index, &ix->pushed);
        return true;
    }
    unsupported(g, t->line, t->kind == EX_FIELD ? "assigning to fields" : "changing this");
    return false;
}

/* rax = the address of the managed variable or list element that target
   names, made ready for changing (lists on the way are made unshared), with
   the indices computed by lvalue_indices. */
static bool lvalue_walk(N *g, Expr *t, Indices *ix) {
    if (t->kind == EX_NAME) {
        Home *h = root_home(g, t);
        if (!h || !h->mk) {
            unsupported(g, t->line, "changing this");
            return false;
        }
        home_addr(g, h, "rax");
        int d;
        field_root(g, t, &d); /* a field of self named alone */
        if (d) emit(g, "add rax, %d", d);
        return true;
    }
    if (t->kind == EX_FIELD) {
        if (!lvalue_walk(g, t->as.field.object, ix)) return false;
        int d = field_off(t->as.field.object->type, t->as.field.field);
        if (d) emit(g, "add rax, %d", d);
        return true;
    }
    VList *fv = fast_of(t);
    if (fv) {
        fast_addr(g, t, fv);
        return true;
    }
    if (is_ptr_index(t)) {
        const char *i = ix->src[ix->pos++];
        gen_int(g, t->as.index.object);
        emit(g, "mov rcx, %s", i);
        ptr_scale(g, t);
        return true;
    }
    if (!lvalue_walk(g, t->as.index.object, ix)) return false;
    if (is_dict_index(t)) { /* the key must be there; the dict is made unshared */
        dict_call(g, "msrn_dict_at_mut", &ix->ks[ix->pos++], t->as.index.object->type, t->line);
        return true;
    }
    emit(g, "mov r9, rax");
    elem_at(g, ix->src[ix->pos++], elem_size(elem_kind(t->type)), true, t->line);
    return true;
}

static void indices_done(N *g, Indices *ix) { g->tmp -= ix->pushed; }

/* Both steps at once: xs, a var parameter, xs[i][j]... Returns false if
   target isn't something this backend can change. */
static bool lvalue_addr(N *g, Expr *t) {
    Indices ix = {0};
    bool ok = lvalue_indices(g, t, &ix) && lvalue_walk(g, t, &ix);
    indices_done(g, &ix);
    return ok;
}

/* Places read in place (own.c's borrowed locals and loops without a
   snapshot): variables, fields, tuple parts, list and dict elements, at
   most MAX_DEPTH indices deep. Their home keeps the place's address. */
static bool read_place_ok(N *g, Expr *e, int depth) {
    if (depth > MAX_DEPTH || field_boxed(e)) return false; /* a boxed field is read out of its box */
    switch (e->kind) {
    case EX_NAME: {
        Home *h = root_home(g, e);
        return h && h->mk;
    }
    case EX_FIELD: return is_field(e) && read_place_ok(g, e->as.field.object, depth);
    case EX_INDEX:
        if (is_tuple_part(e)) return read_place_ok(g, e->as.index.object, depth);
        return is_elem_index(e) && !is_ptr_index(e) && read_place_ok(g, e->as.index.object, depth + 1);
    default: return false;
    }
}

/* A place lent to a call (the callee only reads it): read_place_ok's, or a
   boxed field of one, lent from inside its box (read_walk: box + 24, or
   RBZ's zeros for none). Nothing in the call can replace the box: callers
   lend only fixed places or under borrow_args. */
static bool lend_ok(N *g, Expr *e) {
    if (e->kind == EX_FIELD && field_boxed(e)) {
        int mk = mkind(e->type);
        return mk && read_place_ok(g, e->as.field.object, 0);
    }
    return read_place_ok(g, e, 0);
}

/* The indices and keys of a place read in place, innermost first. */
static void read_indices(N *g, Expr *t, Indices *ix) {
    if (t->kind == EX_NAME) return;
    if (t->kind == EX_FIELD) {
        read_indices(g, t->as.field.object, ix);
        return;
    }
    if (is_tuple_part(t)) {
        read_indices(g, t->as.index.object, ix);
        return;
    }
    if (fast_of(t)) return;
    read_indices(g, t->as.index.object, ix);
    if (is_dict_index(t)) ix->ks[ix->n++] = key_src(g, t->as.index.index, &ix->pushed);
    else ix->src[ix->n++] = int_src(g, t->as.index.index, &ix->pushed);
}

/* rax = the address of the place t, for reading it in place: nothing is
   copied, retained or made unshared. */
static void read_walk(N *g, Expr *t, Indices *ix) {
    if (t->kind == EX_NAME) {
        home_addr(g, root_home(g, t), "rax");
        int d;
        field_root(g, t, &d); /* a field of self named alone */
        if (d) emit(g, "add rax, %d", d);
        return;
    }
    if (t->kind == EX_FIELD || is_tuple_part(t)) {
        Expr *o = t->kind == EX_FIELD ? t->as.field.object : t->as.index.object;
        read_walk(g, o, ix);
        int d = field_off(o->type, t->kind == EX_FIELD ? t->as.field.field : (int)t->as.index.index->as.int_lit.value);
        if (d) emit(g, "add rax, %d", d);
        if (t->kind == EX_FIELD && field_boxed(t)) { /* lent from inside its box (lend_ok) */
            int size = mk_size(mkind(t->type)), z = new_label(g), done = new_label(g);
            if (size > rbz_size) rbz_size = size;
            emit(g, "mov rax, qword [rax]");
            emit(g, "test rax, rax");
            emit(g, "jz L%d", z);
            emit(g, "add rax, 24");
            emit(g, "jmp L%d", done);
            put_label(g, z);
            emit(g, "lea rax, [rel RBZ]");
            put_label(g, done);
        }
        return;
    }
    VList *fv = fast_of(t);
    if (fv) {
        fast_addr(g, t, fv);
        return;
    }
    read_walk(g, t->as.index.object, ix);
    if (is_dict_index(t)) {
        dict_call(g, "msrn_dict_at", &ix->ks[ix->pos++], t->as.index.object->type, t->line);
        return;
    }
    emit(g, "mov r9, rax");
    elem_at(g, ix->src[ix->pos++], elem_size(elem_kind(t->type)), false, t->line);
}

/* A home that borrows (own.c) gets the place's address. */
/* rax = the address of a place read_place_ok accepts (no copy, no unsharing). */
static void read_place_addr(N *g, Expr *place) {
    Indices ix = {0};
    read_indices(g, place, &ix);
    read_walk(g, place, &ix);
    indices_done(g, &ix);
}

static void store_address(N *g, Home *h, Expr *place) {
    Indices ix = {0};
    read_indices(g, place, &ix);
    read_walk(g, place, &ix);
    indices_done(g, &ix);
    emit(g, "mov %s, rax", home_op(g, h));
}

/* d.get(k) with one argument, on a dict */
static bool is_dict_get(Expr *e) {
    return e && e->kind == EX_CALL && e->as.call.kind == CALL_BUILTIN && e->as.call.builtin == BI_GET && e->as.call.receiver &&
           is_dict(e->as.call.receiver->type) && e->as.call.args.len == 1;
}

static void dict_find(N *g, Expr *get);
/* x = d.get(k), borrowed (own.c): nothing writes d while x is in use, so x's
   optional copies the value's bytes without counting them (h->bits). */
static bool store_bits(N *g, Local *l, Expr *init) {
    Home *h = l ? home_of(g, l) : NULL;
    if (!h || !h->bits) return false;
    int none = new_label(g), done = new_label(g), vsize = mk_size(h->mk) - 8;
    dict_find(g, init);
    emit(g, "test rax, rax");
    emit(g, "jz L%d", none);
    for (int k = 0; k < vsize; k += 8) {
        emit(g, "mov r11, qword [rax+%d]", k);
        emit(g, "mov qword [rbp-%d], r11", h->off - 8 - k);
    }
    emit(g, "mov qword [rbp-%d], 1", h->off);
    g->flag_jmp = g->body.len;
    emit(g, "jmp L%d", done);
    put_label(g, none);
    emit(g, "mov qword [rbp-%d], 0", h->off);
    g->flag_done = g->body.len;
    put_label(g, done);
    g->flag_end = g->body.len;
    g->flag_off = h->off;
    g->flag_l = done;
    return true;
}

/* var l = place, taken out (own.c: l->take): the value moves into l's home
   and its place is left empty until l is put back, so changing l doesn't
   copy it. For d.get(k) ?? <empty>, a missing key gives the default. */
static bool store_taken(N *g, Local *l, Expr *init) {
    Home *h = l && l->take ? home_of(g, l) : NULL;
    if (!h || !h->mk || h->ptr || !mk_rc(h->mk)) return false;
    int size = mk_size(h->mk);
    home_addr(g, h, "rcx"); /* the value l had (in a loop, the last round's) */
    call_release(g, h->mk);
    if (init->kind == EX_BINARY) { /* d.get(k) ?? dflt */
        Expr *get = init->as.binary.left, *dict = get->as.call.receiver, *key = get->as.call.args.items[0].value;
        int pushed = 0, dflt = new_label(g), done = new_label(g);
        KeySrc k = key_src(g, key, &pushed);
        if (!lvalue_addr(g, dict)) return true;
        emit(g, "mov rcx, rax");
        key_to(g, &k, "rdx");
        emit(g, "call msrn_dict_take_at");
        g->tmp -= pushed;
        emit(g, "test rax, rax");
        emit(g, "jz L%d", dflt);
        for (int i = 0; i < size; i += 8) {
            emit(g, "mov r11, qword [rax+%d]", i);
            emit(g, "mov qword [rbp-%d], r11", h->off - i);
            emit(g, "mov qword [rax+%d], 0", i);
        }
        emit(g, "jmp L%d", done);
        put_label(g, dflt);
        TV v = gen_as_mk(g, init->as.binary.right, h->mk);
        own(g, v);
        home_addr(g, h, "r11");
        copy_to_r11(g, v);
        moved(g, v);
        put_label(g, done);
    } else {
        if (!lvalue_addr(g, init)) return true;
        for (int i = 0; i < size; i += 8) {
            emit(g, "mov r11, qword [rax+%d]", i);
            emit(g, "mov qword [rbp-%d], r11", h->off - i);
            emit(g, "mov qword [rax+%d], 0", i);
        }
    }
    return true;
}

/* Does local l borrow its place (own.c, and a place this backend reads in place)? */
static Home *borrowing_home(N *g, Local *l) {
    if (!l || !l->borrowed) return NULL;
    Home *h = home_of(g, l);
    return h && h->ptr && h->mk ? h : NULL;
}

/* rax = the address of xs[i] in a versioned loop: its home holds it (the
   loop moves it one element on with i). */
static void fast_addr(N *g, Expr *e, VList *v) {
    (void)e;
    emit(g, "mov rax, %s", home_op(g, home_of(g, v)));
}

/* xs[i] plus disp as a memory operand ("[rsi+24]"); from rax when the
   element's address isn't in a register. */
static const char *fast_mem(N *g, VList *v, int disp) {
    Home *h = home_of(g, v);
    const char *r = "rax";
    if (h->reg >= 0) r = home_op(g, h);
    else emit(g, "mov rax, %s", home_op(g, h));
    return disp ? F(g, "[%s+%d]", r, disp) : F(g, "[%s]", r);
}

/* A field (at any depth) of xs[i] in a versioned loop, or xs[i] itself: its
   entry, with the fields' offset in *disp. */
static VList *fast_place(N *g, Expr *e, int *disp) {
    return fast_of(field_root(g, e, disp));
}

/* rax = the address of element e (an index into a list, dict or pointer), for reading. */
static void elem_read_addr(N *g, Expr *e) {
    VList *fv = fast_of(e);
    if (fv) {
        fast_addr(g, e, fv);
        return;
    }
    if (is_ptr_index(e)) {
        int pushed = 0;
        const char *i = int_src(g, e->as.index.index, &pushed);
        gen_int(g, e->as.index.object);
        emit(g, "mov rcx, %s", i);
        ptr_scale(g, e);
        g->tmp -= pushed;
        return;
    }
    if (is_dict_index(e)) {
        TV o = gen_managed(g, e->as.index.object);
        int pushed = 0;
        KeySrc k = key_src(g, e->as.index.index, &pushed);
        tv_addr(g, o, "rax");
        dict_call(g, "msrn_dict_at", &k, e->as.index.object->type, e->line);
        g->tmp -= pushed;
        return;
    }
    Expr *obj = e->as.index.object;
    if (obj->kind == EX_INDEX && !has_call(e->as.index.index) && read_place_ok(g, obj, 0)) {
        /* t[i][j]: the row read where it is, not copied out with a reference
           of its own (that reference made t[i][j] = t[i][j - 1] + 1 copy the
           row on every write) */
        read_place_addr(g, obj);
        int slot = push_tmp(g);
        emit(g, "mov %s, rax", tmp_op(g, slot));
        const char *ix = iop(g, e->as.index.index, false);
        if (!ix) {
            gen_int(g, e->as.index.index);
            emit(g, "mov r8, rax");
            ix = "r8";
        }
        emit(g, "mov r9, %s", tmp_op(g, slot));
        elem_at(g, ix, elem_size(elem_kind(e->type)), false, e->line);
        g->tmp--;
        return;
    }
    TV o = gen_list(g, e->as.index.object);
    int pushed = 0;
    const char *i = iop(g, e->as.index.index, false);
    if (!i) { /* computed: straight into r8 (finding the list touches only r9) */
        gen_int(g, e->as.index.index);
        emit(g, "mov r8, rax");
        i = "r8";
    }
    tv_addr(g, o, "r9");
    elem_at(g, i, elem_size(elem_kind(e->type)), false, e->line);
    g->tmp -= pushed;
}

/* A value about to be stored into a list element: computed now, so that
   computing the element's address afterwards can't disturb it. */
typedef struct {
    int ek;
    const char *src; /* scalar: an operand */
    TV tv;           /* managed: owned */
    int pushed;
} ElemVal;

static ElemVal elem_value(N *g, Expr *v, Type *et) {
    ElemVal r = {elem_kind(et), NULL, {0}, 0};
    if (ek_mk(r.ek)) {
        r.tv = gen_as_mk(g, v, ek_mk(r.ek));
        own(g, r.tv);
        return r;
    }
    if (ek_flt(r.ek)) r.src = v->type == et ? fop(g, v) : NULL;
    else r.src = v->type == et || is_i64(et) ? iop(g, v, false) : NULL;
    if (!r.src) {
        gen_as(g, v, et);
        int t = push_tmp(g);
        r.pushed++;
        r.src = tmp_op(g, t);
        emit(g, ek_flt(r.ek) ? "movsd %s, xmm0" : "mov %s, rax", r.src);
    }
    return r;
}

/* Store an ElemVal at the address in rax plus disp (a fresh slot: nothing to release). */
static void put_elem_at(N *g, ElemVal *v, int disp) {
    const char *mem = disp ? F(g, "[rax+%d]", disp) : "[rax]";
    switch (v->ek) {
    case EK_FLOAT:
    case EK_F32:
        if (v->ek == EK_FLOAT && v->src[0] == 'x') {
            emit(g, "movsd qword %s, %s", mem, v->src);
            break;
        }
        emit(g, "movsd xmm0, %s", v->src);
        store_ek(g, v->ek, mem);
        break;
    case EK_INT: case EK_BOOL: case EK_I8: case EK_I16: case EK_I32: case EK_U8: case EK_U16: case EK_U32: case EK_U64:
        emit(g, "mov rcx, %s", v->src);
        store_ek(g, v->ek, mem);
        break;
    default:
        if (disp) emit(g, "lea r11, [rax+%d]", disp);
        else emit(g, "mov r11, rax");
        copy_to_r11(g, v->tv);
        moved(g, v->tv);
        break;
    }
    g->tmp -= v->pushed;
    v->pushed = 0;
}
static void put_elem(N *g, ElemVal *v) { put_elem_at(g, v, 0); }

/* ch.send(v): v, owned, goes into a word-aligned slot the runtime copies from */
static void chan_send(N *g, Expr *e) {
    Expr *recv = e->as.call.receiver, *a0 = e->as.call.args.items[0].value;
    {
        Type *et = recv->type->elem;
        TV ch = gen_managed(g, recv);
        if (has_call(a0)) ch = stable(g, ch, a0);
        int mk = mkind(et);
        if (mk) {
            ElemVal ev = elem_value(g, a0, et);
            TV slot = new_temp(g, mk);
            emit(g, "lea rax, %s", temp_addr(g, slot.k));
            put_elem(g, &ev);
            tv_addr(g, ch, "rcx");
            emit(g, "lea rdx, %s", temp_addr(g, slot.k));
            emit(g, "mov r8d, %d", e->line);
            emit(g, "call msrn_chan_send");
            emit(g, "lea r11, %s", temp_addr(g, slot.k)); /* the channel has it now */
            for (int k = 0; k < mk_size(mk); k += 8) emit(g, "mov qword [r11+%d], 0", k);
        } else {
            gen_as(g, a0, et);
            int s = push_tmp(g);
            emit(g, is_flt(et) ? "movsd %s, xmm0" : "mov %s, rax", tmp_op(g, s));
            tv_addr(g, ch, "rcx");
            emit(g, "lea rdx, %s", tmp_op(g, s) + 6);
            emit(g, "mov r8d, %d", e->line);
            emit(g, "call msrn_chan_send");
            g->tmp--;
        }
    }
}

/* Store over an existing element at the address in rax: a managed old
   value is released first. */
static void replace_elem(N *g, ElemVal *v) {
    if (ek_rc(v->ek)) {
        int t = push_tmp(g);
        emit(g, "mov %s, rax", tmp_op(g, t));
        emit(g, "mov rcx, rax");
        call_release(g, ek_mk(v->ek));
        emit(g, "mov rax, %s", tmp_op(g, t));
        g->tmp--;
    }
    put_elem(g, v);
}

/* e as a value of managed kind mk: a T where a T? is wanted is wrapped
   (has = 1, then the value), anything else is e itself. */
static TV gen_as_mk(N *g, Expr *e, int mk) {
    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local && e->as.name.local->narrowed_from &&
        mkind(e->type) == mk && mk_rc(mk)) { /* inside if p:, p's last use: the value taken out of the optional (its words emptied) */
        Local *r = e->as.name.local->narrowed_from;
        Home *h = !r->narrowed_from && r->type->kind == TY_OPTIONAL ? home_of(g, r) : NULL;
        if (h && h->mk && !h->ptr && !h->bits && !own_no_move(r, e)) {
            TV v = part_of(home_tv(h), 8, mk);
            if (v.kind == TV_LOCAL) {
                v.mv = true;
                return v;
            }
        }
    }
    if (mk_form(mk) != FORM_OPT || e->type->kind == TY_OPTIONAL) {
        TV v = gen_managed(g, e);
        /* a variable at its last use (own.c): whoever stores it takes it over */
        if (v.kind == TV_LOCAL && !v.disp && v.mk == mk && e->kind == EX_NAME && e->as.name.ref == REF_LOCAL &&
            mk_rc(mk) && !own_no_move(e->as.name.local, e)) {
            Home *h = home_of(g, e->as.name.local);
            if (h && !h->ptr && h->off == v.off) v.mv = true;
        }
        return v;
    }
    Type *ot = sts.items[mk - MK_STRUCT].t;
    TV t = new_temp(g, mk);
    ElemVal ev = elem_value(g, e, ot->elem);
    emit(g, "lea rax, %s", temp_addr_d(g, t.k, 8));
    put_elem(g, &ev);
    emit(g, "mov qword %s, 1", temp_addr(g, t.k));
    return t;
}

/* Copy one value of kind ek from [r10] to [r11] (uses rax), then retain it. */
static void copy_val(N *g, int ek) {
    if (ek == EK_BOOL || (ek >= EK_I8 && ek <= EK_F32)) {
        load_ek(g, ek, "[r10]");
        if (!ek_flt(ek)) emit(g, "mov rcx, rax");
        store_ek(g, ek, "[r11]");
        return;
    }
    copy_bytes(g, elem_size(ek));
    if (ek_rc(ek)) {
        emit(g, "mov rcx, r11");
        call_retain(g, ek_mk(ek));
    }
}

/* xs.append(v), and the hidden pushes of comprehensions: rax = the list
   variable's address is computed by addr(), after the value. */
static void list_push(N *g, Expr *list_lvalue, Local *list_local, Expr *v, Type *et) {
    ElemVal ev = elem_value(g, v, et);
    if (list_lvalue) {
        if (!lvalue_addr(g, list_lvalue)) return;
        emit(g, "mov rcx, rax");
    } else {
        home_addr(g, home_of(g, list_local), "rcx");
    }
    push_slot(g, ev.ek);
    put_elem(g, &ev);
}

/* A managed element read: copied into a new temporary, +1. */
static TV elem_to_temp(N *g, int mk) {
    TV t = new_temp(g, mk);
    emit(g, "mov r10, rax");
    emit(g, "lea r11, %s", temp_addr(g, t.k));
    copy_bytes(g, mk_size(mk));
    if (mk_rc(mk)) {
        tv_addr(g, t, "rcx");
        call_retain(g, mk);
    }
    return t;
}

/* Builtins that work on a list and give an int, float or bool (or nothing).
   Returns false if e isn't one. */
static bool gen_list_builtin(N *g, Expr *e) {
    int n = e->as.call.args.len;
    Expr *recv = e->as.call.receiver;
    Expr *a0 = n > 0 ? e->as.call.args.items[0].value : NULL;
    Expr *a1 = n > 1 ? e->as.call.args.items[1].value : NULL;
    Builtin b = e->as.call.builtin;
    if (b == BI_ANY || b == BI_ALL) {
        gen_map(g, e);
        return true;
    }
    if (b == BI_LEN && a0 && (is_list(a0->type) || is_dict(a0->type))) { /* both keep len at +8 */
        TV o = gen_managed(g, a0);
        int z = new_label(g);
        tv_addr(g, o, "rcx");
        emit(g, "mov rax, qword [rcx]");
        emit(g, "test rax, rax");
        emit(g, "jz L%d", z);
        emit(g, "mov rax, qword [rax+8]");
        put_label(g, z);
        return true;
    }
    if (b == BI_SUM && a0 && is_list(a0->type)) {
        TV o = gen_list(g, a0);
        tv_addr(g, o, "rcx");
        if (is_f32(a0->type->elem)) {
            emit(g, "call msrn_list_sum_f32");
        } else if (is_flt(a0->type->elem)) {
            emit(g, "call msrn_list_sum_f64");
        } else if (!is_i64(a0->type->elem)) {
            emit(g, "mov edx, %d", e->line);
            emit(g, "mov r8d, %d", elem_kind(a0->type->elem));
            emit(g, "call msrn_list_sum_int");
        } else {
            emit(g, "mov edx, %d", e->line);
            emit(g, "call msrn_list_sum_i64");
        }
        return true;
    }
    if (!recv || !is_list(recv->type)) return false;
    Type *et = recv->type->elem;
    int ek = elem_kind(et);
    switch (b) {
    case BI_APPEND: list_push(g, recv, NULL, a0, et); return true;
    case BI_INSERT: {
        int pushed = 0;
        const char *i = int_src(g, a0, &pushed);
        ElemVal ev = elem_value(g, a1, et);
        if (!lvalue_addr(g, recv)) return true;
        emit(g, "mov rcx, rax");
        emit(g, "mov rdx, %s", i);
        kind_to(g, "r8", ek);
        emit(g, "call msrn_list_insert");
        put_elem(g, &ev);
        g->tmp -= pushed;
        return true;
    }
    case BI_CLEAR:
    case BI_REVERSE:
    case BI_SORT: {
        bool keyed = b == BI_SORT && e->as.call.args.len == 1; /* sort(key=f): args[0] is xs.map(f) */
        TV keys = {0};
        if (keyed) keys = stable(g, gen_list(g, a0), recv);
        if (!lvalue_addr(g, recv)) return true;
        emit(g, "mov rcx, rax");
        if (keyed) {
            tv_addr(g, keys, "rdx");
            emit(g, "mov r8d, %d", e->as.call.desc ? 1 : 0);
            emit(g, "call msrn_list_sort_keyed");
            return true;
        }
        emit(g, "call %s", b == BI_CLEAR ? "msrn_list_clear" : b == BI_REVERSE ? "msrn_list_reverse" : "msrn_list_sort");
        if (b == BI_SORT && e->as.call.desc) {
            if (!lvalue_addr(g, recv)) return true;
            emit(g, "mov rcx, rax");
            emit(g, "call msrn_list_reverse");
        }
        return true;
    }
    case BI_POP: { /* the element comes back through an 8-byte slot */
        if (ek_mk(ek)) { /* a managed element: as a value through gen_managed; dropped here (xs.pop() on its own) */
            int m = g->tt;
            gen_managed(g, e);
            release_temps(g, m);
            return true;
        }
        int pushed = 0;
        const char *i = a0 ? int_src(g, a0, &pushed) : "0";
        int out = push_tmp(g);
        if (!lvalue_addr(g, recv)) return true;
        if (g->stack_args < 5) g->stack_args = 5;
        emit(g, "mov rcx, rax");
        emit(g, "mov rdx, %s", i);
        emit(g, "mov r8d, %d", a0 ? 1 : 0);
        emit(g, "mov r9d, %d", e->line);
        emit(g, "lea rax, %s", tmp_op(g, out));
        emit(g, "mov qword [rsp+32], rax");
        emit(g, "call msrn_list_pop");
        load_ek(g, ek, tmp_op(g, out) + 6); /* "qword [..]" -> "[..]" */
        g->tmp -= 1 + pushed;
        return true;
    }
    case BI_CONTAINS: {
        TV o = gen_list(g, recv);
        int pushed = 0;
        if (ek_mk(ek)) {
            TV v = gen_as_mk(g, a0, ek_mk(ek));
            tv_addr(g, o, "rcx");
            tv_addr(g, v, "rdx");
        } else {
            gen_as(g, a0, et);
            int t = push_tmp(g);
            pushed++;
            if (!ek_flt(ek)) emit(g, "mov rcx, rax");
            store_ek(g, ek, tmp_op(g, t) + 6);
            tv_addr(g, o, "rcx");
            emit(g, "lea rdx, %s", tmp_op(g, t) + 6);
        }
        emit(g, "call msrn_list_contains");
        g->tmp -= pushed;
        return true;
    }
    default: return false;
    }
}

/* `v in xs` and `xs == ys` / `!=`: rax = 0 or 1 */
static void list_compare(N *g, TokenKind op, Expr *l, Expr *r) {
    if (op == TOK_IN) {
        Expr call = {0};
        call.kind = EX_CALL;
        call.line = l->line;
        call.type = &type_bool;
        call.as.call.kind = CALL_BUILTIN;
        call.as.call.builtin = BI_CONTAINS;
        call.as.call.receiver = r;
        Arg a = {NULL, l, l->line, l->col, false};
        vec_push(&call.as.call.args, a);
        gen_list_builtin(g, &call);
        vec_free(&call.as.call.args);
        return;
    }
    TV a = stable(g, gen_list(g, l), r), b = gen_list(g, r);
    tv_addr(g, a, "rcx");
    tv_addr(g, b, "rdx");
    emit(g, "call msrn_list_eq");
    if (op == TOK_BANGEQ) emit(g, "xor eax, 1");
}

static TV gen_list(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, MK_LIST, 0, false};
    if (g->why) return none;
    if (!is_list(e->type)) {
        unsupported_expr(g, e);
        return none;
    }
    Expr *x = folded(e);
    int ek = elem_kind(e->type->elem);
    switch (x->kind) {
    case EX_NAME: {
        if (x->as.name.ref == REF_FIELD) return field_tv(g, x);
        Home *h = x->as.name.ref == REF_LOCAL ? home_of(g, x->as.name.local) : NULL;
        if (!h) break;
        return home_tv(h);
    }
    case EX_FIELD:
        if (is_field(x)) return field_tv(g, x);
        break;
    case EX_LIST: { /* [a, b, c] */
        TV t = new_temp(g, MK_LIST);
        int n = x->as.list.items.len;
        if (x->stack && n) { /* own.c: numbers only read: the buffer is in the frame, its count never reaches 1 */
            emit(g, "lea rax, [rbp-%d]", g->stk_base + x->slot);
            emit(g, "mov rcx, %s", OWN_STATIC_RC);
            emit(g, "mov qword [rax], rcx");
            emit(g, "mov qword [rax+8], 0");
            emit(g, "mov qword [rax+16], %d", n);
            emit(g, "mov qword [rax+24], %d", ek);
            emit(g, "mov qword %s, rax", temp_addr(g, t.k));
            int sz = elem_size(ek);
            for (int i = 0; i < n && !g->why; i++) {
                ElemVal ev = elem_value(g, x->as.list.items.items[i], e->type->elem);
                emit(g, "mov rax, qword %s", temp_addr(g, t.k));
                emit(g, "mov qword [rax+8], %d", i + 1);
                emit(g, "add rax, %d", 32 + i * sz);
                put_elem(g, &ev);
            }
            return t;
        }
        if (own_const_list(x) && (ek == EK_INT || ek == EK_FLOAT || ek == EK_BOOL || ek == EK_TXT)) {
            int k = g->nkl++; /* built once: {rc, len, cap, kind} then the items, never freed */
            sb_printf(&g->kls, "align 8\nKL%d: dq %s, %d, %d, %d\n", k, OWN_STATIC_RC, n, n, ek);
            for (int i = 0; i < n; i++) {
                Expr *it = x->as.list.items.items[i];
                int64_t iv = 0;
                double fv = 0;
                own_const_item(it, x->type->elem, &iv, &fv);
                if (ek == EK_TXT) {
                    sb_printf(&g->kls, "    dq S%d\n    dd %d, 0\n", str_index(g, it->as.str.bytes, it->as.str.len), it->as.str.len);
                } else if (ek == EK_FLOAT) {
                    uint64_t bits;
                    memcpy(&bits, &fv, 8);
                    sb_printf(&g->kls, "    dq 0x%016llx\n", (unsigned long long)bits);
                } else if (ek == EK_BOOL) sb_printf(&g->kls, "    db %d\n", iv ? 1 : 0);
                else sb_printf(&g->kls, "    dq 0x%016llx\n", (unsigned long long)iv);
            }
            emit(g, "lea rax, [rel KL%d]", k);
            emit_inc(g); /* the temporary's own reference */
            emit(g, "mov qword %s, rax", temp_addr(g, t.k));
            return t;
        }
        if (n) { /* exactly n slots, filled in order: each counts once it's there */
            tv_addr(g, t, "rcx");
            kind_to(g, "rdx", ek);
            emit(g, "mov r8d, %d", n);
            emit(g, "call msrn_list_new");
        }
        int sz = elem_size(ek);
        for (int i = 0; i < n && !g->why; i++) {
            ElemVal ev = elem_value(g, x->as.list.items.items[i], e->type->elem);
            emit(g, "mov rax, qword %s", temp_addr(g, t.k));
            emit(g, "mov qword [rax+8], %d", i + 1);
            emit(g, "add rax, %d", 32 + i * sz);
            put_elem(g, &ev);
        }
        return t;
    }
    case EX_COMP: { /* the checker made the loop; it pushes into the hidden result */
        if (x->as.comp.is_dict) break;
        Home *r = home_of(g, x->as.comp.result);
        if (!r) break;
        home_addr(g, r, "rcx");
        emit(g, "call msrn_list_release");
        emit(g, "mov qword [rbp-%d], 0", r->off);
        gen_block(g, x->as.comp.loop);
        TV t = new_temp(g, MK_LIST);
        emit(g, "mov rax, qword [rbp-%d]", r->off);
        emit(g, "mov qword %s, rax", temp_addr(g, t.k));
        emit(g, "mov qword [rbp-%d], 0", r->off);
        return t;
    }
    case EX_BINARY: {
        if (is_get_or(x)) return gen_get_or(g, x);
        if (is_coalesce(x)) return gen_coalesce(g, x);
        if (x->as.binary.op != TOK_PLUS) break;
        TV a = stable(g, gen_list(g, x->as.binary.left), x->as.binary.right), b = gen_list(g, x->as.binary.right);
        TV t = new_temp(g, MK_LIST);
        tv_addr(g, t, "rcx");
        tv_addr(g, a, "rdx");
        tv_addr(g, b, "r8");
        emit(g, "call msrn_list_concat");
        return t;
    }
    case EX_COND: {
        TV t = new_temp(g, MK_LIST);
        int f = new_label(g), end = new_label(g);
        cond_jump(g, x->as.cond.cond, f, false);
        TV a = gen_list(g, x->as.cond.then);
        give(g, a, F(g, "lea r11, %s", temp_addr(g, t.k)));
        emit(g, "jmp L%d", end);
        put_label(g, f);
        TV b = gen_list(g, x->as.cond.els);
        give(g, b, F(g, "lea r11, %s", temp_addr(g, t.k)));
        put_label(g, end);
        return t;
    }
    case EX_INDEX: {
        Expr *obj = x->as.index.object, *ix = x->as.index.index;
        if (is_tuple_part(x)) return field_tv(g, x);
        if (is_dict_index(x)) {
            elem_read_addr(g, x);
            return elem_to_temp(g, MK_LIST);
        }
        if (!is_list(obj->type)) break;
        if (ix->kind == EX_RANGE) { /* xs[a..b]: a copy */
            TV s = gen_list(g, obj);
            int pushed = 0;
            const char *a = ix->as.range.lo ? int_src(g, ix->as.range.lo, &pushed) : "0";
            const char *b = ix->as.range.hi ? int_src(g, ix->as.range.hi, &pushed) : "0x7fffffffffffffff";
            TV t = new_temp(g, MK_LIST);
            emit(g, "mov r8, %s", a);
            emit(g, "mov r9, %s", b);
            tv_addr(g, t, "rcx");
            tv_addr(g, s, "rdx");
            emit(g, "call msrn_list_slice");
            g->tmp -= pushed;
            return t;
        }
        elem_read_addr(g, x); /* a list of lists: grid[i] */
        return elem_to_temp(g, MK_LIST);
    }
    case EX_CALL:
    case EX_TRY: return gen_managed_call(g, x);
    default: break;
    }
    unsupported_expr(g, x);
    return none;
}

/* ------------------------------------------------------------------ */
/* Dicts                                                               */
/*                                                                     */
/* A dict variable holds a pointer to a runtime buffer (NULL when      */
/* empty) like a list: rc and len at the same places, so len() is the */
/* same code. Keys go to the runtime by address; every lookup is a     */
/* runtime call that returns the value's address.                      */
/* ------------------------------------------------------------------ */

/* d[k] = v with the value already computed: the slot is found (or made)
   after it, as in the C backend (value, key, then the dict). */
static void dict_put(N *g, Expr *dict_lvalue, Local *dict_local, Expr *key, ElemVal *ev, Type *dt) {
    int pushed = 0;
    KeySrc k = key_src(g, key, &pushed);
    if (dict_lvalue) {
        if (!lvalue_addr(g, dict_lvalue)) return;
        emit(g, "mov rcx, rax");
    } else {
        home_addr(g, home_of(g, dict_local), "rcx");
    }
    key_to(g, &k, "rdx");
    kind_to(g, "r8", elem_kind(dt->key));
    kind_to(g, "r9", elem_kind(dt->elem));
    emit(g, "call msrn_dict_put");
    put_elem(g, ev);
    g->tmp -= pushed;
}

/* frames[i].get(k), k in frames[i]: a dict that is an element is looked up
   where it is (no reference of its own). Only when the key runs no code, so
   it can be computed first and nothing can change the list meanwhile. */
static bool dict_in_place(N *g, Expr *dict, Expr *key, const char *fn) {
    if (dict->kind != EX_INDEX || is_tuple_part(dict) || !is_elem_index(dict) || has_call(key) || has_call(dict)) return false;
    int pushed = 0;
    KeySrc k = key_src(g, key, &pushed);
    elem_read_addr(g, dict);
    emit(g, "mov rcx, rax");
    key_to(g, &k, "rdx");
    emit(g, "call %s", fn);
    g->tmp -= pushed;
    return true;
}

/* Builtins on a dict with an int or bool result (or none). */
static bool gen_dict_builtin(N *g, Expr *e) {
    Expr *recv = e->as.call.receiver;
    Expr *a0 = e->as.call.args.len ? e->as.call.args.items[0].value : NULL;
    if (!recv || !is_dict(recv->type)) return false;
    switch (e->as.call.builtin) {
    case BI_CONTAINS: {
        if (dict_in_place(g, recv, a0, "msrn_dict_contains")) return true;
        TV o = gen_dict(g, recv);
        int pushed = 0;
        KeySrc k = key_src(g, a0, &pushed);
        tv_addr(g, o, "rcx");
        key_to(g, &k, "rdx");
        emit(g, "call msrn_dict_contains");
        g->tmp -= pushed;
        return true;
    }
    case BI_REMOVE: {
        int pushed = 0;
        KeySrc k = key_src(g, a0, &pushed);
        if (!lvalue_addr(g, recv)) return true;
        emit(g, "mov rcx, rax");
        key_to(g, &k, "rdx");
        emit(g, "call msrn_dict_remove");
        g->tmp -= pushed;
        return true;
    }
    case BI_CLEAR:
        if (!lvalue_addr(g, recv)) return true;
        emit(g, "mov rcx, rax");
        emit(g, "call msrn_dict_clear");
        return true;
    default: return false;
    }
}

/* d.get(k) ?? x: the one use of an optional this backend compiles so far */
static bool is_get_or(Expr *e) {
    if (e->kind != EX_BINARY || e->as.binary.op != TOK_QQ) return false;
    Expr *c = e->as.binary.left;
    return c->kind == EX_CALL && c->as.call.kind == CALL_BUILTIN && c->as.call.builtin == BI_GET && c->as.call.receiver &&
           is_dict(c->as.call.receiver->type) && c->as.call.args.len == 1;
}

/* rax = the value's address, or 0 when the key is missing */
static void dict_find(N *g, Expr *get) {
    Expr *recv = get->as.call.receiver, *key = get->as.call.args.items[0].value;
    if (dict_in_place(g, recv, key, "msrn_dict_find")) return;
    TV o = gen_dict(g, get->as.call.receiver);
    int pushed = 0;
    KeySrc k = key_src(g, get->as.call.args.items[0].value, &pushed);
    tv_addr(g, o, "rcx");
    key_to(g, &k, "rdx");
    emit(g, "call msrn_dict_find");
    g->tmp -= pushed;
}

/* d.get(k) ?? x with an int, float or bool result: into rax / xmm0 */
static void gen_get_or_scalar(N *g, Expr *e) {
    int other = new_label(g), end = new_label(g);
    dict_find(g, e->as.binary.left);
    emit(g, "test rax, rax");
    emit(g, "jz L%d", other);
    load_ek(g, elem_kind(e->type), "[rax]");
    emit(g, "jmp L%d", end);
    put_label(g, other);
    gen_as(g, e->as.binary.right, e->type);
    put_label(g, end);
}

/* ... with a managed result: a new temporary */
static TV gen_get_or(N *g, Expr *e) {
    int mk = mkind(e->type);
    TV t = new_temp(g, mk);
    int other = new_label(g), end = new_label(g);
    dict_find(g, e->as.binary.left);
    emit(g, "test rax, rax");
    emit(g, "jz L%d", other);
    emit(g, "mov r10, rax");
    emit(g, "lea r11, %s", temp_addr(g, t.k));
    copy_bytes(g, mk_size(mk));
    if (mk_rc(mk)) {
        tv_addr(g, t, "rcx");
        call_retain(g, mk);
    }
    emit(g, "jmp L%d", end);
    put_label(g, other);
    TV b = gen_as_mk(g, e->as.binary.right, mk);
    give(g, b, F(g, "lea r11, %s", temp_addr(g, t.k)));
    put_label(g, end);
    return t;
}

/* `k in d`, d == e, d != e: rax = 0 or 1 */
static void dict_compare(N *g, TokenKind op, Expr *l, Expr *r) {
    if (op == TOK_IN) {
        if (dict_in_place(g, r, l, "msrn_dict_contains")) return;
        TV o = gen_dict(g, r);
        int pushed = 0;
        KeySrc k = key_src(g, l, &pushed);
        tv_addr(g, o, "rcx");
        key_to(g, &k, "rdx");
        emit(g, "call msrn_dict_contains");
        g->tmp -= pushed;
        return;
    }
    TV a = stable(g, gen_dict(g, l), r), b = gen_dict(g, r);
    tv_addr(g, a, "rcx");
    tv_addr(g, b, "rdx");
    emit(g, "call msrn_dict_eq");
    if (op == TOK_BANGEQ) emit(g, "xor eax, 1");
}

static TV gen_dict(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    if (g->why) return none;
    if (!is_dict(e->type)) {
        unsupported_expr(g, e);
        return none;
    }
    switch (e->kind) {
    case EX_NAME: {
        if (e->as.name.ref == REF_FIELD) return field_tv(g, e);
        Home *h = root_home(g, e);
        if (h) return home_tv(h);
        break;
    }
    case EX_FIELD:
        if (is_field(e)) return field_tv(g, e);
        break;
    case EX_DICT: { /* {k: v, ...}: each key, then its value */
        TV t = new_temp(g, MK_DICT);
        for (int i = 0; i < e->as.dict.keys.len && !g->why; i++) {
            Expr *k = e->as.dict.keys.items[i], *v = e->as.dict.values.items[i];
            int pushed = 0;
            KeySrc ks = key_src(g, k, &pushed);
            if (ks.is_tv) ks.tv = stable(g, ks.tv, v);
            ElemVal ev = elem_value(g, v, e->type->elem);
            tv_addr(g, t, "rcx");
            key_to(g, &ks, "rdx");
            kind_to(g, "r8", elem_kind(e->type->key));
            kind_to(g, "r9", elem_kind(e->type->elem));
            emit(g, "call msrn_dict_put");
            put_elem(g, &ev);
            g->tmp -= pushed;
        }
        return t;
    }
    case EX_COMP: { /* the checker made the loop; it puts into the hidden result */
        if (!e->as.comp.is_dict) break;
        Home *r = home_of(g, e->as.comp.result);
        if (!r) break;
        home_addr(g, r, "rcx");
        emit(g, "call msrn_dict_release");
        emit(g, "mov qword [rbp-%d], 0", r->off);
        gen_block(g, e->as.comp.loop);
        TV t = new_temp(g, MK_DICT);
        emit(g, "mov rax, qword [rbp-%d]", r->off);
        emit(g, "mov qword %s, rax", temp_addr(g, t.k));
        emit(g, "mov qword [rbp-%d], 0", r->off);
        return t;
    }
    case EX_INDEX:
        if (is_tuple_part(e)) return field_tv(g, e);
        if (is_elem_index(e)) { /* a dict inside a list or dict: a reference of its own */
            elem_read_addr(g, e);
            return elem_to_temp(g, MK_DICT);
        }
        break;
    case EX_COND: {
        TV t = new_temp(g, MK_DICT);
        int f = new_label(g), end = new_label(g);
        cond_jump(g, e->as.cond.cond, f, false);
        TV a = gen_dict(g, e->as.cond.then);
        give(g, a, F(g, "lea r11, %s", temp_addr(g, t.k)));
        emit(g, "jmp L%d", end);
        put_label(g, f);
        TV b = gen_dict(g, e->as.cond.els);
        give(g, b, F(g, "lea r11, %s", temp_addr(g, t.k)));
        put_label(g, end);
        return t;
    }
    case EX_BINARY:
        if (is_get_or(e)) return gen_get_or(g, e);
        if (is_coalesce(e)) return gen_coalesce(g, e);
        break;
    case EX_CALL:
    case EX_TRY: return gen_managed_call(g, e);
    default: break;
    }
    unsupported_expr(g, e);
    return none;
}

/* ------------------------------------------------------------------ */
/* Structs                                                             */
/*                                                                     */
/* A struct value is its fields in memory, like a txt's three words.   */
/* Locals and temporaries own one copy (references inside +1); fields  */
/* of a variable are read in place, borrowed; a field of a list        */
/* element is copied out first, since a later change may move the list.*/
/* ------------------------------------------------------------------ */

/* The value a field chain starts from: a variable (or self) in place, or
   anything else computed into a temporary. */
static TV root_value(N *g, Expr *r) {
    Home *h = root_home(g, r);
    if (h && h->mk) return home_tv(h);
    return gen_managed(g, r);
}

/* rax + (returned) = the address of a struct variable, field or element,
   for reading. */
static int place_base(N *g, Expr *e) {
    int disp;
    Expr *r = field_root(g, e, &disp);
    if (is_elem_index(r)) {
        elem_read_addr(g, r);
    } else {
        TV t = root_value(g, r);
        if (t.kind == TV_LOCAL) {
            emit(g, "lea rax, [rbp-%d]", t.off - disp);
            return 0;
        }
        tv_addr(g, t, "rax");
    }
    return disp;
}

/* rax = the address of a struct variable, field or element, for reading. */
static void place_read_addr(N *g, Expr *e) {
    int disp = place_base(g, e);
    if (disp) emit(g, "add rax, %d", disp);
}

/* An int, float or bool field: into rax / xmm0. */
static void field_load(N *g, Expr *e) {
    int fd;
    VList *fv = fast_place(g, e, &fd);
    if (fv) { /* a field of xs[i] in a versioned loop: one load */
        load_ek(g, elem_kind(e->type), fast_mem(g, fv, fd));
        return;
    }
    int d = place_base(g, e);
    load_ek(g, elem_kind(e->type), F(g, "[rax+%d]", d));
}

/* A txt, list or struct field. */
/* ---- boxed fields (decision 154) ----
   A field that closes a cycle (Field.boxed) holds an NF box of its value (a
   T? field's box holds the whole T?), or NULL for none: the runtime's
   msrn_rbox_*. Nothing writes through a box: a read copies the value out
   into a temporary of its own (+1), a store makes a new box. */
static Field *boxed_field(Expr *e) {
    if (!field_boxed(e)) return NULL;
    if (e->kind == EX_FIELD) return &e->as.field.object->type->decl->fields.items[e->as.field.field];
    return &e->as.name.strukt->fields.items[e->as.name.field];
}

/* rax = the address of a boxed field's slot (where its box pointer is) */
static void boxed_slot(N *g, Expr *e) {
    int disp;
    Expr *r = field_root(g, e, &disp);
    if (is_elem_index(r)) {
        elem_read_addr(g, r);
        if (disp) emit(g, "add rax, %d", disp);
        return;
    }
    tv_addr(g, part_of(root_value(g, r), disp, MK_BOX), "rax");
}

/* rax = an empty boxed field's slot: a new box of the owned value ev moves in */
static void put_boxed(N *g, ElemVal *ev, Field *fd) {
    emit(g, "mov rcx, rax");
    tv_addr(g, ev->tv, "rdx");
    emit(g, "lea r8, [rel SD%d]", struct_id(fd->type));
    emit(g, "call msrn_rbox_new");
    moved(g, ev->tv);
}

/* The boxed field e's value (rax = its slot's address), in a temporary of its own. */
static TV boxed_read(N *g, Field *fd) {
    int mk = mkind(fd->type), size = mk_size(mk);
    TV t = new_temp(g, mk);
    if (size > 64) { /* a big value: the runtime copies it */
        emit(g, "mov rdx, rax");
        emit(g, "lea rcx, %s", temp_addr(g, t.k));
        emit(g, "lea r8, [rel SD%d]", struct_id(fd->type));
        emit(g, "call msrn_rbox_get");
        return t;
    }
    /* inline: the box's value (it starts 24 bytes in) copied out and counted
       by the type's own stub; an empty slot (none) reads as zeros */
    int none = new_label(g), done = new_label(g);
    emit(g, "mov r10, qword [rax]");
    emit(g, "test r10, r10");
    emit(g, "jz L%d", none);
    for (int k = 0; k < size; k += 8) {
        emit(g, "mov r11, qword [r10+%d]", 24 + k);
        emit(g, "mov qword %s, r11", temp_addr_d(g, t.k, k));
    }
    if (mk_rc(mk)) {
        emit(g, "lea rcx, %s", temp_addr(g, t.k));
        call_retain(g, mk);
    }
    emit(g, "jmp L%d", done);
    put_label(g, none);
    for (int k = 0; k < size; k += 8) emit(g, "mov qword %s, 0", temp_addr_d(g, t.k, k));
    put_label(g, done);
    return t;
}

static TV field_tv(N *g, Expr *e) {
    int disp, mk = mkind(e->type);
    Field *bf = boxed_field(e);
    if (bf && e->take) { /* p.f = g(p.f) (own.c): the value moved out of its box, the slot emptied */
        boxed_slot(g, e);
        int mk = mkind(bf->type), size = mk_size(mk);
        TV t = new_temp(g, mk);
        if (size > 64) {
            emit(g, "mov rdx, rax");
            emit(g, "lea rcx, %s", temp_addr(g, t.k));
            emit(g, "lea r8, [rel SD%d]", struct_id(bf->type));
            emit(g, "call msrn_rbox_take");
            return t;
        }
        /* inline: words copied out; an unshared box (count 1) is freed, a
           shared one keeps its value, which gets a reference of our own */
        int none = new_label(g), done = new_label(g), shared = new_label(g);
        emit(g, "mov r10, qword [rax]");
        emit(g, "mov qword [rax], 0");
        emit(g, "test r10, r10");
        emit(g, "jz L%d", none);
        for (int k = 0; k < size; k += 8) {
            emit(g, "mov r11, qword [r10+%d]", 24 + k);
            emit(g, "mov qword %s, r11", temp_addr_d(g, t.k, k));
        }
        emit(g, "mov rcx, r10");
        emit(g, "cmp qword [r10], 1");
        emit(g, "jne L%d", shared);
        emit(g, "call msrn_rbox_free");
        emit(g, "jmp L%d", done);
        /* shared (rare): the value's own reference first, then the box's given up */
        sb_printf(&g->cold, "L%d:\n    lea rdx, %s\n    lea r8, [rel SD%d]\n    call msrn_rbox_unshare\n    jmp L%d\n", shared,
                  temp_addr(g, t.k), struct_id(bf->type), done);
        put_label(g, none);
        for (int k = 0; k < size; k += 8) emit(g, "mov qword %s, 0", temp_addr_d(g, t.k, k));
        put_label(g, done);
        return t;
    }
    if (bf) {
        boxed_slot(g, e);
        return boxed_read(g, bf);
    }
    Expr *r = field_root(g, e, &disp);
    if (is_elem_index(r)) {
        elem_read_addr(g, r);
        if (disp) emit(g, "add rax, %d", disp);
        return elem_to_temp(g, mk);
    }
    return part_of(root_value(g, r), disp, mk);
}

/* S(a, b): a new temporary, filled field by field in declaration order
   (missing fields take their defaults), as the C backend does. */
static TV gen_construct(N *g, Expr *e) {
    Type *st = e->type;
    TV none = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    if (!is_struct(st)) {
        unsupported(g, e->line, "values of type %s", st->name);
        return none;
    }
    int id = struct_id(st);
    StructDecl *sd = st->decl;
    TV t = new_temp(g, MK_STRUCT + id);
    for (int f = 0; f < sd->fields.len && !g->why; f++) {
        Field *fd = &sd->fields.items[f];
        Expr *v = e->as.call.field_values && e->as.call.field_values[f] ? e->as.call.field_values[f] : fd->default_value;
        ElemVal ev = elem_value(g, v, fd->type);
        emit(g, "lea rax, %s", temp_addr_d(g, t.k, sts.items[id].off[f]));
        if (fd->boxed) put_boxed(g, &ev, fd);
        else put_elem(g, &ev);
    }
    return t;
}

/* (a, b): a new temporary, filled element by element, left to right. */
static TV gen_tuple(N *g, Expr *e) {
    int id = struct_id(e->type);
    TV t = new_temp(g, MK_STRUCT + id);
    for (int f = 0; f < e->as.list.items.len && !g->why; f++) {
        ElemVal ev = elem_value(g, e->as.list.items.items[f], e->type->elems[f]);
        emit(g, "lea rax, %s", temp_addr_d(g, t.k, sts.items[id].off[f]));
        put_elem(g, &ev);
    }
    return t;
}

/* Shape.Circle(r) / Color.Red: a new temporary with the variant's number,
   its fields filled in declaration order like a constructor's. */
static TV gen_variant(N *g, Expr *e) {
    int mk = mkind(e->type), id = mk - MK_STRUCT;
    TV t = new_temp(g, mk);
    if (e->kind == EX_CALL) {
        int v = e->as.call.variant;
        FieldList *fl = &e->as.call.enum_decl->variants.items[v].fields;
        for (int f = 0; f < fl->len && !g->why; f++) {
            Field *fd = &fl->items[f];
            Expr *x = e->as.call.field_values && e->as.call.field_values[f] ? e->as.call.field_values[f] : fd->default_value;
            if (!x) {
                unsupported(g, e->line, "this variant");
                return t;
            }
            ElemVal ev = elem_value(g, x, fd->type);
            emit(g, "lea rax, %s", temp_addr_d(g, t.k, sts.items[id].voff[v][f]));
            if (fd->boxed) put_boxed(g, &ev, fd);
            else put_elem(g, &ev);
        }
        if (v) emit(g, "mov qword %s, %d", temp_addr(g, t.k), v);
    } else if (e->as.field.field) {
        emit(g, "mov qword %s, %d", temp_addr(g, t.k), e->as.field.field);
    }
    return t;
}

/* p?.f: none when p is none, else p's field f (as an optional) */
static TV gen_safe_field(N *g, Expr *e) {
    Expr *obj = e->as.field.object;
    Type *st = obj->type->elem;
    int mk = mkind(e->type);
    if (!is_opt(obj->type) || !is_struct(st) || !mk) {
        unsupported_expr(g, e);
        return new_temp(g, MK_TXT);
    }
    TV o = gen_struct(g, obj);
    TV t = new_temp(g, mk);
    Type *ft = st->decl->fields.items[e->as.field.field].type;
    int skip = new_label(g);
    tv_addr(g, o, "r10");
    emit(g, "cmp qword [r10], 0");
    emit(g, "je L%d", skip);
    emit(g, "add r10, %d", 8 + field_off(st, e->as.field.field));
    Field *fd = &st->decl->fields.items[e->as.field.field];
    if (fd->boxed) { /* out of its box: the whole field when it's optional, else the value with a flag */
        emit(g, "mov rdx, r10");
        emit(g, "lea rcx, %s", ft->kind == TY_OPTIONAL ? temp_addr(g, t.k) : temp_addr_d(g, t.k, 8));
        emit(g, "lea r8, [rel SD%d]", struct_id(ft));
        emit(g, "call msrn_rbox_get");
        if (ft->kind != TY_OPTIONAL) emit(g, "mov qword %s, 1", temp_addr(g, t.k));
    } else if (ft->kind == TY_OPTIONAL) { /* the field is optional itself: p?.f is it */
        emit(g, "lea r11, %s", temp_addr(g, t.k));
        copy_val(g, elem_kind(ft));
    } else {
        emit(g, "lea r11, %s", temp_addr_d(g, t.k, 8));
        copy_val(g, elem_kind(ft));
        emit(g, "mov qword %s, 1", temp_addr(g, t.k));
    }
    put_label(g, skip);
    return t;
}

/* d.get(k) as an optional value (is_dict_get: above) */
static TV gen_dict_get(N *g, Expr *e) {
    TV t = new_temp(g, mkind(e->type));
    int skip = new_label(g);
    dict_find(g, e);
    emit(g, "test rax, rax");
    emit(g, "jz L%d", skip);
    emit(g, "mov r10, rax");
    emit(g, "lea r11, %s", temp_addr_d(g, t.k, 8));
    copy_val(g, elem_kind(e->as.call.receiver->type->elem));
    emit(g, "mov qword %s, 1", temp_addr(g, t.k));
    put_label(g, skip);
    return t;
}

/* a ?? b (other than d.get(k) ?? b): a's value if it has one, else b */
static bool is_coalesce(Expr *e) {
    return e->kind == EX_BINARY && e->as.binary.op == TOK_QQ && !is_get_or(e) && is_opt(e->as.binary.left->type);
}

static TV gen_coalesce(N *g, Expr *e) {
    int mk = mkind(e->type);
    Expr *l = e->as.binary.left;
    TV a = gen_struct(g, l);
    TV t = new_temp(g, mk);
    int other = new_label(g), end = new_label(g);
    tv_addr(g, a, "r10");
    emit(g, "cmp qword [r10], 0");
    emit(g, "je L%d", other);
    if (e->type->kind == TY_OPTIONAL) { /* both optional: a itself */
        emit(g, "lea r11, %s", temp_addr(g, t.k));
        copy_val(g, elem_kind(e->type));
    } else {
        emit(g, "add r10, 8");
        emit(g, "lea r11, %s", temp_addr(g, t.k));
        copy_val(g, elem_kind(e->type));
    }
    emit(g, "jmp L%d", end);
    put_label(g, other);
    TV b = gen_as_mk(g, e->as.binary.right, mk);
    give(g, b, F(g, "lea r11, %s", temp_addr(g, t.k)));
    put_label(g, end);
    return t;
}

/* ... with an int, float or bool result: into rax / xmm0 */
static void gen_coalesce_scalar(N *g, Expr *e) {
    int other = new_label(g), end = new_label(g);
    TV a = gen_struct(g, e->as.binary.left);
    tv_addr(g, a, "rax");
    emit(g, "cmp qword [rax], 0");
    emit(g, "je L%d", other);
    load_ek(g, elem_kind(e->type), "[rax+8]");
    emit(g, "jmp L%d", end);
    put_label(g, other);
    gen_as(g, e->as.binary.right, e->type);
    put_label(g, end);
}

static TV gen_struct(N *g, Expr *e) {
    if (is_value_comp(e)) return value_comp_tv(g, e);
    TV none = {TV_STATIC, 0, 0, false, MK_TXT, 0, false};
    if (g->why) return none;
    if (!is_agg(e->type) && !is_fnv(e->type) && !is_iface(e->type)) {
        unsupported_expr(g, e);
        return none;
    }
    switch (e->kind) {
    case EX_NONE: return new_temp(g, mkind(e->type)); /* all zero */
    case EX_TUPLE: return gen_tuple(g, e);
    case EX_SAFE_FIELD: return gen_safe_field(g, e);
    case EX_NAME: {
        RefKind ref = e->as.name.ref;
        if (ref == REF_FIELD) return field_tv(g, e);
        Home *h = root_home(g, e);
        if (h) return home_tv(h);
        break;
    }
    case EX_FIELD:
        if (e->as.field.variant_of) return gen_variant(g, e);
        if (is_field(e)) return field_tv(g, e);
        break;
    case EX_INDEX:
        if (is_tuple_part(e)) return field_tv(g, e);
        if (is_elem_index(e)) { /* ps[i]: a copy */
            elem_read_addr(g, e);
            return elem_to_temp(g, mkind(e->type));
        }
        break;
    case EX_COND: {
        int mk = mkind(e->type);
        TV t = new_temp(g, mk);
        int f = new_label(g), end = new_label(g);
        cond_jump(g, e->as.cond.cond, f, false);
        TV a = gen_as_mk(g, e->as.cond.then, mk);
        give(g, a, F(g, "lea r11, %s", temp_addr(g, t.k)));
        emit(g, "jmp L%d", end);
        put_label(g, f);
        TV b = gen_as_mk(g, e->as.cond.els, mk);
        give(g, b, F(g, "lea r11, %s", temp_addr(g, t.k)));
        put_label(g, end);
        return t;
    }
    case EX_BINARY:
        if (is_get_or(e)) return gen_get_or(g, e);
        if (is_coalesce(e)) return gen_coalesce(g, e);
        break;
    case EX_TRY: return gen_managed_call(g, e);
    case EX_CALL:
        if (e->as.call.kind == CALL_VARIANT) return gen_variant(g, e);
        if (is_dict_get(e)) return gen_dict_get(g, e);
        return gen_managed_call(g, e);
    default: break;
    }
    unsupported_expr(g, e);
    return none;
}

/* a == b / a != b for structs, enums and optionals: in the runtime, by the
   type's descriptor. x == none just looks at x's first word; a T compared
   with a T? is wrapped first. */
static void struct_compare(N *g, TokenKind op, Expr *l, Expr *r) {
    Type *ot = l->type->kind == TY_OPTIONAL ? l->type : r->type;
    int mk = mkind(ot);
    if (l->kind == EX_NONE || r->kind == EX_NONE) {
        TV a = gen_struct(g, l->kind == EX_NONE ? r : l);
        tv_addr(g, a, "rax");
        emit(g, "cmp qword [rax], 0");
        emit(g, "set%s al", op == TOK_EQEQ ? "e" : "ne");
        emit(g, "movzx eax, al");
        return;
    }
    TV a = stable(g, gen_as_mk(g, l, mk), r), b = gen_as_mk(g, r, mk);
    tv_addr(g, a, "rcx");
    tv_addr(g, b, "rdx");
    kind_to(g, "r8", mk - MK_STRUCT + EK_STRUCT);
    emit(g, "call msrn_val_eq");
    if (op == TOK_BANGEQ) emit(g, "xor eax, 1");
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void gen_block(N *g, Block *b);
static bool mentions(Expr *e, Local *l);

/* local = e for txt and lists: the new value is made owned (borrowed ones
   get +1), then the old value is released, then the new one is copied in.
   In that order, s = s and xs = xs + [1] are both right. */
static void store_managed(N *g, Home *h, Expr *e) {
    TV v = gen_as_mk(g, e, h->mk);
    if (g->why) return;
    own(g, v);
    if (mk_rc(h->mk)) {
        home_addr(g, h, "rcx");
        call_release(g, h->mk);
    }
    home_addr(g, h, "r11");
    copy_to_r11(g, v);
    moved(g, v);
}

/* x = f(...) declaring x (text, a list, a struct): x's old value (a loop's
   last round) is released and its slot emptied, then f writes its result
   there directly, instead of into a temporary copied over and emptied. Only
   for a declaration: nothing else can hold x's address yet, and the call
   can't read x. If the call fails, x is left empty. */
static bool store_call_into(N *g, Home *h, Expr *e) {
    if (!h || !h->mk || h->ptr || h->bits || h->reg >= 0) return false;
    Expr *c = e->kind == EX_TRY ? e->as.try_.operand : e;
    if (c->kind != EX_CALL || (c->as.call.kind != CALL_FN && c->as.call.kind != CALL_METHOD) || !c->as.call.fn ||
        c->as.call.fn->is_extern || mkind(e->type) != h->mk || mkind(ret_of(c->as.call.fn)) != h->mk)
        return false;
    if (mk_rc(h->mk)) {
        home_addr(g, h, "rcx");
        call_release(g, h->mk);
        for (int k = 0; k < mk_size(h->mk); k += 8) emit(g, "mov qword [rbp-%d], 0", h->off - k);
    }
    g->out_into = c;
    g->out_tv = home_tv(h);
    g->out_used = false;
    TV v = gen_as_mk(g, e, h->mk);
    g->out_into = NULL;
    if (g->why || g->out_used) return true;
    own(g, v); /* not taken up after all: stored as usual (the slot is empty) */
    home_addr(g, h, "r11");
    copy_to_r11(g, v);
    moved(g, v);
    return true;
}

static void store(N *g, Home *h, Expr *e) {
    if (h->mk) {
        store_managed(g, h, e);
        return;
    }
    const char *dst = home_op(g, h);
    if (h->isf) {
        const char *op = fop(g, e);
        if (op && h->reg >= 0) {
            emit(g, "movsd %s, %s", dst, op);
            return;
        }
        if (h->reg >= 0 && flt_to(g, e, 6 + h->reg)) return;
        gen_flt(g, e);
        emit(g, "movsd %s, xmm0", dst);
        return;
    }
    const char *op = iop(g, e, true);
    if (op && !(is_mem(dst) && is_mem(op))) {
        emit(g, "mov %s, %s", dst, op);
        return;
    }
    if (h->reg >= 0 && int_to(g, e, dst)) return;
    gen_int(g, e);
    emit(g, "mov %s, rax", dst);
}

static Home *need_home(N *g, Local *l, int line);

/* a, b = value: the tuple is computed (into a copy of its own when it is a
   variable, since the names may include parts of it), then each name gets
   its element, as by assignment. */
static void gen_unpack(N *g, Stmt *s) {
    Expr *v = s->as.unpack.value;
    Type *tt = v->type;
    if (!is_tuple(tt)) {
        unsupported(g, s->line, "unpacking %s", tt->name);
        return;
    }
    int id = struct_id(tt);
    for (int i = 0; i < s->as.unpack.names.len; i++) {
        Local *l = s->as.unpack.locals ? s->as.unpack.locals[i] : NULL;
        if (l && l->type != tt->elems[i]) {
            unsupported(g, s->line, "unpacking %s into a %s", tt->elems[i]->name, l->type->name);
            return;
        }
    }
    TV src = gen_struct(g, v);
    if (g->why) return;
    if (!(src.kind == TV_TEMP && src.owned)) {
        TV c = new_temp(g, src.mk);
        emit(g, "lea r11, %s", temp_addr(g, c.k));
        copy_to_r11(g, src);
        tv_addr(g, c, "rcx");
        call_retain(g, src.mk);
        src = c;
    }
    for (int i = 0; i < s->as.unpack.names.len && !g->why; i++) {
        Local *l = s->as.unpack.locals ? s->as.unpack.locals[i] : NULL;
        if (!l) continue;
        Home *h = need_home(g, l, s->line);
        if (!h) return;
        int off = sts.items[id].off[i], ek = elem_kind(l->type);
        if (h->mk) { /* release the old value, copy the element, retain it */
            if (mk_rc(h->mk)) {
                home_addr(g, h, "rcx");
                call_release(g, h->mk);
            }
            tv_addr(g, src, "r10");
            if (off) emit(g, "add r10, %d", off);
            home_addr(g, h, "r11");
            copy_bytes(g, mk_size(h->mk));
            if (mk_rc(h->mk)) {
                home_addr(g, h, "rcx");
                call_retain(g, h->mk);
            }
        } else {
            tv_addr(g, src, "r10");
            load_ek(g, ek, F(g, "[r10+%d]", off));
            emit(g, ek_flt(ek) ? "movsd %s, xmm0" : "mov %s, rax", home_op(g, h));
        }
    }
}

static Home *need_home(N *g, Local *l, int line) {
    Home *h = home_of(g, l);
    if (!h) unsupported(g, line, "values of type %s", l->type->name);
    return h;
}

static TokenKind compound_op(TokenKind op) {
    switch (op) {
    case TOK_PLUS_EQ: return TOK_PLUS;
    case TOK_MINUS_EQ: return TOK_MINUS;
    case TOK_STAR_EQ: return TOK_STAR;
    case TOK_SLASH_EQ: return TOK_SLASH;
    case TOK_SLASHSLASH_EQ: return TOK_SLASHSLASH;
    case TOK_PERCENT_EQ: return TOK_PERCENT;
    case TOK_AMP_EQ: return TOK_AMP;
    case TOK_PIPE_EQ: return TOK_PIPE;
    case TOK_CARET_EQ: return TOK_CARET;
    case TOK_SHL_EQ: return TOK_SHL;
    case TOK_SHR_EQ: return TOK_SHR;
    default: return TOK_EOF;
    }
}

/* Does e contain a call (something that can print or change variables)?
   Reading names, fields and elements twice is harmless. */
static bool has_call(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_STRING:
    case EX_NONE:
    case EX_NAME: return false;
    case EX_SAFE_FIELD: return has_call(e->as.field.object);
    case EX_UNARY: return has_call(e->as.unary.operand);
    case EX_BINARY: return has_call(e->as.binary.left) || has_call(e->as.binary.right);
    case EX_COND: return has_call(e->as.cond.cond) || has_call(e->as.cond.then) || has_call(e->as.cond.els);
    case EX_INDEX: return has_call(e->as.index.object) || has_call(e->as.index.index);
    case EX_FIELD: return has_call(e->as.field.object);
    case EX_RANGE: return has_call(e->as.range.lo) || has_call(e->as.range.hi);
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (has_call(e->as.interp.parts.items[i].expr)) return true;
        return false;
    case EX_CALL: /* built-ins that change nothing and print nothing read like names */
        if (e->as.call.kind == CALL_BUILTIN && (e->as.call.builtin == BI_LEN || e->as.call.builtin == BI_ABS)) {
            if (has_call(e->as.call.receiver)) return true;
            for (int i = 0; i < e->as.call.args.len; i++)
                if (has_call(e->as.call.args.items[i].value)) return true;
            return false;
        }
        return true;
    default: return true;
    }
}

/* Does evaluating the target's indices twice do anything different? */
static bool index_chain_calls(Expr *t) {
    for (;;) {
        if (is_elem_index(t)) {
            if (has_call(t->as.index.index)) return true;
            t = t->as.index.object;
        } else if (t->kind == EX_FIELD) {
            t = t->as.field.object;
        } else {
            return false;
        }
    }
}

/* has_call, not counting the subexpression skip (the d.get(k) ?? x being replaced). */
static bool has_call_but(Expr *e, Expr *skip) {
    if (!e || e == skip) return false;
    switch (e->kind) {
    case EX_BINARY: return has_call_but(e->as.binary.left, skip) || has_call_but(e->as.binary.right, skip);
    case EX_UNARY: return has_call_but(e->as.unary.operand, skip);
    case EX_COND: return has_call_but(e->as.cond.cond, skip) || has_call_but(e->as.cond.then, skip) || has_call_but(e->as.cond.els, skip);
    default: return has_call(e);
    }
}
/* The same variable or field chain (a.b.c), named twice. */
static bool same_place(Expr *a, Expr *b) {
    if (!a || !b || a->kind != b->kind) return false;
    if (a->kind == EX_NAME)
        return a->as.name.ref == b->as.name.ref && (a->as.name.ref == REF_LOCAL ? a->as.name.local == b->as.name.local : a->as.name.name == b->as.name.name);
    if (a->kind == EX_FIELD) return a->as.field.name == b->as.field.name && same_place(a->as.field.object, b->as.field.object);
    return false;
}
/* The one `d.get(k) ?? x` inside e (count says how many there are). */
static Expr *find_get_or(Expr *e, Expr *d, Expr *k, int *count) {
    if (!e) return NULL;
    if (is_get_or(e) && same_place(e->as.binary.left->as.call.receiver, d) && same_place(e->as.binary.left->as.call.args.items[0].value, k)) {
        (*count)++;
        return e;
    }
    Expr *r = NULL, *x;
    switch (e->kind) {
    case EX_BINARY:
        if ((x = find_get_or(e->as.binary.left, d, k, count))) r = x;
        if ((x = find_get_or(e->as.binary.right, d, k, count))) r = x;
        return r;
    case EX_UNARY: return find_get_or(e->as.unary.operand, d, k, count);
    case EX_COND:
        if ((x = find_get_or(e->as.cond.cond, d, k, count))) r = x;
        if ((x = find_get_or(e->as.cond.then, d, k, count))) r = x;
        if ((x = find_get_or(e->as.cond.els, d, k, count))) r = x;
        return r;
    default: return NULL;
    }
}
/* d[k] = f(d.get(k) ?? x) for a dict of numbers or bools (the counting
   idiom): one runtime call finds the key's slot (putting the key in when
   it's new), then the value is computed and stored there. Only when
   nothing in f can change d (no calls) and k and d are variables. */
static bool gen_upsert(N *g, Stmt *s) {
    Expr *t = s->as.assign.target, *value = s->as.assign.value;
    if (s->as.assign.op != TOK_EQ || !is_dict_index(t)) return false;
    Expr *d = t->as.index.object, *k = t->as.index.index;
    Type *dt = d->type;
    if (!is_scalar(dt->elem) || !(k->kind == EX_NAME && k->as.name.ref == REF_LOCAL) || k->type != dt->key) return false;
    if (!(d->kind == EX_NAME || d->kind == EX_FIELD)) return false;
    int count = 0;
    Expr *go = find_get_or(value, d, k, &count);
    if (!go || count != 1 || has_call(go->as.binary.right) || has_call_but(value, go)) return false;
    int vek = elem_kind(dt->elem), pushed = 0;
    KeySrc ks = key_src(g, k, &pushed);
    int found = push_tmp(g), addr = push_tmp(g), old = push_tmp(g);
    if (!lvalue_addr(g, d)) return true;
    emit(g, "mov rcx, rax");
    key_to(g, &ks, "rdx");
    if (elem_kind(dt->key) == EK_TXT) { /* every scalar value is 8 bytes there */
        kind_to(g, "r8", vek);
        emit(g, "lea r9, %s", tmp_op(g, found) + 6);
        emit(g, "call msrn_dict_upsert_t8");
    } else {
        if (g->stack_args < 5) g->stack_args = 5;
        kind_to(g, "r8", elem_kind(dt->key));
        kind_to(g, "r9", vek);
        emit(g, "lea rax, %s", tmp_op(g, found) + 6);
        emit(g, "mov qword [rsp+32], rax");
        emit(g, "call msrn_dict_upsert");
    }
    emit(g, "mov %s, rax", tmp_op(g, addr));
    int miss = new_label(g), have = new_label(g);
    emit(g, "cmp %s, 0", tmp_op(g, found));
    emit(g, "je L%d", miss);
    load_ek(g, vek, "[rax]"); /* the value that was there */
    emit(g, ek_flt(vek) ? "movsd %s, xmm0" : "mov %s, rax", tmp_op(g, old));
    emit(g, "jmp L%d", have);
    put_label(g, miss);
    gen_as(g, go->as.binary.right, dt->elem);
    emit(g, ek_flt(vek) ? "movsd %s, xmm0" : "mov %s, rax", tmp_op(g, old));
    put_label(g, have);
    Expr *saved = g->subst;
    const char *saved_op = g->subst_op;
    g->subst = go;
    g->subst_op = tmp_op(g, old);
    gen_as(g, value, dt->elem);
    g->subst = saved;
    g->subst_op = saved_op;
    emit(g, "mov r11, %s", tmp_op(g, addr));
    if (ek_flt(vek)) store_ek(g, vek, "[r11]");
    else {
        emit(g, "mov rcx, rax");
        store_ek(g, vek, "[r11]");
    }
    g->tmp -= 3 + pushed;
    return true;
}

static void gen_assign(N *g, Stmt *s) {
    Expr *t = s->as.assign.target, *v = s->as.assign.value;
    Home fake, *h;
    Home *bh = borrowing_home(g, s->as.assign.declares);
    if (bh) {
        store_address(g, bh, v);
        return;
    }
    if (store_bits(g, s->as.assign.declares, v)) return;
    if (store_taken(g, s->as.assign.declares, v)) return;
    int lfo = elem_kind(t->type) == EK_INT || elem_kind(t->type) == EK_U64 || elem_kind(t->type) == EK_FLOAT ? local_field_off(g, t) : 0;
    if (lfo) { /* p.x = v for a struct local: its slot works like a variable's */
        Home f = {t, is_flt(t->type), MK_NONE, false, 0, -1, lfo, false, 0, 0, 0, NULL, NULL, 0, false, 0};
        fake = f;
        h = &fake;
        goto scalar;
    }
    if (gen_upsert(g, s)) return;
    Field *bf = boxed_field(t);
    if (bf) { /* p.left = v: the value, owned, moves into a new box; the old box is released */
        ElemVal ev = elem_value(g, v, bf->type); /* owned (+1) */
        if (!lvalue_addr(g, t)) return; /* the slot, its list made unshared on the way */
        emit(g, "mov rcx, rax");
        tv_addr(g, ev.tv, "rdx");
        emit(g, "lea r8, [rel SD%d]", struct_id(bf->type));
        emit(g, "call msrn_rbox_set");
        moved(g, ev.tv);
        return;
    }
    if (is_dict_index(t) && s->as.assign.op == TOK_EQ) { /* d[k] = v inserts or replaces: value, key, then the dict */
        ElemVal ev = elem_value(g, v, t->type);
        dict_put(g, t->as.index.object, NULL, t->as.index.index, &ev, t->as.index.object->type);
        return;
    }
    if (is_elem_index(t) || is_field(t)) { /* xs[i] = v, grid[i][j] += v, p.name = v, ps[i].x += v */
        Expr *value = v;
        int ahead = 0;
        if (s->as.assign.op != TOK_EQ) { /* xs[i] op= v  ->  xs[i] = xs[i] op v */
            if (index_chain_calls(t)) {
                unsupported(g, s->line, "a compound assignment whose index calls a function");
                return;
            }
            if (has_call(v) && is_scalar(v->type) && g->nextra < 4) {
                /* like C: a value that calls is computed before the target is
                   read (so its output comes before a missing-key panic) */
                Local *l = arena_new(g->arena, Local);
                l->name = "<value>";
                l->type = v->type;
                Expr *nm = arena_new(g->arena, Expr);
                nm->kind = EX_NAME;
                nm->line = v->line;
                nm->type = v->type;
                nm->as.name.name = l->name;
                nm->as.name.ref = REF_LOCAL;
                nm->as.name.local = l;
                gen_as(g, v, v->type);
                int slot = push_tmp(g);
                ahead = 1;
                emit(g, is_flt(v->type) ? "movsd %s, xmm0" : "mov %s, rax", tmp_op(g, slot));
                Home hx = {l, is_flt(v->type), MK_NONE, false, 0, -1, g->locals_top + 8 * slot, false, 0, 0, 0, NULL, NULL, 0, false, 0};
                g->extra[g->nextra++] = hx;
                v = nm;
            }
            Expr *x = arena_new(g->arena, Expr);
            x->kind = EX_BINARY;
            x->line = s->line;
            x->col = s->col;
            x->type = t->type;
            x->as.binary.op = compound_op(s->as.assign.op);
            x->as.binary.left = t;
            x->as.binary.right = v;
            x->as.binary.operand_type = s->as.assign.operand_type ? s->as.assign.operand_type : t->type;
            value = x;
        }
        int fd;
        VList *fv = is_scalar(t->type) ? fast_place(g, t, &fd) : NULL;
        if (fv) { /* xs[i].f = v in a versioned loop: the value goes straight in */
            int ek = elem_kind(t->type);
            int64_t cv;
            if (!ek_flt(ek) && lit_int(value, &cv) && fits32(cv)) { /* a constant: one store */
                const char *mem = fast_mem(g, fv, fd);
                switch (elem_size(ek)) {
                case 1: emit(g, "mov byte %s, %d", mem, (int)(int8_t)cv); break;
                case 2: emit(g, "mov word %s, %d", mem, (int)(int16_t)cv); break;
                case 4: emit(g, "mov dword %s, %d", mem, (int)(int32_t)cv); break;
                default: emit(g, "mov qword %s, %lld", mem, (long long)cv); break;
                }
            } else if (ek == EK_FLOAT && f64t(value->type) && flt_tree(g, value, 0, &(bool){false})) { /* from whichever register it ends in */
                int x = flt_some(g, value, 0);
                emit(g, "movsd qword %s, xmm%d", fast_mem(g, fv, fd), x);
            } else {
                if (ek_flt(ek) || !int_to(g, value, "rcx")) {
                    gen_as(g, value, t->type);
                    if (!ek_flt(ek)) emit(g, "mov rcx, rax");
                }
                store_ek(g, ek, fast_mem(g, fv, fd));
            }
            if (ahead) {
                g->nextra--;
                g->tmp--;
            }
            return;
        }
        Indices ix = {0};
        if (lvalue_indices(g, t, &ix)) {
            ElemVal ev = elem_value(g, value, t->type);
            if (lvalue_walk(g, t, &ix)) replace_elem(g, &ev);
        }
        indices_done(g, &ix);
        if (ahead) {
            g->nextra--;
            g->tmp--;
        }
        return;
    }
    if (t->kind != EX_NAME || t->as.name.ref != REF_LOCAL) {
        unsupported(g, s->line, t->kind == EX_INDEX ? "assigning to this kind of item" : "assigning to this");
        return;
    }
    h = need_home(g, t->as.name.local, s->line);
    if (!h) return;
scalar:
    if (s->as.assign.op == TOK_EQ) {
        if (h->mk && t->kind == EX_NAME && s->as.assign.declares && s->as.assign.declares == t->as.name.local && store_call_into(g, h, v))
            return;
        store(g, h, v);
        return;
    }
    TokenKind bin = compound_op(s->as.assign.op);
    if (h->mk == MK_TXT) {
        if (bin != TOK_PLUS) {
            unsupported(g, s->line, "this operator on txt");
            return;
        }
        bool fmt = v->kind == EX_INTERP || (v->kind == EX_CALL && v->as.call.kind == CALL_CONVERT && !is_txt(v->as.call.args.items[0].value->type));
        if (fmt && !mentions(v, t->as.name.local)) { /* format straight into s (it's empty meanwhile) */
            Pieces ps = {0};
            int pushed = 0;
            Expr *x = v->kind == EX_INTERP ? v : v->as.call.args.items[0].value;
            if (add_piece(g, &ps, x, NULL, &pushed, NULL, 0)) {
                home_addr(g, h, "rcx");
                emit(g, "call msrn_take");
                emit_pieces(g, &ps, &pushed);
                home_addr(g, h, "rcx");
                emit(g, "call msrn_finish");
            }
            g->tmp -= pushed;
            vec_free(&ps);
            return;
        }
        TV b = gen_txt(g, v); /* s += b: grows s in place when nobody shares it */
        tv_addr(g, b, "rdx");
        home_addr(g, h, "rcx");
        emit(g, "call msrn_txt_append");
        return;
    }
    if (!h->isf && (bin == TOK_PLUS || bin == TOK_MINUS) && is_i64(t->type)) { /* x += 1: in place */
        const char *dst = home_op(g, h), *op = iop(g, v, true);
        if (op && !(is_mem(dst) && is_mem(op))) {
            emit(g, "%s %s, %s", bin == TOK_PLUS ? "add" : "sub", dst, op);
            if (checks(g)) emit(g, "jo L%d", panic_label(g, bin == TOK_PLUS ? "integer overflow in +" : "integer overflow in -", s->line));
            return;
        }
    }
    Expr *x = arena_new(g->arena, Expr);
    x->kind = EX_BINARY;
    x->line = s->line;
    x->col = s->col;
    x->type = t->type;
    x->as.binary.op = bin;
    x->as.binary.left = t;
    x->as.binary.right = v;
    x->as.binary.operand_type = s->as.assign.operand_type ? s->as.assign.operand_type : t->type;
    store(g, h, x);
}

/* Does e read local l? */
static bool mentions(Expr *e, Local *l) {
    if (!e) return false;
    switch (e->kind) {
    case EX_NAME: return e->as.name.ref == REF_LOCAL && e->as.name.local == l;
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_STRING:
    case EX_NONE: return false;
    case EX_UNARY: return mentions(e->as.unary.operand, l);
    case EX_BINARY: return mentions(e->as.binary.left, l) || mentions(e->as.binary.right, l);
    case EX_COND: return mentions(e->as.cond.cond, l) || mentions(e->as.cond.then, l) || mentions(e->as.cond.els, l);
    case EX_INDEX: return mentions(e->as.index.object, l) || mentions(e->as.index.index, l);
    case EX_FIELD:
    case EX_SAFE_FIELD: return e->as.field.object && mentions(e->as.field.object, l);
    case EX_RANGE: return mentions(e->as.range.lo, l) || mentions(e->as.range.hi, l);
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (mentions(e->as.interp.parts.items[i].expr, l)) return true;
        return false;
    case EX_CALL:
        if (mentions(e->as.call.receiver, l)) return true;
        if (e->as.call.kind == CALL_VALUE && mentions(e->as.call.callee, l)) return true;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (mentions(e->as.call.args.items[i].value, l)) return true;
        return false;
    default: return true; /* unsure: assume it does */
    }
}

/* Does computing e make txt temporaries? */
static bool makes_txt(Expr *e) {
    if (!e) return false;
    if (mkind(e->type) && e->kind != EX_STRING && e->kind != EX_NAME && e->kind != EX_NONE) return true;
    switch (e->kind) {
    case EX_UNARY: return makes_txt(e->as.unary.operand);
    case EX_BINARY: return makes_txt(e->as.binary.left) || makes_txt(e->as.binary.right);
    case EX_COND: return makes_txt(e->as.cond.cond) || makes_txt(e->as.cond.then) || makes_txt(e->as.cond.els);
    case EX_INDEX: return makes_txt(e->as.index.object) || makes_txt(e->as.index.index);
    case EX_FIELD: return makes_txt(e->as.field.object);
    case EX_TRY: return makes_txt(e->as.try_.operand);
    case EX_RANGE: return makes_txt(e->as.range.lo) || makes_txt(e->as.range.hi);
    case EX_CALL:
        if (makes_txt(e->as.call.receiver)) return true;
        if (e->as.call.kind == CALL_VALUE && makes_txt(e->as.call.callee)) return true;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (makes_txt(e->as.call.args.items[i].value)) return true;
        return false;
    default: return false;
    }
}

/* The condition of an if or while. When it makes txt temporaries, it is
   decided first and they are released before jumping, so a break or a
   loop's next round can't skip their release. */
static void cond_stmt(N *g, Expr *c, int label, bool when) {
    if (!makes_txt(c)) {
        cond_jump(g, c, label, when);
        return;
    }
    int mark = g->tt;
    gen_int(g, c);
    int t = push_tmp(g);
    emit(g, "mov %s, rax", tmp_op(g, t));
    release_temps(g, mark);
    emit(g, "cmp %s, 0", tmp_op(g, t));
    emit(g, "j%s L%d", when ? "ne" : "e", label);
    g->tmp--;
}

static void cmp_homes(N *g, Home *a, Home *b) {
    const char *x = home_op(g, a), *y = home_op(g, b);
    if (is_mem(x) && is_mem(y)) {
        emit(g, "mov rax, %s", y);
        y = "rax";
    }
    emit(g, "cmp %s, %s", x, y);
}

static struct NRegion *region_of(N *g, Stmt *loop) {
    for (int k = 0; k < g->rls.len; k++)
        if (g->rls.items[k]->loop == loop) return g->rls.items[k];
    return NULL;
}

/* Leaving an iteration that has a region: the body's own managed locals
   are released and emptied (nothing else can hold what they hold), then
   the region ends. Keeps no registers. */
static void region_leave(N *g, struct NRegion *r) {
    for (int k = 0; k < r->keys.len; k++) {
        Home *h = home_of(g, r->keys.items[k]);
        if (!h || !h->mk || h->ptr || h->bits || !mk_rc(h->mk)) continue;
        emit(g, "lea rcx, [rbp-%d]", h->off);
        call_release(g, h->mk);
        for (int b = 0; b < mk_size(h->mk); b += 8) emit(g, "mov qword [rbp-%d], 0", h->off - b);
    }
    emit(g, "call msrn_region_end");
}

static void gen_loop_body(N *g, Stmt *loop, Block *b, int brk, int cont) {
    struct NRegion *r = region_of(g, loop);
    int inner = cont;
    if (r) {
        emit(g, "call msrn_region_begin");
        inner = new_label(g); /* continue comes here: the region ends first */
    }
    vec_push(&g->brk, brk);
    vec_push(&g->cont, inner);
    vec_push(&g->loop_defers, g->defers.len);
    vec_push(&g->loop_rg, r);
    vec_push(&g->loop_tt, g->tt);
    gen_block(g, b);
    g->loop_tt.len--;
    g->brk.len--;
    g->cont.len--;
    g->loop_defers.len--;
    g->loop_rg.len--;
    if (r) {
        put_label(g, inner);
        region_leave(g, r);
    }
}

/* The loop's own reference ends with the loop, not with the block around
   it: d.remove(k) just after `for k in d: ... break` then changes d in place
   instead of copying it (the release at the block's end finds nothing). */
static void end_snapshot(N *g, Home *h) {
    if (h->ptr || !mk_rc(h->mk)) return;
    home_addr(g, h, "rcx");
    call_release(g, h->mk);
    for (int k = 0; k < mk_size(h->mk); k += 8) emit(g, "mov qword [rbp-%d], 0", h->off - k);
}

/* for c in s: the loop keeps its own reference to s; each round the runtime
   moves c to the next character (a view sharing s's buffer). */
static void gen_for_txt(N *g, Stmt *s) {
    Home *v = home_of(g, s->as.for_.local), *it = home_of(g, &s->as.for_.iter), *off = home_of(g, &s->as.for_.step);
    if (!v || !it || !off) {
        unsupported(g, s->line, "this loop");
        return;
    }
    int mark = g->tt;
    if (it->ptr) store_address(g, it, s->as.for_.iter); /* own.c: read in place, no snapshot */
    else store_managed(g, it, s->as.for_.iter);
    release_temps(g, mark);
    emit(g, "mov %s, 0", home_op(g, off));
    int cond = new_label(g), end = new_label(g);
    put_loop_label(g, cond);
    emit(g, "lea rcx, [rbp-%d]", v->off);
    home_addr(g, it, "rdx");
    emit(g, "mov r8, %s", home_op(g, off));
    emit(g, "call msrn_txt_next");
    emit(g, "test rax, rax");
    emit(g, "js L%d", end);
    emit(g, "mov %s, rax", home_op(g, off));
    gen_loop_body(g, s, &s->as.for_.body, end, cond);
    emit(g, "jmp L%d", cond);
    put_label(g, end);
    end_snapshot(g, it);
}

/* for x in xs / for k in d: over a snapshot (the loop's own reference), so
   changing xs or d inside the loop copies it instead of disturbing the
   iteration. A dict loop asks the runtime for the next live entry. */
static void gen_for_list(N *g, Stmt *s) {
    bool dict = s->as.for_.iter_kind == FOR_DICT;
    Local *l = s->as.for_.local;
    Home *v = home_of(g, l), *snap = home_of(g, &s->as.for_.iter), *ix = home_of(g, &s->as.for_.step);
    if (!v || !snap || !ix) {
        unsupported(g, s->line, "for loops over %s", s->as.for_.iter->type->name);
        return;
    }
    int ek = elem_kind(l->type), size = elem_size(ek);
    int mark = g->tt;
    if (snap->ptr) store_address(g, snap, s->as.for_.iter); /* own.c: read in place, no snapshot */
    else store_managed(g, snap, s->as.for_.iter);
    release_temps(g, mark);
    emit(g, "mov %s, 0", home_op(g, ix));
    int cond = new_label(g), cont = new_label(g), end = new_label(g);
    put_loop_label(g, cond);
    if (dict) { /* rax = the next key's address; ix = its entry */
        int k = push_tmp(g);
        home_addr(g, snap, "rcx");
        emit(g, "mov rdx, %s", home_op(g, ix));
        emit(g, "lea r8, %s", tmp_op(g, k) + 6);
        emit(g, "call msrn_dict_next");
        emit(g, "test rax, rax");
        emit(g, "js L%d", end);
        emit(g, "mov %s, rax", home_op(g, ix));
        emit(g, "mov rax, %s", tmp_op(g, k));
        g->tmp--;
    } else {
        emit(g, "mov rdx, %s", home_op(g, snap));
        if (snap->ptr) emit(g, "mov rdx, qword [rdx]");
        emit(g, "test rdx, rdx");
        emit(g, "jz L%d", end);
        emit(g, "mov r8, %s", home_op(g, ix));
        emit(g, "cmp r8, qword [rdx+8]");
        emit(g, "jge L%d", end);
        elem_addr(g, size);
    }
    if (v->ptr) { /* borrowed: the element's address */
        emit(g, "mov %s, rax", home_op(g, v));
    } else if (ek_mk(ek)) { /* the variable gets its own copy (references +1) */
        int mk = ek_mk(ek);
        int t = push_tmp(g);
        emit(g, "mov %s, rax", tmp_op(g, t));
        if (mk_rc(mk)) {
            emit(g, "mov rcx, rax");
            call_retain(g, mk);
            home_addr(g, v, "rcx");
            call_release(g, mk);
            emit(g, "mov r10, %s", tmp_op(g, t));
        } else {
            emit(g, "mov r10, rax");
        }
        home_addr(g, v, "r11");
        copy_bytes(g, size);
        g->tmp--;
    } else {
        load_ek(g, ek, "[rax]");
        emit(g, ek_flt(ek) ? "movsd %s, xmm0" : "mov %s, rax", home_op(g, v));
    }
    Home *ih = s->as.for_.index ? home_of(g, s->as.for_.index) : NULL;
    if (ih) { /* for i, x in enumerate(xs): i is the position */
        emit(g, "mov rax, %s", home_op(g, ix));
        emit(g, "mov %s, rax", home_op(g, ih));
    }
    gen_loop_body(g, s, &s->as.for_.body, end, cont);
    put_label(g, cont);
    emit(g, "add %s, 1", home_op(g, ix));
    emit(g, "jmp L%d", cond);
    put_label(g, end);
    end_snapshot(g, snap);
}

/* ------------------------------------------------------------------ */
/* Two elements at a time (SSE2) in a versioned for-range loop whose   */
/* body only sets elements: every statement is xs[i] = e or xs[i] op= e */
/* over float (or, without overflow checks, int) elements, and e reads */
/* only elements at i, constants and variables the body doesn't set.   */
/* Each element is computed exactly as in the one-at-a-time loop (the  */
/* same operations in the same order), so the results are the same     */
/* bits; the ordinary fast loop does an odd last element.              */
/* ------------------------------------------------------------------ */

static int vconst(N *g, uint64_t bits) {
    for (int i = 0; i < g->vcs.len; i++)
        if (g->vcs.items[i] == bits) return i;
    vec_push(&g->vcs, bits);
    return g->vcs.len - 1;
}

/* An int constant multiplier done with shifts: 2^a, or 2^a + 2^b */
static bool vmul_shifts(int64_t c, int *a, int *b) {
    if (c <= 0) return false;
    int n = __builtin_popcountll((unsigned long long)c);
    if (n > 2) return false;
    *a = 63 - __builtin_clzll((unsigned long long)c);
    *b = n == 2 ? __builtin_ctzll((unsigned long long)c) : -1;
    return true;
}

static bool vtype_ok(const Type *t, bool flt) { return flt ? is_flt(t) && !is_f32(t) : is_i64(t); }

/* Can e be computed into xmm<d> (using xmm<d>..xmm5)? */
static bool vec_ok(N *g, Expr *e, bool flt, int d, Local *iv) {
    if (d > 5) return false;
    int64_t c;
    double f;
    if (flt ? (lit_flt(e, &f) || (is_intlike(e->type) && lit_int(e, &c))) : lit_int(e, &c)) return true;
    if (!vtype_ok(e->type, flt)) return false;
    VList *v = fast_of(e);
    if (v) return elem_kind(v->list->type->elem) == (flt ? EK_FLOAT : EK_INT);
    if (e->kind == EX_NAME) {
        if (e->as.name.ref != REF_LOCAL || e->as.name.local == iv) return false;
        Home *h = home_of(g, e->as.name.local);
        return h && !h->ptr && !h->bits && !h->mk;
    }
    switch (e->kind) {
    case EX_UNARY: return e->as.unary.op == TOK_MINUS && vec_ok(g, e->as.unary.operand, flt, d, iv) && (flt || d < 5);
    case EX_CALL: return flt && is_sqrt_call(e) && vec_ok(g, e->as.call.args.items[0].value, flt, d, iv);
    case EX_BINARY: {
        TokenKind o = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        if (!vtype_ok(e->as.binary.operand_type, flt) || !vtype_ok(l->type, flt)) return false;
        if (flt) {
            if (!ftree_ins(o)) return false;
        } else if (o == TOK_STAR) {
            int a, b;
            Expr *x = lit_int(r, &c) ? l : lit_int(l, &c) ? r : NULL;
            return x && vmul_shifts(c, &a, &b) && vec_ok(g, x, flt, d, iv) && (b < 0 || d < 5);
        } else if (o == TOK_SHL) {
            return lit_int(r, &c) && c >= 0 && c < 64 && vec_ok(g, l, flt, d, iv);
        } else if (o != TOK_PLUS && o != TOK_MINUS && o != TOK_AMP && o != TOK_PIPE && o != TOK_CARET) {
            return false;
        }
        return vec_ok(g, l, flt, d, iv) && vec_ok(g, r, flt, d + 1, iv);
    }
    default: return false;
    }
}

static const char *vins(TokenKind o, bool flt) {
    if (flt) return o == TOK_PLUS ? "addpd" : o == TOK_MINUS ? "subpd" : o == TOK_STAR ? "mulpd" : "divpd";
    return o == TOK_PLUS ? "paddq" : o == TOK_MINUS ? "psubq" : o == TOK_AMP ? "pand" : o == TOK_PIPE ? "por" : "pxor";
}

static void vec_into(N *g, Expr *e, bool flt, int d) {
    int64_t c;
    double f;
    if (flt ? (lit_flt(e, &f) || (lit_int(e, &c) && ((f = (double)c), true))) : lit_int(e, &c)) {
        uint64_t bits;
        if (flt) memcpy(&bits, &f, 8);
        else bits = (uint64_t)c;
        emit(g, "movapd xmm%d, [rel VC%d]", d, vconst(g, bits));
        return;
    }
    VList *v = fast_of(e);
    if (v) {
        emit(g, "movupd xmm%d, %s", d, fast_mem(g, v, 0));
        return;
    }
    if (e->kind == EX_NAME) {
        const char *op = home_op(g, home_of(g, e->as.name.local));
        if (flt) {
            if (!strncmp(op, "xmm", 3)) { /* copy and broadcast in one (SSE2 has no movddup) */
                emit(g, "pshufd xmm%d, %s, 0x44", d, op);
            } else {
                emit(g, "movsd xmm%d, %s", d, op);
                emit(g, "unpcklpd xmm%d, xmm%d", d, d);
            }
        } else {
            emit(g, "movq xmm%d, %s", d, op);
            emit(g, "punpcklqdq xmm%d, xmm%d", d, d);
        }
        return;
    }
    switch (e->kind) {
    case EX_UNARY:
        if (flt) {
            vec_into(g, e->as.unary.operand, flt, d);
            emit(g, "xorpd xmm%d, [rel NEG2]", d);
        } else {
            vec_into(g, e->as.unary.operand, flt, d + 1);
            emit(g, "pxor xmm%d, xmm%d", d, d);
            emit(g, "psubq xmm%d, xmm%d", d, d + 1);
        }
        return;
    case EX_CALL:
        vec_into(g, e->as.call.args.items[0].value, flt, d);
        emit(g, "sqrtpd xmm%d, xmm%d", d, d);
        return;
    case EX_BINARY: {
        TokenKind o = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        if (!flt && o == TOK_STAR) {
            int a = 0, b = -1;
            Expr *x = lit_int(r, &c) ? l : r;
            if (x == r) lit_int(l, &c);
            vmul_shifts(c, &a, &b);
            vec_into(g, x, flt, d);
            if (b >= 0) {
                emit(g, "movdqa xmm%d, xmm%d", d + 1, d);
                emit(g, "psllq xmm%d, %d", d + 1, a);
                if (b) emit(g, "psllq xmm%d, %d", d, b);
                emit(g, "paddq xmm%d, xmm%d", d, d + 1);
            } else if (a) {
                emit(g, "psllq xmm%d, %d", d, a);
            }
            return;
        }
        if (!flt && o == TOK_SHL) {
            lit_int(r, &c);
            vec_into(g, l, flt, d);
            if (c) emit(g, "psllq xmm%d, %d", d, (int)c);
            return;
        }
        bool llit = flt ? (lit_flt(l, &f) || lit_int(l, &c)) : lit_int(l, &c);
        if (llit && (o == TOK_PLUS || o == TOK_STAR || (!flt && o != TOK_MINUS))) { /* commutative: the constant as the operand */
            Expr *x = l;
            l = r;
            r = x;
        }
        vec_into(g, l, flt, d);
        bool lit = flt ? (lit_flt(r, &f) || lit_int(r, &c)) : lit_int(r, &c);
        if (lit) {
            uint64_t bits;
            if (flt) {
                if (!lit_flt(r, &f)) f = (double)c;
                memcpy(&bits, &f, 8);
            } else {
                bits = (uint64_t)c;
            }
            emit(g, "%s xmm%d, [rel VC%d]", vins(o, flt), d, vconst(g, bits));
        } else {
            vec_into(g, r, flt, d + 1);
            emit(g, "%s xmm%d, xmm%d", vins(o, flt), d, d + 1);
        }
        return;
    }
    default: return;
    }
}

/* Is every statement of the loop's body an element store we can pair? *flt:
   whether they are float (else int). Called with the loop's lists in fast_on. */
static bool vec_body(N *g, Stmt *s, bool *flt) {
    if (s->region || !s->as.for_.body.len) return false;
    Local *iv = s->as.for_.local;
    for (int k = 0; k < s->as.for_.body.len; k++) {
        Stmt *st = s->as.for_.body.items[k];
        if (st->kind != ST_ASSIGN || st->except || st->as.assign.declares) return false;
        Expr *t = st->as.assign.target;
        VList *v = fast_of(t);
        if (!v) return false;
        int ek = elem_kind(v->list->type->elem);
        bool f = ek == EK_FLOAT;
        if (!f && (ek != EK_INT || checks(g))) return false;
        if (k == 0) *flt = f;
        else if (f != *flt) return false;
        TokenKind o = st->as.assign.op;
        if (o != TOK_EQ) {
            o = compound_op(o);
            bool fine = f ? ftree_ins(o) != NULL : (o == TOK_PLUS || o == TOK_MINUS || o == TOK_AMP || o == TOK_PIPE || o == TOK_CARET);
            if (!fine || !vec_ok(g, st->as.assign.value, f, 1, iv)) return false;
        } else if (!vec_ok(g, st->as.assign.value, f, 0, iv)) {
            return false;
        }
    }
    return true;
}

static void vec_stmts(N *g, Stmt *s, bool flt) {
    for (int k = 0; k < s->as.for_.body.len; k++) {
        Stmt *st = s->as.for_.body.items[k];
        Expr *t = st->as.assign.target;
        VList *v = fast_of(t);
        if (st->as.assign.op == TOK_EQ) {
            vec_into(g, st->as.assign.value, flt, 0);
        } else {
            emit(g, "movupd xmm0, %s", fast_mem(g, v, 0));
            vec_into(g, st->as.assign.value, flt, 1);
            emit(g, "%s xmm0, xmm1", vins(compound_op(st->as.assign.op), flt));
        }
        emit(g, "movupd %s, xmm0", fast_mem(g, v, 0));
    }
}

/* ------------------------------------------------------------------ */
/* Field pairs: in a versioned loop, two statements in a row that do the */
/* same thing to neighbouring float fields of an element (p.vx then     */
/* p.vy), or that make two float variables the same way, are done as one */
/* SSE2 statement: lane 0 is the first statement and lane 1 the second.  */
/* Each lane does exactly its own statement's operations in the same    */
/* order, so the results are the same bits. Their operands are pairs    */
/* too: neighbouring fields (one load), two variables, one variable or  */
/* constant used by both. After two variables are made together, the   */
/* first one's register also holds the second in its upper half, so a   */
/* later pair of the two reads it as it is.                             */
/* ------------------------------------------------------------------ */

typedef struct {
    Local *lo, *hi;
} PTag;
static Vec(PTag) ptags; /* variables made together, for the block being generated */
static Vec(int) ploads; /* while a pair is checked: the offsets of its 16-byte field loads */


/* A number constant (int or float) as a double's bits */
static bool pconst(Expr *e, uint64_t *bits) {
    double f;
    int64_t c;
    if (lit_flt(e, &f)) {
    } else if (is_intlike(e->type) && lit_int(e, &c)) {
        f = (double)c;
    } else {
        return false;
    }
    memcpy(bits, &f, 8);
    return true;
}

/* A float field of xs[i] in a versioned loop: its entry, with its offset in *disp. */
static VList *pfield(N *g, Expr *e, int *disp) {
    if (!is_field(e) || !f64t(e->type)) return NULL;
    return fast_place(g, e, disp);
}

/* A float variable in a home of its own. */
static Home *pvar(N *g, Expr *e) {
    if (e->kind != EX_NAME || e->as.name.ref != REF_LOCAL || !f64t(e->type)) return NULL;
    Home *h = home_of(g, e->as.name.local);
    return h && h->isf && !h->ptr && !h->bits && !h->mk ? h : NULL;
}

/* The register holding the variables a and b (made together), or NULL. */
static const char *ptag_reg(N *g, Expr *a, Expr *b) {
    if (a->kind != EX_NAME || b->kind != EX_NAME || a->as.name.ref != REF_LOCAL || b->as.name.ref != REF_LOCAL) return NULL;
    for (int i = 0; i < ptags.len; i++)
        if (ptags.items[i].lo == a->as.name.local && ptags.items[i].hi == b->as.name.local) return home_op(g, home_of(g, a->as.name.local));
    return NULL;
}

/* A pair usable as it is as the second operand of a packed operation: a
   register made by a pair, or a constant (16-aligned). NULL: neither. */
static const char *pair_operand(N *g, Expr *a, Expr *b) {
    const char *r = ptag_reg(g, a, b);
    if (r) return r;
    uint64_t x, y;
    if (!pconst(a, &x) || !pconst(b, &y)) return NULL;
    if (x == y) return F(g, "[rel VC%d]", vconst(g, x));
    for (int i = 0; i + 1 < g->vps.len; i += 2)
        if (g->vps.items[i] == x && g->vps.items[i + 1] == y) return F(g, "[rel VP%d]", i / 2);
    vec_push(&g->vps, x);
    vec_push(&g->vps, y);
    return F(g, "[rel VP%d]", g->vps.len / 2 - 1);
}

/* Can (a, b) be computed into xmm<d> (using xmm<d>..xmm5)? The second lane
   must not read a field at offset hz (which the first statement sets). */
static bool pair_ok(N *g, Expr *a, Expr *b, int d, int hz) {
    if (d > 5) return false;
    uint64_t x, y;
    if (pconst(a, &x) && pconst(b, &y)) return true;
    if (!f64t(a->type) || !f64t(b->type)) return false;
    if (ptag_reg(g, a, b)) return true;
    int da, db;
    VList *va = pfield(g, a, &da), *vb = pfield(g, b, &db);
    if (va || vb) {
        if (!va || va != vb || db != da + 8 || db == hz) return false;
        vec_push(&ploads, da);
        return true;
    }
    Home *ha = pvar(g, a), *hb = pvar(g, b);
    if (ha || hb) return ha && hb;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case EX_UNARY:
        return a->as.unary.op == TOK_MINUS && b->as.unary.op == TOK_MINUS && pair_ok(g, a->as.unary.operand, b->as.unary.operand, d, hz);
    case EX_CALL:
        return is_sqrt_call(a) && is_sqrt_call(b) && pair_ok(g, a->as.call.args.items[0].value, b->as.call.args.items[0].value, d, hz);
    case EX_BINARY: {
        TokenKind o = a->as.binary.op;
        if (o != b->as.binary.op || !ftree_ins(o) || !f64t(a->as.binary.operand_type) || !f64t(b->as.binary.operand_type)) return false;
        return pair_ok(g, a->as.binary.left, b->as.binary.left, d, hz) && pair_ok(g, a->as.binary.right, b->as.binary.right, d + 1, hz);
    }
    default:
        return false;
    }
}

/* (a, b) into xmm<d>, or into register dst if given (one neither reads):
   operands that need registers of their own still use xmm<d+1>.. */
static void pair_to(N *g, Expr *a, Expr *b, int d, const char *dst) {
    const char *R = dst ? dst : F(g, "xmm%d", d);
    const char *op = pair_operand(g, a, b);
    if (op) {
        emit(g, "movapd %s, %s", R, op);
        return;
    }
    int da;
    VList *va = pfield(g, a, &da);
    if (va) {
        emit(g, "movupd %s, %s", R, fast_mem(g, va, da));
        return;
    }
    Home *ha = pvar(g, a);
    if (ha) {
        Home *hb = pvar(g, b);
        if (ha == hb && ha->reg >= 0) { /* broadcast: copy and shuffle in one */
            emit(g, "pshufd %s, %s, 0x44", R, home_op(g, ha));
            return;
        }
        emit(g, ha->reg >= 0 ? "movapd %s, %s" : "movsd %s, %s", R, home_op(g, ha));
        if (ha == hb || hb->reg >= 0) emit(g, "unpcklpd %s, %s", R, ha == hb ? R : home_op(g, hb));
        else emit(g, "movhpd %s, %s", R, home_op(g, hb));
        return;
    }
    switch (a->kind) {
    case EX_UNARY:
        pair_to(g, a->as.unary.operand, b->as.unary.operand, d, dst);
        emit(g, "xorpd %s, [rel NEG2]", R);
        return;
    case EX_CALL:
        pair_to(g, a->as.call.args.items[0].value, b->as.call.args.items[0].value, d, dst);
        emit(g, "sqrtpd %s, %s", R, R);
        return;
    case EX_BINARY: {
        TokenKind o = a->as.binary.op;
        Expr *al = a->as.binary.left, *ar = a->as.binary.right, *bl = b->as.binary.left, *br = b->as.binary.right;
        if ((o == TOK_PLUS || o == TOK_STAR) && pair_operand(g, al, bl) && !pair_operand(g, ar, br)) { /* x + y == y + x, bit for bit */
            Expr *t = al;
            al = ar;
            ar = t;
            t = bl;
            bl = br;
            br = t;
        }
        pair_to(g, al, bl, d, dst);
        const char *rop = pair_operand(g, ar, br);
        if (rop) {
            emit(g, "%s %s, %s", vins(o, true), R, rop);
        } else {
            pair_to(g, ar, br, d + 1, NULL);
            emit(g, "%s %s, xmm%d", vins(o, true), R, d + 1);
        }
        return;
    }
    default:
        return;
    }
}

static void pair_into(N *g, Expr *a, Expr *b, int d) { pair_to(g, a, b, d, NULL); }

/* x = v making a new variable: x, with v in *v. */
static Local *pnew(Stmt *s, Expr **v) {
    if (s->kind == ST_LET) {
        *v = s->as.let.init;
        return s->as.let.local;
    }
    if (s->kind == ST_ASSIGN && s->as.assign.declares && s->as.assign.op == TOK_EQ) {
        *v = s->as.assign.value;
        return s->as.assign.declares;
    }
    return NULL;
}

/* s1 and s2 done together, if they can be (go: generate them; else only
   check, leaving the offsets of the 16-byte loads in ploads). */
static bool gen_pair(N *g, Stmt *s1, Stmt *s2, bool go) {
    ploads.len = 0;
    if (s1->except || s2->except) return false;
    Expr *v1, *v2;
    Local *l1 = pnew(s1, &v1), *l2 = pnew(s2, &v2);
    if (l1 && l2) { /* two new variables: worth it when a field pair is loaded */
        if (!v1 || !v2 || l1->is_var || l2->is_var || !f64t(l1->type) || !f64t(l2->type)) return false;
        Home *h1 = home_of(g, l1), *h2 = home_of(g, l2);
        if (!h1 || !h2 || h1->reg < 0 || !h1->isf || h1->ptr || h1->bits || h1->mk || !h2->isf || h2->ptr || h2->bits || h2->mk)
            return false;
        if (v1->kind != EX_BINARY || mentions(v2, l1) || !pair_ok(g, v1, v2, 0, -1)) return false;
        int da;
        if (!pfield(g, v1->as.binary.left, &da) && !pfield(g, v1->as.binary.right, &da)) return false;
        if (!go) return true;
        /* straight into x's register: nothing the pair reads is there (x is
           new, and shares it with no variable read here) */
        const char *x = h1->co ? "xmm0" : home_op(g, h1);
        pair_to(g, v1, v2, 0, h1->co ? NULL : x);
        if (h1->co) emit(g, "movapd %s, xmm0", home_op(g, h1));
        if (h2->reg >= 0) {
            emit(g, "pshufd %s, %s, 0xEE", home_op(g, h2), x); /* the high half, copied down */
        } else {
            emit(g, "movhpd %s, %s", home_op(g, h2), x);
        }
        PTag t = {l1, l2};
        vec_push(&ptags, t);
        return true;
    }
    if (s1->kind != ST_ASSIGN || s2->kind != ST_ASSIGN || s1->as.assign.declares || s2->as.assign.declares) return false;
    TokenKind o = s1->as.assign.op;
    if (o != s2->as.assign.op) return false;
    v1 = s1->as.assign.value;
    v2 = s2->as.assign.value;
    int d1, d2;
    VList *f1 = pfield(g, s1->as.assign.target, &d1), *f2 = pfield(g, s2->as.assign.target, &d2);
    if (!f1 || f1 != f2 || d2 != d1 + 8) return false;
    if (o == TOK_EQ) {
        if (!pair_ok(g, v1, v2, 0, d1)) return false;
        if (!go) return true;
        pair_into(g, v1, v2, 0);
    } else {
        TokenKind c = compound_op(o);
        Type *ot1 = s1->as.assign.operand_type, *ot2 = s2->as.assign.operand_type;
        if (!ftree_ins(c) || (ot1 && !f64t(ot1)) || (ot2 && !f64t(ot2)) || !pair_ok(g, v1, v2, 1, d1)) return false;
        vec_push(&ploads, d1);
        if (!go) return true;
        emit(g, "movupd xmm0, %s", fast_mem(g, f1, d1));
        const char *op = pair_operand(g, v1, v2);
        if (op) {
            emit(g, "%s xmm0, %s", vins(c, true), op);
        } else {
            pair_into(g, v1, v2, 1);
            emit(g, "%s xmm0, xmm1", vins(c, true));
        }
    }
    emit(g, "movupd %s, xmm0", fast_mem(g, f1, d1));
    return true;
}

/* Reads only: no calls but sqrt (nothing that could store into an element). */
static bool plain_reads(Expr *e) {
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
    case EX_BOOL:
    case EX_NAME: return true;
    case EX_UNARY: return plain_reads(e->as.unary.operand);
    case EX_BINARY: return plain_reads(e->as.binary.left) && plain_reads(e->as.binary.right);
    case EX_FIELD: return !e->as.field.variant_of && plain_reads(e->as.field.object);
    case EX_INDEX: return plain_reads(e->as.index.object) && plain_reads(e->as.index.index);
    case EX_CALL: return is_sqrt_call(e) && plain_reads(e->as.call.args.items[0].value);
    default: return false;
    }
}

typedef struct {
    int lo, hi; /* element bytes [lo, hi) */
    bool wide;  /* by a pair's 16-byte store */
} PSpan;

/* Which statements of a block start a pair (NULL: none). A 16-byte load
   that overlaps a field stored on its own (or by a pair at another offset)
   can't take the value from the store and waits for it to reach the cache,
   costing far more than the pair saves; so a pair whose loads overlap any
   such store in the block (in this pass or the next) is left as two
   statements. Only blocks of plain assignments are paired. */
static bool *pair_plan(N *g, Block *b) {
    int n = b->len;
    for (int k = 0; k < n; k++) {
        Stmt *s = b->items[k];
        if (s->except) return NULL;
        if (s->kind == ST_LET) {
            if (!s->as.let.init || !plain_reads(s->as.let.init)) return NULL;
        } else if (s->kind != ST_ASSIGN || !plain_reads(s->as.assign.value) || !plain_reads(s->as.assign.target)) {
            return NULL;
        }
    }
    bool *pair = arena_alloc(g->arena, (size_t)n + 1), any = false;
    memset(pair, 0, (size_t)n + 1);
    for (int k = 0; k + 1 < n; k++)
        if (gen_pair(g, b->items[k], b->items[k + 1], false)) {
            pair[k] = any = true;
            k++;
        }
    if (!any) return NULL;
    Vec(PSpan) st = {0};
    for (bool changed = true; changed;) {
        changed = false;
        st.len = 0;
        for (int k = 0; k < n; k++) {
            Stmt *s = b->items[k];
            int d;
            if (s->kind != ST_ASSIGN || !is_scalar(s->as.assign.target->type) || !fast_place(g, s->as.assign.target, &d)) {
                if (pair[k]) k++;
                continue;
            }
            PSpan sp = {d, d + (pair[k] ? 16 : elem_size(elem_kind(s->as.assign.target->type))), pair[k]};
            vec_push(&st, sp);
            if (pair[k]) k++;
        }
        for (int k = 0; k + 1 < n; k++) {
            if (!pair[k]) continue;
            gen_pair(g, b->items[k], b->items[k + 1], false);
            bool bad = false;
            for (int i = 0; i < ploads.len && !bad; i++)
                for (int j = 0; j < st.len && !bad; j++) {
                    int a = ploads.items[i];
                    PSpan sp = st.items[j];
                    bad = sp.lo < a + 16 && a < sp.hi && !(sp.wide && sp.lo == a);
                }
            if (bad) {
                pair[k] = false;
                changed = true;
            }
            k++;
        }
    }
    vec_free(&st);
    return pair;
}

/* Same immutable variable (or the same number)? */
static bool same_bound(Expr *a, Expr *b) {
    int64_t x, y;
    if (lit_int(a, &x) && lit_int(b, &y)) return x == y;
    return a->kind == EX_NAME && b->kind == EX_NAME && a->as.name.ref == REF_LOCAL && b->as.name.ref == REF_LOCAL &&
           a->as.name.local == b->as.name.local && !a->as.name.local->is_var;
}

/* A loop inside the fast form of another loop over the same list, with the
   same end: the outer loop's checks already hold here (the list isn't
   replaced, resized or shared in the outer loop's body, so it is still there,
   still long enough, and still unshared if the outer loop checked that). */
static bool checked_outside(N *g, Stmt *s, VList *v) {
    for (int i = 0; i < fast_on.len; i++) {
        VList *o = fast_on.items[i];
        Stmt *ol = o->loop;
        if (o->list != v->list || (v->written && !o->written)) continue;
        if (!ol->as.for_.inclusive && s->as.for_.inclusive) continue;
        if (same_bound(ol->as.for_.hi, s->as.for_.hi)) return true;
    }
    (void)g;
    return false;
}

/* A versioned loop's ordinary form (the code from cut on) moves after the
   function's code, where it rarely runs, and jumps back to done when it
   ends: the fast form doesn't jump over it on its way out. */
static void slow_to_cold(N *g, size_t cut, int done) {
    sb_putn(&g->cold, g->body.data + cut, g->body.len - cut);
    sb_printf(&g->cold, "    jmp L%d\n", done);
    g->body.len = cut;
    g->body.data[cut] = '\0';
    put_label(g, done);
}

/* A loop starting at x + c (c a literal >= 0, or just x) where x is the
   index of an enclosing loop's fast form over v's list: the start can't be
   negative there, and its element is c elements past the outer one, whose
   address the outer loop already keeps. *o: that outer list, *c: c. */
static bool starts_after(Stmt *s, VList *v, VList **o, int64_t *c) {
    Expr *lo = s->as.for_.lo, *x = lo;
    *c = 0;
    if (lo->kind == EX_BINARY && lo->as.binary.op == TOK_PLUS) {
        Expr *a = lo->as.binary.left, *b = lo->as.binary.right;
        if (lit_int(b, c)) x = a;
        else if (lit_int(a, c)) x = b;
        else return false;
        if (*c < 0 || *c > (1 << 20)) return false;
    }
    if (x->kind != EX_NAME || x->as.name.ref != REF_LOCAL) return false;
    for (int i = 0; i < fast_on.len; i++) {
        VList *f = fast_on.items[i];
        Stmt *ol = f->loop;
        if (ol->kind == ST_FOR && ol->as.for_.local == x->as.name.local && !x->as.name.local->is_var &&
            !ol->as.for_.step && (!v || f->list == v->list)) {
            *o = f;
            return true;
        }
    }
    return false;
}

/* i against the loop's end: a constant end in place */
static void cmp_end(N *g, Stmt *s, Home *v, Home *hi) {
    int64_t c;
    if (!hi_local(s) && lit_int(s->as.for_.hi, &c) && fits32(c)) {
        emit(g, "cmp %s, %lld", home_op(g, v), (long long)c);
        return;
    }
    cmp_homes(g, v, hi);
}

static void gen_for(N *g, Stmt *s) {
    if (s->as.for_.iter_kind == FOR_TXT) {
        gen_for_txt(g, s);
        return;
    }
    if (s->as.for_.iter_kind == FOR_LIST || s->as.for_.iter_kind == FOR_DICT) {
        gen_for_list(g, s);
        return;
    }
    Local *l = s->as.for_.local;
    if (!is_int(l->type) || is_u64(l->type)) {
        unsupported(g, s->line, "ranges of %s", l->type->name);
        return;
    }
    Home *v = home_of(g, l), *hi = hi_local(s) ? home_of(g, hi_local(s)) : home_of(g, &s->as.for_.hi);
    Home *step = s->as.for_.step ? home_of(g, &s->as.for_.step) : NULL;
    store(g, v, s->as.for_.lo);
    if (!hi_local(s)) store(g, hi, s->as.for_.hi);
    if (step) store(g, step, s->as.for_.step);
    bool incl = s->as.for_.inclusive;
    /* [x for i in a..b]: room for b - a elements made once; when x is a
       constant number or bool, the elements are all written in one call */
    Stmt *push = s->as.for_.body.len == 1 ? s->as.for_.body.items[0] : NULL;
    if (s->as.for_.synthetic && !step && !incl && push && push->kind == ST_COMP_PUSH && !push->as.push.key &&
        is_list(push->as.push.target->type) && home_of(g, push->as.push.target)) {
        Type *et = push->as.push.target->type->elem;
        Expr *x = push->as.push.value;
        int ek = elem_kind(et), skip = new_label(g);
        int64_t bits;
        double d;
        bool cst = false;
        if (is_flt(et) && is_flt(x->type) && lit_flt(x, &d)) {
            float f = (float)d;
            if (is_f32(et)) {
                uint32_t u;
                memcpy(&u, &f, 4);
                bits = u;
            } else {
                memcpy(&bits, &d, 8);
            }
            cst = true;
        } else if ((is_int(et) || is_bool(et)) && x->type == et && lit_int(x, &bits)) {
            cst = true;
        }
        emit(g, "mov r8, %s", home_op(g, hi));
        if (is_mem(home_op(g, v))) {
            emit(g, "mov rax, %s", home_op(g, v));
            emit(g, "sub r8, rax");
        } else {
            emit(g, "sub r8, %s", home_op(g, v));
        }
        emit(g, "jle L%d", skip);
        home_addr(g, home_of(g, push->as.push.target), "rcx");
        if (cst) {
            emit(g, "mov rdx, r8");
            emit(g, "mov r8, %lld", (long long)bits);
            emit(g, "mov r9d, %d", ek);
            emit(g, "call msrn_list_fill");
            put_label(g, skip);
            return;
        }
        if (ek >= EK_STRUCT) emit(g, "lea rdx, [rel SD%d]", ek - EK_STRUCT);
        else emit(g, "mov rdx, %d", ek);
        emit(g, "call msrn_list_reserve");
        put_label(g, skip);
    }
    /* versioned: the lists' checks once, then the loop without them; if a
       check fails (or the loop is empty), the ordinary loop below runs */
    VList *vl[16];
    int nv = 0, done = -1;
    size_t cut = 0; /* where the ordinary loop's code starts: it goes after the function's code */
    for (int k = 0; !step && k < g->vls.len && nv < 16; k++)
        if (g->vls.items[k]->loop == s) vl[nv++] = g->vls.items[k];
    if (nv) {
        int slow = new_label(g);
        done = new_label(g);
        cmp_end(g, s, v, hi);
        emit(g, "j%s L%d", incl ? "g" : "ge", done); /* empty: nothing to run */
        VList *ov;
        int64_t c, lo0;
        if (!(lit_int(s->as.for_.lo, &lo0) && lo0 >= 0) && !starts_after(s, NULL, &ov, &c)) {
            emit(g, "cmp %s, 0", home_op(g, v));
            emit(g, "jl L%d", slow);
        }
        for (int k = 0; k < nv; k++) {
            bool inside = checked_outside(g, s, vl[k]);
            int sz = elem_size(elem_kind(vl[k]->list->type->elem));
            if (inside && starts_after(s, vl[k], &ov, &c)) { /* &xs[i + c]: from the outer loop's &xs[i] */
                const char *op = home_op(g, home_of(g, ov)), *me = home_op(g, home_of(g, vl[k]));
                if (is_mem(op) || is_mem(me)) {
                    emit(g, "mov rax, %s", op);
                    if (c) emit(g, "add rax, %lld", (long long)(c * sz));
                    emit(g, "mov %s, rax", me);
                } else {
                    emit(g, "lea %s, [%s+%lld]", me, op, (long long)(c * sz));
                }
                continue;
            }
            Home *lh = home_of(g, vl[k]->list); /* the list's buffer */
            if (!lh->ptr) emit(g, "mov rax, qword [rbp-%d]", lh->off);
            else if (lh->reg >= 0) emit(g, "mov rax, qword [%s]", home_op(g, lh));
            else {
                home_addr(g, lh, "rax");
                emit(g, "mov rax, qword [rax]");
            }
            if (!inside) {
                emit(g, "test rax, rax");
                emit(g, "jz L%d", slow);
                const char *hop = home_op(g, hi);
                if (is_mem(hop)) {
                    emit(g, "mov rdx, %s", hop);
                    hop = "rdx";
                }
                emit(g, "cmp %s, qword [rax+8]", hop);
                emit(g, "j%s L%d", incl ? "ge" : "g", slow);
                if (vl[k]->written) {
                    emit(g, "cmp qword [rax], 1");
                    emit(g, "jne L%d", slow);
                }
            }
            /* &xs[a] */
            if (lit_int(s->as.for_.lo, &lo0) && lo0 >= 0 && lo0 * sz < (1 << 30)) {
                emit(g, "lea rax, [rax+%lld]", (long long)(lo0 * sz + 32));
                emit(g, "mov %s, rax", home_op(g, home_of(g, vl[k])));
                continue;
            }
            emit(g, "mov rdx, %s", home_op(g, v));
            if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
                emit(g, "lea rax, [rax+rdx*%d+32]", sz);
            } else {
                emit(g, "imul rdx, rdx, %d", sz);
                emit(g, "lea rax, [rax+rdx+32]");
            }
            emit(g, "mov %s, rax", home_op(g, home_of(g, vl[k])));
        }
        int ftop = new_label(g), fcont = new_label(g), fend = new_label(g);
        int mark = fast_on.len;
        for (int k = 0; k < nv; k++) vec_push(&fast_on, vl[k]);
        bool vflt = false;
        if (!incl && vec_body(g, s, &vflt)) { /* pairs first, while two are left */
            int vtop = new_label(g), vend = new_label(g);
            emit(g, "mov rax, %s", home_op(g, hi));
            emit(g, "sub rax, %s", home_op(g, v));
            emit(g, "cmp rax, 2");
            emit(g, "jl L%d", vend);
            put_loop_label(g, vtop);
            vec_stmts(g, s, vflt);
            emit(g, "add %s, 2", home_op(g, v));
            for (int k = 0; k < nv; k++)
                emit(g, "add %s, %d", home_op(g, home_of(g, vl[k])), 2 * elem_size(elem_kind(vl[k]->list->type->elem)));
            emit(g, "mov rax, %s", home_op(g, hi));
            emit(g, "sub rax, %s", home_op(g, v));
            emit(g, "cmp rax, 2");
            emit(g, "jge L%d", vtop);
            put_label(g, vend);
            cmp_end(g, s, v, hi);
            emit(g, "jge L%d", fend);
        }
        put_loop_label(g, ftop); /* not empty: the test comes after the body */
        gen_loop_body(g, s, &s->as.for_.body, fend, fcont);
        put_label(g, fcont);
        emit(g, "add %s, 1", home_op(g, v));
        for (int k = 0; k < nv; k++) /* each element address moves on with i */
            emit(g, "add %s, %d", home_op(g, home_of(g, vl[k])), elem_size(elem_kind(vl[k]->list->type->elem)));
        cmp_end(g, s, v, hi);
        emit(g, "j%s L%d", incl ? "le" : "l", ftop);
        put_label(g, fend);
        fast_on.len = mark;
        cut = g->body.len; /* the fast form falls through to done */
        put_label(g, slow);
    }
    int top = new_label(g), cont = new_label(g), cond = new_label(g), end = new_label(g);
    if (!step && !incl) { /* for i in a..b: i + 1 can't overflow while i < b */
        emit(g, "jmp L%d", cond);
        put_loop_label(g, top);
        gen_loop_body(g, s, &s->as.for_.body, end, cont);
        put_label(g, cont);
        emit(g, "add %s, 1", home_op(g, v));
        put_label(g, cond);
        cmp_end(g, s, v, hi);
        emit(g, "jl L%d", top);
        put_label(g, end);
        if (nv) slow_to_cold(g, cut, done);
        return;
    }
    /* general form: stops cleanly at the type's limits instead of overflowing */
    if (step) {
        emit(g, "cmp %s, 0", home_op(g, step));
        emit(g, "je L%d", panic_label(g, "range step can't be 0", s->line));
    }
    put_label(g, cond);
    if (step) {
        int neg = new_label(g);
        emit(g, "cmp %s, 0", home_op(g, step));
        emit(g, "jl L%d", neg);
        cmp_end(g, s, v, hi);
        emit(g, "j%s L%d", incl ? "g" : "ge", end);
        emit(g, "jmp L%d", top);
        put_label(g, neg);
        cmp_end(g, s, v, hi);
        emit(g, "j%s L%d", incl ? "l" : "le", end);
    } else {
        cmp_end(g, s, v, hi);
        emit(g, "j%s L%d", incl ? "g" : "ge", end);
    }
    put_loop_label(g, top);
    gen_loop_body(g, s, &s->as.for_.body, end, cont);
    put_label(g, cont);
    if (step) {
        const char *x = home_op(g, v), *y = home_op(g, step);
        if (is_mem(x) && is_mem(y)) {
            emit(g, "mov rax, %s", y);
            y = "rax";
        }
        emit(g, "add %s, %s", x, y);
    } else {
        emit(g, "add %s, 1", home_op(g, v));
    }
    emit(g, "jo L%d", end);
    emit(g, "jmp L%d", cond);
    put_label(g, end);
    if (nv) slow_to_cold(g, cut, done);
}

/* return: every live temporary of the enclosing statements is released (a
   for loop's range may still hold some), keeping rax / xmm0. */
static void release_all_for_return(N *g) {
    bool any = false;
    for (int k = 0; k < g->tt; k++) any |= g->tlive.items[k] && mk_rc(g->tkind.items[k]);
    if (!any) return;
    emit(g, "mov qword [rbp-%d], rax", g->save_off);
    emit(g, "movsd qword [rbp-%d], xmm0", g->save_off - 8);
    for (int k = g->tt - 1; k >= 0; k--) {
        if (!g->tlive.items[k] || !mk_rc(g->tkind.items[k])) continue;
        emit(g, "lea rcx, %s", temp_addr(g, k));
        call_release(g, g->tkind.items[k]);
    }
    emit(g, "mov rax, qword [rbp-%d]", g->save_off);
    emit(g, "movsd xmm0, qword [rbp-%d]", g->save_off - 8);
}

/* The address of the caller's result in reg: the slot the caller passed, or
   in an inlined body the call's own result. */
static void out_addr(N *g, const char *reg) {
    if (g->inl_fn) tv_addr(g, g->inl_out, reg);
    else emit(g, "mov %s, qword [rbp-%d]", reg, g->out_off);
}

/* return E.V(a, b) with no calls in a or b (so nothing can fail half way):
   the fields go straight into the caller's result, which is empty, instead
   of into a temporary that's then copied there and emptied. Words the
   variant doesn't fill are zeroed, as a temporary's would be. */
static bool return_variant(N *g, Expr *v, int mk) {
    if (mk < MK_STRUCT || mkind(v->type) != mk || mk_form(mk) != FORM_ENUM) return false;
    bool call = v->kind == EX_CALL && v->as.call.kind == CALL_VARIANT;
    if (!call && !(v->kind == EX_FIELD && v->as.field.variant_of)) return false;
    int var = call ? v->as.call.variant : v->as.field.field, id = mk - MK_STRUCT, words = mk_size(mk) / 8;
    FieldList *fl = call ? &v->as.call.enum_decl->variants.items[var].fields : NULL;
    int nf = fl ? fl->len : 0;
    Expr **xs = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(nf + 1));
    bool *full = arena_alloc(g->arena, (size_t)words + 1); /* words the fields fill entirely */
    memset(full, 0, (size_t)words + 1);
    full[0] = true; /* the tag */
    for (int f = 0; f < nf; f++) {
        Field *fd = &fl->items[f];
        xs[f] = v->as.call.field_values && v->as.call.field_values[f] ? v->as.call.field_values[f] : fd->default_value;
        if (!xs[f] || has_call(xs[f]) || fd->boxed) return false; /* a boxed field: gen_variant makes its box */
        int ek = elem_kind(fd->type), off = sts.items[id].voff[var][f], size = ek_mk(ek) ? mk_size(ek_mk(ek)) : 8;
        if (!ek_mk(ek) && elem_size(ek) < 8) continue;
        for (int b = 0; b < size; b += 8) full[(off + b) / 8] = true;
    }
    ElemVal *ev = arena_alloc(g->arena, sizeof(ElemVal) * (size_t)(nf + 1));
    for (int f = 0; f < nf && !g->why; f++) ev[f] = elem_value(g, xs[f], fl->items[f].type);
    if (g->why) return true;
    out_addr(g, "rax");
    emit(g, "mov qword [rax], %d", var);
    for (int w = 1; w < words; w++)
        if (!full[w]) emit(g, "mov qword [rax+%d], 0", 8 * w);
    for (int f = nf - 1; f >= 0; f--) { /* last first: the temporaries the values took come back in order */
        if (f < nf - 1) out_addr(g, "rax");
        put_elem_at(g, &ev[f], sts.items[id].voff[var][f]);
    }
    return true;
}

static void gen_return(N *g, Stmt *s) {
    if (g->inl_fn) {
        gen_inline_return(g, s);
        return;
    }
    Expr *v = s->as.ret.value;
    Type *rt = ret_of(g->fn);
    if (v && mkind(rt) && return_variant(g, v, mkind(rt))) {
        /* built where the caller wants it */
    } else if (v && mkind(rt)) { /* into the caller's result temporary */
        /* return f(...) (or try f(...)) of the same kind: f writes its result
           there itself, instead of into a temporary copied over and emptied.
           The caller's temporary is empty and only ours to fill, and a call
           that fails leaves it empty. */
        Expr *c = v->kind == EX_TRY ? v->as.try_.operand : v;
        int mk = mkind(rt);
        bool direct = c->kind == EX_CALL && (c->as.call.kind == CALL_FN || c->as.call.kind == CALL_METHOD) &&
                      c->as.call.fn && !c->as.call.fn->is_extern && mkind(v->type) == mk &&
                      mkind(ret_of(c->as.call.fn)) == mk;
        if (direct) {
            TV o = {TV_PARAM, g->out_off, 0, false, mk, 0, false};
            g->out_into = c;
            g->out_tv = o;
            g->out_used = false;
        }
        TV r = gen_as_mk(g, v, mk);
        g->out_into = NULL;
        if (!direct || !g->out_used) give(g, r, F(g, "mov r11, qword [rbp-%d]", g->out_off));
    } else if (v) {
        if (!is_scalar(rt)) {
            unsupported(g, s->line, "returning %s values", g->fn->ret->name);
            return;
        }
        gen_as(g, v, rt);
    }
    release_all_for_return(g);
    /* leaving loops with regions: each one's deferred blocks, locals and
       region in turn, innermost first (the result is a number: it stays) */
    bool regions = false;
    for (int k = 0; k < g->loop_rg.len; k++) regions |= g->loop_rg.items[k] != NULL;
    if (regions) {
        int n = g->defers.len;
        emit(g, "mov qword [rbp-%d], rax", g->save_off);
        emit(g, "movsd qword [rbp-%d], xmm0", g->save_off - 8);
        for (int k = g->loop_rg.len - 1; k >= 0; k--) {
            if (!g->loop_rg.items[k]) continue;
            int from = g->loop_defers.items[k];
            if (from < g->defers.len) {
                run_defers(g, from, false);
                g->defers.len = from;
            }
            region_leave(g, g->loop_rg.items[k]);
        }
        emit(g, "mov rax, qword [rbp-%d]", g->save_off);
        emit(g, "movsd xmm0, qword [rbp-%d]", g->save_off - 8);
        run_defers(g, 0, true);
        g->defers.len = n;
    } else {
        run_defers(g, 0, true); /* after the value is computed, as in C */
    }
    emit(g, "jmp L%d", exit_label(g));
}

/* A name bound to a value inside another one (if p: / a match pattern):
   the value of kind ek at [base + disp]. Scalars are copied into the name's
   home; anything else is borrowed (the home holds its address). */
static void bind_value(N *g, Home *h, const char *base, int disp, int ek) {
    if (h->mk && h->reg >= 0) {
        emit(g, "lea %s, [%s+%d]", home_op(g, h), base, disp);
    } else if (h->mk) {
        emit(g, "lea rax, [%s+%d]", base, disp);
        emit(g, "mov %s, rax", home_op(g, h));
    } else if (h->reg >= 0 && (ek == EK_FLOAT || ek == EK_INT || ek == EK_U64)) { /* straight into its register */
        emit(g, ek == EK_FLOAT ? "movsd %s, qword [%s+%d]" : "mov %s, qword [%s+%d]", home_op(g, h), base, disp);
    } else {
        load_ek(g, ek, F(g, "[%s+%d]", base, disp));
        emit(g, ek_flt(ek) ? "movsd %s, xmm0" : "mov %s, rax", home_op(g, h));
    }
}

/* match: the subject is copied into a home of the statement's own (the arms
   may change the variable it came from), then compared with each arm's
   patterns in order, like the C backend's if / else chain. A variant
   pattern's names are bound to the fields of that copy. */
static void gen_arm(N *g, Stmt *s, MatchArm *arm, Type *t, const char *at, Home *h);
static void match_done(N *g, const char *at, Home *h);
static void gen_match(N *g, Stmt *s) {
    Expr *subj = s->as.match.subject;
    Type *t = subj->type;
    Home *h = home_of(g, &s->as.match.subject);
    if (!h || !(is_enum(t) || is_intlike(t) || is_txt(t))) {
        unsupported(g, s->line, "match on %s", t->name);
        return;
    }
    int mark = g->tt;
    const char *at = NULL; /* var names: the subject's own address, made unshared on the way */
    Local *pl = subj->kind == EX_NAME && subj->as.name.ref == REF_LOCAL ? subj->as.name.local : NULL;
    Home *ph = pl && pl->is_param && !pl->sink && !pl->is_var && is_enum(t) && h->mk ? home_of(g, pl) : NULL;
    if (s->as.match.by_ref) {
        if (!lvalue_addr(g, subj)) return;
        at = tmp_op(g, push_tmp(g));
        emit(g, "mov %s, rax", at);
    } else if (h->ptr) { /* own.c: in place (nothing in the cases changes it) */
        mark = g->tt;
        store_address(g, h, subj);
        at = home_op(g, h);
    } else if (ph && ph->mk) { /* a parameter: nothing can change it, so it's matched where it is (no copy) */
        at = tmp_op(g, push_tmp(g));
        home_addr(g, ph, "rax");
        emit(g, "mov %s, rax", at);
    } else {
        store(g, h, subj);
    }
    release_temps(g, mark);
    int end = new_label(g);
    /* An enum with several variants, matched only by variant (and _): one
       jump through a table indexed by the tag, instead of a compare per arm. */
    int nvar = is_enum(t) ? t->enum_decl->variants.len : 0, *bodies = NULL;
    if (nvar >= 4) {
        bool ok = true;
        for (int a = 0; a < s->as.match.arms.len && ok; a++)
            for (int k = 0; k < s->as.match.arms.items[a].patterns.len; k++) {
                PatternKind pk = s->as.match.arms.items[a].patterns.items[k].kind;
                if (pk != PAT_VARIANT && pk != PAT_WILD) ok = false;
            }
        if (ok) {
            bodies = arena_alloc(g->arena, sizeof(int) * (size_t)(s->as.match.arms.len + 1));
            int *target = arena_alloc(g->arena, sizeof(int) * (size_t)nvar);
            for (int v = 0; v < nvar; v++) target[v] = end;
            for (int a = s->as.match.arms.len - 1; a >= 0; a--) { /* the first arm naming a variant wins */
                bodies[a] = new_label(g);
                MatchArm *arm = &s->as.match.arms.items[a];
                for (int k = arm->patterns.len - 1; k >= 0; k--) {
                    Pattern *p = &arm->patterns.items[k];
                    if (p->kind == PAT_WILD)
                        for (int v = 0; v < nvar; v++) target[v] = bodies[a];
                    else
                        target[p->variant_index] = bodies[a];
                }
            }
            int jt = new_label(g);
            sb_printf(&g->kls, "align 8\nJT%d:", jt);
            for (int v = 0; v < nvar; v++) sb_printf(&g->kls, "%s L%d", v ? "," : " dq", target[v]);
            sb_puts(&g->kls, "\n");
            if (at) {
                emit(g, "mov rax, %s", at);
                emit(g, "mov rax, qword [rax]");
            } else {
                emit(g, "mov rax, qword [rbp-%d]", h->off);
            }
            emit(g, "lea r11, [rel JT%d]", jt);
            emit(g, "jmp qword [r11+rax*8]");
        }
    }
    for (int a = 0; a < s->as.match.arms.len && !g->why; a++) {
        MatchArm *arm = &s->as.match.arms.items[a];
        if (bodies) { /* reached through the table */
            put_label(g, bodies[a]);
            gen_arm(g, s, arm, t, at, h);
            emit(g, "jmp L%d", end);
            continue;
        }
        int body = new_label(g), next = new_label(g);
        for (int k = 0; k < arm->patterns.len; k++) {
            Pattern *p = &arm->patterns.items[k];
            if (p->kind == PAT_WILD) {
                emit(g, "jmp L%d", body);
            } else if (p->kind == PAT_VARIANT) {
                if (at) {
                    emit(g, "mov rax, %s", at);
                    emit(g, "cmp qword [rax], %d", p->variant_index);
                } else {
                    emit(g, "cmp qword [rbp-%d], %d", h->off, p->variant_index);
                }
                emit(g, "je L%d", body);
            } else if (is_txt(t) && short_lit(folded(p->literal))) { /* a short literal: compared inline */
                int miss = new_label(g);
                emit(g, "lea rcx, [rbp-%d]", h->off);
                lit_eq(g, "rcx", folded(p->literal), miss);
                emit(g, "jmp L%d", body);
                put_label(g, miss);
            } else if (is_txt(t)) {
                int m = g->tt;
                TV lit = gen_txt(g, p->literal);
                emit(g, "lea rcx, [rbp-%d]", h->off);
                tv_addr(g, lit, "rdx");
                emit(g, "call msrn_txt_eq");
                release_temps(g, m);
                emit(g, "test rax, rax");
                emit(g, "jnz L%d", body);
            } else {
                int64_t v;
                const char *x = home_op(g, h);
                if (lit_int(p->literal, &v) && fits32(v)) {
                    emit(g, "cmp %s, %lld", x, (long long)v);
                } else {
                    gen_int(g, p->literal);
                    emit(g, "cmp %s, rax", x);
                }
                emit(g, "je L%d", body);
            }
        }
        emit(g, "jmp L%d", next);
        put_label(g, body);
        gen_arm(g, s, arm, t, at, h);
        emit(g, "jmp L%d", end);
        put_label(g, next);
    }
    put_label(g, end);
    match_done(g, at, h);
}
/* A match arm's body: its variant's values bound (to names in the pattern), then its block. */
static bool scope_enter(N *g, Block *b);
/* Generating a block that is a scope: its code begins here (its temporaries
   may be emptied here). Returns the scope to go back to after it. */
static int gscope_begin(N *g, Block *b) {
    int old = g->gsc;
    if (g->inl_fn) return old;
    for (int sc = 1; sc < g->scopes.len; sc++)
        if (g->scopes.items[sc].b == b) {
            if (sc != g->gsc) {
                g->gsc = sc;
                vec_push(&g->sentry, sc);
                vec_push(&g->sentry, (int)g->body.len);
            }
            break;
        }
    return old;
}
static void gen_arm(N *g, Stmt *s, MatchArm *arm, Type *t, const char *at, Home *h) {
    (void)s;
    int gsc = gscope_begin(g, &arm->body);
    if (scope_enter(g, &arm->body)) g->scope_pre = &arm->body; /* before the names are bound: they may be its registers */
    if (is_enum(t) && arm->patterns.len == 1 && arm->patterns.items[0].kind == PAT_VARIANT) {
        Pattern *p = &arm->patterns.items[0];
        Variant *var = &t->enum_decl->variants.items[p->variant_index];
        SInfo *si = sinfo(t);
        for (int b = 0; b < p->bind_locals.len; b++) {
            Local *l = p->bind_locals.items[b];
            if (!l) continue;
            Home *bh = home_of(g, l);
            if (!bh) {
                unsupported(g, p->line, "binding values of type %s", l->type->name);
                g->gsc = gsc;
                return;
            }
            const char *base = "r10";
            if (at && !is_mem(at)) base = at; /* the subject's address is in a register */
            else if (at) emit(g, "mov r10, %s", at);
            else emit(g, "lea r10, [rbp-%d]", h->off);
            if (var->fields.items[b].boxed && bh->mk) { /* the value inside its box (all zero, none, when there's no box) */
                emit(g, "mov rax, qword [%s+%d]", base, si->voff[p->variant_index][b]);
                emit(g, "lea rcx, [rel RBZ]");
                emit(g, "test rax, rax");
                emit(g, "lea rax, [rax+24]"); /* NF: rc, caps, code, then the value */
                emit(g, "cmovz rax, rcx");
                if (rbz_size < mk_size(bh->mk)) rbz_size = mk_size(bh->mk);
                emit(g, "mov %s, rax", home_op(g, bh));
                continue;
            }
            bind_value(g, bh, base, si->voff[p->variant_index][b], elem_kind(var->fields.items[b].type));
        }
    }
    gen_block(g, &arm->body);
    g->gsc = gsc;
}
/* After a match: the subject's copy (if it made one) is done with. */
static void match_done(N *g, const char *at, Home *h) {
    if (at && h->ptr) return;
    if (at) {
        g->tmp--;
        return;
    }
    if (h->mk && mk_rc(h->mk)) {
        emit(g, "lea rcx, [rbp-%d]", h->off);
        call_release(g, h->mk);
        for (int k = 0; k < mk_size(h->mk); k += 8) emit(g, "mov qword [rbp-%d], 0", h->off - k);
    }
}
/* A versioned while loop (see while_shape): checked once (v >= 0, the step
   positive, each list not empty, hi within its length, unshared if
   written), then run with xs[v] through a pointer that moves on with each
   step. Returns the label after the whole loop, or -1 when there's no fast
   copy; when a check fails, the ordinary loop (generated next) runs. */
static bool while_shape(Stmt *s, Local **v, Expr **hi, Expr **step, bool *incl, Block *rest);
static void gen_stmt(N *g, Stmt *s);
static int gen_while_fast(N *g, Stmt *s) {
    VList *vl[16];
    int nv = 0;
    for (int k = 0; k < g->vls.len && nv < 16; k++)
        if (g->vls.items[k]->loop == s) vl[nv++] = g->vls.items[k];
    Local *var;
    Expr *hi, *step;
    bool incl;
    Block rest;
    if (!nv || region_of(g, s) || !while_shape(s, &var, &hi, &step, &incl, &rest)) return -1;
    Home *vh = home_of(g, var);
    int64_t k;
    if (!vh) return -1;
    int slow = new_label(g), done = new_label(g);
    emit(g, "cmp %s, 0", home_op(g, vh));
    emit(g, "jl L%d", slow);
    if (!lit_int(step, &k)) {
        emit(g, "cmp %s, 0", iop(g, step, true));
        emit(g, "jle L%d", slow);
    }
    for (int i = 0; i < nv; i++) {
        gen_int(g, hi);
        emit(g, "mov rdx, rax");
        home_addr(g, home_of(g, vl[i]->list), "rax");
        emit(g, "mov rax, qword [rax]");
        emit(g, "test rax, rax");
        emit(g, "jz L%d", slow);
        emit(g, "cmp rdx, qword [rax+8]");
        emit(g, "j%s L%d", incl ? "ge" : "g", slow);
        if (vl[i]->written) {
            emit(g, "cmp qword [rax], 1");
            emit(g, "jne L%d", slow);
        }
        int sz = elem_size(elem_kind(vl[i]->list->type->elem)); /* &xs[v] */
        emit(g, "mov rdx, %s", home_op(g, vh));
        if (sz == 1 || sz == 2 || sz == 4 || sz == 8) {
            emit(g, "lea rax, [rax+rdx*%d+32]", sz);
        } else {
            emit(g, "imul rdx, rdx, %d", sz);
            emit(g, "lea rax, [rax+rdx+32]");
        }
        emit(g, "mov %s, rax", home_op(g, home_of(g, vl[i])));
    }
    int top = new_label(g), cond = new_label(g), end = new_label(g);
    int mark = fast_on.len;
    for (int i = 0; i < nv; i++) vec_push(&fast_on, vl[i]);
    emit(g, "jmp L%d", cond);
    put_loop_label(g, top);
    gen_loop_body(g, s, &rest, end, cond); /* continue skips the step, as before */
    fast_on.len = mark;
    gen_stmt(g, s->as.while_.body.items[s->as.while_.body.len - 1]); /* v += step */
    for (int i = 0; i < nv; i++) { /* each element address moves on by step elements */
        int sz = elem_size(elem_kind(vl[i]->list->type->elem));
        const char *p = home_op(g, home_of(g, vl[i]));
        if (lit_int(step, &k) && fits32(k * sz) && k < (1LL << 31) / sz) {
            emit(g, "add %s, %d", p, (int)(k * sz));
        } else if (sz == 1 && iop(g, step, true) && !is_mem(iop(g, step, true))) {
            emit(g, "add %s, %s", p, iop(g, step, true));
        } else {
            gen_int(g, step);
            if (sz > 1) emit(g, "imul rax, rax, %d", sz);
            emit(g, "add %s, rax", p);
        }
    }
    put_label(g, cond);
    cond_stmt(g, s->as.while_.cond, top, true);
    put_label(g, end);
    emit(g, "jmp L%d", done);
    put_label(g, slow);
    return done;
}

static void gen_stmt_inner(N *g, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: {
        Expr *x = s->as.expr.expr;
        if (is_txt(x->type)) gen_txt(g, x);
        else if (x->kind == EX_CALL || x->kind == EX_TRY) gen_call(g, x);
        else if (is_flt(x->type)) gen_flt(g, x);
        else gen_int(g, x);
        return;
    }
    case ST_LET: {
        Home *bh = borrowing_home(g, s->as.let.local);
        if (bh) {
            store_address(g, bh, s->as.let.init);
            return;
        }
        if (store_bits(g, s->as.let.local, s->as.let.init)) return;
        if (store_taken(g, s->as.let.local, s->as.let.init)) return;
        Home *h = need_home(g, s->as.let.local, s->line);
        if (h && !store_call_into(g, h, s->as.let.init)) store(g, h, s->as.let.init);
        return;
    }
    case ST_ASSIGN: gen_assign(g, s); return;
    case ST_IF: {
        int end = new_label(g), n = s->as.if_.conds.len;
        for (int i = 0; i < n; i++) {
            int next = new_label(g);
            cond_stmt(g, s->as.if_.conds.items[i], next, false);
            Local *nl = s->as.if_.narrowed.len > i ? s->as.if_.narrowed.items[i] : NULL;
            if (nl) { /* if p: inside, p is p's value (borrowed; p can't change there) */
                Home *nh = home_of(g, nl), *oh = home_of(g, nl->narrowed_from);
                if (!nh || !oh) {
                    unsupported(g, s->line, "optionals of type %s", nl->type->name);
                    return;
                }
                home_addr(g, oh, "rax");
                bind_value(g, nh, "rax", 8, elem_kind(nl->type));
            }
            gen_block(g, &s->as.if_.blocks.items[i]);
            if (i < n - 1 || s->as.if_.has_else) emit(g, "jmp L%d", end);
            put_label(g, next);
        }
        if (s->as.if_.has_else) gen_block(g, &s->as.if_.else_block);
        put_label(g, end);
        return;
    }
    case ST_WHILE: {
        int done = gen_while_fast(g, s);
        int top = new_label(g), cond = new_label(g), end = new_label(g);
        emit(g, "jmp L%d", cond);
        put_loop_label(g, top);
        gen_loop_body(g, s, &s->as.while_.body, end, cond);
        put_label(g, cond);
        cond_stmt(g, s->as.while_.cond, top, true);
        put_label(g, end);
        if (done >= 0) put_label(g, done);
        return;
    }
    case ST_FOR: gen_for(g, s); return;
    case ST_BREAK:
    case ST_CONTINUE: /* the temporaries of the statements it leaves, and the loop body's deferred blocks, first */
        for (int k = g->tt - 1; k >= vec_last(&g->loop_tt); k--) {
            if (!g->tlive.items[k] || !mk_rc(g->tkind.items[k])) continue;
            emit(g, "lea rcx, %s", temp_addr(g, k));
            call_release(g, g->tkind.items[k]);
            for (int b = 0; b < mk_size(g->tkind.items[k]); b += 8) emit(g, "mov qword [rbp-TQ%d_%d+%d], 0", g->fn_id, k, b);
        }
        run_defers(g, vec_last(&g->loop_defers), false);
        if (s->kind == ST_BREAK && vec_last(&g->loop_rg)) region_leave(g, vec_last(&g->loop_rg)); /* continue: at the body's end */
        emit(g, "jmp L%d", s->kind == ST_BREAK ? vec_last(&g->brk) : vec_last(&g->cont));
        return;
    case ST_RETURN: gen_return(g, s); return;
    case ST_PASS: return;
    case ST_ARENA: gen_block(g, &s->as.arena.body); return; /* reference counting frees the same values */
    case ST_UNSAFE: {
        bool was = g->unsafe;
        g->unsafe = true;
        gen_block(g, &s->as.unsafe.body);
        g->unsafe = was;
        return;
    }
    case ST_MATCH: gen_match(g, s); return;
    case ST_RAISE: { /* the message moves into msrn_err, then out as with try */
        TV r = gen_as_mk(g, s->as.raise.value, MK_TXT);
        if (g->threads) { /* this thread's error slot: {failing, pad, err} */
            give(g, r, F(g, "%s\n    add r11, 8", err_slot_asm(g->o->target, "r11d", "r11")));
            err_slot(g, "r10d", "r10");
            emit(g, "mov byte [r10], 1");
        } else {
            give(g, r, "lea r11, [rel msrn_err]");
            emit(g, "mov byte [rel msrn_failing], 1");
        }
        int l = fail_stub(g);
        emit(g, "jmp L%d", l);
        return;
    }
    case ST_UNPACK: gen_unpack(g, s); return;
    case ST_DEFER: { /* nothing now: each way out of the enclosing blocks runs it */
        struct NDefer d = {&s->as.defer.body, g->unsafe};
        vec_push(&g->defers, d);
        return;
    }
    case ST_COMP_PUSH:
        if (!home_of(g, s->as.push.target)) {
            unsupported(g, s->line, "this comprehension");
            return;
        }
        if (s->as.push.key) { /* {k: v for ...} */
            Type *dt = s->as.push.target->type;
            ElemVal ev = elem_value(g, s->as.push.value, dt->elem);
            dict_put(g, NULL, s->as.push.target, s->as.push.key, &ev, dt);
            return;
        }
        list_push(g, NULL, s->as.push.target, s->as.push.value, s->as.push.target->type->elem);
        return;
    }
}

static void gen_stmt(N *g, Stmt *s);

/* x = f() except e: ...  /  f() except: ...
   The statement is generated as usual with f's result taken as a T; a
   failure right after the call jumps to the except block instead. There,
   the temporaries that held a reference at the call are released, the error
   moves into e (or is dropped), the block runs, and its last value (the
   fallback) is stored like x = fallback. */
static void gen_except(N *g, Stmt *s) {
    ExceptClause *ex = s->except;
    Expr *value = s->kind == ST_EXPR ? s->as.expr.expr : s->kind == ST_LET ? s->as.let.init : s->as.assign.value;
    if (value->kind != EX_CALL || value->type->kind != TY_RESULT) {
        unsupported(g, s->line, "except here");
        return;
    }
    Expr *target = NULL;
    if (s->kind == ST_LET || (s->kind == ST_ASSIGN && s->as.assign.declares)) {
        Local *l = s->kind == ST_LET ? s->as.let.local : s->as.assign.declares;
        target = arena_new(g->arena, Expr);
        target->kind = EX_NAME;
        target->line = s->line;
        target->col = s->col;
        target->type = l->type;
        target->as.name.name = l->name;
        target->as.name.ref = REF_LOCAL;
        target->as.name.local = l;
    } else if (s->kind == ST_ASSIGN) {
        target = s->as.assign.target;
        if (has_call(target)) { /* the fallback is stored by finding the place again */
            unsupported(g, s->line, "except storing into a place that calls a function");
            return;
        }
    }

    int mark = g->tt, handler = new_label(g), done = new_label(g);
    Expr *saved_call = g->except_call;
    int saved_label = g->except_label, saved_tt = g->except_tt;
    g->except_call = value;
    g->except_label = handler;
    g->except_tt = mark;
    g->except_live.len = 0;
    Type *rt = value->type;
    value->type = rt->elem;
    gen_stmt_inner(g, s);
    value->type = rt;
    g->except_call = saved_call;
    g->except_label = saved_label;
    g->except_tt = saved_tt;
    if (g->why) return;
    release_temps(g, mark);
    emit(g, "jmp L%d", done);

    put_label(g, handler);
    for (int i = g->except_live.len - 2; i >= 0; i -= 2) { /* exactly what was alive at the call */
        int k = g->except_live.items[i], mk = g->except_live.items[i + 1];
        if (mk_rc(mk)) {
            emit(g, "lea rcx, %s", temp_addr(g, k));
            call_release(g, mk);
        }
        for (int b = 0; b < mk_size(mk); b += 8) emit(g, "mov qword [rbp-TQ%d_%d+%d], 0", g->fn_id, k, b);
    }
    Home *eh = ex->local ? home_of(g, ex->local) : NULL;
    if (eh) {
        emit(g, "lea rcx, [rbp-%d]", eh->off);
        emit(g, "call msrn_err_take");
    } else {
        emit(g, "call msrn_err_clear");
    }
    Block *b = &ex->body;
    for (int i = 0; i < b->len - (ex->value ? 1 : 0) && !g->why; i++) gen_stmt(g, b->items[i]);
    if (ex->value && target) { /* x = fallback */
        Stmt *a = arena_new(g->arena, Stmt);
        a->kind = ST_ASSIGN;
        a->line = ex->value->line;
        a->col = ex->value->col;
        a->as.assign.target = target;
        a->as.assign.op = TOK_EQ;
        a->as.assign.value = ex->value;
        gen_stmt(g, a);
    }
    put_label(g, done);
}

/* Temporaries made by a statement are released when it ends. */
static void gen_stmt(N *g, Stmt *s) {
    if (g->why) return;
    int fr = g->inl_fn ? g->tri_off : g->tr_off;
    if (fr && s->line > 0) emit(g, "mov qword [rbp-%d], %d", fr - 16, s->line);
    Stmt *cur = g->cur;
    g->cur = NULL;
    if (s->except) {
        gen_except(g, s);
        g->cur = cur;
        return;
    }
    if (s->kind == ST_LET || s->kind == ST_ASSIGN) g->cur = s;
    int mark = g->tt;
    gen_stmt_inner(g, s);
    g->cur = cur;
    if (!g->why) release_temps(g, mark);
}

/* Leaving blocks: the deferred blocks registered from position `from` on,
   newest first (keep: rax / xmm0 hold a result to keep). While one is
   generated only the older ones are pending, so nothing in it can run it
   again; the state of an enclosing except is put back afterwards. */
static void run_defers(N *g, int from, bool keep) {
    int n = g->defers.len;
    if (n <= from || g->why) return;
    if (keep) {
        emit(g, "mov qword [rbp-%d], rax", g->save_off);
        emit(g, "movsd qword [rbp-%d], xmm0", g->save_off - 8);
    }
    Expr *call = g->except_call;
    int label = g->except_label, tt = g->except_tt, nlive = g->except_live.len;
    int *live = xmalloc(sizeof(int) * (size_t)(nlive + 1));
    for (int i = 0; i < nlive; i++) live[i] = g->except_live.items[i];
    g->except_call = NULL;
    bool was = g->unsafe;
    for (int i = n - 1; i >= from && !g->why; i--) {
        struct NDefer d = g->defers.items[i];
        g->defers.len = i;
        g->unsafe = d.unsafe;
        gen_block(g, d.body);
    }
    g->defers.len = n;
    g->unsafe = was;
    g->except_call = call;
    g->except_label = label;
    g->except_tt = tt;
    g->except_live.len = 0;
    for (int i = 0; i < nlive; i++) vec_push(&g->except_live, live[i]);
    free(live);
    if (keep) {
        emit(g, "mov rax, qword [rbp-%d]", g->save_off);
        emit(g, "movsd xmm0, qword [rbp-%d]", g->save_off - 8);
    }
}

/* A block: its statements, then (falling off its end) its deferred blocks. */
static bool scope_enter(N *g, Block *b);
static void scope_leave(N *g);
static void gen_block(N *g, Block *b) {
    int mark = g->defers.len, pmark = ptags.len, gsc = gscope_begin(g, b);
    bool scoped = b == g->scope_pre || scope_enter(g, b);
    if (b == g->scope_pre) g->scope_pre = NULL;
    bool *pair = fast_on.len && b->len > 1 ? pair_plan(g, b) : NULL;
    for (int i = 0; i < b->len && !g->why; i++) {
        if (pair && pair[i] && gen_pair(g, b->items[i], b->items[i + 1], true)) {
            i++;
            continue;
        }
        gen_stmt(g, b->items[i]);
    }
    ptags.len = pmark; /* a block's variables (and their pairs) end with it */
    run_defers(g, mark, false);
    g->defers.len = mark;
    if (scoped) scope_leave(g);
    g->gsc = gsc;
}

/* ------------------------------------------------------------------ */
/* Choosing registers: count uses, weighted by loop depth              */
/* ------------------------------------------------------------------ */

typedef Vec(Local *) LocalVec;

/* ---- loop versioning: which lists a range loop's body only indexes ----
   la_* walk a loop body for one list (or, with list NULL, collect the lists
   indexed by the loop variable). Anything not understood counts as bad. */
typedef struct {
    Local *list, *var;
    int hits;          /* xs[var] in the body */
    bool bad;          /* the list is used some other way */
    bool written;      /* an element is changed (or may be, through var or a mutating method) */
    bool loop_bad;     /* the body has a lambda or assigns the loop variable */
    LocalVec *cands;
} LUse;

static bool is_name_of(Expr *e, Local *l) {
    return l && e && e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local == l;
}

/* Is e a field or element (at any depth) of an element of list l? */
static bool on_list(Expr *e, Local *l) {
    while (e) {
        if ((e->kind == EX_FIELD || e->kind == EX_SAFE_FIELD) && e->as.field.object) {
            e = e->as.field.object;
        } else if (e->kind == EX_INDEX) {
            if (is_name_of(e->as.index.object, l)) return true;
            e = e->as.index.object;
        } else {
            return false;
        }
    }
    return false;
}

static void la_block(Block *b, LUse *u);
static void la_expr(Expr *e, LUse *u) {
    if (!e || u->bad) return;
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STRING: case EX_NONE: return;
    case EX_NAME:
        if (is_name_of(e, u->list)) u->bad = true;
        return;
    case EX_UNARY: la_expr(e->as.unary.operand, u); return;
    case EX_BINARY:
        la_expr(e->as.binary.left, u);
        la_expr(e->as.binary.right, u);
        return;
    case EX_COND:
        la_expr(e->as.cond.cond, u);
        la_expr(e->as.cond.then, u);
        la_expr(e->as.cond.els, u);
        return;
    case EX_INDEX: {
        Expr *o = e->as.index.object, *ix = e->as.index.index;
        if (u->cands && o->kind == EX_NAME && o->as.name.ref == REF_LOCAL && is_name_of(ix, u->var) && is_list(o->type) &&
            !ek_rc(elem_kind(o->type->elem))) {
            bool have = false;
            for (int i = 0; i < u->cands->len; i++) have |= u->cands->items[i] == o->as.name.local;
            if (!have) vec_push(u->cands, o->as.name.local);
        }
        if (is_name_of(o, u->list)) {
            if (ix->kind == EX_RANGE) u->bad = true;
            else if (is_name_of(ix, u->var)) u->hits++;
        } else {
            la_expr(o, u);
        }
        la_expr(ix, u);
        return;
    }
    case EX_FIELD:
    case EX_SAFE_FIELD: la_expr(e->as.field.object, u); return;
    case EX_RANGE:
        la_expr(e->as.range.lo, u);
        la_expr(e->as.range.hi, u);
        return;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) la_expr(e->as.interp.parts.items[i].expr, u);
        return;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) la_expr(e->as.list.items.items[i], u);
        return;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            la_expr(e->as.dict.keys.items[i], u);
            la_expr(e->as.dict.values.items[i], u);
        }
        return;
    case EX_TRY: la_expr(e->as.try_.operand, u); return;
    case EX_BOX: la_expr(e->as.box.operand, u); return;
    case EX_COMP:
        if (e->as.comp.loop) la_block(e->as.comp.loop, u);
        return;
    case EX_CALL: {
        int n = e->as.call.args.len;
        if (e->as.call.kind == CALL_BUILTIN && e->as.call.builtin == BI_LEN && !e->as.call.receiver && n == 1 &&
            is_name_of(e->as.call.args.items[0].value, u->list))
            return; /* len(xs) reads it */
        FnDecl *fn = e->as.call.kind == CALL_FN || e->as.call.kind == CALL_METHOD ? e->as.call.fn : NULL;
        if (e->as.call.receiver && on_list(e->as.call.receiver, u->list) && (!fn || fn->is_mutating)) u->written = true;
        for (int i = 0; i < n; i++)
            if (on_list(e->as.call.args.items[i].value, u->list) && (!fn || i >= fn->params.len || fn->params.items[i].is_var))
                u->written = true;
        for (int i = 0; i < n; i++) /* f(var v) can change v */
            if (is_name_of(e->as.call.args.items[i].value, u->var) &&
                (e->as.call.kind == CALL_VALUE || (fn && i < fn->params.len && fn->params.items[i].is_var)))
                u->loop_bad = u->bad = true;
        la_expr(e->as.call.receiver, u);
        if (e->as.call.kind == CALL_VALUE) la_expr(e->as.call.callee, u);
        for (int i = 0; i < n; i++) la_expr(e->as.call.args.items[i].value, u);
        return;
    }
    case EX_LAMBDA: /* its code would be generated twice */
        u->loop_bad = u->bad = true;
        return;
    default:
        if (!u->list) u->loop_bad = u->bad = true;
        else if (mentions(e, u->list)) u->bad = true;
        return;
    }
}

static void la_stmt(Stmt *s, LUse *u) {
    if (u->bad) return;
    switch (s->kind) {
    case ST_EXPR: la_expr(s->as.expr.expr, u); break;
    case ST_LET: la_expr(s->as.let.init, u); break;
    case ST_ASSIGN: {
        Expr *t = s->as.assign.target;
        if (is_name_of(t, u->var)) u->loop_bad = u->bad = true;
        if (on_list(t, u->list)) u->written = true;
        la_expr(t, u);
        la_expr(s->as.assign.value, u);
        break;
    }
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            la_expr(s->as.if_.conds.items[i], u);
            la_block(&s->as.if_.blocks.items[i], u);
        }
        la_block(&s->as.if_.else_block, u);
        break;
    case ST_WHILE:
        la_expr(s->as.while_.cond, u);
        la_block(&s->as.while_.body, u);
        break;
    case ST_FOR:
        la_expr(s->as.for_.lo, u);
        la_expr(s->as.for_.hi, u);
        la_expr(s->as.for_.step, u);
        la_expr(s->as.for_.iter, u);
        la_block(&s->as.for_.body, u);
        break;
    case ST_BREAK: case ST_CONTINUE: case ST_PASS: break;
    case ST_RETURN: la_expr(s->as.ret.value, u); break;
    case ST_RAISE: la_expr(s->as.raise.value, u); break;
    case ST_MATCH:
        la_expr(s->as.match.subject, u);
        for (int a = 0; a < s->as.match.arms.len; a++) {
            MatchArm *arm = &s->as.match.arms.items[a];
            for (int k = 0; k < arm->patterns.len; k++) la_expr(arm->patterns.items[k].literal, u);
            la_block(&arm->body, u);
        }
        break;
    case ST_COMP_PUSH:
        la_expr(s->as.push.key, u);
        la_expr(s->as.push.value, u);
        break;
    case ST_UNPACK:
        la_expr(s->as.unpack.value, u);
        for (int i = 0; s->as.unpack.locals && i < s->as.unpack.names.len; i++) {
            if (s->as.unpack.locals[i] == u->var) u->loop_bad = u->bad = true;
            if (u->list && s->as.unpack.locals[i] == u->list) u->bad = true;
        }
        break;
    case ST_DEFER: la_block(&s->as.defer.body, u); break;
    case ST_ARENA: la_block(&s->as.arena.body, u); break;
    case ST_UNSAFE: la_block(&s->as.unsafe.body, u); break;
    default: u->bad = u->loop_bad = true; break;
    }
    if (s->except && !u->bad) la_block(&s->except->body, u);
}

static void la_block(Block *b, LUse *u) {
    for (int i = 0; i < b->len && !u->bad; i++) la_stmt(b->items[i], u);
}

/* for i in a..b (or a..=b) over an int: the lists to version it for, each
   given a home for its first element's address. */
static void plan_versions(N *g, Stmt *s) {
    Local *var = s->as.for_.local;
    if (s->as.for_.step || !is_i64(var->type)) return;
    LocalVec cands = {0};
    LUse c = {NULL, var, 0, false, false, false, &cands};
    la_block(&s->as.for_.body, &c);
    for (int k = 0; !c.loop_bad && k < cands.len; k++) {
        LUse u = {cands.items[k], var, 0, false, false, false, NULL};
        la_block(&s->as.for_.body, &u);
        if (u.bad || !u.hits || !home_of(g, u.list)) continue;
        VList *v = arena_new(g->arena, VList);
        v->loop = s;
        v->list = u.list;
        v->var = var;
        v->written = u.written;
        vec_push(&g->vls, v);
        add_home(g, v, &type_i64);
        use(g, v, 2.0 * u.hits);
    }
    vec_free(&cands);
}

/* Does running b leave l (an int local) as it was? */
static bool unchanged_in(Block *b, Local *l) {
    LUse u = {NULL, l, 0, false, false, false, NULL};
    la_block(b, &u);
    return !u.loop_bad;
}

/* A number that stays the same through the loop body b: a literal, or a
   local that b doesn't change (not v). */
static bool steady(Expr *e, Block *b, Local *v) {
    int64_t k;
    if (lit_int(e, &k)) return true;
    return e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local != v && is_i64(e->type) &&
           unchanged_in(b, e->as.name.local);
}

/* while v < hi: ... v += step  (or v <= hi), where v is an int local the
   rest of the body doesn't change, and hi and step stay the same: then v
   only grows, so its range is known before the loop, and lists indexed by
   v can be versioned as in for loops. The body's last statement is the
   step; *rest is the body without it. */
static bool while_shape(Stmt *s, Local **v, Expr **hi, Expr **step, bool *incl, Block *rest) {
    Expr *c = s->as.while_.cond;
    Block *b = &s->as.while_.body;
    if (s->except || c->kind != EX_BINARY || (c->as.binary.op != TOK_LT && c->as.binary.op != TOK_LE) || b->len < 2) return false;
    Expr *l = c->as.binary.left;
    if (l->kind != EX_NAME || l->as.name.ref != REF_LOCAL || !is_i64(l->type) || !is_i64(c->as.binary.right->type)) return false;
    Stmt *last = b->items[b->len - 1];
    if (last->kind != ST_ASSIGN || last->except || last->as.assign.op != TOK_PLUS_EQ || !is_name_of(last->as.assign.target, l->as.name.local) ||
        !is_i64(last->as.assign.value->type))
        return false;
    *v = l->as.name.local;
    *hi = c->as.binary.right;
    *step = last->as.assign.value;
    *incl = c->as.binary.op == TOK_LE;
    *rest = *b;
    rest->len--;
    for (int i = 0; i < rest->len; i++) /* deferred blocks would run after the step */
        if (rest->items[i]->kind == ST_DEFER) return false;
    int64_t k;
    if (lit_int(*step, &k) && k <= 0) return false;
    return steady(*hi, b, *v) && steady(*step, b, *v) && unchanged_in(rest, *v);
}

static void plan_while(N *g, Stmt *s) {
    Local *var;
    Expr *hi, *step;
    bool incl;
    Block rest;
    if (!while_shape(s, &var, &hi, &step, &incl, &rest)) return;
    LocalVec cands = {0};
    LUse c = {NULL, var, 0, false, false, false, &cands};
    la_block(&rest, &c);
    for (int k = 0; !c.loop_bad && k < cands.len; k++) {
        LUse u = {cands.items[k], var, 0, false, false, false, NULL};
        la_block(&rest, &u);
        if (u.bad || !u.hits || !home_of(g, u.list)) continue;
        VList *v = arena_new(g->arena, VList);
        v->loop = s;
        v->list = u.list;
        v->var = var;
        v->written = u.written;
        vec_push(&g->vls, v);
        add_home(g, v, &type_i64);
        use(g, v, 2.0 * u.hits);
    }
    vec_free(&cands);
}

/* ------------------------------------------------------------------ */
/* Inlining: a small function called in a loop (or a smaller one        */
/* anywhere) has its body generated in place of the call. The arguments */
/* are passed as for a call (pass_args), then moved into the callee's   */
/* homes as its prologue would, and the body runs with those homes in   */
/* the caller's frame (the scan walks it at the call, so its locals get */
/* registers there). A method called on self from a method of the same  */
/* struct uses the caller's self. A return computes a number into rax / */
/* xmm0, or gives a counted value to the call's result (inl_out), and   */
/* jumps to the end; a raise, or a try that fails, releases the body's  */
/* temporaries and jumps there too with the error set, and the call     */
/* site's own check (fail_check) goes on as after a call. Only bodies   */
/* that need nothing of a function of their own: no defer, except,      */
/* lambdas, regions or stack areas, locals that are numbers or borrowed,*/
/* matches that make no copy of their subject. Calls in a raise's       */
/* message are never inlined (they run only on failure).               */
/* ------------------------------------------------------------------ */

#define INLINE_MAX_STMTS 40
#define INLINE_MAX_COLD 12
static void scan_block(N *g, Block *b);

static bool inl_expr_ok(Expr *e) {
    if (!e) return true;
    switch (e->kind) {
    case EX_LAMBDA:
    case EX_COMP:
    case EX_SPAWN: return false;
    case EX_TRY: return inl_expr_ok(e->as.try_.operand); /* a failure leaves the body as a raise does */
    case EX_UNARY: return inl_expr_ok(e->as.unary.operand);
    case EX_BINARY: return inl_expr_ok(e->as.binary.left) && inl_expr_ok(e->as.binary.right);
    case EX_COND: return inl_expr_ok(e->as.cond.cond) && inl_expr_ok(e->as.cond.then) && inl_expr_ok(e->as.cond.els);
    case EX_CALL:
        if (e->as.call.kind == CALL_VALUE && !inl_expr_ok(e->as.call.callee)) return false;
        if (!inl_expr_ok(e->as.call.receiver)) return false; /* one that can fail is under try (except is refused) */
        for (int i = 0; i < e->as.call.args.len; i++)
            if (!inl_expr_ok(e->as.call.args.items[i].value)) return false;
        return true;
    case EX_FIELD:
    case EX_SAFE_FIELD: return inl_expr_ok(e->as.field.object);
    case EX_INDEX: return inl_expr_ok(e->as.index.object) && inl_expr_ok(e->as.index.index);
    case EX_RANGE: return inl_expr_ok(e->as.range.lo) && inl_expr_ok(e->as.range.hi);
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (!inl_expr_ok(e->as.list.items.items[i])) return false;
        return true;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++)
            if (!inl_expr_ok(e->as.dict.keys.items[i]) || !inl_expr_ok(e->as.dict.values.items[i])) return false;
        return true;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (!inl_expr_ok(e->as.interp.parts.items[i].expr)) return false;
        return true;
    case EX_BOX: return inl_expr_ok(e->as.box.operand);
    default: return true;
    }
}

static bool inl_local_ok(Local *l) { return !l || is_scalar(l->type) || (mkind(l->type) && l->borrowed); }

static bool inl_block_ok(Block *b, int *count);
static bool inl_stmt_ok(Stmt *s, int *count) {
    if (++*count > INLINE_MAX_STMTS || s->except) return false;
    switch (s->kind) {
    case ST_EXPR: return inl_expr_ok(s->as.expr.expr);
    case ST_LET: return inl_local_ok(s->as.let.local) && inl_expr_ok(s->as.let.init);
    case ST_ASSIGN: return inl_local_ok(s->as.assign.declares) && inl_expr_ok(s->as.assign.target) && inl_expr_ok(s->as.assign.value);
    case ST_IF: /* a narrowed name (if p:) is bound by address or copied: it owns nothing */
        for (int i = 0; i < s->as.if_.conds.len; i++)
            if (!inl_expr_ok(s->as.if_.conds.items[i]) || !inl_block_ok(&s->as.if_.blocks.items[i], count)) return false;
        return inl_block_ok(&s->as.if_.else_block, count);
    case ST_WHILE: return !s->region && inl_expr_ok(s->as.while_.cond) && inl_block_ok(&s->as.while_.body, count);
    case ST_FOR:
        return s->as.for_.iter_kind == FOR_RANGE && !s->region && inl_local_ok(s->as.for_.local) && inl_expr_ok(s->as.for_.lo) &&
               inl_expr_ok(s->as.for_.hi) && inl_expr_ok(s->as.for_.step) && inl_block_ok(&s->as.for_.body, count);
    case ST_RETURN: return inl_expr_ok(s->as.ret.value); /* into rax / xmm0, or given to the call's result */
    case ST_RAISE: return inl_expr_ok(s->as.raise.value); /* the error is set, then the body's end */
    case ST_MATCH: { /* only a match that makes no copy of its subject (nothing of its own to release on a
                        return from an arm): a number, or an enum parameter matched where it is */
        Expr *subj = s->as.match.subject;
        Local *pl = subj->kind == EX_NAME && subj->as.name.ref == REF_LOCAL ? subj->as.name.local : NULL;
        bool no_copy = is_intlike(subj->type) || (is_enum(subj->type) && pl && pl->is_param && !pl->sink && !pl->is_var);
        if (!no_copy || s->as.match.by_ref || !inl_expr_ok(subj)) return false;
        for (int a = 0; a < s->as.match.arms.len; a++)
            if (!inl_block_ok(&s->as.match.arms.items[a].body, count)) return false;
        return true;
    }
    case ST_BREAK:
    case ST_CONTINUE:
    case ST_PASS: return true;
    default: return false;
    }
}
static bool inl_block_ok(Block *b, int *count) {
    for (int i = 0; i < b->len; i++)
        if (!inl_stmt_ok(b->items[i], count)) return false;
    return true;
}

/* The function whose body can replace call e here, or NULL. */
static FnDecl *inline_target(N *g, Expr *e) {
    FnDecl *fn = e->as.call.fn;
    /* a method called on self from a method of the same struct: self is the caller's */
    bool on_self = e->as.call.kind == CALL_METHOD && !e->as.call.receiver && fn && fn->owner && g->fn &&
                   g->fn->owner == fn->owner && (!fn->is_mutating || g->fn->is_mutating);
    if (g->inl_fn || g->cold_calls || (e->as.call.kind != CALL_FN && !on_self) || !fn || fn == g->fn || fn->is_extern || fn->is_lambda ||
        (fn->owner && !on_self) || fn->is_generic)
        return NULL;
    Type *rt = ret_of(fn);
    if (rt->kind != TY_VOID && !is_scalar(rt) && !(is_value(rt) && mkind(rt))) return NULL;
    if (e->as.call.args.len != fn->params.len) return NULL;
    for (int i = 0; i < g->inl.len; i++) /* one place per caller: its homes are its own */
        if (g->inl.items[i]->as.call.fn == fn) return NULL;
    own_fn(fn);
    for (int i = 0; i < fn->params.len; i++) {
        Param *p = &fn->params.items[i];
        Type *pt = p->local ? p->local->type : NULL;
        if (!pt || !is_value(pt) || p->local->sink || (p->is_var && !mkind(pt))) return NULL;
    }
    int count = 0;
    if (!inl_block_ok(&fn->body, &count)) return NULL;
    if (g->weight <= 1 && count > INLINE_MAX_COLD) return NULL; /* outside loops: only the smallest */
    if (own_stack_layout(fn, stack_size) != 0) return NULL;
    return fn;
}

static void scan_inline(N *g, Expr *e) {
    FnDecl *fn = inline_target(g, e);
    if (!fn) return;
    vec_push(&g->inl, e);
    g->inl_fn = fn;
    for (int i = 0; i < fn->params.len; i++) {
        Local *l = fn->params.items[i].local;
        add_home(g, l, l->type);
        if (mkind(l->type)) home_of(g, l)->ptr = true; /* the caller's address */
        use(g, l, 1);
    }
    scan_block(g, &fn->body);
    g->inl_fn = NULL;
}

static bool inl_marked(N *g, Expr *e) {
    for (int i = 0; i < g->inl.len; i++)
        if (g->inl.items[i] == e) return true;
    return false;
}

/* The call e of fn, inlined: the arguments as for a call, into the callee's
   homes, then its body. A result is in rax / xmm0 at the end, as after a call. */
static void gen_inline_body(N *g, FnDecl *fn, TV out);

/* Arguments that are numbers of the parameter's type, and variables passed
   to var parameters: each straight into its parameter's home. (Nothing an
   argument reads can be in one: the caller's locals it reads live past the
   call, so they never share a register with the callee's parameters.)
   A counted value lent to a callee that changes nothing goes by address,
   read in place as a call reads it, when no argument calls anything (so
   nothing changes the place before the body runs). */
static bool inline_args_direct(N *g, FnDecl *fn, Expr **args, Type **types, bool *var, int n, bool lends) {
    bool places = false, calls = false;
    for (int i = 0; i < n; i++) {
        Home *h = home_of(g, fn->params.items[i].local);
        Expr *a = args[i];
        if (!h) return false;
        calls |= has_call(a);
        if (var[i]) {
            if (!h->ptr || a->kind != EX_NAME || a->as.name.ref != REF_LOCAL) return false;
            Home *hl = home_of(g, a->as.name.local);
            if (!hl || !hl->mk || hl->bits || hl->mk != h->mk) return false;
        } else if (h->mk) {
            if (!lends || !h->ptr || h->bits || h->mk != mkind(types[i]) || a->type != types[i] || !lend_ok(g, a)) return false;
            places = true;
        } else if (h->ptr || h->bits || !is_scalar(types[i]) || a->type != types[i]) {
            return false;
        }
    }
    if (places && calls) return false;
    for (int i = 0; i < n; i++) {
        Home *h = home_of(g, fn->params.items[i].local);
        if (!var[i] && h->mk) {
            read_place_addr(g, args[i]);
            emit(g, "mov %s, rax", home_op(g, h));
            continue;
        }
        if (!var[i]) {
            store(g, h, args[i]);
            continue;
        }
        Home *hl = home_of(g, args[i]->as.name.local);
        if (h->reg >= 0) {
            home_addr(g, hl, home_op(g, h));
        } else {
            home_addr(g, hl, "rax");
            emit(g, "mov %s, rax", home_op(g, h));
        }
    }
    return true;
}

static void gen_inline(N *g, Expr *e, FnDecl *fn, Expr **args, Type **types, bool *var, int n, TV out) {
    (void)e;
    bool lends = !fn->is_mutating; /* as for a call: nothing of the caller's changes meanwhile */
    for (int i = 0; i < n; i++) lends &= !var[i];
    if (inline_args_direct(g, fn, args, types, var, n, lends)) {
        gen_inline_body(g, fn, out);
        return;
    }
    g->borrow_args = lends;
    pass_args(g, args, types, var, n, NULL, NULL);
    for (int i = 0; i < n; i++) {
        Home *h = home_of(g, fn->params.items[i].local);
        if (!h) continue;
        if (i < 4) {
            if (h->isf && !h->mk) emit(g, "movsd %s, xmm%d", home_op(g, h), i);
            else emit(g, "mov %s, %s", home_op(g, h), ARG_I[i]);
        } else if (h->isf && !h->mk) {
            emit(g, "movsd xmm5, qword [rsp+%d]", 8 * i);
            emit(g, "movsd %s, xmm5", home_op(g, h));
        } else {
            emit(g, "mov rax, qword [rsp+%d]", 8 * i);
            emit(g, "mov %s, rax", home_op(g, h));
        }
    }
    gen_inline_body(g, fn, out);
}

/* Stack traces: fn's name and file for its frames (FI<n>), and the
   innermost frame set to the address in reg (clobbers r11 with threads). */
static int trace_info(N *g, FnDecl *fn) {
    char name[256];
    fn_trace_name(fn, name, sizeof name);
    const char *file = fn_trace_file(fn, g->o->source_name);
    const char *kept = F(g, "%s", name); /* the string table keeps the pointer */
    int sf = str_index(g, file, (int)strlen(file)); /* one at a time: the order of a call's arguments is the C compiler's choice */
    int sn = str_index(g, kept, (int)strlen(kept));
    sb_printf(&g->fis, "FI%d: dq S%d, S%d\n", g->nfi, sn, sf);
    return g->nfi++;
}
static void put_top(N *g, StrBuf *o, const char *reg) {
    if (g->threads) sb_printf(o, "    %s\n    mov qword [r11+24], %s\n", err_slot_asm(g->o->target, "r11d", "r11"), reg);
    else sb_printf(o, "    mov qword [rel msrn_top], %s\n", reg);
}

/* (out is set only now: an argument may itself be an inlined call) */
static void gen_inline_body(N *g, FnDecl *fn, TV out) {
    FnDecl *saved = g->inl_fn;
    int saved_end = g->inl_end, saved_tt = g->inl_tt;
    TV saved_out = g->inl_out;
    g->inl_out = out;
    Stmt *cur = g->cur;
    g->cur = NULL;
    g->inl_fn = fn;
    g->inl_end = new_label(g);
    g->inl_tt = g->tt;
    if (g->tri_off) { /* an inlined call has a frame too (r10 and r11: nothing waits in them at a call) */
        emit(g, "lea r10, [rbp-%d]", g->tr_off);
        emit(g, "mov qword [rbp-%d], r10", g->tri_off);
        emit(g, "lea r10, [rel FI%d]", trace_info(g, fn));
        emit(g, "mov qword [rbp-%d], r10", g->tri_off - 8);
        emit(g, "lea r10, [rbp-%d]", g->tri_off);
        put_top(g, &g->body, "r10");
    }
    gen_block(g, &fn->body);
    put_label(g, g->inl_end);
    if (g->tri_off) { /* back to the caller's frame (the result is in rax / xmm0) */
        emit(g, "lea r10, [rbp-%d]", g->tr_off);
        put_top(g, &g->body, "r10");
    }
    g->cur = cur;
    g->inl_fn = saved;
    g->inl_end = saved_end;
    g->inl_tt = saved_tt;
    g->inl_out = saved_out;
}

/* return inside an inlined body: the temporaries made since it began (an
   if's condition, say) are released, keeping the result, then the end. */
static void gen_inline_return(N *g, Stmt *s) {
    Expr *v = s->as.ret.value;
    Type *rt = ret_of(g->inl_fn);
    int mk = mkind(rt);
    if (v && mk) { /* given to the call's result, which is empty */
        if (!return_variant(g, v, mk)) {
            TV r = gen_as_mk(g, v, mk);
            own(g, r);
            out_addr(g, "r11");
            copy_to_r11(g, r);
            moved(g, r);
        }
    } else if (v) {
        gen_as(g, v, rt);
    }
    bool any = false;
    for (int k = g->inl_tt; k < g->tt; k++) any |= g->tlive.items[k];
    if (any) { /* the caller's frame goes on: their slots are emptied too */
        bool keep = v && !mk && any;
        if (keep) {
            emit(g, "mov qword [rbp-%d], rax", g->save_off);
            emit(g, "movsd qword [rbp-%d], xmm0", g->save_off - 8);
        }
        for (int k = g->tt - 1; k >= g->inl_tt; k--) {
            if (!g->tlive.items[k]) continue;
            if (mk_rc(g->tkind.items[k])) {
                emit(g, "lea rcx, %s", temp_addr(g, k));
                call_release(g, g->tkind.items[k]);
            }
            empty_slot(g, k);
        }
        if (keep) {
            emit(g, "mov rax, qword [rbp-%d]", g->save_off);
            emit(g, "movsd xmm0, qword [rbp-%d]", g->save_off - 8);
        }
    }
    emit(g, "jmp L%d", g->inl_end);
}
static void scan_block(N *g, Block *b);

static void scan_expr(N *g, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref == REF_LOCAL) use(g, e->as.name.local, 1);
        else if (e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD) use(g, g->fn, 1); /* self (keyed by the method) */
        return;
    case EX_UNARY: scan_expr(g, e->as.unary.operand); return;
    case EX_BINARY:
        scan_expr(g, e->as.binary.left);
        scan_expr(g, e->as.binary.right);
        return;
    case EX_COND:
        scan_expr(g, e->as.cond.cond);
        scan_expr(g, e->as.cond.then);
        scan_expr(g, e->as.cond.els);
        return;
    case EX_CALL:
        scan_expr(g, e->as.call.receiver);
        if (e->as.call.kind == CALL_METHOD && !e->as.call.receiver) use(g, g->fn, 1); /* a method of self */
        if (e->as.call.kind == CALL_VALUE) scan_expr(g, e->as.call.callee);
        for (int i = 0; i < e->as.call.args.len; i++) scan_expr(g, e->as.call.args.items[i].value);
        if (e->as.call.kind == CALL_CONSTRUCT && e->as.call.strukt) { /* defaults filled in here ([0] * 4 has a loop of its own) */
            StructDecl *sd = e->as.call.strukt;
            for (int f = 0; f < sd->fields.len; f++)
                if (!(e->as.call.field_values && e->as.call.field_values[f])) scan_expr(g, sd->fields.items[f].default_value);
        } else if (e->as.call.kind == CALL_VARIANT && e->as.call.enum_decl) {
            FieldList *fl = &e->as.call.enum_decl->variants.items[e->as.call.variant].fields;
            for (int f = 0; f < fl->len; f++)
                if (!(e->as.call.field_values && e->as.call.field_values[f])) scan_expr(g, fl->items[f].default_value);
        }
        scan_inline(g, e);
        return;
    case EX_LAMBDA: /* its body is a function of its own; here it reads the captured variables */
        for (int i = 0; i < e->as.lambda.captures.len; i++) use(g, e->as.lambda.captures.items[i], 1);
        return;
    case EX_TRY: scan_expr(g, e->as.try_.operand); return;
    case EX_BOX: scan_expr(g, e->as.box.operand); return;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) scan_expr(g, e->as.interp.parts.items[i].expr);
        return;
    case EX_INDEX:
        scan_expr(g, e->as.index.object);
        scan_expr(g, e->as.index.index);
        return;
    case EX_FIELD:
    case EX_SAFE_FIELD:
        if (e->as.field.object) scan_expr(g, e->as.field.object);
        return;
    case EX_RANGE:
        scan_expr(g, e->as.range.lo);
        scan_expr(g, e->as.range.hi);
        return;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) scan_expr(g, e->as.list.items.items[i]);
        return;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            scan_expr(g, e->as.dict.keys.items[i]);
            scan_expr(g, e->as.dict.values.items[i]);
        }
        return;
    case EX_COMP: {
        double w = g->weight;
        if (e->as.comp.result) add_home(g, e->as.comp.result, e->as.comp.result->type);
        g->scope_off++;
        if (e->as.comp.loop) scan_block(g, e->as.comp.loop);
        g->scope_off--;
        g->weight = w;
        return;
    }
    case EX_SPAWN: { /* its arguments are read here, on this thread (the call itself is never inlined) */
        Expr *x = e->as.spawn.call;
        if (x->kind != EX_CALL) return;
        scan_expr(g, x->as.call.receiver);
        for (int i = 0; i < x->as.call.args.len; i++) scan_expr(g, x->as.call.args.items[i].value);
        return;
    }
    default: return;
    }
}

/* A name bound inside a value (see bind_value): managed ones hold an address. */
static void add_bound(N *g, Local *l) {
    add_home(g, l, l->type);
    Home *h = home_of(g, l);
    if (h && h->mk) h->ptr = true;
}

/* A loop body; when its loop gets a region per iteration, the homes made
   for it (the locals declared inside, at any depth) are the ones each
   iteration releases before the region ends. */
/* Does this function allocate nothing managed, calls included? (Raising
   counts: the message is text.) A function being worked out is assumed
   quiet while its own body is looked at, so recursion doesn't count; in a
   cycle that's wrong only in the direction of fewer regions, never unsafe. */
static Vec(struct Quiet { FnDecl *fn; int state; }) quiets; /* state 1: working on it, 2: quiet, 3: allocates */

static bool fn_quiet(FnDecl *fn) {
    for (int i = 0; i < quiets.len; i++)
        if (quiets.items[i].fn == fn) return quiets.items[i].state != 3;
    if (fn->is_extern || fn->is_lambda) return false;
    struct Quiet q = {fn, 1};
    vec_push(&quiets, q);
    int at = quiets.len - 1;
    bool r = !block_allocates_with(&fn->body, fn_quiet);
    quiets.items[at].state = r ? 2 : 3;
    return r;
}

/* x = place, borrowed (own.c): x's home holds the place's address. */
static void scan_borrow(N *g, Local *l, Expr *init) {
    Home *h = home_of(g, l);
    if (l->borrowed && h && h->mk && read_place_ok(g, init, 0)) h->ptr = true;
    else if (l->borrowed && h && h->mk >= MK_STRUCT && sts.items[h->mk - MK_STRUCT].form == FORM_OPT &&
             sts.items[h->mk - MK_STRUCT].managed && is_dict_get(init))
        h->bits = true;
}

static void scan_body(N *g, Stmt *loop, Block *b) {
    int from = g->homes.len;
    scan_block(g, b);
    if (!loop->region || !block_allocates_with(b, fn_quiet)) return;
    struct NRegion *r = arena_new(g->arena, struct NRegion);
    memset(r, 0, sizeof *r);
    r->loop = loop;
    for (int i = from; i < g->homes.len; i++) vec_push(&r->keys, g->homes.items[i].key);
    vec_push(&g->rls, r);
}

static void scan_stmt_in(N *g, Stmt *s);

/* Live ranges: positions count statements in the order they're scanned (the
   order they run, but for loops). A local lives from its first mention to its
   last; one mentioned in a loop lives through the whole loop (the next
   iteration may read it) unless the loop made it (locals are block-scoped:
   one declared in the body is set again before every read); one a compound statement made (a loop's hidden end,
   a match's subject, a case's bound names) lives to that statement's end. */
static void scan_stmt(N *g, Stmt *s) {
    int start = ++g->pos, from = g->homes.len, depth = ++g->sdepth, mark = g->touched.len;
    scan_stmt_in(g, s);
    int end = ++g->pos;
    g->sdepth--;
    for (int i = from; i < g->homes.len; i++) {
        Home *h = &g->homes.items[i];
        if (h->depth == depth && h->last < end) {
            h->last = end;
            h->dies = s;
        }
    }
    for (int i = mark; i < g->touched.len; i++) {
        Home *h = &g->homes.items[g->touched.items[i]];
        if (h->last < end) {
            h->last = end;
            h->dies = s;
        }
    }
    g->touched.len = mark;
    if (s->kind == ST_WHILE || s->kind == ST_FOR) {
        for (int i = 0; i < g->homes.len; i++) {
            Home *h = &g->homes.items[i];
            /* made inside the loop (a body's local, an inner loop's own): set
               anew each iteration before it's read, so nothing crosses the back edge */
            if (h->last < start || h->first > start) continue;
            if (h->last < end) {
                h->last = end;
                h->dies = s;
            }
        }
    }
    if (s->kind == ST_DEFER) g->no_share = true;
}

/* x = v op y (y op v for + and *), x a new float and v a float variable y
   doesn't read: x may take v's register if v dies here (x = v op y then
   works on it in place) */
static void note_coal(N *g, Stmt *s, Local *x, Expr *e) {
    if (!x || !e || s->except || !f64t(x->type) || e->kind != EX_BINARY || !ftree_ins(e->as.binary.op) || !f64t(e->type) ||
        !f64t(e->as.binary.operand_type))
        return;
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    TokenKind o = e->as.binary.op;
    Local *v = NULL;
    if (l->kind == EX_NAME && l->as.name.ref == REF_LOCAL && f64t(l->type) && !mentions(r, l->as.name.local)) v = l->as.name.local;
    else if ((o == TOK_PLUS || o == TOK_STAR) && r->kind == EX_NAME && r->as.name.ref == REF_LOCAL && f64t(r->type) && !mentions(l, r->as.name.local))
        v = r->as.name.local;
    if (!v || v == x) return;
    struct NCoal c = {s, x, v};
    vec_push(&g->coal, c);
}

/* A match case's bound names. */
static void scan_bound(N *g, MatchArm *arm) {
    for (int k = 0; arm && k < arm->patterns.len; k++) {
        Pattern *p = &arm->patterns.items[k];
        for (int b = 0; b < p->bind_locals.len; b++)
            if (p->bind_locals.items[b]) add_bound(g, p->bind_locals.items[b]);
    }
}

/* A branch or case, scanned as a scope of its own where it may be one (not
   in a loop: a scope is entered once per call; not in an inlined body:
   its blocks may go in more than one place). */
static void scan_scoped(N *g, Block *b, MatchArm *arm) {
    if (g->scope_off || g->inl_fn) {
        scan_bound(g, arm);
        scan_block(g, b);
        return;
    }
    int up = g->scope;
    struct NScope sc = {b, up, g->scopes.items[up].depth + 1};
    vec_push(&g->scopes, sc);
    g->scope = g->scopes.len - 1;
    scan_bound(g, arm); /* a case's names belong to it */
    scan_block(g, b);
    g->scope = up;
}

static void scan_stmt_in(N *g, Stmt *s) {
    double w = g->weight;
    if (s->kind == ST_WHILE || s->kind == ST_FOR) g->scope_off++;
    switch (s->kind) {
    case ST_EXPR: scan_expr(g, s->as.expr.expr); break;
    case ST_LET:
        note_coal(g, s, s->as.let.local, s->as.let.init);
        add_home(g, s->as.let.local, s->as.let.local->type);
        scan_borrow(g, s->as.let.local, s->as.let.init);
        scan_expr(g, s->as.let.init);
        use(g, s->as.let.local, 1);
        break;
    case ST_ASSIGN:
        if (s->as.assign.declares) {
            if (s->as.assign.op == TOK_EQ) note_coal(g, s, s->as.assign.declares, s->as.assign.value);
            add_home(g, s->as.assign.declares, s->as.assign.declares->type);
            scan_borrow(g, s->as.assign.declares, s->as.assign.value);
        }
        scan_expr(g, s->as.assign.target);
        scan_expr(g, s->as.assign.value);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            scan_expr(g, s->as.if_.conds.items[i]);
            if (i < s->as.if_.narrowed.len && s->as.if_.narrowed.items[i]) add_bound(g, s->as.if_.narrowed.items[i]);
            scan_scoped(g, &s->as.if_.blocks.items[i], NULL);
        }
        scan_scoped(g, &s->as.if_.else_block, NULL);
        break;
    case ST_MATCH:
        add_home(g, &s->as.match.subject, s->as.match.subject->type);
        { /* own.c: nothing in the cases changes the subject: its home keeps the place's address */
            Home *mh = home_of(g, &s->as.match.subject);
            if (s->as.match.in_place && mh && mh->mk && is_enum(s->as.match.subject->type) && read_place_ok(g, s->as.match.subject, 0))
                mh->ptr = true;
        }
        scan_expr(g, s->as.match.subject);
        use(g, &s->as.match.subject, 1 + s->as.match.arms.len); /* tested and bound from by the arms */
        for (int a = 0; a < s->as.match.arms.len; a++) {
            MatchArm *arm = &s->as.match.arms.items[a];
            scan_scoped(g, &arm->body, arm);
        }
        break;
    case ST_WHILE:
        g->weight = w * 8 > 1e12 ? 1e12 : w * 8;
        scan_expr(g, s->as.while_.cond);
        plan_while(g, s);
        scan_body(g, s, &s->as.while_.body);
        break;
    case ST_FOR:
        if (s->as.for_.iter_kind == FOR_RANGE) {
            Type *t = s->as.for_.local->type;
            add_home(g, s->as.for_.local, t);
            if (!hi_local(s)) add_home(g, &s->as.for_.hi, t);
            if (s->as.for_.step) add_home(g, &s->as.for_.step, t);
            scan_expr(g, s->as.for_.lo);
            scan_expr(g, s->as.for_.hi);
            scan_expr(g, s->as.for_.step);
        } else {
            if (s->as.for_.iter_kind == FOR_TXT || s->as.for_.iter_kind == FOR_LIST || s->as.for_.iter_kind == FOR_DICT) {
                /* the element, the loop's own reference to the text or list, the position */
                add_home(g, s->as.for_.local, s->as.for_.local->type);
                add_home(g, &s->as.for_.iter, s->as.for_.iter->type);
                add_home(g, &s->as.for_.step, &type_i64);
                if (s->as.for_.index) add_home(g, s->as.for_.index, &type_i64); /* for i, x in enumerate(xs) */
                /* for x in xs: a managed x borrows its element from the loop's
                   own snapshot (x can't change, and nothing can write to the
                   snapshot's buffer: anyone else holding it copies on write) */
                Home *xh = home_of(g, s->as.for_.local);
                if (s->as.for_.iter_kind == FOR_LIST && xh && xh->mk) xh->ptr = true;
                /* own.c: a body that never changes what it loops over reads it in place */
                Home *sh = home_of(g, &s->as.for_.iter);
                if (s->as.for_.borrow_iter && sh && sh->mk && read_place_ok(g, s->as.for_.iter, 0)) sh->ptr = true;
            }
            scan_expr(g, s->as.for_.iter);
        }
        g->weight = w * 8 > 1e12 ? 1e12 : w * 8;
        if (s->as.for_.iter_kind == FOR_RANGE) plan_versions(g, s);
        use(g, s->as.for_.local, 2);
        if (s->as.for_.index) use(g, s->as.for_.index, 2);
        if (hi_local(s)) use(g, hi_local(s), 2);
        else use(g, &s->as.for_.hi, 1);
        use(g, &s->as.for_.step, 2);
        scan_body(g, s, &s->as.for_.body);
        break;
    case ST_RETURN: scan_expr(g, s->as.ret.value); break;
    case ST_RAISE: /* the message runs only on the way out with an error: nothing in it is inlined */
        g->cold_calls++;
        scan_expr(g, s->as.raise.value);
        g->cold_calls--;
        break;
    case ST_UNPACK:
        scan_expr(g, s->as.unpack.value);
        for (int i = 0; i < s->as.unpack.names.len; i++) {
            Local *l = s->as.unpack.locals ? s->as.unpack.locals[i] : NULL;
            if (!l) continue;
            add_home(g, l, l->type);
            use(g, l, 1);
        }
        break;
    case ST_COMP_PUSH:
        scan_expr(g, s->as.push.key);
        scan_expr(g, s->as.push.value);
        break;
    case ST_ARENA: /* its values end with it: nothing inside moves its releasing */
        g->scope_off++;
        scan_block(g, &s->as.arena.body);
        g->scope_off--;
        break;
    case ST_DEFER:
        g->scopes_off = true;
        scan_block(g, &s->as.defer.body);
        break;
    case ST_UNSAFE: scan_block(g, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->kind == ST_WHILE || s->kind == ST_FOR) g->scope_off--;
    if (s->except && (s->kind == ST_EXPR || s->kind == ST_LET || s->kind == ST_ASSIGN)) {
        if (s->except->local) add_home(g, s->except->local, s->except->local->type); /* e: owns the error */
        scan_block(g, &s->except->body);
    }
    g->weight = w;
}

static void scan_block(N *g, Block *b) {
    for (int i = 0; i < b->len; i++) scan_stmt(g, b->items[i]);
}

/* A counted local of its own, emptied (an enum whose variant 0 holds
   nothing counted is empty by its tag alone: releasing looks at the tag first). */
static void put_empty(StrBuf *o, Home *h) {
    SInfo *si = h->mk >= MK_STRUCT ? &sts.items[h->mk - MK_STRUCT] : NULL;
    unsigned long long mask = si ? enum_rc_mask(si) : 0;
    int size = mask && !(mask & 1) ? 8 : mk_size(h->mk);
    for (int k = 0; k < size; k += 8) sb_printf(o, "    mov qword [rbp-%d], 0\n", h->off - k);
}

/* ... and released, into o (a list's last reference, out of line). */
static void put_release_home(N *g, StrBuf *o, Home *h) {
    if (!h->mk || h->ptr || h->bits || !mk_rc(h->mk)) return;
    if (h->mk == MK_LIST) { /* inline unless it's the last reference */
        int l = new_label(g), last = new_label(g);
        if (g->threads) { /* atomic only while another thread runs (out of line) */
            int c = new_label(g);
            sb_printf(o, "    mov rax, qword [rbp-%d]\n    test rax, rax\n    jz L%d\n    cmp qword [rax], 1\n    je L%d\n"
                         "    cmp dword [rel msr_mt], 0\n    jne L%d\n    dec qword [rax]\nL%d:\n", h->off, l, last, c, l);
            sb_printf(&g->cold, "L%d:\n    lock dec qword [rax]\n    jnz L%d\n    mov qword [rax], 1\n    jmp L%d\n", c, l, last);
        } else
            sb_printf(o, "    mov rax, qword [rbp-%d]\n    test rax, rax\n    jz L%d\n    cmp qword [rax], 1\n    je L%d\n    dec qword [rax]\nL%d:\n",
                      h->off, l, last, l);
        sb_printf(&g->cold, "L%d:\n    lea rcx, [rbp-%d]\n    call msrn_list_release\n    jmp L%d\n", last, h->off, l);
        return;
    }
    /* an enum holding a variant with nothing counted (or an empty optional) skips the call */
    SInfo *si = h->mk >= MK_STRUCT ? &sts.items[h->mk - MK_STRUCT] : NULL;
    unsigned long long mask = si ? enum_rc_mask(si) : 0;
    int l = -1;
    if (mask) {
        l = new_label(g);
        sb_printf(o, "    mov rax, qword [rbp-%d]\n    mov rdx, 0x%llx\n    bt rdx, rax\n    jnc L%d\n", h->off, mask, l);
    } else if (si && si->form == FORM_OPT) {
        l = new_label(g);
        sb_printf(o, "    cmp qword [rbp-%d], 0\n    je L%d\n", h->off, l);
    }
    sb_printf(o, "    lea rcx, [rbp-%d]\n    call %s\n", h->off, release_name(g, h->mk));
    if (l >= 0) sb_printf(o, "L%d:\n", l);
}

/* Empty the marked temporary slots (mark[k]): each run of neighbouring ones
   at once, 16 bytes at a time through xmm5 when vec (the function's start,
   where nothing is in it yet), else a word at a time. */
static void put_slot_zeroes(N *g, StrBuf *o, int base, const bool *mark, bool vec) {
    bool px = false;
    for (int k = 0, end = base; k < g->tt_max; k++) {
        end += g->tsize.items[k];
        if (!mark[k]) continue;
        int top = end - g->tsize.items[k]; /* slot k is [rbp-end, rbp-top) */
        while (k + 1 < g->tt_max && mark[k + 1]) end += g->tsize.items[++k]; /* the next ones lie just below */
        int bytes = end - top, at = 0;
        if (vec && bytes >= 16 && !px) {
            sb_puts(o, "    pxor xmm5, xmm5\n");
            px = true;
        }
        for (; vec && at + 16 <= bytes; at += 16) sb_printf(o, "    movdqu [rbp-%d], xmm5\n", end - at);
        for (; at < bytes; at += 8) sb_printf(o, "    mov qword [rbp-%d], 0\n", end - at);
    }
}

/* Every temporary slot starts empty, and each use leaves it empty again, so it
   is emptied once where the outermost scopes making it begin: the function's
   start (zero_at) when the body itself makes it, else each such if branch or
   match case on its way in, not on every call. Returns the body with these in. */
static StrBuf put_temp_zeroing(N *g, int base, int zero_at) {
    int ns = g->scopes.len, nt = g->tt_max;
    bool *in = calloc((size_t)(ns * (nt + 1)) + 1, 1), *at = calloc((size_t)(ns * (nt + 1)) + 1, 1);
    bool *entered = in + ns * nt; /* scopes whose beginning was seen */
    for (int i = 0; i < g->sentry.len; i += 2) entered[g->sentry.items[i]] = true;
    for (int i = 0; i < g->tuse.len; i += 2) {
        int s = g->tuse.items[i + 1];
        in[g->tuse.items[i] * ns + (s > 0 && !entered[s] ? 0 : s)] = true;
    }
    for (int k = 0; k < nt; k++)
        for (int s = 0; s < ns; s++) {
            if (!in[k * ns + s]) continue;
            bool outer = true;
            for (int u = s; u > 0 && outer;) {
                u = g->scopes.items[u].parent;
                outer = !in[k * ns + u];
            }
            at[s * nt + k] = outer;
        }
    /* the beginnings in order: the function's, then each scope's */
    int ne = g->sentry.len / 2 + 1;
    int *eo = malloc(sizeof(int) * (size_t)ne * 2);
    eo[0] = 0;
    eo[1] = zero_at;
    for (int i = 1; i < ne; i++) {
        eo[2 * i] = g->sentry.items[2 * i - 2];
        eo[2 * i + 1] = g->sentry.items[2 * i - 1];
    }
    for (int i = 1; i < ne; i++) /* (stable: few, and nearly sorted) */
        for (int j = i; j > 0 && eo[2 * j - 1] > eo[2 * j + 1]; j--) {
            int s = eo[2 * j], f = eo[2 * j + 1];
            eo[2 * j] = eo[2 * j - 2];
            eo[2 * j + 1] = eo[2 * j - 1];
            eo[2 * j - 2] = s;
            eo[2 * j - 1] = f;
        }
    StrBuf b = {0};
    int done = 0;
    const char *src = g->body.data ? g->body.data : "";
    for (int i = 0; i < ne; i++) {
        int s = eo[2 * i], f = eo[2 * i + 1];
        sb_putn(&b, src + done, (size_t)(f - done));
        done = f;
        put_slot_zeroes(g, &b, base, at + s * nt, s == 0);
    }
    sb_puts(&b, src + done);
    free(in);
    free(at);
    free(eo);
    return b;
}

/* The callee-saved registers scope sc uses (and no enclosing scope does):
   kept in their slots on the way in, put back on the way out. */
static bool put_saves(N *g, StrBuf *o, int sc, bool save) {
    if (sc >= g->sc_isave.len) return false;
    int im = g->sc_isave.items[sc], fm = g->sc_fsave.items[sc];
    for (int i = 0; i < N_IREGS; i++)
        if (im >> i & 1) {
            if (save) sb_printf(o, "    mov qword [rbp-%d], %s\n", g->isave[i], IREG[i]);
            else sb_printf(o, "    mov %s, qword [rbp-%d]\n", IREG[i], g->isave[i]);
        }
    for (int i = 0; i < N_FREGS; i++)
        if (fm >> i & 1) {
            if (save) sb_printf(o, "    movdqu [rbp-%d], xmm%d\n", g->fsave[i], 6 + i);
            else sb_printf(o, "    movdqu xmm%d, [rbp-%d]\n", 6 + i, g->fsave[i]);
        }
    return im || fm;
}

/* Entering a block: when it's a scope with counted locals of its own, they
   start empty here (and the registers it alone uses are kept). Returns whether it was one (scope_leave follows). */
static bool scope_enter(N *g, Block *b) {
    if (g->inl_fn) return false;
    for (int sc = 1; sc < g->scopes.len; sc++) {
        if (g->scopes.items[sc].b != b) continue;
        bool any = false;
        for (int i = 0; i < g->homes.len; i++)
            if (g->homes.items[i].sc == sc) {
                any = true;
                put_empty(&g->body, &g->homes.items[i]);
            }
        any |= put_saves(g, &g->body, sc, true);
        if (!any) return false;
        struct NScopeRun r = {sc, -1, -1};
        vec_push(&g->sruns, r);
        return true;
    }
    return false;
}

/* Where a return or a failure leaves from here: the innermost entered
   scope's way out, or the function's. */
static int exit_label(N *g) {
    if (!g->sruns.len) return g->ret_label;
    struct NScopeRun *r = &g->sruns.items[g->sruns.len - 1];
    if (r->x < 0) {
        r->x = new_label(g);
        r->y = new_label(g);
    }
    return r->x;
}

/* Leaving it at its end: its locals released. A return or failure from
   inside leaves through its way out: rax / xmm0 kept, its locals released,
   then the enclosing scope's way out (past keeping). */
static void scope_leave(N *g) {
    struct NScopeRun r = g->sruns.items[--g->sruns.len];
    for (int i = 0; i < g->homes.len; i++)
        if (g->homes.items[i].sc == r.sc) put_release_home(g, &g->body, &g->homes.items[i]);
    put_saves(g, &g->body, r.sc, false);
    if (r.x < 0) return;
    int up;
    if (g->sruns.len) {
        exit_label(g);
        up = g->sruns.items[g->sruns.len - 1].y;
    } else {
        up = g->ret_y;
        g->ret_kept = true;
    }
    StrBuf t = {0};
    sb_printf(&t, "L%d:\n    mov qword [rbp-%d], rax\n    movsd qword [rbp-%d], xmm0\nL%d:\n", r.x, g->save_off, g->save_off - 8, r.y);
    for (int i = 0; i < g->homes.len; i++)
        if (g->homes.items[i].sc == r.sc) put_release_home(g, &t, &g->homes.items[i]);
    put_saves(g, &t, r.sc, false);
    sb_printf(&t, "    jmp L%d\n", up);
    sb_puts(&g->cold, sb_cstr(&t));
    sb_free(&t);
}

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

static int by_weight(const void *a, const void *b) {
    /* equal weights keep the homes' order: qsort isn't stable, and its order
       for ties differs between C libraries (the same program must give the
       same assembly everywhere, and the compiler written in Messer too) */
    const Home *x = *(Home *const *)a, *y = *(Home *const *)b;
    return x->weight < y->weight ? 1 : x->weight > y->weight ? -1 : x < y ? -1 : x > y ? 1 : 0;
}

static void gen_function(N *g, FnDecl *fn, const char *sym) {
    g->fn = fn;
    g->homes.len = 0;
    g->tmp = g->tmp_max = 0;
    g->stack_args = 0;
    g->unsafe = false;
    g->tt = g->tt_max = 0;
    g->tstride = 8;
    g->tsize.len = 0;
    g->iscratch = g->fscratch = 0;
    g->brk.len = g->cont.len = 0;
    g->defers.len = g->loop_defers.len = 0;
    g->vls.len = 0;
    for (int k = 0; k < g->rls.len; k++) vec_free(&g->rls.items[k]->keys);
    g->rls.len = g->loop_rg.len = g->loop_tt.len = 0;
    fast_on.len = 0;
    g->inl.len = 0;
    g->inl_fn = NULL;
    g->body.len = 0;
    g->flag_end = 0;
    g->cold.len = 0;
    if (g->body.data) g->body.data[0] = '\0';
    if (g->cold.data) g->cold.data[0] = '\0';

    if (ret_of(fn)->kind != TY_VOID && !is_value(ret_of(fn))) {
        unsupported(g, fn->line, "functions that return %s", fn->ret->name);
        return;
    }
    own_fn(fn);
    /* 1. every scalar local, weighted by how often it's used; a method's
       self comes first (the address of the struct it was called on) */
    g->weight = 1;
    g->pos = g->sdepth = 0;
    g->touched.len = 0;
    g->coal.len = 0;
    g->cur = NULL;
    g->no_share = false;
    g->scopes.len = 0;
    struct NScope root = {&fn->body, 0, 0};
    vec_push(&g->scopes, root);
    g->scope = g->scope_off = 0;
    g->scopes_off = false;
    g->sruns.len = 0;
    g->scope_pre = NULL;
    g->inl_at.len = 0;
    g->ret_kept = false;
    g->gsc = 0;
    g->tuse.len = g->sentry.len = 0;
    if (fn->owner) {
        if (!is_struct(fn->owner->type)) {
            unsupported(g, fn->line, "methods of %s", fn->owner->name);
            return;
        }
        add_home(g, fn, fn->owner->type);
        home_of(g, fn)->ptr = true;
    }
    for (int i = 0; i < fn->params.len; i++) {
        Param *p = &fn->params.items[i];
        if (!is_value(p->local->type) || (p->is_var && !mkind(p->local->type) && !is_scalar(p->local->type))) {
            unsupported(g, p->line, p->is_var ? "var parameters of type %s" : "parameters of type %s", p->local->type->name);
            return;
        }
        add_home(g, p->local, p->local->type);
        if (mkind(p->local->type) && !p->local->sink) home_of(g, p->local)->ptr = true; /* the caller's address */
        use(g, p->local, 1);
    }
    /* a lambda: its closure (r10 on entry), and the captured variables, read
       from it (managed ones in place, like parameters) */
    Expr *lam = fn->is_lambda ? lambda_of(g, fn) : NULL;
    int caps = lam && lam->as.lambda.captures.len ? caps_id(g, lam) : -1;
    if (lam) {
        add_home(g, lam, &type_i64);
        for (int i = 0; i < lam->as.lambda.captures.len; i++) {
            Local *l = lam->as.lambda.captures.items[i];
            if (!is_value(l->type) || caps < 0) {
                unsupported(g, fn->line, "lambdas that capture %s values", l->type->name);
                return;
            }
            add_home(g, l, l->type);
            if (mkind(l->type)) home_of(g, l)->ptr = true;
        }
    }
    int params_end = g->homes.len; /* self, parameters, the closure, captures: live throughout */
    scan_block(g, &fn->body);
    for (int i = 0; i < params_end; i++) {
        g->homes.items[i].first = 0;
        g->homes.items[i].last = INT_MAX;
        g->homes.items[i].dies = NULL;
    }
    for (int i = 0; i < g->homes.len; i++) { /* counted locals of their own: emptied and released by their scope */
        Home *h = &g->homes.items[i];
        h->sc = i >= params_end && !g->scopes_off && h->mk && !h->ptr && !h->bits ? h->scope : 0;
    }
    g->scope = 0;
    for (int i = 0; i < g->coal.len; i++) { /* x = v op y where v dies: x may have v's register */
        struct NCoal c = g->coal.items[i];
        Home *hx = home_of(g, c.x), *hv = home_of(g, c.v);
        if (hx && hv && hx != hv && hx->isf && hv->isf && !hx->mk && !hv->mk && !hx->ptr && !hv->ptr && !hx->bits && !hv->bits &&
            hv->dies == c.s && !hx->co)
            hx->co = c.v;
    }

    /* 2. registers for the most used ones; locals whose live ranges don't
       meet can share one (and x = v op y's x and a v that dies there) */
    int nh = g->homes.len;
    Home **order = xmalloc(sizeof(Home *) * (size_t)(nh + 1));
    for (int i = 0; i < nh; i++) order[i] = &g->homes.items[i];
    qsort(order, (size_t)nh, sizeof(Home *), by_weight);
    int ni = 0, nf = 0;
    for (int i = 0; i < nh; i++) {
        Home *h = order[i];
        if (h->mk && !h->ptr) continue; /* managed values stay in memory; a borrowed one's address can go in a register */
        int limit = h->isf ? N_FREGS : N_IREGS, pref = -1;
        for (int j = 0; j < i; j++) /* a partner already placed: its register first */
            if (order[j]->reg >= 0 && order[j]->isf == h->isf && (h->co == order[j]->key || order[j]->co == h->key)) pref = order[j]->reg;
        for (int k = pref >= 0 ? -1 : 0; k < limit; k++) {
            int r = k < 0 ? pref : k;
            bool free_r = true;
            for (int j = 0; free_r && j < i; j++) {
                Home *o = order[j];
                if (o->reg != r || o->isf != h->isf) continue;
                free_r = !g->no_share && (o->last < h->first || h->last < o->first || h->co == o->key || o->co == h->key);
            }
            if (!free_r) continue;
            h->reg = r;
            if (h->isf && r + 1 > nf) nf = r + 1;
            if (!h->isf && r + 1 > ni) ni = r + 1;
            break;
        }
    }
    free(order);

    /* which scopes save each register: the outermost scopes among those of
       the locals in it (one mentioned outside any branch or case, or a
       parameter: the function's entry) */
    int nsc = g->scopes.len;
    g->sc_isave.len = g->sc_fsave.len = 0;
    for (int s = 0; s < nsc; s++) {
        vec_push(&g->sc_isave, 0);
        vec_push(&g->sc_fsave, 0);
    }
    /* the places each register is used: a local's scope, or for an inlined
       function's local each scope it's inlined in (each starts it anew) */
    Vec(struct { int reg; bool isf; int sc; }) at = {0};
    for (int i = 0; i < nh; i++) {
        Home *h = &g->homes.items[i];
        if (h->reg < 0 || (h->inl && !g->scopes_off)) continue;
        __typeof__(*at.items) e = {h->reg, h->isf, i < params_end || g->scopes_off ? 0 : h->scope};
        vec_push(&at, e);
    }
    for (int k = 0; !g->scopes_off && k + 1 < g->inl_at.len; k += 2) {
        Home *h = &g->homes.items[g->inl_at.items[k]];
        if (h->reg < 0) continue;
        __typeof__(*at.items) e = {h->reg, h->isf, g->inl_at.items[k + 1]};
        vec_push(&at, e);
    }
    for (int i = 0; i < at.len; i++) {
        int s = at.items[i].sc;
        bool outer = false; /* the register is used in an enclosing scope too: that one saves it */
        for (int j = 0; j < at.len && s && !outer; j++) {
            if (at.items[j].reg != at.items[i].reg || at.items[j].isf != at.items[i].isf) continue;
            for (int a = s; a && !outer;) {
                a = g->scopes.items[a].parent;
                outer = a == at.items[j].sc;
            }
        }
        if (outer) continue;
        if (at.items[i].isf) g->sc_fsave.items[s] |= 1 << at.items[i].reg;
        else g->sc_isave.items[s] |= 1 << at.items[i].reg;
    }
    vec_free(&at);
    /* a register saved at the entry is never saved again by a scope */
    for (int s = 1; s < nsc; s++) {
        g->sc_isave.items[s] &= ~g->sc_isave.items[0];
        g->sc_fsave.items[s] &= ~g->sc_fsave.items[0];
    }

    /* 3. the frame: saved registers, then slots for the other locals */
    int off = 0;
    int *isave = g->isave, *fsave = g->fsave;
    for (int i = 0; i < ni; i++) isave[i] = off += 8;
    for (int i = 0; i < nf; i++) {
        off = (off + 15) & ~15;
        fsave[i] = off += 16;
    }
    bool has_txt = false;
    for (int i = 0; i < nh; i++) {
        Home *h = &g->homes.items[i];
        if (h->reg >= 0) continue;
        h->off = off += (h->mk && !h->ptr) ? mk_size(h->mk) : 8;
        has_txt |= h->mk && !h->ptr && !h->bits && mk_rc(h->mk) && !h->sc;
    }
    /* a var number parameter: its home holds the number, and this slot the
       caller's address, where it goes back on the way out */
    int *vp = arena_alloc(g->arena, sizeof(int) * (size_t)(fn->params.len + 1));
    for (int i = 0; i < fn->params.len; i++)
        vp[i] = fn->params.items[i].is_var && !mkind(fn->params.items[i].local->type) ? (off += 8) : 0;
    bool ret_txt = mkind(ret_of(fn)) != MK_NONE;
    if (ret_txt) g->out_off = off += 8;
    g->save_off = off += 16;
    g->tr_off = g->tri_off = 0;
    if (g->o->overflow_checks) {
        g->tr_off = off += 24;
        if (g->inl.len) g->tri_off = off += 24;
    }
    g->stk_base = off;
    off += own_stack_layout(fn, stack_size);
    g->locals_top = off;
    g->fn_id = g->label + 1;

    /* 4. the body: parameters move to their homes first (after the result
       address, when the function returns txt); txt locals start empty */
    g->ret_label = new_label(g);
    g->ret_y = new_label(g);
    int shift = ret_txt ? 1 : 0;
    if (lam) emit(g, "mov %s, r10", home_op(g, home_of(g, lam)));
    if (ret_txt) emit(g, "mov qword [rbp-%d], rcx", g->out_off);
    if (fn->owner) emit(g, "mov %s, %s", home_op(g, home_of(g, fn)), ARG_I[shift++]);
    for (int i = 0; i < fn->params.len; i++) {
        int pos = i + shift;
        Home *h = home_of(g, fn->params.items[i].local);
        if (vp[i]) {
            if (pos < 4) emit(g, "mov rax, %s", ARG_I[pos]);
            else emit(g, "mov rax, qword [rbp+%d]", 16 + 8 * pos);
            emit(g, "mov qword [rbp-%d], rax", vp[i]);
            if (h->isf) {
                emit(g, "movsd xmm5, qword [rax]");
                emit(g, "movsd %s, xmm5", home_op(g, h));
            } else {
                emit(g, "mov rax, qword [rax]");
                emit(g, "mov %s, rax", home_op(g, h));
            }
        } else if (h->mk && !h->ptr) { /* a kept parameter (own.c): its value is copied in, and owned here */
            if (pos < 4) emit(g, "mov rax, %s", ARG_I[pos]);
            else emit(g, "mov rax, qword [rbp+%d]", 16 + 8 * pos);
            for (int k = 0; k < mk_size(h->mk); k += 8) {
                emit(g, "mov r11, qword [rax+%d]", k);
                emit(g, "mov qword [rbp-%d], r11", h->off - k);
            }
        } else if (pos < 4) {
            if (h->isf) emit(g, "movsd %s, xmm%d", home_op(g, h), pos);
            else emit(g, "mov %s, %s", home_op(g, h), ARG_I[pos]);
        } else if (h->isf) {
            emit(g, "movsd xmm5, qword [rbp+%d]", 16 + 8 * pos);
            emit(g, "movsd %s, xmm5", home_op(g, h));
        } else {
            emit(g, "mov rax, qword [rbp+%d]", 16 + 8 * pos);
            emit(g, "mov %s, rax", home_op(g, h));
        }
    }
    for (int i = 0; i < nh; i++) {
        Home *h = &g->homes.items[i];
        bool kept = false; /* a kept parameter already holds its value */
        for (int k = 0; k < fn->params.len; k++) kept |= h->key == fn->params.items[k].local && fn->params.items[k].local->sink;
        if (h->mk && !h->ptr && !h->bits && !kept && !h->sc) put_empty(&g->body, h); /* (a scope's own: when it begins) */
    }
    for (int i = 0; lam && i < lam->as.lambda.captures.len; i++) {
        Home *h = home_of(g, lam->as.lambda.captures.items[i]);
        int off = 24 + sts.items[caps].off[i];
        emit(g, "mov rax, %s", home_op(g, home_of(g, lam)));
        if (h->mk) {
            emit(g, "lea rcx, [rax+%d]", off);
            emit(g, "mov %s, rcx", home_op(g, h));
        } else if (h->isf && h->reg >= 0) {
            emit(g, "movsd %s, qword [rax+%d]", home_op(g, h), off);
        } else {
            emit(g, "mov rcx, qword [rax+%d]", off);
            emit(g, "mov %s, rcx", home_op(g, h));
        }
    }
    int zero_at = (int)g->body.len; /* the temporaries are emptied here once their count is known */
    gen_block(g, &fn->body);
    if (g->why) return;

    /* the temporaries, each slot as big as the largest value it ever holds,
       packed below the scratch words; every one starts all zero (empty) */
    int base = g->locals_top + 8 * g->tmp_max, tbytes = 0;
    while (g->tsize.len < g->tt_max) vec_push(&g->tsize, 8);
    for (int k = 0; k < g->tt_max; k++) tbytes += g->tsize.items[k];
    StrBuf body = put_temp_zeroing(g, base, zero_at);
    int outgoing = 32 + 8 * (g->stack_args > 4 ? g->stack_args - 4 : 0);
    int frame = (base + tbytes + outgoing + 15) & ~15;

    StrBuf *o = &g->out;
    sb_printf(o, "\n; fn %s (line %d)\n%s:\n", fn->name, fn->line, sym);
    sb_puts(o, "    push rbp\n    mov rbp, rsp\n");
    sb_printf(o, "    sub rsp, %d\n", frame);
    for (int p = 4096; p < frame; p += 4096) sb_printf(o, "    mov qword [rbp-%d], 0\n", p); /* touch each page in order */
    put_saves(g, o, 0, true);
    if (g->tr_off) { /* the frame, linked in (rax and r11 only: the arguments and r10 are still to be read) */
        int fi = trace_info(g, fn);
        if (g->threads) sb_printf(o, "    %s\n    mov rax, qword [r11+24]\n", err_slot_asm(g->o->target, "r11d", "r11"));
        else sb_puts(o, "    mov rax, qword [rel msrn_top]\n");
        sb_printf(o, "    mov qword [rbp-%d], rax\n    lea rax, [rel FI%d]\n    mov qword [rbp-%d], rax\n    mov qword [rbp-%d], 0\n"
                     "    lea rax, [rbp-%d]\n    %s\n",
                  g->tr_off, fi, g->tr_off - 8, g->tr_off - 16, g->tr_off, g->threads ? "mov qword [r11+24], rax" : "mov qword [rel msrn_top], rax");
    }
    sb_puts(o, sb_cstr(&body));
    sb_free(&body);
    sb_printf(o, "L%d:\n", g->ret_label);
    /* counted locals die with the function (the result is kept); a scope's
       way out comes in past the keeping, its own already released */
    bool keep = has_txt || g->ret_kept;
    if (keep) sb_printf(o, "    mov qword [rbp-%d], rax\n    movsd qword [rbp-%d], xmm0\n", g->save_off, g->save_off - 8);
    sb_printf(o, "L%d:\n", g->ret_y);
    for (int i = 0; i < nh; i++)
        if (!g->homes.items[i].sc) put_release_home(g, o, &g->homes.items[i]);
    if (keep) sb_printf(o, "    mov rax, qword [rbp-%d]\n    movsd xmm0, qword [rbp-%d]\n", g->save_off, g->save_off - 8);
    for (int i = 0; i < fn->params.len; i++) { /* var numbers go back to the caller, failing or not */
        if (!vp[i]) continue;
        Home *h = home_of(g, fn->params.items[i].local);
        sb_printf(o, "    mov r11, qword [rbp-%d]\n", vp[i]);
        if (h->isf) sb_printf(o, "    movsd xmm5, %s\n    movsd qword [r11], xmm5\n", home_op(g, h));
        else sb_printf(o, "    mov rcx, %s\n    mov qword [r11], rcx\n", home_op(g, h));
    }
    if (g->tr_off) { /* unlinked: the caller's again (r10 and r11 only: rax and xmm0 hold the result) */
        sb_printf(o, "    mov r10, qword [rbp-%d]\n", g->tr_off);
        put_top(g, o, "r10");
    }
    put_saves(g, o, 0, false);
    sb_puts(o, "    leave\n    ret\n");
    sb_puts(o, sb_cstr(&g->cold));
    for (int k = 0, end = base; k < g->tt_max; k++) {
        end += g->tsize.items[k];
        sb_printf(o, "TQ%d_%d equ %d\n", g->fn_id, k, end); /* the slot is [rbp-end, rbp-end+size) */
    }
}

/* ------------------------------------------------------------------ */
/* The program                                                         */
/* ------------------------------------------------------------------ */

static const char *RUNTIME_FNS[] = {
    "msrn_start", "msrn_exit", "msrn_raw_alloc", "msrn_raw_free", "msrn_panic", "msrn_put_i64", "msrn_put_f64", "msrn_put_fixed", "msrn_put_bool",
    "msrn_put_str", "msrn_mark", "msrn_pad", "msrn_println", "msrn_pow_i64", "msrn_i64_from_f64",
    "msrn_floordiv_f64", "msrn_mod_f64", "msrn_txt_retain", "msrn_txt_release", "msrn_put_txt", "msrn_finish",
    "msrn_txt_concat", "msrn_txt_append", "msrn_txt_eq", "msrn_txt_cmp", "msrn_txt_len", "msrn_txt_contains",
    "msrn_txt_starts_with", "msrn_txt_ends_with", "msrn_txt_upper", "msrn_txt_lower", "msrn_txt_trim",
    "msrn_txt_replace", "msrn_txt_repeat", "msrn_txt_char_at", "msrn_txt_slice", "msrn_input", "msrn_ord", "msrn_chr", "msrn_assert_fail",
    "msrn_txt_next", "msrn_take", "msrn_list_retain", "msrn_list_release", "msrn_list_reserve", "msrn_list_fill", "msrn_list_push",
    "msrn_list_at", "msrn_list_at_mut", "msrn_list_pop", "msrn_list_insert", "msrn_list_clear", "msrn_list_reverse",
    "msrn_list_sort", "msrn_list_sort_keyed", "msrn_list_slice", "msrn_list_concat", "msrn_list_eq", "msrn_list_contains", "msrn_put_list",
    "msrn_list_sum_i64", "msrn_list_sum_f64", "msrn_val_retain", "msrn_val_release", "msrn_val_eq", "msrn_put_val",
    "msrn_dict_retain", "msrn_dict_release", "msrn_dict_put", "msrn_dict_at", "msrn_dict_at_mut", "msrn_dict_contains",
    "msrn_dict_remove", "msrn_dict_clear", "msrn_dict_list", "msrn_dict_next", "msrn_dict_eq", "msrn_put_dict",
    "msrn_dict_find", "msrn_dict_upsert", "msrn_dict_upsert_t8", "msrn_chan_new", "msrn_chan_send", "msrn_chan_recv", "msrn_chan_close", "msrn_chan_retain", "msrn_chan_release", "msrn_err", "msrn_failing", "msrn_err_take", "msrn_err_clear", "msrn_fail_exit",
    "msrn_tuple_list", "msrn_fn_new", "msrn_fn_retain", "msrn_fn_release", "msrn_err_stash", "msrn_err_unstash", "msrn_box_new", "msrn_put_u64", "msrn_put_f32", "msrn_int_from_i64",
    "msrn_int_from_u64", "msrn_int_from_f64", "msrn_pow_int", "msrn_div_u64", "msrn_u64_to_f64", "msrn_u64_to_f32",
    "msrn_floordiv_f32", "msrn_mod_f32", "msrn_pow_f32", "msrn_list_sum_int", "msrn_list_sum_f32", "msrn_region_begin", "msrn_region_end", "msrn_list_new", "msrn_dict_take_at", "msrn_finish_on",
    "msrn_rbox_new", "msrn_rbox_get", "msrn_rbox_set", "msrn_rbox_free", "msrn_rbox_last","msrn_rbox_take", "msrn_rbox_unshare",
    "msrn_test_is", "msrn_test_missing",
};

static void sd_field(N *g, StrBuf *sd, int off, int ek, const char *name) {
    int s = str_index(g, name, (int)strlen(name));
    if (ek >= EK_STRUCT) sb_printf(sd, "    dq %d, SD%d, S%d, %d\n", off, ek - EK_STRUCT, s, (int)strlen(name));
    else sb_printf(sd, "    dq %d, %d, S%d, %d\n", off, ek, s, (int)strlen(name));
}

/* A last pass over the finished assembly, line by line, against what was
   kept so far:
     jcc A / jmp B / A:   ->  jncc B / A:    (no jump over a jump)
     jmp A / A:           ->  A:
     jmp A / jmp B        ->  jmp A          (the second can't be reached)
     mov r1, r2 / mov r2, r1  ->  mov r1, r2  (also movapd)
   Only exact matches of whole lines, so nothing else can change meaning. */
static const char *inverse_jcc(const char *op) {
    static const char *pairs[][2] = {{"je", "jne"}, {"jne", "je"}, {"jl", "jge"}, {"jge", "jl"}, {"jg", "jle"}, {"jle", "jg"},
                                     {"jb", "jae"}, {"jae", "jb"}, {"ja", "jbe"}, {"jbe", "ja"}, {"jz", "jnz"}, {"jnz", "jz"},
                                     {"js", "jns"}, {"jns", "js"}, {"jc", "jnc"}, {"jnc", "jc"}, {"jp", "jnp"}, {"jnp", "jp"}};
    for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++)
        if (!strcmp(op, pairs[i][0])) return pairs[i][1];
    return NULL;
}
static bool is_gpr64(const char *r) {
    static const char *names[] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcmp(r, names[i])) return true;
    return false;
}

static char *peephole(const char *text) {
    Vec(char *) out = {0};
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xmalloc(n + 1);
        memcpy(line, p, n);
        line[n] = 0;
        p = e ? e + 1 : p + n;
        const char *s = line;
        while (*s == ' ') s++;
        size_t sl = strlen(s);
        bool label = sl > 1 && s[sl - 1] == ':' && !strchr(s, ' ');
        if (label && out.len >= 2) { /* jcc A / jmp B / A: */
            char op[8], a[64], b[64];
            const char *l1 = out.items[out.len - 2], *l2 = out.items[out.len - 1];
            while (*l1 == ' ') l1++;
            while (*l2 == ' ') l2++;
            if (sscanf(l1, "%7s %63s", op, a) == 2 && sscanf(l2, "jmp %63s", b) == 1 && strlen(a) == sl - 1 && !strncmp(a, s, sl - 1) &&
                inverse_jcc(op)) {
                char *nl = xmalloc(strlen(b) + 16);
                sprintf(nl, "    %s %s", inverse_jcc(op), b);
                free(out.items[out.len - 2]);
                free(out.items[out.len - 1]);
                out.len -= 2;
                vec_push(&out, nl);
            }
        }
        if (label && out.len >= 1) { /* jmp A / A: */
            const char *l = out.items[out.len - 1];
            while (*l == ' ') l++;
            if (!strncmp(l, "jmp ", 4) && strlen(l + 4) == sl - 1 && !strncmp(l + 4, s, sl - 1)) {
                free(out.items[--out.len]);
            }
        }
        if (out.len >= 1 && !label) {
            const char *l = out.items[out.len - 1];
            while (*l == ' ') l++;
            if (!strncmp(s, "jmp ", 4) && !strncmp(l, "jmp ", 4)) { /* unreachable */
                free(line);
                continue;
            }
            char op1[8], r1[16], r2[16], op2[8], r3[16], r4[16];
            if (sscanf(l, "%7s %15[^,], %15s", op1, r1, r2) == 3 && sscanf(s, "%7s %15[^,], %15s", op2, r3, r4) == 3 &&
                (!strcmp(op1, "mov") || !strcmp(op1, "movapd")) && !strcmp(op1, op2) && !strchr(r1, '[') && !strchr(r2, '[') &&
                !strcmp(r1, r4) && !strcmp(r2, r3) && strlen(s) == strlen(op2) + 1 + strlen(r3) + 2 + strlen(r4)) {
                free(line);
                continue;
            }
            /* mov [slot], reg / mov reg2, [slot]: the second reads the register
               (the store stays: the slot may be read again later) */
            char m1[64], v1[16], d2[16], m2[64], tail[4];
            bool f1 = !strncmp(l, "movsd", 5), f2 = !strncmp(s, "movsd", 5);
            if (f1 == f2 && sscanf(l, f1 ? "movsd qword %63[^,], %15s%3s" : "mov qword %63[^,], %15s%3s", m1, v1, tail) == 2 &&
                sscanf(s, f2 ? "movsd %15[^,], qword %63s%3s" : "mov %15[^,], qword %63s%3s", d2, m2, tail) == 2 && !strcmp(m1, m2) &&
                m1[0] == '[' && !strchr(d2, '[') &&
                (f1 ? !strncmp(v1, "xmm", 3) && !strncmp(d2, "xmm", 3) : is_gpr64(v1) && is_gpr64(d2))) {
                free(line);
                if (!strcmp(v1, d2)) continue; /* already there */
                line = xmalloc(48);
                sprintf(line, f1 ? "    movapd %s, %s" : "    mov %s, %s", d2, v1);
                vec_push(&out, line);
                continue;
            }
        }
        vec_push(&out, line);
    }
    StrBuf sb = {0};
    for (int i = 0; i < out.len; i++) {
        sb_puts(&sb, out.items[i]);
        sb_putc(&sb, '\n');
        free(out.items[i]);
    }
    vec_free(&out);
    return sb.data ? sb.data : xmalloc(1);
}

char *codegen_native(Module *m, Arena *arena, const NativeOptions *opts, char **why) {
    N g0 = {0};
    N *g = &g0;
    g->arena = arena;
    g->o = opts;
    *why = NULL;
    for (int i = 0; i < sts.len; i++) {
        free(sts.items[i].off);
        for (int v = 0; sts.items[i].voff && v < sts.items[i].nv; v++) free(sts.items[i].voff[v]);
        free(sts.items[i].voff);
    }
    sts.len = 0;
    rbz_size = 0;

    if (m->main && m->main->ret && m->main->ret->kind != TY_VOID && !is_int(m->main->ret) && !can_fail(m->main)) {
        g->fn = m->main;
        unsupported(g, m->main->line, "main returning %s", m->main->ret->name);
    }
    if (!getenv("MESSER_NO_HOIST")) hoist_module(m, arena); /* loops: unroll tiny ones, hoist and share values */
    own_module(m); /* which parameters functions keep (passed owned) */
    g->threads = m->uses_threads;
    const char *main_sym = m->main && !m->tests.len ? fn_symbol(g, m->main) : NULL;
    const char **test_syms = arena_alloc(arena, sizeof(char *) * (size_t)(m->tests.len + 1)); /* messer test */
    for (int i = 0; i < m->tests.len; i++) test_syms[i] = fn_symbol(g, m->tests.items[i]);
    for (int i = 0; i < g->fns.len && !g->why; i++) gen_function(g, g->fns.items[i], fn_symbol(g, g->fns.items[i]));

    if (g->why) {
        *why = g->why;
        sb_free(&g->shim);
        vec_free(&g->shimmed);
        sb_free(&g->out);
        sb_free(&g->body);
        sb_free(&g->cold);
        vec_free(&g->fns);
        vec_free(&g->externs);
    vec_free(&g->wbs);
    vec_free(&g->vls);
    for (int k = 0; k < g->rls.len; k++) vec_free(&g->rls.items[k]->keys);
    vec_free(&g->rls);
    vec_free(&g->loop_rg);
    vec_free(&g->loop_tt);
    vec_free(&quiets);
        vec_free(&g->floats);
        vec_free(&g->strs);
        vec_free(&g->homes);
        vec_free(&g->brk);
        vec_free(&g->cont);
        return NULL;
    }

    int src = str_index(g, opts->source_name, (int)strlen(opts->source_name));
    StrBuf a = {0};
    NativeTarget tg = opts->target;
    sb_printf(&a, "; generated by messer (native backend, %s)\ndefault rel\nbits 64\n%%use smartalign\nalignmode p6\n\n",
              tg == NT_WINDOWS ? "Windows x64" : tg == NT_LINUX ? "Linux x86-64" : "macOS x86-64");
    if (g->threads)
        sb_printf(&a, "; messer: threads (link the threaded runtime)\nextern %s\nextern msr_mt\nextern msrn_task_retain\nextern msrn_task_release\n",
                  tg == NT_LINUX ? "msrn_eb_off" : "msrn_tls_slot");
    for (size_t i = 0; i < sizeof RUNTIME_FNS / sizeof *RUNTIME_FNS; i++) {
        if (g->threads && (!strcmp(RUNTIME_FNS[i], "msrn_err") || !strcmp(RUNTIME_FNS[i], "msrn_failing"))) continue; /* per thread: no symbols */
        sb_printf(&a, "extern %s\n", RUNTIME_FNS[i]);
    }
    for (int i = 0; i < g->externs.len; i++) sb_printf(&a, "extern %s\n", g->externs.items[i]);
    if (g->nfi && !g->threads) sb_puts(&a, "extern msrn_top\n");
    sb_puts(&a, "global main\n\nsection .text\n\n");
    sb_puts(&a, "main:\n    push rbp\n    mov rbp, rsp\n    sub rsp, 32\n");
    if (tg != NT_WINDOWS) sb_puts(&a, "    mov ecx, edi\n    mov rdx, rsi\n"); /* argc and argv arrive the System V way */
    sb_printf(&a, "    lea r8, [rel S%d]\n    call msrn_start\n", src);
    for (int i = 0; i < m->tests.len; i++) { /* messer test: the test named by argv[1] */
        FnDecl *t = m->tests.items[i];
        sb_printf(&a, "    lea rcx, [rel S%d]\n    call msrn_test_is\n    test eax, eax\n    jz .t%d\n    call %s\n",
                  str_index(g, t->name, (int)strlen(t->name)), i, test_syms[i]);
        if (can_fail(t)) {
            if (g->threads) sb_printf(&a, "    %s\n    cmp byte [r11], 0\n", err_slot_asm(tg, "r11d", "r11"));
            else sb_puts(&a, "    cmp byte [rel msrn_failing], 0\n");
            sb_printf(&a, "    je .tdone\n    call msrn_fail_exit\n");
        }
        sb_printf(&a, "    jmp .tdone\n.t%d:\n", i);
    }
    if (m->tests.len) sb_puts(&a, "    call msrn_test_missing\n.tdone:\n");
    if (main_sym) sb_printf(&a, "    call %s\n", main_sym);
    if (main_sym && can_fail(m->main)) { /* main() -> !: an error that got out ends the program */
        if (g->threads)
            sb_printf(&a, "    %s\n    cmp byte [r11], 0\n    je .ok\n    call msrn_fail_exit\n.ok:\n", err_slot_asm(tg, "r11d", "r11"));
        else
            sb_puts(&a, "    cmp byte [rel msrn_failing], 0\n    je .ok\n    call msrn_fail_exit\n.ok:\n");
    }
    if (main_sym && is_int(m->main->ret)) sb_puts(&a, "    mov rcx, rax\n");
    else sb_puts(&a, "    xor ecx, ecx\n");
    sb_puts(&a, "    call msrn_exit\n    leave\n    ret\n");
    sb_puts(&a, sb_cstr(&g->out));
    sb_puts(&a, sb_cstr(&g->spawns)); /* what spawned threads run */
    sb_free(&g->spawns);

    /* A function with kept parameters (own.c) used as a value: callers
       through the value lend those arguments, so its static closure runs a
       thunk that takes a reference of its own to each, then goes on to the
       function with every argument register and stack slot as they were. */
    for (int i = 0; i < g->fvs.len; i++) {
        FnDecl *fn = g->fns.items[g->fvs.items[i]];
        if (!has_sink(fn)) continue;
        int shift = mkind(ret_of(fn)) ? 1 : 0;
        sb_printf(&a, "\nFT%d:\n    push rbp\n    mov rbp, rsp\n    sub rsp, 112\n", g->fvs.items[i]);
        sb_puts(&a, "    mov qword [rbp-8], rcx\n    mov qword [rbp-16], rdx\n    mov qword [rbp-24], r8\n    mov qword [rbp-32], r9\n"
                    "    mov qword [rbp-40], r10\n    movsd qword [rbp-48], xmm0\n    movsd qword [rbp-56], xmm1\n"
                    "    movsd qword [rbp-64], xmm2\n    movsd qword [rbp-72], xmm3\n");
        for (int k = 0; k < fn->params.len; k++) {
            Local *p = fn->params.items[k].local;
            if (!p || !p->sink) continue;
            int pos = k + shift, mk = mkind(p->type);
            if (pos < 4) sb_printf(&a, "    mov rcx, qword [rbp-%d]\n", 8 * (pos + 1));
            else sb_printf(&a, "    mov rcx, qword [rbp+%d]\n", 16 + 8 * pos);
            if (mk == MK_LIST || mk == MK_TXT) {
                if (mk == MK_TXT)
                    sb_printf(&a, "    mov eax, dword [rcx+12]\n    test eax, eax\n    jz .k%d\n    neg rax\n    add rax, qword [rcx]\n", k);
                else
                    sb_printf(&a, "    mov rax, qword [rcx]\n    test rax, rax\n    jz .k%d\n", k);
                txt_inc(&a, g->threads, k);
                sb_printf(&a, ".k%d:\n", k);
            } else if (mk >= MK_STRUCT) {
                sb_printf(&a, "    call SR%d\n", mk - MK_STRUCT);
            } else {
                sb_printf(&a, "    call %s\n", mk == MK_DICT ? "msrn_dict_retain" : "msrn_fn_retain");
            }
        }
        sb_puts(&a, "    mov rcx, qword [rbp-8]\n    mov rdx, qword [rbp-16]\n    mov r8, qword [rbp-24]\n    mov r9, qword [rbp-32]\n"
                    "    mov r10, qword [rbp-40]\n    movsd xmm0, qword [rbp-48]\n    movsd xmm1, qword [rbp-56]\n"
                    "    movsd xmm2, qword [rbp-64]\n    movsd xmm3, qword [rbp-72]\n    leave\n");
        sb_printf(&a, "    jmp %s\n", fn_symbol(g, fn));
    }

    /* boxed fields' types registered first: their stubs free a box's value
       (no new registry entries while the stubs below are written) */
    for (int i = 0; i < sts.len; i++) {
        if (sts.items[i].state != 1) continue;
        if (sts.items[i].form == FORM_STRUCT) {
            StructDecl *sd = sts.items[i].t->decl;
            for (int f = 0; f < sd->fields.len; f++)
                if (sd->fields.items[f].boxed) struct_id(sd->fields.items[f].type);
        } else if (sts.items[i].form == FORM_ENUM) {
            EnumDecl *ed = sts.items[i].t->enum_decl;
            for (int v = 0; v < ed->variants.len; v++)
                for (int f = 0; f < ed->variants.items[v].fields.len; f++)
                    if (ed->variants.items[v].fields.items[f].boxed) struct_id(ed->variants.items[v].fields.items[f].type);
        }
    }
    /* per struct: stubs that retain / release one (rcx = its address) */
    for (int i = 0; i < sts.len; i++) {
        SInfo *si = &sts.items[i];
        if (si->state != 1 || !si->managed) continue;
        /* the type's own code (no descriptor walk): each counted field
           retained / released in turn, a txt's or list's inline; an enum's
           fields only for the variant it holds, an optional's only when it
           has a value */
        int nrc = 0, off = 0, ek = 0; /* a struct or tuple with one counted field: that field's own code, no frame */
        if (si->form == FORM_STRUCT || si->form == FORM_TUPLE) {
            int nf = si->form == FORM_STRUCT ? ((StructDecl *)si->t->decl)->fields.len : si->t->nelems;
            for (int f = 0; f < nf; f++) {
                int k = si->form == FORM_STRUCT ? field_ek(&((StructDecl *)si->t->decl)->fields.items[f]) : elem_kind(si->t->elems[f]);
                if (ek_rc(k)) {
                    nrc++;
                    off = si->off[f];
                    ek = k;
                }
            }
        }
        if (nrc == 1 && ek == EK_LIST) {
            sb_printf(&a, "\nSR%d:\n    mov rax, qword [rcx+%d]\n    test rax, rax\n    jz .n\n", i, off);
            txt_inc(&a, g->threads, 0);
            sb_puts(&a, ".n:\n    ret\n");
            sb_printf(&a, "SX%d:\n    mov rax, qword [rcx+%d]\n    test rax, rax\n    jz .n\n    cmp qword [rax], 1\n    je .last\n", i, off);
            txt_dec(&a, g->threads, 0, ".last", -1);
            sb_printf(&a, ".n:\n    ret\n.last:\n    add rcx, %d\n    jmp msrn_list_release\n", off);
        } else if (nrc == 1 && ek < EK_STRUCT && ek != EK_FN && ek != EK_BOX && ek != EK_RBOX) {
            int mk = ek_mk(ek);
            const char *rn = mk == MK_DICT ? "msrn_dict_retain" : (mk == MK_FN || mk == MK_BOX) ? "msrn_fn_retain" : mk == MK_TASK ? "msrn_task_retain"
                             : mk == MK_CHAN ? "msrn_chan_retain" : "msrn_txt_retain";
            sb_printf(&a, "\nSR%d:\n    add rcx, %d\n    jmp %s\n", i, off, rn);
            sb_printf(&a, "SX%d:\n    add rcx, %d\n    jmp %s\n", i, off, release_name(g, mk));
        } else {
            stub_rc(g, &a, i, true);
            stub_rc(g, &a, i, false);
        }
    }

    /* descriptors for the runtime: size, form, field count, whether it
       holds references, name; then per field its offset, kind, name. An
       enum's "fields" are its variants, each pointing at a descriptor of its
       own (form FORM_VARIANT, named Enum.Variant); an optional's one field is
       the value at 8. */
    StrBuf sd = {0};
    for (int i = 0; i < sts.len; i++) {
        SInfo *si = &sts.items[i];
        if (si->state != 1) continue;
        if (si->form == FORM_OPT) {
            sb_printf(&sd, "SD%d: dq %d, %d, 1, %d, S%d, 0\n", i, si->size, FORM_OPT, si->managed ? 1 : 0, str_index(g, "", 0));
            sd_field(g, &sd, 8, elem_kind(si->t->elem), "");
            continue;
        }
        if (si->form == FORM_TUPLE) {
            sb_printf(&sd, "SD%d: dq %d, %d, %d, %d, S%d, 0\n", i, si->size, FORM_TUPLE, si->t->nelems, si->managed ? 1 : 0,
                      str_index(g, "", 0));
            for (int f = 0; f < si->t->nelems; f++) sd_field(g, &sd, si->off[f], elem_kind(si->t->elems[f]), "");
            continue;
        }
        if (si->form == FORM_ENUM) {
            EnumDecl *ed = si->t->enum_decl;
            sb_printf(&sd, "SD%d: dq %d, %d, %d, %d, S%d, %d\n", i, si->size, FORM_ENUM, si->nv, si->managed ? 1 : 0,
                      str_index(g, ed->name, (int)strlen(ed->name)), (int)strlen(ed->name));
            for (int v = 0; v < si->nv; v++) {
                const char *vn = ed->variants.items[v].name;
                sb_printf(&sd, "    dq 0, SD%d_%d, S%d, %d\n", i, v, str_index(g, vn, (int)strlen(vn)), (int)strlen(vn));
            }
            for (int v = 0; v < si->nv; v++) {
                FieldList *fl = &ed->variants.items[v].fields;
                const char *full = F(g, "%s.%s", ed->name, ed->variants.items[v].name);
                bool managed = false;
                for (int f = 0; f < fl->len; f++) managed |= ek_rc(field_ek(&fl->items[f]));
                sb_printf(&sd, "SD%d_%d: dq %d, %d, %d, %d, S%d, %d\n", i, v, si->size, FORM_VARIANT, fl->len, managed ? 1 : 0,
                          str_index(g, full, (int)strlen(full)), (int)strlen(full));
                for (int f = 0; f < fl->len; f++)
                    sd_field(g, &sd, si->voff[v][f], field_ek(&fl->items[f]), fl->items[f].name);
            }
            continue;
        }
        StructDecl *d = si->t->decl;
        int nm = str_index(g, d->name, (int)strlen(d->name));
        sb_printf(&sd, "SD%d: dq %d, %d, %d, %d, S%d, %d\n", i, si->size, FORM_STRUCT, d->fields.len, si->managed ? 1 : 0, nm,
                  (int)strlen(d->name));
        for (int f = 0; f < d->fields.len; f++) sd_field(g, &sd, si->off[f], field_ek(&d->fields.items[f]), d->fields.items[f].name);
    }

    /* constants, and tables of addresses (txt literals, descriptors, vtables,
       closures): read-only once loaded. Linux: .data.rel.ro, which the loader
       fixes up for the program's address and then makes read-only; macOS
       keeps addresses out of its read-only segment, so .data. */
    sb_puts(&a, tg == NT_WINDOWS ? "\nsection .rdata rdata align=16\n"
                : tg == NT_LINUX ? "\nsection .data.rel.ro progbits alloc noexec write align=16\n"
                                 : "\nsection .data align=16\n");
    sb_puts(&a, "NEGMASK: dq 0x8000000000000000, 0\nABSMASK: dq 0x7fffffffffffffff, 0\n");
    sb_puts(&a, "NEG2: dq 0x8000000000000000, 0x8000000000000000\n");
    for (int i = 0; i < g->vcs.len; i++) sb_printf(&a, "VC%d: dq 0x%016llx, 0x%016llx\n", i, (unsigned long long)g->vcs.items[i], (unsigned long long)g->vcs.items[i]);
    for (int i = 0; i + 1 < g->vps.len; i += 2) sb_printf(&a, "VP%d: dq 0x%016llx, 0x%016llx\n", i / 2, (unsigned long long)g->vps.items[i], (unsigned long long)g->vps.items[i + 1]);
    for (int i = 0; i < g->floats.len; i++) sb_printf(&a, "F%d: dq 0x%016llx\n", i, (unsigned long long)g->floats.items[i]);
    for (int i = 0; i < g->tslits.len; i++) { /* txt literals: {ptr, len, buf = NULL} */
        int k = g->tslits.items[i];
        sb_printf(&a, "TS%d: dq S%d\n    dd %d, 0\n", k, k, g->strs.items[k].n);
    }
    for (int i = 0; i < g->strs.len; i++) {
        sb_printf(&a, "S%d: db ", i);
        for (int k = 0; k < g->strs.items[i].n; k++) sb_printf(&a, "%d,", (unsigned char)g->strs.items[i].s[k]);
        sb_puts(&a, "0\n");
    }
    if (sd.len || g->fvs.len || g->vts.len || rbz_size || g->fis.len) { /* last: the masks above must stay 16-byte aligned for SSE */
        sb_puts(&a, "align 8\n");
        sb_puts(&a, sb_cstr(&g->fis)); /* stack traces: each function's name and file */
        if (rbz_size) sb_printf(&a, "RBZ: times %d db 0\n", rbz_size); /* none, for a match name of an empty boxed field */
        sb_puts(&a, sb_cstr(&sd));
        sb_puts(&a, sb_cstr(&g->vts)); /* vtables: method addresses */
        for (int i = 0; i < g->fvs.len; i++) /* static closures: never counted */
            sb_printf(&a, "FV%d: dq -1, 0, %s\n", g->fvs.items[i],
                      has_sink(g->fns.items[g->fvs.items[i]]) ? F(g, "FT%d", g->fvs.items[i]) : fn_symbol(g, g->fns.items[g->fvs.items[i]]));
    }
    sb_free(&sd);
    sb_free(&g->fis);
    if (g->kls.len) { /* written to: their counts change */
        sb_puts(&a, tg == NT_WINDOWS ? "\nsection .data data align=8\n" : "\nsection .data\nalign 8\n");
        sb_puts(&a, sb_cstr(&g->kls));
    }
    sb_free(&g->kls);
    if (g->shim.len) { /* the C wrappers (comments to NASM) */
        sb_puts(&a, "\n" NATIVE_C_SHIM "#include <stdint.h>\n");
        sb_puts(&a, sb_cstr(&g->shim));
    }
    sb_free(&g->shim);
    vec_free(&g->shimmed);

    sb_free(&g->out);
    sb_free(&g->body);
    sb_free(&g->cold);
    vec_free(&g->fns);
    vec_free(&g->externs);
    vec_free(&g->wbs);
    vec_free(&g->vls);
    for (int k = 0; k < g->rls.len; k++) vec_free(&g->rls.items[k]->keys);
    vec_free(&g->rls);
    vec_free(&g->loop_rg);
    vec_free(&g->loop_tt);
    vec_free(&quiets);
    vec_free(&g->floats);
    vec_free(&g->strs);
    vec_free(&g->homes);
    vec_free(&g->brk);
    vec_free(&g->cont);
    vec_free(&g->tlive);
    vec_free(&g->tuse);
    vec_free(&g->sentry);
    vec_free(&g->tkind);
    vec_free(&g->tslits);
    vec_free(&g->except_live);
    vec_free(&g->lams);
    vec_free(&g->fvs);
    vec_free(&g->defers);
    vec_free(&g->loop_defers);
    vec_free(&g->vt_keys);
    sb_free(&g->vts);
    char *out = peephole(a.data);
    free(a.data);
    return out;
}
