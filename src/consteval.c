/*
 * Compile-time evaluation of constants.
 *
 * `const X = ...` may call ordinary Messer functions, loop, build lists and
 * use comprehensions: after type checking, this small interpreter runs each
 * constant's expression and replaces it with the result (a literal, or a list
 * of literals). The program then only contains the finished value, so a
 * lookup table costs nothing at run time.
 *
 * The interpreter covers numbers, bools, txt and lists of them, user
 * functions (with plain parameters), if / while / for / break / continue /
 * return, comprehensions, and the common built-ins. It follows the runtime's
 * rules exactly (checked integer arithmetic, Python-style // and %). Anything
 * else is a compile error that says what couldn't run, and so are panics
 * (overflow, division by zero, index out of range) and runaway loops.
 */

#include "consteval.h"

#include <math.h>
#include <string.h>

#include "check.h"

#define MAX_STEPS 50000000L

__extension__ typedef __int128 i128; /* wide enough for any 64-bit + - * */
#define MAX_DEPTH 1000

typedef enum { V_VOID, V_INT, V_FLOAT, V_BOOL, V_TXT, V_LIST } VKind;

typedef struct Value Value;
typedef struct {
    Value *items;
    int len, cap;
} VList;

struct Value {
    VKind k;
    Type *t;
    union {
        uint64_t u; /* integers: the bits, sign-extended for signed types */
        double f;
        bool b;
        struct {
            const char *p;
            int64_t n;
        } s;
        VList *l;
    } as;
};

typedef struct {
    Local *local;
    Value v;
} Slot;

typedef struct {
    Vec(Slot) slots;
} Frame;

typedef enum { X_NORMAL, X_BREAK, X_CONTINUE, X_RETURN, X_FAIL } Exit;

typedef struct {
    Arena *arena;
    Frame *frame;
    Value ret;
    long steps;
    long values; /* list elements made so far: compile-time code can't eat all memory */
    int depth;
    const char *error; /* set on failure */
    int error_line;
    FnDecl *error_fn;
} Eval;

/* ------------------------------------------------------------------ */
/* Values                                                              */
/* ------------------------------------------------------------------ */

static Value v_void(void) {
    Value v = {0};
    v.k = V_VOID;
    v.t = &type_void;
    return v;
}

static Value v_bool(bool b) {
    Value v = {0};
    v.k = V_BOOL;
    v.t = &type_bool;
    v.as.b = b;
    return v;
}

static Value v_txt(const char *p, int64_t n) {
    Value v = {0};
    v.k = V_TXT;
    v.t = &type_txt;
    v.as.s.p = p;
    v.as.s.n = n;
    return v;
}

/* Truncate to the type's width (C conversion rules). */
static uint64_t wrap(uint64_t u, Type *t) {
    if (t->bits >= 64) return u;
    uint64_t mask = ((uint64_t)1 << t->bits) - 1;
    u &= mask;
    if (t->is_signed && (u >> (t->bits - 1)) & 1) u |= ~mask;
    return u;
}

static Value v_int(uint64_t u, Type *t) {
    Value v = {0};
    v.k = V_INT;
    v.t = t;
    v.as.u = wrap(u, t);
    return v;
}

static Value v_float(double f, Type *t) {
    Value v = {0};
    v.k = V_FLOAT;
    v.t = t;
    v.as.f = t->bits == 32 ? (double)(float)f : f;
    return v;
}

static Value v_list(Eval *ev, Type *t) {
    Value v = {0};
    v.k = V_LIST;
    v.t = t;
    v.as.l = arena_new(ev->arena, VList);
    return v;
}

static Exit fail(Eval *ev, int line, const char *msg);
static void list_push(Eval *ev, VList *l, Value x) {
    if (ev->error) return;
    if (++ev->values > 20000000L) {
        fail(ev, ev->error_line, "more than 20 million values (too big to build at compile time)");
        return;
    }
    if (l->len == l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        Value *n = arena_alloc(ev->arena, sizeof(Value) * (size_t)nc);
        if (l->len) memcpy(n, l->items, sizeof(Value) * (size_t)l->len);
        l->items = n;
        l->cap = nc;
    }
    l->items[l->len++] = x;
}

/* Lists are values: storing one stores a copy (so in-place changes are safe). */
static Value copy(Eval *ev, Value v) {
    if (v.k != V_LIST) return v;
    Value r = v_list(ev, v.t);
    for (int i = 0; i < v.as.l->len; i++) list_push(ev, r.as.l, copy(ev, v.as.l->items[i]));
    return r;
}

static int64_t sv(Value v) { return (int64_t)v.as.u; }

/* ------------------------------------------------------------------ */
/* Errors                                                              */
/* ------------------------------------------------------------------ */

static Exit fail(Eval *ev, int line, const char *msg) {
    if (!ev->error) {
        ev->error = msg;
        ev->error_line = line;
    }
    return X_FAIL;
}

#define FAILV(ev, line, msg)       \
    do {                           \
        fail((ev), (line), (msg)); \
        return v_void();           \
    } while (0)

#define CHECK(ev)                   \
    do {                            \
        if ((ev)->error) return v_void(); \
    } while (0)

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

static Value *slot(Eval *ev, Local *l) {
    Frame *f = ev->frame;
    for (int i = f->slots.len - 1; i >= 0; i--)
        if (f->slots.items[i].local == l) return &f->slots.items[i].v;
    return NULL;
}

