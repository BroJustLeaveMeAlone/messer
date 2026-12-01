/*
 * C code generation.
 *
 * Every Messer function becomes a C function. Expressions are lowered so
 * that anything with an effect (calls) is evaluated into a temporary in
 * source order; pure arithmetic stays inline for readability.
 *
 * Memory (phase 1): numbers, bools and structs of them live on the stack.
 * txt (and structs containing txt) are reference counted, and the compiler
 * inserts every retain/release:
 *   - a value that is stored (variable, field, return) must be "owned" (+1);
 *     reading a variable gives a "borrowed" value, which gets retained when
 *     stored, while fresh results (calls, concatenation) are moved for free
 *   - temporaries are released at the end of their statement
 *   - variables are released when their block ends, and on return/break/
 *     continue for every block being left
 */

#include "codegen.h"
#include "own.h"

#include <math.h>
#include <string.h>

#include "check.h"

extern const char messer_runtime[];
extern const unsigned long messer_runtime_len;

typedef struct {
    const char *name;
    Type *type;
} Owned;

typedef struct {
    const char *code;
    bool owned;  /* a +1 temporary registered for release */
    bool stable; /* can't be changed by later code: temps, literals, constants */
} CVal;

typedef struct {
    Arena *arena;
    Module *mod;
    const CodegenOptions *opts;
    StrBuf *out;
    int indent;
    int tmp;
    FnDecl *fn;
    Vec(Owned) temps;  /* owned temporaries awaiting release */
    Vec(Local *) fixed_now; /* read in place (fixed_name) by the statements being generated: not moved before they end */
    Vec(Owned) locals; /* managed variables in scope, innermost last */
    Vec(int) scopes;   /* locals.len at the start of each open block */
    Vec(int) loops;    /* index into scopes of each enclosing loop body */
    Vec(struct DeferEntry { Block *body; int scope; int unsafe; }) defers; /* pending defer blocks, their scope, unsafe or not */
    Vec(Local *) captures; /* inside a lambda: outside variables, read from env->cN */
    Vec(int) arena_scopes; /* scopes that are with-arena blocks */
    int bin_nest;          /* binary operators being generated inside each other (left operands) */
    StrBuf *lambdas;       /* generated lambda functions (placed before the program's functions) */
    int unsafe;            /* inside unsafe: no bounds or overflow checks */
    Vec(Local *) nocow;    /* lists made unshared before the current loop: writes skip the sharing check */
    Vec(struct FastIdx { Local *list; Local *var; const char *ptr; }) fast; /* inside a checked-once loop: xs[i] is ptr[i] */
    Vec(Type *) soa;       /* list[Struct] types stored as struct-of-arrays */
    Vec(struct WriteBack { const char *code; int mark; }) wbs; /* xs[i] copied out for a method: store it back at the statement's end */
    struct NoteList *notes; /* --explain: what the compiler decided, or NULL */
    Expr *subst;            /* gen_expr gives subst_code for this node (d[k] = f(d.get(k) ?? x): the value found) */
    const char *subst_code;
    Local *fill;            /* [x for i in a..b] of plain values: reserved once, pushes write fill_d[fill_k++] */
    const char *fill_d, *fill_k;
    bool framed;            /* inside a function with a stack-trace frame: statements record their line */
} Gen;

typedef struct {
    int order, line, seq;
    const char *text;
} Note;

struct NoteList {
    Vec(Note) items;
    int moves, shares, borrows, boxes, closures, vcalls, regions, stack_txts;
};

static CVal gen_expr(Gen *g, Expr *e);
static void gen_block(Gen *g, Block *b);

/* ------------------------------------------------------------------ */
/* Output helpers                                                      */
/* ------------------------------------------------------------------ */

static void emit(Gen *g, const char *fmt, ...) {
    for (int i = 0; i < g->indent; i++) sb_puts(g->out, "    ");
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(g->out, fmt, ap);
    va_end(ap);
    sb_putc(g->out, '\n');
}

#define F(...) arena_printf(g->arena, __VA_ARGS__)

static CVal val(const char *code, bool stable) {
    CVal v = {code, false, stable};
    return v;
}

static const char *new_tmp(Gen *g) { return F("_t%d", ++g->tmp); }

/* --explain: record a decision about the code at line of the current function. */
static void note_v(Gen *g, ModuleInfo *mi, int line, const char *fmt, va_list ap) {
    if (!g->notes || mi->is_std) return;
    StrBuf sb = {0};
    sb_vprintf(&sb, fmt, ap);
    Note n = {mi->src->order, line, g->notes->items.len, F("%s:%d: %s", mi->src->path, line, sb_cstr(&sb))};
    sb_free(&sb);
    vec_push(&g->notes->items, n);
}

static void note(Gen *g, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    note_v(g, g->fn && g->fn->mod ? g->fn->mod : g->mod->modules.items[0], line, fmt, ap);
    va_end(ap);
}

static void note_in(Gen *g, ModuleInfo *mi, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    note_v(g, mi, line, fmt, ap);
    va_end(ap);
}

static bool explaining(Gen *g) {
    if (!g->notes) return false;
    ModuleInfo *mi = g->fn && g->fn->mod ? g->fn->mod : g->mod->modules.items[0];
    return !mi->is_std;
}

/* ------------------------------------------------------------------ */
/* Names and types                                                     */
/* ------------------------------------------------------------------ */

/* User names may be any UTF-8; C identifiers must be ASCII. */
static const char *mangle(Gen *g, const char *prefix, const char *name) {
    StrBuf sb = {0};
    sb_puts(&sb, prefix);
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')
            sb_putc(&sb, (char)*p);
        else
            sb_printf(&sb, "_x%02X", *p);
    }
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

/* Names from imported modules carry the module as a prefix: geometry__area */
static const char *qual(Gen *g, ModuleInfo *m, const char *name) {
    return m && m->prefix[0] ? F("%s%s", m->prefix, name) : name;
}

static const char *struct_name(Gen *g, StructDecl *sd) {
    const char *n = mangle(g, "S_", qual(g, sd->mod, sd->name));
    return sd->instance_id ? F("%s__g%d", n, sd->instance_id) : n; /* Heap[int]: S_Heap__g1 */
}
static const char *enum_name(Gen *g, EnumDecl *ed) { return mangle(g, "E_", qual(g, ed->mod, ed->name)); }
static const char *variant_member(Gen *g, Variant *v) { return mangle(g, "v_", v->name); }
static const char *field_name(Gen *g, const char *name) { return mangle(g, "m_", name); }
static const char *local_name(Gen *g, Local *l) {
    const char *n = mangle(g, "v_", l->name);
    return l->narrowed_from ? F("%s__%d", n, l->id) : n; /* the unwrapped p in `if p:` */
}
static const char *const_name(Gen *g, ConstDecl *c) { return mangle(g, "c_", qual(g, c->mod, c->name)); }

static const char *fn_name(Gen *g, FnDecl *fn) {
    if (fn->is_extern) return fn->c_name; /* the C function itself */
    if (fn->owner) return F("%s__%s", struct_name(g, fn->owner), mangle(g, "", fn->name));
    const char *base = mangle(g, "fn_", qual(g, fn->mod, fn->name));
    return fn->generic_of ? F("%s__%d", base, fn->instance_id) : base; /* add__1, add__2: one per type combination */
}

static const char *list_name(Gen *g, Type *t);
static const char *opt_name(Gen *g, Type *t);
static const char *type_tag(Gen *g, Type *t);

static const char *ctype(Gen *g, Type *t) {
    switch (t->kind) {
    case TY_LIST: return list_name(g, t);
    case TY_OPTIONAL: return opt_name(g, t);
    case TY_RESULT: return type_tag(g, t);
    case TY_DICT:
    case TY_TUPLE:
    case TY_FN:
    case TY_INTERFACE: return type_tag(g, t);
    case TY_PTR: return F("%s *", ctype(g, t->elem));
    case TY_TASK: return "msr_taskp"; /* a typedef: `const E *` must mean a pointer to a const handle */
    case TY_CHAN: return "msr_chanp";
    case TY_ERRVAL: return "msr_txt";
    case TY_VOID: return "void";
    case TY_BOOL: return "bool";
    case TY_TXT: return "msr_txt";
    case TY_FLOAT: return t->bits == 32 ? "float" : "double";
    case TY_INT: return F("%sint%d_t", t->is_signed ? "" : "u", t->bits);
    case TY_STRUCT: return struct_name(g, t->decl);
    case TY_ENUM: return enum_name(g, t->enum_decl);
    default: return "int";
    }
}

/* Suffix of runtime helpers: msr_add_i64, msr_floordiv_f32 ... */
static const char *tsuffix(Gen *g, Type *t) {
    if (t->kind == TY_FLOAT) return t->bits == 32 ? "f32" : "f64";
    return F("%c%d", t->is_signed ? 'i' : 'u', t->bits);
}

/* A short name for a type, used to name generated helpers:
   int -> i64, list[txt] -> L_txt, Player? -> O_S_Player */
static const char *type_tag(Gen *g, Type *t) {
    switch (t->kind) {
    case TY_INT:
    case TY_FLOAT: return tsuffix(g, t);
    case TY_BOOL: return "bool";
    case TY_TXT: return "txt";
    case TY_STRUCT: return struct_name(g, t->decl);
    case TY_ENUM: return enum_name(g, t->enum_decl);
    case TY_LIST: return F("L_%s", type_tag(g, t->elem));
    case TY_OPTIONAL: return F("O_%s", type_tag(g, t->elem));
    case TY_RESULT: return t->elem->kind == TY_VOID ? "R_void" : F("R_%s", type_tag(g, t->elem));
    case TY_ERRVAL: return "err";
    case TY_PTR: return F("P_%s", type_tag(g, t->elem));
    case TY_TASK: return t->elem->kind == TY_VOID ? "TK_void" : F("TK_%s", type_tag(g, t->elem));
    case TY_CHAN: return F("CH_%s", type_tag(g, t->elem));
    case TY_DICT: return F("D_%s__%s", type_tag(g, t->key), type_tag(g, t->elem));
    case TY_INTERFACE: return mangle(g, "I_", qual(g, t->iface->mod, t->iface->name));
    case TY_FN: { /* fn(int) -> bool -> F1_i64__bool */
        StrBuf sb = {0};
        sb_printf(&sb, "F%d", t->nelems);
        for (int i = 0; i < t->nelems; i++) sb_printf(&sb, "_%s", type_tag(g, t->elems[i]));
        sb_printf(&sb, "__%s", t->elem->kind == TY_VOID ? "v" : type_tag(g, t->elem));
        const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
        sb_free(&sb);
        return r;
    }
    case TY_TUPLE: { /* (int, txt) -> T2_i64_txt */
        StrBuf sb = {0};
        sb_printf(&sb, "T%d", t->nelems);
        for (int i = 0; i < t->nelems; i++) sb_printf(&sb, "_%s", type_tag(g, t->elems[i]));
        const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
        sb_free(&sb);
        return r;
    }
    default: return "unknown";
    }
}

static const char *list_name(Gen *g, Type *t) { return type_tag(g, t); }
static const char *opt_name(Gen *g, Type *t) { return type_tag(g, t); }

static const char *cast(Gen *g, const char *code, Type *from, Type *to) {
    if (from == to || !from || !to) return code;
    if (to->kind == TY_RESULT) /* return 5 from an int! function */
        return F("((%s){ .ok = true, .val = %s })", ctype(g, to), cast(g, code, from, to->elem));
    if (strcmp(ctype(g, from), ctype(g, to)) == 0) return code; /* same C type (e.g. txt and Error) */
    if (to->kind == TY_OPTIONAL) /* 5 -> int?: wrap */
        return F("((%s){ true, %s })", opt_name(g, to), from == to->elem ? code : cast(g, code, from, to->elem));
    return F("((%s)(%s))", ctype(g, to), code);
}

/* ------------------------------------------------------------------ */
/* Literals                                                            */
/* ------------------------------------------------------------------ */

static const char *int_literal(Gen *g, uint64_t v, bool neg, Type *t) {
    unsigned long long u = (unsigned long long)v;
    if (t->kind == TY_FLOAT) return F("%s%llu.0%s", neg ? "-" : "", u, t->bits == 32 ? "f" : "");
    if (t->is_signed && t->bits == 64) {
        if (neg && v == (uint64_t)1 << 63) return "INT64_MIN";
        return F("%sINT64_C(%llu)", neg ? "-" : "", u);
    }
    if (!t->is_signed && t->bits == 64) return F("UINT64_C(%llu)", u);
    return F("((%s)%s%llu)", ctype(g, t), neg ? "-" : "", u);
}

static const char *float_literal(Gen *g, double v, Type *t) {
    bool f32 = t->bits == 32;
    if (isinf(v)) return f32 ? "HUGE_VALF" : "HUGE_VAL";
    if (isnan(v)) return f32 ? "__builtin_nanf(\"\")" : "__builtin_nan(\"\")";
    char buf[64];
    snprintf(buf, sizeof buf, "%.17g", v);
    if (!strpbrk(buf, ".eE")) strcat(buf, ".0");
    return F("%s%s", buf, f32 ? "f" : "");
}

/* A C string literal for arbitrary bytes. */
static const char *c_string(Gen *g, const char *s, int n) {
    StrBuf sb = {0};
    sb_putc(&sb, '"');
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            sb_putc(&sb, '\\');
            sb_putc(&sb, (char)c);
        } else if (c == '?') {
            sb_puts(&sb, "\\?"); /* no trigraphs */
        } else if (c >= 0x20 && c < 0x7f) {
            sb_putc(&sb, (char)c);
        } else {
            sb_printf(&sb, "\\%03o", c);
        }
    }
    sb_putc(&sb, '"');
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

/* ------------------------------------------------------------------ */
/* Ownership                                                           */
/* ------------------------------------------------------------------ */

static void emit_retain(Gen *g, Type *t, const char *lv) {
    if (t->kind == TY_TXT || t->kind == TY_ERRVAL) emit(g, "msr_txt_retain(%s);", lv);
    else if (t->kind == TY_TASK) emit(g, "msr_task_retain(&%s);", lv);
    else if (t->kind == TY_CHAN) emit(g, "msr_chan_retain(&%s);", lv);
    else if (t->kind == TY_FN) emit(g, "msr_env_retain((%s).env);", lv);
    else if (t->kind == TY_RESULT || t->kind == TY_DICT || t->kind == TY_INTERFACE || (t->kind == TY_TUPLE && type_is_managed(t)))
        emit(g, "%s__retain(&%s);", ctype(g, t), lv);
    else if (t->kind == TY_LIST) emit(g, "%s__retain(&%s);", list_name(g, t), lv);
    else if (t->kind == TY_OPTIONAL && type_is_managed(t)) emit(g, "%s__retain(&%s);", opt_name(g, t), lv);
    else if (t->kind == TY_STRUCT && t->decl->is_managed) emit(g, "%s__retain(&%s);", struct_name(g, t->decl), lv);
    else if (t->kind == TY_ENUM && t->enum_decl->is_managed) emit(g, "%s__retain(&%s);", enum_name(g, t->enum_decl), lv);
}

static void emit_release(Gen *g, Type *t, const char *lv) {
    if (t->kind == TY_TXT || t->kind == TY_ERRVAL) emit(g, "msr_txt_release(%s);", lv);
    else if (t->kind == TY_TASK) emit(g, "msr_task_release(&%s);", lv);
    else if (t->kind == TY_CHAN) emit(g, "msr_chan_release(&%s);", lv);
    else if (t->kind == TY_FN) emit(g, "msr_env_release((%s).env);", lv);
    else if (t->kind == TY_RESULT || t->kind == TY_DICT || t->kind == TY_INTERFACE || (t->kind == TY_TUPLE && type_is_managed(t)))
        emit(g, "%s__release(&%s);", ctype(g, t), lv);
    else if (t->kind == TY_LIST) emit(g, "%s__release(&%s);", list_name(g, t), lv);
    else if (t->kind == TY_OPTIONAL && type_is_managed(t)) emit(g, "%s__release(&%s);", opt_name(g, t), lv);
    else if (t->kind == TY_STRUCT && t->decl->is_managed) emit(g, "%s__release(&%s);", struct_name(g, t->decl), lv);
    else if (t->kind == TY_ENUM && t->enum_decl->is_managed) emit(g, "%s__release(&%s);", enum_name(g, t->enum_decl), lv);
}

/* C expression for a == b (both addressable when they're structs or lists). */
static const char *eq_code(Gen *g, Type *t, const char *a, const char *b) {
    switch (t->kind) {
    case TY_TXT:
    case TY_ERRVAL: return F("msr_txt_eq(%s, %s)", a, b);
    case TY_STRUCT: return F("%s__eq(&%s, &%s)", struct_name(g, t->decl), a, b);
    case TY_LIST: return F("%s__eq(&%s, &%s)", list_name(g, t), a, b);
    case TY_ENUM: return F("%s__eq(&%s, &%s)", enum_name(g, t->enum_decl), a, b);
    case TY_OPTIONAL: return F("%s__eq(&%s, &%s)", opt_name(g, t), a, b);
    case TY_DICT:
    case TY_TUPLE: return F("%s__eq(&%s, &%s)", ctype(g, t), a, b);
    default: return F("(%s == %s)", a, b);
    }
}

typedef Vec(Type *) TypeList;

/* ---- boxed fields (decision 154) ----
   A field that closes a cycle (Field.boxed: left: Node? in Node, or Tree in
   a variant of Tree) is a BX_<T> *: a counted box { rc, val } of the value
   on the heap, NULL for none. Nothing writes through a box: reading the
   field copies the value out (borrowed, like any field read) and storing
   replaces the box, so boxes can be shared freely. */
static const char *bx_name(Gen *g, Type *t) { return F("BX_%s", type_tag(g, t)); }

/* The boxed field a read names (p.left, or left alone in a method), or NULL. */
static Field *boxed_field(Gen *g, Expr *e) {
    if (!field_boxed(e)) return NULL;
    if (e->kind == EX_FIELD) return &e->as.field.object->type->decl->fields.items[e->as.field.field];
    (void)g;
    return &e->as.name.strukt->fields.items[e->as.name.field];
}

/* The field's value read through the box pointer p. */
static const char *bx_get(Gen *g, Field *f, const char *p) {
    return F("%s__%s(%s)", bx_name(g, box_of(f)), f->type->kind == TY_OPTIONAL ? "opt" : "get", p);
}

/* A new box holding v, an owned value of the field's type (moved in). */
static const char *bx_make(Gen *g, Field *f, const char *v) {
    return F("%s__%s(%s)", bx_name(g, box_of(f)), f->type->kind == TY_OPTIONAL ? "from_opt" : "from", v);
}

static void emit_field_retain(Gen *g, Field *f, const char *lv) {
    if (f->boxed) emit(g, "%s__retain(%s);", bx_name(g, box_of(f)), lv);
    else emit_retain(g, f->type, lv);
}

static void emit_field_release(Gen *g, Field *f, const char *lv) {
    if (f->boxed) emit(g, "%s__release(%s);", bx_name(g, box_of(f)), lv);
    else emit_release(g, f->type, lv);
}

static const char *field_eq_code(Gen *g, Field *f, const char *a, const char *b) {
    if (f->boxed) return F("%s__eq(%s, %s)", bx_name(g, box_of(f)), a, b);
    return eq_code(g, f->type, a, b);
}

/* Every type some field boxes, once each. */
static void collect_boxes(Module *m, TypeList *out) {
    for (int i = 0; i < m->structs.len + m->enums.len; i++) {
        bool is_struct = i < m->structs.len;
        int nv = is_struct ? 1 : m->enums.items[i - m->structs.len]->variants.len;
        for (int v = 0; v < nv; v++) {
            FieldList *fl = is_struct ? &m->structs.items[i]->fields : &m->enums.items[i - m->structs.len]->variants.items[v].fields;
            for (int k = 0; k < fl->len; k++) {
                if (!fl->items[k].boxed) continue;
                Type *t = box_of(&fl->items[k]);
                bool seen = false;
                for (int j = 0; j < out->len; j++) seen |= out->items[j] == t;
                if (!seen) vec_push(out, t);
            }
        }
    }
}

/* Evaluate `init` into a new temporary. */
static CVal hoist(Gen *g, Type *t, const char *init, bool owned) {
    const char *n = new_tmp(g);
    emit(g, "%s %s = %s;", ctype(g, t), n, init);
    CVal v = {n, false, true};
    if (owned && type_is_managed(t)) {
        Owned o = {n, t};
        vec_push(&g->temps, o);
        v.owned = true;
    }
    return v;
}

static int stmt_begin(Gen *g) { return g->temps.len; }

static void flush_writebacks(Gen *g, int mark, bool drop) {
    int kept = 0;
    for (int i = 0; i < g->wbs.len; i++) {
        if (g->wbs.items[i].mark >= mark) {
            emit(g, "%s", g->wbs.items[i].code);
            if (!drop) g->wbs.items[kept++] = g->wbs.items[i];
        } else {
            g->wbs.items[kept++] = g->wbs.items[i];
        }
    }
    g->wbs.len = kept;
}

static void stmt_end(Gen *g, int mark) {
    flush_writebacks(g, mark, true);
    for (int i = g->temps.len - 1; i >= mark; i--) emit_release(g, g->temps.items[i].type, g->temps.items[i].name);
    g->temps.len = mark;
}

/* Take an owned temporary out of the release list (it's being stored). */
static bool take_temp(Gen *g, const char *code) {
    for (int i = g->temps.len - 1; i >= 0; i--)
        if (g->temps.items[i].name == code) {
            memmove(&g->temps.items[i], &g->temps.items[i + 1], sizeof(Owned) * (size_t)(g->temps.len - i - 1));
            g->temps.len--;
            return true;
        }
    return false;
}

static bool has_call(Expr *e);
/* A variable nothing in a call can change or free: an immutable local (it
   holds its value until its block ends; a borrowed one only while nothing
   writes its source, own.c), or a parameter. A parameter's value lives in
   the caller, out of this function's reach: a caller passing anything that
   a call could change (a field of self or of the receiver, a var argument's
   variable) to a method that changes its receiver copies it first
   (has_var_arg; the same rule, one call up). Its value needs no copy of its
   own around the call. */
static bool fixed_name(Gen *g, Expr *e) {
    if (!e) return false;
    /* a part of a fixed value: a struct field, a tuple part, a list element */
    if (e->kind == EX_FIELD && e->as.field.object->type && e->as.field.object->type->kind == TY_STRUCT)
        return fixed_name(g, e->as.field.object);
    if (e->kind == EX_INDEX && e->as.index.index->kind != EX_RANGE && e->as.index.object->type &&
        (e->as.index.object->type->kind == TY_LIST || e->as.index.object->type->kind == TY_TUPLE) && !has_call(e->as.index.index))
        return fixed_name(g, e->as.index.object);
    /* self and its fields in a method that doesn't change self */
    if (e->kind == EX_NAME && (e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD))
        return g->fn && g->fn->owner && !g->fn->is_mutating;
    if (e->kind != EX_NAME || e->as.name.ref != REF_LOCAL) return false;
    Local *l = e->as.name.local;
    if (!l || l->is_var || l->by_ref || l->take) return false;
    if (l->is_param && l->sink) return false;
    vec_push(&g->fixed_now, l);
    return true;
}

static bool has_call(Expr *e);
/* materialize, unless e is a name nothing can change (fixed_name). */
static CVal materialize(Gen *g, CVal v, Type *t);
static CVal guard(Gen *g, Expr *e, CVal v) { return fixed_name(g, e) ? v : materialize(g, v, e->type); }
/* Copy a value into a temporary so later code can't change it under us.
   Managed values are retained (and released at the end of the statement). */
static CVal materialize(Gen *g, CVal v, Type *t) {
    if (v.stable || t->kind == TY_VOID) return v;
    if (type_is_managed(t)) {
        CVal r = hoist(g, t, v.code, false);
        emit_retain(g, t, r.code);
        Owned o = {r.code, t};
        vec_push(&g->temps, o);
        r.owned = true;
        return r;
    }
    return hoist(g, t, v.code, false);
}


/* Why storing local l (read by e) can't be a move, or NULL if it can. */
static const char *no_move_reason(Gen *g, Local *l, Expr *e) {
    for (int i = 0; i < g->captures.len; i++)
        if (g->captures.items[i] == l) return "captured by this lambda";
    const char *why = own_no_move(l, e);
    if (why) return why;
    for (int i = 0; i < g->fixed_now.len; i++)
        if (g->fixed_now.items[i] == l) return "read in place earlier in this statement";
    const char *name = local_name(g, l);
    for (int i = 0; i < g->locals.len; i++)
        if (strcmp(g->locals.items[i].name, name) == 0) return NULL;
    return "not owned here";
}

/* The value a new variable l starts with. Normally +1 (owned, released at the
   end of l's block); a borrowed l (own.c) reads the place in place instead,
   with nothing to release. *owns says which it became. */
static const char *gen_owned(Gen *g, Expr *e);
/* var l = place, taken out (own.c: l->take): l gets the value and the place
   is left empty until l is put back, so changing l doesn't copy it. For
   d.get(k) ?? <empty>, a missing key gives the default. */
static const char *gen_lvalue(Gen *g, Expr *e);
static const char *gen_take(Gen *g, Local *l, Expr *init) {
    const char *T = ctype(g, l->type), *v = new_tmp(g);
    if (init->kind == EX_BINARY) { /* d.get(k) ?? dflt */
        Expr *get = init->as.binary.left, *dict = get->as.call.receiver, *key = get->as.call.args.items[0].value;
        const char *D = ctype(g, dict->type), *d = new_tmp(g), *x = new_tmp(g);
        CVal k = gen_expr(g, key);
        emit(g, "%s *%s = &%s;", D, d, gen_lvalue(g, dict));
        emit(g, "%s__unique(%s);", D, d);
        emit(g, "int64_t %s = %s->b ? %s__find(*%s, %s) : -1;", x, d, D, d, cast(g, k.code, key->type, dict->type->key));
        emit(g, "%s %s;", T, v);
        emit(g, "if (%s >= 0) {", x);
        emit(g, "    %s = %s->b->e[%s].val;", v, d, x);
        emit(g, "    %s->b->e[%s].val = (%s){0};", d, x, T);
        emit(g, "} else { /* the default, made only when the key is missing */");
        g->indent++;
        int m = stmt_begin(g);
        Expr *dflt = init->as.binary.right;
        const char *dv = cast(g, gen_owned(g, dflt), dflt->type, l->type);
        emit(g, "%s = %s;", v, dv);
        stmt_end(g, m);
        g->indent--;
        emit(g, "}");
    } else {
        const char *p = new_tmp(g);
        emit(g, "%s *%s = &%s;", T, p, gen_lvalue(g, init));
        emit(g, "%s %s = *%s;", T, v, p);
        emit(g, "*%s = (%s){0};", p, T);
    }
    if (explaining(g))
        note(g, init->line, "'%s' takes the value out and puts it back: changed in place, no copy", l->name);
    return v;
}

/* --explain: why the ownership pass (own.c) left l with a reference of its own. */
static void explain_why(Gen *g, Local *l, int line) {
    switch (l->why) {
    case WHY_LAMBDA_DEFER:
        note(g, line, "'%s' has its own reference: a defer or a lambda uses it", l->name);
        break;
    case WHY_SOURCE_WRITTEN:
        note(g, line, "'%s' has its own reference instead of borrowing: '%s' changes at line %d while '%s' is in use", l->name, l->why_name,
             l->why_line, l->name);
        break;
    case WHY_SOURCE_MOVED:
        note(g, line, "'%s' has its own reference instead of borrowing: '%s' may be moved at line %d while '%s' is in use", l->name,
             l->why_name, l->why_line, l->name);
        break;
    case WHY_KEPT_USE:
        note(g, line, "'%s' is built on the heap, not the stack: line %d keeps it (stores, returns or passes it on)", l->name, l->why_line);
        break;
    case WHY_CAPTURED: note(g, line, "'%s' is built on the heap, not the stack: a lambda captures it", l->name); break;
    case WHY_IN_DEFER: note(g, line, "'%s' is built on the heap, not the stack: a defer uses it", l->name); break;
    default: break;
    }
}
static const char *gen_init(Gen *g, Local *l, Expr *init, bool *owns) {
    *owns = type_is_managed(l->type);
    if (!*owns) return gen_expr(g, init).code;
    if (explaining(g) && l->why && !l->borrowed && !init->stack) explain_why(g, l, init->line);
    if (l->take) return gen_take(g, l, init);
    if (!l->borrowed) return gen_owned(g, init);
    CVal v = gen_expr(g, init);
    if (!v.owned) {
        *owns = false;
        if (explaining(g)) {
            g->notes->borrows++;
            note(g, init->line, "'%s' borrowed: reads its value in place (nothing changes it meanwhile), no reference count", l->name);
        }
        return v.code;
    }
    if (take_temp(g, v.code)) return v.code;
    CVal r = hoist(g, init->type, v.code, false);
    emit_retain(g, init->type, r.code);
    return r.code;
}

/* Evaluate e to a +1 value that the caller will store. */
static const char *gen_owned(Gen *g, Expr *e) {
    if (e->take && e->kind == EX_FIELD && boxed_field(g, e)) { /* p.f = g(p.f): moved out of its box */
        Field *f = boxed_field(g, e);
        const char *slot = F("(%s).%s", gen_lvalue(g, e->as.field.object), field_name(g, f->name));
        if (explaining(g)) note(g, e->line, "the boxed field is moved out of its box (it is replaced right after): no copy");
        return hoist(g, e->type, F("%s__%s(&%s)", bx_name(g, box_of(f)), f->type->kind == TY_OPTIONAL ? "take_opt" : "take", slot),
                     false).code;
    }
    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && type_is_managed(e->type) && e->as.name.local &&
        e->as.name.local->narrowed_from) { /* inside if p:, p's last use: the value moved out of the optional */
        Local *r = e->as.name.local->narrowed_from;
        if (!r->narrowed_from && r->type->kind == TY_OPTIONAL && !r->by_ref && !no_move_reason(g, r, e)) {
            const char *src = local_name(g, r);
            CVal v = hoist(g, e->type, F("(%s).val", src), false);
            emit(g, "%s = (%s){0};", src, ctype(g, r->type));
            if (explaining(g)) {
                g->notes->moves++;
                note(g, e->line, "'%s' moved out of the optional (its last use): no copy, no reference count change", r->name);
            }
            return v.code;
        }
    }
    if (e->kind == EX_TRY && type_is_managed(e->type) && e->as.try_.operand->kind == EX_CALL) {
        /* try f(): the value moves out of the call's result (its own temporary,
           released at the end of the statement: emptied here, so it frees nothing) */
        CVal v = gen_expr(g, e);
        if (v.owned && take_temp(g, v.code)) return v.code;
        const char *t = new_tmp(g);
        emit(g, "%s %s = %s;", ctype(g, e->type), t, v.code);
        emit(g, "%s = (%s){0};", v.code, ctype(g, e->type));
        return t;
    }    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && type_is_managed(e->type)) {
        Local *l = e->as.name.local;
        const char *why = no_move_reason(g, l, e);
        if (!why) { /* the last use: take the value and leave an empty one behind */
            const char *src = local_name(g, l);
            CVal r = hoist(g, e->type, src, false);
            emit(g, "%s = (%s){0};", src, ctype(g, e->type));
            if (explaining(g)) {
                g->notes->moves++;
                note(g, e->line, "'%s' moved (%s): no copy, no reference count change", l->name,
                     e->as.name.overwritten_next ? "replaced by the next statement" : "its last use");
            }
            return r.code;
        }
        if (explaining(g)) {
            g->notes->shares++;
            note(g, e->line, "'%s' shared (+1 reference; %s); a write to either side copies first", l->name, why);
        }
    }
    CVal v = gen_expr(g, e);
    if (!type_is_managed(e->type)) return v.code;
    if (v.owned && take_temp(g, v.code)) return v.code;
    CVal r = hoist(g, e->type, v.code, false);
    emit_retain(g, e->type, r.code);
    return r.code;
}

static void scope_push(Gen *g) { vec_push(&g->scopes, g->locals.len); }

/* Leave the scopes from the innermost down to 	arget: for each, run its
   deferred blocks (newest first), then release its variables. Only emits
   code; the scopes stay open (for return / break / continue / errors). */
static void unwind_to(Gen *g, int target) {
    for (int s = g->scopes.len - 1; s >= target; s--) {
        for (int i = g->defers.len - 1; i >= 0; i--) {
            if (g->defers.items[i].scope != s) continue;
            emit(g, "{ /* defer */");
            int was_unsafe = g->unsafe;
            g->unsafe = g->defers.items[i].unsafe;
            gen_block(g, g->defers.items[i].body);
            g->unsafe = was_unsafe;
            emit(g, "}");
        }
        int from = g->scopes.items[s];
        int to = s + 1 < g->scopes.len ? g->scopes.items[s + 1] : g->locals.len;
        for (int i = to - 1; i >= from; i--) emit_release(g, g->locals.items[i].type, g->locals.items[i].name);
        for (int i = 0; i < g->arena_scopes.len; i++)
            if (g->arena_scopes.items[i] == s) emit(g, "msr_region_end();"); /* after the block's variables */
    }
}

static void scope_pop(Gen *g, bool emit_releases) {
    int s = g->scopes.len - 1;
    if (emit_releases) unwind_to(g, s);
    int kept = 0; /* forget this scope's defers */
    for (int i = 0; i < g->defers.len; i++)
        if (g->defers.items[i].scope != s) g->defers.items[kept++] = g->defers.items[i];
    g->defers.len = kept;
    if (g->arena_scopes.len && vec_last(&g->arena_scopes) == s) g->arena_scopes.len--;
    int mark = g->scopes.items[--g->scopes.len];
    g->locals.len = mark;
}

/* Leave the function with an error: free every pending temporary and every
   variable, then return the failure (or, in main, print it and exit). */
/* Functions that can fail (T!) and are called by name return T; a failure
   puts the error in the thread's error block (msr_fail) and the caller checks
   MSR_FAILING() right after the call. Lambdas, C functions and calls through
   function values or interfaces keep the result struct (R_T); wrappers turn
   one into the other where they meet (thunks, vtables, spawn, main). */
static bool ends_with_jump(Block *b);
static bool flagged(const FnDecl *fn) { return fn && fn->ret && fn->ret->kind == TY_RESULT && !fn->is_extern && !fn->is_lambda; }
static bool flag_call(const Expr *e) {
    return e && e->kind == EX_CALL && (e->as.call.kind == CALL_FN || e->as.call.kind == CALL_METHOD) && flagged(e->as.call.fn);
}
static const char *ret_ctype(Gen *g, FnDecl *fn) {
    if (!flagged(fn)) return ctype(g, fn->ret);
    return fn->ret->elem->kind == TY_VOID ? "void" : ctype(g, fn->ret->elem);
}
/* return; / return (T){0}; for a flagged function that failed */
static const char *ret_zero(Gen *g, FnDecl *fn) {
    return fn->ret->elem->kind == TY_VOID ? "return;" : F("return (%s){0};", ctype(g, fn->ret->elem));
}
/* A flagged call has just run: R_T from it (code: its value, NULL for !) */
static const char *flag_to_result(Gen *g, Type *rt, const char *code) {
    if (rt->elem->kind == TY_VOID)
        return F("(MSR_FAILING() ? (%s){ .ok = false, .err = msr_take_err() } : (%s){ .ok = true })", ctype(g, rt), ctype(g, rt));
    return F("(MSR_FAILING() ? (%s){ .ok = false, .err = msr_take_err() } : (%s){ .ok = true, .val = %s })", ctype(g, rt), ctype(g, rt), code);
}

