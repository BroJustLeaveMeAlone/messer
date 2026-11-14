/*
 * The native backend (phase 6): a checked module -> NASM x86-64 assembly for
 * the Windows x64 calling convention. NASM assembles it; the result is linked
 * with the runtime (runtime/native_rt.c, prebuilt when the compiler is built).
 *
 * This first slice covers the scalar core of the language: int, float and
 * bool values, functions (including recursion and extern C math functions),
 * if / while / for over ranges, break / continue / return, constants, unsafe
 * blocks, and print with interpolation and format specs. Anything else stops
 * the build with a clear message instead of producing wrong code.
 *
 * Code shape (no optimizer, so the generator itself avoids waste):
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
#include <string.h>

#include "check.h"
#include "native.h"

#define N_IREGS 7
#define N_FREGS 10
static const char *IREG[N_IREGS] = {"rbx", "rsi", "rdi", "r12", "r13", "r14", "r15"};
static const char *ARG_I[4] = {"rcx", "rdx", "r8", "r9"};

typedef struct {
    const void *key; /* a Local, or a hidden value (a for loop's end and step) */
    bool isf;
    double weight;
    int reg; /* -1: a stack slot */
    int off; /* the slot: [rbp - off] */
} Home;

typedef struct {
    const char *s;
    int n;
} Bytes;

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
    Vec(uint64_t) floats;
    Vec(Bytes) strs;

    /* the current function */
    FnDecl *fn;
    Vec(Home) homes;
    int locals_top; /* bytes below rbp for saved registers and local slots */
    int tmp, tmp_max;
    int stack_args;
    bool unsafe;
    Vec(int) brk;
    Vec(int) cont;
    int ret_label;
    double weight;
    int iscratch, fscratch; /* temporaries held in r10-r11 / xmm2-xmm4 */
} N;

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

static void emit(N *g, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_puts(&g->body, "    ");
    sb_vprintf(&g->body, fmt, ap);
    va_end(ap);
    sb_putc(&g->body, '\n');
}

static int new_label(N *g) { return ++g->label; }
static void put_label(N *g, int l) { sb_printf(&g->body, "L%d:\n", l); }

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

static bool is_int(const Type *t) { return t && t->kind == TY_INT && t->bits == 64 && t->is_signed; }
static bool is_flt(const Type *t) { return t && t->kind == TY_FLOAT && t->bits == 64; }
static bool is_bool(const Type *t) { return t && t->kind == TY_BOOL; }
static bool is_intlike(const Type *t) { return is_int(t) || is_bool(t); }
static bool is_scalar(const Type *t) { return is_int(t) || is_flt(t) || is_bool(t); }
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
    return true;
}

static bool fits32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

/* ------------------------------------------------------------------ */
/* Where values live                                                   */
/* ------------------------------------------------------------------ */

static Home *home_of(N *g, const void *key) {
    for (int i = 0; i < g->homes.len; i++)
        if (g->homes.items[i].key == key) return &g->homes.items[i];
    return NULL;
}

static void add_home(N *g, const void *key, Type *t) {
    if (!is_scalar(t) || home_of(g, key)) return;
    Home h = {key, is_flt(t), 0, -1, 0};
    vec_push(&g->homes, h);
}

static void use(N *g, const void *key, double times) {
    Home *h = home_of(g, key);
    if (h) h->weight += g->weight * times;
}

static const char *home_op(N *g, Home *h) {
    if (h->reg >= 0) return h->isf ? F(g, "xmm%d", 6 + h->reg) : IREG[h->reg];
    return F(g, "qword [rbp-%d]", h->off);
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
    return NULL;
}

/* A panic stub at the end of the function; returns its label. */
static int panic_label(N *g, const char *msg, int line) {
    int l = new_label(g);
    int s = str_index(g, msg, (int)strlen(msg));
    sb_printf(&g->cold, "L%d:\n    lea rcx, [rel S%d]\n    mov edx, %d\n    call msrn_panic\n", l, s, line);
    return l;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static void gen_int(N *g, Expr *e);
static void gen_flt(N *g, Expr *e);
static void cond_jump(N *g, Expr *e, int label, bool when);
static void gen_call(N *g, Expr *e);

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
    if (e->type && !is_scalar(e->type) && e->type->kind != TY_VOID && e->type->kind != TY_ERROR)
        unsupported(g, e->line, "values of type %s", e->type->name);
    else
        unsupported(g, e->line, "%s", expr_what(e));
}

/* Can evaluating e call a function (which changes rcx-r11 and xmm0-xmm5)?
   If not, a temporary can wait in a scratch register instead of memory. */