static void set_local(Eval *ev, Local *l, Value v) {
    Value *s = slot(ev, l);
    if (s) {
        *s = v;
        return;
    }
    Slot n = {l, v};
    vec_push(&ev->frame->slots, n);
}

/* ------------------------------------------------------------------ */
/* Arithmetic (the runtime's rules)                                    */
/* ------------------------------------------------------------------ */

/* An integer result that must fit in t, or an overflow panic. */
static Value fit(Eval *ev, i128 r, Type *t, int line, const char *sym) {
    i128 lo, hi;
    if (t->is_signed) {
        lo = -((i128)1 << (t->bits - 1));
        hi = ((i128)1 << (t->bits - 1)) - 1;
    } else {
        lo = 0;
        hi = t->bits >= 64 ? (i128)UINT64_MAX : (((i128)1 << t->bits) - 1);
    }
    if (r < lo || r > hi) {
        fail(ev, line, arena_printf(ev->arena, "integer overflow in %s", sym));
        return v_void();
    }
    return v_int((uint64_t)r, t);
}

static i128 big(Value v) { return v.t->is_signed ? (i128)sv(v) : (i128)v.as.u; }

static Value mul(Eval *ev, Value a, Value b, Type *t, int line) {
    if (!t->is_signed && a.as.u && b.as.u > UINT64_MAX / a.as.u) {
        fail(ev, line, "integer overflow in *");
        return v_void();
    }
    return fit(ev, big(a) * big(b), t, line, "*");
}

/* Convert v to type t the way an implicit C cast does (widening, int -> float). */
static Value convert_implicit(Value v, Type *t) {
    if (!t || v.t == t || v.k == V_TXT || v.k == V_LIST || v.k == V_BOOL || v.k == V_VOID) {
        if (t && (v.k == V_TXT || v.k == V_LIST)) v.t = t;
        return v;
    }
    if (t->kind == TY_FLOAT) {
        if (v.k == V_INT) return v_float(v.t->is_signed ? (double)sv(v) : (double)v.as.u, t);
        return v_float(v.as.f, t);
    }
    if (t->kind == TY_INT) {
        if (v.k == V_INT) return v_int(v.as.u, t);
        return v_int((uint64_t)(int64_t)v.as.f, t);
    }
    return v;
}

static int txt_cmp(Value a, Value b) {
    int64_t n = a.as.s.n < b.as.s.n ? a.as.s.n : b.as.s.n;
    int c = n ? memcmp(a.as.s.p, b.as.s.p, (size_t)n) : 0;
    if (c) return c;
    return a.as.s.n < b.as.s.n ? -1 : a.as.s.n > b.as.s.n;
}

static bool equal(Value a, Value b) {
    switch (a.k) {
    case V_INT: return a.as.u == b.as.u;
    case V_FLOAT: return a.as.f == b.as.f;
    case V_BOOL: return a.as.b == b.as.b;
    case V_TXT: return txt_cmp(a, b) == 0;
    case V_LIST:
        if (a.as.l->len != b.as.l->len) return false;
        for (int i = 0; i < a.as.l->len; i++)
            if (!equal(a.as.l->items[i], b.as.l->items[i])) return false;
        return true;
    default: return true;
    }
}

static int64_t utf8_count(const char *p, int64_t n) {
    int64_t c = 0;
    for (int64_t i = 0; i < n; i++) c += ((unsigned char)p[i] & 0xC0) != 0x80;
    return c;
}