static void gen_fail(Gen *g, const char *err, int line) {
    flush_writebacks(g, 0, false); /* a method that failed halfway keeps its changes, as with any other layout */
    for (int i = g->temps.len - 1; i >= 0; i--) emit_release(g, g->temps.items[i].type, g->temps.items[i].name);
    unwind_to(g, 0);
    Type *rt = g->fn ? g->fn->ret : NULL;
    if (flagged(g->fn)) { /* after the deferred blocks, which may handle failures of their own */
        emit(g, "msr_fail(%s);", err);
        emit(g, "%s", ret_zero(g, g->fn));
    } else if (rt && rt->kind == TY_RESULT) emit(g, "return (%s){ .ok = false, .err = %s };", ctype(g, rt), err);
    else emit(g, "msr_fail_exit(%s, %d);", err, line);
}

/* Move the current statement's temporaries into the enclosing scope, so a
   jump out of a block (return, break) inside the statement frees them. */
static void temps_to_scope(Gen *g, int mark) {
    for (int i = mark; i < g->temps.len; i++) vec_push(&g->locals, g->temps.items[i]);
    g->temps.len = mark;
}

static void add_local(Gen *g, const char *name, Type *t) {
    if (!type_is_managed(t)) return;
    Owned o = {name, t};
    vec_push(&g->locals, o);
}

/* ------------------------------------------------------------------ */
/* Expression helpers                                                  */
/* ------------------------------------------------------------------ */

static bool has_call(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_CALL:
        if (e->as.call.kind == CALL_BUILTIN) {
            switch (e->as.call.builtin) { /* change nothing, print nothing, can't panic */
            case BI_LEN: case BI_ABS: case BI_MIN: case BI_MAX: case BI_CONTAINS: case BI_STARTS_WITH: case BI_ENDS_WITH: case BI_GET:
                if (has_call(e->as.call.receiver)) return true;
                for (int i = 0; i < e->as.call.args.len; i++)
                    if (has_call(e->as.call.args.items[i].value)) return true;
                return false;
            default: break;
            }
        }
        return true;
    case EX_UNARY: return has_call(e->as.unary.operand);
    case EX_BINARY: return has_call(e->as.binary.left) || has_call(e->as.binary.right);
    case EX_COND: return has_call(e->as.cond.cond) || has_call(e->as.cond.then) || has_call(e->as.cond.els);
    case EX_FIELD: return has_call(e->as.field.object);
    case EX_BOX: return has_call(e->as.box.operand);
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (has_call(e->as.list.items.items[i])) return true;
        return false;
    case EX_COMP: return true; /* runs a loop */
    case EX_SPAWN: return true;
    case EX_INDEX: return has_call(e->as.index.object) || has_call(e->as.index.index);
    case EX_RANGE: return has_call(e->as.range.lo) || has_call(e->as.range.hi);
    case EX_LIST:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (has_call(e->as.list.items.items[i])) return true;
        return false;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (has_call(e->as.interp.parts.items[i].expr)) return true;
        return false;
    default: return false;
    }
}

/* Simple enough to evaluate eagerly: no calls, nothing that can panic. */
static bool is_trivial(Expr *e) {
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STRING: case EX_NAME:
        return true;
    case EX_FIELD:
        return is_trivial(e->as.field.object);
    case EX_UNARY:
        return e->as.unary.op == TOK_NOT && is_trivial(e->as.unary.operand);
    case EX_BINARY:
        switch (e->as.binary.op) {
        case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE:
        case TOK_AND: case TOK_OR:
            return is_trivial(e->as.binary.left) && is_trivial(e->as.binary.right);
        default:
            return false;
        }
    default:
        return false;
    }
}

/* How to reach a variable here: env->cN inside a lambda that captured it. */
static const char *local_ref(Gen *g, Local *l) {
    for (int i = 0; i < g->captures.len; i++)
        if (g->captures.items[i] == l) return F("env->c%d", i);
    return l->by_ref ? F("(*%s)", local_name(g, l)) : local_name(g, l);
}

static bool is_soa(Gen *g, Type *lt);

/* ps[i] (not a slice) where ps is a struct-of-arrays list */
static bool soa_elem(Gen *g, Expr *e) {
    return e->kind == EX_INDEX && e->as.index.index->kind != EX_RANGE && e->as.index.object->type &&
           e->as.index.object->type->kind == TY_LIST && is_soa(g, e->as.index.object->type);
}

static bool in_nocow(Gen *g, Expr *lst) {
    if (lst->kind != EX_NAME || lst->as.name.ref != REF_LOCAL) return false;
    for (int k = 0; k < g->nocow.len; k++)
        if (g->nocow.items[k] == lst->as.name.local) return true;
    return false;
}