static bool calls(Expr *e) {
    if (!e) return false;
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
        if (e->as.call.kind == CALL_CONVERT)
            inline_call = !(is_int(e->as.call.conv) && e->as.call.args.len && is_flt(e->as.call.args.items[0].value->type));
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
    default: return false;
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
        if (is_cmp(op)) {
            Type *ot = e->as.binary.operand_type;
            if (is_intlike(ot)) {
                cmp_int(g, l, r);
                emit(g, "j%s L%d", cc_of(op, when), label);
            } else if (is_flt(ot)) {
                cmp_flt_jump(g, op, l, r, label, when);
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

static void int_div(N *g, Expr *e) {
    TokenKind op = e->as.binary.op;
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    bool mod = op == TOK_PERCENT;
    int64_t c;
    bool positive = lit_int(r, &c) && c > 0; /* no zero / -1 / sign checks needed */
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

static void gen_int_binary(N *g, Expr *e) {
    TokenKind op = e->as.binary.op;
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    Type *ot = e->as.binary.operand_type;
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
        emit(g, "set%s al", cc_of(op, true));
        emit(g, "movzx eax, al");
        return;
    }
    if (!is_int(ot)) {
        unsupported(g, e->line, "this operator on %s values", ot ? ot->name : "these");
        return;
    }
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
        if ((op == TOK_PLUS || op == TOK_MINUS) && checks(g))
            emit(g, "jo L%d", panic_label(g, op == TOK_PLUS ? "integer overflow in +" : "integer overflow in -", e->line));
        return;
    }
    case TOK_STAR: {
        const char *rop = iop(g, r, true);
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
        if (checks(g)) emit(g, "jo L%d", panic_label(g, "integer overflow in *", e->line));
        return;
    }
    case TOK_SLASHSLASH:
    case TOK_PERCENT: int_div(g, e); return;
    case TOK_SHL:
    case TOK_SHR: {
        const char *ins = op == TOK_SHL ? "shl" : "sar";
        int64_t c;
        if (!is_int(r->type)) {
            unsupported(g, r->line, "shifting by a %s", r->type->name);
            return;
        }
        if (lit_int(r, &c) && c >= 0 && c < 64) {
            gen_int(g, l);
            emit(g, "%s rax, %lld", ins, (long long)c);
            return;
        }
        load2(g, l, r);
        emit(g, "cmp rcx, 63");
        emit(g, "ja L%d", panic_label(g, "shift amount out of range", e->line));
        emit(g, "%s rax, cl", ins);
        return;
    }
    case TOK_STARSTAR:
        load2(g, l, r);
        emit(g, "mov rdx, rcx");
        emit(g, "mov rcx, rax");
        emit(g, "mov r8d, %d", e->line);
        emit(g, "call msrn_pow_i64");
        return;
    default: unsupported(g, e->line, "this operator"); return;
    }
}

static void gen_int(N *g, Expr *e) {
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
    switch (e->kind) {
    case EX_UNARY: {
        Expr *x = e->as.unary.operand;
        gen_int(g, x);
        switch (e->as.unary.op) {
        case TOK_MINUS:
            emit(g, "neg rax");
            if (checks(g)) emit(g, "jo L%d", panic_label(g, "integer overflow in -", e->line));
            break;
        case TOK_NOT: emit(g, "xor eax, 1"); break;
        case TOK_TILDE: emit(g, "not rax"); break;
        default: break;
        }
        return;
    }
    case EX_BINARY: gen_int_binary(g, e); return;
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
    case EX_CALL: gen_call(g, e); return;
    default: unsupported_expr(g, e); return;
    }
}

static void gen_flt(N *g, Expr *e) {
    if (g->why) return;
    if (is_intlike(e->type)) { /* an int where a float is needed: convert */
        int64_t v;
        if (lit_int(e, &v)) {
            emit(g, "movsd xmm0, %s", fconst(g, (double)v));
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
    switch (e->kind) {
    case EX_UNARY:
        gen_flt(g, e->as.unary.operand);
        if (e->as.unary.op == TOK_MINUS) emit(g, "xorpd xmm0, [rel NEGMASK]");
        return;
    case EX_BINARY: {
        TokenKind op2 = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        Type *ot = e->as.binary.operand_type;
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
            } else {
                load2_flt(g, l, r);
                emit(g, "%s xmm0, xmm1", ins);
            }
            return;
        }
        case TOK_SLASHSLASH:
            load2_flt(g, l, r);
            emit(g, "call msrn_floordiv_f64");
            return;
        case TOK_PERCENT:
            load2_flt(g, l, r);
            emit(g, "call msrn_mod_f64");
            return;
        case TOK_STARSTAR:
            load2_flt(g, l, r);
            need_extern(g, "pow");
            emit(g, "call $pow");
            return;
        default: unsupported(g, e->line, "this operator on floats"); return;
        }
    }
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
    case EX_CALL: gen_call(g, e); return;
    default: unsupported_expr(g, e); return;
    }
}