static Value binary(Eval *ev, TokenKind op, Value a, Value b, Type *ot, Type *rt, int line) {
    if (op == TOK_IN) {
        if (b.k == V_TXT) {
            if (a.as.s.n == 0) return v_bool(true);
            for (int64_t i = 0; i + a.as.s.n <= b.as.s.n; i++)
                if (memcmp(b.as.s.p + i, a.as.s.p, (size_t)a.as.s.n) == 0) return v_bool(true);
            return v_bool(false);
        }
        if (b.k == V_LIST) {
            Value x = convert_implicit(a, b.t->elem);
            for (int i = 0; i < b.as.l->len; i++)
                if (equal(b.as.l->items[i], x)) return v_bool(true);
            return v_bool(false);
        }
        FAILV(ev, line, "'in' on this type");
    }
    Type *bt = (op == TOK_SHL || op == TOK_SHR) ? b.t : ot;
    a = convert_implicit(a, ot);
    b = convert_implicit(b, bt);
    switch (op) {
    case TOK_EQEQ: return v_bool(equal(a, b));
    case TOK_BANGEQ: return v_bool(!equal(a, b));
    default: break;
    }
    if (ot->kind == TY_TXT) {
        int c;
        switch (op) {
        case TOK_PLUS: {
            char *p = arena_alloc(ev->arena, (size_t)(a.as.s.n + b.as.s.n + 1));
            memcpy(p, a.as.s.p, (size_t)a.as.s.n);
            memcpy(p + a.as.s.n, b.as.s.p, (size_t)b.as.s.n);
            p[a.as.s.n + b.as.s.n] = '\0';
            return v_txt(p, a.as.s.n + b.as.s.n);
        }
        case TOK_LT: c = txt_cmp(a, b); return v_bool(c < 0);
        case TOK_LE: c = txt_cmp(a, b); return v_bool(c <= 0);
        case TOK_GT: c = txt_cmp(a, b); return v_bool(c > 0);
        case TOK_GE: c = txt_cmp(a, b); return v_bool(c >= 0);
        default: FAILV(ev, line, "this operator on txt");
        }
    }
    if (ot->kind == TY_LIST) {
        if (op != TOK_PLUS) FAILV(ev, line, "this operator on lists");
        Value r = copy(ev, a);
        for (int i = 0; i < b.as.l->len; i++) list_push(ev, r.as.l, copy(ev, b.as.l->items[i]));
        return r;
    }
    if (ot->kind == TY_FLOAT) {
        double x = a.as.f, y = b.as.f;
        switch (op) {
        case TOK_PLUS: return v_float(x + y, ot);
        case TOK_MINUS: return v_float(x - y, ot);
        case TOK_STAR: return v_float(x * y, ot);
        case TOK_SLASH: return v_float(x / y, ot);
        case TOK_SLASHSLASH: return v_float(floor(x / y), ot);
        case TOK_PERCENT: {
            double r = fmod(x, y);
            if (r != 0 && ((r < 0) != (y < 0))) r += y;
            return v_float(r, ot);
        }
        case TOK_STARSTAR: return v_float(pow(x, y), ot);
        case TOK_LT: return v_bool(x < y);
        case TOK_LE: return v_bool(x <= y);
        case TOK_GT: return v_bool(x > y);
        case TOK_GE: return v_bool(x >= y);
        default: FAILV(ev, line, "this operator on floats");
        }
    }
    if (ot->kind == TY_BOOL) FAILV(ev, line, "this operator on bools");
    /* integers */
    i128 x = big(a), y = big(b);
    switch (op) {
    case TOK_PLUS: return fit(ev, x + y, ot, line, "+");
    case TOK_MINUS: return fit(ev, x - y, ot, line, "-");
    case TOK_STAR: return mul(ev, a, b, ot, line);

    case TOK_SLASH:
        if (y == 0) FAILV(ev, line, "division by zero");
        return v_float((double)x / (double)y, rt && rt->kind == TY_FLOAT ? rt : &type_f64);
    case TOK_SLASHSLASH: {
        if (y == 0) FAILV(ev, line, "division by zero");
        i128 q = x / y;
        if ((x % y != 0) && ((x < 0) != (y < 0))) q--;
        return fit(ev, q, ot, line, "//");
    }
    case TOK_PERCENT: {
        if (y == 0) FAILV(ev, line, "modulo by zero");
        i128 r = x % y;
        if (r != 0 && ((r < 0) != (y < 0))) r += y;
        return v_int((uint64_t)r, ot);
    }
    case TOK_STARSTAR: {
        if (y < 0) FAILV(ev, line, "negative exponent in ** on integers; use floats");
        Value r = v_int(1, ot), base = a;
        while (y) {
            if (y & 1) {
                r = mul(ev, r, base, ot, line);
                CHECK(ev);
            }
            y >>= 1;
            if (y) {
                base = mul(ev, base, base, ot, line);
                CHECK(ev);
            }
        }
        return r;
    }
    case TOK_AMP: return v_int(a.as.u & b.as.u, ot);
    case TOK_PIPE: return v_int(a.as.u | b.as.u, ot);
    case TOK_CARET: return v_int(a.as.u ^ b.as.u, ot);
    case TOK_SHL:
    case TOK_SHR: {
        if (y < 0 || y >= ot->bits) FAILV(ev, line, "shift amount out of range");
        if (op == TOK_SHL) return v_int(a.as.u << (int)y, ot);
        return ot->is_signed ? v_int((uint64_t)(sv(a) >> (int)y), ot) : v_int(a.as.u >> (int)y, ot);
    }
    case TOK_LT: return v_bool(x < y);
    case TOK_LE: return v_bool(x <= y);
    case TOK_GT: return v_bool(x > y);
    case TOK_GE: return v_bool(x >= y);
    default: FAILV(ev, line, "this operator");
    }
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static Value eval(Eval *ev, Expr *e);
static Exit exec_block(Eval *ev, Block *b);
static Value eval_const(Eval *ev, ConstDecl *cd);

static bool append_text(Eval *ev, StrBuf *sb, Value v, int line) {
    switch (v.k) {
    case V_INT:
        if (v.t->is_signed) sb_printf(sb, "%lld", (long long)sv(v));
        else sb_printf(sb, "%llu", (unsigned long long)v.as.u);
        return true;
    case V_BOOL: sb_puts(sb, v.as.b ? "true" : "false"); return true;
    case V_TXT: sb_putn(sb, v.as.s.p, (size_t)v.as.s.n); return true;
    default:
        fail(ev, line, v.k == V_FLOAT ? "turning a float into text" : "turning this value into text");
        return false;
    }
}

static Value finish_text(Eval *ev, StrBuf *sb) {
    char *p = arena_strndup(ev->arena, sb_cstr(sb), sb->len);
    Value r = v_txt(p, (int64_t)sb->len);
    sb_free(sb);
    return r;
}

/* A place that can be assigned: a variable or an element of a list in one. */
static Value *place(Eval *ev, Expr *e) {
    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL) {
        Value *s = slot(ev, e->as.name.local);
        if (!s) fail(ev, e->line, "a variable used before it has a value");
        return s;
    }
    if (e->kind == EX_INDEX && e->as.index.object->type->kind == TY_LIST && e->as.index.index->kind != EX_RANGE) {
        Value *base = place(ev, e->as.index.object);
        if (!base) return NULL;
        Value i = eval(ev, e->as.index.index);
        if (ev->error) return NULL;
        int64_t n = base->as.l->len, ix = i.t->is_signed ? sv(i) : (int64_t)i.as.u;
        if (ix < 0) ix += n;
        if (ix < 0 || ix >= n) {
            fail(ev, e->line, "index out of range");
            return NULL;
        }
        return &base->as.l->items[ix];
    }
    fail(ev, e->line, "assigning to this");
    return NULL;
}