/* (S){ .x = p_x[i], ... } and p_x[i] = v.x; ... for the per-field pointers of a checked-once loop */
static const char *soa_gather(Gen *g, Type *lt, const char *fp, const char *idx) {
    FieldList *fs = &lt->elem->decl->fields;
    StrBuf sb = {0};
    sb_printf(&sb, "((%s){ ", ctype(g, lt->elem));
    for (int i = 0; i < fs->len; i++) {
        const char *f = field_name(g, fs->items[i].name);
        sb_printf(&sb, "%s.%s = (%s_%s)[%s]", i ? ", " : "", f, fp, f, idx);
    }
    sb_puts(&sb, " })");
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

static const char *soa_scatter(Gen *g, Type *lt, const char *fp, const char *idx, const char *v) {
    FieldList *fs = &lt->elem->decl->fields;
    StrBuf sb = {0};
    for (int i = 0; i < fs->len; i++) {
        const char *f = field_name(g, fs->items[i].name);
        sb_printf(&sb, "%s(%s_%s)[%s] = (%s).%s;", i ? " " : "", fp, f, idx, v, f);
    }
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

static const char *fast_ptr(Gen *g, Expr *e);

/* reading ps[i].x: straight from the field's array */
static CVal gen_soa_field(Gen *g, Expr *e) {
    Expr *ixe = e->as.field.object, *lst = ixe->as.index.object, *ix = ixe->as.index.index;
    const char *L = list_name(g, lst->type), *f = field_name(g, e->as.field.name);
    CVal o = gen_expr(g, lst);
    if (has_call(ix)) o = guard(g, lst, o);
    CVal i = gen_expr(g, ix);
    const char *ic = cast(g, i.code, ix->type, &type_i64);
    const char *fp = fast_ptr(g, ixe);
    if (fp) return val(F("(%s_%s)[%s]", fp, f, ic), false);
    if (g->unsafe) return val(F("(*%s__f_%s_raw(%s, %s))", L, f, o.code, ic), false);
    return val(F("(*%s__f_%s(%s, %s, %d))", L, f, o.code, ic, e->line), false);
}

/* Is this xs[i + k] inside a loop whose bounds were checked once? Then its
   element is (ptr)[i + k], no check. */
static const char *fast_ptr(Gen *g, Expr *e) {
    if (!g->fast.len || e->kind != EX_INDEX) return NULL;
    Expr *o = e->as.index.object, *ix = e->as.index.index;
    if (o->kind != EX_NAME || o->as.name.ref != REF_LOCAL) return NULL;
    Expr *v = ix;
    if (ix->kind == EX_BINARY && (ix->as.binary.op == TOK_PLUS || ix->as.binary.op == TOK_MINUS) &&
        ix->as.binary.right->kind == EX_INT)
        v = ix->as.binary.left;
    if (v->kind != EX_NAME || v->as.name.ref != REF_LOCAL) return NULL;
    for (int k = 0; k < g->fast.len; k++)
        if (g->fast.items[k].list == o->as.name.local && g->fast.items[k].var == v->as.name.local) return g->fast.items[k].ptr;
    return NULL;
}

/* An assignable C expression for a name/field/index chain. Indexing goes
   through at_mut, which makes a shared list buffer unique first (copy on write). */
static const char *gen_lvalue(Gen *g, Expr *e) {
    if (e->kind == EX_FIELD && soa_elem(g, e->as.field.object)) { /* ps[i].x in a struct-of-arrays list */
        Expr *ixe = e->as.field.object, *lst = ixe->as.index.object, *ix = ixe->as.index.index;
        const char *L = list_name(g, lst->type), *f = field_name(g, e->as.field.name);
        const char *base = gen_lvalue(g, lst);
        CVal i = gen_expr(g, ix);
        if (!i.stable) i = hoist(g, &type_i64, cast(g, i.code, ix->type, &type_i64), false);
        const char *ic = cast(g, i.code, ix->type, &type_i64);
        const char *fp = fast_ptr(g, ixe);
        if (fp) return F("(%s_%s)[%s]", fp, f, ic);
        bool nocow = in_nocow(g, lst);
        if (nocow && g->unsafe) return F("(*%s__f_%s_raw(%s, %s))", L, f, base, ic);
        if (nocow) return F("(*%s__f_%s_nc(&%s, %s, %d))", L, f, base, ic, e->line);
        if (g->unsafe) return F("(*%s__f_%s_mut_raw(&%s, %s))", L, f, base, ic);
        return F("(*%s__f_%s_mut(&%s, %s, %d))", L, f, base, ic, e->line);
    }
    if (e->kind == EX_FIELD) return F("(%s).%s", gen_lvalue(g, e->as.field.object), field_name(g, e->as.field.name));
    if (e->kind == EX_INDEX && e->as.index.object->type->kind == TY_PTR) { /* p[i] = v */
        CVal p = gen_expr(g, e->as.index.object);
        CVal i = gen_expr(g, e->as.index.index);
        return F("(%s)[%s]", p.code, cast(g, i.code, e->as.index.index->type, &type_i64));
    }
    if (e->kind == EX_INDEX) {
        Expr *obj = e->as.index.object, *ix = e->as.index.index;
        const char *base = gen_lvalue(g, obj);
        if (obj->type->kind == TY_DICT) {
            CVal k = guard(g, ix, gen_expr(g, ix));
            return F("(*%s__at_mut(&%s, %s, %d))", ctype(g, obj->type), base, cast(g, k.code, ix->type, obj->type->key), e->line);
        }
        CVal i = gen_expr(g, ix);
        if (!i.stable) i = hoist(g, &type_i64, cast(g, i.code, ix->type, &type_i64), false);
        const char *fp = fast_ptr(g, e);
        if (is_soa(g, obj->type)) { /* a whole element: copy it out, store it back at the end of the statement */
            const char *L = list_name(g, obj->type), *E = ctype(g, obj->type->elem);
            const char *idx = cast(g, i.code, ix->type, &type_i64);
            const char *tmp = new_tmp(g), *wb;
            if (fp) {
                emit(g, "%s %s = %s;", E, tmp, soa_gather(g, obj->type, fp, idx));
                wb = soa_scatter(g, obj->type, fp, idx, tmp);
            } else if (g->unsafe) {
                emit(g, "%s %s = %s__get_raw(%s, %s);", E, tmp, L, base, idx);
                wb = F("%s__set_raw(&%s, %s, %s);", L, base, idx, tmp);
            } else {
                emit(g, "%s %s = %s__get_c(%s, %s, %d);", E, tmp, L, base, idx, e->line);
                wb = F("%s__set%s(&%s, %s, %s, %d);", L, in_nocow(g, obj) ? "_nc" : "", base, idx, tmp, e->line);
            }
            struct WriteBack w = {wb, g->temps.len};
            vec_push(&g->wbs, w);
            return tmp;
        }
        if (fp) return F("(%s)[%s]", fp, cast(g, i.code, ix->type, &type_i64));
        bool nocow = false;
        if (obj->kind == EX_NAME && obj->as.name.ref == REF_LOCAL)
            for (int k = 0; k < g->nocow.len; k++) nocow |= g->nocow.items[k] == obj->as.name.local;
        if (nocow && g->unsafe) return F("(*%s__at_raw(%s, %s))", list_name(g, obj->type), base, cast(g, i.code, ix->type, &type_i64));
        if (nocow) return F("(*%s__at_mut_nc(&%s, %s, %d))", list_name(g, obj->type), base, cast(g, i.code, ix->type, &type_i64), e->line);
        if (g->unsafe) return F("(*%s__at_mut_raw(&%s, %s))", list_name(g, obj->type), base, cast(g, i.code, ix->type, &type_i64));
        return F("(*%s__at_mut(&%s, %s, %d))", list_name(g, obj->type), base, cast(g, i.code, ix->type, &type_i64), e->line);
    }
    switch (e->as.name.ref) {
    case REF_LOCAL:
        return local_ref(g, e->as.name.local);
    case REF_SELF: return "(*self)";
    case REF_FIELD: return F("self->%s", field_name(g, g->fn->owner->fields.items[e->as.name.field].name));
    case REF_CONST: return const_name(g, e->as.name.cnst);
    default: return "0";
    }
}

static bool is_lvalue(Expr *e) {
    while (e->kind == EX_FIELD || (e->kind == EX_INDEX && e->as.index.object->type->kind == TY_LIST &&
                                   e->as.index.index->kind != EX_RANGE)) {
        if (field_boxed(e)) return false; /* read through a box: a value, not a place */
        e = e->kind == EX_FIELD ? e->as.field.object : e->as.index.object;
    }
    if (field_boxed(e)) return false;
    return e->kind == EX_NAME && (e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_SELF ||
                                  e->as.name.ref == REF_FIELD || e->as.name.ref == REF_CONST);
}

/* A place a mutating method can change where it is: is_lvalue's, plus dict
   elements on the way (d[k].bump(), self.d[k].bump(), dl[1][0].bump()):
   gen_lvalue makes the dict unshared and gives the element's address. */
static bool is_mut_place(Expr *e) {
    while (e->kind == EX_FIELD ||
           (e->kind == EX_INDEX && (e->as.index.object->type->kind == TY_LIST || e->as.index.object->type->kind == TY_DICT) &&
            e->as.index.index->kind != EX_RANGE)) {
        if (field_boxed(e)) return false;
        e = e->kind == EX_FIELD ? e->as.field.object : e->as.index.object;
    }
    if (field_boxed(e)) return false;
    return e->kind == EX_NAME && (e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD);
}

static const char *binop(Gen *g, TokenKind op, Type *ot, const char *a, const char *b, int line) {
    bool isint = ot->kind == TY_INT;
    bool istxt = ot->kind == TY_TXT || ot->kind == TY_ERRVAL; /* an Error compares by its message */
    const char *s = (isint || ot->kind == TY_FLOAT) ? tsuffix(g, ot) : "";
    bool f32 = ot->kind == TY_FLOAT && ot->bits == 32;
    if (g->unsafe && isint && (op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR)) /* unchecked: wraps around */
        return F("((%s)((uint64_t)(%s) %s (uint64_t)(%s)))", ctype(g, ot), a, op == TOK_PLUS ? "+" : op == TOK_MINUS ? "-" : "*", b);
    switch (op) {
    case TOK_PLUS:
        if (istxt) return F("msr_txt_concat(%s, %s)", a, b);
        return isint ? F("msr_add_%s(%s, %s, %d)", s, a, b, line) : F("(%s + %s)", a, b);
    case TOK_MINUS: return isint ? F("msr_sub_%s(%s, %s, %d)", s, a, b, line) : F("(%s - %s)", a, b);
    case TOK_STAR: return isint ? F("msr_mul_%s(%s, %s, %d)", s, a, b, line) : F("(%s * %s)", a, b);
    case TOK_SLASH: return isint ? F("msr_div_%s(%s, %s, %d)", s, a, b, line) : F("(%s / %s)", a, b);
    case TOK_SLASHSLASH:
        return isint ? F("msr_floordiv_%s(%s, %s, %d)", s, a, b, line) : F("msr_floordiv_%s(%s, %s)", s, a, b);
    case TOK_PERCENT:
        return isint ? F("msr_mod_%s(%s, %s, %d)", s, a, b, line) : F("msr_mod_%s(%s, %s)", s, a, b);
    case TOK_STARSTAR:
        return isint ? F("msr_pow_%s(%s, %s, %d)", s, a, b, line) : F("%s(%s, %s)", f32 ? "powf" : "pow", a, b);
    case TOK_AMP: return F("((%s)(%s & %s))", ctype(g, ot), a, b);
    case TOK_PIPE: return F("((%s)(%s | %s))", ctype(g, ot), a, b);
    case TOK_CARET: return F("((%s)(%s ^ %s))", ctype(g, ot), a, b);
    case TOK_SHL: return F("msr_shl_%s(%s, (int64_t)(%s), %d)", s, a, b, line);
    case TOK_SHR: return F("msr_shr_%s(%s, (int64_t)(%s), %d)", s, a, b, line);
    case TOK_EQEQ: return istxt ? F("msr_txt_eq(%s, %s)", a, b) : F("(%s == %s)", a, b);
    case TOK_BANGEQ: return istxt ? F("(!msr_txt_eq(%s, %s))", a, b) : F("(%s != %s)", a, b);
    case TOK_LT: return istxt ? F("(msr_txt_cmp(%s, %s) < 0)", a, b) : F("(%s < %s)", a, b);
    case TOK_LE: return istxt ? F("(msr_txt_cmp(%s, %s) <= 0)", a, b) : F("(%s <= %s)", a, b);
    case TOK_GT: return istxt ? F("(msr_txt_cmp(%s, %s) > 0)", a, b) : F("(%s > %s)", a, b);
    case TOK_GE: return istxt ? F("(msr_txt_cmp(%s, %s) >= 0)", a, b) : F("(%s >= %s)", a, b);
    default: return "0";
    }
}

/* Append a value to a text builder (sbp is a msr_sb pointer expression). */
static void gen_append(Gen *g, const char *sbp, const char *code, Type *t, const char *spec, bool repr) {
    FormatSpec fs = {0, false, 0, -1};
    if (spec) parse_format_spec(spec, &fs);
    const char *start = NULL;
    if (fs.width > 0) {
        start = new_tmp(g);
        emit(g, "int64_t %s = (%s)->len;", start, sbp);
    }
    switch (t->kind) {
    case TY_BOOL: emit(g, "msr_sb_bool(%s, %s);", sbp, code); break;
    case TY_INT:
        if (t->is_signed) emit(g, "msr_sb_i64(%s, (int64_t)(%s));", sbp, code);
        else emit(g, "msr_sb_u64(%s, (uint64_t)(%s));", sbp, code);
        break;
    case TY_FLOAT:
        if (fs.precision >= 0) emit(g, "msr_sb_fixed(%s, (double)(%s), %d);", sbp, code, fs.precision);
        else emit(g, "msr_sb_%s(%s, %s);", t->bits == 32 ? "f32" : "f64", sbp, code);
        break;
    case TY_TXT:
    case TY_ERRVAL: emit(g, repr ? "msr_sb_txt_repr(%s, %s);" : "msr_sb_txt(%s, %s);", sbp, code); break;
    case TY_STRUCT: emit(g, "%s__repr(%s, &%s);", struct_name(g, t->decl), sbp, code); break;
    case TY_LIST: emit(g, "%s__repr(%s, &%s);", list_name(g, t), sbp, code); break;
    case TY_ENUM: emit(g, "%s__repr(%s, &%s);", enum_name(g, t->enum_decl), sbp, code); break;
    case TY_DICT:
    case TY_TUPLE:
    case TY_INTERFACE: emit(g, "%s__repr(%s, &%s);", ctype(g, t), sbp, code); break;
    case TY_FN: emit(g, "msr_sb_cstr(%s, \"<fn>\");", sbp); break;
    case TY_TASK: emit(g, "msr_sb_cstr(%s, \"<task>\");", sbp); break;
    case TY_CHAN: emit(g, "msr_sb_cstr(%s, \"<channel>\");", sbp); break;
    case TY_OPTIONAL:
        emit(g, "if ((%s).has) {", code);
        g->indent++;
        gen_append(g, sbp, F("(%s).val", code), t->elem, spec, repr);
        g->indent--;
        emit(g, "} else {");
        emit(g, "    msr_sb_cstr(%s, \"none\");", sbp);
        emit(g, "}");
        break;
    default: break;
    }
    if (start) {
        char align = fs.align ? fs.align : 0;
        emit(g, "msr_sb_pad(%s, %s, %d, %s, %s, %s);", sbp, start, fs.width,
             align ? F("'%c'", align) : "0", fs.zero ? "true" : "false", type_is_numeric(t) ? "true" : "false");
    }
}

/* ------------------------------------------------------------------ */
/* Calls                                                               */
/* ------------------------------------------------------------------ */

/* Evaluate argument expressions left to right; values that later calls could
   change are copied first. */
static const char *gen_owned(Gen *g, Expr *e);
/* owned[i] (may be NULL): argument i is passed owned (a kept parameter,
   own.c), so it is moved or retained here and nobody releases it after. */
static void gen_args(Gen *g, Expr **exprs, int n, CVal *out, bool retain_managed, const bool *owned) {
    for (int i = 0; i < n; i++) {
        bool later_calls = false;
        for (int j = i + 1; j < n; j++)
            if (exprs[j] && has_call(exprs[j])) later_calls = true;
        if (!exprs[i]) continue;
        if (owned && owned[i]) {
            out[i] = val(gen_owned(g, exprs[i]), true);
            continue;
        }
        CVal v = gen_expr(g, exprs[i]);
        if ((later_calls || (retain_managed && type_is_managed(exprs[i]->type) && !v.owned)) && !fixed_name(g, exprs[i]))
            v = materialize(g, v, exprs[i]->type);
        out[i] = v;
    }
}

static CVal gen_user_call(Gen *g, Expr *e) {
    FnDecl *fn = e->as.call.fn;
    int n = e->as.call.args.len;
    StrBuf args = {0};
    const char *callee = NULL;

    if (e->as.call.kind == CALL_IFACE) { /* shape.area() -> shape.vt->m_area(shape.box) */
        if (explaining(g)) {
            g->notes->vcalls++;
            note(g, e->line, "%s.%s(): dynamic call through a vtable (can't be inlined)", e->as.call.receiver->type->name, e->as.call.callee->kind == EX_FIELD ? e->as.call.callee->as.field.name : "method");
        }
        Expr *recv = e->as.call.receiver;
        CVal o = gen_expr(g, recv);
        bool later_calls = false;
        for (int i = 0; i < n; i++) later_calls |= has_call(e->as.call.args.items[i].value);
        if (later_calls) o = guard(g, recv, o);
        else if (!o.stable) o = hoist(g, recv->type, o.code, false);
        sb_printf(&args, "(%s).box", o.code);
        callee = F("(%s).vt->%s", o.code, mangle(g, "m_", fn->name));
    } else if (fn->owner) {
        Expr *recv = e->as.call.receiver;
        if (!recv) {
            sb_puts(&args, "self");
        } else if (fn->is_mutating && (is_lvalue(recv) || is_mut_place(recv))) {
            sb_printf(&args, "&%s", gen_lvalue(g, recv));
        } else if (is_lvalue(recv)) { /* read-only: no copy-on-write needed */
            sb_printf(&args, "&%s", gen_expr(g, recv).code);
        } else {
            CVal r = gen_expr(g, recv);
            if (!r.stable) r = hoist(g, recv->type, r.code, false);
            sb_printf(&args, "&%s", r.code);
        }
    }

    Expr **exprs = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
    CVal *vals = arena_alloc(g->arena, sizeof(CVal) * (size_t)(n + 1));
    bool *owned = arena_alloc(g->arena, sizeof(bool) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        exprs[i] = fn->params.items[i].is_var ? NULL : e->as.call.args.items[i].value;
        Type *at = e->as.call.args.items[i].value->type, *pt = fn->params.items[i].local ? fn->params.items[i].local->type : NULL;
        owned[i] = (e->as.call.kind == CALL_FN || e->as.call.kind == CALL_METHOD) && pt && fn->params.items[i].local->sink &&
                   (at == pt || (pt->kind == TY_OPTIONAL && pt->elem == at)); /* a T for a kept T?: wrapped after */
    }
    gen_args(g, exprs, n, vals, e->as.call.has_var_arg, owned);

    for (int i = 0; i < n; i++) {
        Param *p = &fn->params.items[i];
        Expr *a = e->as.call.args.items[i].value;
        if (args.len) sb_puts(&args, ", ");
        if (p->is_var) {
            sb_printf(&args, "&%s", gen_lvalue(g, a));
        } else if (p->local->by_ref) {
            const char *code = vals[i].code;
            if (!vals[i].stable && !is_lvalue(a)) code = hoist(g, a->type, code, false).code;
            sb_printf(&args, "&%s", code);
        } else {
            sb_puts(&args, cast(g, vals[i].code, a->type, p->local->type));
        }
    }
    const char *call = F("%s(%s)", callee ? callee : fn_name(g, fn), sb_cstr(&args));
    sb_free(&args);
    Type *rt = fn->ret;
    if (e->as.call.kind != CALL_IFACE && flagged(fn)) rt = rt->elem; /* T: a failure is in the error block */
    if (rt->kind == TY_VOID) {
        emit(g, "%s;", call);
        return val("", true);
    }
    return hoist(g, rt, call, true);
}

/* "{ .m_a = x, .m_b = y }" for a constructor's fields, evaluated in field
   order; owned values move into the new value. */
static const char *gen_field_inits(Gen *g, FieldList *fields, Expr **vals) {
    StrBuf init = {0};
    sb_putc(&init, '{');
    for (int f = 0; f < fields->len; f++) {
        Field *fd = &fields->items[f];
        Expr *v = vals[f] ? vals[f] : fd->default_value;
        bool later_calls = false;
        for (int k = f + 1; k < fields->len; k++) {
            Expr *w = vals[k] ? vals[k] : fields->items[k].default_value;
            if (has_call(w)) later_calls = true;
        }
        const char *code;
        if (type_is_managed(fd->type)) {
            code = cast(g, gen_owned(g, v), v->type, fd->type);
            if (fd->boxed) code = bx_make(g, fd, code); /* the owned value moves into a new box */
        } else {
            CVal c = gen_expr(g, v);
            if (later_calls) c = guard(g, v, c);
            code = cast(g, c.code, v->type, fd->type);
        }
        sb_printf(&init, "%s.%s = %s", f ? ", " : "", field_name(g, fd->name), code);
    }
    sb_putc(&init, '}');
    const char *r = arena_strndup(g->arena, sb_cstr(&init), init.len);
    sb_free(&init);
    return r;
}

static CVal gen_construct(Gen *g, Expr *e) {
    StructDecl *sd = e->as.call.strukt;
    if (sd->fields.len == 0) return hoist(g, sd->type, F("(%s){0}", struct_name(g, sd)), true);
    return hoist(g, sd->type, F("(%s)%s", struct_name(g, sd), gen_field_inits(g, &sd->fields, e->as.call.field_values)),
                 true);
}

/* Shape.Circle(2.0) -> (E_Shape){ .tag = 0, .u.v_Circle = { .m_r = 2.0 } } */
static CVal gen_variant(Gen *g, Expr *e) {
    EnumDecl *ed = e->as.call.enum_decl;
    Variant *v = &ed->variants.items[e->as.call.variant];
    const char *inits = gen_field_inits(g, &v->fields, e->as.call.field_values);
    return hoist(g, ed->type,
                 F("(%s){ .tag = %d, .u.%s = %s }", enum_name(g, ed), e->as.call.variant, variant_member(g, v), inits),
                 true);
}

/* A text builder in a stack area, for text own.c found is only read
   (Expr.stack); finished with msr_sb_finish_on. */
static const char *stack_sb(Gen *g, int line) {
    const char *sb = new_tmp(g), *area = new_tmp(g);
    emit(g, "_Alignas(8) char %s[sizeof(msr_strbuf) + %d];", area, OWN_STACK_TXT);
    emit(g, "msr_sb %s = msr_sb_on(%s, sizeof %s);", sb, area, area);
    if (explaining(g)) {
        g->notes->stack_txts++;
        note(g, line, "text only read here: built on the stack, no allocation");
    }
    return sb;
}

static CVal gen_to_txt(Gen *g, Expr *arg);

static CVal gen_to_txt_on(Gen *g, Expr *e, Expr *arg) {
    if (!e->stack || arg->type->kind == TY_TXT) return gen_to_txt(g, arg);
    CVal v = gen_expr(g, arg);
    const char *sb = stack_sb(g, e->line);
    gen_append(g, F("&%s", sb), v.code, arg->type, NULL, false);
    return hoist(g, &type_txt, F("msr_sb_finish_on(&%s)", sb), true);
}

static CVal gen_to_txt(Gen *g, Expr *arg) {
    CVal v = gen_expr(g, arg);
    if (arg->type->kind == TY_TXT) {
        if (v.owned) return v;
        CVal r = hoist(g, &type_txt, v.code, false);
        emit_retain(g, &type_txt, r.code);
        Owned o = {r.code, &type_txt};
        vec_push(&g->temps, o);
        r.owned = true;
        return r;
    }
    const char *sb = new_tmp(g);
    emit(g, "msr_sb %s = msr_sb_new();", sb);
    gen_append(g, F("&%s", sb), v.code, arg->type, NULL, false);
    return hoist(g, &type_txt, F("msr_sb_finish(&%s)", sb), true);
}

static CVal gen_convert(Gen *g, Expr *e) {
    Type *to = e->as.call.conv;
    Expr *arg = e->as.call.args.items[0].value;
    if (to->kind == TY_TXT) return gen_to_txt_on(g, e, arg);
    if (to->kind == TY_ERRVAL) return gen_expr(g, arg); /* Error("msg") holds the message */
    Type *from = arg->type;
    CVal v = gen_expr(g, arg);
    if (from == to) return v;
    const char *ct = ctype(g, to);
    if (to->kind == TY_FLOAT || from->kind == TY_BOOL) return val(F("((%s)(%s))", ct, v.code), v.stable);
    /* to an integer type */
    if (from->kind == TY_FLOAT)
        return hoist(g, to, F("msr_%s_from_f64((double)(%s), %d)", tsuffix(g, to), v.code, e->line), false);
    if (from->kind == TY_INT) {
        bool widening = (from->is_signed == to->is_signed && to->bits >= from->bits) ||
                        (!from->is_signed && to->is_signed && to->bits > from->bits);
        if (widening) return val(F("((%s)(%s))", ct, v.code), v.stable);
        if (from->is_signed)
            return hoist(g, to, F("msr_%s_from_i64((int64_t)(%s), %d)", tsuffix(g, to), v.code, e->line), false);
        return hoist(g, to, F("msr_%s_from_u64((uint64_t)(%s), %d)", tsuffix(g, to), v.code, e->line), false);
    }
    return v;
}

/* task[R]'s C struct (TK_...): the task header, then the result; its drop
   releases the result. Emitted once per R, before the code that uses it. */
static Vec(Type *) tasks_done;
static const char *task_struct(Gen *g, Type *tt) {
    const char *K = type_tag(g, tt);
    for (int i = 0; i < tasks_done.len; i++)
        if (tasks_done.items[i] == tt) return K;
    vec_push(&tasks_done, tt);
    StrBuf *o = g->lambdas;
    Type *r = tt->elem;
    if (r->kind == TY_VOID) sb_printf(o, "typedef struct { msr_task h; } %s;\n", K);
    else sb_printf(o, "typedef struct { msr_task h; %s res; } %s;\n", ctype(g, r), K);
    Gen saved = *g;
    StrBuf buf = {0};
    g->out = &buf;
    g->indent = 0;
    emit(g, "static void %s__drop(msr_task *t) {", K);
    g->indent++;
    emit(g, "(void)t;");
    if (r->kind != TY_VOID) emit_release(g, r, F("((%s *)t)->res", K));
    g->indent--;
    emit(g, "}");
    sb_putn(o, sb_cstr(&buf), buf.len);
    sb_free(&buf);
    *g = saved;
    return K;
}

/* spawn f(a, b): a block {task header, result, arguments} (SP<n>), run on a
   new thread by SP<n>__run: the arguments are handed over (owned) when the
   task starts and released by the thread once f returns (kept parameters
   take theirs over, as in any call). */
static int spawn_sites;
static CVal gen_spawn(Gen *g, Expr *e) {
    Expr *call = e->as.spawn.call;
    FnDecl *fn = call->as.call.fn;
    const char *K = task_struct(g, e->type);
    int id = e->as.spawn.id = ++spawn_sites;
    int n = call->as.call.args.len;
    StrBuf *o = g->lambdas;
    sb_printf(o, "typedef struct {\n    %s k;\n", K);
    for (int i = 0; i < n; i++) sb_printf(o, "    %s a%d;\n", ctype(g, fn->params.items[i].local->type), i);
    sb_printf(o, "} SP%d;\n", id);
    {
        Gen saved = *g;
        StrBuf buf = {0};
        g->out = &buf;
        g->indent = 0;
        emit(g, "static void SP%d__run(msr_task *t) {", id);
        g->indent++;
        emit(g, "SP%d *s = (SP%d *)t;", id, id);
        StrBuf args = {0};
        for (int i = 0; i < n; i++)
            sb_printf(&args, "%s%ss->a%d", i ? ", " : "", fn->params.items[i].local->by_ref ? "&" : "", i);
        if (fn->ret->kind == TY_VOID) emit(g, "%s(%s);", fn_name(g, fn), sb_cstr(&args));
        else if (flagged(fn) && fn->ret->elem->kind == TY_VOID) {
            emit(g, "%s(%s);", fn_name(g, fn), sb_cstr(&args));
            emit(g, "s->k.res = %s;", flag_to_result(g, fn->ret, NULL));
        } else if (flagged(fn)) {
            emit(g, "%s v = %s(%s);", ctype(g, fn->ret->elem), fn_name(g, fn), sb_cstr(&args));
            emit(g, "s->k.res = %s;", flag_to_result(g, fn->ret, "v"));
        } else emit(g, "s->k.res = %s(%s);", fn_name(g, fn), sb_cstr(&args));
        sb_free(&args);
        for (int i = 0; i < n; i++) { /* the thread's copies of the arguments, done with */
            Local *p = fn->params.items[i].local;
            if (!p->sink) emit_release(g, p->type, F("s->a%d", i));
        }
        g->indent--;
        emit(g, "}");
        sb_putn(o, sb_cstr(&buf), buf.len);
        sb_free(&buf);
        *g = saved;
    }
    /* here: the block, its arguments (owned), then the thread */
    const char *sp = new_tmp(g);
    emit(g, "SP%d *%s = (SP%d *)msr_task_new(sizeof(SP%d));", id, sp, id, id);
    emit(g, "%s->k.h.run = SP%d__run;", sp, id);
    emit(g, "%s->k.h.drop = %s__drop;", sp, K);
    for (int i = 0; i < n; i++) {
        Expr *a = call->as.call.args.items[i].value;
        Type *pt = fn->params.items[i].local->type;
        const char *v = type_is_managed(a->type) ? gen_owned(g, a) : gen_expr(g, a).code;
        emit(g, "%s->a%d = %s;", sp, i, cast(g, v, a->type, pt));
    }
    emit(g, "msr_task_start(&%s->k.h);", sp);
    if (explaining(g)) note(g, e->line, "spawn: %s runs on a thread of its own; its arguments are handed over", fn->name);
    const char *t = new_tmp(g);
    emit(g, "msr_task *%s = &%s->k.h;", t, sp);
    Owned ow = {t, e->type};
    vec_push(&g->temps, ow);
    CVal r = {t, true, true};
    return r;
}

static CVal gen_builtin(Gen *g, Expr *e) {
    int n = e->as.call.args.len;
    Expr *recv = e->as.call.receiver;
    Expr *a0 = n > 0 ? e->as.call.args.items[0].value : NULL;
    int line = e->line;

    switch (e->as.call.builtin) {
    case BI_CHAN_NEW: { /* channel[T](): elements of T's size; the drop function releases what's left at the end */
        Type *et = e->type->elem;
        return hoist(g, e->type, F("msr_chan_new((int64_t)sizeof(%s), %s)", ctype(g, et), type_is_managed(et) ? F("%s__drop", type_tag(g, e->type)) : "NULL"), true);
    }
    case BI_SEND: { /* ch.send(v): v goes to the channel owned */
        Expr *ch = e->as.call.receiver, *v = e->as.call.args.items[0].value;
        CVal c = gen_expr(g, ch);
        if (has_call(v)) c = guard(g, ch, c);
        const char *code = type_is_managed(v->type) ? gen_owned(g, v) : gen_expr(g, v).code;
        const char *tmp = new_tmp(g);
        emit(g, "%s %s = %s;", ctype(g, ch->type->elem), tmp, cast(g, code, v->type, ch->type->elem));
        emit(g, "msr_chan_send(%s, &%s, %d);", c.code, tmp, e->line);
        return val("", true);
    }
    case BI_RECV: { /* ch.recv(): waits; none once closed and empty */
        Expr *ch = e->as.call.receiver;
        CVal c = gen_expr(g, ch);
        const char *r = new_tmp(g);
        emit(g, "%s %s = {0};", ctype(g, e->type), r);
        emit(g, "%s.has = msr_chan_recv(%s, &%s.val, %d);", r, c.code, r, e->line);
        CVal v = val(r, true);
        if (type_is_managed(e->type)) {
            Owned ow = {r, e->type};
            vec_push(&g->temps, ow);
            v.owned = true;
        }
        return v;
    }
    case BI_CLOSE: {
        CVal c = gen_expr(g, e->as.call.receiver);
        emit(g, "msr_chan_close(%s);", c.code);
        return val("", true);
    }
    case BI_DONE: { /* t.done(): without waiting */
        CVal t = gen_expr(g, e->as.call.receiver);
        return val(F("msr_task_finished(%s)", t.code), false);
    }
    case BI_WAIT: { /* t.wait(): once the thread is done, a copy of its result */
        Type *tt = e->as.call.receiver->type;
        const char *K = task_struct(g, tt);
        CVal t = gen_expr(g, e->as.call.receiver);
        if (!t.stable) t = hoist(g, tt, t.code, false);
        emit(g, "msr_task_join(%s);", t.code);
        if (tt->elem->kind == TY_VOID) return val("", true);
        CVal r = hoist(g, tt->elem, F("((%s *)%s)->res", K, t.code), false);
        if (type_is_managed(tt->elem)) {
            emit_retain(g, tt->elem, r.code);
            Owned ow = {r.code, tt->elem};
            vec_push(&g->temps, ow);
            r.owned = true;
        }
        return r;
    }
    case BI_PRINT: {
        Expr **exprs = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
        CVal *vals = arena_alloc(g->arena, sizeof(CVal) * (size_t)(n + 1));
        for (int i = 0; i < n; i++) exprs[i] = e->as.call.args.items[i].value;
        gen_args(g, exprs, n, vals, false, NULL);
        const char *sb = new_tmp(g);
        emit(g, "msr_sb %s = msr_sb_new();", sb);
        for (int i = 0; i < n; i++) {
            if (i) emit(g, "msr_sb_putc(&%s, ' ');", sb);
            gen_append(g, F("&%s", sb), vals[i].code, exprs[i]->type, NULL, false);
        }
        emit(g, "msr_sb_println(&%s);", sb);
        return val("", true);
    }
    case BI_ALLOC: {
        Type *et = e->as.call.conv;
        CVal nv = gen_expr(g, a0);
        note(g, line, "alloc[%s]: raw memory (zeroed, not reference counted): free it yourself", et->name);
        return hoist(g, e->type, F("((%s *)msr_raw_alloc((int64_t)(%s), sizeof(%s), %d))", ctype(g, et), nv.code, ctype(g, et), line), false);
    }
    case BI_FREE: {
        CVal p = gen_expr(g, a0);
        emit(g, "msr_raw_free(%s);", p.code);
        return val("", true);
    }
    case BI_LEN: {
        CVal v = gen_expr(g, a0);
        if (a0->type->kind == TY_LIST || a0->type->kind == TY_DICT) return val(F("%s__len(%s)", ctype(g, a0->type), v.code), false);
        return val(F("msr_txt_len(%s)", v.code), false);
    }
    case BI_SUM: {
        CVal v = gen_expr(g, a0);
        return hoist(g, e->type, F("%s__sum(%s, %d)", list_name(g, a0->type), v.code, line), false);
    }
    case BI_MAP:
    case BI_FILTER:
    case BI_ANY:
    case BI_ALL: {
        Builtin b = e->as.call.builtin;
        Type *lt = recv->type, *et = lt->elem;
        Expr *f = a0;
        Type *ft = f->type;
        CVal xs = guard(g, recv, gen_expr(g, recv));
        if (!xs.stable) xs = hoist(g, lt, xs.code, false);
        CVal fv = gen_expr(g, f);
        if (!fv.stable) fv = hoist(g, ft, fv.code, false);
        const char *i = new_tmp(g), *r = new_tmp(g);
        bool soa = is_soa(g, lt);
        const char *el = soa ? new_tmp(g) : NULL; /* struct-of-arrays: the element is gathered first */
        const char *arg = soa ? F("&%s", el) : F(et->kind == TY_STRUCT ? "&%s.b->data[%s]" : "%s.b->data[%s]", xs.code, i);
        const char *call = F("(%s).fn((%s).env, %s)", fv.code, fv.code, arg);
        Type *rt = e->type;
        if (b == BI_ANY || b == BI_ALL) emit(g, "bool %s = %s;", r, b == BI_ALL ? "true" : "false");
        else emit(g, "%s %s = {NULL};", ctype(g, rt), r);
        emit(g, "for (int64_t %s = 0; %s < %s__len(%s); %s++) {", i, i, ctype(g, lt), xs.code, i);
        g->indent++;
        if (soa) emit(g, "%s %s = %s__get(%s, %s);", ctype(g, et), el, ctype(g, lt), xs.code, i);
        if (b == BI_MAP) {
            emit(g, "%s__push(&%s, %s);", ctype(g, rt), r, call); /* the result is already +1 */
        } else if (b == BI_FILTER) {
            emit(g, "if (%s) {", call);
            emit(g, "    %s x = %s__get(%s, %s);", ctype(g, et), ctype(g, lt), xs.code, i);
            g->indent++;
            emit_retain(g, et, "x");
            g->indent--;
            emit(g, "    %s__push(&%s, x);", ctype(g, rt), r);
            emit(g, "}");
        } else {
            emit(g, b == BI_ANY ? "if (%s) { %s = true; break; }" : "if (!%s) { %s = false; break; }", call, r);
        }
        g->indent--;
        emit(g, "}");
        if (b == BI_ANY || b == BI_ALL) return val(r, true);
        Owned o = {r, rt};
        vec_push(&g->temps, o);
        CVal res = {r, true, true};
        return res;
    }
    case BI_ENUMERATE:
    case BI_ZIP:
    case BI_ITEMS: { /* build a list of tuples */
        Type *lt = e->type, *tt = lt->elem;
        const char *L = ctype(g, lt), *T = ctype(g, tt);
        Builtin b = e->as.call.builtin;
        Expr *x = b == BI_ITEMS ? recv : a0;
        CVal xs = guard(g, x, gen_expr(g, x));
        if (!xs.stable) xs = hoist(g, x->type, xs.code, false);
        CVal ys = {NULL, false, true};
        if (b == BI_ZIP) {
            Expr *y = e->as.call.args.items[1].value;
            ys = guard(g, y, gen_expr(g, y));
            if (!ys.stable) ys = hoist(g, y->type, ys.code, false);
        }
        const char *r = new_tmp(g), *i = new_tmp(g), *t = new_tmp(g);
        emit(g, "%s %s = {NULL};", L, r);
        if (b == BI_ITEMS) {
            emit(g, "for (int64_t %s = %s.b ? %s.b->first : 0; %s.b && %s < %s.b->n; %s++) {", i, xs.code, xs.code, xs.code, i, xs.code, i);
            g->indent++;
            emit(g, "if (!%s.b->e[%s].alive) continue;", xs.code, i);
            emit(g, "%s %s = { %s.b->e[%s].key, %s.b->e[%s].val };", T, t, xs.code, i, xs.code, i);
        } else if (b == BI_ENUMERATE) {
            emit(g, "for (int64_t %s = 0; %s < %s__len(%s); %s++) {", i, i, ctype(g, x->type), xs.code, i);
            g->indent++;
            emit(g, "%s %s = { %s, %s__get(%s, %s) };", T, t, i, ctype(g, x->type), xs.code, i);
        } else {
            Expr *y = e->as.call.args.items[1].value;
            emit(g, "for (int64_t %s = 0; %s < %s__len(%s) && %s < %s__len(%s); %s++) {", i, i, ctype(g, x->type), xs.code, i,
                 ctype(g, y->type), ys.code, i);
            g->indent++;
            emit(g, "%s %s = { %s__get(%s, %s), %s__get(%s, %s) };", T, t, ctype(g, x->type), xs.code, i, ctype(g, y->type), ys.code, i);
        }
        emit_retain(g, tt, t);
        emit(g, "%s__push(&%s, %s);", L, r, t);
        g->indent--;
        emit(g, "}");
        Owned o = {r, lt};
        vec_push(&g->temps, o);
        CVal res = {r, true, true};
        return res;
    }
    case BI_GET:
    case BI_KEYS:
    case BI_VALUES: {
        Type *dt = recv->type;
        const char *dn = ctype(g, dt);
        Builtin b = e->as.call.builtin;
        if (b == BI_GET) {
            Expr *exprs[2] = {recv, a0};
            CVal vals[2];
            gen_args(g, exprs, 2, vals, false, NULL);
            return hoist(g, e->type, F("%s__get(%s, %s)", dn, vals[0].code, cast(g, vals[1].code, a0->type, dt->key)), false);
        }
        CVal d = gen_expr(g, recv);
        return hoist(g, e->type, F("%s__%s(%s)", dn, b == BI_KEYS ? "keys" : "values", d.code), true);
    }
    case BI_REMOVE: {
        Type *dt = recv->type;
        CVal k = guard(g, a0, gen_expr(g, a0));
        const char *d = gen_lvalue(g, recv);
        return hoist(g, &type_bool, F("%s__remove(&%s, %s)", ctype(g, dt), d, cast(g, k.code, a0->type, dt->key)), false);
    }
    case BI_APPEND:
    case BI_INSERT:
    case BI_POP:
    case BI_CLEAR:
    case BI_REVERSE:
    case BI_SORT: {
        Type *lt = recv->type;
        const char *ln = ctype(g, lt);
        Builtin b = e->as.call.builtin;
        /* evaluate arguments before touching the list (they may read it) */
        const char *idx = "0", *v = NULL, *keys = NULL;
        if (b == BI_SORT && n == 1) keys = gen_expr(g, a0).code; /* sort(key=f): xs.map(f), a temporary */
        if (b == BI_INSERT || (b == BI_POP && n == 1)) {
            CVal i = gen_expr(g, a0);
            idx = hoist(g, &type_i64, cast(g, i.code, a0->type, &type_i64), false).code;
        }
        if (b == BI_APPEND || b == BI_INSERT) {
            Expr *ve = e->as.call.args.items[b == BI_INSERT ? 1 : 0].value;
            v = cast(g, gen_owned(g, ve), ve->type, lt->elem);
            if (type_is_managed(lt->elem)) v = hoist(g, lt->elem, v, false).code;
        }
        const char *list = gen_lvalue(g, recv);
        switch (b) {
        case BI_APPEND: emit(g, "%s__push(&%s, %s);", ln, list, v); break;
        case BI_INSERT: emit(g, "%s__insert(&%s, %s, %s);", ln, list, idx, v); break;
        case BI_CLEAR: emit(g, "%s__clear(&%s);", ln, list); break;
        case BI_REVERSE: emit(g, "%s__reverse(&%s);", ln, list); break;
        case BI_SORT:
            if (keys) {
                Type *kt = a0->type->elem;
                int kk = kt->kind == TY_TXT    ? 11
                         : kt->kind == TY_BOOL ? 10
                         : kt->kind == TY_FLOAT ? (kt->bits == 32 ? 9 : 8)
                         : (kt->is_signed ? 0 : 4) + (kt->bits == 32 ? 1 : kt->bits == 16 ? 2 : kt->bits == 8 ? 3 : 0);
                emit(g, "%s__unique(&%s);", ln, list);
                emit(g, "if (%s__len(%s) > 1) msr_sort_keyed(%s.b->data, %s.b->len, sizeof *%s.b->data, (%s).b->data, %d, %s);",
                     ln, list, list, list, list, keys, kk, e->as.call.desc ? "true" : "false");
            } else {
                emit(g, "%s__sort(&%s);", ln, list);
                if (e->as.call.desc) emit(g, "%s__reverse(&%s);", ln, list);
            }
            break;
        default:
            return hoist(g, lt->elem, F("%s__pop(&%s, %s, %s, %d)", ln, list, idx, n == 1 ? "true" : "false", line), true);
        }
        return val("", true);
    }
    case BI_ABS: {
        CVal v = gen_expr(g, a0);
        Type *t = e->type;
        if (t->kind == TY_FLOAT) return val(F("%s(%s)", t->bits == 32 ? "fabsf" : "fabs", v.code), false);
        return val(F("msr_abs_%s(%s, %d)", tsuffix(g, t), v.code, line), false);
    }
    case BI_MIN:
    case BI_MAX: {
        Expr *exprs[2] = {a0, e->as.call.args.items[1].value};
        CVal vals[2];
        gen_args(g, exprs, 2, vals, false, NULL);
        Type *t = e->type;
        return val(F("msr_%s_%s(%s, %s)", e->as.call.builtin == BI_MIN ? "min" : "max", tsuffix(g, t),
                     cast(g, vals[0].code, exprs[0]->type, t), cast(g, vals[1].code, exprs[1]->type, t)),
                   false);
    }
    case BI_ASSERT: {
        CVal c = gen_expr(g, a0);
        emit(g, "if (!(%s)) {", c.code);
        g->indent++;
        if (n >= 2) {
            int m = stmt_begin(g);
            CVal msg = gen_expr(g, e->as.call.args.items[1].value);
            emit(g, "msr_panicf(%d, \"assertion failed: %%.*s\", (int)(%s).len, (%s).ptr);", line, msg.code, msg.code);
            g->temps.len = m; /* unreachable: the panic exits */
        } else {
            emit(g, "msr_panic(\"assertion failed\", %d);", line);
        }
        g->indent--;
        emit(g, "}");
        return val("", true);
    }
    case BI_ORD: return val(F("msr_ord(%s, %d)", gen_expr(g, a0).code, line), false);
    case BI_CHR: return hoist(g, &type_txt, F("msr_chr(%s, %d)", gen_expr(g, a0).code, line), true);
    case BI_INPUT: {
        const char *prompt = "MSR_LIT(\"\", 0)";
        if (a0) prompt = gen_expr(g, a0).code;
        return hoist(g, &type_txt, F("msr_input(%s)", prompt), true);
    }
    default:
        break;
    }

    /* txt methods */
    Expr *exprs[3] = {recv, n > 0 ? e->as.call.args.items[0].value : NULL, n > 1 ? e->as.call.args.items[1].value : NULL};
    CVal vals[3];
    gen_args(g, exprs, 1 + n, vals, false, NULL);
    const char *s = vals[0].code;
    switch (e->as.call.builtin) {
    case BI_UPPER: return hoist(g, &type_txt, F("msr_txt_upper(%s)", s), true);
    case BI_LOWER: return hoist(g, &type_txt, F("msr_txt_lower(%s)", s), true);
    case BI_TRIM: return hoist(g, &type_txt, F("msr_txt_trim(%s)", s), true);
    case BI_CONTAINS:
        if (recv->type->kind == TY_DICT)
            return val(F("%s__contains(%s, %s)", ctype(g, recv->type), s, cast(g, vals[1].code, exprs[1]->type, recv->type->key)), false);
        if (recv->type->kind == TY_LIST)
            return val(F("%s__contains(%s, %s)", list_name(g, recv->type), s,
                         cast(g, vals[1].code, exprs[1]->type, recv->type->elem)),
                       false);
        return val(F("msr_txt_contains(%s, %s)", s, vals[1].code), false);
    case BI_STARTS_WITH: return val(F("msr_txt_starts_with(%s, %s)", s, vals[1].code), false);
    case BI_ENDS_WITH: return val(F("msr_txt_ends_with(%s, %s)", s, vals[1].code), false);
    case BI_REPLACE: return hoist(g, &type_txt, F("msr_txt_replace(%s, %s, %s)", s, vals[1].code, vals[2].code), true);
    case BI_REPEAT: return hoist(g, &type_txt, F("msr_txt_repeat(%s, %s, %d)", s, vals[1].code, line), true);
    default: return val("0", true);
    }
}

static CVal gen_call(Gen *g, Expr *e) {
    switch (e->as.call.kind) {
    case CALL_FN:
    case CALL_METHOD:
    case CALL_IFACE: return gen_user_call(g, e);
    case CALL_CONSTRUCT: return gen_construct(g, e);
    case CALL_BUILTIN: return gen_builtin(g, e);
    case CALL_CONVERT: return gen_convert(g, e);
    case CALL_VARIANT: return gen_variant(g, e);
    case CALL_VALUE: { /* f(x): (f).fn((f).env, x) */
        Type *ft = e->as.call.callee->type;
        int n = e->as.call.args.len;
        bool later_calls = false;
        for (int i = 0; i < n; i++) later_calls |= has_call(e->as.call.args.items[i].value);
        CVal f = gen_expr(g, e->as.call.callee);
        if (later_calls) f = materialize(g, f, ft);
        else if (!f.stable) f = hoist(g, ft, f.code, false);
        Expr **exprs = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
        CVal *vals = arena_alloc(g->arena, sizeof(CVal) * (size_t)(n + 1));
        for (int i = 0; i < n; i++) exprs[i] = e->as.call.args.items[i].value;
        gen_args(g, exprs, n, vals, false, NULL);
        StrBuf args = {0};
        sb_printf(&args, "(%s).env", f.code);
        for (int i = 0; i < n; i++) {
            Type *pt = ft->elems[i];
            if (pt->kind == TY_STRUCT) {
                const char *code = vals[i].stable || is_lvalue(exprs[i]) ? vals[i].code : hoist(g, pt, vals[i].code, false).code;
                sb_printf(&args, ", &%s", code);
            } else {
                sb_printf(&args, ", %s", cast(g, vals[i].code, exprs[i]->type, pt));
            }
        }
        const char *call = F("(%s).fn(%s)", f.code, sb_cstr(&args));
        sb_free(&args);
        if (ft->elem->kind == TY_VOID) {
            emit(g, "%s;", call);
            return val("", true);
        }
        return hoist(g, ft->elem, call, true);
    }
    }
    return val("0", true);
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static CVal gen_logical(Gen *g, Expr *e) {
    bool is_and = e->as.binary.op == TOK_AND;
    CVal l = gen_expr(g, e->as.binary.left);
    if (is_trivial(e->as.binary.right)) {
        CVal r = gen_expr(g, e->as.binary.right);
        return val(F("(%s %s %s)", l.code, is_and ? "&&" : "||", r.code), false);
    }
    /* the right side may call functions or panic: evaluate it only if needed */
    const char *n = new_tmp(g);
    emit(g, "bool %s = %s;", n, l.code);
    emit(g, is_and ? "if (%s) {" : "if (!%s) {", n);
    g->indent++;
    int m = stmt_begin(g);
    CVal r = gen_expr(g, e->as.binary.right);
    emit(g, "%s = %s;", n, r.code);
    stmt_end(g, m);
    g->indent--;
    emit(g, "}");
    return val(n, true);
}

/* a ?? b: a's value if it has one, else b (evaluated only when needed) */
static CVal gen_coalesce(Gen *g, Expr *e) {
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    Type *t = e->type;
    CVal a = materialize(g, gen_expr(g, l), l->type);
    if (t == l->type) { /* both optional: a if it has a value, else b */
        const char *n = new_tmp(g);
        emit(g, "%s %s;", ctype(g, t), n);
        emit(g, "if ((%s).has) {", a.code);
        g->indent++;
        emit(g, "%s = %s;", n, a.code);
        emit_retain(g, t, n);
        g->indent--;
        emit(g, "} else {");
        g->indent++;
        int m = stmt_begin(g);
        const char *v = type_is_managed(t) ? gen_owned(g, r) : gen_expr(g, r).code;
        emit(g, "%s = %s;", n, cast(g, v, r->type, t));
        stmt_end(g, m);
        g->indent--;
        emit(g, "}");
        CVal res = {n, false, true};
        if (type_is_managed(t)) {
            Owned o = {n, t};
            vec_push(&g->temps, o);
            res.owned = true;
        }
        return res;
    }
    if (is_trivial(r) && !type_is_managed(t))
        return val(F("((%s).has ? (%s).val : %s)", a.code, a.code, cast(g, gen_expr(g, r).code, r->type, t)), false);
    const char *n = new_tmp(g);
    emit(g, "%s %s;", ctype(g, t), n);
    emit(g, "if ((%s).has) {", a.code);
    g->indent++;
    emit(g, "%s = (%s).val;", n, a.code);
    emit_retain(g, t, n);
    g->indent--;
    emit(g, "} else {");
    g->indent++;
    int m = stmt_begin(g);
    const char *v = type_is_managed(t) ? gen_owned(g, r) : gen_expr(g, r).code;
    emit(g, "%s = %s;", n, cast(g, v, r->type, t));
    stmt_end(g, m);
    g->indent--;
    emit(g, "}");
    CVal res = {n, false, true};
    if (type_is_managed(t)) {
        Owned o = {n, t};
        vec_push(&g->temps, o);
        res.owned = true;
    }
    return res;
}

static const char *fn_signature(Gen *g, FnDecl *fn);
static void gen_block_body(Gen *g, Block *b);

/* "void *envp, int64_t v_x, S_P *v_p": a lambda's or wrapper's parameters */
static const char *closure_params(Gen *g, ParamList *ps, bool names) {
    StrBuf sb = {0};
    sb_puts(&sb, names ? "void *envp" : "void *");
    for (int i = 0; i < ps->len; i++) {
        Local *l = ps->items[i].local;
        sb_printf(&sb, ", %s%s", ctype(g, l->type), l->by_ref ? " *" : "");
        if (names) sb_printf(&sb, "%s%s", l->by_ref ? "" : " ", local_name(g, l));
    }
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

/* Generate a lambda as a C function of its own (into g->lambdas), with its
   environment type: Lam<N>_env holds copies of the captured variables. */
/* A function's stack-trace frame (not with --release): its name and file,
   linked in as it starts (msr_frame, MSR_FRAME); its statements then record
   their lines in it. */
static void emit_frame(Gen *g, FnDecl *fn) {
    g->framed = false;
    if (!g->opts->overflow_checks) return;
    char name[256];
    fn_trace_name(fn, name, sizeof name);
    const char *file = fn_trace_file(fn, g->opts->source_name);
    emit(g, "static const msr_fninfo msr_fi = {%s, %s};", c_string(g, name, (int)strlen(name)), c_string(g, file, (int)strlen(file)));
    emit(g, "MSR_FRAME(msr_fi);");
    g->framed = true;
}

static void gen_lambda_fn(Gen *g, Expr *e) {
    FnDecl *fn = e->as.lambda.fn;
    int id = e->as.lambda.id;
    if (!fn->mod && g->fn) fn->mod = g->fn->mod;
    own_fn(fn);
    Gen saved = *g;
    StrBuf buf = {0};
    g->out = &buf;
    g->indent = 0;
    g->fn = fn;
    g->tmp = 0;
    g->unsafe = 0; /* a lambda may run outside the unsafe block it was made in */
    memset(&g->nocow, 0, sizeof g->nocow);
    memset(&g->fast, 0, sizeof g->fast);
    memset(&g->temps, 0, sizeof g->temps);
    memset(&g->locals, 0, sizeof g->locals);
    memset(&g->scopes, 0, sizeof g->scopes);
    memset(&g->loops, 0, sizeof g->loops);
    memset(&g->defers, 0, sizeof g->defers);
    memset(&g->captures, 0, sizeof g->captures);
    memset(&g->arena_scopes, 0, sizeof g->arena_scopes);
    for (int i = 0; i < e->as.lambda.captures.len; i++) vec_push(&g->captures, e->as.lambda.captures.items[i]);

    int nc = g->captures.len;
    if (nc) {
        emit(g, "typedef struct {");
        emit(g, "    msr_env hdr;");
        for (int i = 0; i < nc; i++) emit(g, "    %s c%d;", ctype(g, g->captures.items[i]->type), i);
        emit(g, "} Lam%d_env;", id);
        emit(g, "static void Lam%d_drop(msr_env *e) {", id);
        g->indent++;
        emit(g, "Lam%d_env *env = (Lam%d_env *)e;", id, id);
        for (int i = 0; i < nc; i++) emit_release(g, g->captures.items[i]->type, F("env->c%d", i));
        emit(g, "msr_free(env);");
        emit(g, "MSR_LIVE(-1);");
        g->indent--;
        emit(g, "}");
    }
    emit(g, "static %s lam%d(%s) {", ctype(g, fn->ret), id, closure_params(g, &fn->params, true));
    g->indent++;
    if (nc) emit(g, "Lam%d_env *env = (Lam%d_env *)envp;", id, id);
    else emit(g, "(void)envp;");
    emit_frame(g, fn);
    gen_block_body(g, &fn->body);
    if (fn->ret->kind == TY_RESULT && fn->ret->elem->kind == TY_VOID && !ends_with_jump(&fn->body))
        emit(g, "return (R_void){ .ok = true };"); /* fn(x) => try f(x) with f -> !: it got through */
    g->indent--;
    emit(g, "}");
    emit(g, "");

    vec_free(&g->temps);
    vec_free(&g->locals);
    vec_free(&g->scopes);
    vec_free(&g->loops);
    vec_free(&g->defers);
    vec_free(&g->captures);
    vec_free(&g->arena_scopes);
    vec_free(&g->nocow);
    vec_free(&g->fast);
    sb_putn(saved.lambdas, sb_cstr(&buf), buf.len);
    sb_free(&buf);
    int tmp = saved.tmp;
    *g = saved;
    g->tmp = tmp;
}

static CVal gen_cond_expr(Gen *g, Expr *e) {
    Type *t = e->type;
    CVal c = gen_expr(g, e->as.cond.cond);
    const char *n = new_tmp(g);
    emit(g, "%s %s;", ctype(g, t), n);
    Expr *branches[2] = {e->as.cond.then, e->as.cond.els};
    for (int i = 0; i < 2; i++) {
        emit(g, i == 0 ? "if (%s) {" : "} else {", c.code);
        g->indent++;
        int m = stmt_begin(g);
        const char *v = type_is_managed(t) ? gen_owned(g, branches[i]) : gen_expr(g, branches[i]).code;
        emit(g, "%s = %s;", n, cast(g, v, branches[i]->type, t));
        stmt_end(g, m);
        g->indent--;
    }
    emit(g, "}");
    CVal r = {n, false, true};
    if (type_is_managed(t)) {
        Owned o = {n, t};
        vec_push(&g->temps, o);
        r.owned = true;
    }
    return r;
}

static CVal gen_interp(Gen *g, Expr *e) {
    int n = e->as.interp.parts.len;
    Expr **exprs = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
    CVal *vals = arena_alloc(g->arena, sizeof(CVal) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) exprs[i] = e->as.interp.parts.items[i].expr;
    gen_args(g, exprs, n, vals, false, NULL);
    const char *sb = new_tmp(g);
    bool stack = e->stack;
    if (stack) { /* own.c: only read, so built in a stack area (the heap only when it's long) */
        sb = stack_sb(g, e->line);
    } else {
        emit(g, "msr_sb %s = msr_sb_new();", sb);
    }
    for (int i = 0; i < n; i++) {
        InterpPart *p = &e->as.interp.parts.items[i];
        if (p->expr)
            gen_append(g, F("&%s", sb), vals[i].code, p->expr->type, p->spec, false);
        else if (p->len > 0)
            emit(g, "msr_sb_putn(&%s, %s, %d);", sb, c_string(g, p->text, p->len), p->len);
    }
    return hoist(g, &type_txt, F(stack ? "msr_sb_finish_on(&%s)" : "msr_sb_finish(&%s)", sb), true);
}

static void gen_except_stmt(Gen *g, Stmt *s);
static void gen_stmt(Gen *g, Stmt *s);
static CVal gen_expr(Gen *g, Expr *e) {
    if (g->subst && e == g->subst) return val(g->subst_code, true);
    switch (e->kind) {
    case EX_INT:
        return val(int_literal(g, e->as.int_lit.value, false, e->type), true);
    case EX_FLOAT:
        return val(float_literal(g, e->as.float_lit.value, e->type), true);
    case EX_BOOL:
        return val(e->as.bool_lit ? "true" : "false", true);
    case EX_NONE:
        return val(F("((%s){0})", opt_name(g, e->type)), true);
    case EX_SPAWN: return gen_spawn(g, e);
    case EX_TRY: { /* try f(): pass a failure up, otherwise use the value */
        Expr *x = e->as.try_.operand;
        if (flag_call(x)) { /* try f(): f returned its value; a failure is in the error block */
            CVal r = gen_expr(g, x);
            emit(g, "if (MSR_FAILING()) {");
            g->indent++;
            const char *err = new_tmp(g);
            emit(g, "msr_txt %s = msr_take_err();", err);
            gen_fail(g, err, e->line);
            g->indent--;
            emit(g, "}");
            if (e->type->kind == TY_VOID) return val("", true);
            return r;
        }
        CVal r = gen_expr(g, x);
        /* the result is a temporary of this statement: its error moves out on
           failure, and on success its value becomes the temporary instead (no
           release of the whole result, no copy of the error) */
        bool took = r.owned && take_temp(g, r.code);
        emit(g, "if (!(%s).ok) {", r.code);
        g->indent++;
        const char *err = new_tmp(g);
        emit(g, "msr_txt %s = (%s).err;", err, r.code);
        if (!took) emit(g, "msr_txt_retain(%s);", err);
        gen_fail(g, err, e->line);
        g->indent--;
        emit(g, "}");
        if (e->type->kind == TY_VOID) return val("", true);
        const char *v = F("(%s).val", r.code);
        if (took && type_is_managed(e->type)) {
            Owned o = {v, e->type};
            vec_push(&g->temps, o);
            CVal c = val(v, true);
            c.owned = true;
            return c;
        }
        return val(v, true); /* borrowed from the result temporary */
    }
    case EX_LAMBDA: { /* a closure: { lam<N>, an environment with copies of the captured variables } */
        gen_lambda_fn(g, e);
        int id = e->as.lambda.id;
        const char *ft = ctype(g, e->type);
        int nc = e->as.lambda.captures.len;
        if (explaining(g)) {
            StrBuf cs = {0};
            for (int k = 0; k < nc; k++) sb_printf(&cs, "%s'%s'", k ? ", " : "", e->as.lambda.captures.items[k]->name);
            if (nc) {
                g->notes->closures++;
                note(g, e->line, "closure: copies %s into a heap environment (one allocation)", sb_cstr(&cs));
            } else {
                note(g, e->line, "lambda captures nothing: a plain function pointer, no allocation");
            }
            sb_free(&cs);
        }
        if (!nc) return val(F("((%s){ lam%d, NULL })", ft, id), true);
        const char *ev = new_tmp(g);
        emit(g, "Lam%d_env *%s = msr_alloc(sizeof(Lam%d_env));", id, ev, id);
        emit(g, "%s->hdr.rc = 1;", ev);
        emit(g, "%s->hdr.drop = Lam%d_drop;", ev, id);
        emit(g, "MSR_LIVE(1);");
        for (int k = 0; k < nc; k++) {
            Local *l = e->as.lambda.captures.items[k];
            const char *field = F("%s->c%d", ev, k);
            emit(g, "%s = %s;", field, local_ref(g, l));
            emit_retain(g, l->type, field);
        }
        return hoist(g, e->type, F("(%s){ lam%d, &%s->hdr }", ft, id, ev), true);
    }
    case EX_TUPLE: { /* (a, b) -> (T2_..){ a, b }, elements moved in */
        Type *t = e->type;
        int n = e->as.list.items.len;
        StrBuf init = {0};
        sb_printf(&init, "(%s){ ", ctype(g, t));
        for (int i = 0; i < n; i++) {
            Expr *it = e->as.list.items.items[i];
            bool later = false;
            for (int k = i + 1; k < n; k++) later |= has_call(e->as.list.items.items[k]);
            const char *code;
            if (type_is_managed(t->elems[i])) {
                code = cast(g, gen_owned(g, it), it->type, t->elems[i]);
                code = hoist(g, t->elems[i], code, false).code; /* owned, not registered */
            } else {
                CVal v = gen_expr(g, it);
                if (later) v = guard(g, it, v);
                code = cast(g, v.code, it->type, t->elems[i]);
            }
            sb_printf(&init, "%s%s", i ? ", " : "", code);
        }
        sb_puts(&init, " }");
        CVal r = hoist(g, t, F("%s", sb_cstr(&init)), true);
        sb_free(&init);
        return r;
    }
    case EX_COMP: { /* the checker made the loop; run it into the hidden result */
        if (e->as.comp.match) { /* x = match c: ...: the hidden variable, then the match that sets it */
            const char *r = local_name(g, e->as.comp.result);
            emit(g, "%s %s = {0};", ctype(g, e->type), r);
            gen_stmt(g, e->as.comp.loop->items[0]);
            if (!type_is_managed(e->type)) return val(r, true);
            Owned o = {r, e->type};
            vec_push(&g->temps, o);
            CVal v = {r, true, true};
            return v;
        }
        if (e->as.comp.is_value) { /* (f() except e: fallback): the except statement, then its variable */
            if (e->as.comp.except) gen_except_stmt(g, e->as.comp.loop->items[0]);
            else /* sorted(xs): var __sN = xs, then __sN.sort() */
                for (int i = 0; i < e->as.comp.loop->len; i++) gen_stmt(g, e->as.comp.loop->items[i]);
            const char *r = local_name(g, e->as.comp.result);
            if (!type_is_managed(e->type)) return val(r, true);
            if (g->locals.len && !strcmp(g->locals.items[g->locals.len - 1].name, r)) g->locals.len--; /* the statement's now */
            Owned o = {r, e->type};
            vec_push(&g->temps, o);
            CVal v = {r, true, true};
            return v;
        }
        Local *res = e->as.comp.result;
        const char *r = local_name(g, res);
        emit(g, "%s %s = {NULL};", ctype(g, e->type), r);
        Owned o = {r, e->type};
        vec_push(&g->temps, o); /* freed with the statement unless stored */
        emit(g, "{");
        gen_block(g, e->as.comp.loop);
        emit(g, "}");
        CVal v = {r, true, true};
        return v;
    }
    case EX_BOX: { /* Circle -> Shape: copy the struct into a shared box */
        Expr *x = e->as.box.operand;
        if (explaining(g)) {
            g->notes->boxes++;
            note(g, e->line, "%s boxed as %s: one heap copy; its methods are called through a vtable", x->type->name, e->type->name);
        }
        CVal v = gen_expr(g, x);
        return hoist(g, e->type, F("%s__from_%s(&%s)", ctype(g, e->type), struct_name(g, x->type->decl), v.code), true);
    }
    case EX_SAFE_FIELD: { /* p?.hp */
        Expr *obj = e->as.field.object;
        CVal o = gen_expr(g, obj);
        if (!o.stable) o = hoist(g, obj->type, o.code, false);
        Field *fd = &obj->type->elem->decl->fields.items[e->as.field.field];
        Type *ft = fd->type;
        const char *f = F("(%s).val.%s", o.code, field_name(g, e->as.field.name));
        if (fd->boxed) f = bx_get(g, fd, f);
        const char *code = F("((%s).has ? %s : (%s){0})", o.code, cast(g, f, ft, e->type), opt_name(g, e->type));
        if (e->type->kind == TY_OPTIONAL && e->type->elem->kind != TY_INT && e->type->elem->kind != TY_FLOAT && e->type->elem->kind != TY_BOOL)
            return hoist(g, e->type, code, false); /* printed and compared by address */
        return val(code, false);
    }
    case EX_STRING:
        return val(F("MSR_LIT(%s, %d)", c_string(g, e->as.str.bytes, e->as.str.len), e->as.str.len), true);
    case EX_INTERP:
        return gen_interp(g, e);
    case EX_NAME:
        if (e->as.name.ref == REF_FN) /* a named function as a value: through its wrapper */
            return val(F("((%s){ thunk__%s, NULL })", ctype(g, e->type), fn_name(g, e->as.name.fn)), true);
        if (boxed_field(g, e)) return hoist(g, e->type, bx_get(g, boxed_field(g, e), gen_lvalue(g, e)), false); /* left alone, in a method */
        return val(gen_lvalue(g, e), e->as.name.ref == REF_CONST);

    case EX_UNARY: {
        Expr *x = e->as.unary.operand;
        if (e->as.unary.op == TOK_MINUS && x->kind == EX_INT)
            return val(int_literal(g, x->as.int_lit.value, true, e->type), true);
        if (e->as.unary.op == TOK_MINUS && x->kind == EX_FLOAT)
            return val(F("(-%s)", float_literal(g, x->as.float_lit.value, e->type)), true);
        CVal v = gen_expr(g, x);
        const char *c = cast(g, v.code, x->type, e->type);
        switch (e->as.unary.op) {
        case TOK_MINUS:
            if (e->type->kind == TY_INT && g->unsafe) return val(F("((%s)(0 - (uint64_t)(%s)))", ctype(g, e->type), c), false);
            if (e->type->kind == TY_INT) return val(F("msr_neg_%s(%s, %d)", tsuffix(g, e->type), c, e->line), false);
            return val(F("(-%s)", c), false);
        case TOK_PLUS: return val(c, v.stable);
        case TOK_NOT: return val(F("(!%s)", c), false);
        case TOK_TILDE: return val(F("((%s)~%s)", ctype(g, e->type), c), false);
        default: return v;
        }
    }

    case EX_BINARY: {
        TokenKind op = e->as.binary.op;
        if (op == TOK_AND || op == TOK_OR) return gen_logical(g, e);
        if (op == TOK_QQ) return gen_coalesce(g, e);
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        Type *ot = e->as.binary.operand_type;
        g->bin_nest++;
        CVal lv = gen_expr(g, l);
        g->bin_nest--;
        /* a long chain (1 + 2 + ... with thousands of terms) nests that deep
           in C, past what C compilers take: every 32 levels the left side
           goes into a variable */
        if (l->kind == EX_BINARY && g->bin_nest % 32 == 31 && l->type && !type_is_managed(l->type)) lv = hoist(g, l->type, lv.code, false);
        if (has_call(r)) lv = guard(g, l, lv);
        CVal rv = gen_expr(g, r);
        if (ot->kind == TY_OPTIONAL && (l->kind == EX_NONE || r->kind == EX_NONE) && (op == TOK_EQEQ || op == TOK_BANGEQ)) {
            const char *x = l->kind == EX_NONE ? rv.code : lv.code;
            return val(F(op == TOK_EQEQ ? "(!(%s).has)" : "((%s).has)", x), false);
        }
        if (ot->kind == TY_OPTIONAL && (op == TOK_EQEQ || op == TOK_BANGEQ)) {
            const char *x = hoist(g, ot, cast(g, lv.code, l->type, ot), false).code;
            const char *y = hoist(g, ot, cast(g, rv.code, r->type, ot), false).code;
            const char *eq = eq_code(g, ot, x, y);
            return val(op == TOK_EQEQ ? eq : F("(!%s)", eq), false);
        }
        if (op == TOK_IN) {
            if (r->type->kind == TY_TXT) return val(F("msr_txt_contains(%s, %s)", rv.code, lv.code), false);
            if (r->type->kind == TY_DICT)
                return val(F("%s__contains(%s, %s)", ctype(g, r->type), rv.code, cast(g, lv.code, l->type, ot)), false);
            return val(F("%s__contains(%s, %s)", list_name(g, r->type), rv.code, cast(g, lv.code, l->type, ot)), false);
        }
        if (ot->kind == TY_LIST && op == TOK_PLUS)
            return hoist(g, ot, F("%s__concat(%s, %s)", list_name(g, ot), lv.code, rv.code), true);
        if ((ot->kind == TY_LIST || ot->kind == TY_STRUCT || ot->kind == TY_ENUM || ot->kind == TY_DICT || ot->kind == TY_TUPLE) &&
            (op == TOK_EQEQ || op == TOK_BANGEQ)) {
            const char *eq = eq_code(g, ot, lv.code, rv.code);
            return val(op == TOK_EQEQ ? eq : F("(!%s)", eq), false);
        }
        Type *rt = (op == TOK_SHL || op == TOK_SHR) ? r->type : ot;
        if (ot->kind == TY_TXT && op == TOK_PLUS && e->stack && e->type->kind == TY_TXT) { /* own.c: only read */
            const char *sb = stack_sb(g, e->line);
            emit(g, "msr_sb_txt(&%s, %s);", sb, lv.code);
            emit(g, "msr_sb_txt(&%s, %s);", sb, rv.code);
            return hoist(g, &type_txt, F("msr_sb_finish_on(&%s)", sb), true);
        }
        bool was = g->unsafe;
        g->unsafe |= e->as.binary.wrap; /* +% -% *%: this operator wraps (its operands were checked as usual) */
        const char *code = binop(g, op, ot, cast(g, lv.code, l->type, ot), cast(g, rv.code, r->type, rt), e->line);
        g->unsafe = was;
        if (ot->kind == TY_TXT && op == TOK_PLUS) return hoist(g, &type_txt, code, true);
        return val(code, false);
    }

    case EX_COND:
        return gen_cond_expr(g, e);
    case EX_CALL:
        return gen_call(g, e);
    case EX_FIELD: {
        if (e->as.field.variant_of) /* Color.Red */
            return val(F("((%s){ .tag = %d })", enum_name(g, e->as.field.variant_of), e->as.field.field), true);
        if (soa_elem(g, e->as.field.object)) return gen_soa_field(g, e);
        CVal o = gen_expr(g, e->as.field.object);
        if (e->as.field.object->type->kind == TY_ERRVAL) return o; /* e.message */
        Field *bf = boxed_field(g, e);
        if (bf) return hoist(g, e->type, bx_get(g, bf, F("(%s).%s", o.code, field_name(g, e->as.field.name))), false); /* addressable */
        return val(F("(%s).%s", o.code, field_name(g, e->as.field.name)), false);
    }
    case EX_INDEX: {
        Expr *obj = e->as.index.object, *ix = e->as.index.index;
        CVal o = gen_expr(g, obj);
        if (obj->type->kind == TY_TUPLE)
            return val(F("(%s).f%llu", o.code, (unsigned long long)ix->as.int_lit.value), false);
        if (obj->type->kind == TY_DICT) {
            if (has_call(ix)) o = guard(g, obj, o);
            CVal k = gen_expr(g, ix);
            return val(F("(*%s__at(%s, %s, %d))", ctype(g, obj->type), o.code, cast(g, k.code, ix->type, obj->type->key), e->line), false);
        }
        if (obj->type->kind == TY_PTR) { /* p[i]: raw memory, no checks */
            if (has_call(ix) && !o.stable) o = hoist(g, obj->type, o.code, false);
            CVal i = gen_expr(g, ix);
            return val(F("(%s)[%s]", o.code, cast(g, i.code, ix->type, &type_i64)), false);
        }
        bool is_list = obj->type->kind == TY_LIST;
        if (ix->kind == EX_RANGE) {
            Expr *bounds[2] = {ix->as.range.lo, ix->as.range.hi};
            CVal bv[2];
            if (has_call(ix)) o = guard(g, obj, o);
            gen_args(g, bounds, 2, bv, false, NULL);
            const char *a = bounds[0] ? cast(g, bv[0].code, bounds[0]->type, &type_i64) : "INT64_C(0)";
            const char *b = bounds[1] ? cast(g, bv[1].code, bounds[1]->type, &type_i64) : "INT64_MAX";
            if (is_list) return hoist(g, obj->type, F("%s__slice(%s, %s, %s)", list_name(g, obj->type), o.code, a, b), true);
            return val(F("msr_txt_slice(%s, %s, %s)", o.code, a, b), false); /* a view: borrowed */
        }
        if (has_call(ix)) o = guard(g, obj, o);
        CVal i = gen_expr(g, ix);
        const char *ic = cast(g, i.code, ix->type, &type_i64);
        const char *fp = is_list ? fast_ptr(g, e) : NULL;
        if (is_list && is_soa(g, obj->type)) { /* gather the element */
            const char *L = list_name(g, obj->type);
            if (fp) return hoist(g, e->type, soa_gather(g, obj->type, fp, ic), false);
            if (g->unsafe) return hoist(g, e->type, F("%s__get_raw(%s, %s)", L, o.code, ic), false);
            return hoist(g, e->type, F("%s__get_c(%s, %s, %d)", L, o.code, ic, e->line), false);
        }
        if (fp) return val(F("(%s)[%s]", fp, ic), false);
        if (is_list && g->unsafe) return val(F("(*%s__at_raw(%s, %s))", list_name(g, obj->type), o.code, ic), false);
        if (is_list) return val(F("(*%s__at(%s, %s, %d))", list_name(g, obj->type), o.code, ic, e->line), false);
        return val(F("msr_txt_char_at(%s, %s, %d)", o.code, ic, e->line), false);
    }
    case EX_DICT: {
        Type *dt = e->type;
        const char *dn = ctype(g, dt);
        int n = e->as.dict.keys.len;
        if (n == 0) return val(F("((%s){NULL})", dn), true);
        const char *t = new_tmp(g);
        emit(g, "%s %s = %s__alloc(%d);", dn, t, dn, n);
        for (int i = 0; i < n; i++) {
            Expr *k = e->as.dict.keys.items[i], *v = e->as.dict.values.items[i];
            const char *kc = cast(g, type_is_managed(k->type) ? gen_owned(g, k) : gen_expr(g, k).code, k->type, dt->key);
            if (type_is_managed(dt->key)) kc = hoist(g, dt->key, kc, false).code;
            const char *vc = cast(g, type_is_managed(v->type) ? gen_owned(g, v) : gen_expr(g, v).code, v->type, dt->elem);
            emit(g, "%s__set(&%s, %s, %s);", dn, t, kc, vc);
        }
        Owned o = {t, dt};
        vec_push(&g->temps, o);
        CVal r = {t, true, true};
        return r;
    }
    case EX_LIST: {
        Type *lt = e->type;
        int n = e->as.list.items.len;
        if (n == 0) return val(F("((%s){NULL})", list_name(g, lt)), true);
        const char *ln = list_name(g, lt);
        const char *t = new_tmp(g);
        if (e->stack) { /* own.c: numbers only read: the buffer is on the stack, with a count that never reaches 1 */
            const char *k = new_tmp(g);
            emit(g, "struct { int64_t rc, len, cap; %s data[%d]; } %s;", ctype(g, lt->elem), n, k);
            emit(g, "%s.rc = %s; %s.len = %d; %s.cap = %d;", k, OWN_STATIC_RC, k, n, k, n);
            Expr **items = e->as.list.items.items;
            CVal *vals = arena_alloc(g->arena, sizeof(CVal) * (size_t)(n + 1));
            gen_args(g, items, n, vals, false, NULL);
            for (int i = 0; i < n; i++) emit(g, "%s.data[%d] = %s;", k, i, cast(g, vals[i].code, items[i]->type, lt->elem));
            emit(g, "%s %s = { (struct %s_buf *)&%s };", ln, t, ln, k);
            if (explaining(g)) {
                g->notes->stack_txts++;
                note(g, e->line, "list only read here: built on the stack, no allocation");
            }
            CVal r = {t, true, false};
            return r;
        }
        if (own_const_list(e)) { /* own.c: built once, as static data that's never freed */
            StrBuf init = {0};
            for (int i = 0; i < n; i++) {
                Expr *it = e->as.list.items.items[i];
                int64_t iv = 0;
                double fv = 0;
                own_const_item(it, lt->elem, &iv, &fv);
                if (i) sb_puts(&init, ", ");
                if (lt->elem->kind == TY_TXT) {
                    Expr *x = it;
                    sb_printf(&init, "{%s, %d, 0}", c_string(g, x->as.str.bytes, x->as.str.len), x->as.str.len);
                } else if (lt->elem->kind == TY_FLOAT) sb_printf(&init, "%.17g", fv);
                else if (lt->elem->kind == TY_BOOL) sb_puts(&init, iv ? "true" : "false");
                else if (iv == INT64_MIN) sb_puts(&init, "INT64_MIN");
                else sb_printf(&init, "INT64_C(%lld)", (long long)iv);
            }
            const char *k = new_tmp(g);
            emit(g, "static struct { int64_t rc, len, cap; %s data[%d]; } %s = { %s, %d, %d, { %s } };", ctype(g, lt->elem), n, k,
                 OWN_STATIC_RC, n, n, sb_cstr(&init));
            sb_free(&init);
            emit(g, "%s %s = { (struct %s_buf *)&%s };", ln, t, ln, k);
            emit(g, "MSR_RC_INC(%s.b->rc);", t); /* the temporary's own reference, like a fresh list's */
            if (explaining(g)) note(g, e->line, "constant list: built once, as static data (changing a copy of it copies it first)");
            Owned o = {t, lt};
            vec_push(&g->temps, o);
            CVal r = {t, true, true};
            return r;
        }
        emit(g, "%s %s = %s__alloc(%d);", ln, t, ln, n);
        for (int i = 0; i < n; i++) {
            Expr *it = e->as.list.items.items[i];
            const char *v = type_is_managed(lt->elem) ? gen_owned(g, it) : gen_expr(g, it).code;
            emit(g, "%s__put(&%s, %d, %s);", ln, t, i, cast(g, v, it->type, lt->elem));
            emit(g, "%s.b->len = %d;", t, i + 1);
        }
        Owned o = {t, lt};
        vec_push(&g->temps, o);
        CVal r = {t, true, true};
        return r;
    }
    default:
        return val("0", true);
    }
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

/* A condition as a C expression; its temporaries are released before use. */
static const char *gen_condition(Gen *g, Expr *cond) {
    int m = stmt_begin(g);
    CVal c = gen_expr(g, cond);
    if (g->temps.len > m) {
        CVal b = hoist(g, &type_bool, c.code, false);
        stmt_end(g, m);
        return b.code;
    }
    return c.code;
}

static bool ends_with_jump(Block *b) {
    if (b->len == 0) return false;
    StmtKind k = b->items[b->len - 1]->kind;
    return k == ST_RETURN || k == ST_BREAK || k == ST_CONTINUE;
}

static void gen_stmt(Gen *g, Stmt *s);

static void gen_block_body(Gen *g, Block *b) {
    scope_push(g);
    for (int i = 0; i < b->len; i++) gen_stmt(g, b->items[i]);
    scope_pop(g, !ends_with_jump(b));
}

static void gen_block(Gen *g, Block *b) {
    g->indent++;
    gen_block_body(g, b);
    g->indent--;
}

static void gen_if(Gen *g, Stmt *s, int i) {
    const char *c = gen_condition(g, s->as.if_.conds.items[i]);
    emit(g, "if (%s) {", c);
    Local *nl = i < s->as.if_.narrowed.len ? s->as.if_.narrowed.items[i] : NULL;
    if (nl) { /* if p: inside, p is the unwrapped value (borrowed from the optional) */
        Local *o = nl->narrowed_from;
        g->indent++;
        emit(g, "%s %s = (%s).val;", ctype(g, nl->type), local_name(g, nl),
             o->by_ref ? F("(*%s)", local_name(g, o)) : local_name(g, o));
        gen_block_body(g, &s->as.if_.blocks.items[i]);
        g->indent--;
    } else {
        gen_block(g, &s->as.if_.blocks.items[i]);
    }
    if (i + 1 < s->as.if_.conds.len) {
        emit(g, "} else {");
        g->indent++;
        gen_if(g, s, i + 1);
        g->indent--;
        emit(g, "}");
    } else if (s->as.if_.has_else) {
        emit(g, "} else {");
        gen_block(g, &s->as.if_.else_block);
        emit(g, "}");
    } else {
        emit(g, "}");
    }
}

/* Could running this allocate managed memory? (Calls might, so they count,
   except calls to functions that quiet_fn, when set, knows allocate nothing.) */
static bool (*quiet_fn)(FnDecl *fn);

static bool expr_allocates(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_CALL:
        if ((e->as.call.kind == CALL_FN || e->as.call.kind == CALL_METHOD) && quiet_fn && e->as.call.fn && quiet_fn(e->as.call.fn)) {
            for (int i = 0; i < e->as.call.args.len; i++)
                if (expr_allocates(e->as.call.args.items[i].value)) return true;
            return expr_allocates(e->as.call.receiver);
        }
        if (e->as.call.kind == CALL_BUILTIN) {
            switch (e->as.call.builtin) { /* these never allocate */
            case BI_LEN: case BI_ABS: case BI_MIN: case BI_MAX: case BI_CONTAINS: case BI_STARTS_WITH:
            case BI_ENDS_WITH: case BI_GET: case BI_ASSERT:
                for (int i = 0; i < e->as.call.args.len; i++)
                    if (expr_allocates(e->as.call.args.items[i].value)) return true;
                return expr_allocates(e->as.call.receiver);
            default: return true;
            }
        }
        if (e->as.call.kind == CALL_CONVERT && e->as.call.conv->kind != TY_TXT) {
            for (int i = 0; i < e->as.call.args.len; i++)
                if (expr_allocates(e->as.call.args.items[i].value)) return true;
            return false;
        }
        return true;
    case EX_INTERP: case EX_LIST: case EX_DICT: case EX_COMP: case EX_LAMBDA: case EX_BOX:
        return true;
    case EX_TUPLE:
        if (type_is_managed(e->type)) return true;
        for (int i = 0; i < e->as.list.items.len; i++)
            if (expr_allocates(e->as.list.items.items[i])) return true;
        return false;
    case EX_BINARY:
        if (e->as.binary.op == TOK_PLUS && e->as.binary.operand_type &&
            (e->as.binary.operand_type->kind == TY_TXT || e->as.binary.operand_type->kind == TY_LIST))
            return true;
        return expr_allocates(e->as.binary.left) || expr_allocates(e->as.binary.right);
    case EX_UNARY: return expr_allocates(e->as.unary.operand);
    case EX_COND: return expr_allocates(e->as.cond.cond) || expr_allocates(e->as.cond.then) || expr_allocates(e->as.cond.els);
    case EX_FIELD: case EX_SAFE_FIELD: return expr_allocates(e->as.field.object);
    case EX_INDEX: return e->as.index.index->kind == EX_RANGE || expr_allocates(e->as.index.object) || expr_allocates(e->as.index.index);
    case EX_TRY: return expr_allocates(e->as.try_.operand);
    default: return false;
    }
}

bool block_allocates(Block *b);

static bool stmt_allocates(Stmt *s) {
    if (s->except) return true;
    switch (s->kind) {
    case ST_EXPR: return expr_allocates(s->as.expr.expr);
    case ST_LET: return expr_allocates(s->as.let.init);
    case ST_ASSIGN:
        if (s->as.assign.op != TOK_EQ && s->as.assign.operand_type &&
            (s->as.assign.operand_type->kind == TY_TXT || s->as.assign.operand_type->kind == TY_LIST))
            return true;
        return expr_allocates(s->as.assign.value) || expr_allocates(s->as.assign.target);
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++)
            if (expr_allocates(s->as.if_.conds.items[i]) || block_allocates(&s->as.if_.blocks.items[i])) return true;
        return s->as.if_.has_else && block_allocates(&s->as.if_.else_block);
    case ST_WHILE: return expr_allocates(s->as.while_.cond) || block_allocates(&s->as.while_.body);
    case ST_FOR: return expr_allocates(s->as.for_.iter) || block_allocates(&s->as.for_.body);
    case ST_RETURN: return expr_allocates(s->as.ret.value);
    case ST_MATCH:
        if (expr_allocates(s->as.match.subject)) return true;
        for (int i = 0; i < s->as.match.arms.len; i++)
            if (block_allocates(&s->as.match.arms.items[i].body)) return true;
        return false;
    case ST_UNPACK: return expr_allocates(s->as.unpack.value);
    case ST_DEFER: return block_allocates(&s->as.defer.body);
    case ST_UNSAFE: return block_allocates(&s->as.unsafe.body);
    case ST_ARENA: return false; /* has its own region */
    case ST_BREAK: case ST_CONTINUE: case ST_PASS: return false;
    default: return true;
    }
}

bool block_allocates(Block *b) {
    for (int i = 0; i < b->len; i++)
        if (stmt_allocates(b->items[i])) return true;
    return false;
}

bool block_allocates_with(Block *b, bool (*quiet)(FnDecl *fn)) {
    bool (*saved)(FnDecl *) = quiet_fn;
    quiet_fn = quiet;
    bool r = block_allocates(b);
    quiet_fn = saved;
    return r;
}

/* ---- lists written in a loop: check for sharing once, before the loop ----
   A list that a loop only reads and writes through x[i] (and len(x)) can't
   become shared during the loop: nothing else gets hold of its buffer. So it
   is made unshared once before the loop, and the writes inside skip the
   copy-on-write check (bounds are still checked). */

typedef struct {
    Local *x;
    int names;    /* every appearance of x */
    int indexed;  /* x[i] (not a slice) and len(x) */
    int writes;   /* x[...] as (part of) an assignment target */
} ListUses;

static void lu_block(ListUses *u, Block *b);
static bool lu_writes(Expr *t, Local *x);

static void lu_expr(ListUses *u, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref == REF_LOCAL && e->as.name.local == u->x) u->names++;
        break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) lu_expr(u, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: lu_expr(u, e->as.unary.operand); break;
    case EX_BINARY: lu_expr(u, e->as.binary.left); lu_expr(u, e->as.binary.right); break;
    case EX_COND: lu_expr(u, e->as.cond.cond); lu_expr(u, e->as.cond.then); lu_expr(u, e->as.cond.els); break;
    case EX_CALL: {
        Expr *callee = e->as.call.callee, *recv = e->as.call.receiver;
        if (e->as.call.kind == CALL_BUILTIN && e->as.call.builtin == BI_LEN && e->as.call.args.len == 1) {
            Expr *a = e->as.call.args.items[0].value;
            if (a->kind == EX_NAME && a->as.name.ref == REF_LOCAL && a->as.name.local == u->x) u->indexed++;
        }
        lu_expr(u, callee);
        if (recv && !(callee && callee->kind == EX_FIELD && callee->as.field.object == recv)) lu_expr(u, recv);
        for (int i = 0; i < e->as.call.args.len; i++) lu_expr(u, e->as.call.args.items[i].value);
        if (e->as.call.has_var_arg) { /* xs[i].change() and f(var xs[i]) write into xs too */
            if (recv && lu_writes(recv, u->x)) u->writes++;
            for (int i = 0; i < e->as.call.args.len; i++)
                if (lu_writes(e->as.call.args.items[i].value, u->x)) u->writes++;
        }
        break;
    }
    case EX_FIELD: case EX_SAFE_FIELD: lu_expr(u, e->as.field.object); break;
    case EX_INDEX: {
        Expr *o = e->as.index.object;
        if (o->kind == EX_NAME && o->as.name.ref == REF_LOCAL && o->as.name.local == u->x && e->as.index.index->kind != EX_RANGE)
            u->indexed++;
        lu_expr(u, o);
        lu_expr(u, e->as.index.index);
        break;
    }
    case EX_RANGE: lu_expr(u, e->as.range.lo); lu_expr(u, e->as.range.hi); break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) lu_expr(u, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            lu_expr(u, e->as.dict.keys.items[i]);
            lu_expr(u, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: lu_expr(u, e->as.try_.operand); break;
    case EX_BOX: lu_expr(u, e->as.box.operand); break;
    case EX_COMP: if (e->as.comp.loop) lu_block(u, e->as.comp.loop); break;
    case EX_LAMBDA:
        for (int i = 0; i < e->as.lambda.captures.len; i++)
            if (e->as.lambda.captures.items[i] == u->x) u->names += 1000; /* captured: never */
        break;
    default: break;
    }
}

/* Does this assignment target write into x through x[...]? */
static bool lu_writes(Expr *t, Local *x) {
    while (t->kind == EX_FIELD || t->kind == EX_INDEX) {
        if (t->kind == EX_INDEX && t->as.index.object->kind == EX_NAME && t->as.index.object->as.name.ref == REF_LOCAL &&
            t->as.index.object->as.name.local == x)
            return true;
        t = t->kind == EX_FIELD ? t->as.field.object : t->as.index.object;
    }
    return false;
}

static void lu_stmt(ListUses *u, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: lu_expr(u, s->as.expr.expr); break;
    case ST_LET: lu_expr(u, s->as.let.init); if (s->as.let.local == u->x) u->names += 1000; break;
    case ST_ASSIGN:
        lu_expr(u, s->as.assign.value);
        lu_expr(u, s->as.assign.target);
        if (lu_writes(s->as.assign.target, u->x)) u->writes++;
        if (s->as.assign.declares == u->x) u->names += 1000;
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            lu_expr(u, s->as.if_.conds.items[i]);
            lu_block(u, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) lu_block(u, &s->as.if_.else_block);
        break;
    case ST_WHILE: lu_expr(u, s->as.while_.cond); lu_block(u, &s->as.while_.body); break;
    case ST_FOR:
        lu_expr(u, s->as.for_.iter);
        lu_expr(u, s->as.for_.lo);
        lu_expr(u, s->as.for_.hi);
        lu_expr(u, s->as.for_.step);
        lu_block(u, &s->as.for_.body);
        break;
    case ST_RETURN: lu_expr(u, s->as.ret.value); break;
    case ST_MATCH:
        lu_expr(u, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) lu_block(u, &s->as.match.arms.items[i].body);
        break;
    case ST_RAISE: lu_expr(u, s->as.raise.value); break;
    case ST_COMP_PUSH: lu_expr(u, s->as.push.key); lu_expr(u, s->as.push.value); break;
    case ST_UNPACK:
        lu_expr(u, s->as.unpack.value);
        for (int i = 0; s->as.unpack.locals && i < s->as.unpack.names.len; i++)
            if (s->as.unpack.locals[i] == u->x) u->names += 1000;
        break;
    case ST_DEFER: lu_block(u, &s->as.defer.body); break;
    case ST_ARENA: lu_block(u, &s->as.arena.body); break;
    case ST_UNSAFE: lu_block(u, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) lu_block(u, &s->except->body);
}

static void lu_block(ListUses *u, Block *b) {
    for (int i = 0; i < b->len; i++) lu_stmt(u, b->items[i]);
}

/* The lists a loop writes into, collected from its assignment targets. */
typedef Vec(Local *) LocalVec;

static void lu_targets(Block *b, LocalVec *out);
static void lu_targets_stmt(Stmt *s, LocalVec *out) {
    if (s->kind == ST_ASSIGN) {
        Expr *t = s->as.assign.target;
        while (t->kind == EX_FIELD || t->kind == EX_INDEX) {
            Expr *o = t->kind == EX_FIELD ? t->as.field.object : t->as.index.object;
            if (t->kind == EX_INDEX && o->kind == EX_NAME && o->as.name.ref == REF_LOCAL && o->type->kind == TY_LIST &&
                t->as.index.index->kind != EX_RANGE) {
                bool have = false;
                for (int i = 0; i < out->len; i++) have |= out->items[i] == o->as.name.local;
                if (!have) vec_push(out, o->as.name.local);
            }
            t = o;
        }
    }
    switch (s->kind) {
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) lu_targets(&s->as.if_.blocks.items[i], out);
        if (s->as.if_.has_else) lu_targets(&s->as.if_.else_block, out);
        break;
    case ST_WHILE: lu_targets(&s->as.while_.body, out); break;
    case ST_FOR: lu_targets(&s->as.for_.body, out); break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) lu_targets(&s->as.match.arms.items[i].body, out);
        break;
    case ST_ARENA: lu_targets(&s->as.arena.body, out); break;
    case ST_UNSAFE: lu_targets(&s->as.unsafe.body, out); break;
    default: break;
    }
}
static void lu_targets(Block *b, LocalVec *out) {
    for (int i = 0; i < b->len; i++) lu_targets_stmt(b->items[i], out);
}