/* Evaluate e as a value of type t (into rax or xmm0). */
static void gen_as(N *g, Expr *e, Type *t) {
    if (is_flt(t)) gen_flt(g, e);
    else gen_int(g, e);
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

/* Arguments in the Windows x64 convention: the first four in rcx, rdx, r8,
   r9 or xmm0-xmm3 (by position), the rest on the stack above the 32-byte
   shadow space. Arguments that aren't literals or locals are computed first
   into stack slots, so later arguments can't disturb them. */
static void pass_args(N *g, Expr **args, Type **types, int n) {
    const char **src = arena_alloc(g->arena, sizeof(char *) * (size_t)(n + 1));
    int pushed = 0;
    for (int i = 0; i < n && !g->why; i++) {
        bool f = is_flt(types[i]);
        src[i] = f ? (is_flt(args[i]->type) ? fop(g, args[i]) : NULL) : iop(g, args[i], false);
        if (!src[i]) {
            gen_as(g, args[i], types[i]);
            int t = push_tmp(g);
            pushed++;
            src[i] = tmp_op(g, t);
            emit(g, f ? "movsd %s, xmm0" : "mov %s, rax", src[i]);
        }
    }
    if (n > g->stack_args) g->stack_args = n;
    for (int i = 4; i < n; i++) {
        if (is_flt(types[i])) {
            emit(g, "movsd xmm5, %s", src[i]);
            emit(g, "movsd qword [rsp+%d], xmm5", 8 * i);
        } else {
            emit(g, "mov rax, %s", src[i]);
            emit(g, "mov qword [rsp+%d], rax", 8 * i);
        }
    }
    for (int i = 0; i < n && i < 4; i++) {
        if (is_flt(types[i])) emit(g, "movsd xmm%d, %s", i, src[i]);
        else emit(g, "mov %s, %s", ARG_I[i], src[i]);
    }
    g->tmp -= pushed;
}

static void gen_fn_call(N *g, Expr *e) {
    FnDecl *fn = e->as.call.fn;
    int n = e->as.call.args.len;
    if (!fn) {
        unsupported(g, e->line, "calling %s", call_name(e));
        return;
    }
    Expr **args = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
    Type **types = arena_alloc(g->arena, sizeof(Type *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        Param *p = &fn->params.items[i];
        args[i] = e->as.call.args.items[i].value;
        types[i] = p->local ? p->local->type : args[i]->type;
        if (!is_scalar(types[i]) || p->is_var) {
            unsupported(g, args[i]->line, p->is_var ? "var parameters" : "passing %s values", types[i]->name);
            return;
        }
    }
    if (fn->ret->kind != TY_VOID && !is_scalar(fn->ret)) {
        unsupported(g, e->line, "functions that return %s", fn->ret->name);
        return;
    }
    if (fn->is_extern) {
        const char *c = fn->c_name;
        if (!strcmp(c, "sqrt") && n == 1) { /* one instruction, same result as the C function */
            gen_flt(g, args[0]);
            emit(g, "sqrtsd xmm0, xmm0");
            return;
        }
        if (!strcmp(c, "isnan") && n == 1) {
            gen_flt(g, args[0]);
            emit(g, "ucomisd xmm0, xmm0");
            emit(g, "setp al");
            emit(g, "movzx eax, al");
            return;
        }
        if (!strcmp(c, "isinf") && n == 1) {
            gen_flt(g, args[0]);
            emit(g, "andpd xmm0, [rel ABSMASK]");
            emit(g, "ucomisd xmm0, %s", fconst(g, __builtin_inf()));
            emit(g, "sete al");
            emit(g, "setnp cl");
            emit(g, "and al, cl");
            emit(g, "movzx eax, al");
            return;
        }
        if (!strncmp(c, "msr_", 4)) {
            unsupported(g, e->line, "the library function %s", fn->name);
            return;
        }
        pass_args(g, args, types, n);
        need_extern(g, c);
        emit(g, "call $%s", c);
        if (is_bool(fn->ret)) emit(g, "movzx eax, al");
        return;
    }
    const char *sym = fn_symbol(g, fn);
    pass_args(g, args, types, n);
    emit(g, "call %s", sym);
}

typedef struct {
    int kind; /* 0 text, 1 value */
    const char *bytes;
    int len;
    Expr *e;
    const char *src;
    const char *spec;
} Piece;

/* print(a, b, "x {y:.2}"): every value is computed first (a call inside
   could print too), then written to the runtime's line buffer in order. */
static void gen_print(N *g, Expr *e) {
    Vec(Piece) ps = {0};
    int pushed = 0;
    for (int i = 0; i < e->as.call.args.len; i++) {
        Expr *a = e->as.call.args.items[i].value;
        if (i) {
            Piece sp = {0, " ", 1, NULL, NULL, NULL};
            vec_push(&ps, sp);
        }
        int nparts = a->kind == EX_INTERP ? a->as.interp.parts.len : 1;
        for (int k = 0; k < nparts; k++) {
            Expr *x = a;
            const char *spec = NULL;
            if (a->kind == EX_INTERP) {
                InterpPart *ip = &a->as.interp.parts.items[k];
                if (ip->text) {
                    Piece t = {0, ip->text, ip->len, NULL, NULL, NULL};
                    vec_push(&ps, t);
                    continue;
                }
                x = ip->expr;
                spec = ip->spec;
            }
            if (x->kind == EX_STRING) {
                Piece t = {0, x->as.str.bytes, x->as.str.len, NULL, NULL, NULL};
                vec_push(&ps, t);
                continue;
            }
            if (!is_scalar(x->type)) {
                unsupported(g, x->line, "printing %s values", x->type->name);
                vec_free(&ps);
                return;
            }
            const char *src = is_flt(x->type) ? fop(g, x) : iop(g, x, false);
            if (!src) {
                gen_as(g, x, x->type);
                int t = push_tmp(g);
                pushed++;
                src = tmp_op(g, t);
                emit(g, is_flt(x->type) ? "movsd %s, xmm0" : "mov %s, rax", src);
            }
            Piece v = {1, NULL, 0, x, src, spec};
            vec_push(&ps, v);
        }
    }
    for (int i = 0; i < ps.len; i++) {
        Piece *p = &ps.items[i];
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
            pushed++;
            start = tmp_op(g, t);
            emit(g, "mov %s, rax", start);
        }
        Type *t = p->e->type;
        if (is_flt(t)) {
            emit(g, "movsd xmm0, %s", p->src);
            if (fs.precision >= 0) {
                emit(g, "mov edx, %d", fs.precision);
                emit(g, "call msrn_put_fixed");
            } else {
                emit(g, "call msrn_put_f64");
            }
        } else {
            emit(g, "mov rcx, %s", p->src);
            emit(g, "call %s", is_bool(t) ? "msrn_put_bool" : "msrn_put_i64");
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
    emit(g, "call msrn_println");
    g->tmp -= pushed;
    vec_free(&ps);
}

static void gen_builtin(N *g, Expr *e) {
    int n = e->as.call.args.len;
    Expr *a0 = n > 0 ? e->as.call.args.items[0].value : NULL;
    Expr *a1 = n > 1 ? e->as.call.args.items[1].value : NULL;
    switch (e->as.call.builtin) {
    case BI_PRINT: gen_print(g, e); return;
    case BI_ABS:
        if (is_flt(e->type)) {
            gen_flt(g, a0);
            emit(g, "andpd xmm0, [rel ABSMASK]");
            return;
        }
        if (is_int(e->type)) {
            int ok = new_label(g);
            gen_int(g, a0);
            emit(g, "test rax, rax");
            emit(g, "jns L%d", ok);
            emit(g, "neg rax");
            if (g->o->overflow_checks) emit(g, "jo L%d", panic_label(g, "integer overflow in -", e->line));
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
            emit(g, "%s rax, rcx", mn ? "cmovg" : "cmovl");
            return;
        }
        break;
    }
    case BI_ASSERT: {
        int ok = new_label(g);
        cond_jump(g, a0, ok, true);
        const char *msg = "assertion failed";
        if (a1) {
            if (a1->kind != EX_STRING) {
                unsupported(g, a1->line, "assert messages that aren't plain text");
                return;
            }
            msg = F(g, "assertion failed: %.*s", a1->as.str.len, a1->as.str.bytes);
        }
        emit(g, "lea rcx, [rel S%d]", str_index(g, msg, (int)strlen(msg)));
        emit(g, "mov edx, %d", e->line);
        emit(g, "call msrn_panic");
        put_label(g, ok);
        return;
    }
    default: break;
    }
    unsupported(g, e->line, "%s(...)", call_name(e));
}

static void gen_convert(N *g, Expr *e) {
    Type *to = e->as.call.conv;
    Expr *a = e->as.call.args.items[0].value;
    if (is_flt(to) && is_scalar(a->type)) {
        gen_flt(g, a);
        return;
    }
    if (is_int(to) && is_flt(a->type)) { /* truncates; panics on nan and out-of-range values */
        gen_flt(g, a);
        emit(g, "mov edx, %d", e->line);
        emit(g, "call msrn_i64_from_f64");
        return;
    }
    if (is_int(to) && is_intlike(a->type)) {
        gen_int(g, a);
        return;
    }
    unsupported(g, e->line, "converting %s to %s", a->type->name, to->name);
}

static void gen_call(N *g, Expr *e) {
    if (g->why) return;
    switch (e->as.call.kind) {
    case CALL_FN: gen_fn_call(g, e); return;
    case CALL_BUILTIN: gen_builtin(g, e); return;
    case CALL_CONVERT: gen_convert(g, e); return;
    case CALL_METHOD: unsupported(g, e->line, "methods"); return;
    case CALL_CONSTRUCT: unsupported(g, e->line, "structs"); return;
    case CALL_VARIANT: unsupported(g, e->line, "enums"); return;
    case CALL_IFACE: unsupported(g, e->line, "interfaces"); return;
    case CALL_VALUE: unsupported(g, e->line, "function values"); return;
    }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void gen_block(N *g, Block *b);

static void store(N *g, Home *h, Expr *e) {
    const char *dst = home_op(g, h);
    if (h->isf) {
        const char *op = fop(g, e);
        if (op && h->reg >= 0) {
            emit(g, "movsd %s, %s", dst, op);
            return;
        }
        gen_flt(g, e);
        emit(g, "movsd %s, xmm0", dst);
        return;
    }
    const char *op = iop(g, e, true);
    if (op && !(is_mem(dst) && is_mem(op))) {
        emit(g, "mov %s, %s", dst, op);
        return;
    }
    gen_int(g, e);
    emit(g, "mov %s, rax", dst);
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

static void gen_assign(N *g, Stmt *s) {
    Expr *t = s->as.assign.target, *v = s->as.assign.value;
    if (t->kind != EX_NAME || t->as.name.ref != REF_LOCAL) {
        unsupported(g, s->line, t->kind == EX_INDEX ? "assigning to list items" : "assigning to fields");
        return;
    }
    Home *h = need_home(g, t->as.name.local, s->line);
    if (!h) return;
    if (s->as.assign.op == TOK_EQ) {
        store(g, h, v);
        return;
    }
    TokenKind bin = compound_op(s->as.assign.op);
    if (!h->isf && (bin == TOK_PLUS || bin == TOK_MINUS) && is_int(t->type)) { /* x += 1: in place */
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

static void cmp_homes(N *g, Home *a, Home *b) {
    const char *x = home_op(g, a), *y = home_op(g, b);
    if (is_mem(x) && is_mem(y)) {
        emit(g, "mov rax, %s", y);
        y = "rax";
    }
    emit(g, "cmp %s, %s", x, y);
}

static void gen_loop_body(N *g, Block *b, int brk, int cont) {
    vec_push(&g->brk, brk);
    vec_push(&g->cont, cont);
    gen_block(g, b);
    g->brk.len--;
    g->cont.len--;
}

static void gen_for(N *g, Stmt *s) {
    if (s->as.for_.iter_kind != FOR_RANGE) {
        unsupported(g, s->line, "for loops over lists, text or dicts");
        return;
    }
    Local *l = s->as.for_.local;
    if (!is_int(l->type)) {
        unsupported(g, s->line, "ranges of %s", l->type->name);
        return;
    }
    Home *v = home_of(g, l), *hi = home_of(g, &s->as.for_.hi);
    Home *step = s->as.for_.step ? home_of(g, &s->as.for_.step) : NULL;
    store(g, v, s->as.for_.lo);
    store(g, hi, s->as.for_.hi);
    if (step) store(g, step, s->as.for_.step);
    v = home_of(g, l); /* store() may have grown the list of homes? no, but stay safe */
    hi = home_of(g, &s->as.for_.hi);
    step = s->as.for_.step ? home_of(g, &s->as.for_.step) : NULL;
    bool incl = s->as.for_.inclusive;
    int top = new_label(g), cont = new_label(g), cond = new_label(g), end = new_label(g);
    if (!step && !incl) { /* for i in a..b: i + 1 can't overflow while i < b */
        emit(g, "jmp L%d", cond);
        put_label(g, top);
        gen_loop_body(g, &s->as.for_.body, end, cont);
        put_label(g, cont);
        emit(g, "add %s, 1", home_op(g, v));
        put_label(g, cond);
        cmp_homes(g, v, hi);
        emit(g, "jl L%d", top);
        put_label(g, end);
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
        cmp_homes(g, v, hi);
        emit(g, "j%s L%d", incl ? "g" : "ge", end);
        emit(g, "jmp L%d", top);
        put_label(g, neg);
        cmp_homes(g, v, hi);
        emit(g, "j%s L%d", incl ? "l" : "le", end);
    } else {
        cmp_homes(g, v, hi);
        emit(g, "j%s L%d", incl ? "g" : "ge", end);
    }
    put_label(g, top);
    gen_loop_body(g, &s->as.for_.body, end, cont);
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
}

static void gen_stmt(N *g, Stmt *s) {
    if (g->why) return;
    if (s->except) {
        unsupported(g, s->line, "except");
        return;
    }
    switch (s->kind) {
    case ST_EXPR: {
        Expr *x = s->as.expr.expr;
        if (x->kind == EX_CALL) gen_call(g, x);
        else if (is_flt(x->type)) gen_flt(g, x);
        else gen_int(g, x);
        return;
    }
    case ST_LET: {
        Home *h = need_home(g, s->as.let.local, s->line);
        if (h) store(g, h, s->as.let.init);
        return;
    }
    case ST_ASSIGN: gen_assign(g, s); return;
    case ST_IF: {
        int end = new_label(g), n = s->as.if_.conds.len;
        for (int i = 0; i < n; i++) {
            if (s->as.if_.narrowed.len > i && s->as.if_.narrowed.items[i]) {
                unsupported(g, s->line, "optionals");
                return;
            }
            int next = new_label(g);
            cond_jump(g, s->as.if_.conds.items[i], next, false);
            gen_block(g, &s->as.if_.blocks.items[i]);
            if (i < n - 1 || s->as.if_.has_else) emit(g, "jmp L%d", end);
            put_label(g, next);
        }
        if (s->as.if_.has_else) gen_block(g, &s->as.if_.else_block);
        put_label(g, end);
        return;
    }
    case ST_WHILE: {
        int top = new_label(g), cond = new_label(g), end = new_label(g);
        emit(g, "jmp L%d", cond);
        put_label(g, top);
        gen_loop_body(g, &s->as.while_.body, end, cond);
        put_label(g, cond);
        cond_jump(g, s->as.while_.cond, top, true);
        put_label(g, end);
        return;
    }
    case ST_FOR: gen_for(g, s); return;
    case ST_BREAK: emit(g, "jmp L%d", vec_last(&g->brk)); return;
    case ST_CONTINUE: emit(g, "jmp L%d", vec_last(&g->cont)); return;
    case ST_RETURN:
        if (s->as.ret.value) {
            if (!is_scalar(g->fn->ret)) {
                unsupported(g, s->line, "returning %s values", g->fn->ret->name);
                return;
            }
            gen_as(g, s->as.ret.value, g->fn->ret);
        }
        emit(g, "jmp L%d", g->ret_label);
        return;
    case ST_PASS: return;
    case ST_ARENA: gen_block(g, &s->as.arena.body); return; /* scalar code allocates nothing */
    case ST_UNSAFE: {
        bool was = g->unsafe;
        g->unsafe = true;
        gen_block(g, &s->as.unsafe.body);
        g->unsafe = was;
        return;
    }
    case ST_MATCH: unsupported(g, s->line, "match"); return;
    case ST_RAISE: unsupported(g, s->line, "raise"); return;
    case ST_UNPACK: unsupported(g, s->line, "unpacking"); return;
    case ST_DEFER: unsupported(g, s->line, "defer"); return;
    case ST_COMP_PUSH: unsupported(g, s->line, "comprehensions"); return;
    }
}

static void gen_block(N *g, Block *b) {
    for (int i = 0; i < b->len && !g->why; i++) gen_stmt(g, b->items[i]);
}

/* ------------------------------------------------------------------ */
/* Choosing registers: count uses, weighted by loop depth              */
/* ------------------------------------------------------------------ */

static void scan_block(N *g, Block *b);

static void scan_expr(N *g, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref == REF_LOCAL) use(g, e->as.name.local, 1);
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
        for (int i = 0; i < e->as.call.args.len; i++) scan_expr(g, e->as.call.args.items[i].value);
        return;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) scan_expr(g, e->as.interp.parts.items[i].expr);
        return;
    default: return;
    }
}

static void scan_stmt(N *g, Stmt *s) {
    double w = g->weight;
    switch (s->kind) {
    case ST_EXPR: scan_expr(g, s->as.expr.expr); break;
    case ST_LET:
        add_home(g, s->as.let.local, s->as.let.local->type);
        scan_expr(g, s->as.let.init);
        use(g, s->as.let.local, 1);
        break;
    case ST_ASSIGN:
        if (s->as.assign.declares) add_home(g, s->as.assign.declares, s->as.assign.declares->type);
        scan_expr(g, s->as.assign.target);
        scan_expr(g, s->as.assign.value);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            scan_expr(g, s->as.if_.conds.items[i]);
            scan_block(g, &s->as.if_.blocks.items[i]);
        }
        scan_block(g, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        g->weight = w * 8 > 1e12 ? 1e12 : w * 8;
        scan_expr(g, s->as.while_.cond);
        scan_block(g, &s->as.while_.body);
        break;
    case ST_FOR:
        if (s->as.for_.iter_kind == FOR_RANGE) {
            Type *t = s->as.for_.local->type;
            add_home(g, s->as.for_.local, t);
            add_home(g, &s->as.for_.hi, t);
            if (s->as.for_.step) add_home(g, &s->as.for_.step, t);
            scan_expr(g, s->as.for_.lo);
            scan_expr(g, s->as.for_.hi);
            scan_expr(g, s->as.for_.step);
        } else {
            scan_expr(g, s->as.for_.iter);
        }
        g->weight = w * 8 > 1e12 ? 1e12 : w * 8;
        use(g, s->as.for_.local, 2);
        use(g, &s->as.for_.hi, 1);
        use(g, &s->as.for_.step, 2);
        scan_block(g, &s->as.for_.body);
        break;
    case ST_RETURN: scan_expr(g, s->as.ret.value); break;
    case ST_ARENA: scan_block(g, &s->as.arena.body); break;
    case ST_UNSAFE: scan_block(g, &s->as.unsafe.body); break;
    default: break;
    }
    g->weight = w;
}

static void scan_block(N *g, Block *b) {
    for (int i = 0; i < b->len; i++) scan_stmt(g, b->items[i]);
}

/* ------------------------------------------------------------------ */
/* Functions                                                           */
/* ------------------------------------------------------------------ */

static int by_weight(const void *a, const void *b) {
    const Home *x = *(Home *const *)a, *y = *(Home *const *)b;
    return x->weight < y->weight ? 1 : x->weight > y->weight ? -1 : 0;
}

static void gen_function(N *g, FnDecl *fn, const char *sym) {
    g->fn = fn;
    g->homes.len = 0;
    g->tmp = g->tmp_max = 0;
    g->stack_args = 0;
    g->unsafe = false;
    g->brk.len = g->cont.len = 0;
    g->body.len = 0;
    g->cold.len = 0;
    if (g->body.data) g->body.data[0] = '\0';
    if (g->cold.data) g->cold.data[0] = '\0';

    if (fn->ret->kind != TY_VOID && !is_scalar(fn->ret)) {
        unsupported(g, fn->line, "functions that return %s", fn->ret->name);
        return;
    }
    if (fn->owner) {
        unsupported(g, fn->line, "methods");
        return;
    }

    /* 1. every scalar local, weighted by how often it's used */
    g->weight = 1;
    for (int i = 0; i < fn->params.len; i++) {
        Param *p = &fn->params.items[i];
        if (!is_scalar(p->local->type) || p->is_var) {
            unsupported(g, p->line, p->is_var ? "var parameters" : "parameters of type %s", p->local->type->name);
            return;
        }
        add_home(g, p->local, p->local->type);
        use(g, p->local, 1);
    }
    scan_block(g, &fn->body);

    /* 2. registers for the most used ones */
    int nh = g->homes.len;
    Home **order = xmalloc(sizeof(Home *) * (size_t)(nh + 1));
    for (int i = 0; i < nh; i++) order[i] = &g->homes.items[i];
    qsort(order, (size_t)nh, sizeof(Home *), by_weight);
    int ni = 0, nf = 0;
    for (int i = 0; i < nh; i++) {
        Home *h = order[i];
        if (h->isf && nf < N_FREGS) h->reg = nf++;
        else if (!h->isf && ni < N_IREGS) h->reg = ni++;
    }
    free(order);

    /* 3. the frame: saved registers, then slots for the other locals */
    int off = 0;
    int isave[N_IREGS], fsave[N_FREGS];
    for (int i = 0; i < ni; i++) isave[i] = off += 8;
    for (int i = 0; i < nf; i++) {
        off = (off + 15) & ~15;
        fsave[i] = off += 16;
    }
    for (int i = 0; i < nh; i++)
        if (g->homes.items[i].reg < 0) g->homes.items[i].off = off += 8;
    g->locals_top = off;

    /* 4. the body: parameters move to their homes first */
    g->ret_label = new_label(g);
    for (int i = 0; i < fn->params.len && i < 4; i++) {
        Home *h = home_of(g, fn->params.items[i].local);
        if (h->isf) emit(g, "movsd %s, xmm%d", home_op(g, h), i);
        else emit(g, "mov %s, %s", home_op(g, h), ARG_I[i]);
    }
    for (int i = 4; i < fn->params.len; i++) {
        Home *h = home_of(g, fn->params.items[i].local);
        if (h->isf) {
            emit(g, "movsd xmm5, qword [rbp+%d]", 16 + 8 * i);
            emit(g, "movsd %s, xmm5", home_op(g, h));
        } else {
            emit(g, "mov rax, qword [rbp+%d]", 16 + 8 * i);
            emit(g, "mov %s, rax", home_op(g, h));
        }
    }
    gen_block(g, &fn->body);
    if (g->why) return;

    int outgoing = 32 + 8 * (g->stack_args > 4 ? g->stack_args - 4 : 0);
    int frame = (g->locals_top + 8 * g->tmp_max + outgoing + 15) & ~15;

    StrBuf *o = &g->out;
    sb_printf(o, "\n; fn %s (line %d)\n%s:\n", fn->name, fn->line, sym);
    sb_puts(o, "    push rbp\n    mov rbp, rsp\n");
    sb_printf(o, "    sub rsp, %d\n", frame);
    for (int p = 4096; p < frame; p += 4096) sb_printf(o, "    mov qword [rbp-%d], 0\n", p); /* touch each page in order */
    for (int i = 0; i < ni; i++) sb_printf(o, "    mov qword [rbp-%d], %s\n", isave[i], IREG[i]);
    for (int i = 0; i < nf; i++) sb_printf(o, "    movdqu [rbp-%d], xmm%d\n", fsave[i], 6 + i);
    sb_puts(o, sb_cstr(&g->body));
    sb_printf(o, "L%d:\n", g->ret_label);
    for (int i = 0; i < ni; i++) sb_printf(o, "    mov %s, qword [rbp-%d]\n", IREG[i], isave[i]);
    for (int i = 0; i < nf; i++) sb_printf(o, "    movdqu xmm%d, [rbp-%d]\n", 6 + i, fsave[i]);
    sb_puts(o, "    leave\n    ret\n");
    sb_puts(o, sb_cstr(&g->cold));
}

/* ------------------------------------------------------------------ */
/* The program                                                         */
/* ------------------------------------------------------------------ */

static const char *RUNTIME_FNS[] = {
    "msrn_start", "msrn_exit", "msrn_panic", "msrn_put_i64", "msrn_put_f64", "msrn_put_fixed", "msrn_put_bool",
    "msrn_put_str", "msrn_mark", "msrn_pad", "msrn_println", "msrn_pow_i64", "msrn_i64_from_f64",
    "msrn_floordiv_f64", "msrn_mod_f64",
};

char *codegen_native(Module *m, Arena *arena, const NativeOptions *opts, char **why) {
    N g0 = {0};
    N *g = &g0;
    g->arena = arena;
    g->o = opts;
    *why = NULL;

    if (m->main && m->main->ret && m->main->ret->kind != TY_VOID && !is_int(m->main->ret)) {
        g->fn = m->main;
        unsupported(g, m->main->line, "main returning %s", m->main->ret->name);
    }
    const char *main_sym = m->main ? fn_symbol(g, m->main) : NULL;
    for (int i = 0; i < g->fns.len && !g->why; i++) gen_function(g, g->fns.items[i], fn_symbol(g, g->fns.items[i]));

    if (g->why) {
        *why = g->why;
        sb_free(&g->out);
        sb_free(&g->body);
        sb_free(&g->cold);
        vec_free(&g->fns);
        vec_free(&g->externs);
        vec_free(&g->floats);
        vec_free(&g->strs);
        vec_free(&g->homes);
        vec_free(&g->brk);
        vec_free(&g->cont);
        return NULL;
    }

    int src = str_index(g, opts->source_name, (int)strlen(opts->source_name));
    StrBuf a = {0};
    sb_puts(&a, "; generated by messer (native backend, Windows x64)\ndefault rel\nbits 64\n\n");
    for (size_t i = 0; i < sizeof RUNTIME_FNS / sizeof *RUNTIME_FNS; i++) sb_printf(&a, "extern %s\n", RUNTIME_FNS[i]);
    for (int i = 0; i < g->externs.len; i++) sb_printf(&a, "extern %s\n", g->externs.items[i]);
    sb_puts(&a, "global main\n\nsection .text\n\n");
    sb_puts(&a, "main:\n    push rbp\n    mov rbp, rsp\n    sub rsp, 32\n");
    sb_printf(&a, "    lea r8, [rel S%d]\n    call msrn_start\n", src);
    if (main_sym) sb_printf(&a, "    call %s\n", main_sym);
    if (main_sym && is_int(m->main->ret)) sb_puts(&a, "    mov rcx, rax\n");
    else sb_puts(&a, "    xor ecx, ecx\n");
    sb_puts(&a, "    call msrn_exit\n    leave\n    ret\n");
    sb_puts(&a, sb_cstr(&g->out));

    sb_puts(&a, "\nsection .rdata rdata align=16\n");
    sb_puts(&a, "NEGMASK: dq 0x8000000000000000, 0\nABSMASK: dq 0x7fffffffffffffff, 0\n");
    for (int i = 0; i < g->floats.len; i++) sb_printf(&a, "F%d: dq 0x%016llx\n", i, (unsigned long long)g->floats.items[i]);
    for (int i = 0; i < g->strs.len; i++) {
        sb_printf(&a, "S%d: db ", i);
        for (int k = 0; k < g->strs.items[i].n; k++) sb_printf(&a, "%d,", (unsigned char)g->strs.items[i].s[k]);
        sb_puts(&a, "0\n");
    }

    sb_free(&g->out);
    sb_free(&g->body);
    sb_free(&g->cold);
    vec_free(&g->fns);
    vec_free(&g->externs);
    vec_free(&g->floats);
    vec_free(&g->strs);
    vec_free(&g->homes);
    vec_free(&g->brk);
    vec_free(&g->cont);
    return a.data;
}