static Value call_fn(Eval *ev, FnDecl *fn, Expr *e) {
    if (fn->is_extern) FAILV(ev, e->line, arena_printf(ev->arena, "calling the C function '%s'", fn->name));
    if (fn->owner) FAILV(ev, e->line, "calling methods");
    if (ev->depth >= MAX_DEPTH) FAILV(ev, e->line, "recursion deeper than 1000 calls");
    int n = e->as.call.args.len;
    if (n != fn->params.len) FAILV(ev, e->line, "default or keyword arguments");
    Frame f = {0};
    for (int i = 0; i < n; i++) {
        Local *l = fn->params.items[i].local;
        if (l->by_ref) {
            vec_free(&f.slots);
            FAILV(ev, e->line, "var parameters and struct parameters");
        }
        Value v = eval(ev, e->as.call.args.items[i].value);
        if (ev->error) {
            vec_free(&f.slots);
            return v_void();
        }
        Slot s = {l, convert_implicit(v, l->type)};
        vec_push(&f.slots, s);
    }
    Frame *saved = ev->frame;
    ev->frame = &f;
    ev->depth++;
    ev->ret = v_void();
    Exit x = exec_block(ev, &fn->body);
    ev->depth--;
    ev->frame = saved;
    vec_free(&f.slots);
    if (x == X_FAIL) {
        if (!ev->error_fn) ev->error_fn = fn;
        return v_void();
    }
    if (x != X_RETURN && fn->ret->kind != TY_VOID) FAILV(ev, e->line, "a function that ends without returning");
    Value r = ev->ret;
    ev->ret = v_void();
    return convert_implicit(r, fn->ret);
}

static Value call_builtin(Eval *ev, Expr *e) {
    int n = e->as.call.args.len;
    Expr *recv = e->as.call.receiver;
    Expr *a0 = n > 0 ? e->as.call.args.items[0].value : NULL;
    int line = e->line;
    switch (e->as.call.builtin) {
    case BI_LEN: {
        Value v = eval(ev, a0);
        CHECK(ev);
        if (v.k == V_LIST) return v_int((uint64_t)v.as.l->len, &type_i64);
        if (v.k == V_TXT) return v_int((uint64_t)utf8_count(v.as.s.p, v.as.s.n), &type_i64);
        FAILV(ev, line, "len() of this type");
    }
    case BI_ABS: {
        Value v = convert_implicit(eval(ev, a0), e->type);
        CHECK(ev);
        if (v.k == V_FLOAT) return v_float(fabs(v.as.f), v.t);
        if (v.t->is_signed && sv(v) < 0) return fit(ev, -big(v), v.t, line, "-");
        return v;
    }
    case BI_MIN:
    case BI_MAX: {
        if (n != 2) FAILV(ev, line, "min/max with this many arguments");
        Value a = convert_implicit(eval(ev, a0), e->type);
        CHECK(ev);
        Value b = convert_implicit(eval(ev, e->as.call.args.items[1].value), e->type);
        CHECK(ev);
        Value lt = binary(ev, TOK_LT, a, b, e->type, NULL, line);
        bool a_less = lt.as.b;
        if (e->as.call.builtin == BI_MIN) return a_less ? a : b;
        Value gt = binary(ev, TOK_GT, a, b, e->type, NULL, line);
        return gt.as.b ? a : b;
    }
    case BI_SUM: {
        Value l = eval(ev, a0);
        CHECK(ev);
        Type *t = e->type;
        Value acc = t->kind == TY_FLOAT ? v_float(0, t) : v_int(0, t);
        for (int i = 0; i < l.as.l->len; i++) {
            acc = binary(ev, TOK_PLUS, acc, l.as.l->items[i], t, t, line);
            CHECK(ev);
        }
        return acc;
    }
    case BI_APPEND: {
        Value *l = place(ev, recv);
        CHECK(ev);
        Value v = eval(ev, a0);
        CHECK(ev);
        list_push(ev, l->as.l, copy(ev, convert_implicit(v, recv->type->elem)));
        return v_void();
    }
    case BI_CONTAINS: {
        Value s = eval(ev, recv);
        CHECK(ev);
        Value x = eval(ev, a0);
        CHECK(ev);
        return binary(ev, TOK_IN, x, s, NULL, NULL, line);
    }
    case BI_REPEAT: {
        Value s = eval(ev, recv);
        CHECK(ev);
        Value k = eval(ev, a0);
        CHECK(ev);
        int64_t times = sv(k);
        if (times < 0) times = 0;
        if (s.as.s.n * times > 100000000) FAILV(ev, line, "a text over 100 MB");
        StrBuf sb = {0};
        for (int64_t i = 0; i < times; i++) sb_putn(&sb, s.as.s.p, (size_t)s.as.s.n);
        return finish_text(ev, &sb);
    }
    case BI_ORD: { /* the runtime's rules, as a constant */
        Value s = eval(ev, a0);
        CHECK(ev);
        const unsigned char *p = (const unsigned char *)s.as.s.p;
        int64_t n = s.as.s.n ? (p[0] < 0x80 ? 1 : p[0] >= 0xF0 ? 4 : p[0] >= 0xE0 ? 3 : p[0] >= 0xC0 ? 2 : 1) : 0;
        if (n == 0 || n != s.as.s.n) FAILV(ev, line, "ord() needs one character");
        uint32_t c = n == 1 ? p[0] : p[0] & (0x7Fu >> n);
        for (int64_t i = 1; i < n; i++) c = c << 6 | (p[i] & 0x3Fu);
        return v_int(c, &type_i64);
    }
    case BI_CHR: {
        Value k = eval(ev, a0);
        CHECK(ev);
        int64_t n = sv(k);
        if (n < 0 || n > 0x10FFFF || (n >= 0xD800 && n <= 0xDFFF)) FAILV(ev, line, "chr() needs a code point from 0 to 1114111 (not 55296-57343)");
        StrBuf sb = {0};
        char b[4];
        int m = 0;
        if (n < 0x80) b[m++] = (char)n;
        else if (n < 0x800) b[m++] = (char)(0xC0 | n >> 6);
        else if (n < 0x10000) { b[m++] = (char)(0xE0 | n >> 12); b[m++] = (char)(0x80 | (n >> 6 & 0x3F)); }
        else { b[m++] = (char)(0xF0 | n >> 18); b[m++] = (char)(0x80 | (n >> 12 & 0x3F)); b[m++] = (char)(0x80 | (n >> 6 & 0x3F)); }
        if (n >= 0x80) b[m++] = (char)(0x80 | (n & 0x3F));
        sb_putn(&sb, b, (size_t)m);
        return finish_text(ev, &sb);
    }
    case BI_ASSERT: { /* as at run time; a stub's body (fn f() -> T: ...) is assert false, "..." */
        Value c = eval(ev, a0);
        CHECK(ev);
        if (c.k == V_BOOL && c.as.b) return v_void();
        const char *msg = "assertion failed";
        if (n > 1) {
            Value t = eval(ev, e->as.call.args.items[1].value);
            CHECK(ev);
            if (t.k == V_TXT) {
                char *b = xmalloc((size_t)t.as.s.n + 32);
                sprintf(b, "assertion failed: %.*s", (int)t.as.s.n, t.as.s.p);
                msg = b;
            }
        }
        FAILV(ev, line, msg);
    }
    case BI_PRINT: FAILV(ev, line, "print() (constants can't have side effects)");
    case BI_INPUT: FAILV(ev, line, "input() (constants can't read input)");
    default: FAILV(ev, line, "this built-in function");
    }
}