/* Before a loop: make the qualifying lists unshared once. Returns how many
   were added to g->nocow (the caller removes them after the loop). */
static int nocow_begin(Gen *g, Stmt *loop) {
    Block *body = loop->kind == ST_FOR ? &loop->as.for_.body : &loop->as.while_.body;
    LocalVec cands = {0};
    lu_targets(body, &cands);
    int added = 0;
    for (int i = 0; i < cands.len; i++) {
        Local *x = cands.items[i];
        bool active = false;
        for (int k = 0; k < g->nocow.len; k++) active |= g->nocow.items[k] == x;
        for (int k = 0; k < g->captures.len; k++) active |= g->captures.items[k] == x; /* not ours to change */
        if (active) continue;
        ListUses u = {x, 0, 0, 0};
        lu_stmt(&u, loop);
        if (u.names != u.indexed || !u.writes) continue;
        emit(g, "%s__unique(&%s);", list_name(g, x->type), local_ref(g, x));
        note(g, loop->line, "loop: list '%s' is checked for sharing once, before the loop (its writes skip the copy-on-write check)", x->name);
        vec_push(&g->nocow, x);
        added++;
    }
    vec_free(&cands);
    return added;
}

/* ---- loops checked once ----
   for i in lo..hi whose body indexes lists as xs[i], xs[i + k], xs[i - k]:
   if a single check before the loop shows every such index is in range,
   a copy of the loop without per-element checks runs, reaching the elements
   through restrict pointers (two different lists never share memory once
   the written ones are unshared, which is what lets the C compiler use
   SIMD). Otherwise the ordinary loop runs and panics where it always did. */

typedef struct {
    Local *list;
    int64_t lo, hi; /* smallest and largest k */
} FastCand;

typedef struct {
    Local *var;
    Vec(FastCand) c;
    bool bad;
} FastScan;

static bool index_offset(Expr *ix, Local *var, int64_t *off) {
    if (ix->kind == EX_NAME && ix->as.name.ref == REF_LOCAL && ix->as.name.local == var) {
        *off = 0;
        return true;
    }
    if (ix->kind == EX_BINARY && (ix->as.binary.op == TOK_PLUS || ix->as.binary.op == TOK_MINUS) &&
        ix->as.binary.right->kind == EX_INT && ix->as.binary.right->as.int_lit.value < 1000000 &&
        ix->as.binary.left->kind == EX_NAME && ix->as.binary.left->as.name.ref == REF_LOCAL &&
        ix->as.binary.left->as.name.local == var) {
        int64_t k = (int64_t)ix->as.binary.right->as.int_lit.value;
        *off = ix->as.binary.op == TOK_PLUS ? k : -k;
        return true;
    }
    return false;
}

static void fs_block(FastScan *f, Block *b);

static void fs_expr(FastScan *f, Expr *e) {
    if (!e || f->bad) return;
    switch (e->kind) {
    case EX_INDEX: {
        Expr *o = e->as.index.object, *ix = e->as.index.index;
        int64_t off;
        if (o->kind == EX_NAME && o->as.name.ref == REF_LOCAL && o->type->kind == TY_LIST && ix->kind != EX_RANGE &&
            index_offset(ix, f->var, &off)) {
            bool have = false;
            for (int i = 0; i < f->c.len; i++)
                if (f->c.items[i].list == o->as.name.local) {
                    have = true;
                    if (off < f->c.items[i].lo) f->c.items[i].lo = off;
                    if (off > f->c.items[i].hi) f->c.items[i].hi = off;
                }
            if (!have) {
                FastCand fc = {o->as.name.local, off, off};
                vec_push(&f->c, fc);
            }
        }
        fs_expr(f, o);
        fs_expr(f, ix);
        break;
    }
    case EX_LAMBDA: case EX_COMP: f->bad = true; break; /* would be generated twice */
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) fs_expr(f, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: fs_expr(f, e->as.unary.operand); break;
    case EX_BINARY: fs_expr(f, e->as.binary.left); fs_expr(f, e->as.binary.right); break;
    case EX_COND: fs_expr(f, e->as.cond.cond); fs_expr(f, e->as.cond.then); fs_expr(f, e->as.cond.els); break;
    case EX_CALL:
        fs_expr(f, e->as.call.callee);
        if (e->as.call.receiver) fs_expr(f, e->as.call.receiver);
        for (int i = 0; i < e->as.call.args.len; i++) fs_expr(f, e->as.call.args.items[i].value);
        break;
    case EX_FIELD: case EX_SAFE_FIELD: fs_expr(f, e->as.field.object); break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) fs_expr(f, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            fs_expr(f, e->as.dict.keys.items[i]);
            fs_expr(f, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: fs_expr(f, e->as.try_.operand); break;
    case EX_BOX: fs_expr(f, e->as.box.operand); break;
    default: break;
    }
}

static void fs_stmt(FastScan *f, Stmt *s) {
    if (f->bad) return;
    switch (s->kind) {
    case ST_FOR: case ST_WHILE: case ST_DEFER: f->bad = true; return; /* innermost loops only */
    case ST_EXPR: fs_expr(f, s->as.expr.expr); break;
    case ST_LET: fs_expr(f, s->as.let.init); break;
    case ST_ASSIGN: fs_expr(f, s->as.assign.value); fs_expr(f, s->as.assign.target); break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            fs_expr(f, s->as.if_.conds.items[i]);
            fs_block(f, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) fs_block(f, &s->as.if_.else_block);
        break;
    case ST_RETURN: fs_expr(f, s->as.ret.value); break;
    case ST_MATCH:
        fs_expr(f, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) fs_block(f, &s->as.match.arms.items[i].body);
        break;
    case ST_RAISE: fs_expr(f, s->as.raise.value); break;
    case ST_UNPACK: fs_expr(f, s->as.unpack.value); break;
    case ST_ARENA: fs_block(f, &s->as.arena.body); break;
    case ST_UNSAFE: fs_block(f, &s->as.unsafe.body); break;
    case ST_COMP_PUSH: f->bad = true; break;
    default: break;
    }
    if (s->except) fs_block(f, &s->except->body);
}

static void fs_block(FastScan *f, Block *b) {
    for (int i = 0; i < b->len && !f->bad; i++) fs_stmt(f, b->items[i]);
}

static void gen_loop_body(Gen *g, Stmt *loop, Block *b);

/* for v in lo..hi (no step, end excluded): emit the checked-once version
   and the ordinary one. Returns false (emitting nothing) if it doesn't apply. */
static bool gen_for_fast(Gen *g, Stmt *s, const char *ct, const char *var, const char *lo, const char *hi) {
    FastScan f = {s->as.for_.local, {0}, false};
    fs_block(&f, &s->as.for_.body);
    StrBuf cond = {0};
    int start = g->fast.len;
    for (int i = 0; !f.bad && i < f.c.len; i++) {
        FastCand *fc = &f.c.items[i];
        Local *x = fc->list;
        bool captured = false, nocow = false;
        for (int k = 0; k < g->captures.len; k++) captured |= g->captures.items[k] == x;
        for (int k = 0; k < g->nocow.len; k++) nocow |= g->nocow.items[k] == x;
        if (captured) continue;
        ListUses u = {x, 0, 0, 0};
        lu_stmt(&u, s);
        if (u.names != u.indexed) continue;  /* could change length or be shared during the loop */
        if (u.writes && !nocow) continue;    /* writes must not copy the buffer mid-loop */
        const char *L = list_name(g, x->type), *ref = local_ref(g, x);
        sb_printf(&cond, "%s%s + (%lld) >= 0 && %s <= %s__len(%s) - (%lld)", cond.len ? " && " : "", lo, (long long)fc->lo,
                  hi, L, ref, (long long)fc->hi);
        struct FastIdx fi = {x, s->as.for_.local, new_tmp(g)};
        vec_push(&g->fast, fi);
    }
    if (f.bad || g->fast.len == start) {
        vec_free(&f.c);
        sb_free(&cond);
        g->fast.len = start;
        return false;
    }
    emit(g, "if (%s) {", sb_cstr(&cond));
    g->indent++;
    StrBuf names = {0};
    for (int k = start; k < g->fast.len; k++) {
        struct FastIdx *fi = &g->fast.items[k];
        const char *ref = local_ref(g, fi->list);
        if (is_soa(g, fi->list->type)) { /* one pointer per field array */
            FieldList *fs = &fi->list->type->elem->decl->fields;
            for (int q = 0; q < fs->len; q++)
                emit(g, "%s *restrict %s_%s = (%s).b ? (%s).b->%s : NULL;", ctype(g, fs->items[q].type), fi->ptr,
                     field_name(g, fs->items[q].name), ref, ref, field_name(g, fs->items[q].name));
        } else {
            emit(g, "%s *restrict %s = (%s).b ? (%s).b->data : NULL;", ctype(g, fi->list->type->elem), fi->ptr, ref, ref);
        }
        sb_printf(&names, "%s'%s'", names.len ? ", " : "", fi->list->name);
    }
    note(g, s->line, "loop: bounds of %s checked once before the loop; no per-element checks (the C compiler can use SIMD)",
         sb_cstr(&names));
    emit(g, "for (%s %s = %s; %s < %s; %s++) {", ct, var, lo, var, hi, var);
    gen_loop_body(g, s, &s->as.for_.body);
    emit(g, "}");
    g->indent--;
    g->fast.len = start;
    emit(g, "} else {");
    g->indent++;
    struct NoteList *notes = g->notes; /* the same body again: don't report it twice */
    g->notes = NULL;
    emit(g, "for (%s %s = %s; %s < %s; %s++) {", ct, var, lo, var, hi, var);
    gen_loop_body(g, s, &s->as.for_.body);
    emit(g, "}");
    g->notes = notes;
    g->indent--;
    emit(g, "}");
    vec_free(&f.c);
    sb_free(&cond);
    sb_free(&names);
    return true;
}

#define LOOP_REGION_BUDGET 262144 /* bytes per iteration from the region; more comes from the heap */

/* A loop body. When the checker found that nothing made in an iteration
   outlives it, and the body allocates, each iteration gets a region: its
   allocations are pointer bumps, freed together when the iteration ends. */
static void gen_loop_body(Gen *g, Stmt *loop, Block *b) {
    vec_push(&g->loops, g->scopes.len);
    if (loop->region && block_allocates(b)) {
        note(g, loop->line, "loop: each iteration gets its own memory region (allocations are pointer bumps, freed together)");
        if (g->notes && explaining(g)) g->notes->regions++;
        g->indent++;
        emit(g, "msr_region_begin_budget(%d);", LOOP_REGION_BUDGET);
        scope_push(g);
        vec_push(&g->arena_scopes, g->scopes.len - 1);
        for (int i = 0; i < b->len; i++) gen_stmt(g, b->items[i]);
        scope_pop(g, !ends_with_jump(b));
        g->indent--;
    } else {
        gen_block(g, b);
    }
    g->loops.len--;
}

/* for x in list / for ch in txt: iterate over a snapshot. The loop holds its
   own reference, so changing the variable inside the loop (which copies on
   write) never disturbs the iteration. Elements are borrowed from it. */
static void gen_for_each(Gen *g, Stmt *s) {
    Local *l = s->as.for_.local;
    Expr *it = s->as.for_.iter;
    emit(g, "{");
    g->indent++;
    scope_push(g);
    int m = stmt_begin(g);
    const char *src;
    bool owns = true;
    if (s->as.for_.borrow_iter) { /* own.c: the body never changes it, so no snapshot */
        CVal v = gen_expr(g, it);
        src = v.code;
        if (!v.owned) owns = false;
        else if (!take_temp(g, v.code)) {
            src = hoist(g, it->type, v.code, false).code;
            emit_retain(g, it->type, src);
        }
        if (!owns && explaining(g)) {
            g->notes->borrows++;
            note(g, it->line, "loop reads its %s in place (the body doesn't change it): no snapshot, no reference count",
                 s->as.for_.iter_kind == FOR_DICT ? "dict" : s->as.for_.iter_kind == FOR_TXT ? "text" : "list");
        }
    } else {
        src = gen_owned(g, it);
    }
    const char *snap = new_tmp(g), *i = new_tmp(g);
    emit(g, "%s %s = %s;", ctype(g, it->type), snap, src);
    stmt_end(g, m);
    if (owns) add_local(g, snap, it->type);
    const char *var = local_name(g, l);
    if (s->as.for_.iter_kind == FOR_DICT) { /* keys, in insertion order */
        emit(g, "for (int64_t %s = %s.b ? %s.b->first : 0; %s < (%s.b ? %s.b->n : 0); %s++) {", i, snap, snap, i, snap, snap, i);
        g->indent++;
        emit(g, "if (!%s.b->e[%s].alive) continue;", snap, i);
        emit(g, "%s %s = %s.b->e[%s].key;", ctype(g, l->type), var, snap, i);
        g->indent--;
    } else if (s->as.for_.iter_kind == FOR_LIST) {
        emit(g, "for (int64_t %s = 0; %s < %s__len(%s); %s++) {", i, i, list_name(g, it->type), snap, i);
        g->indent++;
        emit(g, "%s %s = %s__get(%s, %s);", ctype(g, l->type), var, list_name(g, it->type), snap, i);
        if (s->as.for_.index) emit(g, "int64_t %s = %s;", local_name(g, s->as.for_.index), i); /* for i, x in enumerate(xs) */
        g->indent--;
    } else {
        const char *n = new_tmp(g);
        emit(g, "for (int64_t %s = 0, %s = 0; %s < %s.len; %s += %s) {", i, n, i, snap, i, n);
        g->indent++;
        emit(g, "%s = msr_txt_char_bytes(%s, %s);", n, snap, i);
        emit(g, "if (%s + %s > %s.len) %s = %s.len - %s;", i, n, snap, n, snap, i);
        emit(g, "msr_txt %s = {%s.ptr + %s, (int32_t)%s, %s.back ? %s.back + (uint32_t)%s : 0};", var, snap, i, n, snap, snap, i);
        g->indent--;
    }
    gen_loop_body(g, s, &s->as.for_.body);
    emit(g, "}");
    scope_pop(g, true);
    g->indent--;
    emit(g, "}");
}

static void gen_for(Gen *g, Stmt *s) {
    if (s->as.for_.iter_kind != FOR_RANGE) {
        gen_for_each(g, s);
        return;
    }
    Local *l = s->as.for_.local;
    Type *t = l->type;
    const char *ct = ctype(g, t);
    emit(g, "{");
    g->indent++;
    int m = stmt_begin(g);
    const char *lo = hoist(g, t, cast(g, gen_expr(g, s->as.for_.lo).code, s->as.for_.lo->type, t), false).code;
    const char *hi = hoist(g, t, cast(g, gen_expr(g, s->as.for_.hi).code, s->as.for_.hi->type, t), false).code;
    const char *step = NULL;
    if (s->as.for_.step)
        step = hoist(g, t, cast(g, gen_expr(g, s->as.for_.step).code, s->as.for_.step->type, t), false).code;
    stmt_end(g, m);
    const char *var = local_name(g, l);

    /* [x for i in a..b] of numbers, bools...: the list's room is made once
       (exactly b - a elements) and each element is written straight in */
    Local *fill_saved = g->fill;
    const char *fd_saved = g->fill_d, *fk_saved = g->fill_k;
    Stmt *push = s->as.for_.body.len == 1 ? s->as.for_.body.items[0] : NULL;
    bool fill = s->as.for_.synthetic && !step && !s->as.for_.inclusive && push && push->kind == ST_COMP_PUSH &&
                !push->as.push.key && push->as.push.target->type->kind == TY_LIST &&
                !type_is_managed(push->as.push.target->type->elem) && !is_soa(g, push->as.push.target->type);
    if (fill) {
        Type *lt = push->as.push.target->type;
        const char *L = ctype(g, lt), *r = local_name(g, push->as.push.target);
        g->fill = push->as.push.target;
        g->fill_d = new_tmp(g);
        g->fill_k = new_tmp(g);
        emit(g, "if (%s > %s) %s__reserve(&%s, (int64_t)%s - (int64_t)%s);", hi, lo, L, r, hi, lo);
        emit(g, "%s *%s = %s.b ? %s.b->data : NULL;", ctype(g, lt->elem), g->fill_d, r, r);
        emit(g, "int64_t %s = %s.b ? %s.b->len : 0;", g->fill_k, r, r);
    }
    if (!step && !s->as.for_.inclusive && gen_for_fast(g, s, ct, var, lo, hi)) {
        if (fill) emit(g, "if (%s.b) %s.b->len = %s;", local_name(g, g->fill), local_name(g, g->fill), g->fill_k);
        g->fill = fill_saved, g->fill_d = fd_saved, g->fill_k = fk_saved;
        g->indent--;
        emit(g, "}");
        return;
    }
    if (!step && !s->as.for_.inclusive) {
        emit(g, "for (%s %s = %s; %s < %s; %s++) {", ct, var, lo, var, hi, var);
    } else {
        /* general form: stops cleanly at the type's limits instead of overflowing */
        const char *it = new_tmp(g), *ok = new_tmp(g);
        const char *lt = s->as.for_.inclusive ? "<=" : "<", *gt = s->as.for_.inclusive ? ">=" : ">";
        const char *cond;
        if (step) {
            emit(g, "if (%s == 0) msr_panic(\"range step can't be 0\", %d);", step, s->line);
            cond = t->is_signed ? F("(%s > 0 ? %s %s %s : %s %s %s)", step, it, lt, hi, it, gt, hi)
                                : F("%s %s %s", it, lt, hi);
        } else {
            cond = F("%s %s %s", it, lt, hi);
        }
        emit(g, "for (%s %s = %s, %s = 1; %s && %s; %s = !__builtin_add_overflow(%s, %s, &%s)) {", ct, it, lo,
             ok, ok, cond, ok, it, step ? step : F("(%s)1", ct), it);
        g->indent++;
        emit(g, "%s %s = %s;", ct, var, it);
        g->indent--;
    }
    gen_loop_body(g, s, &s->as.for_.body);
    emit(g, "}");
    if (fill) emit(g, "if (%s.b) %s.b->len = %s;", local_name(g, g->fill), local_name(g, g->fill), g->fill_k);
    g->fill = fill_saved, g->fill_d = fd_saved, g->fill_k = fk_saved;
    g->indent--;
    emit(g, "}");
}

/* s += "{a}, {b}" or s += txt(x) on a variable: format straight into s's
   buffer instead of building a temporary text and copying it. Only when the
   right side doesn't read s (it's empty while being written). */
static bool gen_append_into(Gen *g, Stmt *s, const char *lv) {
    Expr *target = s->as.assign.target, *value = s->as.assign.value;
    if (s->as.assign.op != TOK_PLUS_EQ || target->kind != EX_NAME || target->as.name.ref != REF_LOCAL) return false;
    bool interp = value->kind == EX_INTERP;
    bool conv = value->kind == EX_CALL && value->as.call.kind == CALL_CONVERT && value->as.call.conv->kind == TY_TXT;
    if (!interp && !conv) return false;
    if (own_count_uses(target->as.name.local, value)) return false;
    if (interp) {
        int n = value->as.interp.parts.len;
        Expr **exprs = arena_alloc(g->arena, sizeof(Expr *) * (size_t)(n + 1));
        CVal *vals = arena_alloc(g->arena, sizeof(CVal) * (size_t)(n + 1));
        for (int i = 0; i < n; i++) exprs[i] = value->as.interp.parts.items[i].expr;
        gen_args(g, exprs, n, vals, false, NULL);
        const char *sb = new_tmp(g);
        emit(g, "msr_sb %s = msr_sb_take(&%s);", sb, lv);
        for (int i = 0; i < n; i++) {
            InterpPart *p = &value->as.interp.parts.items[i];
            if (p->expr) gen_append(g, F("&%s", sb), vals[i].code, p->expr->type, p->spec, false);
            else if (p->len > 0) emit(g, "msr_sb_putn(&%s, %s, %d);", sb, c_string(g, p->text, p->len), p->len);
        }
        emit(g, "%s = msr_sb_finish(&%s);", lv, sb);
    } else {
        Expr *arg = value->as.call.args.items[0].value;
        CVal a = gen_expr(g, arg);
        if (!a.stable) a = hoist(g, arg->type, a.code, false);
        const char *sb = new_tmp(g);
        emit(g, "msr_sb %s = msr_sb_take(&%s);", sb, lv);
        gen_append(g, F("&%s", sb), a.code, arg->type, NULL, false);
        emit(g, "%s = msr_sb_finish(&%s);", lv, sb);
    }
    if (g->loops.len) note(g, s->line, "txt += in a loop: written straight into the text (no temporary text)");
    return true;
}

/* The same variable or field chain (a.b.c), named twice. */
static bool same_place(Expr *a, Expr *b) {
    if (!a || !b || a->kind != b->kind) return false;
    if (a->kind == EX_NAME)
        return a->as.name.ref == b->as.name.ref && (a->as.name.ref == REF_LOCAL ? a->as.name.local == b->as.name.local : a->as.name.name == b->as.name.name);
    if (a->kind == EX_FIELD) return a->as.field.name == b->as.field.name && same_place(a->as.field.object, b->as.field.object);
    return false;
}
/* The one `d.get(k) ?? x` inside e (NULL if none, or more than one). */
static Expr *find_get_or(Expr *e, Expr *d, Expr *k, int *count) {
    if (!e) return NULL;
    if (e->kind == EX_BINARY && e->as.binary.op == TOK_QQ) {
        Expr *c = e->as.binary.left;
        if (c->kind == EX_CALL && c->as.call.kind == CALL_BUILTIN && c->as.call.builtin == BI_GET && c->as.call.args.len == 1 &&
            same_place(c->as.call.receiver, d) && same_place(c->as.call.args.items[0].value, k)) {
            (*count)++;
            return e;
        }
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
   idiom): one lookup, then the value changes where it is, or the key goes
   in. Only when nothing in f can change d (no calls) and k and d are
   variables (or fields). */
static bool gen_upsert(Gen *g, Stmt *s) {
    Expr *target = s->as.assign.target, *value = s->as.assign.value;
    if (s->as.assign.op != TOK_EQ || target->kind != EX_INDEX || target->as.index.object->type->kind != TY_DICT) return false;
    Expr *d = target->as.index.object, *k = target->as.index.index;
    Type *dt = d->type;
    if (type_is_managed(dt->elem) || !(k->kind == EX_NAME && k->as.name.ref == REF_LOCAL) || k->type != dt->key) return false;
    if (!(d->kind == EX_NAME || d->kind == EX_FIELD) || has_call(value)) return false;
    int count = 0;
    Expr *go = find_get_or(value, d, k, &count);
    if (!go || count != 1 || has_call(go->as.binary.right)) return false;
    const char *D = ctype(g, dt), *dp = new_tmp(g), *x = new_tmp(g), *old = new_tmp(g);
    emit(g, "%s *%s = &%s;", D, dp, gen_lvalue(g, d));
    emit(g, "%s__unique(%s);", D, dp);
    const char *kc = local_ref(g, k->as.name.local);
    /* straight to the hash: the last-key cache rarely holds the key a counting loop wants next */
    emit(g, "int64_t %s = %s->b ? %s__find_h(*%s, %s, %s__hash(%s->b, %s)) : -1;", x, dp, D, dp, kc, D, dp, kc);
    CVal dflt = gen_expr(g, go->as.binary.right);
    emit(g, "%s %s = %s >= 0 ? %s->b->e[%s].val : %s;", ctype(g, dt->elem), old, x, dp, x, cast(g, dflt.code, go->as.binary.right->type, dt->elem));
    Expr *saved = g->subst;
    const char *saved_code = g->subst_code;
    g->subst = go;
    g->subst_code = old;
    CVal nv = gen_expr(g, value);
    g->subst = saved;
    g->subst_code = saved_code;
    const char *nc = cast(g, nv.code, value->type, dt->elem);
    emit(g, "if (%s >= 0) %s->b->e[%s].val = %s;", x, dp, x, nc);
    emit(g, "else %s__setb(%s, %s, %s);", D, dp, kc, nc);
    return true;
}

static void gen_assign(Gen *g, Stmt *s) {
    Expr *target = s->as.assign.target, *value = s->as.assign.value;
    int m = stmt_begin(g);

    if (s->as.assign.declares) {
        Local *l = s->as.assign.declares;
        bool owns;
        const char *v = gen_init(g, l, value, &owns);
        const char *name = local_name(g, l);
        emit(g, "%s %s = %s;", ctype(g, l->type), name, v);
        stmt_end(g, m);
        if (owns) add_local(g, name, l->type);
        return;
    }

    if (gen_upsert(g, s)) {
        stmt_end(g, m);
        return;
    }
    if (s->as.assign.op == TOK_EQ && target->kind == EX_INDEX && target->as.index.object->type->kind == TY_DICT) {
        /* d[k] = v inserts or replaces */
        Type *dt = target->as.index.object->type;
        Expr *ix = target->as.index.index;
        const char *v = cast(g, type_is_managed(value->type) ? gen_owned(g, value) : gen_expr(g, value).code, value->type, dt->elem);
        if (type_is_managed(dt->elem) || ix->kind == EX_NAME) v = hoist(g, dt->elem, v, false).code; /* computed before a key variable may move */
        /* a key that isn't a temporary or a variable at its last use is
           borrowed: the dict takes a reference only when it's a new key */
        bool borrow = false;
        const char *k;
        if (type_is_managed(ix->type) && ix->type == dt->key &&
            !(ix->kind == EX_NAME && ix->as.name.ref == REF_LOCAL && !no_move_reason(g, ix->as.name.local, ix))) {
            CVal kv = gen_expr(g, ix);
            borrow = !kv.owned;
            k = kv.code;
            if (kv.owned && !take_temp(g, kv.code)) {
                k = hoist(g, dt->key, kv.code, false).code;
                emit_retain(g, dt->key, k);
            }
        } else {
            k = cast(g, type_is_managed(ix->type) ? gen_owned(g, ix) : gen_expr(g, ix).code, ix->type, dt->key);
        }
        if (type_is_managed(dt->key)) k = hoist(g, dt->key, k, false).code;
        const char *base = gen_lvalue(g, target->as.index.object);
        emit(g, "%s__set%s(&%s, %s, %s);", ctype(g, dt), borrow ? "b" : "", base, k, v);
        stmt_end(g, m);
        return;
    }
    Type *tt = target->type;
    Field *bf = boxed_field(g, target);
    if (bf) { /* p.left = v: a new box replaces the old one (the checker allows only =) */
        const char *slot = target->kind == EX_FIELD
                               ? F("(%s).%s", gen_lvalue(g, target->as.field.object), field_name(g, target->as.field.name))
                               : gen_lvalue(g, target);
        const char *v = cast(g, gen_owned(g, value), value->type, tt);
        emit(g, "%s__set(&%s, %s);", bx_name(g, box_of(bf)), slot, bx_make(g, bf, v));
        stmt_end(g, m);
        return;
    }
    const char *lv = gen_lvalue(g, target);
    if (s->as.assign.op == TOK_EQ) {
        if (type_is_managed(tt)) {
            const char *v = cast(g, gen_owned(g, value), value->type, tt);
            emit_release(g, tt, lv);
            emit(g, "%s = %s;", lv, v);
        } else {
            emit(g, "%s = %s;", lv, cast(g, gen_expr(g, value).code, value->type, tt));
        }
        stmt_end(g, m);
        return;
    }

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
    Type *ot = s->as.assign.operand_type;
    if (ot->kind == TY_TXT && gen_append_into(g, s, lv)) {
        stmt_end(g, m);
        return;
    }
    if ((strstr(lv, "__at_mut") || strstr(lv, "__f_")) && !has_call(value)) { /* xs[i].f += v: find the element once, not twice */
        const char *p = new_tmp(g);
        emit(g, "%s *%s = &%s;", ctype(g, tt), p, lv);
        lv = F("(*%s)", p);
    }
    CVal rv = gen_expr(g, value);
    if (ot->kind == TY_LIST && bin == TOK_PLUS) { /* xs += ys where ys may be xs itself: a new list, then the old one goes */
        const char *t = new_tmp(g);
        emit(g, "%s %s = %s__concat(%s, %s);", ctype(g, tt), t, list_name(g, ot), lv, rv.code);
        emit_release(g, tt, lv);
        emit(g, "%s = %s;", lv, t);
        stmt_end(g, m);
        return;
    }
    Type *rt = (bin == TOK_SHL || bin == TOK_SHR) ? value->type : ot;
    const char *code = binop(g, bin, ot, cast(g, lv, tt, ot), cast(g, rv.code, value->type, rt), s->line);
    if (ot->kind == TY_TXT) { /* s += "x": grows s in place when it isn't shared */
        emit(g, "msr_txt_append(&%s, %s);", lv, rv.code);
        if (g->loops.len) note(g, s->line, "txt += in a loop: appends in place while the text isn't shared (no copy per step)");
    } else {
        emit(g, "%s = %s;", lv, cast(g, code, ot, tt));
    }
    stmt_end(g, m);
}

static void gen_match(Gen *g, Stmt *s) {
    Expr *subj = s->as.match.subject;
    Type *t = subj->type;
    EnumDecl *ed = t->kind == TY_ENUM ? t->enum_decl : NULL;
    emit(g, "{");
    g->indent++;
    scope_push(g);
    int m = stmt_begin(g);
    const char *snap = new_tmp(g);
    if (s->as.match.by_ref) { /* var names: the subject itself, made unshared on the way (no copy) */
        const char *sp = new_tmp(g);
        emit(g, "%s *%s = &%s;", ctype(g, t), sp, gen_lvalue(g, subj));
        stmt_end(g, m);
        snap = F("(*%s)", sp);
        if (explaining(g)) note(g, subj->line, "match with var names: changes the value where it is (no copy)");
    } else if (type_is_managed(t) && (s->as.match.in_place || fixed_name(g, subj))) { /* nothing can change it: matched where it is, no copy */
        CVal v = gen_expr(g, subj);
        if (explaining(g) && subj->kind != EX_NAME) note(g, subj->line, "match reads its value in place (no case changes it): no copy, no reference count");
        if (subj->kind == EX_NAME) {
            snap = v.code;
        } else { /* the place's address, found once */
            const char *sp = new_tmp(g);
            emit(g, "%s *%s = &%s;", ctype(g, t), sp, v.code);
            snap = F("(*%s)", sp);
        }
        stmt_end(g, m);
    } else {
        const char *src = type_is_managed(t) ? gen_owned(g, subj) : gen_expr(g, subj).code;
        emit(g, "%s %s = %s;", ctype(g, t), snap, src);
        stmt_end(g, m);
        add_local(g, snap, t);
        if (explaining(g) && type_is_managed(t) && (subj->kind == EX_NAME || subj->kind == EX_FIELD || subj->kind == EX_INDEX))
            note(g, subj->line, "match copies its value (+1 reference): a case changes or may move the variable it comes from");
    }

    bool first = true;
    for (int a = 0; a < s->as.match.arms.len; a++) {
        MatchArm *arm = &s->as.match.arms.items[a];
        StrBuf cond = {0};
        bool always = false;
        for (int k = 0; k < arm->patterns.len; k++) {
            Pattern *p = &arm->patterns.items[k];
            const char *c = "1";
            if (p->kind == PAT_WILD) always = true;
            else if (p->kind == PAT_VARIANT) c = F("%s.tag == %d", snap, p->variant_index);
            else c = eq_code(g, t, snap, cast(g, gen_expr(g, p->literal).code, p->literal->type, t));
            sb_printf(&cond, "%s%s", k ? " || " : "", c);
        }
        emit(g, first ? "if (%s) {" : "} else if (%s) {", always ? "1" : sb_cstr(&cond));
        sb_free(&cond);
        first = false;
        g->indent++;
        if (ed && arm->patterns.len == 1 && arm->patterns.items[0].kind == PAT_VARIANT) {
            Pattern *p = &arm->patterns.items[0];
            Variant *v = &ed->variants.items[p->variant_index];
            for (int b = 0; b < p->bind_locals.len; b++) {
                Local *l = p->bind_locals.items[b];
                if (!l) continue;
                if (l->by_ref) /* var name: points at the field in the subject */
                    emit(g, "%s *%s = &%s.u.%s.%s;", ctype(g, l->type), local_name(g, l), snap, variant_member(g, v),
                         field_name(g, v->fields.items[b].name));
                else if (v->fields.items[b].boxed) /* the value out of its box (borrowed, like the field) */
                    emit(g, "%s %s = %s;", ctype(g, l->type), local_name(g, l),
                         bx_get(g, &v->fields.items[b], F("%s.u.%s.%s", snap, variant_member(g, v), field_name(g, v->fields.items[b].name))));
                else
                    emit(g, "%s %s = %s.u.%s.%s;", ctype(g, l->type), local_name(g, l), snap, variant_member(g, v),
                         field_name(g, v->fields.items[b].name));
            }
        }
        gen_block_body(g, &arm->body);
        g->indent--;
    }
    if (!first) emit(g, "}");
    scope_pop(g, true);
    g->indent--;
    emit(g, "}");
}

/* Store a value of type rom into lvalue lv of type 	o. owned says
   whether the value is already +1. resh means lv was just declared. */
static void store_into(Gen *g, const char *lv, Type *to, const char *code, Type *from, bool owned, bool fresh) {
    if (!type_is_managed(to)) {
        emit(g, "%s = %s;", lv, cast(g, code, from, to));
        return;
    }
    const char *n = new_tmp(g);
    emit(g, "%s %s = %s;", ctype(g, to), n, cast(g, code, from, to));
    if (!owned) emit_retain(g, to, n);
    if (!fresh) emit_release(g, to, lv);
    emit(g, "%s = %s;", lv, n);
}

/* The except statement's store: into a place, or d[k] = v when dbase is set
   (inserts the key like any d[k] = v; the key stays the statement's). */
static void except_store(Gen *g, const char *dbase, const char *dkey, Type *dt, const char *target, Type *tt,
                         const char *code, Type *from, bool owned, bool fresh) {
    if (!dbase) {
        store_into(g, target, tt, code, from, owned, fresh);
        return;
    }
    const char *v = new_tmp(g), *k = new_tmp(g);
    emit(g, "%s %s = %s;", ctype(g, dt->elem), v, cast(g, code, from, dt->elem));
    if (!owned) emit_retain(g, dt->elem, v);
    emit(g, "%s %s = %s;", ctype(g, dt->key), k, dkey);
    emit_retain(g, dt->key, k);
    emit(g, "%s__set(&%s, %s, %s);", ctype(g, dt), dbase, k, v);
}

/* x = f() except e: fallback   /   f() except e: ...
   The result and the statement's other temporaries live in a scope around
   the whole thing, so leaving the except block (return/break) frees them. */
static void gen_except_stmt(Gen *g, Stmt *s) {
    ExceptClause *ex = s->except;
    Expr *value = s->kind == ST_EXPR ? s->as.expr.expr : s->kind == ST_LET ? s->as.let.init : s->as.assign.value;
    Type *rt = value->type, *u = rt->elem;
    Local *decl = s->kind == ST_LET ? s->as.let.local : s->kind == ST_ASSIGN ? s->as.assign.declares : NULL;
    const char *target = NULL;
    Type *tt = u;
    if (decl) {
        tt = decl->type;
        target = local_name(g, decl);
        emit(g, "%s %s;", ctype(g, tt), target);
    }
    emit(g, "{");
    g->indent++;
    scope_push(g);
    int m = stmt_begin(g);
    CVal r = gen_expr(g, value);
    const char *dbase = NULL, *dkey = NULL; /* d[k] = f() except ...: inserts k */
    Type *dt = NULL;
    if (s->kind == ST_ASSIGN && !decl) {
        Expr *te = s->as.assign.target;
        tt = te->type;
        if (te->kind == EX_INDEX && te->as.index.object->type->kind == TY_DICT) {
            dt = te->as.index.object->type;
            Expr *ix = te->as.index.index;
            CVal k = guard(g, ix, gen_expr(g, ix));
            dkey = cast(g, k.code, ix->type, dt->key);
            dbase = gen_lvalue(g, te->as.index.object);
            target = dbase;
        } else {
            target = gen_lvalue(g, te);
        }
    }
    temps_to_scope(g, m);
    bool fresh = decl != NULL;
    bool fl = flag_call(value); /* the call returned its value; a failure is in the error block */

    emit(g, fl ? "if (!MSR_FAILING()) {" : "if ((%s).ok) {", r.code);
    g->indent++;
    if (target && u->kind != TY_VOID) except_store(g, dbase, dkey, dt, target, tt, fl ? r.code : F("(%s).val", r.code), u, false, fresh);
    g->indent--;
    emit(g, "} else {");
    g->indent++;
    scope_push(g);
    if (ex->local) {
        const char *en = local_name(g, ex->local);
        if (fl) {
            emit(g, "msr_txt %s = msr_take_err();", en);
        } else {
            emit(g, "msr_txt %s = (%s).err;", en, r.code);
            emit(g, "msr_txt_retain(%s);", en);
        }
        add_local(g, en, &type_errval);
    } else if (fl) {
        emit(g, "msr_txt_release(msr_take_err());");
    }
    Block *b = &ex->body;
    for (int i = 0; i < b->len - (ex->value ? 1 : 0); i++) gen_stmt(g, b->items[i]);
    if (ex->value && target) {
        int m2 = stmt_begin(g);
        bool managed = type_is_managed(ex->value->type);
        CVal v = gen_expr(g, ex->value);
        bool owned = managed && v.owned && take_temp(g, v.code);
        except_store(g, dbase, dkey, dt, target, tt, v.code, ex->value->type, owned, fresh);
        stmt_end(g, m2);
    }
    scope_pop(g, !ends_with_jump(b));
    g->indent--;
    emit(g, "}");
    scope_pop(g, true);
    g->indent--;
    emit(g, "}");
    if (decl) add_local(g, target, tt);
}

static void gen_stmt_inner(Gen *g, Stmt *s);

static void gen_stmt(Gen *g, Stmt *s) {
    if (g->framed && s->line > 0) emit(g, "msr_fr.line = %d;", s->line);
    int fixed = g->fixed_now.len;
    gen_stmt_inner(g, s);
    g->fixed_now.len = fixed;
}

static void gen_stmt_inner(Gen *g, Stmt *s) {
    if (s->except && (s->kind == ST_EXPR || s->kind == ST_LET || s->kind == ST_ASSIGN)) {
        gen_except_stmt(g, s);
        return;
    }
    switch (s->kind) {
    case ST_UNSAFE:
        note(g, s->line, "unsafe: no bounds or overflow checks in this block; memory from alloc is yours to free");
        g->unsafe++;
        emit(g, "{ /* unsafe */");
        g->indent++;
        scope_push(g);
        for (int i = 0; i < s->as.unsafe.body.len; i++) gen_stmt(g, s->as.unsafe.body.items[i]);
        scope_pop(g, !ends_with_jump(&s->as.unsafe.body));
        g->indent--;
        emit(g, "}");
        g->unsafe--;
        break;
    case ST_ARENA: /* a region for everything allocated inside, released when the block is left */
        note(g, s->line, "with arena: allocations inside are bump-allocated and freed together when the block ends");
        emit(g, "msr_region_begin();");
        emit(g, "{");
        g->indent++;
        scope_push(g);
        vec_push(&g->arena_scopes, g->scopes.len - 1);
        for (int i = 0; i < s->as.arena.body.len; i++) gen_stmt(g, s->as.arena.body.items[i]);
        scope_pop(g, !ends_with_jump(&s->as.arena.body));
        g->indent--;
        emit(g, "}");
        break;
    case ST_DEFER: { /* nothing now: unwind_to emits it wherever the block is left */
        struct DeferEntry d = {&s->as.defer.body, g->scopes.len - 1, g->unsafe};
        vec_push(&g->defers, d);
        break;
    }
    case ST_UNPACK: { /* evaluate the whole right side first, then assign: a, b = b, a works */
        int m = stmt_begin(g);
        Expr *v = s->as.unpack.value;
        Type *t = v->type;
        CVal src = guard(g, v, gen_expr(g, v));
        if (!src.stable) src = hoist(g, t, src.code, false);
        for (int i = 0; i < s->as.unpack.names.len; i++) {
            Local *l = s->as.unpack.locals ? s->as.unpack.locals[i] : NULL;
            if (!l) continue;
            const char *field = F("(%s).f%d", src.code, i);
            const char *name = local_name(g, l);
            if (s->as.unpack.declares[i]) {
                emit(g, "%s %s = %s;", ctype(g, l->type), name, field);
                emit_retain(g, l->type, name);
            } else {
                store_into(g, l->by_ref ? F("(*%s)", name) : name, l->type, field, t->elems[i], false, false);
            }
        }
        stmt_end(g, m);
        for (int i = 0; i < s->as.unpack.names.len; i++)
            if (s->as.unpack.locals && s->as.unpack.locals[i] && s->as.unpack.declares[i])
                add_local(g, local_name(g, s->as.unpack.locals[i]), s->as.unpack.locals[i]->type);
        break;
    }
    case ST_COMP_PUSH: {
        int m = stmt_begin(g);
        Local *res = s->as.push.target;
        Type *t = res->type;
        const char *r = local_name(g, res);
        Expr *v = s->as.push.value, *k = s->as.push.key;
        const char *kc = NULL;
        if (k) { /* key first, like Python */
            kc = cast(g, type_is_managed(k->type) ? gen_owned(g, k) : gen_expr(g, k).code, k->type, t->key);
            kc = hoist(g, t->key, kc, false).code;
        }
        const char *vc = cast(g, type_is_managed(v->type) ? gen_owned(g, v) : gen_expr(g, v).code, v->type, t->elem);
        if (type_is_managed(t->elem)) vc = hoist(g, t->elem, vc, false).code;
        if (k) emit(g, "%s__set(&%s, %s, %s);", ctype(g, t), r, kc, vc);
        else if (g->fill == res) emit(g, "%s[%s++] = %s;", g->fill_d, g->fill_k, vc);
        else emit(g, "%s__push(&%s, %s);", ctype(g, t), r, vc);
        stmt_end(g, m);
        break;
    }
    case ST_RAISE: {
        int m = stmt_begin(g);
        const char *err = gen_owned(g, s->as.raise.value);
        const char *n = new_tmp(g);
        emit(g, "msr_txt %s = %s;", n, err);
        gen_fail(g, n, s->line);
        g->temps.len = m;
        for (int i = 0; i < g->wbs.len; i++) /* emitted by gen_fail; nothing after a raise runs */
            if (g->wbs.items[i].mark >= m) g->wbs.len = i;
        break;
    }
    case ST_MATCH:
        gen_match(g, s);
        break;
    case ST_EXPR: {
        int m = stmt_begin(g);
        CVal v = gen_expr(g, s->as.expr.expr);
        if (v.code[0] && !v.stable) emit(g, "(void)%s;", v.code);
        stmt_end(g, m);
        break;
    }
    case ST_LET: {
        Local *l = s->as.let.local;
        int m = stmt_begin(g);
        bool owns;
        const char *v = cast(g, gen_init(g, l, s->as.let.init, &owns), s->as.let.init->type, l->type);
        const char *name = local_name(g, l);
        emit(g, "%s %s = %s;", ctype(g, l->type), name, v);
        stmt_end(g, m);
        if (owns) add_local(g, name, l->type);
        break;
    }
    case ST_ASSIGN:
        gen_assign(g, s);
        break;
    case ST_IF:
        gen_if(g, s, 0);
        break;
    case ST_WHILE: {
        int nc = nocow_begin(g, s);
        if (is_trivial(s->as.while_.cond)) {
            emit(g, "while (%s) {", gen_expr(g, s->as.while_.cond).code);
            gen_loop_body(g, s, &s->as.while_.body);
            emit(g, "}");
        } else {
            emit(g, "for (;;) {");
            g->indent++;
            const char *c = gen_condition(g, s->as.while_.cond);
            emit(g, "if (!(%s)) break;", c);
            g->indent--;
            gen_loop_body(g, s, &s->as.while_.body);
            emit(g, "}");
        }
        g->nocow.len -= nc;
        break;
    }
    case ST_FOR: {
        int nc = nocow_begin(g, s);
        gen_for(g, s);
        g->nocow.len -= nc;
        break;
    }
    case ST_BREAK:
    case ST_CONTINUE:
        unwind_to(g, vec_last(&g->loops));
        emit(g, s->kind == ST_BREAK ? "break;" : "continue;");
        break;
    case ST_RETURN: {
        Expr *v = s->as.ret.value;
        if (!v) {
            unwind_to(g, 0);
            if (flagged(g->fn)) emit(g, "return;");
            else if (g->fn->ret->kind == TY_RESULT) emit(g, "return (%s){ .ok = true };", ctype(g, g->fn->ret));
            else emit(g, "return;");
            break;
        }
        int m = stmt_begin(g);
        Type *rt = g->fn->ret;
        bool fl = flagged(g->fn);
        if (v->kind == EX_TRY && v->as.try_.operand->kind == EX_CALL && rt->kind == TY_RESULT &&
            !strcmp(ctype(g, v->as.try_.operand->type), ctype(g, rt)) && fl == flag_call(v->as.try_.operand) &&
            (!fl || g->defers.len == 0)) {
            /* return try f(): f's result is already this function's result, failure
               or value: handed on whole, not opened and built again (flagged: the
               error stays in the block, unless a deferred block could change it) */
            CVal c = gen_expr(g, v->as.try_.operand);
            Type *ct = fl ? rt->elem : rt;
            if (fl && ct->kind == TY_VOID) {
                stmt_end(g, m);
                unwind_to(g, 0);
                emit(g, "return;");
                break;
            }
            const char *r = new_tmp(g);
            emit(g, "%s %s = %s;", ctype(g, ct), r, c.code);
            if (c.owned) take_temp(g, c.code);
            else if (type_is_managed(ct)) emit_retain(g, ct, r);
            stmt_end(g, m);
            unwind_to(g, 0);
            emit(g, "return %s;", r);
            break;
        }
        Type *vt = fl ? rt->elem : rt;
        if (fl && v->type->kind == TY_RESULT) { /* return t.wait() (a result value): opened like try */
            Expr *tr = arena_alloc(g->arena, sizeof(Expr));
            memset(tr, 0, sizeof *tr);
            tr->kind = EX_TRY;
            tr->line = v->line;
            tr->col = v->col;
            tr->type = v->type->elem;
            tr->as.try_.operand = v;
            v = tr;
        }
        const char *code = cast(g, type_is_managed(vt) ? gen_owned(g, v) : gen_expr(g, v).code, v->type, vt);
        const char *r = new_tmp(g);
        emit(g, "%s %s = %s;", ctype(g, vt), r, code);
        stmt_end(g, m);
        unwind_to(g, 0); /* deferred blocks run after the value is computed */
        emit(g, "return %s;", r);
        break;
    }
    case ST_PASS:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

static const char *fn_signature(Gen *g, FnDecl *fn) {
    StrBuf sb = {0};
    sb_printf(&sb, "%s %s(", ret_ctype(g, fn), fn_name(g, fn));
    bool any = false;
    if (fn->owner) {
        sb_printf(&sb, "%s *self", struct_name(g, fn->owner));
        any = true;
    }
    for (int i = 0; i < fn->params.len; i++) {
        Local *l = fn->params.items[i].local;
        if (any) sb_puts(&sb, ", ");
        sb_printf(&sb, l->by_ref ? "%s *%s" : "%s %s", ctype(g, l->type), local_name(g, l));
        any = true;
    }
    if (!any) sb_puts(&sb, "void");
    sb_putc(&sb, ')');
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

static void gen_fn(Gen *g, FnDecl *fn) {
    g->fn = fn;
    g->tmp = 0;
    g->temps.len = 0;
    g->locals.len = 0;
    g->scopes.len = 0;
    g->loops.len = 0;
    g->defers.len = 0;
    g->arena_scopes.len = 0;
    own_fn(fn);
    if (fn->generic_of && explaining(g)) {
        StrBuf ts = {0};
        for (int i = 0; i < fn->params.len; i++) sb_printf(&ts, "%s%s", i ? ", " : "", fn->params.items[i].local->type->name);
        note(g, fn->line, "generic '%s' compiled for (%s): a specialized copy, no boxing", fn->name, sb_cstr(&ts));
        sb_free(&ts);
    }
    emit(g, "static %s {", fn_signature(g, fn));
    g->indent++;
    emit_frame(g, fn);
    scope_push(g); /* the body's scope, holding the kept parameters too */
    for (int i = 0; i < fn->params.len; i++) {
        Local *p = fn->params.items[i].local;
        if (!p || !p->sink) continue;
        add_local(g, local_name(g, p), p->type); /* passed owned (own.c): released here unless moved on */
        if (explaining(g))
            note(g, fn->params.items[i].line, "parameter '%s' is kept (stored or returned): callers pass it owned, so their last use or temporary moves in", p->name);
    }
    for (int i = 0; i < fn->body.len; i++) gen_stmt(g, fn->body.items[i]);
    scope_pop(g, !ends_with_jump(&fn->body));
    if (fn->ret->kind == TY_RESULT && fn->ret->elem->kind == TY_VOID) {
        if (!ends_with_jump(&fn->body) && !flagged(fn)) emit(g, "return (R_void){ .ok = true };");
    } else if (fn->ret->kind != TY_VOID && !ends_with_jump(&fn->body)) emit(g, "msr_panic(\"reached the end of %s without returning\", %d);", fn->name, fn->line);
    g->indent--;
    emit(g, "}");
    emit(g, "");
    g->framed = false;
}


static void emit_type_def(Gen *g, Type *t, TypeList *done);

static void emit_field_deps(Gen *g, FieldList *fields, TypeList *done) {
    for (int i = 0; i < fields->len; i++) {
        Type *ft = fields->items[i].type;
        if (fields->items[i].boxed) continue; /* a pointer: the box is defined after every type */
        if (ft->kind == TY_STRUCT || ft->kind == TY_ENUM || ft->kind == TY_OPTIONAL || ft->kind == TY_TUPLE) emit_type_def(g, ft, done);
    }
}

/* ---- field order in memory ----
   Fields are laid out largest alignment first, which removes padding (a
   struct {bool, int, bool} takes 16 bytes instead of 24). Constructors use
   designated initializers and printing/equality follow the declaration, so
   the order is invisible to programs. Exception: a struct reachable through
   ptr[T] (unsafe code passing it to C) keeps its declared layout. */
static int64_t type_align(Type *t) {
    switch (t->kind) {
    case TY_INT: case TY_FLOAT: return t->bits / 8;
    case TY_BOOL: return 1;
    case TY_STRUCT: {
        int64_t a = 1;
        for (int i = 0; i < t->decl->fields.len; i++) {
            int64_t fa = t->decl->fields.items[i].boxed ? 8 : type_align(t->decl->fields.items[i].type);
            if (fa > a) a = fa;
        }
        return a;
    }
    case TY_OPTIONAL: return type_align(t->elem);
    case TY_TUPLE: {
        int64_t a = 1;
        for (int i = 0; i < t->nelems; i++) {
            int64_t ea = type_align(t->elems[i]);
            if (ea > a) a = ea;
        }
        return a;
    }
    default: return 8; /* text, lists, dicts, functions, pointers, enums, results */
    }
}

/* Bytes the fields take in this order (for --explain; -1 if not simple). */
static int64_t layout_size(Gen *g, FieldList *fields, int *order) {
    int64_t off = 0, maxa = 1;
    for (int k = 0; k < fields->len; k++) {
        Type *t = fields->items[order ? order[k] : k].type;
        int64_t a, sz;
        if (t->kind == TY_INT || t->kind == TY_FLOAT) a = sz = t->bits / 8;
        else if (t->kind == TY_BOOL) a = sz = 1;
        else if (t->kind == TY_TXT) a = 8, sz = 16;
        else if (t->kind == TY_LIST || t->kind == TY_DICT || t->kind == TY_PTR) a = sz = 8;
        else return -1;
        off = (off + a - 1) / a * a + sz;
        if (a > maxa) maxa = a;
    }
    (void)g;
    return (off + maxa - 1) / maxa * maxa;
}

static bool keeps_declared_layout(Type *t) {
    for (int i = 0; i < ptr_type_count(); i++)
        if (ptr_type_at(i)->elem == t) return true;
    return false;
}

static int64_t field_align(Field *f) { return f->boxed ? 8 : type_align(f->type); }

static void emit_fields(Gen *g, FieldList *fields, bool reorder) {
    int *order = arena_alloc(g->arena, sizeof(int) * (size_t)(fields->len + 1));
    for (int i = 0; i < fields->len; i++) order[i] = i;
    if (reorder) /* stable insertion sort, largest alignment first */
        for (int i = 1; i < fields->len; i++) {
            int x = order[i], j = i - 1;
            int64_t ax = field_align(&fields->items[x]);
            while (j >= 0 && field_align(&fields->items[order[j]]) < ax) {
                order[j + 1] = order[j];
                j--;
            }
            order[j + 1] = x;
        }
    for (int i = 0; i < fields->len; i++) {
        Field *f = &fields->items[order[i]];
        if (f->boxed) emit(g, "%s *%s;", bx_name(g, box_of(f)), field_name(g, f->name));
        else emit(g, "%s %s;", ctype(g, f->type), field_name(g, f->name));
    }
}

/* Define a struct or enum after everything it holds by value. An enum is a
   tag plus a union with one struct per variant that carries data. */
static void emit_type_def(Gen *g, Type *t, TypeList *done) {
    for (int i = 0; i < done->len; i++)
        if (done->items[i] == t) return;
    vec_push(done, t);
    if (t->kind == TY_TUPLE) {
        for (int i = 0; i < t->nelems; i++) {
            Type *e = t->elems[i];
            if (e->kind == TY_STRUCT || e->kind == TY_ENUM || e->kind == TY_OPTIONAL || e->kind == TY_TUPLE) emit_type_def(g, e, done);
        }
        StrBuf sb = {0};
        for (int i = 0; i < t->nelems; i++) sb_printf(&sb, " %s f%d;", ctype(g, t->elems[i]), i);
        emit(g, "struct %s {%s };", ctype(g, t), sb_cstr(&sb));
        sb_free(&sb);
        return;
    }
    if (t->kind == TY_RESULT) { /* T! = { ok, val | err } */
        Type *e = t->elem;
        if (e->kind == TY_STRUCT || e->kind == TY_ENUM || e->kind == TY_OPTIONAL || e->kind == TY_TUPLE) emit_type_def(g, e, done);
        if (e->kind == TY_VOID) emit(g, "struct %s { bool ok; msr_txt err; };", ctype(g, t));
        else emit(g, "struct %s { bool ok; union { %s val; msr_txt err; }; };", ctype(g, t), ctype(g, e)); /* never both: they share the space */
        return;
    }
    if (t->kind == TY_OPTIONAL) { /* T? = { has, val } */
        Type *e = t->elem;
        if (e->kind == TY_STRUCT || e->kind == TY_ENUM || e->kind == TY_TUPLE) emit_type_def(g, e, done);
        emit(g, "struct %s { bool has; %s val; };", opt_name(g, t), ctype(g, e));
        return;
    }
    if (t->kind == TY_STRUCT) {
        StructDecl *sd = t->decl;
        emit_field_deps(g, &sd->fields, done);
        emit(g, "struct %s {", struct_name(g, sd));
        g->indent++;
        bool fixed = keeps_declared_layout(t);
        emit_fields(g, &sd->fields, !fixed);
        if (!fixed && explaining(g)) {
            int *order = arena_alloc(g->arena, sizeof(int) * (size_t)(sd->fields.len + 1));
            for (int i = 0; i < sd->fields.len; i++) order[i] = i;
            for (int i = 1; i < sd->fields.len; i++) {
                int x = order[i], j = i - 1;
                while (j >= 0 && field_align(&sd->fields.items[order[j]]) < field_align(&sd->fields.items[x])) {
                    order[j + 1] = order[j];
                    j--;
                }
                order[j + 1] = x;
            }
            int64_t before = layout_size(g, &sd->fields, NULL), after = layout_size(g, &sd->fields, order);
            if (before > 0 && after < before)
                note_in(g, sd->mod, sd->line, "struct %s: fields reordered in memory, %lld -> %lld bytes (no padding)", sd->name,
                        (long long)before, (long long)after);
        }
        if (sd->fields.len == 0) emit(g, "char unused_;");
        g->indent--;
        emit(g, "};");
        return;
    }
    EnumDecl *ed = t->enum_decl;
    bool any_data = false;
    for (int v = 0; v < ed->variants.len; v++) {
        emit_field_deps(g, &ed->variants.items[v].fields, done);
        if (ed->variants.items[v].fields.len) any_data = true;
    }
    emit(g, "struct %s {", enum_name(g, ed));
    g->indent++;
    emit(g, "int32_t tag;");
    if (any_data) {
        emit(g, "union {");
        g->indent++;
        for (int v = 0; v < ed->variants.len; v++) {
            Variant *var = &ed->variants.items[v];
            if (!var->fields.len) continue;
            emit(g, "struct {");
            g->indent++;
            emit_fields(g, &var->fields, true);
            g->indent--;
            emit(g, "} %s;", variant_member(g, var));
        }
        g->indent--;
        emit(g, "} u;");
    }
    g->indent--;
    emit(g, "};");
}

static void emit_result_helpers(Gen *g, Type *t, bool protos_only) {
    const char *rn = ctype(g, t);
    const char *ops[2] = {"retain", "release"};
    for (int k = 0; k < 2; k++) {
        if (protos_only) {
            emit(g, "static void %s__%s(%s *r);", rn, ops[k], rn);
            continue;
        }
        emit(g, "static inline void %s__%s(%s *r) {", rn, ops[k], rn);
        g->indent++;
        if (t->elem->kind != TY_VOID && type_is_managed(t->elem)) {
            emit(g, "if (r->ok) {");
            g->indent++;
            if (k == 0) emit_retain(g, t->elem, "r->val");
            else emit_release(g, t->elem, "r->val");
            g->indent--;
            emit(g, "} else {");
            emit(g, "    msr_txt_%s(r->err);", ops[k]);
            emit(g, "}");
        } else {
            emit(g, "if (!r->ok) msr_txt_%s(r->err);", ops[k]);
        }
        g->indent--;
        emit(g, "}");
    }
}

static void emit_tuple_helpers(Gen *g, Type *t, bool protos_only) {
    const char *T = ctype(g, t);
    if (type_is_managed(t)) {
        const char *ops[2] = {"retain", "release"};
        for (int k = 0; k < 2; k++) {
            if (protos_only) {
                emit(g, "static void %s__%s(%s *p);", T, ops[k], T);
                continue;
            }
            emit(g, "static void %s__%s(%s *p) {", T, ops[k], T);
            g->indent++;
            for (int i = 0; i < t->nelems; i++) {
                const char *f = F("p->f%d", i);
                if (k == 0) emit_retain(g, t->elems[i], f);
                else emit_release(g, t->elems[i], f);
            }
            g->indent--;
            emit(g, "}");
        }
    }
    if (protos_only) {
        emit(g, "static void %s__repr(msr_sb *sb, const %s *p);", T, T);
        if (type_is_comparable(t)) emit(g, "static bool %s__eq(const %s *a, const %s *b);", T, T, T);
        return;
    }
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p) {", T, T);
    g->indent++;
    emit(g, "msr_sb_putc(sb, '(');");
    for (int i = 0; i < t->nelems; i++) {
        if (i) emit(g, "msr_sb_cstr(sb, \", \");");
        gen_append(g, "sb", F("p->f%d", i), t->elems[i], NULL, true);
    }
    emit(g, "msr_sb_putc(sb, ')');");
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(t)) {
        StrBuf sb = {0};
        sb_puts(&sb, "return true");
        for (int i = 0; i < t->nelems; i++)
            sb_printf(&sb, " && %s", eq_code(g, t->elems[i], F("a->f%d", i), F("b->f%d", i)));
        emit(g, "static bool %s__eq(const %s *a, const %s *b) { %s; }", T, T, T, sb_cstr(&sb));
        sb_free(&sb);
    }
}

static void emit_option_protos(Gen *g, Type *t) {
    const char *on = opt_name(g, t);
    if (type_is_managed(t)) {
        emit(g, "static void %s__retain(%s *p);", on, on);
        emit(g, "static void %s__release(%s *p);", on, on);
    }
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p);", on, on);
    if (type_is_comparable(t)) emit(g, "static bool %s__eq(const %s *a, const %s *b);", on, on, on);
}

static void emit_option_helpers(Gen *g, Type *t) {
    const char *on = opt_name(g, t);
    if (type_is_managed(t)) {
        emit(g, "static void %s__retain(%s *p) {", on, on);
        g->indent++;
        emit(g, "if (p->has) {");
        g->indent++;
        emit_retain(g, t->elem, "p->val");
        g->indent--;
        emit(g, "}");
        g->indent--;
        emit(g, "}");
        emit(g, "static void %s__release(%s *p) {", on, on);
        g->indent++;
        emit(g, "if (p->has) {");
        g->indent++;
        emit_release(g, t->elem, "p->val");
        g->indent--;
        emit(g, "}");
        g->indent--;
        emit(g, "}");
    }
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p) {", on, on);
    g->indent++;
    gen_append(g, "sb", "(*p)", t, NULL, true);
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(t)) {
        emit(g, "static bool %s__eq(const %s *a, const %s *b) {", on, on, on);
        emit(g, "    if (a->has != b->has) return false;");
        emit(g, "    return !a->has || %s;", eq_code(g, t->elem, "a->val", "b->val"));
        emit(g, "}");
    }
}

/* The variants of a managed enum that hold counted data, as a bit mask; 0
   when every variant does (or there are too many for a mask): then the
   retain / release functions are called directly. */
static unsigned long long enum_rc_mask(EnumDecl *ed) {
    if (ed->variants.len > 64) return 0;
    unsigned long long m = 0;
    bool all = true;
    for (int v = 0; v < ed->variants.len; v++) {
        Variant *var = &ed->variants.items[v];
        bool any = false;
        for (int f = 0; f < var->fields.len; f++) any |= type_is_managed(var->fields.items[f].type);
        if (any) m |= 1ull << v;
        else all = false;
    }
    return all ? 0 : m;
}

static void emit_enum_protos(Gen *g, EnumDecl *ed) {
    const char *en = enum_name(g, ed);
    if (ed->is_managed) {
        if (enum_rc_mask(ed)) {
            emit(g, "static void %s__retain_slow(%s *p);", en, en);
            emit(g, "static void %s__release_slow(%s *p);", en, en);
            emit(g, "static inline void %s__retain(%s *p);", en, en);
            emit(g, "static inline void %s__release(%s *p);", en, en);
        } else {
            emit(g, "static void %s__retain(%s *p);", en, en);
            emit(g, "static void %s__release(%s *p);", en, en);
        }
    }
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p);", en, en);
    if (type_is_comparable(ed->type)) emit(g, "static bool %s__eq(const %s *a, const %s *b);", en, en, en);
}

static void emit_enum_helpers(Gen *g, EnumDecl *ed) {
    const char *en = enum_name(g, ed);
    if (ed->is_managed) {
        const char *ops[2] = {"retain", "release"};
        unsigned long long mask = enum_rc_mask(ed);
        for (int k = 0; k < 2; k++) {
            if (mask) { /* only some variants hold counted data: test the tag inline */
                emit(g, "static inline void %s__%s(%s *p) { if ((0x%llxull >> p->tag) & 1) %s__%s_slow(p); }", en,
                     ops[k], en, mask, en, ops[k]);
                emit(g, "static void %s__%s_slow(%s *p) {", en, ops[k], en);
            } else {
                emit(g, "static void %s__%s(%s *p) {", en, ops[k], en);
            }
            g->indent++;
            emit(g, "switch (p->tag) {");
            for (int v = 0; v < ed->variants.len; v++) {
                Variant *var = &ed->variants.items[v];
                bool any = false;
                for (int f = 0; f < var->fields.len; f++) any |= type_is_managed(var->fields.items[f].type);
                if (!any) continue;
                emit(g, "case %d:", v);
                g->indent++;
                for (int f = 0; f < var->fields.len; f++) {
                    const char *lv = F("p->u.%s.%s", variant_member(g, var), field_name(g, var->fields.items[f].name));
                    if (k == 0) emit_field_retain(g, &var->fields.items[f], lv);
                    else emit_field_release(g, &var->fields.items[f], lv);
                }
                emit(g, "break;");
                g->indent--;
            }
            emit(g, "default: break;");
            emit(g, "}");
            g->indent--;
            emit(g, "}");
        }
    }
    /* Shape.Circle(r=2.0) / Color.Red */
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p) {", en, en);
    g->indent++;
    emit(g, "switch (p->tag) {");
    for (int v = 0; v < ed->variants.len; v++) {
        Variant *var = &ed->variants.items[v];
        emit(g, "case %d:", v);
        g->indent++;
        const char *head = F("%s.%s%s", ed->name, var->name, var->fields.len ? "(" : "");
        emit(g, "msr_sb_cstr(sb, %s);", c_string(g, head, (int)strlen(head)));
        for (int f = 0; f < var->fields.len; f++) {
            Field *fd = &var->fields.items[f];
            const char *label = F("%s%s=", f ? ", " : "", fd->name);
            emit(g, "msr_sb_cstr(sb, %s);", c_string(g, label, (int)strlen(label)));
            if (fd->boxed) emit(g, "%s__repr(sb, p->u.%s.%s);", bx_name(g, box_of(fd)), variant_member(g, var), field_name(g, fd->name));
            else gen_append(g, "sb", F("p->u.%s.%s", variant_member(g, var), field_name(g, fd->name)), fd->type, NULL, true);
        }
        if (var->fields.len) emit(g, "msr_sb_putc(sb, ')');");
        emit(g, "break;");
        g->indent--;
    }
    emit(g, "default: break;");
    emit(g, "}");
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(ed->type)) {
        emit(g, "static bool %s__eq(const %s *a, const %s *b) {", en, en, en);
        g->indent++;
        emit(g, "if (a->tag != b->tag) return false;");
        emit(g, "switch (a->tag) {");
        for (int v = 0; v < ed->variants.len; v++) {
            Variant *var = &ed->variants.items[v];
            if (!var->fields.len) continue;
            StrBuf sb = {0};
            sb_puts(&sb, "return true");
            for (int f = 0; f < var->fields.len; f++) {
                const char *fm = F("u.%s.%s", variant_member(g, var), field_name(g, var->fields.items[f].name));
                sb_printf(&sb, " && %s", field_eq_code(g, &var->fields.items[f], F("a->%s", fm), F("b->%s", fm)));
            }
            emit(g, "case %d: %s;", v, sb_cstr(&sb));
            sb_free(&sb);
        }
        emit(g, "default: return true;");
        emit(g, "}");
        g->indent--;
        emit(g, "}");
    }
}