static Value call_convert(Eval *ev, Expr *e) {
    Type *to = e->as.call.conv;
    Expr *arg = e->as.call.args.items[0].value;
    Value v = eval(ev, arg);
    CHECK(ev);
    if (to->kind == TY_TXT) {
        StrBuf sb = {0};
        if (!append_text(ev, &sb, v, e->line)) {
            sb_free(&sb);
            return v_void();
        }
        return finish_text(ev, &sb);
    }
    if (to->kind == TY_FLOAT) {
        if (v.k == V_BOOL) return v_float(v.as.b, to);
        return convert_implicit(v, to);
    }
    if (to->kind == TY_INT) {
        if (v.k == V_BOOL) return v_int(v.as.b, to);
        if (v.k == V_FLOAT) {
            double t = trunc(v.as.f);
            double lo = to->is_signed ? -ldexp(1.0, to->bits - 1) : 0.0;
            double hi = to->is_signed ? ldexp(1.0, to->bits - 1) : ldexp(1.0, to->bits);
            if (!(t >= lo && t < hi)) FAILV(ev, e->line, arena_printf(ev->arena, "%g doesn't fit in %s", v.as.f, to->name));
            return to->is_signed ? v_int((uint64_t)(int64_t)t, to) : v_int((uint64_t)t, to);
        }
        if (v.k == V_INT) {
            i128 x = big(v);
            Value r = fit(ev, x, to, e->line, "conversion");
            if (ev->error) {
                ev->error = arena_printf(ev->arena, "%s doesn't fit in %s",
                                         v.t->is_signed ? arena_printf(ev->arena, "%lld", (long long)sv(v))
                                                        : arena_printf(ev->arena, "%llu", (unsigned long long)v.as.u),
                                         to->name);
            }
            return r;
        }
    }
    FAILV(ev, e->line, arena_printf(ev->arena, "converting to %s", to->name));
}