static void emit_struct_helpers(Gen *g, StructDecl *sd) {
    const char *sn = struct_name(g, sd);
    if (sd->is_managed) {
        const char *ops[2] = {"retain", "release"};
        for (int k = 0; k < 2; k++) {
            emit(g, "static void %s__%s(%s *p) {", sn, ops[k], sn);
            g->indent++;
            for (int i = 0; i < sd->fields.len; i++) {
                const char *f = F("p->%s", field_name(g, sd->fields.items[i].name));
                if (k == 0) emit_field_retain(g, &sd->fields.items[i], f);
                else emit_field_release(g, &sd->fields.items[i], f);
            }
            g->indent--;
            emit(g, "}");
        }
    }
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p) {", sn, sn);
    g->indent++;
    emit(g, "msr_sb_cstr(sb, %s);", c_string(g, F("%s(", sd->name), (int)strlen(sd->name) + 1));
    for (int i = 0; i < sd->fields.len; i++) {
        Field *fd = &sd->fields.items[i];
        const char *label = F("%s%s=", i ? ", " : "", fd->name);
        emit(g, "msr_sb_cstr(sb, %s);", c_string(g, label, (int)strlen(label)));
        if (fd->boxed) emit(g, "%s__repr(sb, p->%s);", bx_name(g, box_of(fd)), field_name(g, fd->name));
        else gen_append(g, "sb", F("p->%s", field_name(g, fd->name)), fd->type, NULL, true);
    }
    emit(g, "msr_sb_putc(sb, ')');");
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(sd->type)) {
        emit(g, "static bool %s__eq(const %s *a, const %s *b) {", sn, sn, sn);
        g->indent++;
        if (sd->fields.len == 0) emit(g, "(void)a; (void)b;");
        StrBuf sb = {0};
        sb_puts(&sb, "return true");
        for (int i = 0; i < sd->fields.len; i++) {
            const char *f = field_name(g, sd->fields.items[i].name);
            sb_printf(&sb, " && %s", field_eq_code(g, &sd->fields.items[i], F("a->%s", f), F("b->%s", f)));
        }
        emit(g, "%s;", sb_cstr(&sb));
        sb_free(&sb);
        g->indent--;
        emit(g, "}");
    }
}

/* ------------------------------------------------------------------ */
/* Lists: one set of helpers per element type                          */
/*                                                                     */
/* A list is a pointer to a reference-counted buffer (NULL = empty).   */
/* Copies share the buffer; anything that writes calls __unique first, */
/* which copies the buffer if it's shared (copy on write).             */
/* ------------------------------------------------------------------ */

/* ---- Struct-of-arrays ----
   A list[S] whose struct has only number/bool fields, and whose elements the
   program reads or writes field by field (ps[i].x), is stored as one array
   per field: {rc, len, cap, x[], y[], ...}. Field loops then touch only the
   fields they use and vectorize. Whole elements are gathered into a struct
   value (get) or scattered back (put); a method that changes ps[i] works on a
   copy that is stored back at the end of the statement (value semantics make
   that exact: nothing else can see the element meanwhile). Same helper API as
   ordinary lists, so most of the compiler doesn't know the difference. */

static bool is_soa(Gen *g, Type *lt) {
    for (int i = 0; i < g->soa.len; i++)
        if (g->soa.items[i] == lt) return true;
    return false;
}

static bool soa_candidate(Type *lt) {
    if (lt->kind != TY_LIST || lt->elem->kind != TY_STRUCT) return false;
    StructDecl *sd = lt->elem->decl;
    if (sd->fields.len < 2 || keeps_declared_layout(lt->elem)) return false;
    for (int i = 0; i < sd->fields.len; i++) {
        TypeKind k = sd->fields.items[i].type->kind;
        if (k != TY_INT && k != TY_FLOAT && k != TY_BOOL) return false;
    }
    return true;
}

/* Should a list type be stored as struct-of-arrays? It pays off when loops
   stream through the list one index at a time, using fields: ps[i].x where i
   is the loop's own variable and the loop indexes ps no other way. Loops
   that pair elements (nbody: bs[i].x - bs[j].x), whole-element accesses and
   accesses outside such loops favor the ordinary layout. The layout with
   more accesses in its favor wins. */
typedef struct {
    Type *lt;
    int stream, other;
} SoaCount;

typedef Vec(SoaCount) SoaVec;

typedef struct {
    SoaVec total;
    Local *var;     /* the innermost range loop's variable, or NULL */
    SoaVec *loop;   /* that loop's own counts, or NULL */
} SoaScan;

static SoaCount *soa_count(SoaVec *v, Type *lt) {
    for (int i = 0; i < v->len; i++)
        if (v->items[i].lt == lt) return &v->items[i];
    SoaCount c = {lt, 0, 0};
    vec_push(v, c);
    return &v->items[v->len - 1];
}

static void soa_add(SoaScan *s, Type *lt, bool stream) {
    if (!soa_candidate(lt)) return;
    if (!s->loop) {
        soa_count(&s->total, lt)->other++;
        return;
    }
    SoaCount *c = soa_count(s->loop, lt);
    if (stream) c->stream++;
    else c->other++;
}

static void soa_block(SoaScan *s, Block *b);
static void soa_expr(SoaScan *s, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_FIELD: case EX_SAFE_FIELD: {
        Expr *o = e->as.field.object;
        if (e->kind == EX_FIELD && o->kind == EX_INDEX && o->as.index.index->kind != EX_RANGE && o->as.index.object->type) {
            Expr *ix = o->as.index.index;
            bool stream = s->var && ix->kind == EX_NAME && ix->as.name.ref == REF_LOCAL && ix->as.name.local == s->var;
            soa_add(s, o->as.index.object->type, stream);
            soa_expr(s, o->as.index.object);
            soa_expr(s, ix);
        } else {
            soa_expr(s, o);
        }
        break;
    }
    case EX_INDEX:
        if (e->as.index.object->type && e->as.index.index->kind != EX_RANGE)
            soa_add(s, e->as.index.object->type, false); /* a whole element */
        soa_expr(s, e->as.index.object);
        soa_expr(s, e->as.index.index);
        break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) soa_expr(s, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: soa_expr(s, e->as.unary.operand); break;
    case EX_BINARY: soa_expr(s, e->as.binary.left); soa_expr(s, e->as.binary.right); break;
    case EX_COND: soa_expr(s, e->as.cond.cond); soa_expr(s, e->as.cond.then); soa_expr(s, e->as.cond.els); break;
    case EX_CALL: {
        Expr *callee = e->as.call.callee, *recv = e->as.call.receiver;
        if (e->as.call.kind == CALL_BUILTIN && e->as.call.builtin == BI_SORT && e->as.call.args.len && recv && recv->type &&
            soa_candidate(recv->type))
            soa_count(&s->total, recv->type)->other += 1 << 20; /* sort(key=...) moves whole elements */
        soa_expr(s, callee);
        if (recv && !(callee && callee->kind == EX_FIELD && callee->as.field.object == recv)) soa_expr(s, recv);
        for (int i = 0; i < e->as.call.args.len; i++) soa_expr(s, e->as.call.args.items[i].value);
        break;
    }
    case EX_RANGE: soa_expr(s, e->as.range.lo); soa_expr(s, e->as.range.hi); break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) soa_expr(s, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            soa_expr(s, e->as.dict.keys.items[i]);
            soa_expr(s, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: soa_expr(s, e->as.try_.operand); break;
    case EX_BOX: soa_expr(s, e->as.box.operand); break;
    case EX_COMP: if (e->as.comp.loop) soa_block(s, e->as.comp.loop); break;
    case EX_LAMBDA:
        if (e->as.lambda.fn) {
            Local *var = s->var;
            SoaVec *loop = s->loop;
            s->var = NULL;
            s->loop = NULL;
            soa_block(s, &e->as.lambda.fn->body);
            s->var = var;
            s->loop = loop;
        }
        break;
    default: break;
    }
}

/* a body that isn't a range loop's (while, for-each): its accesses aren't streaming */
static void soa_plain_body(SoaScan *s, Block *b) {
    Local *var = s->var;
    SoaVec *loop = s->loop;
    s->var = NULL;
    s->loop = NULL;
    soa_block(s, b);
    s->var = var;
    s->loop = loop;
}

static void soa_stmt(SoaScan *s, Stmt *st) {
    switch (st->kind) {
    case ST_EXPR: soa_expr(s, st->as.expr.expr); break;
    case ST_LET: soa_expr(s, st->as.let.init); break;
    case ST_ASSIGN: soa_expr(s, st->as.assign.value); soa_expr(s, st->as.assign.target); break;
    case ST_IF:
        for (int i = 0; i < st->as.if_.conds.len; i++) {
            soa_expr(s, st->as.if_.conds.items[i]);
            soa_block(s, &st->as.if_.blocks.items[i]);
        }
        if (st->as.if_.has_else) soa_block(s, &st->as.if_.else_block);
        break;
    case ST_WHILE: soa_expr(s, st->as.while_.cond); soa_plain_body(s, &st->as.while_.body); break;
    case ST_FOR:
        soa_expr(s, st->as.for_.iter);
        if (st->as.for_.iter_kind == FOR_RANGE && !st->as.for_.synthetic) {
            Local *var = s->var;
            SoaVec *outer = s->loop;
            SoaVec mine = {0};
            s->var = st->as.for_.local;
            s->loop = &mine;
            soa_block(s, &st->as.for_.body);
            s->var = var;
            s->loop = outer;
            for (int i = 0; i < mine.len; i++) { /* a loop that only streams counts for; any other use spoils it */
                SoaCount *t = soa_count(&s->total, mine.items[i].lt);
                if (mine.items[i].other == 0) t->stream += mine.items[i].stream;
                else t->other += mine.items[i].stream + mine.items[i].other;
            }
            vec_free(&mine);
        } else {
            soa_plain_body(s, &st->as.for_.body);
        }
        break;
    case ST_RETURN: soa_expr(s, st->as.ret.value); break;
    case ST_MATCH:
        soa_expr(s, st->as.match.subject);
        for (int i = 0; i < st->as.match.arms.len; i++) soa_block(s, &st->as.match.arms.items[i].body);
        break;
    case ST_RAISE: soa_expr(s, st->as.raise.value); break;
    case ST_COMP_PUSH: soa_expr(s, st->as.push.key); soa_expr(s, st->as.push.value); break;
    case ST_UNPACK: soa_expr(s, st->as.unpack.value); break;
    case ST_DEFER: soa_block(s, &st->as.defer.body); break;
    case ST_ARENA: soa_block(s, &st->as.arena.body); break;
    case ST_UNSAFE: soa_block(s, &st->as.unsafe.body); break;
    default: break;
    }
    if (st->except) soa_block(s, &st->except->body);
}
static void soa_block(SoaScan *s, Block *b) {
    for (int i = 0; i < b->len; i++) soa_stmt(s, b->items[i]);
}

static void choose_soa(Gen *g, Module *m) {
    if (getenv("MESSER_NO_SOA")) return; /* for testing: every list keeps the ordinary layout */
    SoaScan s = {{0}, NULL, NULL};
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len; k++) soa_block(&s, &m->structs.items[i]->methods.items[k]->body);
    for (int i = 0; i < m->fns.len; i++)
        if (!m->fns.items[i]->is_generic && !m->fns.items[i]->is_extern) soa_block(&s, &m->fns.items[i]->body);
    for (int i = 0; i < m->instances.len; i++) soa_block(&s, &m->instances.items[i]->body);
    if (m->main && m->main->is_script) soa_block(&s, &m->main->body);
    for (int i = 0; i < s.total.len; i++) {
        SoaCount *c = &s.total.items[i];
        StructDecl *sd = c->lt->elem->decl;
        if (c->stream > c->other || getenv("MESSER_SOA_ALL")) { /* MESSER_SOA_ALL: for testing both layouts */
            vec_push(&g->soa, c->lt);
            note_in(g, sd->mod, sd->line, "%s: lists of it are stored as struct-of-arrays (%d field uses in streaming loops vs %d others)",
                    sd->name, c->stream, c->other);
        } else if (c->stream > 0) {
            note_in(g, sd->mod, sd->line, "%s: lists of it keep the ordinary layout (%d field uses in streaming loops vs %d others)",
                    sd->name, c->stream, c->other);
        }
    }
    vec_free(&s.total);
}
static void emit_soa_buf(Gen *g, Type *lt) {
    StrBuf sb = {0};
    FieldList *fs = &lt->elem->decl->fields;
    sb_printf(&sb, "struct %s_buf { int64_t rc, len, cap;", list_name(g, lt));
    for (int i = 0; i < fs->len; i++) sb_printf(&sb, " %s *%s;", ctype(g, fs->items[i].type), field_name(g, fs->items[i].name));
    sb_puts(&sb, " };");
    emit(g, "%s", sb_cstr(&sb));
    sb_free(&sb);
}

static void emit_soa_helpers(Gen *g, Type *lt) {
    const char *L = list_name(g, lt), *E = ctype(g, lt->elem);
    Type *et = lt->elem;
    FieldList *fs = &et->decl->fields;
    int nf = fs->len;
#define FN(i) field_name(g, fs->items[i].name)
#define FT(i) ctype(g, fs->items[i].type)

    emit(g, "static %s %s__alloc(int64_t cap) {", L, L);
    g->indent++;
    emit(g, "if (cap < 1) cap = 1;");
    StrBuf size = {0};
    sb_printf(&size, "((sizeof(%s_buf) + 15) & ~(size_t)15)", L);
    for (int i = 0; i < nf; i++) sb_printf(&size, " + (((size_t)cap * sizeof(%s) + 15) & ~(size_t)15)", FT(i));
    emit(g, "%s l;", L);
    emit(g, "l.b = msr_alloc(%s);", sb_cstr(&size));
    sb_free(&size);
    emit(g, "l.b->rc = 1; l.b->len = 0; l.b->cap = cap;");
    emit(g, "char *p = (char *)l.b + ((sizeof(%s_buf) + 15) & ~(size_t)15);", L);
    for (int i = 0; i < nf; i++)
        emit(g, "l.b->%s = (%s *)p; p += ((size_t)cap * sizeof(%s) + 15) & ~(size_t)15;", FN(i), FT(i), FT(i));
    emit(g, "MSR_LIVE(1);");
    emit(g, "return l;");
    g->indent--;
    emit(g, "}");
    emit(g, "static inline int64_t %s__len(%s l) { return l.b ? l.b->len : 0; }", L, L);
    emit(g, "static void %s__retain(%s *l) { if (l->b) { MSR_RC_TICK(); MSR_RC_INC(l->b->rc); } }", L, L);
    emit(g, "static void %s__release(%s *l) {", L, L);
    emit(g, "    if (!l->b) return; if (!MSR_RC_DROP(l->b->rc)) { MSR_RC_TICK(); return; } MSR_FREE_TICK();");
    emit(g, "    msr_free(l->b);");
    emit(g, "    MSR_LIVE(-1);");
    emit(g, "}");
    /* the elements a .. a+n of src in a fresh list with room for cap */
    emit(g, "static %s %s__copy_range(%s src, int64_t a, int64_t n, int64_t cap) {", L, L, L);
    g->indent++;
    emit(g, "%s r = %s__alloc(cap > n ? cap : n);", L, L);
    for (int i = 0; i < nf; i++) emit(g, "if (n) memcpy(r.b->%s, src.b->%s + a, (size_t)n * sizeof(%s));", FN(i), FN(i), FT(i));
    emit(g, "r.b->len = n;");
    emit(g, "return r;");
    g->indent--;
    emit(g, "}");
    emit(g, "static inline void %s__unique(%s *l) {", L, L);
    emit(g, "    if (__builtin_expect(l->b && l->b->rc > 1, 0)) {");
    emit(g, "        %s n = %s__copy_range(*l, 0, l->b->len, l->b->cap);", L, L);
    emit(g, "        %s o = *l;", L);
    emit(g, "        *l = n;");
    emit(g, "        %s__release(&o); /* our reference to the shared one (another thread may drop the last) */", L);
    emit(g, "    }");
    emit(g, "}");
    emit(g, "static void %s__reserve(%s *l, int64_t extra) {", L, L);
    emit(g, "    %s__unique(l);", L);
    emit(g, "    if (!l->b) { *l = %s__alloc(extra > 4 ? extra : 4); return; }", L);
    emit(g, "    if (l->b->len + extra <= l->b->cap) return;");
    emit(g, "    int64_t cap = l->b->cap * 2;");
    emit(g, "    if (cap < l->b->len + extra) cap = l->b->len + extra;");
    emit(g, "    %s n = %s__copy_range(*l, 0, l->b->len, cap);", L, L);
    emit(g, "    msr_free(l->b);");
    emit(g, "    MSR_LIVE(-1);");
    emit(g, "    *l = n;");
    emit(g, "}");
    /* gather / scatter one element (no checks: callers check) */
    StrBuf gather = {0};
    sb_printf(&gather, "(%s){ ", E);
    for (int i = 0; i < nf; i++) sb_printf(&gather, "%s.%s = l.b->%s[i]", i ? ", " : "", FN(i), FN(i));
    sb_puts(&gather, " }");
    emit(g, "static inline %s %s__get(%s l, int64_t i) { return %s; }", E, L, L, sb_cstr(&gather));
    sb_free(&gather);
    StrBuf scatter = {0};
    for (int i = 0; i < nf; i++) sb_printf(&scatter, " l->b->%s[i] = v.%s;", FN(i), FN(i));
    emit(g, "static inline void %s__put(%s *l, int64_t i, %s v) {%s }", L, L, E, sb_cstr(&scatter));
    sb_free(&scatter);
    emit(g, "static inline %s %s__get_c(%s l, int64_t i, int line) { return %s__get(l, msr_index(i, %s__len(l), line)); }", E, L, L, L, L);
    emit(g, "static inline %s %s__get_raw(%s l, int64_t i) { return %s__get(l, i < 0 ? i + l.b->len : i); }", E, L, L, L);
    emit(g, "static inline void %s__set(%s *l, int64_t i, %s v, int line) { int64_t k = msr_index(i, %s__len(*l), line); %s__unique(l); %s__put(l, k, v); }",
         L, L, E, L, L, L);
    emit(g, "static inline void %s__set_nc(%s *l, int64_t i, %s v, int line) { %s__put(l, msr_index(i, %s__len(*l), line), v); }", L, L, E, L, L);
    emit(g, "static inline void %s__set_raw(%s *l, int64_t i, %s v) { %s__unique(l); %s__put(l, i < 0 ? i + l->b->len : i, v); }", L, L, E, L, L);
    for (int i = 0; i < nf; i++) { /* one field of element i, as an lvalue */
        const char *f = FN(i), *T = FT(i);
        emit(g, "static inline %s *%s__f_%s(%s l, int64_t i, int line) { return &l.b->%s[msr_index(i, %s__len(l), line)]; }", T, L, f, L, f, L);
        emit(g, "static inline %s *%s__f_%s_mut(%s *l, int64_t i, int line) { int64_t k = msr_index(i, %s__len(*l), line); %s__unique(l); return &l->b->%s[k]; }",
             T, L, f, L, L, L, f);
        emit(g, "static inline %s *%s__f_%s_nc(%s *l, int64_t i, int line) { return &l->b->%s[msr_index(i, %s__len(*l), line)]; }", T, L, f, L, f, L);
        emit(g, "static inline %s *%s__f_%s_raw(%s l, int64_t i) { return &l.b->%s[i < 0 ? i + l.b->len : i]; }", T, L, f, L, f);
        emit(g, "static inline %s *%s__f_%s_mut_raw(%s *l, int64_t i) { %s__unique(l); return &l->b->%s[i < 0 ? i + l->b->len : i]; }", T, L, f, L, L, f);
    }
    emit(g, "static void %s__push(%s *l, %s v) {", L, L, E);
    emit(g, "    %s__reserve(l, 1);", L);
    emit(g, "    %s__put(l, l->b->len++, v);", L);
    emit(g, "}");
    emit(g, "static %s %s__pop(%s *l, int64_t i, bool has_index, int line) {", E, L, L);
    g->indent++;
    emit(g, "int64_t n = %s__len(*l);", L);
    emit(g, "if (n == 0) msr_panic(\"pop() from an empty list\", line);");
    emit(g, "int64_t k = has_index ? msr_index(i, n, line) : n - 1;");
    emit(g, "%s__unique(l);", L);
    emit(g, "%s v = %s__get(*l, k);", E, L);
    for (int i = 0; i < nf; i++) emit(g, "memmove(&l->b->%s[k], &l->b->%s[k + 1], (size_t)(n - k - 1) * sizeof(%s));", FN(i), FN(i), FT(i));
    emit(g, "l->b->len--;");
    emit(g, "return v;");
    g->indent--;
    emit(g, "}");
    emit(g, "static void %s__insert(%s *l, int64_t i, %s v) {", L, L, E);
    g->indent++;
    emit(g, "int64_t n = %s__len(*l);", L);
    emit(g, "if (i < 0) i += n;");
    emit(g, "if (i < 0) i = 0;");
    emit(g, "if (i > n) i = n;");
    emit(g, "%s__reserve(l, 1);", L);
    for (int i = 0; i < nf; i++) emit(g, "memmove(&l->b->%s[i + 1], &l->b->%s[i], (size_t)(n - i) * sizeof(%s));", FN(i), FN(i), FT(i));
    emit(g, "%s__put(l, i, v);", L);
    emit(g, "l->b->len++;");
    g->indent--;
    emit(g, "}");
    emit(g, "static void %s__clear(%s *l) { %s__release(l); l->b = NULL; }", L, L, L);
    emit(g, "static %s %s__slice(%s l, int64_t a, int64_t b) {", L, L, L);
    emit(g, "    msr_slice_bounds(&a, &b, %s__len(l));", L);
    emit(g, "    if (a >= b) return (%s){NULL};", L);
    emit(g, "    return %s__copy_range(l, a, b - a, 0);", L);
    emit(g, "}");
    emit(g, "static %s %s__concat(%s x, %s y) {", L, L, L, L);
    emit(g, "    int64_t nx = %s__len(x), ny = %s__len(y);", L, L);
    emit(g, "    if (nx + ny == 0) return (%s){NULL};", L);
    emit(g, "    %s r = nx ? %s__copy_range(x, 0, nx, nx + ny) : %s__alloc(ny);", L, L, L);
    emit(g, "    for (int64_t i = 0; i < ny; i++) %s__put(&r, r.b->len++, %s__get(y, i));", L, L);
    emit(g, "    return r;");
    emit(g, "}");
    emit(g, "static void %s__reverse(%s *l) {", L, L);
    emit(g, "    %s__unique(l);", L);
    emit(g, "    for (int64_t i = 0, j = %s__len(*l) - 1; i < j; i++, j--) {", L);
    emit(g, "        %s t = %s__get(*l, i); %s__put(l, i, %s__get(*l, j)); %s__put(l, j, t);", E, L, L, L, L);
    emit(g, "    }");
    emit(g, "}");
    emit(g, "static void %s__repr(msr_sb *sb, const %s *l) {", L, L);
    g->indent++;
    emit(g, "msr_sb_putc(sb, '[');");
    emit(g, "for (int64_t i = 0; i < %s__len(*l); i++) {", L);
    g->indent++;
    emit(g, "if (i) msr_sb_cstr(sb, \", \");");
    emit(g, "%s e = %s__get(*l, i);", E, L);
    gen_append(g, "sb", "e", et, NULL, true);
    g->indent--;
    emit(g, "}");
    emit(g, "msr_sb_putc(sb, ']');");
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(et)) {
        emit(g, "static bool %s__eq(const %s *x, const %s *y) {", L, L, L);
        emit(g, "    int64_t n = %s__len(*x);", L);
        emit(g, "    if (n != %s__len(*y)) return false;", L);
        emit(g, "    for (int64_t i = 0; i < n; i++) {");
        emit(g, "        %s a = %s__get(*x, i), b = %s__get(*y, i);", E, L, L);
        emit(g, "        if (!%s) return false;", eq_code(g, et, "a", "b"));
        emit(g, "    }");
        emit(g, "    return true;");
        emit(g, "}");
        emit(g, "static bool %s__contains(%s l, %s v) {", L, L, E);
        emit(g, "    for (int64_t i = 0; i < %s__len(l); i++) {", L);
        emit(g, "        %s e = %s__get(l, i);", E, L);
        emit(g, "        if (%s) return true;", eq_code(g, et, "e", "v"));
        emit(g, "    }");
        emit(g, "    return false;");
        emit(g, "}");
    }
    emit(g, "");
#undef FN
#undef FT
}

static void emit_list_protos(Gen *g, Type *lt) {
    const char *L = list_name(g, lt), *E = ctype(g, lt->elem);
    emit(g, "static void %s__retain(%s *l);", L, L);
    emit(g, "static void %s__release(%s *l);", L, L);
    emit(g, "static void %s__repr(msr_sb *sb, const %s *l);", L, L);
    if (type_is_comparable(lt->elem)) {
        emit(g, "static bool %s__eq(const %s *x, const %s *y);", L, L, L);
        emit(g, "static bool %s__contains(%s l, %s v);", L, L, E);
    }
}

static void emit_list_helpers(Gen *g, Type *lt) {
    const char *L = list_name(g, lt), *E = ctype(g, lt->elem);
    Type *et = lt->elem;
    bool managed = type_is_managed(et);

    emit(g, "static %s %s__alloc(int64_t cap) {", L, L);
    emit(g, "    %s l;", L);
    emit(g, "    l.b = msr_alloc(sizeof(%s_buf) + (size_t)cap * sizeof(%s));", L, E);
    emit(g, "    l.b->rc = 1; l.b->len = 0; l.b->cap = cap;");
    emit(g, "    MSR_LIVE(1);");
    emit(g, "    return l;");
    emit(g, "}");
    emit(g, "static inline int64_t %s__len(%s l) { return l.b ? l.b->len : 0; }", L, L);
    emit(g, "static void %s__retain(%s *l) { if (l->b) { MSR_RC_TICK(); MSR_RC_INC(l->b->rc); } }", L, L);

    emit(g, "static void %s__release(%s *l) {", L, L);
    g->indent++;
    emit(g, "if (!l->b) return; if (!MSR_RC_DROP(l->b->rc)) { MSR_RC_TICK(); return; } MSR_FREE_TICK();");
    if (et->kind == TY_TXT) {
        emit(g, "msr_txt_release_n(l->b->data, l->b->len);"); /* a run of pieces of one text: one change */
    } else if (managed) {
        emit(g, "for (int64_t i = 0; i < l->b->len; i++) {");
        g->indent++;
        emit_release(g, et, "l->b->data[i]");
        g->indent--;
        emit(g, "}");
    }
    emit(g, "msr_free(l->b);");
    emit(g, "MSR_LIVE(-1);");
    g->indent--;
    emit(g, "}");

    /* copy n elements into a fresh list, retaining them */
    emit(g, "static %s %s__copy(const %s *src, int64_t n, int64_t cap) {", L, L, E);
    g->indent++;
    emit(g, "%s r = %s__alloc(cap > n ? cap : n);", L, L);
    emit(g, "if (n) memcpy(r.b->data, src, (size_t)n * sizeof(%s));", E);
    emit(g, "r.b->len = n;");
    if (et->kind == TY_TXT) {
        emit(g, "msr_txt_retain_n(r.b->data, n);");
    } else if (managed) {
        emit(g, "for (int64_t i = 0; i < n; i++) {");
        g->indent++;
        emit_retain(g, et, "r.b->data[i]");
        g->indent--;
        emit(g, "}");
    }
    emit(g, "return r;");
    g->indent--;
    emit(g, "}");

    emit(g, "static inline void %s__unique(%s *l) {", L, L);
    emit(g, "    if (__builtin_expect(l->b && l->b->rc > 1, 0)) {");
    emit(g, "        %s n = %s__copy(l->b->data, l->b->len, l->b->cap);", L, L);
    emit(g, "        %s o = *l;", L);
    emit(g, "        *l = n;");
    emit(g, "        %s__release(&o); /* our reference to the shared one (another thread may drop the last) */", L);
    emit(g, "    }");
    emit(g, "}");

    emit(g, "static void %s__reserve(%s *l, int64_t extra) {", L, L);
    emit(g, "    %s__unique(l);", L);
    emit(g, "    if (!l->b) { *l = %s__alloc(extra > 4 ? extra : 4); return; }", L);
    emit(g, "    if (l->b->len + extra <= l->b->cap) return;");
    emit(g, "    int64_t cap = l->b->cap * 2;");
    emit(g, "    if (cap < l->b->len + extra) cap = l->b->len + extra;");
    emit(g, "    %s_buf *nb = msr_realloc(l->b, sizeof(%s_buf) + (size_t)cap * sizeof(%s));", L, L, E);
    emit(g, "    if (!nb) msr_panic(\"out of memory\", 0);");
    emit(g, "    nb->cap = cap;");
    emit(g, "    l->b = nb;");
    emit(g, "}");

    emit(g, "static void %s__push(%s *l, %s v) {", L, L, E);
    emit(g, "    %s__reserve(l, 1);", L);
    emit(g, "    l->b->data[l->b->len++] = v;");
    emit(g, "}");
    emit(g, "static inline %s %s__get(%s l, int64_t i) { return l.b->data[i]; }", E, L, L);
    emit(g, "static inline void %s__put(%s *l, int64_t i, %s v) { l->b->data[i] = v; }", L, L, E);
    emit(g, "static inline %s *%s__at_raw(%s l, int64_t i) { return &l.b->data[i < 0 ? i + l.b->len : i]; }", E, L, L);
    emit(g, "static inline %s *%s__at_mut_raw(%s *l, int64_t i) { %s__unique(l); return &l->b->data[i < 0 ? i + l->b->len : i]; }", E, L, L, L);
    emit(g, "static inline %s *%s__at_mut_nc(%s *l, int64_t i, int line) { return &l->b->data[msr_index(i, %s__len(*l), line)]; }", E, L, L, L);
    emit(g, "static inline %s *%s__at(%s l, int64_t i, int line) {", E, L, L);
    emit(g, "    return &l.b->data[msr_index(i, %s__len(l), line)];", L);
    emit(g, "}");
    emit(g, "static inline %s *%s__at_mut(%s *l, int64_t i, int line) {", E, L, L);
    emit(g, "    int64_t k = msr_index(i, %s__len(*l), line);", L);
    emit(g, "    %s__unique(l);", L);
    emit(g, "    return &l->b->data[k];");
    emit(g, "}");
    emit(g, "static %s %s__pop(%s *l, int64_t i, bool has_index, int line) {", E, L, L);
    emit(g, "    int64_t n = %s__len(*l);", L);
    emit(g, "    if (n == 0) msr_panic(\"pop() from an empty list\", line);");
    emit(g, "    int64_t k = has_index ? msr_index(i, n, line) : n - 1;");
    emit(g, "    %s__unique(l);", L);
    emit(g, "    %s v = l->b->data[k];", E);
    emit(g, "    memmove(&l->b->data[k], &l->b->data[k + 1], (size_t)(n - k - 1) * sizeof(%s));", E);
    emit(g, "    l->b->len--;");
    emit(g, "    return v;");
    emit(g, "}");
    emit(g, "static void %s__insert(%s *l, int64_t i, %s v) {", L, L, E);
    emit(g, "    int64_t n = %s__len(*l);", L);
    emit(g, "    if (i < 0) i += n;");
    emit(g, "    if (i < 0) i = 0;");
    emit(g, "    if (i > n) i = n;");
    emit(g, "    %s__reserve(l, 1);", L);
    emit(g, "    memmove(&l->b->data[i + 1], &l->b->data[i], (size_t)(n - i) * sizeof(%s));", E);
    emit(g, "    l->b->data[i] = v;");
    emit(g, "    l->b->len++;");
    emit(g, "}");
    emit(g, "static void %s__clear(%s *l) { %s__release(l); l->b = NULL; }", L, L, L);
    emit(g, "static %s %s__slice(%s l, int64_t a, int64_t b) {", L, L, L);
    emit(g, "    msr_slice_bounds(&a, &b, %s__len(l));", L);
    emit(g, "    if (a >= b) return (%s){NULL};", L);
    emit(g, "    return %s__copy(&l.b->data[a], b - a, 0);", L);
    emit(g, "}");
    emit(g, "static %s %s__concat(%s x, %s y) {", L, L, L, L);
    emit(g, "    int64_t nx = %s__len(x), ny = %s__len(y);", L, L);
    emit(g, "    if (nx + ny == 0) return (%s){NULL};", L);
    emit(g, "    %s r = nx ? %s__copy(x.b->data, nx, nx + ny) : %s__alloc(ny);", L, L, L);
    emit(g, "    for (int64_t i = 0; i < ny; i++) {");
    g->indent += 2;
    emit(g, "%s v = y.b->data[i];", E);
    emit_retain(g, et, "v");
    emit(g, "r.b->data[r.b->len++] = v;");
    g->indent -= 2;
    emit(g, "    }");
    emit(g, "    return r;");
    emit(g, "}");
    emit(g, "static void %s__reverse(%s *l) {", L, L);
    emit(g, "    %s__unique(l);", L);
    emit(g, "    for (int64_t i = 0, j = %s__len(*l) - 1; i < j; i++, j--) {", L);
    emit(g, "        %s t = l->b->data[i]; l->b->data[i] = l->b->data[j]; l->b->data[j] = t;", E);
    emit(g, "    }");
    emit(g, "}");

    emit(g, "static void %s__repr(msr_sb *sb, const %s *l) {", L, L);
    g->indent++;
    emit(g, "msr_sb_putc(sb, '[');");
    emit(g, "for (int64_t i = 0; i < %s__len(*l); i++) {", L);
    g->indent++;
    emit(g, "if (i) msr_sb_cstr(sb, \", \");");
    gen_append(g, "sb", "l->b->data[i]", et, NULL, true);
    g->indent--;
    emit(g, "}");
    emit(g, "msr_sb_putc(sb, ']');");
    g->indent--;
    emit(g, "}");

    if (type_is_comparable(et)) {
        emit(g, "static bool %s__eq(const %s *x, const %s *y) {", L, L, L);
        emit(g, "    int64_t n = %s__len(*x);", L);
        emit(g, "    if (n != %s__len(*y)) return false;", L);
        emit(g, "    for (int64_t i = 0; i < n; i++)");
        emit(g, "        if (!%s) return false;", eq_code(g, et, "x->b->data[i]", "y->b->data[i]"));
        emit(g, "    return true;");
        emit(g, "}");
        emit(g, "static bool %s__contains(%s l, %s v) {", L, L, E);
        emit(g, "    for (int64_t i = 0; i < %s__len(l); i++)", L);
        emit(g, "        if (%s) return true;", eq_code(g, et, "l.b->data[i]", "v"));
        emit(g, "    return false;");
        emit(g, "}");
    }
    if (type_is_orderable(et)) {
        emit(g, "static int %s__cmp(const void *a, const void *b) {", L);
        emit(g, "    const %s *x = a, *y = b;", E);
        if (et->kind == TY_TXT) emit(g, "    return msr_txt_cmp(*x, *y);");
        else emit(g, "    return (*x > *y) - (*x < *y);");
        emit(g, "}");
        emit(g, "static void %s__sort(%s *l) {", L, L);
        emit(g, "    %s__unique(l);", L);
        emit(g, "    if (%s__len(*l) > 1) qsort(l->b->data, (size_t)l->b->len, sizeof(%s), %s__cmp);", L, E, L);
        emit(g, "}");
    }
    if (type_is_numeric(et)) {
        emit(g, "static %s %s__sum(%s l, int line) {", E, L, L);
        emit(g, "    %s s = 0;", E);
        emit(g, "    for (int64_t i = 0; i < %s__len(l); i++)", L);
        if (et->kind == TY_INT) emit(g, "        s = msr_add_%s(s, l.b->data[i], line);", tsuffix(g, et));
        else emit(g, "        s += l.b->data[i];");
        emit(g, "    (void)line;");
        emit(g, "    return s;");
        emit(g, "}");
    }
    emit(g, "");
}

/* ------------------------------------------------------------------ */
/* Dicts: ordered (insertion order), like Python's compact dict.       */
/*                                                                     */
/* Entries are appended to an array; a separate open-addressing index  */
/* maps hashes to entry positions (-1 empty, -2 deleted). Copies share */
/* the buffer until one side writes (copy on write).                   */
/* ------------------------------------------------------------------ */

static const char *hash_code(Gen *g, Type *k, const char *code, bool strong) {
    if (k->kind == TY_TXT) return F(strong ? "msr_hash_txt_strong(%s)" : "msr_hash_txt(%s)", code);
    return F(strong ? "msr_hash_u64_strong((uint64_t)(%s))" : "msr_hash_u64((uint64_t)(%s))", code);
}

static void emit_dict_protos(Gen *g, Type *dt) {
    const char *D = ctype(g, dt);
    emit(g, "static void %s__retain(%s *d);", D, D);
    emit(g, "static void %s__release(%s *d);", D, D);
    emit(g, "static void %s__repr(msr_sb *sb, const %s *d);", D, D);
    if (type_is_comparable(dt->elem)) emit(g, "static bool %s__eq(const %s *x, const %s *y);", D, D, D);
}

static void emit_dict_helpers(Gen *g, Type *dt) {
    const char *D = ctype(g, dt), *K = ctype(g, dt->key), *V = ctype(g, dt->elem);
    Type *kt = dt->key, *vt = dt->elem;

    /* strong: this dict saw a probe longer than MSR_PROBE_LIMIT and switched to SipHash */
    emit(g, "static inline uint64_t %s__hash(const %s_buf *b, %s k) { return __builtin_expect(b->strong, 0) ? %s : %s; }", D, D, K,
         hash_code(g, kt, "k", true), hash_code(g, kt, "k", false));
    emit(g, "static inline uint64_t *%s__inl(%s_buf *b) { return (uint64_t *)((char *)b + sizeof(%s_buf) + (size_t)b->cap * sizeof(%s_ent)); }", D, D, D, D);
    emit(g, "static %s %s__alloc(int64_t cap) {", D, D);
    emit(g, "    if (cap < 4) cap = 4;");
    emit(g, "    if (__builtin_expect(!msr_hash_ready, 0)) msr_hash_init();");
    emit(g, "    %s d;", D);
    emit(g, "    int64_t icap = 8;");
    emit(g, "    while (icap < cap * 2) icap *= 2;");
    /* one allocation: the entries, then the index right after them (a dict
       that grows gets an index of its own, see __set) */
    emit(g, "    d.b = msr_alloc(sizeof(%s_buf) + (size_t)cap * sizeof(%s_ent) + (size_t)icap * sizeof(uint64_t));", D, D);
    emit(g, "    d.b->rc = 1; d.b->len = 0; d.b->n = 0; d.b->first = 0; d.b->cap = cap; d.b->icap = icap; d.b->last = -1; d.b->strong = 0;");
    emit(g, "    d.b->index = %s__inl(d.b);", D);
    emit(g, "    memset(d.b->index, 0, (size_t)d.b->icap * sizeof(uint64_t));");
    emit(g, "    MSR_LIVE(1);");
    emit(g, "    return d;");
    emit(g, "}");
    emit(g, "static int64_t %s__len(%s d) { return d.b ? d.b->len : 0; }", D, D);
    emit(g, "static void %s__retain(%s *d) { if (d->b) { MSR_RC_TICK(); MSR_RC_INC(d->b->rc); } }", D, D);
    emit(g, "static void %s__release(%s *d) {", D, D);
    g->indent++;
    emit(g, "if (!d->b) return; if (!MSR_RC_DROP(d->b->rc)) { MSR_RC_TICK(); return; } MSR_FREE_TICK();");
    if (type_is_managed(kt) || type_is_managed(vt)) {
        emit(g, "for (int64_t i = 0; i < d->b->n; i++) {");
        g->indent++;
        emit(g, "if (!d->b->e[i].alive) continue;");
        emit_release(g, kt, "d->b->e[i].key");
        emit_release(g, vt, "d->b->e[i].val");
        g->indent--;
        emit(g, "}");
    }
    emit(g, "if (d->b->index != %s__inl(d->b)) msr_free(d->b->index);", D);
    emit(g, "msr_free(d->b);");
    emit(g, "MSR_LIVE(-1);");
    g->indent--;
    emit(g, "}");

    /* The index: open addressing, linear probing. A slot is 0 (empty), 1 (a
       removed entry) or (hash tag << 32) | (entry + 2): the tag (the top half
       of the key's hash) rules out almost every non-matching slot without
       touching the entries or the key. Entries keep their full hash, so
       growing never hashes a key again. */
    emit(g, "static inline __attribute__((always_inline)) int64_t %s__find_h(%s d, %s k, uint64_t h) {", D, D, K);
    emit(g, "    uint64_t mask = (uint64_t)d.b->icap - 1, tag = h & 0xFFFFFFFF00000000ull;");
    emit(g, "    for (uint64_t i = h & mask;; i = (i + 1) & mask) {");
    emit(g, "        uint64_t s = d.b->index[i];");
    emit(g, "        if (s == 0) return -1;");
    emit(g, "        if ((s & 0xFFFFFFFF00000000ull) == tag && (uint32_t)s >= 2) {");
    emit(g, "            int64_t x = (int64_t)(uint32_t)s - 2;");
    emit(g, "            if (%s) return MSR_SET_LAST(d.b, x);", eq_code(g, kt, "d.b->e[x].key", "k"));
    emit(g, "        }");
    emit(g, "    }");
    emit(g, "}");
    emit(g, "static inline __attribute__((always_inline)) int64_t %s__find(%s d, %s k) {", D, D, K);
    emit(g, "    if (!d.b) return -1;");
    /* d[k] = d.get(k) + 1, `if k in d: d[k] ...`: the same key twice in a row costs one hash */
    emit(g, "    if (d.b->last >= 0 && d.b->last < d.b->n && d.b->e[d.b->last].alive && %s) return d.b->last;",
         eq_code(g, kt, "d.b->e[d.b->last].key", "k"));
    emit(g, "    return %s__find_h(d, k, %s__hash(d.b, k));", D, D);
    emit(g, "}");
    /* returns how many occupied slots it had to step over */
    emit(g, "static int64_t %s__index_put(%s_buf *b, int64_t x) {", D, D);
    emit(g, "    uint64_t mask = (uint64_t)b->icap - 1, h = b->e[x].hash;");
    emit(g, "    uint64_t i = h & mask;");
    emit(g, "    int64_t steps = 0;");
    emit(g, "    while (b->index[i] >= 2) { i = (i + 1) & mask; steps++; } /* empty or removed: reuse */");
    emit(g, "    b->index[i] = (h & 0xFFFFFFFF00000000ull) | (uint64_t)(x + 2);");
    emit(g, "    return steps;");
    emit(g, "}");
    emit(g, "static void %s__rebuild(%s_buf *b) {", D, D);
    emit(g, "    int64_t j = 0;");
    emit(g, "    for (int64_t i = 0; i < b->n; i++)");
    emit(g, "        if (b->e[i].alive) b->e[j++] = b->e[i];");
    emit(g, "    b->n = j;");
    emit(g, "    b->first = 0;");
    emit(g, "    b->last = -1;");
    emit(g, "    int64_t icap = 8;");
    emit(g, "    while (icap < b->cap * 2) icap *= 2;");
    emit(g, "    if (icap != b->icap) {");
    emit(g, "        if (b->index != %s__inl(b)) msr_free(b->index);", D);
    emit(g, "        b->index = msr_alloc((size_t)icap * sizeof(uint64_t));");
    emit(g, "        b->icap = icap;");
    emit(g, "    }");
    emit(g, "    memset(b->index, 0, (size_t)b->icap * sizeof(uint64_t));");
    emit(g, "    for (int64_t i = 0; i < b->n; i++) %s__index_put(b, i);", D);
    emit(g, "}");
    /* Under attack (keys that collide on purpose): from now on this dict uses
       SipHash with the program's secret key. Every key is hashed again. */
    emit(g, "static __attribute__((noinline, cold)) void %s__harden(%s_buf *b) {", D, D);
    emit(g, "    b->strong = 1;");
    emit(g, "    for (int64_t i = 0; i < b->n; i++)");
    emit(g, "        if (b->e[i].alive) b->e[i].hash = %s__hash(b, b->e[i].key);", D);
    emit(g, "    %s__rebuild(b);", D);
    emit(g, "}");

    emit(g, "static void %s__unique(%s *d) {", D, D);
    g->indent++;
    emit(g, "if (!d->b || d->b->rc == 1) return;");
    emit(g, "%s c = %s__alloc(d->b->cap);", D, D);
    emit(g, "c.b->strong = d->b->strong; /* the copied hashes were made with it */");
    emit(g, "for (int64_t i = 0; i < d->b->n; i++) {");
    g->indent++;
    emit(g, "if (!d->b->e[i].alive) continue;");
    emit(g, "%s_ent en = d->b->e[i];", D);
    emit_retain(g, kt, "en.key");
    emit_retain(g, vt, "en.val");
    emit(g, "c.b->e[c.b->n] = en;");
    emit(g, "%s__index_put(c.b, c.b->n++);", D);
    g->indent--;
    emit(g, "}");
    emit(g, "c.b->len = d->b->len;");
    emit(g, "%s o = *d;", D);
    emit(g, "*d = c;");
    emit(g, "%s__release(&o);", D);
    g->indent--;
    emit(g, "}");

    /* __set takes ownership of k and v; __setb borrows k (a reference of
       its own only when k is a new key) */
    for (int borrow = 0; borrow < 2; borrow++) {
    emit(g, "static void %s__set%s(%s *d, %s k, %s v) {", D, borrow ? "b" : "", D, K, V);
    g->indent++;
    emit(g, "%s__unique(d);", D);
    emit(g, "if (!d->b) *d = %s__alloc(4);", D);
    emit(g, "int64_t x = %s__find(*d, k);", D);
    emit(g, "if (x >= 0) {");
    g->indent++;
    emit_release(g, vt, "d->b->e[x].val");
    emit(g, "d->b->e[x].val = v;");
    if (!borrow) emit_release(g, kt, "k");
    emit(g, "return;");
    g->indent--;
    emit(g, "}");
    if (borrow) emit_retain(g, kt, "k");
    emit(g, "if (d->b->n == d->b->cap) {");
    emit(g, "    if (d->b->len < d->b->cap / 2) {");
    emit(g, "        %s__rebuild(d->b);", D);
    emit(g, "    } else {");
    emit(g, "        int64_t cap = d->b->cap * 2;");
    emit(g, "        bool inl = d->b->index == %s__inl(d->b);", D);
    emit(g, "        %s_buf *nb = msr_realloc(d->b, sizeof(%s_buf) + (size_t)cap * sizeof(%s_ent));", D, D, D);
    emit(g, "        if (!nb) msr_panic(\"out of memory\", 0);");
    emit(g, "        if (inl) { nb->index = NULL; nb->icap = 0; } /* it was inside the old block: __rebuild makes one of its own */");
    emit(g, "        nb->cap = cap;");
    emit(g, "        d->b = nb;");
    emit(g, "        %s__rebuild(d->b);", D);
    emit(g, "    }");
    emit(g, "}");
    emit(g, "int64_t n = d->b->n++;");
    emit(g, "d->b->e[n].key = k;");
    emit(g, "d->b->e[n].val = v;");
    emit(g, "d->b->e[n].hash = %s__hash(d->b, k);", D);
    emit(g, "d->b->e[n].alive = true;");
    emit(g, "d->b->len++;");
    emit(g, "if (__builtin_expect(%s__index_put(d->b, n) > MSR_PROBE_LIMIT, 0) && !d->b->strong) %s__harden(d->b);", D, D);
    g->indent--;
    emit(g, "}");
    }

    emit(g, "static void %s__missing(%s k, int line) {", D, K);
    g->indent++;
    emit(g, "msr_sb sb = msr_sb_new();");
    gen_append(g, "&sb", "k", kt, NULL, true);
    emit(g, "msr_sb_putc(&sb, '\\0');");
    emit(g, "msr_panicf(line, \"key not found: %%s\", sb.b->data);");
    g->indent--;
    emit(g, "}");
    emit(g, "static %s *%s__at(%s d, %s k, int line) {", V, D, D, K);
    emit(g, "    int64_t x = %s__find(d, k);", D);
    emit(g, "    if (x < 0) %s__missing(k, line);", D);
    emit(g, "    return &d.b->e[x].val;");
    emit(g, "}");
    emit(g, "static %s *%s__at_mut(%s *d, %s k, int line) {", V, D, D, K);
    emit(g, "    if (%s__find(*d, k) < 0) %s__missing(k, line);", D, D);
    emit(g, "    %s__unique(d);", D);
    emit(g, "    return &d->b->e[%s__find(*d, k)].val;", D);
    emit(g, "}");
    emit(g, "static bool %s__contains(%s d, %s k) { return %s__find(d, k) >= 0; }", D, D, K, D);
    emit(g, "static bool %s__remove(%s *d, %s k) {", D, D, K);
    g->indent++;
    emit(g, "if (%s__find(*d, k) < 0) return false;", D);
    emit(g, "%s__unique(d);", D);
    emit(g, "int64_t x = %s__find(*d, k);", D);
    emit(g, "uint64_t mask = (uint64_t)d->b->icap - 1;");
    emit(g, "for (uint64_t i = d->b->e[x].hash & mask;; i = (i + 1) & mask)");
    emit(g, "    if ((uint32_t)d->b->index[i] == (uint32_t)(x + 2)) { d->b->index[i] = 1; break; }");
    emit_release(g, kt, "d->b->e[x].key");
    emit_release(g, vt, "d->b->e[x].val");
    emit(g, "d->b->e[x].alive = false;");
    emit(g, "if (x == d->b->first) /* the next round of for k in d starts at the first live entry */");
    emit(g, "    while (d->b->first < d->b->n && !d->b->e[d->b->first].alive) d->b->first++;");
    emit(g, "d->b->len--;");
    emit(g, "return true;");
    g->indent--;
    emit(g, "}");
    emit(g, "static void %s__clear(%s *d) { %s__release(d); d->b = NULL; }", D, D, D);

    Type *ot = NULL;
    for (int i = 0; i < option_type_count(); i++)
        if (option_type_at(i)->elem == vt) ot = option_type_at(i);
    if (ot) {
        emit(g, "static inline __attribute__((always_inline)) %s %s__get(%s d, %s k) {", ctype(g, ot), D, D, K); /* the optional is built in place */
        emit(g, "    int64_t x = %s__find(d, k);", D);
        emit(g, "    if (x < 0) return (%s){0};", ctype(g, ot));
        emit(g, "    return (%s){ true, d.b->e[x].val };", ctype(g, ot));
        emit(g, "}");
    }
    for (int w = 0; w < 2; w++) {
        Type *et = w == 0 ? kt : vt;
        Type *lt = NULL;
        for (int i = 0; i < list_type_count(); i++)
            if (list_type_at(i)->elem == et) lt = list_type_at(i);
        if (!lt) continue;
        const char *L = ctype(g, lt), *field = w == 0 ? "key" : "val";
        emit(g, "static %s %s__%s(%s d) {", L, D, w == 0 ? "keys" : "values", D);
        g->indent++;
        emit(g, "%s l = {NULL};", L);
        emit(g, "for (int64_t i = 0; d.b && i < d.b->n; i++) {");
        g->indent++;
        emit(g, "if (!d.b->e[i].alive) continue;");
        emit(g, "%s x = d.b->e[i].%s;", ctype(g, et), field);
        emit_retain(g, et, "x");
        emit(g, "%s__push(&l, x);", L);
        g->indent--;
        emit(g, "}");
        emit(g, "return l;");
        g->indent--;
        emit(g, "}");
    }

    emit(g, "static void %s__repr(msr_sb *sb, const %s *d) {", D, D);
    g->indent++;
    emit(g, "msr_sb_putc(sb, '{');");
    emit(g, "bool first = true;");
    emit(g, "for (int64_t i = 0; d->b && i < d->b->n; i++) {");
    g->indent++;
    emit(g, "if (!d->b->e[i].alive) continue;");
    emit(g, "if (!first) msr_sb_cstr(sb, \", \");");
    emit(g, "first = false;");
    gen_append(g, "sb", "d->b->e[i].key", kt, NULL, true);
    emit(g, "msr_sb_cstr(sb, \": \");");
    gen_append(g, "sb", "d->b->e[i].val", vt, NULL, true);
    g->indent--;
    emit(g, "}");
    emit(g, "msr_sb_putc(sb, '}');");
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(vt)) {
        emit(g, "static bool %s__eq(const %s *x, const %s *y) {", D, D, D);
        emit(g, "    if (%s__len(*x) != %s__len(*y)) return false;", D, D);
        emit(g, "    for (int64_t i = 0; x->b && i < x->b->n; i++) {");
        emit(g, "        if (!x->b->e[i].alive) continue;");
        emit(g, "        int64_t j = %s__find(*y, x->b->e[i].key);", D);
        emit(g, "        if (j < 0 || !%s) return false;", eq_code(g, vt, "x->b->e[i].val", "y->b->e[j].val"));
        emit(g, "    }");
        emit(g, "    return true;");
        emit(g, "}");
    }
    emit(g, "");
}