static Value eval(Eval *ev, Expr *e) {
    if (ev->error) return v_void();
    if (++ev->steps > MAX_STEPS) FAILV(ev, e->line, "more than 50 million steps (an endless loop?)");
    switch (e->kind) {
    case EX_INT:
        if (e->type->kind == TY_FLOAT) return v_float((double)e->as.int_lit.value, e->type);
        return v_int(e->as.int_lit.value, e->type);
    case EX_FLOAT: return v_float(e->as.float_lit.value, e->type);
    case EX_BOOL: return v_bool(e->as.bool_lit);
    case EX_STRING: return v_txt(e->as.str.bytes, e->as.str.len);
    case EX_INTERP: {
        StrBuf sb = {0};
        for (int i = 0; i < e->as.interp.parts.len; i++) {
            InterpPart *p = &e->as.interp.parts.items[i];
            if (!p->expr) {
                sb_putn(&sb, p->text, (size_t)p->len);
                continue;
            }
            if (p->spec) {
                sb_free(&sb);
                FAILV(ev, p->line, "format specs like {x:.2}");
            }
            Value v = eval(ev, p->expr);
            if (ev->error || !append_text(ev, &sb, v, p->line)) {
                sb_free(&sb);
                return v_void();
            }
        }
        return finish_text(ev, &sb);
    }
    case EX_NAME:
        switch (e->as.name.ref) {
        case REF_LOCAL: {
            Value *s = slot(ev, e->as.name.local);
            if (!s) FAILV(ev, e->line, "a variable used before it has a value");
            return *s;
        }
        case REF_CONST: return eval_const(ev, e->as.name.cnst);
        default: FAILV(ev, e->line, arena_printf(ev->arena, "using '%s' here", e->as.name.name));
        }
    case EX_UNARY: {
        Value v = eval(ev, e->as.unary.operand);
        CHECK(ev);
        v = convert_implicit(v, e->type);
        switch (e->as.unary.op) {
        case TOK_MINUS:
            if (v.k == V_FLOAT) return v_float(-v.as.f, v.t);
            return fit(ev, -big(v), v.t, e->line, "-");
        case TOK_PLUS: return v;
        case TOK_NOT: return v_bool(!v.as.b);
        case TOK_TILDE: return v_int(~v.as.u, v.t);
        default: FAILV(ev, e->line, "this operator");
        }
    }
    case EX_BINARY: {
        TokenKind op = e->as.binary.op;
        if (op == TOK_AND || op == TOK_OR) {
            Value a = eval(ev, e->as.binary.left);
            CHECK(ev);
            if (op == TOK_AND ? !a.as.b : a.as.b) return a;
            return eval(ev, e->as.binary.right);
        }
        if (op == TOK_QQ) FAILV(ev, e->line, "optionals");
        Value a = eval(ev, e->as.binary.left);
        CHECK(ev);
        Value b = eval(ev, e->as.binary.right);
        CHECK(ev);
        Type *ot = e->as.binary.operand_type;
        if (e->as.binary.wrap && ot && ot->kind == TY_INT) { /* +% -% *%: two's complement (v_int cuts to the type) */
            Value x = convert_implicit(a, ot), y = convert_implicit(b, ot);
            return v_int(op == TOK_PLUS ? x.as.u + y.as.u : op == TOK_MINUS ? x.as.u - y.as.u : x.as.u * y.as.u, ot);
        }
        return binary(ev, op, a, b, ot, e->type, e->line);
    }
    case EX_COND: {
        Value c = eval(ev, e->as.cond.cond);
        CHECK(ev);
        return convert_implicit(eval(ev, c.as.b ? e->as.cond.then : e->as.cond.els), e->type);
    }
    case EX_CALL:
        switch (e->as.call.kind) {
        case CALL_FN: return call_fn(ev, e->as.call.fn, e);
        case CALL_BUILTIN: return call_builtin(ev, e);
        case CALL_CONVERT: return call_convert(ev, e);
        default: FAILV(ev, e->line, "this kind of call");
        }
    case EX_INDEX: {
        Expr *ix = e->as.index.index;
        if (ix->kind == EX_RANGE) FAILV(ev, e->line, "slices");
        Value o = eval(ev, e->as.index.object);
        CHECK(ev);
        if (o.k != V_LIST) FAILV(ev, e->line, "indexing this type");
        Value i = eval(ev, ix);
        CHECK(ev);
        int64_t n = o.as.l->len, k = i.t->is_signed ? sv(i) : (int64_t)i.as.u;
        if (k < 0) k += n;
        if (k < 0 || k >= n) FAILV(ev, e->line, "index out of range");
        return o.as.l->items[k];
    }
    case EX_LIST: {
        Value r = v_list(ev, e->type);
        for (int i = 0; i < e->as.list.items.len; i++) {
            Value v = eval(ev, e->as.list.items.items[i]);
            CHECK(ev);
            list_push(ev, r.as.l, copy(ev, convert_implicit(v, e->type->elem)));
        }
        return r;
    }
    case EX_COMP: {
        if (e->as.comp.is_value) FAILV(ev, e->line, "except");
        if (e->as.comp.is_dict) FAILV(ev, e->line, "dict comprehensions");
        set_local(ev, e->as.comp.result, v_list(ev, e->type));
        if (exec_block(ev, e->as.comp.loop) == X_FAIL) return v_void();
        return *slot(ev, e->as.comp.result);
    }
    default: FAILV(ev, e->line, "this kind of expression");
    }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static Exit exec(Eval *ev, Stmt *s) {
    if (ev->error) return X_FAIL;
    if (s->except) return fail(ev, s->line, "except");
    switch (s->kind) {
    case ST_PASS: return X_NORMAL;
    case ST_EXPR:
        eval(ev, s->as.expr.expr);
        return ev->error ? X_FAIL : X_NORMAL;
    case ST_LET: {
        Value v = eval(ev, s->as.let.init);
        if (ev->error) return X_FAIL;
        set_local(ev, s->as.let.local, copy(ev, convert_implicit(v, s->as.let.local->type)));
        return X_NORMAL;
    }
    case ST_ASSIGN: {
        Expr *t = s->as.assign.target;
        Value v = eval(ev, s->as.assign.value);
        if (ev->error) return X_FAIL;
        if (s->as.assign.declares) {
            set_local(ev, s->as.assign.declares, copy(ev, convert_implicit(v, s->as.assign.declares->type)));
            return X_NORMAL;
        }
        Value *p = place(ev, t);
        if (!p) return X_FAIL;
        if (s->as.assign.op != TOK_EQ) {
            TokenKind bin;
            switch (s->as.assign.op) {
            case TOK_PLUS_EQ: bin = TOK_PLUS; break;
            case TOK_MINUS_EQ: bin = TOK_MINUS; break;
            case TOK_STAR_EQ: bin = TOK_STAR; break;
            case TOK_SLASH_EQ: bin = TOK_SLASH; break;
            case TOK_SLASHSLASH_EQ: bin = TOK_SLASHSLASH; break;
            case TOK_PERCENT_EQ: bin = TOK_PERCENT; break;
            case TOK_AMP_EQ: bin = TOK_AMP; break;
            case TOK_PIPE_EQ: bin = TOK_PIPE; break;
            case TOK_CARET_EQ: bin = TOK_CARET; break;
            case TOK_SHL_EQ: bin = TOK_SHL; break;
            default: bin = TOK_SHR; break;
            }
            v = binary(ev, bin, *p, v, s->as.assign.operand_type, t->type, s->line);
            if (ev->error) return X_FAIL;
        }
        *p = copy(ev, convert_implicit(v, t->type));
        return X_NORMAL;
    }
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            if (i < s->as.if_.narrowed.len && s->as.if_.narrowed.items[i]) return fail(ev, s->line, "optionals");
            Value c = eval(ev, s->as.if_.conds.items[i]);
            if (ev->error) return X_FAIL;
            if (c.as.b) return exec_block(ev, &s->as.if_.blocks.items[i]);
        }
        return s->as.if_.has_else ? exec_block(ev, &s->as.if_.else_block) : X_NORMAL;
    case ST_WHILE:
        for (;;) {
            Value c = eval(ev, s->as.while_.cond);
            if (ev->error) return X_FAIL;
            if (!c.as.b) return X_NORMAL;
            Exit x = exec_block(ev, &s->as.while_.body);
            if (x == X_BREAK) return X_NORMAL;
            if (x == X_RETURN || x == X_FAIL) return x;
        }
    case ST_FOR: {
        Local *l = s->as.for_.local;
        if (s->as.for_.vars.len) return fail(ev, s->line, "for with several variables");
        if (s->as.for_.iter_kind == FOR_RANGE) {
            Type *t = l->type;
            Value lo = convert_implicit(eval(ev, s->as.for_.lo), t);
            if (ev->error) return X_FAIL;
            Value hi = convert_implicit(eval(ev, s->as.for_.hi), t);
            if (ev->error) return X_FAIL;
            Value step = v_int(1, t);
            if (s->as.for_.step) {
                step = convert_implicit(eval(ev, s->as.for_.step), t);
                if (ev->error) return X_FAIL;
                if (step.as.u == 0) return fail(ev, s->line, "range step can't be 0");
            }
            bool up = !t->is_signed || sv(step) > 0;
            i128 i = big(lo), h = big(hi), st = big(step);
            i128 tmax = t->is_signed ? (((i128)1 << (t->bits - 1)) - 1) : (t->bits >= 64 ? (i128)UINT64_MAX : (((i128)1 << t->bits) - 1));
            i128 tmin = t->is_signed ? -((i128)1 << (t->bits - 1)) : 0;
            for (;;) {
                bool go = up ? (s->as.for_.inclusive ? i <= h : i < h) : (s->as.for_.inclusive ? i >= h : i > h);
                if (!go) return X_NORMAL;
                if (++ev->steps > MAX_STEPS) return fail(ev, s->line, "more than 50 million steps (an endless loop?)");
                set_local(ev, l, v_int((uint64_t)i, t));
                Exit x = exec_block(ev, &s->as.for_.body);
                if (x == X_BREAK) return X_NORMAL;
                if (x == X_RETURN || x == X_FAIL) return x;
                i += st;
                if (i > tmax || i < tmin) return X_NORMAL; /* stops at the type's limits, like the C loop */
            }
        }
        Value it = eval(ev, s->as.for_.iter);
        if (ev->error) return X_FAIL;
        if (s->as.for_.iter_kind == FOR_LIST && it.k == V_LIST) {
            VList *xs = copy(ev, it).as.l; /* the loop holds its own copy */
            for (int i = 0; i < xs->len; i++) {
                set_local(ev, l, xs->items[i]);
                Exit x = exec_block(ev, &s->as.for_.body);
                if (x == X_BREAK) return X_NORMAL;
                if (x == X_RETURN || x == X_FAIL) return x;
            }
            return X_NORMAL;
        }
        if (s->as.for_.iter_kind == FOR_TXT && it.k == V_TXT) {
            const char *p = it.as.s.p;
            int64_t n = it.as.s.n;
            for (int64_t i = 0; i < n;) {
                int64_t j = i + 1;
                while (j < n && ((unsigned char)p[j] & 0xC0) == 0x80) j++;
                set_local(ev, l, v_txt(p + i, j - i));
                Exit x = exec_block(ev, &s->as.for_.body);
                if (x == X_BREAK) return X_NORMAL;
                if (x == X_RETURN || x == X_FAIL) return x;
                i = j;
            }
            return X_NORMAL;
        }
        return fail(ev, s->line, "looping over this");
    }
    case ST_BREAK: return X_BREAK;
    case ST_CONTINUE: return X_CONTINUE;
    case ST_RETURN:
        if (s->as.ret.value) {
            ev->ret = eval(ev, s->as.ret.value);
            if (ev->error) return X_FAIL;
        } else {
            ev->ret = v_void();
        }
        return X_RETURN;
    case ST_COMP_PUSH: {
        if (s->as.push.key) return fail(ev, s->line, "dict comprehensions");
        Value v = eval(ev, s->as.push.value);
        if (ev->error) return X_FAIL;
        Value *r = slot(ev, s->as.push.target);
        list_push(ev, r->as.l, copy(ev, convert_implicit(v, s->as.push.target->type->elem)));
        return X_NORMAL;
    }
    case ST_ARENA: return exec_block(ev, &s->as.arena.body);
    case ST_MATCH: return fail(ev, s->line, "match");
    case ST_RAISE: return fail(ev, s->line, "raise");
    case ST_UNPACK: return fail(ev, s->line, "unpacking");
    case ST_DEFER: return fail(ev, s->line, "defer");
    case ST_UNSAFE: return fail(ev, s->line, "unsafe blocks");
    }
    return fail(ev, s->line, "this statement");
}

static Exit exec_block(Eval *ev, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Exit x = exec(ev, b->items[i]);
        if (x != X_NORMAL) return x;
    }
    return X_NORMAL;
}

/* ------------------------------------------------------------------ */
/* Turning values back into expressions                                */
/* ------------------------------------------------------------------ */

static Expr *new_expr(Arena *a, ExprKind k, Type *t, int line, int col) {
    Expr *e = arena_new(a, Expr);
    e->kind = k;
    e->type = t;
    e->line = line;
    e->col = col;
    return e;
}

static Expr *to_expr(Arena *a, Value v, Type *t, int line, int col) {
    Expr *e;
    switch (v.k) {
    case V_INT: {
        bool neg = t->is_signed && sv(v) < 0;
        e = new_expr(a, EX_INT, t, line, col);
        e->as.int_lit.value = neg ? (uint64_t)0 - v.as.u : v.as.u;
        if (!neg) return e;
        Expr *u = new_expr(a, EX_UNARY, t, line, col);
        u->as.unary.op = TOK_MINUS;
        u->as.unary.operand = e;
        return u;
    }
    case V_FLOAT: {
        e = new_expr(a, EX_FLOAT, t, line, col);
        e->as.float_lit.value = fabs(v.as.f);
        if (!signbit(v.as.f)) return e;
        Expr *u = new_expr(a, EX_UNARY, t, line, col);
        u->as.unary.op = TOK_MINUS;
        u->as.unary.operand = e;
        return u;
    }
    case V_BOOL:
        e = new_expr(a, EX_BOOL, t, line, col);
        e->as.bool_lit = v.as.b;
        return e;
    case V_TXT:
        e = new_expr(a, EX_STRING, t, line, col);
        e->as.str.bytes = v.as.s.p;
        e->as.str.len = (int)v.as.s.n;
        return e;
    case V_LIST:
        e = new_expr(a, EX_LIST, t, line, col);
        for (int i = 0; i < v.as.l->len; i++) vec_push(&e->as.list.items, to_expr(a, v.as.l->items[i], t->elem, line, col));
        return e;
    default: return NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    ConstDecl *cd;
    Value v;
} Done;

static Vec(Done) done_consts;
static Vec(ConstDecl *) running_consts; /* being computed right now: a cycle if seen again */

static Value eval_const(Eval *ev, ConstDecl *cd) {
    for (int i = 0; i < done_consts.len; i++)
        if (done_consts.items[i].cd == cd) return done_consts.items[i].v;
    for (int i = 0; i < running_consts.len; i++)
        if (running_consts.items[i] == cd) FAILV(ev, cd->line, arena_printf(ev->arena, "it depends on itself (through a function)"));
    vec_push(&running_consts, cd);
    Frame f = {0};
    Frame *saved = ev->frame;
    ev->frame = &f; /* a constant's comprehension variables are its own */
    Value v = convert_implicit(eval(ev, cd->value), cd->type);
    ev->frame = saved;
    vec_free(&f.slots);
    running_consts.len--;
    if (!ev->error) {
        Done d = {cd, v};
        vec_push(&done_consts, d);
    }
    return v;
}

bool eval_consts(Module *m, Arena *arena, Diags *diags) {
    bool ok = true;
    done_consts.len = 0;
    for (int i = 0; i < m->consts.len; i++) {
        ConstDecl *cd = m->consts.items[i];
        Eval ev = {0};
        ev.arena = arena;
        Frame top = {0};
        ev.frame = &top;
        Value v = eval_const(&ev, cd);
        vec_free(&top.slots);
        diags->src = cd->mod->src;
        if (ev.error) {
            if (ev.error_fn && ev.error_fn->mod)
                diag_error(diags, cd->line, cd->col, "constant '%s' can't be computed at compile time: %s (in %s, %s line %d)",
                           cd->name, ev.error, ev.error_fn->name, ev.error_fn->mod->src->path, ev.error_line);
            else if (ev.error_line > 0 && ev.error_line != cd->line)
                diag_error(diags, cd->line, cd->col, "constant '%s' can't be computed at compile time: %s (line %d)", cd->name,
                           ev.error, ev.error_line);
            else
                diag_error(diags, cd->line, cd->col, "constant '%s' can't be computed at compile time: %s", cd->name, ev.error);
            ok = false;
            continue;
        }
        cd->folded = to_expr(arena, v, cd->type, cd->line, cd->col);
    }
    vec_free(&done_consts);
    vec_free(&running_consts);
    return ok;
}