/* ------------------------------------------------------------------ */
/* Interfaces                                                          */
/*                                                                     */
/* An interface value is { box, vtable }. The box is a reference-      */
/* counted copy of the struct; the vtable points at small "thunk"      */
/* functions that call the struct's methods. Boxes are read-only, so   */
/* sharing them is safe.                                               */
/* ------------------------------------------------------------------ */

static const char *box_name(Gen *g, StructDecl *sd) { return F("B_%s", struct_name(g, sd)); }

/* "void *box, double p0, S_Point *p1" (with names) or just the types */
static const char *iface_params(Gen *g, FnDecl *m, bool names) {
    StrBuf sb = {0};
    sb_puts(&sb, names ? "void *box" : "void *");
    for (int i = 0; i < m->params.len; i++) {
        Local *l = m->params.items[i].local;
        sb_printf(&sb, ", %s%s", ctype(g, l->type), l->by_ref ? " *" : "");
        if (names) sb_printf(&sb, "%sp%d", l->by_ref ? "" : " ", i);
    }
    const char *r = arena_strndup(g->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

static void emit_iface_vtable_type(Gen *g, IfaceDecl *id) {
    const char *I = ctype(g, id->type);
    emit(g, "struct %s_vt {", I);
    g->indent++;
    emit(g, "void (*drop)(void *box);");
    emit(g, "void (*repr)(msr_sb *sb, const void *box);");
    for (int k = 0; k < id->methods.len; k++) {
        FnDecl *m = id->methods.items[k];
        emit(g, "%s (*%s)(%s);", ctype(g, m->ret), mangle(g, "m_", m->name), iface_params(g, m, false));
    }
    g->indent--;
    emit(g, "};");
}

static void emit_iface_helpers(Gen *g, IfaceDecl *id) {
    const char *I = ctype(g, id->type);
    emit(g, "static void %s__retain(%s *p) { MSR_RC_INC(*(int64_t *)p->box); }", I, I);
    emit(g, "static void %s__release(%s *p) { if (p->box && MSR_RC_DROP(*(int64_t *)p->box)) p->vt->drop(p->box); }", I, I);
    emit(g, "static void %s__repr(msr_sb *sb, const %s *p) { p->vt->repr(sb, p->box); }", I, I);
}

/* The functions of one boxed field type T: counting, making a box from an
   owned value (moved in), reading it out (borrowed), printing, comparing
   by value, and replacing a field's box. */
static void emit_bx_helpers(Gen *g, Type *t, bool protos_only) {
    const char *B = bx_name(g, t), *T = ctype(g, t);
    Type *ot = option_of(t);
    const char *O = opt_name(g, ot);
    if (protos_only) {
        emit(g, "static void %s__retain(%s *b);", B, B);
        emit(g, "static void %s__release(%s *b);", B, B);
        emit(g, "static %s *%s__from(%s v);", B, B, T);
        emit(g, "static %s *%s__from_opt(%s v);", B, B, O);
        emit(g, "static inline %s %s__get(const %s *b) { return b->val; }", T, B, B);
        emit(g, "static inline %s %s__opt(const %s *b) { %s r = {0}; if (b) { r.has = true; r.val = b->val; } return r; }", O, B, B, O);
        emit(g, "static void %s__repr(msr_sb *sb, const %s *b);", B, B);
        if (type_is_comparable(t)) emit(g, "static bool %s__eq(const %s *a, const %s *b);", B, B, B);
        emit(g, "static void %s__set(%s **slot, %s *b);", B, B, B);
        emit(g, "static %s %s__take(%s **slot);", T, B, B);
        emit(g, "static %s %s__take_opt(%s **slot);", O, B, B);
        return;
    }
    /* p.f = g(p.f) (own.c: Expr.take): the value moved out, the slot left
       empty; an unshared box is freed, a shared one gives up a reference */
    emit(g, "static %s %s__take(%s **slot) {", T, B, B);
    emit(g, "    %s *b = *slot;", B);
    emit(g, "    *slot = NULL;");
    emit(g, "    %s v = b->val;", T);
    emit(g, "    if (b->rc == 1) {");
    emit(g, "        msr_free(b);");
    emit(g, "        MSR_LIVE(-1);");
    emit(g, "    } else {");
    g->indent += 2;
    emit_retain(g, t, "v");
    g->indent -= 2;
    emit(g, "        %s__release(b);", B);
    emit(g, "    }");
    emit(g, "    return v;");
    emit(g, "}");
    emit(g, "static %s %s__take_opt(%s **slot) {", O, B, B);
    emit(g, "    %s r = {0};", O);
    emit(g, "    if (!*slot) return r;");
    emit(g, "    r.has = true;");
    emit(g, "    r.val = %s__take(slot);", B);
    emit(g, "    return r;");
    emit(g, "}");
    emit(g, "static void %s__retain(%s *b) { if (b) MSR_RC_INC(b->rc); }", B, B);
    /* Boxes close cycles of types (a linked list's next), so freeing one can
       free a chain as long as the data. A box freed while another of its
       type is being freed waits in a list (linked through its count, which
       is no longer needed) that the outer release works through: a loop,
       not a recursion, so a list of a million nodes doesn't overflow the
       stack. */
    emit(g, "static MSR_TLS %s *%s__pend;", B, B);
    emit(g, "static MSR_TLS bool %s__busy;", B);
    emit(g, "static void %s__release(%s *b) {", B, B);
    emit(g, "    if (!b || !MSR_RC_DROP(b->rc)) return;");
    emit(g, "    if (%s__busy) {", B);
    emit(g, "        b->rc = (int64_t)(intptr_t)%s__pend;", B);
    emit(g, "        %s__pend = b;", B);
    emit(g, "        return;");
    emit(g, "    }");
    emit(g, "    %s__busy = true;", B);
    emit(g, "    for (;;) {");
    g->indent += 2;
    emit_release(g, t, "b->val");
    g->indent -= 2;
    emit(g, "        msr_free(b);");
    emit(g, "        MSR_LIVE(-1);");
    emit(g, "        if (!(b = %s__pend)) break;", B);
    emit(g, "        %s__pend = (%s *)(intptr_t)b->rc;", B, B);
    emit(g, "    }");
    emit(g, "    %s__busy = false;", B);
    emit(g, "}");
    emit(g, "static %s *%s__from(%s v) {", B, B, T);
    emit(g, "    %s *b = msr_alloc(sizeof(%s));", B, B);
    emit(g, "    b->rc = 1;");
    emit(g, "    b->val = v;");
    emit(g, "    MSR_LIVE(1);");
    emit(g, "    return b;");
    emit(g, "}");
    emit(g, "static %s *%s__from_opt(%s v) { return v.has ? %s__from(v.val) : NULL; }", B, B, O, B);
    emit(g, "static void %s__repr(msr_sb *sb, const %s *b) {", B, B);
    emit(g, "    if (!b) {");
    emit(g, "        msr_sb_cstr(sb, \"none\");");
    emit(g, "        return;");
    emit(g, "    }");
    g->indent++;
    gen_append(g, "sb", "b->val", t, NULL, true);
    g->indent--;
    emit(g, "}");
    if (type_is_comparable(t)) {
        emit(g, "static bool %s__eq(const %s *a, const %s *b) {", B, B, B);
        emit(g, "    if (a == b) return true;");
        emit(g, "    if (!a || !b) return false;");
        emit(g, "    return %s;", eq_code(g, t, "a->val", "b->val"));
        emit(g, "}");
    }
    emit(g, "static void %s__set(%s **slot, %s *b) {", B, B, B);
    emit(g, "    %s *old = *slot;", B);
    emit(g, "    *slot = b;");
    emit(g, "    %s__release(old);", B);
    emit(g, "}");
}

static void emit_box_helpers(Gen *g, StructDecl *sd) {
    const char *B = box_name(g, sd), *S = struct_name(g, sd);
    emit(g, "static void %s__drop(void *b) {", B);
    if (sd->is_managed) emit(g, "    %s__release(&((%s *)b)->val);", S, B);
    emit(g, "    msr_free(b);");
    emit(g, "    MSR_LIVE(-1);");
    emit(g, "}");
    emit(g, "static void %s__repr(msr_sb *sb, const void *b) { %s__repr(sb, &((const %s *)b)->val); }", B, S, B);
}

static void emit_impl(Gen *g, StructDecl *sd, IfaceDecl *id) {
    const char *I = ctype(g, id->type), *S = struct_name(g, sd), *B = box_name(g, sd);
    StrBuf vt = {0};
    sb_printf(&vt, "static const %s_vt %s__%s__vt = { %s__drop, %s__repr", I, I, S, B, B);
    for (int k = 0; k < id->methods.len; k++) {
        FnDecl *m = id->methods.items[k];
        FnDecl *have = NULL;
        for (int j = 0; j < sd->methods.len; j++)
            if (sd->methods.items[j]->name == m->name) have = sd->methods.items[j];
        const char *thunk = F("%s__%s__%s", I, S, mangle(g, "", m->name));
        StrBuf call = {0};
        sb_printf(&call, "%s(&((%s *)box)->val", fn_name(g, have), B);
        for (int i = 0; i < m->params.len; i++) sb_printf(&call, ", p%d", i);
        sb_putc(&call, ')');
        if (flagged(have) && have->ret->elem->kind == TY_VOID)
            emit(g, "static %s %s(%s) { %s; return %s; }", ctype(g, m->ret), thunk, iface_params(g, m, true), sb_cstr(&call),
                 flag_to_result(g, m->ret, NULL));
        else if (flagged(have))
            emit(g, "static %s %s(%s) { %s v = %s; return %s; }", ctype(g, m->ret), thunk, iface_params(g, m, true),
                 ctype(g, have->ret->elem), sb_cstr(&call), flag_to_result(g, m->ret, "v"));
        else
            emit(g, "static %s %s(%s) { %s%s; }", ctype(g, m->ret), thunk, iface_params(g, m, true),
                 m->ret->kind == TY_VOID ? "" : "return ", sb_cstr(&call));
        sb_free(&call);
        sb_printf(&vt, ", %s", thunk);
    }
    sb_puts(&vt, " };");
    emit(g, "%s", sb_cstr(&vt));
    sb_free(&vt);
    emit(g, "static %s %s__from_%s(const %s *v) {", I, I, S, S);
    emit(g, "    %s *b = msr_alloc(sizeof(%s));", B, B);
    emit(g, "    b->rc = 1;");
    emit(g, "    b->val = *v;");
    if (sd->is_managed) emit(g, "    %s__retain(&b->val);", S);
    emit(g, "    MSR_LIVE(1);");
    emit(g, "    return (%s){ b, &%s__%s__vt };", I, I, S);
    emit(g, "}");
}

/* Constants are initialized in dependency order. */
static void collect_const_deps(Expr *e, ConstList *out) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref == REF_CONST) vec_push(out, e->as.name.cnst);
        break;
    case EX_UNARY: collect_const_deps(e->as.unary.operand, out); break;
    case EX_BINARY:
        collect_const_deps(e->as.binary.left, out);
        collect_const_deps(e->as.binary.right, out);
        break;
    case EX_COND:
        collect_const_deps(e->as.cond.cond, out);
        collect_const_deps(e->as.cond.then, out);
        collect_const_deps(e->as.cond.els, out);
        break;
    case EX_CALL:
        for (int i = 0; i < e->as.call.args.len; i++) collect_const_deps(e->as.call.args.items[i].value, out);
        break;
    default: break;
    }
}

/* A constant computed at compile time: numbers, bools and txt become C
   initializers (the C compiler can then fold them too); lists are built from
   their finished elements before main. */
static void emit_const_decl(Gen *g, ConstDecl *cd) {
    Type *t = cd->type;
    const char *name = const_name(g, cd);
    Expr *f = cd->folded;
    if (!f || t->kind == TY_LIST) {
        emit(g, "static %s %s;", ctype(g, t), name);
        if (f) note_in(g, cd->mod, cd->line, "const %s computed at compile time: a list of %d items, filled in before main", cd->name, f->as.list.items.len);
        return;
    }
    if (t->kind == TY_TXT) {
        emit(g, "static msr_txt %s = { %s, %d, 0 };", name, c_string(g, f->as.str.bytes, f->as.str.len), f->as.str.len);
        note_in(g, cd->mod, cd->line, "const %s computed at compile time: a text of %d bytes, no allocation", cd->name, f->as.str.len);
        return;
    }
    const char *lit = gen_expr(g, f).code;
    emit(g, "static const %s %s = %s;", ctype(g, t), name, lit);
    Expr *x = f->kind == EX_UNARY ? f->as.unary.operand : f;
    const char *shown = x->kind == EX_INT ? F("%llu", (unsigned long long)x->as.int_lit.value)
                      : x->kind == EX_FLOAT ? F("%.17g", x->as.float_lit.value)
                      : x->as.bool_lit ? "true" : "false";
    note_in(g, cd->mod, cd->line, "const %s computed at compile time: %s%s", cd->name, f->kind == EX_UNARY ? "-" : "", shown);
}

static void emit_const_init(Gen *g, ConstDecl *cd, ConstList *done) {
    for (int i = 0; i < done->len; i++)
        if (done->items[i] == cd) return;
    vec_push(done, cd);
    if (cd->folded && cd->type->kind != TY_LIST) return; /* a literal: initialized where it's declared */
    Expr *value = cd->folded ? cd->folded : cd->value;
    ConstList deps = {0};
    collect_const_deps(value, &deps);
    for (int i = 0; i < deps.len; i++) emit_const_init(g, deps.items[i], done);
    vec_free(&deps);
    int m = stmt_begin(g);
    const char *v = type_is_managed(cd->type) ? gen_owned(g, value) : cast(g, gen_expr(g, value).code, value->type, cd->type);
    emit(g, "%s = %s;", const_name(g, cd), v);
    stmt_end(g, m);
}

static int cmp_note(const void *a, const void *b) {
    const Note *x = a, *y = b;
    if (x->order != y->order) return x->order - y->order;
    if (x->line != y->line) return x->line - y->line;
    return x->seq - y->seq;
}

static void write_report(struct NoteList *nl, const CodegenOptions *opts) {
    StrBuf *r = opts->explain;
    qsort(nl->items.items, (size_t)nl->items.len, sizeof(Note), cmp_note);
    for (int i = 0; i < nl->items.len; i++) sb_printf(r, "%s\n", nl->items.items[i].text);
    sb_printf(r, "\nsummary: %d moved, %d borrowed, %d shared, %d on the stack, %d boxed, %d closures, %d vtable calls, %d loops with regions; integer overflow checks %s\n",
              nl->moves, nl->borrows, nl->shares, nl->stack_txts, nl->boxes, nl->closures, nl->vcalls, nl->regions,
              opts->overflow_checks ? "on (use --release to turn them off)" : "off (--release)");
}

char *codegen_c(Module *m, Arena *arena, const CodegenOptions *opts) {
    StrBuf out = {0};
    Gen G = {0};
    Gen *g = &G;
    struct NoteList notes = {0};
    if (opts->explain) g->notes = &notes;
    g->arena = arena;
    g->mod = m;
    g->opts = opts;
    g->out = &out;
    own_module(m); /* which parameters functions keep (passed owned) */
    tasks_done.len = 0; /* spawn sites and task structs belong to one compilation */
    spawn_sites = 0;
    choose_soa(g, m); /* before any type is emitted: it decides how lists are laid out */

    sb_printf(&out, "/* Generated by the Messer compiler from %s. */\n\n", opts->source_name);
    sb_printf(&out, "#define MSR_OVERFLOW_CHECKS %d\n", opts->overflow_checks ? 1 : 0);
    if (m->uses_threads) sb_puts(&out, "#define MSR_THREADS 1 /* spawn: atomic counts, runtime state per thread */\n");
    for (int i = 0; i < m->fns.len; i++) /* net: the runtime's sockets (left out of other programs, which compile faster) */
        if (m->fns.items[i]->is_extern && m->fns.items[i]->c_name && !strncmp(m->fns.items[i]->c_name, "msr_net_", 8)) {
            sb_puts(&out, "#define MSR_NET 1\n");
            break;
        }
    for (int i = 0; i < m->fns.len; i++) /* compression: DEFLATE in the runtime, compiled only when used */
        if (m->fns.items[i]->is_extern && m->fns.items[i]->c_name && !strncmp(m->fns.items[i]->c_name, "msr_z_", 6)) {
            sb_puts(&out, "#define MSR_ZIP 1\n");
            break;
        }
    for (int i = 0; i < m->fns.len; i++) /* sqlite: SQLite, through its own library */
        if (m->fns.items[i]->is_extern && m->fns.items[i]->c_name && !strncmp(m->fns.items[i]->c_name, "msr_sqlite_", 11)) {
            sb_puts(&out, "#define MSR_SQLITE 1\n");
            break;
        }
    for (int i = 0; i < m->fns.len; i++) /* hash / crypto: mbedTLS, through the TLS library */
        if (m->fns.items[i]->is_extern && m->fns.items[i]->c_name && !strncmp(m->fns.items[i]->c_name, "msr_crypto_", 11)) {
            sb_puts(&out, "#define MSR_CRYPTO 1\n");
            break;
        }
    sb_printf(&out, "#define MSR_SOURCE_FILE %s\n\n", c_string(g, opts->source_name, (int)strlen(opts->source_name)));
    sb_putn(&out, messer_runtime, messer_runtime_len);
    sb_puts(&out, "\n/* ---- program ---- */\n\n");

    /* types: structs and lists are declared first, then defined (a list is a
       pointer, so structs can hold lists of themselves: trees work) */
    for (int i = 0; i < m->structs.len; i++)
        emit(g, "typedef struct %s %s;", struct_name(g, m->structs.items[i]), struct_name(g, m->structs.items[i]));
    for (int i = 0; i < m->enums.len; i++)
        emit(g, "typedef struct %s %s;", enum_name(g, m->enums.items[i]), enum_name(g, m->enums.items[i]));
    TypeList bxs = {0}; /* boxed field types (decision 154): each also read as T? */
    collect_boxes(m, &bxs);
    for (int i = 0; i < bxs.len; i++) option_of(bxs.items[i]);
    for (int i = 0; i < bxs.len; i++) emit(g, "typedef struct %s %s;", bx_name(g, bxs.items[i]), bx_name(g, bxs.items[i]));
    int nlists = list_type_count();
    int nopts = option_type_count();
    int nres = result_type_count();
    int ntup = tuple_type_count();
    for (int i = 0; i < ntup; i++) emit(g, "typedef struct %s %s;", ctype(g, tuple_type_at(i)), ctype(g, tuple_type_at(i)));
    int ndicts = dict_type_count();
    for (int i = 0; i < fn_type_count(); i++) emit(g, "typedef struct %s %s;", ctype(g, fn_type_at(i)), ctype(g, fn_type_at(i)));
    for (int i = 0; i < m->ifaces.len; i++) {
        const char *I = ctype(g, m->ifaces.items[i]->type);
        emit(g, "typedef struct %s_vt %s_vt;", I, I);
        emit(g, "typedef struct { void *box; const %s_vt *vt; } %s;", I, I);
    }
    for (int i = 0; i < ndicts; i++) {
        const char *D = ctype(g, dict_type_at(i));
        emit(g, "typedef struct %s_buf %s_buf;", D, D);
        emit(g, "typedef struct { %s_buf *b; } %s;", D, D);
    }
    for (int i = 0; i < nres; i++) emit(g, "typedef struct %s %s;", ctype(g, result_type_at(i)), ctype(g, result_type_at(i)));
    for (int i = 0; i < nopts; i++)
        emit(g, "typedef struct %s %s;", opt_name(g, option_type_at(i)), opt_name(g, option_type_at(i)));
    for (int i = 0; i < nlists; i++) {
        const char *L = list_name(g, list_type_at(i));
        emit(g, "typedef struct %s_buf %s_buf;", L, L);
        emit(g, "typedef struct { %s_buf *b; } %s;", L, L);
    }
    for (int i = 0; i < fn_type_count(); i++) { /* { fn, env }: after every typedef (parameter and result types may still be incomplete) */
        Type *ft = fn_type_at(i);
        StrBuf ps = {0};
        sb_puts(&ps, "void *");
        for (int k = 0; k < ft->nelems; k++) sb_printf(&ps, ", %s%s", ctype(g, ft->elems[k]), ft->elems[k]->kind == TY_STRUCT ? " *" : "");
        emit(g, "struct %s { %s (*fn)(%s); msr_env *env; };", ctype(g, ft), ctype(g, ft->elem), sb_cstr(&ps));
        sb_free(&ps);
    }
    TypeList done = {0};
    for (int i = 0; i < m->structs.len; i++) emit_type_def(g, m->structs.items[i]->type, &done);
    for (int i = 0; i < m->enums.len; i++) emit_type_def(g, m->enums.items[i]->type, &done);
    for (int i = 0; i < nopts; i++) emit_type_def(g, option_type_at(i), &done);
    for (int i = 0; i < nres; i++) emit_type_def(g, result_type_at(i), &done);
    for (int i = 0; i < ntup; i++) emit_type_def(g, tuple_type_at(i), &done);
    vec_free(&done);
    for (int i = 0; i < bxs.len; i++) emit(g, "struct %s { int64_t rc; %s val; };", bx_name(g, bxs.items[i]), ctype(g, bxs.items[i]));
    for (int i = 0; i < nlists; i++) {
        Type *lt = list_type_at(i);
        if (is_soa(g, lt)) emit_soa_buf(g, lt);
        else emit(g, "struct %s_buf { int64_t rc, len, cap; %s data[]; };", list_name(g, lt), ctype(g, lt->elem));
    }
    for (int i = 0; i < m->ifaces.len; i++) emit_iface_vtable_type(g, m->ifaces.items[i]);
    StructList boxed = {0};
    for (int i = 0; i < iface_impl_count(); i++) {
        StructDecl *sd;
        IfaceDecl *id;
        iface_impl_at(i, &sd, &id);
        bool seen = false;
        for (int k = 0; k < boxed.len; k++) seen |= boxed.items[k] == sd;
        if (seen) continue;
        vec_push(&boxed, sd);
        emit(g, "typedef struct { int64_t rc; %s val; } %s;", struct_name(g, sd), box_name(g, sd));
    }
    for (int i = 0; i < ndicts; i++) {
        Type *dt = dict_type_at(i);
        const char *D = ctype(g, dt);
        emit(g, "typedef struct { %s key; %s val; uint64_t hash; bool alive; } %s_ent;", ctype(g, dt->key), ctype(g, dt->elem), D);
        emit(g, "struct %s_buf { int64_t rc, len, n, first, cap, icap, last, strong; uint64_t *index; %s_ent e[]; };", D, D); /* last: entry of the latest lookup */
    }
    emit(g, "");

    /* prototypes */
    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *sd = m->structs.items[i];
        const char *sn = struct_name(g, sd);
        if (sd->is_managed) {
            emit(g, "static void %s__retain(%s *p);", sn, sn);
            emit(g, "static void %s__release(%s *p);", sn, sn);
        }
        emit(g, "static void %s__repr(msr_sb *sb, const %s *p);", sn, sn);
        if (type_is_comparable(sd->type)) emit(g, "static bool %s__eq(const %s *a, const %s *b);", sn, sn, sn);
        for (int k = 0; k < sd->methods.len; k++) emit(g, "static %s;", fn_signature(g, sd->methods.items[k]));
    }
    for (int i = 0; i < m->enums.len; i++) emit_enum_protos(g, m->enums.items[i]);
    for (int i = 0; i < nopts; i++) emit_option_protos(g, option_type_at(i));
    for (int i = 0; i < bxs.len; i++) emit_bx_helpers(g, bxs.items[i], true);
    for (int i = 0; i < nres; i++) emit_result_helpers(g, result_type_at(i), true);
    for (int i = 0; i < ntup; i++) emit_tuple_helpers(g, tuple_type_at(i), true);
    for (int i = 0; i < nlists; i++) emit_list_protos(g, list_type_at(i));
    for (int i = 0; i < ndicts; i++) emit_dict_protos(g, dict_type_at(i));
    for (int i = 0; i < m->ifaces.len; i++) {
        const char *I = ctype(g, m->ifaces.items[i]->type);
        emit(g, "static void %s__retain(%s *p);", I, I);
        emit(g, "static void %s__release(%s *p);", I, I);
        emit(g, "static void %s__repr(msr_sb *sb, const %s *p);", I, I);
    }
    for (int i = 0; i < m->fns.len; i++)
        if (!m->fns.items[i]->is_generic && !m->fns.items[i]->is_extern) emit(g, "static %s;", fn_signature(g, m->fns.items[i]));
    for (int i = 0; i < m->instances.len; i++) emit(g, "static %s;", fn_signature(g, m->instances.items[i]));
    for (int i = 0; i < m->consts.len; i++) emit_const_decl(g, m->consts.items[i]);

    emit(g, "");

    for (int i = 0; i < m->structs.len; i++) emit_struct_helpers(g, m->structs.items[i]);
    for (int i = 0; i < m->enums.len; i++) emit_enum_helpers(g, m->enums.items[i]);
    for (int i = 0; i < nopts; i++) emit_option_helpers(g, option_type_at(i));
    for (int i = 0; i < bxs.len; i++) emit_bx_helpers(g, bxs.items[i], false);
    vec_free(&bxs);
    for (int i = 0; i < nres; i++) emit_result_helpers(g, result_type_at(i), false);
    for (int i = 0; i < ntup; i++) emit_tuple_helpers(g, tuple_type_at(i), false);
    for (int i = 0; i < nlists; i++) {
        if (is_soa(g, list_type_at(i))) emit_soa_helpers(g, list_type_at(i));
        else emit_list_helpers(g, list_type_at(i));
    }
    for (int i = 0; i < ndicts; i++) emit_dict_helpers(g, dict_type_at(i));
    for (int i = 0; i < m->ifaces.len; i++) emit_iface_helpers(g, m->ifaces.items[i]);
    for (int i = 0; i < boxed.len; i++) emit_box_helpers(g, boxed.items[i]);
    for (int i = 0; i < iface_impl_count(); i++) {
        StructDecl *sd;
        IfaceDecl *id;
        iface_impl_at(i, &sd, &id);
        emit_impl(g, sd, id);
    }
    vec_free(&boxed);
    emit(g, "");

    /* channels of counted values: release one element (what's left when the channel goes away) */
    for (int i = 0; i < chan_type_count(); i++) {
        Type *ct = chan_type_at(i);
        if (!type_is_managed(ct->elem)) continue;
        emit(g, "static void %s__drop(msr_chan *c, void *p) {", type_tag(g, ct));
        emit(g, "    (void)c;");
        g->indent++;
        emit_release(g, ct->elem, F("(*(%s *)p)", ctype(g, ct->elem)));
        g->indent--;
        emit(g, "}");
    }

    /* wrappers so named functions can be used as values */
    for (int i = 0; i < fn_value_count(); i++) {
        FnDecl *fn = fn_value_at(i);
        StrBuf args = {0};
        for (int k = 0; k < fn->params.len; k++) sb_printf(&args, "%s%s", k ? ", " : "", local_name(g, fn->params.items[k].local));
        emit(g, "static %s thunk__%s(%s) {", ctype(g, fn->ret), fn_name(g, fn), closure_params(g, &fn->params, true));
        g->indent++;
        emit(g, "(void)envp;");
        for (int k = 0; k < fn->params.len; k++) { /* a kept parameter (own.c) is passed owned: callers through a value lend it */
            Local *p = fn->params.items[k].local;
            if (p && p->sink) emit_retain(g, p->type, local_name(g, p));
        }
        if (flagged(fn) && fn->ret->elem->kind == TY_VOID) {
            emit(g, "%s(%s);", fn_name(g, fn), sb_cstr(&args));
            emit(g, "return %s;", flag_to_result(g, fn->ret, NULL));
        } else if (flagged(fn)) {
            emit(g, "%s v = %s(%s);", ctype(g, fn->ret->elem), fn_name(g, fn), sb_cstr(&args));
            emit(g, "return %s;", flag_to_result(g, fn->ret, "v"));
        } else
            emit(g, "%s%s(%s);", fn->ret->kind == TY_VOID ? "" : "return ", fn_name(g, fn), sb_cstr(&args));
        g->indent--;
        emit(g, "}");
        sb_free(&args);
    }

    /* functions (lambdas found along the way go first, so they're defined before use) */
    StrBuf fns = {0}, lambdas = {0};
    g->lambdas = &lambdas;
    g->out = &fns;
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len; k++) gen_fn(g, m->structs.items[i]->methods.items[k]);
    for (int i = 0; i < m->fns.len; i++)
        if (!m->fns.items[i]->is_generic && !m->fns.items[i]->is_extern) gen_fn(g, m->fns.items[i]);
    for (int i = 0; i < m->instances.len; i++) gen_fn(g, m->instances.items[i]);
    if (m->main && m->main->is_script) gen_fn(g, m->main);
    g->out = &out;
    sb_putn(&out, sb_cstr(&lambdas), lambdas.len);
    sb_putn(&out, sb_cstr(&fns), fns.len);
    sb_free(&lambdas);
    sb_free(&fns);

    /* constants */
    g->fn = NULL;
    g->tmp = 0;
    emit(g, "static void msr_init_consts(void) {");
    g->indent++;
    ConstList cdone = {0};
    for (int i = 0; i < m->consts.len; i++) emit_const_init(g, m->consts.items[i], &cdone);
    vec_free(&cdone);
    g->indent--;
    emit(g, "}");
    emit(g, "static void msr_fini_consts(void) {");
    g->indent++;
    for (int i = 0; i < m->consts.len; i++) emit_release(g, m->consts.items[i]->type, const_name(g, m->consts.items[i]));
    g->indent--;
    emit(g, "}");
    emit(g, "");

    /* entry point */
    emit(g, "int main(int argc, char **argv) {");
    g->indent++;
    emit(g, "msr_rt_init(argc, argv);");
    emit(g, "msr_init_consts();");
    if (m->tests.len) { /* messer test: the test named by argv[1] */
        for (int i = 0; i < m->tests.len; i++) {
            FnDecl *t = m->tests.items[i];
            emit(g, "%sif (msr_test_is(%s)) {", i ? "} else " : "", c_string(g, t->name, (int)strlen(t->name)));
            g->indent++;
            if (t->ret->kind != TY_RESULT) {
                emit(g, "%s();", fn_name(g, t));
            } else if (flagged(t)) {
                emit(g, "%s();", fn_name(g, t));
                emit(g, "if (MSR_FAILING()) msr_fail_exit(msr_take_err(), 0);");
            } else {
                emit(g, "R_void r = %s();", fn_name(g, t));
                emit(g, "if (!r.ok) msr_fail_exit(r.err, 0);");
            }
            g->indent--;
        }
        emit(g, "} else msr_test_missing();");
        emit(g, "msr_fini_consts();");
        emit(g, "return msr_rt_exit(0);");
    } else if (m->main && m->main->ret && m->main->ret->kind == TY_RESULT) {
        if (flagged(m->main)) {
            emit(g, "%s();", fn_name(g, m->main));
            emit(g, "msr_fini_consts();");
            emit(g, "if (MSR_FAILING()) msr_fail_exit(msr_take_err(), 0);");
        } else {
            emit(g, "R_void r = %s();", fn_name(g, m->main));
            emit(g, "msr_fini_consts();");
            emit(g, "if (!r.ok) msr_fail_exit(r.err, 0);");
        }
        emit(g, "return msr_rt_exit(0);");
    } else if (m->main && m->main->ret && m->main->ret->kind == TY_INT) {
        emit(g, "int code = (int)%s();", fn_name(g, m->main));
        emit(g, "msr_fini_consts();");
        emit(g, "return msr_rt_exit(code);");
    } else {
        if (m->main) emit(g, "%s();", fn_name(g, m->main));
        emit(g, "msr_fini_consts();");
        emit(g, "return msr_rt_exit(0);");
    }
    g->indent--;
    emit(g, "}");

    vec_free(&g->temps);
    vec_free(&g->locals);
    vec_free(&g->scopes);
    vec_free(&g->loops);
    vec_free(&g->nocow);
    vec_free(&g->fast);
    vec_free(&g->soa);
    vec_free(&g->wbs);
    if (g->notes) {
        write_report(g->notes, opts);
        vec_free(&g->notes->items);
    }
    return out.data;
}
