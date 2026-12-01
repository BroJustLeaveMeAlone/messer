/*
 * The checker: resolves names, infers and checks types, and records what the
 * code generator needs (types, call targets, mutability).
 *
 * Passes over the module:
 *   1. register global names (functions, structs, constants)
 *   2. resolve signatures: struct fields, parameters, return types
 *   3. struct layout checks (no struct containing itself) and which structs
 *      hold managed (reference-counted) data
 *   4. constants, then field defaults
 *   5. function and method bodies
 *   6. infer which methods mutate `self`, then check calls on immutable values
 */

#include "check.h"
#include "own.h"
#include "consteval.h"

#include <limits.h>
#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Built-in types                                                      */
/* ------------------------------------------------------------------ */

Type type_error = {TY_ERROR, "<error>", 0, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_void = {TY_VOID, "none", 0, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_bool = {TY_BOOL, "bool", 0, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_txt = {TY_TXT, "txt", 0, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_i8 = {TY_INT, "i8", 8, true, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_i16 = {TY_INT, "i16", 16, true, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_i32 = {TY_INT, "i32", 32, true, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_i64 = {TY_INT, "int", 64, true, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_u8 = {TY_INT, "u8", 8, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_u16 = {TY_INT, "u16", 16, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_u32 = {TY_INT, "u32", 32, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_u64 = {TY_INT, "u64", 64, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_f32 = {TY_FLOAT, "f32", 32, true, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_f64 = {TY_FLOAT, "float", 64, true, NULL, NULL, NULL, NULL, NULL, NULL, 0};
Type type_errval = {TY_ERRVAL, "Error", 0, false, NULL, NULL, NULL, NULL, NULL, NULL, 0};

bool type_is_int(const Type *t) { return t->kind == TY_INT; }
bool type_is_float(const Type *t) { return t->kind == TY_FLOAT; }
bool type_is_numeric(const Type *t) { return t->kind == TY_INT || t->kind == TY_FLOAT; }
static bool tuple_managed(const Type *t);

bool type_is_managed(const Type *t) {
    return t->kind == TY_TXT || t->kind == TY_LIST || (t->kind == TY_STRUCT && t->decl->is_managed) ||
           (t->kind == TY_ENUM && t->enum_decl->is_managed) || (t->kind == TY_OPTIONAL && type_is_managed(t->elem)) ||
           t->kind == TY_RESULT || t->kind == TY_ERRVAL || t->kind == TY_DICT || t->kind == TY_INTERFACE ||
           (t->kind == TY_TUPLE && tuple_managed(t)) || t->kind == TY_FN || t->kind == TY_TASK || t->kind == TY_CHAN;
}

static bool tuple_managed(const Type *t) {
    for (int i = 0; i < t->nelems; i++)
        if (type_is_managed(t->elems[i])) return true;
    return false;
}

static bool fields_comparable(FieldList *fields, int *visit) {
    if (*visit == 3) return true; /* recursion through a list: assume yes */
    int saved = *visit;
    *visit = 3;
    bool ok = true;
    for (int i = 0; i < fields->len && ok; i++) ok = type_is_comparable(fields->items[i].type);
    *visit = saved;
    return ok;
}

bool type_is_comparable(const Type *t) {
    switch (t->kind) {
    case TY_BOOL: case TY_INT: case TY_FLOAT: case TY_TXT: case TY_ERROR: case TY_ERRVAL: case TY_PTR:
        return true;
    case TY_LIST:
    case TY_OPTIONAL:
    case TY_DICT:
        return type_is_comparable(t->elem);
    case TY_TUPLE:
        for (int i = 0; i < t->nelems; i++)
            if (!type_is_comparable(t->elems[i])) return false;
        return true;
    case TY_STRUCT:
        return fields_comparable(&t->decl->fields, &t->decl->visit);
    case TY_ENUM: {
        EnumDecl *ed = t->enum_decl;
        if (ed->visit == 3) return true;
        int saved = ed->visit;
        bool ok = true;
        for (int i = 0; i < ed->variants.len && ok; i++) {
            ed->visit = 3;
            ok = fields_comparable(&ed->variants.items[i].fields, &(int){0});
        }
        ed->visit = saved;
        return ok;
    }
    default:
        return false;
    }
}

bool type_is_orderable(const Type *t) {
    return t->kind == TY_INT || t->kind == TY_FLOAT || t->kind == TY_TXT || t->kind == TY_ERROR;
}

static Vec(Type *) list_types;

Type *list_of(Type *elem) {
    for (int i = 0; i < list_types.len; i++)
        if (list_types.items[i]->elem == elem) return list_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_LIST;
    t->elem = elem;
    size_t n = strlen(elem->name) + 7;
    char *name = xmalloc(n);
    snprintf(name, n, "list[%s]", elem->name);
    t->name = name;
    vec_push(&list_types, t);
    return t;
}

static Vec(Type *) option_types;

Type *option_of(Type *inner) {
    for (int i = 0; i < option_types.len; i++)
        if (option_types.items[i]->elem == inner) return option_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_OPTIONAL;
    t->elem = inner;
    size_t n = strlen(inner->name) + 2;
    char *name = xmalloc(n);
    snprintf(name, n, "%s?", inner->name);
    t->name = name;
    vec_push(&option_types, t);
    return t;
}

typedef struct {
    StructDecl *s;
    IfaceDecl *f;
} IfaceImpl;
static Vec(IfaceImpl) iface_impls;

int iface_impl_count(void) { return iface_impls.len; }
void iface_impl_at(int i, StructDecl **s, IfaceDecl **f) {
    *s = iface_impls.items[i].s;
    *f = iface_impls.items[i].f;
}

static void record_impl(StructDecl *s, IfaceDecl *f) {
    for (int i = 0; i < iface_impls.len; i++)
        if (iface_impls.items[i].s == s && iface_impls.items[i].f == f) return;
    IfaceImpl im = {s, f};
    vec_push(&iface_impls, im);
}

static Vec(Type *) fn_types;
static Vec(FnDecl *) fn_values;

Type *fn_type_of(Type **params, int n, Type *ret) {
    for (int i = 0; i < fn_types.len; i++) {
        Type *t = fn_types.items[i];
        if (t->nelems != n || t->elem != ret) continue;
        bool same = true;
        for (int k = 0; k < n && same; k++) same = t->elems[k] == params[k];
        if (same) return t;
    }
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_FN;
    t->nelems = n;
    t->elems = xmalloc(sizeof(Type *) * (size_t)(n ? n : 1));
    if (n) memcpy(t->elems, params, sizeof(Type *) * (size_t)n);
    t->elem = ret;
    StrBuf sb = {0};
    sb_puts(&sb, "fn(");
    for (int k = 0; k < n; k++) sb_printf(&sb, "%s%s", k ? ", " : "", params[k]->name);
    sb_putc(&sb, ')');
    if (ret->kind != TY_VOID) sb_printf(&sb, " -> %s", ret->name);
    t->name = xstrdup(sb_cstr(&sb));
    sb_free(&sb);
    vec_push(&fn_types, t);
    return t;
}

int fn_type_count(void) { return fn_types.len; }
Type *fn_type_at(int i) { return fn_types.items[i]; }
int fn_value_count(void) { return fn_values.len; }
FnDecl *fn_value_at(int i) { return fn_values.items[i]; }

static Vec(Type *) tuple_types;

Type *tuple_of(Type **elems, int n) {
    for (int i = 0; i < tuple_types.len; i++) {
        Type *t = tuple_types.items[i];
        if (t->nelems != n) continue;
        bool same = true;
        for (int k = 0; k < n && same; k++) same = t->elems[k] == elems[k];
        if (same) return t;
    }
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_TUPLE;
    t->nelems = n;
    t->elems = xmalloc(sizeof(Type *) * (size_t)n);
    memcpy(t->elems, elems, sizeof(Type *) * (size_t)n);
    StrBuf sb = {0};
    sb_putc(&sb, '(');
    for (int k = 0; k < n; k++) sb_printf(&sb, "%s%s", k ? ", " : "", elems[k]->name);
    sb_putc(&sb, ')');
    t->name = xstrdup(sb_cstr(&sb));
    sb_free(&sb);
    vec_push(&tuple_types, t);
    return t;
}

int tuple_type_count(void) { return tuple_types.len; }
Type *tuple_type_at(int i) { return tuple_types.items[i]; }

static Type *tuple2(Type *a, Type *b) {
    Type *e[2] = {a, b};
    return tuple_of(e, 2);
}

static Vec(Type *) dict_types;

bool type_is_hashable(const Type *t) {
    return t->kind == TY_INT || t->kind == TY_TXT || t->kind == TY_BOOL || t->kind == TY_ERROR;
}

Type *dict_of(Type *key, Type *val) {
    for (int i = 0; i < dict_types.len; i++)
        if (dict_types.items[i]->key == key && dict_types.items[i]->elem == val) return dict_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_DICT;
    t->key = key;
    t->elem = val;
    size_t n = strlen(key->name) + strlen(val->name) + 9;
    char *name = xmalloc(n);
    snprintf(name, n, "dict[%s, %s]", key->name, val->name);
    t->name = name;
    vec_push(&dict_types, t);
    return t;
}

int dict_type_count(void) { return dict_types.len; }
Type *dict_type_at(int i) { return dict_types.items[i]; }

static Vec(Type *) result_types;

Type *result_of(Type *inner) {
    for (int i = 0; i < result_types.len; i++)
        if (result_types.items[i]->elem == inner) return result_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_RESULT;
    t->elem = inner;
    const char *in = inner->kind == TY_VOID ? "" : inner->name;
    size_t n = strlen(in) + 2;
    char *name = xmalloc(n);
    snprintf(name, n, "%s!", in);
    t->name = name;
    vec_push(&result_types, t);
    return t;
}

static Vec(Type *) ptr_types;

Type *ptr_of(Type *elem) {
    for (int i = 0; i < ptr_types.len; i++)
        if (ptr_types.items[i]->elem == elem) return ptr_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_PTR;
    t->elem = elem;
    size_t n = strlen(elem->name) + 6;
    char *name = xmalloc(n);
    snprintf(name, n, "ptr[%s]", elem->name);
    t->name = name;
    vec_push(&ptr_types, t);
    return t;
}

static Vec(Type *) task_types;
static Module *c_module; /* the program being checked (spawn marks it as using threads) */

Type *task_of(Type *result) {
    for (int i = 0; i < task_types.len; i++)
        if (task_types.items[i]->elem == result) return task_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_TASK;
    t->elem = result;
    const char *in = result->kind == TY_VOID ? "" : result->name;
    size_t n = strlen(in) + 7;
    char *name = xmalloc(n);
    snprintf(name, n, "task[%s]", in);
    t->name = name;
    vec_push(&task_types, t);
    return t;
}
int task_type_count(void) { return task_types.len; }

static Vec(Type *) chan_types;
Type *chan_of(Type *elem) {
    for (int i = 0; i < chan_types.len; i++)
        if (chan_types.items[i]->elem == elem) return chan_types.items[i];
    Type *t = xmalloc(sizeof(Type));
    memset(t, 0, sizeof *t);
    t->kind = TY_CHAN;
    t->elem = elem;
    size_t n = strlen(elem->name) + 10;
    char *name = xmalloc(n);
    snprintf(name, n, "channel[%s]", elem->name);
    t->name = name;
    vec_push(&chan_types, t);
    return t;
}
int chan_type_count(void) { return chan_types.len; }
Type *chan_type_at(int i) { return chan_types.items[i]; }
Type *task_type_at(int i) { return task_types.items[i]; }

/* A raw pointer inside a list, dict, optional, result, tuple or function
   type: never allowed (pointers stay in plain variables inside unsafe). */
static bool ptr_nested(const Type *t) {
    switch (t->kind) {
    case TY_LIST: case TY_OPTIONAL: case TY_RESULT:
        return t->elem->kind == TY_PTR || ptr_nested(t->elem);
    case TY_DICT:
        return t->key->kind == TY_PTR || t->elem->kind == TY_PTR || ptr_nested(t->key) || ptr_nested(t->elem);
    case TY_TUPLE:
    case TY_FN:
        for (int i = 0; i < t->nelems; i++)
            if (t->elems[i]->kind == TY_PTR || ptr_nested(t->elems[i])) return true;
        return t->kind == TY_FN && t->elem && (t->elem->kind == TY_PTR || ptr_nested(t->elem));
    default:
        return false;
    }
}

int ptr_type_count(void) { return ptr_types.len; }
Type *ptr_type_at(int i) { return ptr_types.items[i]; }

int result_type_count(void) { return result_types.len; }
Type *result_type_at(int i) { return result_types.items[i]; }

int option_type_count(void) { return option_types.len; }
Type *option_type_at(int i) { return option_types.items[i]; }

int list_type_count(void) { return list_types.len; }
Type *list_type_at(int i) { return list_types.items[i]; }

static const struct {
    const char *name;
    Type *type;
} type_names[] = {
    {"int", &type_i64}, {"float", &type_f64}, {"bool", &type_bool}, {"txt", &type_txt},
    {"i8", &type_i8},   {"i16", &type_i16},   {"i32", &type_i32},   {"i64", &type_i64},
    {"u8", &type_u8},   {"u16", &type_u16},   {"u32", &type_u32},   {"u64", &type_u64},
    {"f32", &type_f32}, {"f64", &type_f64}, {"Error", &type_errval},
};

static const struct {
    const char *name;
    Builtin builtin;
} builtin_fns[] = {
    {"print", BI_PRINT}, {"len", BI_LEN},       {"abs", BI_ABS},     {"min", BI_MIN},
    {"max", BI_MAX},     {"assert", BI_ASSERT}, {"input", BI_INPUT}, {"sum", BI_SUM},
    {"enumerate", BI_ENUMERATE}, {"zip", BI_ZIP}, {"free", BI_FREE}, {"ord", BI_ORD}, {"chr", BI_CHR},
};

static const struct {
    const char *name;
    Builtin builtin;
    bool mutating;
} list_methods[] = {
    {"append", BI_APPEND, true},   {"pop", BI_POP, true},         {"insert", BI_INSERT, true},
    {"clear", BI_CLEAR, true},     {"reverse", BI_REVERSE, true}, {"sort", BI_SORT, true},
    {"contains", BI_CONTAINS, false},
    {"map", BI_MAP, false},       {"filter", BI_FILTER, false}, {"any", BI_ANY, false},
    {"all", BI_ALL, false},
};

static const struct {
    const char *name;
    Builtin builtin;
    bool mutating;
} dict_methods[] = {
    {"get", BI_GET, false},       {"keys", BI_KEYS, false},   {"values", BI_VALUES, false},
    {"remove", BI_REMOVE, true},  {"clear", BI_CLEAR, true},  {"contains", BI_CONTAINS, false},
    {"items", BI_ITEMS, false},
};

static const struct {
    const char *name;
    Builtin builtin;
} txt_methods[] = {
    {"upper", BI_UPPER},       {"lower", BI_LOWER},           {"trim", BI_TRIM},
    {"contains", BI_CONTAINS}, {"starts_with", BI_STARTS_WITH}, {"ends_with", BI_ENDS_WITH},
    {"replace", BI_REPLACE},   {"repeat", BI_REPEAT},
};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ------------------------------------------------------------------ */
/* Format specs                                                        */
/* ------------------------------------------------------------------ */

bool parse_format_spec(const char *s, FormatSpec *out) {
    out->align = 0;
    out->zero = false;
    out->width = 0;
    out->precision = -1;
    if (*s == '<' || *s == '>' || *s == '^') out->align = *s++;
    if (*s == '0') {
        out->zero = true;
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        out->width = out->width * 10 + (*s++ - '0');
        if (out->width > 1000) return false;
    }
    if (*s == '.') {
        s++;
        if (!(*s >= '0' && *s <= '9')) return false;
        out->precision = 0;
        while (*s >= '0' && *s <= '9') {
            out->precision = out->precision * 10 + (*s++ - '0');
            if (out->precision > 100) return false;
        }
    }
    if ((*s == 'f' || *s == 'd') && s[1] == '\0') s++; /* {x:.2f} / {n:5d}: Python's type letters, nothing to add here */
    return *s == '\0';
}

/* ------------------------------------------------------------------ */
/* Checker state                                                       */
/* ------------------------------------------------------------------ */

typedef enum {
    MUT_YES,       /* a var, a var param, or self */
    MUT_IMMUTABLE, /* declared without var */
    MUT_PARAM,     /* a read-only parameter */
    MUT_LOOPVAR,
    MUT_CONST,
    MUT_RVALUE,    /* a temporary value (call result, literal...) */
    MUT_NARROWED,  /* p inside `if p:` */
    MUT_CAPTURED,  /* an outside variable, inside a lambda */
    MUT_BOXED,     /* through a boxed field (decision 154): only p.left = v replaces it */
} Mutability;

typedef struct {
    Expr *call;
    FnDecl *method;
    Mutability recv;
    const char *recv_name;
    ModuleInfo *mod;
    bool arena_outer; /* the receiver holds memory from outside a with-arena block */
    Vec(Stmt *) spoil; /* loops that lose their region if the method turns out to change the receiver */
} Deferred;

/* A loop whose body might get its own region per iteration: it qualifies
   while nothing inside stores region memory somewhere outside the body. */
typedef struct {
    int base; /* locals.len when the body starts */
    Stmt *loop;
    bool ok;
} RegionCand;

typedef Vec(RegionCand) RegionList;

typedef struct {
    StructDecl *s;
    IfaceDecl *f;
    int line, col;
    ModuleInfo *mod;
} ConvSite;

typedef Vec(Local *) LocalList;

/* While checking a lambda: locals below `base` belong to the code around it. */
typedef struct LambdaCtx {
    int base;
    Expr *e;
    FnDecl *outer_fn;
    struct LambdaCtx *outer;
} LambdaCtx;
typedef Vec(int) IntList;

typedef struct {
    Arena *arena;
    Diags *diags;
    Module *mod;
    FnDecl *fn;           /* function being checked; NULL for constants and field defaults */
    bool in_const;        /* checking a constant's value: compile-time only */
    LocalList locals;     /* visible locals, innermost last */
    IntList scopes;       /* index into locals where each open block starts */
    LocalList loopvars;
    int loop_depth;
    Vec(Deferred) deferred;
    Expr *allow_result_for; /* the call whose T! result is being handled (try / except) */
    Vec(ConvSite) conversions;
    ModuleInfo *cur_mod; /* the file whose code is being checked */
    int in_defer;        /* inside a defer block: no jumps out */
    struct LambdaCtx *lambda; /* the lambda being checked (innermost) */
    IntList arenas;           /* locals.len where each open `with arena` block starts */
    int unsafe_depth;         /* inside unsafe: blocks */
    RegionList regions;       /* loops being checked that may get a region per iteration */
    Vec(Stmt *) chan_spoil;   /* loops around calls that might reach a channel unseen (region_chan_call) */
    bool boxed_store;         /* the next mutability() is for p.f = v, which may replace a boxed field */
    const char *n_self, *n_step, *n_main;
    StructDecl *tbind;        /* an instance of a generic struct being checked: its type parameters' types */
    FnDecl *fbind;            /* an instance of fn f[T](...) being checked: what T stands for */
    Vec(StructDecl *) insts;  /* instances of generic structs made so far (Heap[int]) */
    int phase;                /* the checker pass running (2 signatures .. 5 bodies) */
    Type *call_expected;      /* the type expected of the call check_call is looking at (Box() from Box[int]) */
} Checker;

#define err(c, line, col, ...) diag_error((c)->diags, (line), (col), __VA_ARGS__)

/* Switch to checking code in module m (errors are then reported in its file). */
static void enter_module(Checker *c, ModuleInfo *m) {
    if (!m) return;
    c->cur_mod = m;
    c->diags->src = m->src;
}

static Type *check_expr(Checker *c, Expr *e, Type *expected);
static Type *check_lambda(Checker *c, Expr *e, Type **want_params, int want_n, Type *want_ret);
static void check_block(Checker *c, Block *b);
static void check_const(Checker *c, ConstDecl *cd);

/* ------------------------------------------------------------------ */
/* Names                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    RefKind ref;
    Local *local;
    FnDecl *fn;
    StructDecl *strukt;
    ConstDecl *cnst;
    int field;
    Builtin builtin;
    Type *conv;
    ModuleInfo *module; /* REF_MODULE */
} Resolved;

static Local *find_local(Checker *c, const char *name) {
    for (int i = c->locals.len - 1; i >= 0; i--)
        if (c->locals.items[i]->name == name) return c->locals.items[i];
    return NULL;
}

static int find_field(StructDecl *sd, const char *name) {
    for (int i = 0; i < sd->fields.len; i++)
        if (sd->fields.items[i].name == name) return i;
    return -1;
}

static FnDecl *find_method(StructDecl *sd, const char *name) {
    for (int i = 0; i < sd->methods.len; i++)
        if (sd->methods.items[i]->name == name) return sd->methods.items[i];
    return NULL;
}

/* Top-level declarations by (module, name), in a hash table: looked up for
   every name a program uses, so a scan of all of them each time made
   checking grow with the square of the program. Rebuilt when declarations
   were added since (generic instances, while checking). The first of each
   name wins, in lookup_decl_scan's order. */
typedef struct {
    ModuleInfo *mod;
    const char *name;
    Resolved r;
    EnumDecl *ed;  /* an enum or interface: its type is read when looked up (it may be made later) */
    IfaceDecl *id;
} DeclSlot;
static DeclSlot *decl_tab;
static size_t decl_cap;
static int decl_built_for; /* the declaration count the table was built for (-1: none) */
static Module *decl_mod;

static size_t decl_hash(ModuleInfo *mi, const char *name) {
    uint64_t h = ((uint64_t)(uintptr_t)mi * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)(uintptr_t)name * 0xC2B2AE3D27D4EB4Full);
    return (size_t)(h ^ (h >> 29));
}
static void decl_put(ModuleInfo *mi, const char *name, Resolved r, EnumDecl *ed, IfaceDecl *id) {
    size_t i = decl_hash(mi, name) & (decl_cap - 1);
    while (decl_tab[i].name) {
        if (decl_tab[i].mod == mi && decl_tab[i].name == name) return; /* an earlier one wins */
        i = (i + 1) & (decl_cap - 1);
    }
    decl_tab[i].mod = mi;
    decl_tab[i].name = name;
    decl_tab[i].r = r;
    decl_tab[i].ed = ed;
    decl_tab[i].id = id;
}
static int decl_count(Module *m) { return m->consts.len + m->fns.len + m->structs.len + m->enums.len + m->ifaces.len; }
static void decl_build(Module *m) {
    int n = decl_count(m);
    size_t cap = 64;
    while (cap < (size_t)n * 2 + 16) cap *= 2;
    free(decl_tab);
    decl_tab = calloc(cap, sizeof *decl_tab);
    if (!decl_tab) {
        fprintf(stderr, "messer: out of memory\n");
        exit(1);
    }
    decl_cap = cap;
    for (int i = 0; i < m->consts.len; i++) decl_put(m->consts.items[i]->mod, m->consts.items[i]->name, (Resolved){.ref = REF_CONST, .cnst = m->consts.items[i]}, NULL, NULL);
    for (int i = 0; i < m->fns.len; i++) decl_put(m->fns.items[i]->mod, m->fns.items[i]->name, (Resolved){.ref = REF_FN, .fn = m->fns.items[i]}, NULL, NULL);
    for (int i = 0; i < m->structs.len; i++) decl_put(m->structs.items[i]->mod, m->structs.items[i]->name, (Resolved){.ref = REF_STRUCT, .strukt = m->structs.items[i]}, NULL, NULL);
    for (int i = 0; i < m->enums.len; i++) decl_put(m->enums.items[i]->mod, m->enums.items[i]->name, (Resolved){.ref = REF_ENUM}, m->enums.items[i], NULL);
    for (int i = 0; i < m->ifaces.len; i++) decl_put(m->ifaces.items[i]->mod, m->ifaces.items[i]->name, (Resolved){.ref = REF_TYPE}, NULL, m->ifaces.items[i]);
    decl_built_for = n;
    decl_mod = m;
}

/* A top-level declaration named name in module mi. */
static Resolved lookup_decl(Checker *c, ModuleInfo *mi, const char *name) {
    Module *m = c->mod;
    if (decl_mod != m || decl_built_for != decl_count(m)) decl_build(m);
    for (size_t i = decl_hash(mi, name) & (decl_cap - 1); decl_tab[i].name; i = (i + 1) & (decl_cap - 1))
        if (decl_tab[i].mod == mi && decl_tab[i].name == name) {
            Resolved r = decl_tab[i].r;
            if (decl_tab[i].ed) r.conv = decl_tab[i].ed->type;
            if (decl_tab[i].id) r.conv = decl_tab[i].id->type;
            return r;
        }
    return (Resolved){0};
}

static bool is_private(const char *name) { return name[0] == '_' && name[1] != '\0'; }

/* geometry.area: a public declaration of an imported module. */
static Resolved lookup_member(Checker *c, ModuleInfo *mi, const char *name, int line, int col) {
    Resolved r = lookup_decl(c, mi, name);
    if (r.ref != REF_NONE && is_private(name) && mi != c->cur_mod) /* reported; keep going with it */
        err(c, line, col, "'%s' is private to module %s (names starting with _ aren't exported)", name, mi->name);
    return r;
}

/* The built-in functions' and type names' interned names, made once (they
   were interned again for every name looked up). */
static const char *builtin_interned[COUNT(builtin_fns)], *type_interned[COUNT(type_names)];
static void intern_builtin_names(void) {
    if (builtin_interned[0]) return;
    for (int i = 0; i < COUNT(builtin_fns); i++) builtin_interned[i] = intern_cstr(builtin_fns[i].name);
    for (int i = 0; i < COUNT(type_names); i++) type_interned[i] = intern_cstr(type_names[i].name);
}
static int builtin_index(const char *name) {
    intern_builtin_names();
    for (int i = 0; i < COUNT(builtin_fns); i++)
        if (builtin_interned[i] == name) return i;
    return -1;
}
static int type_name_index(const char *name) {
    intern_builtin_names();
    for (int i = 0; i < COUNT(type_names); i++)
        if (type_interned[i] == name) return i;
    return -1;
}

static Resolved resolve_global(Checker *c, const char *name) {
    Resolved r = lookup_decl(c, c->cur_mod, name);
    if (r.ref != REF_NONE) return r;
    ModuleInfo *mi = c->cur_mod;
    for (int i = 0; mi && i < mi->imports.len; i++) {
        ImportDecl *im = &mi->imports.items[i];
        if (!im->target) continue;
        if (im->is_from) {
            if (im->star && !is_private(name)) {
                r = lookup_decl(c, im->target, name);
                if (r.ref != REF_NONE) return r;
            }
            for (int k = 0; k < im->names.len; k++)
                if (im->locals.items[k] == name && !is_private(im->names.items[k])) {
                    r = lookup_decl(c, im->target, im->names.items[k]);
                    if (r.ref != REF_NONE) return r;
                }
        } else if (im->alias == name) {
            r.ref = REF_MODULE;
            r.module = im->target;
            return r;
        }
    }
    int k = builtin_index(name);
    if (k >= 0) {
        r.ref = REF_BUILTIN;
        r.builtin = builtin_fns[k].builtin;
        return r;
    }
    k = type_name_index(name);
    if (k >= 0) {
        r.ref = REF_TYPE;
        r.conv = type_names[k].type;
        return r;
    }
    return r;
}

/* A lambda that uses an outside variable keeps a copy of it (so does every
   lambda between it and where the variable lives). */
static void note_capture(Checker *c, Local *l) {
    int idx = -1;
    for (int i = c->locals.len - 1; i >= 0 && idx < 0; i--)
        if (c->locals.items[i] == l) idx = i;
    for (LambdaCtx *lc = c->lambda; lc && idx < lc->base; lc = lc->outer) {
        bool have = false;
        for (int k = 0; k < lc->e->as.lambda.captures.len; k++) have |= lc->e->as.lambda.captures.items[k] == l;
        if (!have) vec_push(&lc->e->as.lambda.captures, l);
    }
}

static bool is_captured(Checker *c, Local *l) {
    if (!c->lambda) return false;
    for (int i = c->lambda->base; i < c->locals.len; i++)
        if (c->locals.items[i] == l) return false;
    return true;
}

static Resolved resolve(Checker *c, const char *name) {
    Resolved r = {0};
    {
        Local *l = find_local(c, name); /* inside a constant only its own (comprehension) variables exist */
        if (l) {
            if (c->lambda) note_capture(c, l);
            r.ref = REF_LOCAL;
            r.local = l;
            return r;
        }
        if (c->fn && c->fn->owner) {
            StructDecl *sd = c->fn->owner;
            if (name == c->n_self) {
                r.ref = REF_SELF;
                r.strukt = sd;
                return r;
            }
            int f = find_field(sd, name);
            if (f >= 0) {
                r.ref = REF_FIELD;
                r.strukt = sd;
                r.field = f;
                return r;
            }
            FnDecl *m = find_method(sd, name);
            if (m) {
                r.ref = REF_METHOD;
                r.fn = m;
                r.strukt = sd;
                return r;
            }
        }
    }
    return resolve_global(c, name);
}

/* Resolve a name expression, honoring a module qualifier (geometry.area). */
static Resolved resolve_ref(Checker *c, Expr *e) {
    if (e->as.name.module) return lookup_member(c, e->as.name.module, e->as.name.name, e->line, e->col);
    return resolve(c, e->as.name.name);
}

/* geometry.area (a field access on a module name) becomes the name rea
   looked up in geometry. Rewrites e in place; returns true if it did. */
static bool qualify(Checker *c, Expr *e) {
    if (e->kind != EX_FIELD) return false;
    Expr *obj = e->as.field.object;
    if (obj->kind != EX_NAME || obj->as.name.module) return false;
    Resolved r = resolve(c, obj->as.name.name);
    if (r.ref != REF_MODULE) return false;
    const char *member = e->as.field.name;
    memset(&e->as, 0, sizeof e->as);
    e->kind = EX_NAME;
    e->as.name.name = member;
    e->as.name.module = r.module;
    return true;
}

static void store_resolved(Expr *e, Resolved r) {
    e->as.name.ref = r.ref;
    e->as.name.local = r.local;
    e->as.name.fn = r.fn;
    e->as.name.strukt = r.strukt;
    e->as.name.cnst = r.cnst;
    e->as.name.field = r.field;
    e->as.name.builtin = r.builtin;
    e->as.name.conv = r.conv;
}

static Local *new_local(Checker *c, const char *name, Type *type, bool is_var, int line, int col) {
    Local *l = arena_new(c->arena, Local);
    l->name = name;
    l->type = type;
    l->is_var = is_var;
    l->line = line;
    l->col = col;
    l->id = c->fn ? c->fn->local_count++ : 0;
    vec_push(&c->locals, l);
    return l;
}

static void push_scope(Checker *c) { vec_push(&c->scopes, c->locals.len); }
static void pop_scope(Checker *c) { c->locals.len = c->scopes.items[--c->scopes.len]; }

/* Can a new variable called `name` be declared here? Reports why not. */
static bool can_declare(Checker *c, const char *name, int line, int col) {
    Local *l = find_local(c, name);
    if (l) {
        err(c, line, col, "'%s' is already declared", name);
        diag_note(c->diags, l->line, l->col, "'%s' was declared here", name);
        return false;
    }
    if (c->fn && c->fn->owner && find_field(c->fn->owner, name) >= 0) {
        err(c, line, col, "'%s' is a field of %s; pick another name for the variable", name,
            c->fn->owner->name);
        return false;
    }
    Resolved g = resolve_global(c, name);
    /* a local may shadow a built-in function (sum, max, input...), like in Python */
    if (g.ref == REF_FN || g.ref == REF_STRUCT || g.ref == REF_TYPE || g.ref == REF_CONST || g.ref == REF_ENUM) {
        const char *what = g.ref == REF_FN ? "a function" : g.ref == REF_STRUCT ? "a struct"
                         : g.ref == REF_CONST ? "a constant" : g.ref == REF_TYPE ? "a type" : "a built-in function";
        err(c, line, col, "'%s' is already %s; pick another name for the variable", name, what);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

static Type *resolve_type(Checker *c, TypeExpr *te);
static Type *generic_use(Checker *c, TypeExpr *te, Type *t);
static StructDecl *instantiate_struct(Checker *c, StructDecl *g, Type **types);

/* A struct, enum or interface named 
ame declared in module m. */
static Type *lookup_type(Checker *c, ModuleInfo *m, const char *name) {
    Module *mod = c->mod;
    for (int i = 0; i < mod->structs.len; i++)
        if (mod->structs.items[i]->mod == m && mod->structs.items[i]->name == name && !mod->structs.items[i]->generic_of)
            return mod->structs.items[i]->type;
    for (int i = 0; i < mod->enums.len; i++)
        if (mod->enums.items[i]->mod == m && mod->enums.items[i]->name == name) return mod->enums.items[i]->type;
    for (int i = 0; i < mod->ifaces.len; i++)
        if (mod->ifaces.items[i]->mod == m && mod->ifaces.items[i]->name == name) return mod->ifaces.items[i]->type;
    return NULL;
}

/* A type for a value that's stored (variable, field, parameter, element). */
static Type *resolve_value_type(Checker *c, TypeExpr *te) {
    Type *t = resolve_type(c, te);
    if (t->kind == TY_RESULT) {
        err(c, te->line, te->col, "%s is only for return types; store the value after handling the error", t->name);
        return &type_error;
    }
    return t;
}

static Type *resolve_type(Checker *c, TypeExpr *te) {
    if (!te) return &type_error;
    switch (te->kind) {
    case TE_OPTIONAL: {
        Type *inner = resolve_type(c, te->inner);
        if (inner->kind == TY_ERROR) return inner;
        if (inner->kind == TY_OPTIONAL) {
            err(c, te->line, te->col, "%s? isn't allowed: a value is either there or not", inner->name);
            return &type_error;
        }
        return option_of(inner);
    }
    case TE_RESULT: {
        if (!te->inner) return result_of(&type_void); /* -> ! */
        Type *inner = resolve_type(c, te->inner);
        if (inner->kind == TY_ERROR) return inner;
        if (inner->kind == TY_RESULT) {
            err(c, te->line, te->col, "%s! isn't allowed", inner->name);
            return &type_error;
        }
        return result_of(inner);
    }
    case TE_REF:
        err(c, te->line, te->col, "there are no &T types: parameters are already borrowed (no copy), so write the plain type");
        return &type_error;
    case TE_FN: {
        Type *ps[64];
        int n = te->args.len < 64 ? te->args.len : 64;
        for (int i = 0; i < n; i++) {
            ps[i] = resolve_value_type(c, te->args.items[i]);
            if (ps[i]->kind == TY_ERROR) return &type_error;
        }
        Type *r = te->inner ? resolve_type(c, te->inner) : &type_void;
        if (r->kind == TY_ERROR) return r;
        return fn_type_of(ps, n, r);
    }
    case TE_TUPLE: {
        Type *elems[64];
        int n = te->args.len < 64 ? te->args.len : 64;
        for (int i = 0; i < n; i++) {
            elems[i] = resolve_value_type(c, te->args.items[i]);
            if (elems[i]->kind == TY_ERROR) return &type_error;
        }
        return tuple_of(elems, n);
    }
    case TE_NAME:
        break;
    }
    if (te->resolved) return te->resolved;
    if (c->fbind && !te->qualifier && !te->args.len) /* T inside decode[Player]: Player */
        for (int i = 0; i < c->fbind->generic_of->type_params.len; i++)
            if (c->fbind->generic_of->type_params.items[i] == te->name) return c->fbind->tbindings[i];
    if (c->tbind && !te->qualifier && !te->args.len) /* T inside Heap[int]: int */
        for (int i = 0; i < c->tbind->generic_of->type_params.len; i++)
            if (c->tbind->generic_of->type_params.items[i] == te->name) return c->tbind->bindings[i];
    if (te->name == intern_cstr("list")) {
        if (te->args.len != 1) {
            err(c, te->line, te->col, "list needs one element type, e.g. list[int]");
            return &type_error;
        }
        Type *elem = resolve_value_type(c, te->args.items[0]);
        if (elem->kind == TY_ERROR) return &type_error;
        return list_of(elem);
    }
    if (te->name == intern_cstr("channel")) { /* channel[T]: values of T, sent between threads */
        if (te->args.len != 1) {
            err(c, te->line, te->col, "channel needs one element type, e.g. channel[int]");
            return &type_error;
        }
        Type *elem = resolve_value_type(c, te->args.items[0]);
        if (elem->kind == TY_ERROR) return &type_error;
        return chan_of(elem);
    }
    if (te->name == intern_cstr("task")) { /* task[R]: R may be R! (the function can fail) */
        if (te->args.len != 1) {
            err(c, te->line, te->col, "task needs the result type, e.g. task[int] (a task with no result has its type worked out from spawn)");
            return &type_error;
        }
        Type *r = resolve_type(c, te->args.items[0]);
        if (r->kind == TY_ERROR) return &type_error;
        return task_of(r);
    }
    if (te->name == intern_cstr("ptr")) {
        if (te->args.len != 1) {
            err(c, te->line, te->col, "ptr needs one element type, e.g. ptr[u8]");
            return &type_error;
        }
        Type *elem = resolve_value_type(c, te->args.items[0]);
        if (elem->kind == TY_ERROR) return &type_error;
        if (type_is_managed(elem) || elem->kind == TY_PTR) {
            err(c, te->args.items[0]->line, te->args.items[0]->col,
                "ptr[%s] isn't allowed: raw memory holds numbers, bools and structs of them (not reference-counted values)", elem->name);
            return &type_error;
        }
        return ptr_of(elem);
    }
    if (te->name == intern_cstr("dict")) {
        if (te->args.len != 2) {
            err(c, te->line, te->col, "dict needs a key and a value type, e.g. dict[txt, int]");
            return &type_error;
        }
        Type *k = resolve_value_type(c, te->args.items[0]);
        Type *v = resolve_value_type(c, te->args.items[1]);
        if (k->kind == TY_ERROR || v->kind == TY_ERROR) return &type_error;
        if (!type_is_hashable(k)) {
            err(c, te->args.items[0]->line, te->args.items[0]->col, "dict keys must be integers, txt or bool, not %s", k->name);
            return &type_error;
        }
        return dict_of(k, v);
    }
    if (te->qualifier) { /* geometry.Circle */
        Resolved q = resolve_global(c, te->qualifier);
        if (q.ref != REF_MODULE) {
            err(c, te->line, te->col, "unknown module '%s' in %s.%s (import it first)", te->qualifier, te->qualifier, te->name);
            return &type_error;
        }
        Type *t = lookup_type(c, q.module, te->name);
        if (!t) {
            err(c, te->line, te->col, "module %s has no type '%s'", q.module->name, te->name);
            return &type_error;
        }
        if (is_private(te->name))
            err(c, te->line, te->col, "'%s' is private to module %s (names starting with _ aren't exported)", te->name,
                q.module->name);
        return generic_use(c, te, t);
    }
    for (int i = 0; i < COUNT(type_names); i++)
        if (intern_cstr(type_names[i].name) == te->name) return generic_use(c, te, type_names[i].type);
    {
        Type *t = lookup_type(c, c->cur_mod, te->name);
        if (t) return generic_use(c, te, t);
        ModuleInfo *mi = c->cur_mod;
        for (int i = 0; mi && i < mi->imports.len; i++) { /* from geometry import Circle */
            ImportDecl *im = &mi->imports.items[i];
            if (!im->is_from || !im->target) continue;
            if (im->star && !is_private(te->name) && (t = lookup_type(c, im->target, te->name)))
                return generic_use(c, te, t);
            for (int k = 0; k < im->names.len; k++)
                if (im->locals.items[k] == te->name && !is_private(im->names.items[k]) &&
                    (t = lookup_type(c, im->target, im->names.items[k])))
                    return generic_use(c, te, t);
        }
    }
    if (te->name == intern_cstr("str") || te->name == intern_cstr("string")) {
        err(c, te->line, te->col, "unknown type '%s'; Messer's text type is 'txt'", te->name);
        return &type_error;
    }
    if (te->name != intern_cstr("?")) err(c, te->line, te->col, "unknown type '%s'", te->name);
    return &type_error;
}

static bool is_error(const Type *t) { return t->kind == TY_ERROR; }

/* Implicit, lossless conversion: small int -> bigger int, int -> float, f32 -> f64. */
static bool widens(const Type *from, const Type *to) {
    if (from == to) return true;
    if (to->kind == TY_OPTIONAL) return from == to->elem || widens(from, to->elem); /* 5 -> int? */
    if (to->kind == TY_RESULT) return from == to->elem || widens(from, to->elem);   /* return 5 from int! */
    if (from->kind == TY_INT && to->kind == TY_INT) {
        if (from->is_signed == to->is_signed) return to->bits > from->bits;
        return !from->is_signed && to->is_signed && to->bits > from->bits;
    }
    if (from->kind == TY_INT && to->kind == TY_FLOAT) return true;
    if (from->kind == TY_FLOAT && to->kind == TY_FLOAT) return to->bits > from->bits;
    return false;
}

/* Is this a numeric literal (or arithmetic on literals) whose type can still adapt? */
static bool is_untyped(const Expr *e) {
    switch (e->kind) {
    case EX_INT:
    case EX_FLOAT:
        return true;
    case EX_UNARY:
        return (e->as.unary.op == TOK_MINUS || e->as.unary.op == TOK_PLUS) && is_untyped(e->as.unary.operand);
    case EX_BINARY:
        switch (e->as.binary.op) {
        case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_SLASHSLASH:
        case TOK_PERCENT: case TOK_STARSTAR:
            return is_untyped(e->as.binary.left) && is_untyped(e->as.binary.right);
        default:
            return false;
        }
    default:
        return false;
    }
}

static bool int_fits(uint64_t v, bool negative, const Type *t) {
    if (t->is_signed) {
        uint64_t max = (t->bits == 64) ? (uint64_t)INT64_MAX : ((uint64_t)1 << (t->bits - 1)) - 1;
        return negative ? v <= max + 1 : v <= max;
    }
    if (negative) return v == 0;
    uint64_t max = (t->bits == 64) ? UINT64_MAX : ((uint64_t)1 << t->bits) - 1;
    return v <= max;
}

static const char *int_range(Checker *c, const Type *t) {
    if (t->is_signed) {
        if (t->bits == 64) return "-9223372036854775808..9223372036854775807";
        long long max = (1LL << (t->bits - 1)) - 1;
        return arena_printf(c->arena, "%lld..%lld", -max - 1, max);
    }
    if (t->bits == 64) return "0..18446744073709551615";
    return arena_printf(c->arena, "0..%llu", (1ULL << t->bits) - 1);
}

/* Retype an untyped literal expression to `t`. Reports range errors. */
static bool coerce(Checker *c, Expr *e, Type *t, bool negative) {
    switch (e->kind) {
    case EX_INT:
        if (t->kind == TY_FLOAT) {
            e->type = t;
            return true;
        }
        if (t->kind != TY_INT) return false;
        if (!int_fits(e->as.int_lit.value, negative, t)) {
            err(c, e->line, e->col, "%s%llu doesn't fit in %s (%s)", negative ? "-" : "",
                (unsigned long long)e->as.int_lit.value, t->name, int_range(c, t));
            e->type = t;
            return true; /* reported; don't report a second mismatch */
        }
        e->type = t;
        return true;
    case EX_FLOAT:
        if (t->kind != TY_FLOAT) return false;
        e->type = t;
        return true;
    case EX_UNARY:
        if (e->as.unary.op == TOK_MINUS && t->kind == TY_INT && !t->is_signed) {
            if (!(e->as.unary.operand->kind == EX_INT && e->as.unary.operand->as.int_lit.value == 0)) {
                err(c, e->line, e->col, "%s can't hold negative numbers", t->name);
                e->type = t;
                return true;
            }
        }
        if (!coerce(c, e->as.unary.operand, t, e->as.unary.op == TOK_MINUS ? !negative : negative))
            return false;
        e->type = t;
        return true;
    case EX_BINARY:
        if (e->as.binary.op == TOK_SLASH && t->kind == TY_INT) return false; /* '/' always makes a float */
        if (!coerce(c, e->as.binary.left, t, false) || !coerce(c, e->as.binary.right, t, false))
            return false;
        e->as.binary.operand_type = t;
        e->type = t;
        return true;
    default:
        return false;
    }
}

/* Why sd doesn't satisfy id (NULL if it does). Mutation is checked later,
   once we know which methods change their struct. */
static const char *satisfy_problem(Checker *c, StructDecl *sd, IfaceDecl *id) {
    for (int i = 0; i < id->methods.len; i++) {
        FnDecl *want = id->methods.items[i];
        FnDecl *have = find_method(sd, want->name);
        if (!have) return arena_printf(c->arena, "it has no method %s()", want->name);
        if (have->params.len != want->params.len)
            return arena_printf(c->arena, "%s() takes %d argument%s, but %s needs %d", want->name, have->params.len,
                                have->params.len == 1 ? "" : "s", id->name, want->params.len);
        for (int k = 0; k < want->params.len; k++) {
            Param *hp = &have->params.items[k], *wp = &want->params.items[k];
            if (!hp->local || !wp->local) continue;
            if (hp->local->type != wp->local->type || hp->is_var != wp->is_var)
                return arena_printf(c->arena, "parameter %d of %s() is %s%s, but %s needs %s%s", k + 1, want->name,
                                    hp->is_var ? "var " : "", hp->local->type->name, id->name, wp->is_var ? "var " : "",
                                    wp->local->type->name);
        }
        if (have->ret != want->ret)
            return arena_printf(c->arena, "%s() returns %s, but %s needs %s", want->name, have->ret->name, id->name,
                                want->ret->name);
    }
    return NULL;
}

/* Turn e (a struct value) into an interface value, in place. */
static void box_expr(Checker *c, Expr *e, Type *iface) {
    Expr *inner = arena_new(c->arena, Expr);
    *inner = *e;
    StructDecl *sd = e->type->decl;
    memset(&e->as, 0, sizeof e->as);
    e->kind = EX_BOX;
    e->as.box.operand = inner;
    e->type = iface;
    record_impl(sd, iface->iface);
    ConvSite cs = {sd, iface->iface, e->line, e->col, c->cur_mod};
    vec_push(&c->conversions, cs);
}

/* Make sure an already-checked expression can be used where `want` is expected. */
static bool expect_type(Checker *c, Expr *e, Type *want, const char *context) {
    Type *got = e->type;
    if (is_error(got) || is_error(want)) return true;
    if (got == want) return true;
    Type *core = (want->kind == TY_OPTIONAL || want->kind == TY_RESULT) ? want->elem : want;
    if (got->kind == TY_STRUCT && core->kind == TY_INTERFACE) { /* Circle -> Shape */
        const char *why = satisfy_problem(c, got->decl, core->iface);
        if (why) {
            err(c, e->line, e->col, "%s: %s can't be used as %s: %s", context, got->name, core->name, why);
            return false;
        }
        box_expr(c, e, core);
        return true; /* any remaining T? / T! wrapping is a plain widening */
    }
    if (is_untyped(e) && coerce(c, e, want, false)) return true;
    if (widens(got, want)) return true;
    if (got->kind == TY_VOID) {
        err(c, e->line, e->col, "%s: this doesn't produce a value", context);
        return false;
    }
    err(c, e->line, e->col, "%s: expected %s, got %s", context, want->name, got->name);
    if (e->kind == EX_BINARY && e->as.binary.op == TOK_SLASH && want->kind == TY_INT)
        diag_note(c->diags, e->line, e->col, "'/' always gives a float; use '//' for integer division");
    else if (got->kind == TY_FLOAT && want->kind == TY_INT)
        diag_note(c->diags, e->line, e->col, "convert explicitly with %s(...) (drops the fraction)", want->name);
    else if (type_is_numeric(got) && type_is_numeric(want))
        diag_note(c->diags, e->line, e->col, "convert explicitly with %s(...)", want->name);
    else if (want->kind == TY_TXT)
        diag_note(c->diags, e->line, e->col, "turn it into text with txt(...) or \"{...}\"");
    return false;
}

/* ------------------------------------------------------------------ */
/* Mutability (lvalues)                                                */
/* ------------------------------------------------------------------ */

/* Find what an lvalue-ish expression is rooted at: a local, self, a const... */
static Mutability mutability(Checker *c, Expr *e, Local **root, bool *self_rooted, const char **name) {
    *root = NULL;
    *self_rooted = false;
    *name = NULL;
    bool store = c->boxed_store; /* p.left = v: the boxed field itself may be replaced */
    c->boxed_store = false;
    bool boxed = false;
    for (Expr *x = e; x; x = x->kind == EX_FIELD ? x->as.field.object : x->kind == EX_INDEX ? x->as.index.object : NULL) {
        if (field_boxed(x) && !(store && x == e)) boxed = true;
        if (x->kind != EX_FIELD && x->kind != EX_INDEX) break;
    }
    while (e->kind == EX_FIELD || e->kind == EX_INDEX) {
        if (e->kind == EX_INDEX && e->as.index.object->type && e->as.index.object->type->kind == TY_PTR)
            return MUT_YES; /* p[i] = v writes the memory p points at, not p */
        e = e->kind == EX_FIELD ? e->as.field.object : e->as.index.object;
    }
    if (e->kind != EX_NAME) return MUT_RVALUE;
    *name = e->as.name.name;
    if (boxed) return MUT_BOXED;
    switch (e->as.name.ref) {
    case REF_LOCAL: {
        Local *l = e->as.name.local;
        *root = l;
        if (is_captured(c, l)) return MUT_CAPTURED;
        if (l->narrowed_from) return MUT_NARROWED;
        if (l->is_var) return MUT_YES;
        if (l->is_param) return MUT_PARAM;
        for (int i = 0; i < c->loopvars.len; i++)
            if (c->loopvars.items[i] == l) return MUT_LOOPVAR;
        return MUT_IMMUTABLE;
    }
    case REF_SELF:
    case REF_FIELD:
        *self_rooted = true;
        return MUT_YES;
    case REF_CONST:
        return MUT_CONST;
    default:
        return MUT_RVALUE;
    }
}

/* Writing to this (rooted at root / self) could store memory from inside a
   candidate loop body somewhere that outlives the iteration: those loops
   don't get a region. With d, only note them (the method may not change it). */
static void region_escape(Checker *c, Local *root, bool self_rooted, Deferred *d) {
    for (int k = 0; k < c->regions.len; k++) {
        RegionCand *rc = &c->regions.items[k];
        if (!rc->ok) continue;
        bool outside;
        if (self_rooted) {
            outside = c->fn && c->fn->owner && c->fn->owner->is_managed;
        } else {
            if (!root || !type_is_managed(root->type)) continue;
            outside = true;
            for (int i = c->locals.len - 1; i >= rc->base; i--)
                if (c->locals.items[i] == root) outside = false;
        }
        if (!outside) continue;
        if (d) vec_push(&d->spoil, rc->loop);
        else rc->ok = false;
    }
}

/* A for/while body starts: it's a candidate for a per-iteration region
   (not the hidden loops of comprehensions, which fill a result outside). */
static void region_open(Checker *c, Stmt *loop) {
    RegionCand rc = {c->locals.len, loop, !(loop->kind == ST_FOR && loop->as.for_.synthetic)};
    vec_push(&c->regions, rc);
}

static void region_close(Checker *c, Stmt *loop) {
    RegionCand rc = c->regions.items[--c->regions.len];
    loop->region = rc.ok;
}

/* Can a value of type t lead to a channel? A channel is the one shared
   handle: a function given one can send a loop's memory to it, and the
   value outlives the iteration (a function value or interface might hold
   one, unseen). */
static void region_spoil_all(Checker *c);
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* 2: it holds a channel; 1: it might, unseen (a function value's captures,
   an interface's struct); 0: it can't. */
static int holds_chan(Type *t, int depth) {
    if (!t || depth > 8) return 0;
    int r = 0;
    switch (t->kind) {
    case TY_CHAN: return 2;
    case TY_FN:
    case TY_INTERFACE: return 1;
    case TY_LIST:
    case TY_OPTIONAL: return holds_chan(t->elem, depth + 1);
    case TY_DICT: return MAX(holds_chan(t->key, depth + 1), holds_chan(t->elem, depth + 1));
    case TY_TUPLE:
        for (int i = 0; i < t->nelems; i++) r = MAX(r, holds_chan(t->elems[i], depth + 1));
        return r;
    case TY_STRUCT:
        for (int i = 0; t->decl && i < t->decl->fields.len; i++) r = MAX(r, holds_chan(t->decl->fields.items[i].type, depth + 1));
        return r;
    case TY_ENUM:
        for (int v = 0; t->enum_decl && v < t->enum_decl->variants.len; v++)
            for (int i = 0; i < t->enum_decl->variants.items[v].fields.len; i++)
                r = MAX(r, holds_chan(t->enum_decl->variants.items[v].fields.items[i].type, depth + 1));
        return r;
    default: return 0;
    }
}

/* A call of the program's own code (or a function value) handed a channel,
   through an argument, its receiver or self: 2 surely, 1 maybe (as above,
   or calling a function value or an interface method, whose code is unseen). */
static int call_reaches_chan(Checker *c, Expr *e) {
    CallKind k = e->as.call.kind;
    if (k != CALL_FN && k != CALL_METHOD && k != CALL_VALUE && k != CALL_IFACE) return 0;
    if (k == CALL_FN && e->as.call.fn && e->as.call.fn->is_extern) return 0;
    int r = k == CALL_VALUE || k == CALL_IFACE ? 1 : 0;
    if (e->as.call.receiver) r = MAX(r, holds_chan(e->as.call.receiver->type, 0));
    if (k == CALL_METHOD && !e->as.call.receiver && c->fn && c->fn->owner) r = MAX(r, holds_chan(c->fn->owner->type, 0));
    for (int i = 0; i < e->as.call.args.len; i++) r = MAX(r, holds_chan(e->as.call.args.items[i].value->type, 0));
    return r;
}

/* Calls that might reach a channel unseen: the loops around them lose their
   regions at the end, if the program makes a channel anywhere. */
static void region_chan_call(Checker *c, Expr *e) {
    int r = call_reaches_chan(c, e);
    if (r == 2) region_spoil_all(c);
    else if (r == 1)
        for (int k = 0; k < c->regions.len; k++) vec_push(&c->chan_spoil, c->regions.items[k].loop);
}

/* raise, try or returning a managed value: no region for any open candidate. */
static void region_spoil_all(Checker *c) {
    for (int k = 0; k < c->regions.len; k++) c->regions.items[k].ok = false;
}

/* Inside with arena, could writing to this (rooted at root / self) store
   region memory somewhere that outlives the block? */
static bool arena_outer(Checker *c, Local *root, bool self_rooted) {
    if (!c->arenas.len) return false;
    int base = vec_last(&c->arenas);
    if (self_rooted) return c->fn && c->fn->owner && c->fn->owner->is_managed;
    if (!root || !type_is_managed(root->type)) return false;
    for (int i = c->locals.len - 1; i >= base; i--)
        if (c->locals.items[i] == root) return false;
    return true;
}

/* Does a value of type t hold a channel whose elements hold memory? A
   value sent on it inside 'with arena' would be freed with the block while
   the channel still holds it. */
static bool holds_counted_channel(Type *t, int depth) {
    if (!t || depth > 8) return false;
    if (t->kind == TY_CHAN) return type_is_managed(t->elem);
    if (t->kind == TY_OPTIONAL || t->kind == TY_LIST) return holds_counted_channel(t->elem, depth + 1);
    if (t->kind == TY_STRUCT && t->decl)
        for (int i = 0; i < t->decl->fields.len; i++)
            if (holds_counted_channel(t->decl->fields.items[i].type, depth + 1)) return true;
    return false;
}

static void arena_error(Checker *c, const char *name, int line, int col, const char *action) {
    err(c, line, col, "can't %s '%s' inside 'with arena': it's from outside the block and holds memory the block frees",
        action, name ? name : "this");
    diag_note(c->diags, line, col, "compute plain values (numbers, bools) inside the block, or change it after the block");
}

static void explain_immutable(Checker *c, Mutability m, const char *name, int line, int col, const char *action) {
    switch (m) {
    case MUT_IMMUTABLE:
        err(c, line, col, "can't %s '%s': it's immutable", action, name);
        diag_note(c->diags, line, col, "declare it with 'var %s = ...' to allow changes", name);
        break;
    case MUT_PARAM:
        err(c, line, col, "can't %s parameter '%s': parameters are read-only", action, name);
        diag_note(c->diags, line, col, "write 'var %s' in the parameter list to change the caller's value", name);
        break;
    case MUT_LOOPVAR:
        err(c, line, col, "can't %s loop variable '%s'", action, name);
        break;
    case MUT_CONST:
        err(c, line, col, "can't %s constant '%s'", action, name);
        break;
    case MUT_CAPTURED:
        err(c, line, col, "can't %s '%s' inside a lambda: a lambda has its own copy of outside variables", action, name);
        break;
    case MUT_NARROWED:
        err(c, line, col, "can't %s '%s' inside 'if %s:', where it's unwrapped", action, name, name);
        diag_note(c->diags, line, col, "change it after the if, or copy it first: var p2 = ...");
        break;
    case MUT_BOXED:
        err(c, line, col, "can't %s a part of '%s' in place: a field that holds its own type is stored on its own and may be shared",
            action, name);
        diag_note(c->diags, line, col, "assign the whole field a new value instead, e.g. p.left = Node(...)");
        break;
    default:
        err(c, line, col, "can't %s a temporary value", action);
        break;
    }
}

/* Does expression `e` mention local `l` (or self, if l == NULL && want_self)? */
static bool mentions(Expr *e, Local *l, bool want_self) {
    if (!e) return false;
    switch (e->kind) {
    case EX_NAME:
        if (l && e->as.name.ref == REF_LOCAL && e->as.name.local == l) return true;
        if (want_self && (e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD)) return true;
        return false;
    case EX_UNARY: return mentions(e->as.unary.operand, l, want_self);
    case EX_BINARY: return mentions(e->as.binary.left, l, want_self) || mentions(e->as.binary.right, l, want_self);
    case EX_COND:
        return mentions(e->as.cond.cond, l, want_self) || mentions(e->as.cond.then, l, want_self) ||
               mentions(e->as.cond.els, l, want_self);
    case EX_FIELD: return mentions(e->as.field.object, l, want_self);
    case EX_INDEX: return mentions(e->as.index.object, l, want_self) || mentions(e->as.index.index, l, want_self);
    case EX_BOX: return mentions(e->as.box.operand, l, want_self);
    case EX_COMP:
        if (mentions(e->as.comp.key, l, want_self) || mentions(e->as.comp.elem, l, want_self)) return true;
        for (int i = 0; i < e->as.comp.clauses.len; i++)
            if (mentions(e->as.comp.clauses.items[i].expr, l, want_self)) return true;
        return false;
    case EX_RANGE: return mentions(e->as.range.lo, l, want_self) || mentions(e->as.range.hi, l, want_self);
    case EX_TUPLE:
    case EX_LIST:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (mentions(e->as.list.items.items[i], l, want_self)) return true;
        return false;
    case EX_CALL:
        if (e->as.call.receiver && mentions(e->as.call.receiver, l, want_self)) return true;
        if (e->as.call.kind == CALL_METHOD && !e->as.call.receiver && want_self) return true;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (mentions(e->as.call.args.items[i].value, l, want_self)) return true;
        return false;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (mentions(e->as.interp.parts.items[i].expr, l, want_self)) return true;
        return false;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

static bool is_printable(const Type *t) {
    return t->kind == TY_BOOL || t->kind == TY_INT || t->kind == TY_FLOAT || t->kind == TY_TXT ||
           t->kind == TY_STRUCT || t->kind == TY_ERROR || t->kind == TY_LIST || t->kind == TY_ENUM ||
           t->kind == TY_OPTIONAL || t->kind == TY_ERRVAL || t->kind == TY_DICT || t->kind == TY_INTERFACE ||
           t->kind == TY_TUPLE || t->kind == TY_FN;
}

static int find_variant(EnumDecl *ed, const char *name) {
    for (int i = 0; i < ed->variants.len; i++)
        if (ed->variants.items[i].name == name) return i;
    return -1;
}

static const char *field_list_text(Checker *c, FieldList *f) {
    StrBuf sb = {0};
    for (int i = 0; i < f->len; i++) sb_printf(&sb, "%s%s", i ? ", " : "", f->items[i].name);
    const char *r = arena_strndup(c->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

static Type *set(Expr *e, Type *t) {
    e->type = t;
    return t;
}

static const char *op_text(TokenKind k) {
    switch (k) {
    case TOK_PLUS: return "+";
    case TOK_MINUS: return "-";
    case TOK_STAR: return "*";
    case TOK_SLASH: return "/";
    case TOK_SLASHSLASH: return "//";
    case TOK_PERCENT: return "%";
    case TOK_STARSTAR: return "**";
    case TOK_AMP: return "&";
    case TOK_PIPE: return "|";
    case TOK_CARET: return "^";
    case TOK_SHL: return "<<";
    case TOK_SHR: return ">>";
    case TOK_EQEQ: return "==";
    case TOK_BANGEQ: return "!=";
    case TOK_LT: return "<";
    case TOK_LE: return "<=";
    case TOK_GT: return ">";
    case TOK_GE: return ">=";
    case TOK_AND: return "and";
    case TOK_OR: return "or";
    case TOK_QQ: return "?\?";
    case TOK_IN: return "in";
    default: return token_kind_name(k);
    }
}

/* The common type both operands convert to, or NULL (and an error). */
static Type *unify(Checker *c, Expr *l, Expr *r, TokenKind op, int line, int col) {
    Type *lt = l->type, *rt = r->type;
    if (is_error(lt) || is_error(rt)) return &type_error;
    if (lt == rt) return lt;
    bool lu = is_untyped(l), ru = is_untyped(r);
    if (lu && ru) { /* 1 + 2.5 */
        if (lt->kind == TY_FLOAT) { coerce(c, r, lt, false); return lt; }
        if (rt->kind == TY_FLOAT) { coerce(c, l, rt, false); return rt; }
    }
    if (lu && !ru && coerce(c, l, rt, false)) return rt;
    if (ru && !lu && coerce(c, r, lt, false)) return lt;
    if (widens(lt, rt)) return rt;
    if (widens(rt, lt)) return lt;
    err(c, line, col, "can't use %s on %s and %s", op_text(op), lt->name, rt->name);
    if (type_is_numeric(lt) && type_is_numeric(rt))
        diag_note(c->diags, line, col, "convert one side explicitly, e.g. %s(x)", lt->bits >= rt->bits ? lt->name : rt->name);
    return &type_error;
}

/* Type of `l op r` where both are already checked. Sets *operand_type. */
static Type *binary_type(Checker *c, TokenKind op, Expr *l, Expr *r, int line, int col, Type **operand_type) {
    Type *lt = l->type, *rt = r->type;
    *operand_type = &type_error;
    if (is_error(lt) || is_error(rt)) return &type_error;

    switch (op) {
    case TOK_AND:
    case TOK_OR:
        if (lt->kind != TY_BOOL || rt->kind != TY_BOOL) {
            Expr *bad = lt->kind != TY_BOOL ? l : r;
            err(c, bad->line, bad->col, "'%s' needs bool operands, got %s", op_text(op), bad->type->name);
            return &type_error;
        }
        *operand_type = &type_bool;
        return &type_bool;

    case TOK_EQEQ:
    case TOK_BANGEQ:
    case TOK_LT:
    case TOK_LE:
    case TOK_GT:
    case TOK_GE: {
        Type *t = unify(c, l, r, op, line, col);
        if (is_error(t)) return &type_error;
        bool ordered = op != TOK_EQEQ && op != TOK_BANGEQ;
        if (t->kind == TY_STRUCT || t->kind == TY_LIST) {
            if (ordered) {
                err(c, line, col, "can't order %s values with %s", t->name, op_text(op));
                return &type_error;
            }
            if (!type_is_comparable(t)) {
                err(c, line, col, "%s values can't be compared with %s", t->name, op_text(op));
                return &type_error;
            }
        }
        if (ordered && t->kind == TY_BOOL) {
            err(c, line, col, "can't order bools with %s", op_text(op));
            return &type_error;
        }
        if (ordered && t->kind != TY_INT && t->kind != TY_FLOAT && t->kind != TY_TXT) {
            err(c, line, col, "can't order %s values with %s", t->name, op_text(op));
            if (t->kind == TY_TUPLE) diag_note(c->diags, line, col, "compare the parts one at a time, e.g. a[0] < b[0] or (a[0] == b[0] and a[1] < b[1])");
            return &type_error;
        }
        *operand_type = t;
        return &type_bool;
    }

    case TOK_IN: {
        if (rt->kind == TY_TXT) {
            if (lt->kind != TY_TXT) {
                err(c, l->line, l->col, "'in' on txt looks for text, got %s", lt->name);
                return &type_error;
            }
            *operand_type = &type_txt;
            return &type_bool;
        }
        if (rt->kind == TY_DICT) {
            if (lt != rt->key && !(is_untyped(l) && coerce(c, l, rt->key, false)) && !widens(lt, rt->key)) {
                err(c, l->line, l->col, "looking for a %s key in a %s", lt->name, rt->name);
                return &type_error;
            }
            *operand_type = rt->key;
            return &type_bool;
        }
        if (rt->kind != TY_LIST) {
            err(c, r->line, r->col, "'in' needs a list, dict or txt on the right, got %s", rt->name);
            return &type_error;
        }
        if (!type_is_comparable(rt->elem)) {
            err(c, line, col, "%s elements can't be compared, so 'in' can't search them", rt->elem->name);
            return &type_error;
        }
        if (lt != rt->elem && !(is_untyped(l) && coerce(c, l, rt->elem, false)) && !widens(lt, rt->elem)) {
            err(c, l->line, l->col, "looking for %s in a %s", lt->name, rt->name);
            return &type_error;
        }
        *operand_type = rt->elem;
        return &type_bool;
    }

    case TOK_PLUS:
        if (lt->kind == TY_TXT && rt->kind == TY_TXT) {
            *operand_type = &type_txt;
            return &type_txt;
        }
        if (lt->kind == TY_LIST || rt->kind == TY_LIST) {
            if (lt != rt) {
                err(c, line, col, "can't add %s and %s", lt->name, rt->name);
                return &type_error;
            }
            *operand_type = lt;
            return lt;
        }
        if (lt->kind == TY_TXT || rt->kind == TY_TXT) {
            err(c, line, col, "can't add %s and %s", lt->name, rt->name);
            diag_note(c->diags, line, col, "use interpolation: \"{a}{b}\", or convert with txt(...)");
            return &type_error;
        }
        /* fallthrough */
    case TOK_MINUS:
    case TOK_STAR:
    case TOK_SLASH:
    case TOK_SLASHSLASH:
    case TOK_PERCENT:
    case TOK_STARSTAR: {
        if (!type_is_numeric(lt) || !type_is_numeric(rt)) {
            Expr *bad = !type_is_numeric(lt) ? l : r;
            err(c, bad->line, bad->col, "'%s' needs numbers, got %s", op_text(op), bad->type->name);
            return &type_error;
        }
        Type *t = unify(c, l, r, op, line, col);
        if (is_error(t)) return &type_error;
        *operand_type = t;
        if (op == TOK_SLASH && t->kind == TY_INT) return &type_f64; /* 7 / 2 == 3.5 */
        return t;
    }

    case TOK_AMP:
    case TOK_PIPE:
    case TOK_CARET: {
        if (!type_is_int(lt) || !type_is_int(rt)) {
            Expr *bad = !type_is_int(lt) ? l : r;
            err(c, bad->line, bad->col, "'%s' needs integers, got %s", op_text(op), bad->type->name);
            return &type_error;
        }
        Type *t = unify(c, l, r, op, line, col);
        *operand_type = t;
        return t;
    }

    case TOK_SHL:
    case TOK_SHR:
        if (!type_is_int(lt) || !type_is_int(rt)) {
            Expr *bad = !type_is_int(lt) ? l : r;
            err(c, bad->line, bad->col, "'%s' needs integers, got %s", op_text(op), bad->type->name);
            return &type_error;
        }
        if (is_untyped(r)) coerce(c, r, &type_i64, false);
        *operand_type = lt;
        return lt;

    case TOK_QQ: {
        if (lt->kind != TY_OPTIONAL) {
            err(c, l->line, l->col, "'?\?' needs an optional value (T?) on the left, got %s", lt->name);
            return &type_error;
        }
        *operand_type = lt;
        if (rt == lt) return lt; /* a ?? b where both may be missing */
        if (rt == lt->elem || widens(rt, lt->elem) || (is_untyped(r) && coerce(c, r, lt->elem, false))) return lt->elem;
        err(c, r->line, r->col, "the default after ?\? must be %s, got %s", lt->elem->name, rt->name);
        return &type_error;
    }

    default:
        err(c, line, col, "unsupported operator %s", op_text(op));
        return &type_error;
    }
}

static void check_args_count(Checker *c, Expr *e, int min, int max, const char *what) {
    int n = e->as.call.args.len;
    if (n < min || n > max) {
        if (min == max)
            err(c, e->line, e->col, "%s takes %d argument%s, got %d", what, min, min == 1 ? "" : "s", n);
        else
            err(c, e->line, e->col, "%s takes %d to %d arguments, got %d", what, min, max, n);
    }
    for (int i = 0; i < n; i++)
        if (e->as.call.args.items[i].name) {
            Arg *a = &e->as.call.args.items[i];
            err(c, a->line, a->col, "%s doesn't take keyword arguments", what);
        }
}

static Type *arg_type(Checker *c, Expr *e, int i, Type *expected) {
    if (i >= e->as.call.args.len) return &type_error;
    return check_expr(c, e->as.call.args.items[i].value, expected);
}

static bool repeatable(const Expr *e);
static Expr *mk_name(Checker *c, const char *name, int line, int col);
static Type *check_builtin(Checker *c, Expr *e, Builtin b, Expr *recv) {
    e->as.call.kind = CALL_BUILTIN;
    e->as.call.builtin = b;
    e->as.call.receiver = recv;
    int n = e->as.call.args.len;
    switch (b) {
    case BI_PRINT:
        check_args_count(c, e, 0, 1000, "print");
        for (int i = 0; i < n; i++) {
            Type *t = arg_type(c, e, i, NULL);
            if (!is_printable(t)) {
                Expr *a = e->as.call.args.items[i].value;
                err(c, a->line, a->col, "can't print a value of type %s", t->name);
            }
        }
        return &type_void;
    case BI_FREE: {
        check_args_count(c, e, 1, 1, "free");
        if (!c->unsafe_depth) err(c, e->line, e->col, "free() is only available inside an unsafe: block");
        Type *t = arg_type(c, e, 0, NULL);
        if (n == 1 && !is_error(t) && t->kind != TY_PTR) {
            Expr *a = e->as.call.args.items[0].value;
            err(c, a->line, a->col, "free() takes memory from alloc (a ptr), not %s; other values free themselves", t->name);
        }
        return &type_void;
    }
    case BI_LEN: {
        check_args_count(c, e, 1, 1, "len");
        Type *t = arg_type(c, e, 0, NULL);
        if (n == 1 && !is_error(t) && t->kind != TY_TXT && t->kind != TY_LIST && t->kind != TY_DICT) {
            Expr *a = e->as.call.args.items[0].value;
            err(c, a->line, a->col, "len() works on txt, lists and dicts, got %s", t->name);
        }
        return &type_i64;
    }
    case BI_SUM: {
        check_args_count(c, e, 1, 1, "sum");
        Type *t = arg_type(c, e, 0, NULL);
        if (n != 1 || is_error(t)) return &type_error;
        if (t->kind != TY_LIST || !type_is_numeric(t->elem)) {
            err(c, e->line, e->col, "sum() needs a list of numbers, got %s", t->name);
            return &type_error;
        }
        return t->elem;
    }
    case BI_APPEND:
    case BI_INSERT: {
        bool ins = b == BI_INSERT;
        Type *lt = recv->type;
        check_args_count(c, e, ins ? 2 : 1, ins ? 2 : 1, ins ? "insert()" : "append()");
        if (ins && n >= 1)
            expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_i64), &type_i64), "index");
        int vi = ins ? 1 : 0;
        if (n > vi)
            expect_type(c, e->as.call.args.items[vi].value, (arg_type(c, e, vi, lt->elem), lt->elem), "list element");
        return &type_void;
    }
    case BI_POP:
        check_args_count(c, e, 0, 1, "pop()");
        if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_i64), &type_i64), "index");
        return recv->type->elem;
    case BI_CLEAR:
    case BI_REVERSE:
        check_args_count(c, e, 0, 0, b == BI_CLEAR ? "clear()" : "reverse()");
        return &type_void;
    case BI_SORT: { /* xs.sort()  /  xs.sort(key=f, reverse=true): the keys become args[0] (xs.map(f)) */
        Expr *key = NULL;
        for (int i = 0; i < n; i++) {
            Arg *a = &e->as.call.args.items[i];
            if (a->name == intern_cstr("key") && !key) key = a->value;
            else if (a->name == intern_cstr("reverse") && a->value->kind == EX_BOOL) e->as.call.desc = a->value->as.bool_lit;
            else if (a->name == intern_cstr("reverse"))
                err(c, a->line, a->col, "reverse= takes true or false, written out");
            else
                err(c, a->line, a->col, "sort() takes key=function and reverse=true/false, e.g. xs.sort(key=fn(p) => p.age)");
        }
        e->as.call.args.len = 0;
        Type *et = recv->type->elem;
        if (!key) {
            if (!type_is_orderable(et)) {
                err(c, e->line, e->col, "sort() needs numbers or txt, not %s", et->name);
                diag_note(c->diags, e->line, e->col, "to sort by something they hold, give a key: xs.sort(key=fn(x) => x.name)");
            }
            return &type_void;
        }
        if (!repeatable(recv)) {
            err(c, recv->line, recv->col, "sort(key=...) needs the list in a variable or a field; store it in one first");
            return &type_void;
        }
        Expr *field = arena_new(c->arena, Expr); /* keys = xs.map(f) */
        field->kind = EX_FIELD;
        field->line = key->line;
        field->col = key->col;
        field->as.field.object = clone_expression(c->arena, recv);
        field->as.field.name = intern_cstr("map");
        Expr *map = arena_new(c->arena, Expr);
        map->kind = EX_CALL;
        map->line = key->line;
        map->col = key->col;
        map->as.call.callee = field;
        Arg ka = {0};
        ka.value = key;
        ka.line = key->line;
        ka.col = key->col;
        vec_push(&map->as.call.args, ka);
        Type *kt = check_expr(c, map, NULL);
        if (is_error(kt)) return &type_void;
        if (!type_is_orderable(kt->elem)) {
            err(c, key->line, key->col, "the sort key must give numbers or txt, not %s", kt->elem->name);
            return &type_void;
        }
        Arg keys = {0};
        keys.value = map;
        keys.line = key->line;
        keys.col = key->col;
        e->as.call.args.len = 0;
        vec_push(&e->as.call.args, keys);
        return &type_void;
    }
    case BI_ABS: {
        check_args_count(c, e, 1, 1, "abs");
        Type *t = arg_type(c, e, 0, NULL);
        if (n == 1 && !is_error(t) && !type_is_numeric(t)) {
            err(c, e->line, e->col, "abs() needs a number, got %s", t->name);
            return &type_error;
        }
        return t;
    }
    case BI_MIN:
    case BI_MAX: {
        const char *name = b == BI_MIN ? "min" : "max";
        check_args_count(c, e, 2, 2, name);
        if (n != 2) return &type_error;
        Expr *x = e->as.call.args.items[0].value, *y = e->as.call.args.items[1].value;
        check_expr(c, x, NULL);
        check_expr(c, y, x->type);
        if (is_error(x->type) || is_error(y->type)) return &type_error;
        if (!type_is_numeric(x->type) || !type_is_numeric(y->type)) {
            err(c, e->line, e->col, "%s() needs numbers", name);
            return &type_error;
        }
        Type *t = unify(c, x, y, TOK_LT, e->line, e->col);
        return t;
    }
    case BI_ASSERT:
        check_args_count(c, e, 1, 2, "assert");
        if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_bool), &type_bool), "assert condition");
        if (n >= 2) expect_type(c, e->as.call.args.items[1].value, (arg_type(c, e, 1, &type_txt), &type_txt), "assert message");
        return &type_void;
    case BI_ORD:
        check_args_count(c, e, 1, 1, "ord");
        if (n == 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_txt), &type_txt), "ord() argument (one character)");
        return &type_i64;
    case BI_CHR:
        check_args_count(c, e, 1, 1, "chr");
        if (n == 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_i64), &type_i64), "chr() argument (a code point)");
        return &type_txt;
    case BI_INPUT:
        check_args_count(c, e, 0, 1, "input");
        if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_txt), &type_txt), "input prompt");
        return &type_txt;
    case BI_UPPER:
    case BI_LOWER:
    case BI_TRIM:
        check_args_count(c, e, 0, 0, b == BI_UPPER ? "upper()" : b == BI_LOWER ? "lower()" : "trim()");
        return &type_txt;
    case BI_GET:
    case BI_REMOVE: {
        Type *dt = recv->type;
        check_args_count(c, e, 1, b == BI_GET ? 2 : 1, b == BI_GET ? "get()" : "remove()");
        if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, dt->key), dt->key), "key");
        if (b == BI_GET && n == 2) /* d.get(k, default): the checker makes it d.get(k) ?? default */
            expect_type(c, e->as.call.args.items[1].value, (arg_type(c, e, 1, dt->elem), dt->elem), "default value");
        return b == BI_GET ? option_of(dt->elem) : &type_bool;
    }
    case BI_MAP:
    case BI_FILTER:
    case BI_ANY:
    case BI_ALL: {
        const char *what = b == BI_MAP ? "map()" : b == BI_FILTER ? "filter()" : b == BI_ANY ? "any()" : "all()";
        check_args_count(c, e, 1, 1, what);
        if (n != 1) return &type_error;
        Type *et = recv->type->elem;
        Expr *f = e->as.call.args.items[0].value;
        Type *want_ret = b == BI_MAP ? NULL : &type_bool;
        Type *ft = f->kind == EX_LAMBDA ? set(f, check_lambda(c, f, &et, 1, want_ret)) : check_expr(c, f, NULL);
        if (is_error(ft)) return &type_error;
        if (ft->kind != TY_FN || ft->nelems != 1 || ft->elems[0] != et) {
            err(c, f->line, f->col, "%s needs a function that takes a %s, got %s", what, et->name, ft->name);
            return &type_error;
        }
        if (b != BI_MAP && ft->elem != &type_bool) {
            err(c, f->line, f->col, "%s needs a function that returns bool, got %s", what, ft->name);
            return &type_error;
        }
        if (b == BI_MAP) {
            if (ft->elem->kind == TY_VOID) {
                err(c, f->line, f->col, "map() needs a function that returns a value");
                return &type_error;
            }
            return list_of(ft->elem);
        }
        return b == BI_FILTER ? recv->type : &type_bool;
    }
    case BI_ITEMS:
        check_args_count(c, e, 0, 0, "items()");
        return list_of(tuple2(recv->type->key, recv->type->elem));
    case BI_ENUMERATE: {
        check_args_count(c, e, 1, 1, "enumerate");
        Type *t = arg_type(c, e, 0, NULL);
        if (n != 1 || is_error(t)) return &type_error;
        if (t->kind == TY_TXT) { /* enumerate("abc"): its characters, as in Python */
            static int counter;
            Expr *s = e->as.call.args.items[0].value;
            Expr *comp = arena_new(c->arena, Expr);
            comp->kind = EX_COMP;
            comp->line = s->line;
            comp->col = s->col;
            const char *v = intern_cstr(arena_printf(c->arena, "__ch%d", ++counter));
            CompClause cl = {0};
            cl.var = v;
            cl.line = s->line;
            cl.col = s->col;
            cl.expr = s;
            vec_push(&comp->as.comp.clauses, cl);
            comp->as.comp.elem = mk_name(c, v, s->line, s->col);
            e->as.call.args.items[0].value = comp;
            t = check_expr(c, comp, NULL);
            if (is_error(t)) return &type_error;
        }
        if (t->kind != TY_LIST) {
            err(c, e->line, e->col, "enumerate() takes a list or text, got %s", t->name);
            return &type_error;
        }
        return list_of(tuple2(&type_i64, t->elem));
    }
    case BI_ZIP: {
        check_args_count(c, e, 2, 2, "zip");
        if (n != 2) return &type_error;
        Type *a = arg_type(c, e, 0, NULL), *b = arg_type(c, e, 1, NULL);
        if (is_error(a) || is_error(b)) return &type_error;
        if (a->kind != TY_LIST || b->kind != TY_LIST) {
            err(c, e->line, e->col, "zip() takes two lists, got %s and %s", a->name, b->name);
            return &type_error;
        }
        return list_of(tuple2(a->elem, b->elem));
    }
    case BI_KEYS:
    case BI_VALUES:
        check_args_count(c, e, 0, 0, b == BI_KEYS ? "keys()" : "values()");
        return list_of(b == BI_KEYS ? recv->type->key : recv->type->elem);
    case BI_CONTAINS:
        if (recv && recv->type->kind == TY_DICT) {
            check_args_count(c, e, 1, 1, "contains()");
            if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, recv->type->key), recv->type->key), "key");
            return &type_bool;
        }
        if (recv && recv->type->kind == TY_LIST) {
            Type *et = recv->type->elem;
            check_args_count(c, e, 1, 1, "contains()");
            if (!type_is_comparable(et)) err(c, e->line, e->col, "%s elements can't be compared", et->name);
            if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, et), et), "argument");
            return &type_bool;
        }
        /* fallthrough */
    case BI_STARTS_WITH:
    case BI_ENDS_WITH:
        check_args_count(c, e, 1, 1, b == BI_CONTAINS ? "contains()" : b == BI_STARTS_WITH ? "starts_with()" : "ends_with()");
        if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_txt), &type_txt), "argument");
        return &type_bool;
    case BI_REPLACE:
        check_args_count(c, e, 2, 2, "replace()");
        for (int i = 0; i < n && i < 2; i++)
            expect_type(c, e->as.call.args.items[i].value, (arg_type(c, e, i, &type_txt), &type_txt), "argument");
        return &type_txt;
    case BI_REPEAT:
        check_args_count(c, e, 1, 1, "repeat()");
        if (n >= 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, &type_i64), &type_i64), "argument");
        return &type_txt;
    default:
        return &type_error;
    }
}

static Type *check_convert(Checker *c, Expr *e, Type *to) {
    e->as.call.kind = CALL_CONVERT;
    e->as.call.conv = to;
    check_args_count(c, e, 1, 1, to->name);
    if (e->as.call.args.len != 1) return to;
    Expr *a = e->as.call.args.items[0].value;
    Type *from = check_expr(c, a, to->kind == TY_TXT ? NULL : to);
    if (is_error(from)) return to;
    if (to->kind == TY_TXT) {
        if (!is_printable(from)) err(c, a->line, a->col, "can't turn %s into txt", from->name);
        return to;
    }
    if (to->kind == TY_INTERFACE) {
        if (from == to) return to;
        if (from->kind != TY_STRUCT) {
            err(c, a->line, a->col, "only structs can become %s, not %s", to->name, from->name);
            return to;
        }
        if (expect_type(c, a, to, arena_printf(c->arena, "%s(...)", to->name))) {
            Expr *boxed = e->as.call.args.items[0].value; /* now an EX_BOX */
            *e = *boxed;
        }
        return to;
    }
    if (to->kind == TY_ERRVAL) {
        if (from->kind != TY_TXT && from->kind != TY_ERRVAL)
            err(c, a->line, a->col, "Error(...) takes a message (txt), got %s", from->name);
        return to;
    }
    if (to->kind == TY_BOOL) {
        err(c, e->line, e->col, "there's no bool(...) conversion; compare instead, e.g. x != 0");
        return to;
    }
    if (from->kind == TY_TXT) {
        bool flt = to->kind == TY_FLOAT;
        err(c, e->line, e->col, "%s(...) converts numbers; reading a number from text can fail, so it has a function of its own",
            to->name);
        diag_note(c->diags, e->line, e->col,
                  "import text, then text.%s(s): it returns %s!, so write try text.%s(s), or text.%s(s) except: 0%s",
                  flt ? "parse_float" : "parse_int", flt ? "float" : "int", flt ? "parse_float" : "parse_int",
                  flt ? "parse_float" : "parse_int",
                  (to == &type_i64 || to == &type_f64) ? "" : arena_printf(c->arena, " (then %s(...) of that)", to->name));
        return to;
    }
    if (!(type_is_numeric(from) || from->kind == TY_BOOL) || !type_is_numeric(to)) {
        err(c, e->line, e->col, "can't convert %s to %s", from->name, to->name);
        return to;
    }
    if (is_untyped(a)) coerce(c, a, to->kind == TY_INT && a->type->kind == TY_FLOAT ? a->type : to, false);
    return to;
}

/* Keyword arguments go to their parameter's position, and parameters left
   out get their default value (a fresh evaluation at each call). Returns
   false after reporting an error. */
static bool arrange_args(Checker *c, Expr *e, FnDecl *fn, const char *what) {
    int np = fn->params.len, n = e->as.call.args.len;
    bool any_kw = false;
    for (int i = 0; i < n; i++) any_kw |= e->as.call.args.items[i].name != NULL;
    if (!any_kw && n >= np) return true; /* the usual case (too many: reported by the caller) */
    Arg *slots = arena_alloc(c->arena, sizeof(Arg) * (size_t)(np + 1));
    memset(slots, 0, sizeof(Arg) * (size_t)(np + 1));
    bool *set = arena_alloc(c->arena, (size_t)(np + 1));
    memset(set, 0, (size_t)(np + 1));
    bool ok = true, seen_kw = false;
    int pos = 0;
    for (int i = 0; i < n; i++) {
        Arg *a = &e->as.call.args.items[i];
        if (!a->name) {
            if (seen_kw) {
                err(c, a->line, a->col, "positional arguments must come before keyword arguments");
                ok = false;
            } else if (pos >= np) {
                err(c, a->line, a->col, "%s takes %d argument%s, got more", what, np, np == 1 ? "" : "s");
                ok = false;
            } else {
                slots[pos] = *a;
                set[pos++] = true;
            }
            continue;
        }
        seen_kw = true;
        int k = -1;
        for (int j = 0; j < np; j++)
            if (fn->params.items[j].name == a->name) k = j;
        if (k < 0) {
            err(c, a->line, a->col, "%s has no parameter named '%s'", what, a->name);
            ok = false;
        } else if (set[k]) {
            err(c, a->line, a->col, "argument '%s' is given twice", a->name);
            ok = false;
        } else {
            slots[k] = *a;
            slots[k].name = NULL;
            set[k] = true;
        }
    }
    for (int k = 0; k < np && ok; k++) {
        if (set[k]) continue;
        Param *p = &fn->params.items[k];
        if (!p->default_value) {
            err(c, e->line, e->col, "%s is missing argument '%s'", what, p->name);
            ok = false;
            continue;
        }
        slots[k].value = p->default_value;
        slots[k].line = e->line;
        slots[k].col = e->col;
        slots[k].is_default = true;
    }
    if (!ok) {
        for (int i = 0; i < n; i++) check_expr(c, e->as.call.args.items[i].value, NULL);
        return false;
    }
    e->as.call.args.len = 0;
    for (int k = 0; k < np; k++) vec_push(&e->as.call.args, slots[k]);
    return true;
}

static void check_fn_args(Checker *c, Expr *e, FnDecl *fn, const char *what, bool args_checked) {
    if (!args_checked && !arrange_args(c, e, fn, what)) return;
    int n = e->as.call.args.len;
    if (n != fn->params.len)
        err(c, e->line, e->col, "%s takes %d argument%s, got %d", what, fn->params.len,
            fn->params.len == 1 ? "" : "s", n);
    Local *var_roots[64];
    bool var_self = false;
    int nvar = 0;
    for (int i = 0; i < n; i++) {
        Arg *a = &e->as.call.args.items[i];
        if (a->name) {
            err(c, a->line, a->col, "keyword arguments work with named functions, methods and constructors, not here");
            continue;
        }
        Param *p = i < fn->params.len ? &fn->params.items[i] : NULL;
        Type *pt = p && p->local ? p->local->type : NULL;
        if (a->is_default) continue; /* checked with the function's signature */
        if (!args_checked) check_expr(c, a->value, pt);
        if (!p || !pt) continue;
        if (p->is_var) {
            Local *root;
            bool self_rooted;
            const char *name;
            Mutability m = mutability(c, a->value, &root, &self_rooted, &name);
            if (m != MUT_YES) {
                explain_immutable(c, m, name ? name : "", a->value->line, a->value->col, "pass as var");
                continue;
            }
            if (!is_error(a->value->type) && !is_error(pt) && a->value->type != pt) {
                err(c, a->value->line, a->value->col, "var argument must be exactly %s, got %s", pt->name,
                    a->value->type->name);
                continue;
            }
            e->as.call.has_var_arg = true;
            region_escape(c, root, self_rooted, NULL);
            if (arena_outer(c, root, self_rooted)) arena_error(c, name, a->value->line, a->value->col, "pass as var");
            if (self_rooted) {
                var_self = true;
                if (c->fn) c->fn->writes_self = true;
            }
            if (root && nvar < 64) var_roots[nvar++] = root;
        } else {
            expect_type(c, a->value, pt, arena_printf(c->arena, "argument '%s'", p->name));
            if (c->arenas.len && holds_counted_channel(pt, 0)) { /* the callee could send region memory on it */
                Local *root;
                bool self_rooted;
                const char *name;
                mutability(c, a->value, &root, &self_rooted, &name);
                if (arena_outer(c, root, self_rooted)) arena_error(c, name, a->value->line, a->value->col, "pass");
            }
        }
    }
    /* A value passed as `var` can't also appear in another argument: the
       callee would see it change underneath it. */
    for (int k = 0; k < nvar; k++) {
        int uses = 0;
        for (int j = 0; j < n; j++)
            if (mentions(e->as.call.args.items[j].value, var_roots[k], false)) uses++;
        if (e->as.call.receiver && mentions(e->as.call.receiver, var_roots[k], false)) uses++;
        if (uses > 1) {
            err(c, e->line, e->col,
                "'%s' is passed as var, so it can't also be used elsewhere in the same call", var_roots[k]->name);
            return;
        }
    }
    (void)var_self;
}

/* Match a call's arguments (positional, then keyword) to a list of fields.
   Used by struct constructors and enum variants. */
static Expr **check_field_args(Checker *c, Expr *e, FieldList *fields, const char *owner) {
    int nf = fields->len;
    Expr **vals = arena_alloc(c->arena, sizeof(Expr *) * (size_t)(nf ? nf : 1));
    int pos = 0;
    bool seen_keyword = false;
    for (int i = 0; i < e->as.call.args.len; i++) {
        Arg *a = &e->as.call.args.items[i];
        int f = -1;
        if (a->name) {
            seen_keyword = true;
            for (int k = 0; k < nf; k++)
                if (fields->items[k].name == a->name) f = k;
            if (f < 0) {
                err(c, a->line, a->col, "%s has no field '%s'", owner, a->name);
                check_expr(c, a->value, NULL);
                continue;
            }
        } else {
            if (seen_keyword) {
                err(c, a->line, a->col, "positional arguments must come before keyword arguments");
                check_expr(c, a->value, NULL);
                continue;
            }
            f = pos++;
            if (f >= nf) {
                err(c, a->line, a->col, "%s has only %d field%s", owner, nf, nf == 1 ? "" : "s");
                check_expr(c, a->value, NULL);
                continue;
            }
        }
        if (vals[f]) {
            err(c, a->line, a->col, "field '%s' is given twice", fields->items[f].name);
            continue;
        }
        Field *fd = &fields->items[f];
        check_expr(c, a->value, fd->type);
        expect_type(c, a->value, fd->type, arena_printf(c->arena, "field '%s'", fd->name));
        vals[f] = a->value;
    }
    for (int f = 0; f < nf; f++) {
        if (!vals[f] && !fields->items[f].default_value) {
            err(c, e->line, e->col, "missing value for field '%s' of %s", fields->items[f].name, owner);
            break;
        }
    }
    return vals;
}

static Type *check_constructor(Checker *c, Expr *e, StructDecl *sd) {
    e->as.call.kind = CALL_CONSTRUCT;
    e->as.call.strukt = sd;
    e->as.call.field_values = check_field_args(c, e, &sd->fields, sd->name);
    return sd->type;
}

static Type *check_variant_call(Checker *c, Expr *e, EnumDecl *ed, const char *name) {
    int v = find_variant(ed, name);
    if (v < 0) {
        err(c, e->line, e->col, "%s has no variant '%s'", ed->name, name);
        return &type_error;
    }
    Variant *var = &ed->variants.items[v];
    if (var->fields.len == 0) {
        err(c, e->line, e->col, "%s.%s carries no data; write %s.%s without ()", ed->name, name, ed->name, name);
        return ed->type;
    }
    e->as.call.kind = CALL_VARIANT;
    e->as.call.enum_decl = ed;
    e->as.call.variant = v;
    e->as.call.field_values = check_field_args(c, e, &var->fields, arena_printf(c->arena, "%s.%s", ed->name, name));
    return ed->type;
}

static void record_method_call(Checker *c, Expr *e, FnDecl *m, Expr *recv) {
    Deferred d = {0};
    d.call = e;
    d.method = m;
    d.mod = c->cur_mod;
    if (!recv) { /* implicit self */
        d.recv = MUT_YES;
        d.arena_outer = arena_outer(c, NULL, true);
        region_escape(c, NULL, true, &d);
        if (c->fn) vec_push(&c->fn->self_calls, m);
        vec_push(&c->deferred, d);
        return;
    }
    Local *root;
    bool self_rooted;
    d.recv = mutability(c, recv, &root, &self_rooted, &d.recv_name);
    d.arena_outer = arena_outer(c, root, self_rooted);
    region_escape(c, root, self_rooted, &d);
    if (self_rooted && c->fn) vec_push(&c->fn->self_calls, m);
    vec_push(&c->deferred, d);
}

static void check_fn_body(Checker *c, FnDecl *fn);

/* fn(x) => body. Parameter types come from the lambda or from where it's
   used (want_params); the result from the body (or want_ret). */
static Type *check_lambda(Checker *c, Expr *e, Type **want_params, int want_n, Type *want_ret) {
    static int counter;
    if (c->in_const) {
        err(c, e->line, e->col, "lambdas aren't allowed in constants");
        return &type_error;
    }
    ParamList *ps = &e->as.lambda.params;
    int n = ps->len < 64 ? ps->len : 64;
    if (want_params && want_n != n) {
        err(c, e->line, e->col, "this lambda takes %d parameter%s, but %d %s expected", n, n == 1 ? "" : "s", want_n,
            want_n == 1 ? "is" : "are");
        return &type_error;
    }
    FnDecl *fn = arena_new(c->arena, FnDecl);
    fn->name = intern_cstr("lambda");
    fn->line = e->line;
    fn->col = e->col;
    fn->mod = c->cur_mod;
    fn->is_lambda = true;
    fn->params = *ps;
    Type *ptypes[64];
    for (int i = 0; i < n; i++) {
        Param *p = &ps->items[i];
        Type *t = p->type_expr ? resolve_value_type(c, p->type_expr) : want_params ? want_params[i] : NULL;
        if (!t) {
            err(c, p->line, p->col, "can't tell the type of '%s' here; write it, e.g. fn(%s: <its type>) => ...", p->name, p->name);
            diag_note(c->diags, p->line, p->col,
                      "a lambda passed to a generic function gets no type from it; say the type, as in fn(t: (int, txt)) => t[0]");
            t = &type_error;
        } else if (p->type_expr && want_params && t != want_params[i] && !is_error(t)) {
            err(c, p->line, p->col, "'%s' is %s here, but %s is expected", p->name, t->name, want_params[i]->name);
        }
        Local *l = arena_new(c->arena, Local);
        l->name = p->name;
        l->line = p->line;
        l->col = p->col;
        l->type = t;
        l->is_param = true;
        l->by_ref = t->kind == TY_STRUCT;
        l->id = fn->local_count++;
        p->local = l;
        ptypes[i] = t;
    }
    fn->ret = want_ret;

    FnDecl *saved_fn = c->fn;
    int saved_loops = c->loop_depth;
    int saved_unsafe = c->unsafe_depth;
    c->unsafe_depth = 0; /* the lambda may run outside the unsafe block */
    RegionList saved_regions = c->regions; /* nor is it part of the loop around it */
    memset(&c->regions, 0, sizeof c->regions);
    Expr *saved_allow = c->allow_result_for;
    LambdaCtx lc = {c->locals.len, e, saved_fn, c->lambda};
    c->lambda = &lc;
    c->fn = fn;
    c->loop_depth = 0;
    c->allow_result_for = NULL;
    push_scope(c);
    for (int i = 0; i < n; i++) vec_push(&c->locals, ps->items[i].local);
    Expr *body = e->as.lambda.body;
    /* fn(x) => try f(x): a lambda that can fail, R! for f's R!; one given
       where an R! function is wanted is one too (its body gives the R) */
    bool fails = want_ret ? want_ret->kind == TY_RESULT : body->kind == EX_TRY;
    if (fails && !want_ret) fn->ret = result_of(&type_error); /* for now: lets the try through */
    Type *want_val = fails && want_ret ? want_ret->elem : want_ret;
    Type *bt = check_expr(c, body, want_val && want_val->kind != TY_VOID ? want_val : NULL);
    if (want_val && want_val->kind != TY_VOID) expect_type(c, body, want_val, "lambda result");
    if (fails && !want_ret) fn->ret = is_error(bt) ? &type_error : result_of(bt);
    pop_scope(c);
    c->lambda = lc.outer;
    c->fn = saved_fn;
    c->loop_depth = saved_loops;
    c->unsafe_depth = saved_unsafe;
    vec_free(&c->regions);
    c->regions = saved_regions;
    c->allow_result_for = saved_allow;

    if (!fn->ret) fn->ret = is_error(bt) ? &type_error : bt;
    Stmt *s = arena_new(c->arena, Stmt);
    s->line = body->line;
    s->col = body->col;
    if (fn->ret->kind == TY_VOID || (fn->ret->kind == TY_RESULT && fn->ret->elem->kind == TY_VOID)) {
        s->kind = ST_EXPR;
        s->as.expr.expr = body;
    } else {
        s->kind = ST_RETURN;
        s->as.ret.value = body;
    }
    vec_push(&fn->body, s);
    e->as.lambda.fn = fn;
    e->as.lambda.id = ++counter;
    for (int i = 0; i < n; i++)
        if (is_error(ptypes[i])) return &type_error;
    if (is_error(fn->ret)) return &type_error;
    return fn_type_of(ptypes, n, fn->ret);
}

/* f(x) where f holds a function value */
static Type *check_value_call(Checker *c, Expr *e, Type *ft) {
    e->as.call.kind = CALL_VALUE;
    int n = e->as.call.args.len;
    if (n != ft->nelems) {
        err(c, e->line, e->col, "this function takes %d argument%s, got %d", ft->nelems, ft->nelems == 1 ? "" : "s", n);
        return ft->elem;
    }
    for (int i = 0; i < n; i++) {
        Arg *a = &e->as.call.args.items[i];
        if (a->name) err(c, a->line, a->col, "function values don't take keyword arguments");
        check_expr(c, a->value, ft->elems[i]);
        expect_type(c, a->value, ft->elems[i], "argument");
    }
    return ft->elem;
}
/* Check a specialized copy of a generic function as a function of its own,
   in the middle of checking another one: save and restore that one's state. */
static void check_instance_body(Checker *c, FnDecl *inst) {
    FnDecl *fn = c->fn;
    ModuleInfo *mod = c->cur_mod;
    bool in_const = c->in_const;
    int loop_depth = c->loop_depth;
    int unsafe_depth = c->unsafe_depth;
    RegionList regions = c->regions;
    memset(&c->regions, 0, sizeof c->regions);
    Expr *allow = c->allow_result_for;
    LocalList locals = c->locals;
    IntList scopes = c->scopes;
    IntList arenas = c->arenas;
    memset(&c->arenas, 0, sizeof c->arenas);
    LocalList loopvars = c->loopvars;
    memset(&c->locals, 0, sizeof c->locals);
    memset(&c->scopes, 0, sizeof c->scopes);
    memset(&c->loopvars, 0, sizeof c->loopvars);
    c->in_const = false;
    c->allow_result_for = NULL;

    check_fn_body(c, inst);

    vec_free(&c->locals);
    vec_free(&c->scopes);
    vec_free(&c->loopvars);
    vec_free(&c->arenas);
    c->arenas = arenas;
    c->locals = locals;
    c->scopes = scopes;
    c->loopvars = loopvars;
    c->fn = fn;
    c->unsafe_depth = unsafe_depth;
    vec_free(&c->regions);
    c->regions = regions;
    c->in_const = in_const;
    c->loop_depth = loop_depth;
    c->allow_result_for = allow;
    enter_module(c, mod);
}

/* Make (or reuse) the copy of generic function g for these parameter types. */
static FnDecl *instantiate(Checker *c, FnDecl *g, Type **types, Expr *site) {
    for (int i = 0; i < g->instances.len; i++) {
        FnDecl *in = g->instances.items[i];
        bool same = true;
        for (int k = 0; k < g->params.len && same; k++) same = in->params.items[k].local->type == types[k];
        if (same) return in;
    }
    FnDecl *inst = arena_new(c->arena, FnDecl);
    *inst = *g;
    inst->is_generic = false;
    inst->generic_of = g;
    memset(&inst->instances, 0, sizeof inst->instances);
    memset(&inst->self_calls, 0, sizeof inst->self_calls);
    inst->local_count = 0;
    inst->instance_id = g->instances.len + 1;
    inst->body = clone_block(c->arena, &g->body);
    Param *params = arena_alloc(c->arena, sizeof(Param) * (size_t)(g->params.len + 1));
    memcpy(params, g->params.items, sizeof(Param) * (size_t)g->params.len);
    inst->params.items = params;
    inst->params.cap = inst->params.len = g->params.len;
    for (int k = 0; k < g->params.len; k++) {
        Param *p = &inst->params.items[k];
        Local *l = arena_new(c->arena, Local);
        l->name = p->name;
        l->line = p->line;
        l->col = p->col;
        l->type = types[k];
        l->is_var = p->is_var;
        l->is_param = true;
        l->by_ref = p->is_var || types[k]->kind == TY_STRUCT;
        l->id = inst->local_count++;
        p->local = l;
    }
    inst->infer_ret = g->ret_expr == NULL;
    inst->ret = NULL;
    if (g->ret_expr) {
        ModuleInfo *mod = c->cur_mod;
        enter_module(c, g->mod);
        /* T! is a return type: only the other forms are checked as stored values */
        inst->ret = g->ret_expr->kind == TE_RESULT ? resolve_type(c, g->ret_expr) : resolve_value_type(c, g->ret_expr);
        enter_module(c, mod);
    }
    vec_push(&g->instances, inst);
    vec_push(&c->mod->instances, inst);

    int errors = c->diags->errors;
    check_instance_body(c, inst);
    if (!inst->ret) inst->ret = &type_void; /* no eturn value anywhere */
    if (c->diags->errors > errors) {
        StrBuf sb = {0};
        for (int k = 0; k < g->params.len; k++) sb_printf(&sb, "%s%s", k ? ", " : "", types[k]->name);
        diag_note(c->diags, site->line, site->col, "while using %s(%s) here", g->name, sb_cstr(&sb));
        sb_free(&sb);
    }
    return inst;
}

static Expr *mk_name(Checker *c, const char *name, int line, int col);
static Expr *mk_binary(Checker *c, TokenKind op, Expr *l, Expr *r, int line, int col);
static TypeExpr *expr_to_type(Checker *c, Expr *e);
static Type *check_constructor(Checker *c, Expr *e, StructDecl *s);
static void check_stmt(Checker *c, Stmt *s);

/* ---- JSON from and to any type (lib/json.msr) ----
   json.msr's encode / decode are written in Messer over four built-ins that
   only the standard library may call. Each turns a type into ordinary code
   that the checker then checks as if it had been written out:
     __json_encode(v)          of_num(float(v)), of_txt(v), _enc_list(v), ...;
                               a struct: object_of({"f": encode(v.f), ...})
     __json_decode[T](j, path) _dec_int(j, path), _dec_list[E](j, path), ...
     __json_new[S](j, path)    S(f = try _decode_at[F](try _need(j, path, "f"), path + ".f"), ...)
                               for the fields without a default
     __json_patch[S](o, j, p)  if j.has("f"): o.f = try _decode_at[F](j.get("f"), p + ".f")
                               for the fields with one (a statement) */
static Expr *jx_new(Checker *c, ExprKind k, int line, int col) {
    Expr *e = arena_new(c->arena, Expr);
    e->kind = k;
    e->line = line;
    e->col = col;
    return e;
}
static Expr *jx_str(Checker *c, const char *s, int line, int col) {
    Expr *e = jx_new(c, EX_STRING, line, col);
    e->as.str.bytes = s;
    e->as.str.len = (int)strlen(s);
    return e;
}
static void jx_arg(Checker *c, Expr *call, const char *name, Expr *v) {
    Arg a = {0};
    a.name = name ? intern_cstr(name) : NULL;
    a.value = v;
    a.line = v->line;
    a.col = v->col;
    (void)c;
    vec_push(&call->as.call.args, a);
}
static Expr *jx_call(Checker *c, Expr *callee, int line, int col) {
    Expr *e = jx_new(c, EX_CALL, line, col);
    e->as.call.callee = callee;
    return e;
}
static Expr *jx_fn(Checker *c, const char *name, int line, int col) { return jx_call(c, mk_name(c, intern_cstr(name), line, col), line, col); }
/* name[T]( : the type given as itself, not by a name the module might not know */
static Expr *jx_tfn(Checker *c, const char *name, Type *t, int line, int col) {
    Expr *ix = jx_new(c, EX_INDEX, line, col);
    ix->as.index.object = mk_name(c, intern_cstr(name), line, col);
    Expr *ty = mk_name(c, intern_cstr("__resolved"), line, col);
    ty->type = t;
    ix->as.index.index = ty;
    return jx_call(c, ix, line, col);
}
static Expr *jx_field(Checker *c, Expr *o, const char *name) {
    Expr *e = jx_new(c, EX_FIELD, o->line, o->col);
    e->as.field.object = o;
    e->as.field.name = intern_cstr(name);
    return e;
}
static Expr *jx_method(Checker *c, Expr *o, const char *name) { return jx_call(c, jx_field(c, o, name), o->line, o->col); }
static Expr *jx_try(Checker *c, Expr *x) {
    Expr *e = jx_new(c, EX_TRY, x->line, x->col);
    e->as.try_.operand = x;
    return e;
}
static bool jx_is_json(const Type *t) {
    return t && t->kind == TY_STRUCT && t->decl && t->decl->name == intern_cstr("Json") && t->decl->mod && t->decl->mod->is_std;
}
/* the plain name an intrinsic's argument must be (json.msr passes its parameters) */
static const char *jx_param(Checker *c, Expr *call, int i) {
    if (i >= call->as.call.args.len || call->as.call.args.items[i].value->kind != EX_NAME) {
        err(c, call->line, call->col, "this built-in takes plain names");
        return NULL;
    }
    return call->as.call.args.items[i].value->as.name.name;
}
static Type *jx_type_arg(Checker *c, Expr *callee) {
    TypeExpr *te = expr_to_type(c, callee->as.index.index);
    return te ? resolve_value_type(c, te) : &type_error;
}

static Type *check_json_encode(Checker *c, Expr *e) {
    const char *v = jx_param(c, e, 0);
    if (!v) return &type_error;
    Type *t = check_expr(c, e->as.call.args.items[0].value, NULL);
    if (is_error(t)) return &type_error;
    int line = e->line, col = e->col;
    Expr *r = NULL;
    if (t->kind == TY_INT || t->kind == TY_FLOAT) {
        r = jx_fn(c, "of_num", line, col);
        Expr *f = jx_fn(c, "float", line, col);
        jx_arg(c, f, NULL, mk_name(c, v, line, col));
        jx_arg(c, r, NULL, f);
    } else if (t->kind == TY_BOOL || t->kind == TY_TXT) {
        r = jx_fn(c, t->kind == TY_BOOL ? "of_bool" : "of_txt", line, col);
        jx_arg(c, r, NULL, mk_name(c, v, line, col));
    } else if (jx_is_json(t)) {
        r = mk_name(c, v, line, col);
    } else if (t->kind == TY_LIST || t->kind == TY_OPTIONAL || (t->kind == TY_DICT && t->key && (t->key->kind == TY_TXT || t->key->kind == TY_INT))) {
        r = jx_fn(c, t->kind == TY_LIST ? "_enc_list" : t->kind == TY_OPTIONAL ? "_enc_opt" : "_enc_dict", line, col);
        jx_arg(c, r, NULL, mk_name(c, v, line, col));
    } else if (t->kind == TY_STRUCT && t->decl) {
        StructDecl *s = t->decl;
        if (!s->fields.len) {
            r = jx_fn(c, "object", line, col);
        } else {
            Expr *d = jx_new(c, EX_DICT, line, col);
            for (int i = 0; i < s->fields.len; i++) {
                vec_push(&d->as.dict.keys, jx_str(c, s->fields.items[i].name, line, col));
                Expr *enc = jx_fn(c, "encode", line, col);
                jx_arg(c, enc, NULL, jx_field(c, mk_name(c, v, line, col), s->fields.items[i].name));
                vec_push(&d->as.dict.values, enc);
            }
            r = jx_fn(c, "object_of", line, col);
            jx_arg(c, r, NULL, d);
        }
    } else {
        err(c, line, col, "json.encode can't turn %s into JSON (numbers, bool, txt, lists, dicts with txt or int keys, optionals and structs of these can)", t->name);
        return &type_error;
    }
    *e = *r;
    return check_expr(c, e, NULL);
}

static Type *check_json_decode(Checker *c, Expr *e) {
    Type *t = jx_type_arg(c, e->as.call.callee);
    const char *j = jx_param(c, e, 0), *path = jx_param(c, e, 1);
    if (is_error(t) || !j || !path) return &type_error;
    int line = e->line, col = e->col;
    Expr *r = NULL;
    if (t->kind == TY_INT && t->bits == 64 && t->is_signed) r = jx_fn(c, "_dec_int", line, col);
    else if (t->kind == TY_FLOAT && t->bits == 64) r = jx_fn(c, "_dec_num", line, col);
    else if (t->kind == TY_BOOL) r = jx_fn(c, "_dec_bool", line, col);
    else if (t->kind == TY_TXT) r = jx_fn(c, "_dec_txt", line, col);
    else if (jx_is_json(t)) r = jx_fn(c, "_dec_json", line, col);
    else if (t->kind == TY_LIST) r = jx_tfn(c, "_dec_list", t->elem, line, col);
    else if (t->kind == TY_OPTIONAL) r = jx_tfn(c, "_dec_opt", t->elem, line, col);
    else if (t->kind == TY_DICT && t->key && t->key->kind == TY_TXT) r = jx_tfn(c, "_dec_dict", t->elem, line, col);
    else if (t->kind == TY_STRUCT && t->decl) r = jx_tfn(c, "_dec_struct", t, line, col);
    else {
        err(c, line, col, "json.decode can't make %s from JSON (int, float, bool, txt, lists, dicts with txt keys, optionals and structs of these can)", t->name);
        return &type_error;
    }
    jx_arg(c, r, NULL, mk_name(c, j, line, col));
    jx_arg(c, r, NULL, mk_name(c, path, line, col));
    *e = *r;
    return check_expr(c, e, NULL);
}

/* S(...) with the fields that have no default, read from j */
static Type *check_json_new(Checker *c, Expr *e) {
    Type *t = jx_type_arg(c, e->as.call.callee);
    const char *j = jx_param(c, e, 0), *path = jx_param(c, e, 1);
    if (is_error(t) || !j || !path) return &type_error;
    if (t->kind != TY_STRUCT || !t->decl) return &type_error;
    StructDecl *s = t->decl;
    int line = e->line, col = e->col;
    Expr *callee = mk_name(c, intern_cstr("__resolved"), line, col);
    callee->type = &type_void;
    e->as.call.callee = callee;
    memset(&e->as.call.args, 0, sizeof e->as.call.args);
    for (int i = 0; i < s->fields.len; i++) {
        Field *fd = &s->fields.items[i];
        StructDecl *g = s->generic_of ? s->generic_of : s;
        if (i < g->fields.len && g->fields.items[i].default_value) continue;
        Expr *need = jx_fn(c, "_need", line, col);
        jx_arg(c, need, NULL, mk_name(c, j, line, col));
        jx_arg(c, need, NULL, mk_name(c, path, line, col));
        jx_arg(c, need, NULL, jx_str(c, fd->name, line, col));
        Expr *dec = jx_tfn(c, "_decode_at", fd->type, line, col);
        jx_arg(c, dec, NULL, jx_try(c, need));
        jx_arg(c, dec, NULL, mk_binary(c, TOK_PLUS, mk_name(c, path, line, col), jx_str(c, arena_printf(c->arena, ".%s", fd->name), line, col), line, col));
        jx_arg(c, e, fd->name, jx_try(c, dec));
    }
    return check_constructor(c, e, s);
}

/* the statement __json_patch[S](out, j, path): fields with a default, set when j has them */
static bool check_json_patch(Checker *c, Stmt *st) {
    Expr *e = st->as.expr.expr;
    Type *t = jx_type_arg(c, e->as.call.callee);
    const char *o = jx_param(c, e, 0), *j = jx_param(c, e, 1), *path = jx_param(c, e, 2);
    if (is_error(t) || !o || !j || !path || t->kind != TY_STRUCT || !t->decl) return false;
    StructDecl *s = t->decl, *g = s->generic_of ? s->generic_of : s;
    int line = st->line, col = st->col;
    Block body = {0};
    for (int i = 0; i < s->fields.len && i < g->fields.len; i++) {
        if (!g->fields.items[i].default_value) continue;
        Field *fd = &s->fields.items[i];
        Expr *has = jx_method(c, mk_name(c, j, line, col), "has");
        jx_arg(c, has, NULL, jx_str(c, fd->name, line, col));
        Expr *get = jx_method(c, mk_name(c, j, line, col), "get");
        jx_arg(c, get, NULL, jx_str(c, fd->name, line, col));
        Expr *dec = jx_tfn(c, "_decode_at", fd->type, line, col);
        jx_arg(c, dec, NULL, get);
        jx_arg(c, dec, NULL, mk_binary(c, TOK_PLUS, mk_name(c, path, line, col), jx_str(c, arena_printf(c->arena, ".%s", fd->name), line, col), line, col));
        Stmt *set = arena_new(c->arena, Stmt);
        set->kind = ST_ASSIGN;
        set->line = line;
        set->col = col;
        set->as.assign.target = jx_field(c, mk_name(c, o, line, col), fd->name);
        set->as.assign.op = TOK_EQ;
        set->as.assign.value = jx_try(c, dec);
        Stmt *iff = arena_new(c->arena, Stmt);
        iff->kind = ST_IF;
        iff->line = line;
        iff->col = col;
        vec_push(&iff->as.if_.conds, has);
        Block b = {0};
        vec_push(&b, set);
        vec_push(&iff->as.if_.blocks, b);
        vec_push(&body, iff);
    }
    if (!body.len) {
        st->kind = ST_PASS;
        return true;
    }
    Expr *yes = jx_new(c, EX_BOOL, line, col);
    yes->as.bool_lit = true;
    memset(&st->as, 0, sizeof st->as);
    st->kind = ST_IF;
    vec_push(&st->as.if_.conds, yes);
    vec_push(&st->as.if_.blocks, body);
    return true;
}

static bool jx_intrinsic(Checker *c, Expr *callee, const char *name) {
    if (!c->cur_mod || !c->cur_mod->is_std) return false;
    Expr *n = callee->kind == EX_INDEX ? callee->as.index.object : callee;
    return n->kind == EX_NAME && n->as.name.name == intern_cstr(name);
}

static TypeExpr *expr_to_type(Checker *c, Expr *e);
/* Make (or reuse) the copy of fn g[T...](...) for these types. */
static FnDecl *instantiate_typed(Checker *c, FnDecl *g, Type **targs, Expr *site) {
    int nt = g->type_params.len;
    for (int i = 0; i < g->instances.len; i++) {
        FnDecl *in = g->instances.items[i];
        bool same = true;
        for (int k = 0; k < nt && same; k++) same = in->tbindings[k] == targs[k];
        if (same) return in;
    }
    FnDecl *inst = arena_new(c->arena, FnDecl);
    *inst = *g;
    inst->is_generic = false;
    inst->generic_of = g;
    memset(&inst->instances, 0, sizeof inst->instances);
    memset(&inst->self_calls, 0, sizeof inst->self_calls);
    inst->local_count = 0;
    inst->instance_id = g->instances.len + 1;
    inst->tbindings = arena_alloc(c->arena, sizeof(Type *) * (size_t)(nt + 1));
    memcpy(inst->tbindings, targs, sizeof(Type *) * (size_t)nt);
    inst->body = clone_block(c->arena, &g->body);
    Param *params = arena_alloc(c->arena, sizeof(Param) * (size_t)(g->params.len + 1));
    memcpy(params, g->params.items, sizeof(Param) * (size_t)g->params.len);
    inst->params.items = params;
    inst->params.cap = inst->params.len = g->params.len;
    ModuleInfo *mod = c->cur_mod;
    FnDecl *fb = c->fbind;
    StructDecl *tb = c->tbind;
    enter_module(c, g->mod);
    c->fbind = inst;
    c->tbind = NULL;
    for (int k = 0; k < g->params.len; k++) {
        Param *p = &inst->params.items[k];
        Local *l = arena_new(c->arena, Local);
        l->name = p->name;
        l->line = p->line;
        l->col = p->col;
        l->type = p->type_expr ? resolve_value_type(c, p->type_expr) : &type_error;
        l->is_var = p->is_var;
        l->is_param = true;
        l->by_ref = p->is_var || l->type->kind == TY_STRUCT;
        l->id = inst->local_count++;
        p->local = l;
    }
    inst->infer_ret = g->ret_expr == NULL;
    inst->ret = g->ret_expr ? resolve_type(c, g->ret_expr) : NULL;
    vec_push(&g->instances, inst);
    vec_push(&c->mod->instances, inst);
    int errors = c->diags->errors;
    check_instance_body(c, inst);
    c->fbind = fb;
    c->tbind = tb;
    enter_module(c, mod);
    if (!inst->ret) inst->ret = &type_void;
    if (c->diags->errors > errors) {
        StrBuf sb = {0};
        for (int k = 0; k < nt; k++) sb_printf(&sb, "%s%s", k ? ", " : "", targs[k]->name);
        diag_note(c->diags, site->line, site->col, "while using %s[%s] here", g->name, sb_cstr(&sb));
        sb_free(&sb);
    }
    return inst;
}

/* f[int, txt](args): a function with type parameters, its types written out. */
static Type *check_typed_call(Checker *c, Expr *e, FnDecl *g) {
    Expr *ix = e->as.call.callee->as.index.index;
    int n = ix->kind == EX_LIST ? ix->as.list.items.len : 1;
    if (n != g->type_params.len) {
        err(c, ix->line, ix->col, "%s takes %d type%s in brackets, got %d", g->name, g->type_params.len, g->type_params.len == 1 ? "" : "s", n);
        return &type_error;
    }
    Type **targs = arena_alloc(c->arena, sizeof(Type *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        Expr *a = ix->kind == EX_LIST ? ix->as.list.items.items[i] : ix;
        TypeExpr *te = expr_to_type(c, a);
        if (!te) {
            err(c, a->line, a->col, "expected a type here, as in %s[int](...)", g->name);
            return &type_error;
        }
        targs[i] = resolve_value_type(c, te);
        if (is_error(targs[i])) return &type_error;
    }
    e->as.call.callee->type = &type_void;
    FnDecl *inst = instantiate_typed(c, g, targs, e);
    e->as.call.kind = CALL_FN;
    e->as.call.fn = inst;
    check_fn_args(c, e, inst, arena_printf(c->arena, "%s()", g->name), false);
    return inst->ret ? inst->ret : &type_error;
}

/* fn add(a, b): the argument types decide which copy of add is used. */static Type *check_generic_call(Checker *c, Expr *e, FnDecl *g) {
    if (g->type_params.len) {
        StrBuf sb = {0};
        for (int i = 0; i < g->type_params.len; i++) sb_printf(&sb, "%s%s", i ? ", " : "", g->type_params.items[i]);
        err(c, e->line, e->col, "%s needs its type%s in brackets: %s[%s](...)", g->name, g->type_params.len > 1 ? "s" : "", g->name, sb_cstr(&sb));
        sb_free(&sb);
        for (int i = 0; i < e->as.call.args.len; i++) check_expr(c, e->as.call.args.items[i].value, NULL);
        return &type_error;
    }
    int n = e->as.call.args.len;
    if (n != g->params.len) {
        err(c, e->line, e->col, "%s() takes %d argument%s, got %d", g->name, g->params.len, g->params.len == 1 ? "" : "s", n);
        for (int i = 0; i < n; i++) check_expr(c, e->as.call.args.items[i].value, NULL);
        return &type_error;
    }
    Type **types = arena_alloc(c->arena, sizeof(Type *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        Arg *a = &e->as.call.args.items[i];
        Param *p = &g->params.items[i];
        if (a->name) err(c, a->line, a->col, "keyword arguments work with named functions, methods and constructors, not here");
        Type *want = NULL;
        if (p->type_expr) {
            ModuleInfo *mod = c->cur_mod;
            enter_module(c, g->mod);
            want = resolve_value_type(c, p->type_expr);
            enter_module(c, mod);
        }
        Type *t = check_expr(c, a->value, want);
        if (t->kind == TY_PTR) {
            err(c, a->value->line, a->value->col, "raw pointers can only be passed to extern functions");
            t = &type_error;
        }
        if (is_error(t)) return &type_error;
        if (t->kind == TY_VOID) {
            err(c, a->value->line, a->value->col, "this doesn't produce a value to pass to %s()", g->name);
            return &type_error;
        }
        types[i] = want ? want : t;
    }
    FnDecl *inst = instantiate(c, g, types, e);
    e->as.call.kind = CALL_FN;
    e->as.call.fn = inst;
    check_fn_args(c, e, inst, arena_printf(c->arena, "%s()", g->name), true);
    if (!inst->ret) {
        err(c, e->line, e->col, "can't tell what %s() returns while it's still being checked (it calls itself); write its return type: -> T",
            g->name);
        return &type_error;
    }
    return inst->ret;
}

/* alloc[T](n): n zeroed T values of raw memory (unsafe only). */
static Type *check_alloc(Checker *c, Expr *e) {
    Expr *te_expr = e->as.call.callee->as.index.index;
    e->as.call.kind = CALL_BUILTIN;
    e->as.call.builtin = BI_ALLOC;
    if (!c->unsafe_depth) err(c, e->line, e->col, "alloc[T](n) is only available inside an unsafe: block");
    if (te_expr->kind != EX_NAME) {
        err(c, te_expr->line, te_expr->col, "alloc needs a type name, e.g. alloc[u8](1024)");
        return &type_error;
    }
    TypeExpr te = {0};
    te.kind = TE_NAME;
    te.line = te_expr->line;
    te.col = te_expr->col;
    te.name = te_expr->as.name.name;
    te.qualifier = te_expr->as.name.module ? te_expr->as.name.module->name : NULL;
    Type *elem = resolve_value_type(c, &te);
    if (is_error(elem)) return &type_error;
    if (type_is_managed(elem)) {
        err(c, te_expr->line, te_expr->col,
            "alloc[%s] isn't allowed: raw memory holds numbers, bools and structs of them (not reference-counted values)", elem->name);
        return &type_error;
    }
    e->as.call.conv = elem;
    if (e->as.call.args.len != 1) {
        err(c, e->line, e->col, "alloc[%s]() takes one argument: how many values", elem->name);
        for (int i = 0; i < e->as.call.args.len; i++) check_expr(c, e->as.call.args.items[i].value, NULL);
        return &type_error;
    }
    Expr *n = e->as.call.args.items[0].value;
    Type *nt = check_expr(c, n, &type_i64);
    if (!is_error(nt) && nt->kind != TY_INT) err(c, n->line, n->col, "alloc's count must be an integer, not %s", nt->name);
    return ptr_of(elem);
}

/* What Python (and other languages) call these, and where Messer has them. */
static const struct {
    const char *method, *hint;
} txt_hints[] = {
    {"split", "the text module splits text: import text, then text.split(s, \",\") (or text.words(s) for spaces)"},
    {"splitlines", "the text module has it: import text, then text.lines(s)"},
    {"find", "the text module has it: import text, then text.find(s, sub) (none when it isn't there)"},
    {"index", "the text module has it: import text, then text.find(s, sub) (none when it isn't there)"},
    {"count", "the text module has it: import text, then text.count(s, sub)"},
    {"join", "the text module joins a list: import text, then text.join(parts, sep)"},
    {"strip", "Messer calls it trim(): s.trim()"},
    {"startswith", "Messer spells it starts_with: s.starts_with(x)"},
    {"endswith", "Messer spells it ends_with: s.ends_with(x)"},
    {"isdigit", "the text module has it: import text, then text.is_digit(s)"},
    {"isalpha", "the text module has it: import text, then text.is_letter(s)"},
    {"isspace", "the text module has it: import text, then text.is_space(s)"},
    {"reverse", "the text module has it: import text, then text.reverse(s)"},
    {"len", "len is a function: len(s)"},
    {"format", "put values straight into the text: \"{name} is {age}\""},
};

static const char *fn_hint(const char *name) {
    static const struct {
        const char *fn, *hint;
    } hints[] = {
        {"args", "the command line's arguments are sys.args(): import sys"},
        {"argv", "the command line's arguments are sys.args(): import sys"},
        {"str", "txt(x) makes text of a value, or put it in a string: \"{x}\""},
        {"open", "the fs module reads and writes files: import fs, then fs.read(path), fs.read_lines(path), fs.write(path, text)"},
        {"sorted", "sorted() takes a list: sorted(xs), sorted(xs, key=fn(x) => x.age, reverse=true)"},
        {"exit", "return from main to end the program; fn main() -> int: returns the exit code"},
        {"sqrt", "it's in the math module: import math, then math.sqrt(x)"},
        {"floor", "it's in the math module: import math, then math.floor(x)"},
        {"ceil", "it's in the math module: import math, then math.ceil(x)"},
        {"round", "it's in the math module: import math, then math.round(x)"},
        {"pow", "use x ** y (or math.pow(x, y) for floats)"},
        {"list", "write the list itself: [] or [x for x in ...]; a list of a range: [i for i in 0..n]"},
        {"dict", "write the dict itself: {} or {k: v for ...}"},
        {"type", "Messer knows every type while compiling; match on an enum to tell variants apart"},
        {"isinstance", "Messer knows every type while compiling; match on an enum to tell variants apart"},
    };
    for (int i = 0; i < COUNT(hints); i++)
        if (!strcmp(hints[i].fn, name)) return hints[i].hint;
    return NULL;
}

static StructDecl *infer_instance(Checker *c, Expr *e, StructDecl *g);
static TypeExpr *expr_to_type(Checker *c, Expr *e);
static Type *check_call(Checker *c, Expr *e) {
    Expr *callee = e->as.call.callee;
    if (e->as.call.type_arg) { /* channel[T](): a new, empty channel */
        callee->type = &type_void;
        Type *elem = resolve_value_type(c, e->as.call.type_arg);
        if (e->as.call.args.len) err(c, e->line, e->col, "channel[T]() takes no arguments");
        if (is_error(elem)) return &type_error;
        e->as.call.kind = CALL_BUILTIN;
        e->as.call.builtin = BI_CHAN_NEW;
        return chan_of(elem);
    }
    qualify(c, callee); /* geometry.area(...) */
    if (callee->kind == EX_NAME && jx_intrinsic(c, callee, "__json_encode")) return check_json_encode(c, e);
    if (callee->kind == EX_INDEX && jx_intrinsic(c, callee, "__json_decode")) return check_json_decode(c, e);
    if (callee->kind == EX_INDEX && jx_intrinsic(c, callee, "__json_new")) return check_json_new(c, e);

    if (callee->kind == EX_NAME) {
        Resolved r = resolve_ref(c, callee);
        store_resolved(callee, r);
        callee->type = &type_void;
        switch (r.ref) {
        case REF_FN:
            if (r.fn->is_generic) return check_generic_call(c, e, r.fn);
            e->as.call.kind = CALL_FN;
            e->as.call.fn = r.fn;
            check_fn_args(c, e, r.fn, arena_printf(c->arena, "%s()", r.fn->name), false);
            return r.fn->ret ? r.fn->ret : &type_error;
        case REF_METHOD:
            e->as.call.kind = CALL_METHOD;
            e->as.call.fn = r.fn;
            e->as.call.receiver = NULL;
            check_fn_args(c, e, r.fn, arena_printf(c->arena, "%s()", r.fn->name), false);
            record_method_call(c, e, r.fn, NULL);
            return r.fn->ret ? r.fn->ret : &type_error;
        case REF_STRUCT:
            if (c->in_const) {
                err(c, e->line, e->col, "constants can only hold numbers, bools and txt (for now)");
                return &type_error;
            }
            if (r.strukt->type_params.len) { /* Box(5) / Heap() where Heap[int] is expected */
                StructDecl *inst = infer_instance(c, e, r.strukt);
                if (!inst) return &type_error;
                return check_constructor(c, e, inst);
            }
            return check_constructor(c, e, r.strukt);
        case REF_BUILTIN:
            return check_builtin(c, e, r.builtin, NULL);
        case REF_TYPE:
            return check_convert(c, e, r.conv);
        case REF_MODULE:
            err(c, callee->line, callee->col, "'%s' is a module, not a function", callee->as.name.name);
            return &type_error;
        case REF_ENUM:
            err(c, callee->line, callee->col, "'%s' is an enum; make a value with %s.<variant>",
                callee->as.name.name, callee->as.name.name);
            return &type_error;
        case REF_LOCAL:
            if (r.local->type->kind == TY_FN) {
                check_expr(c, callee, NULL);
                return check_value_call(c, e, r.local->type);
            }
            err(c, callee->line, callee->col, "'%s' is a variable, not a function", callee->as.name.name);
            return &type_error;
        case REF_FIELD:
        case REF_SELF:
        case REF_CONST:
            err(c, callee->line, callee->col, "'%s' is not a function", callee->as.name.name);
            return &type_error;
        case REF_NONE:
            if (callee->as.name.module) {
                err(c, callee->line, callee->col, "module %s has no '%s'", callee->as.name.module->name, callee->as.name.name);
            } else {
                err(c, callee->line, callee->col, "undefined function '%s'", callee->as.name.name);
                const char *hint = fn_hint(callee->as.name.name);
                if (hint) diag_note(c->diags, callee->line, callee->col, "%s", hint);
            }
            for (int i = 0; i < e->as.call.args.len; i++) check_expr(c, e->as.call.args.items[i].value, NULL);
            return &type_error;
        }
    }

    if (callee->kind == EX_FIELD) {
        Expr *obj = callee->as.field.object;
        const char *name = callee->as.field.name;
        callee->type = &type_void;
        if (obj->kind == EX_RANGE && name == c->n_step) {
            err(c, e->line, e->col, "ranges with .step() can only be used in for loops (for now)");
            return &type_error;
        }
        qualify(c, obj); /* geometry.Shape.Circle(...) */
        if (obj->kind == EX_NAME) {
            Resolved r = resolve_ref(c, obj);
            if (r.ref == REF_STRUCT) {
                err(c, e->line, e->col, "calling functions on a type (%s.%s()) isn't supported yet", r.strukt->name, name);
                return &type_error;
            }
            if (r.ref == REF_ENUM) {
                store_resolved(obj, r);
                obj->type = &type_void;
                return check_variant_call(c, e, r.conv->enum_decl, name);
            }
        }
        Type *ot = check_expr(c, obj, NULL);
        if (is_error(ot)) {
            for (int i = 0; i < e->as.call.args.len; i++) check_expr(c, e->as.call.args.items[i].value, NULL);
            return &type_error;
        }
        if (ot->kind == TY_STRUCT) {
            FnDecl *m = find_method(ot->decl, name);
            int fi = find_field(ot->decl, name);
            if (!m && fi >= 0 && ot->decl->fields.items[fi].type->kind == TY_FN) { /* a field holding a function */
                check_expr(c, callee, NULL);
                return check_value_call(c, e, ot->decl->fields.items[fi].type);
            }
            if (!m) {
                if (fi >= 0)
                    err(c, callee->line, callee->col, "'%s' is a field of %s, not a method", name, ot->name);
                else
                    err(c, callee->line, callee->col, "%s has no method '%s'", ot->name, name);
                return &type_error;
            }
            e->as.call.kind = CALL_METHOD;
            e->as.call.fn = m;
            e->as.call.receiver = obj;
            check_fn_args(c, e, m, arena_printf(c->arena, "%s.%s()", ot->name, name), false);
            record_method_call(c, e, m, obj);
            return m->ret ? m->ret : &type_error;
        }
        if (ot->kind == TY_INTERFACE) {
            IfaceDecl *id = ot->iface;
            FnDecl *m = NULL;
            for (int i = 0; i < id->methods.len; i++)
                if (id->methods.items[i]->name == name) m = id->methods.items[i];
            if (!m) {
                err(c, callee->line, callee->col, "%s has no method '%s'", id->name, name);
                return &type_error;
            }
            e->as.call.kind = CALL_IFACE;
            e->as.call.fn = m;
            e->as.call.receiver = obj;
            check_fn_args(c, e, m, arena_printf(c->arena, "%s.%s()", id->name, name), false);
            return m->ret ? m->ret : &type_error;
        }
        if (ot->kind == TY_TASK) { /* t.wait(): the result, once the task is done; t.done(): whether it is */
            bool is_done = name == intern_cstr("done");
            if (name != intern_cstr("wait") && !is_done) {
                err(c, callee->line, callee->col, "tasks have two methods, wait() and done()");
                return &type_error;
            }
            if (e->as.call.args.len) err(c, e->line, e->col, is_done ? "done() takes no arguments" : "wait() takes no arguments");
            e->as.call.kind = CALL_BUILTIN;
            e->as.call.builtin = is_done ? BI_DONE : BI_WAIT;
            e->as.call.receiver = obj;
            return is_done ? &type_bool : ot->elem;
        }
        if (ot->kind == TY_CHAN) { /* ch.send(v), ch.recv(), ch.close() */
            e->as.call.kind = CALL_BUILTIN;
            e->as.call.receiver = obj;
            int n = e->as.call.args.len;
            if (name == intern_cstr("send")) {
                e->as.call.builtin = BI_SEND;
                check_args_count(c, e, 1, 1, "send()");
                if (n == 1) expect_type(c, e->as.call.args.items[0].value, (arg_type(c, e, 0, ot->elem), ot->elem), "value sent");
                region_spoil_all(c); /* the value leaves the loop's memory for another thread */
                if (c->arenas.len && type_is_managed(ot->elem)) { /* ... and must outlive a with-arena block */
                    Local *root;
                    bool self_rooted;
                    const char *rname;
                    mutability(c, obj, &root, &self_rooted, &rname);
                    if (arena_outer(c, root, self_rooted)) arena_error(c, rname, obj->line, obj->col, "send() on");
                }
                return &type_void;
            }
            if (name == intern_cstr("recv")) {
                e->as.call.builtin = BI_RECV;
                check_args_count(c, e, 0, 0, "recv()");
                return option_of(ot->elem);
            }
            if (name == intern_cstr("close")) {
                e->as.call.builtin = BI_CLOSE;
                check_args_count(c, e, 0, 0, "close()");
                return &type_void;
            }
            err(c, callee->line, callee->col, "channels have send(v), recv() and close(), not '%s'", name);
            return &type_error;
        }
        if (ot->kind == TY_LIST || ot->kind == TY_DICT) {
            bool is_dict = ot->kind == TY_DICT;
            int count = is_dict ? COUNT(dict_methods) : COUNT(list_methods);
            for (int i = 0; i < count; i++) {
                const char *mname = is_dict ? dict_methods[i].name : list_methods[i].name;
                bool mutating = is_dict ? dict_methods[i].mutating : list_methods[i].mutating;
                Builtin mb = is_dict ? dict_methods[i].builtin : list_methods[i].builtin;
                if (intern_cstr(mname) != name) continue;
                if (mutating) {
                    Local *root;
                    bool self_rooted;
                    const char *rname;
                    Mutability m = mutability(c, obj, &root, &self_rooted, &rname);
                    if (m != MUT_YES)
                        explain_immutable(c, m, rname ? rname : "", obj->line, obj->col,
                                          arena_printf(c->arena, "call '%s()' on", name));
                    if (self_rooted && c->fn) c->fn->writes_self = true;
                    region_escape(c, root, self_rooted, NULL);
                    if (arena_outer(c, root, self_rooted)) arena_error(c, rname, obj->line, obj->col, arena_printf(c->arena, "call '%s()' on", name));
                    e->as.call.has_var_arg = true;
                }
                return check_builtin(c, e, mb, obj);
            }
            err(c, callee->line, callee->col, "%s have no method '%s'", is_dict ? "dicts" : "lists", name);
            if (!is_dict) {
                const char *hint = name == intern_cstr("extend")  ? "add a whole list with +=: xs += ys"
                                   : name == intern_cstr("remove") ? "take an element out by position: xs.pop(i)"
                                   : name == intern_cstr("index")  ? "find a position with a loop: for i, x in enumerate(xs): ..."
                                   : name == intern_cstr("count")  ? "count with a comprehension: len([x for x in xs if x == v])"
                                   : name == intern_cstr("copy")   ? "lists are values: ys = xs is already a copy"
                                                                   : NULL;
                if (hint) diag_note(c->diags, callee->line, callee->col, "%s", hint);
            } else if (name == intern_cstr("pop")) {
                diag_note(c->diags, callee->line, callee->col, "take a key out with d.remove(k) (it says whether it was there)");
            }
            return &type_error;
        }
        if (ot->kind == TY_TXT) {
            for (int i = 0; i < COUNT(txt_methods); i++)
                if (intern_cstr(txt_methods[i].name) == name) return check_builtin(c, e, txt_methods[i].builtin, obj);
            err(c, callee->line, callee->col, "txt has no method '%s'", name);
            for (int i = 0; i < COUNT(txt_hints); i++)
                if (!strcmp(txt_hints[i].method, name)) {
                    diag_note(c->diags, callee->line, callee->col, "%s", txt_hints[i].hint);
                    break;
                }
            return &type_error;
        }
        err(c, callee->line, callee->col, "%s has no method '%s'", ot->name, name);
        return &type_error;
    }

    if (callee->kind == EX_INDEX) { /* decode[Player](j), json.decode[Player](j) */
        Expr *o = callee->as.index.object;
        FnDecl *tf = NULL;
        if (o->kind == EX_NAME && !find_local(c, o->as.name.name)) {
            Resolved fr = resolve_ref(c, o);
            if (fr.ref == REF_FN) tf = fr.fn;
        } else if (o->kind == EX_FIELD && o->as.field.object->kind == EX_NAME && !find_local(c, o->as.field.object->as.name.name) &&
                   resolve_ref(c, o->as.field.object).ref == REF_MODULE) {
            Resolved q = resolve_ref(c, o->as.field.object);
            Resolved fr = lookup_member(c, q.module, o->as.field.name, o->line, o->col);
            if (fr.ref == REF_FN) tf = fr.fn;
        }
        if (tf && tf->type_params.len) return check_typed_call(c, e, tf);
        if (tf) {
            err(c, callee->line, callee->col, "%s() doesn't take types in brackets", tf->name);
            return &type_error;
        }
    }
    if (callee->kind == EX_INDEX) { /* Heap[int](...), geometry.Box[float](...) */        Expr *o = callee->as.index.object;
        StructDecl *gs = NULL;
        if (o->kind == EX_NAME && !find_local(c, o->as.name.name)) {
            Resolved gr = resolve_ref(c, o);
            if (gr.ref == REF_STRUCT) gs = gr.strukt;
        } else if (o->kind == EX_FIELD && o->as.field.object->kind == EX_NAME && !find_local(c, o->as.field.object->as.name.name) &&
                   resolve_ref(c, o->as.field.object).ref == REF_MODULE) {
            Resolved q = resolve_ref(c, o->as.field.object);
            Type *b = lookup_type(c, q.module, o->as.field.name);
            if (b && b->kind == TY_STRUCT) gs = b->decl;
        }
        if (gs && !gs->type_params.len) {
            err(c, callee->line, callee->col, "'%s' doesn't take type arguments", gs->name);
            return &type_error;
        }
        if (gs) {
            TypeExpr *te = expr_to_type(c, callee);
            Type *it = te ? resolve_value_type(c, te) : NULL;
            if (!te) err(c, callee->line, callee->col, "write the types %s holds here, as in %s[int]", gs->name, gs->name);
            callee->type = &type_void;
            if (!it || is_error(it)) return &type_error;
            return check_constructor(c, e, it->decl);
        }
    }
    if (callee->kind == EX_INDEX && callee->as.index.object->kind == EX_NAME &&
        callee->as.index.object->as.name.name == intern_cstr("alloc") && !find_local(c, intern_cstr("alloc")))
        return check_alloc(c, e);

    Type *ct = check_expr(c, callee, NULL); /* make_adder(2)(3) */
    if (ct->kind == TY_FN) return check_value_call(c, e, ct);
    if (!is_error(ct)) err(c, e->line, e->col, "this can't be called");
    return &type_error;
}

static bool script_declares(Checker *c, const char *name);

static Type *check_name(Checker *c, Expr *e) {
    Resolved r = resolve_ref(c, e);
    store_resolved(e, r);
    switch (r.ref) {
    case REF_LOCAL:
        return r.local->type;
    case REF_SELF:
        return r.strukt->type;
    case REF_FIELD:
        return r.strukt->fields.items[r.field].type;
    case REF_CONST:
        check_const(c, r.cnst);
        return r.cnst->type ? r.cnst->type : &type_error;
    case REF_FN: { /* a named function used as a value */
        FnDecl *fn = r.fn;
        if (fn->is_generic) {
            err(c, e->line, e->col, "'%s' is generic, so it has no single type; wrap it: fn(x: int) => %s(x)", fn->name, fn->name);
            return &type_error;
        }
        Type *ps[64];
        int n = fn->params.len < 64 ? fn->params.len : 64;
        for (int i = 0; i < n; i++) {
            if (fn->params.items[i].is_var) {
                err(c, e->line, e->col, "'%s' takes a var parameter, so it can't be used as a value", fn->name);
                return &type_error;
            }
            ps[i] = fn->params.items[i].local ? fn->params.items[i].local->type : &type_error;
            if (is_error(ps[i])) return &type_error;
        }
        bool have = false;
        for (int i = 0; i < fn_values.len; i++) have |= fn_values.items[i] == fn;
        if (!have) vec_push(&fn_values, fn);
        return fn_type_of(ps, n, fn->ret ? fn->ret : &type_void);
    }
    case REF_METHOD:
    case REF_BUILTIN:
        err(c, e->line, e->col, "'%s' is a function; call it with %s(...), or wrap it in a lambda to pass it around",
            e->as.name.name, e->as.name.name);
        return &type_error;
    case REF_STRUCT:
    case REF_TYPE:
    case REF_ENUM:
        err(c, e->line, e->col, "'%s' is a type, not a value", e->as.name.name);
        return &type_error;
    case REF_MODULE:
        err(c, e->line, e->col, "'%s' is a module; use one of its names, e.g. %s.something", e->as.name.name, e->as.name.name);
        return &type_error;
    case REF_NONE:
        break;
    }
    if (e->as.name.module) {
        err(c, e->line, e->col, "module %s has no '%s'", e->as.name.module->name, e->as.name.name);
        return &type_error;
    }
    if (c->lambda && c->lambda->outer_fn && c->lambda->outer_fn->owner && find_field(c->lambda->outer_fn->owner, e->as.name.name) >= 0)
        err(c, e->line, e->col, "lambdas can't use the fields of self yet; copy '%s' into a variable first", e->as.name.name);
    else if (e->as.name.name == c->n_self)
        err(c, e->line, e->col, "'self' only exists inside methods");
    else if (e->as.name.name == intern_cstr("True") || e->as.name.name == intern_cstr("False"))
        err(c, e->line, e->col, "undefined name '%s' (Messer writes true and false in lowercase)", e->as.name.name);
    else if (e->as.name.name == intern_cstr("None"))
        err(c, e->line, e->col, "undefined name 'None' (Messer writes none in lowercase)");
    else if (c->fn && !c->fn->is_script && script_declares(c, e->as.name.name)) {
        err(c, e->line, e->col, "undefined name '%s': top-level variables belong to the script, not to functions", e->as.name.name);
        diag_note(c->diags, e->line, e->col, "make it a constant (const %s = ...) to use it everywhere, or pass it as a parameter",
                  e->as.name.name);
    } else
        err(c, e->line, e->col, "undefined name '%s'", e->as.name.name);
    return &type_error;
}

/* Does the main file's top-level code declare a variable with this name? */
static bool script_declares(Checker *c, const char *name) {
    Block *b = &c->mod->script;
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        if (s->kind == ST_LET && s->as.let.name == name) return true;
        if (s->kind == ST_ASSIGN && s->as.assign.op == TOK_EQ && s->as.assign.target->kind == EX_NAME &&
            s->as.assign.target->as.name.name == name)
            return true;
    }
    return false;
}

static bool fn_can_fail(Checker *c) {
    FnDecl *fn = c->fn;
    return fn && ((fn->ret && fn->ret->kind == TY_RESULT) || fn->is_script || fn == c->mod->main);
}

static Type *check_expr_inner(Checker *c, Expr *e, Type *expected);

/* Every expression: raw pointers only inside unsafe, and never inside other values. */
static Type *check_expr(Checker *c, Expr *e, Type *expected) {
    Type *t = check_expr_inner(c, e, expected);
    if (!t) return t;
    if (t->kind == TY_PTR && !c->unsafe_depth) {
        err(c, e->line, e->col, "raw pointers (%s) can only be used inside an unsafe: block", t->name);
        return set(e, &type_error);
    }
    if (ptr_nested(t)) {
        err(c, e->line, e->col, "raw pointers can't be stored in lists, dicts, tuples, optionals or functions (%s)", t->name);
        return set(e, &type_error);
    }
    return t;
}

/* Could evaluating e once or several times differ? (Literals, names, fields,
   operators, constructors and list/tuple literals of those can't.) */
static bool repeatable_in(Checker *c, const Expr *e) {
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_NONE: case EX_STRING: case EX_NAME: return true;
    case EX_FIELD: return repeatable_in(c, e->as.field.object);
    case EX_UNARY: return repeatable_in(c, e->as.unary.operand);
    case EX_BINARY: return repeatable_in(c, e->as.binary.left) && repeatable_in(c, e->as.binary.right);
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (!repeatable_in(c, e->as.list.items.items[i])) return false;
        return true;
    case EX_CALL: { /* Point(1, 2), Shape.Circle(r): a constructor makes the same value each time */
        const Expr *f = e->as.call.callee;
        bool ctor = false;
        if (c && f && f->kind == EX_NAME && !f->as.name.module) ctor = resolve(c, f->as.name.name).ref == REF_STRUCT;
        if (c && f && f->kind == EX_FIELD && f->as.field.object->kind == EX_NAME && !f->as.field.object->as.name.module)
            ctor = resolve(c, f->as.field.object->as.name.name).ref == REF_ENUM;
        if (!ctor) return false;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (!repeatable_in(c, e->as.call.args.items[i].value)) return false;
        return true;
    }
    default: return false;
    }
}
static bool repeatable(const Expr *e) { return repeatable_in(NULL, e); }

/* [x] * n (or n * [x]): rewritten in place to [x for _ in 0..n], which fills
   the list in one go. Returns 1 if it rewrote e, 2 if it reported an error. */
static int repeat_list(Checker *c, Expr *e) {
    Expr *l = e->as.binary.left, *r = e->as.binary.right;
    Expr *lst = l->kind == EX_LIST ? l : r->kind == EX_LIST ? r : NULL;
    Expr *n = lst == l ? r : l;
    if (!lst || n->kind == EX_LIST) return 0;
    if (lst->as.list.items.len != 1) {
        err(c, lst->line, lst->col, "only a one-element list can be repeated with *, as in [0] * n");
        diag_note(c->diags, lst->line, lst->col, "for longer ones, use a comprehension, e.g. [xs[i %% len(xs)] for i in 0..n * len(xs)]");
        return 2;
    }
    Expr *x = lst->as.list.items.items[0];
    if (!repeatable_in(c, x)) {
        err(c, x->line, x->col, "[value] * n needs a plain value (no calls), since each element gets its own copy");
        diag_note(c->diags, x->line, x->col, "to run it once per element, write a comprehension: [value for _ in 0..n]");
        return 2;
    }
    Expr *zero = arena_new(c->arena, Expr);
    zero->kind = EX_INT;
    zero->line = n->line;
    zero->col = n->col;
    Expr *range = arena_new(c->arena, Expr);
    range->kind = EX_RANGE;
    range->line = n->line;
    range->col = n->col;
    range->as.range.lo = zero;
    range->as.range.hi = n;
    CompClause cl = {0};
    cl.var = intern_cstr("_");
    cl.line = e->line;
    cl.col = e->col;
    cl.expr = range;
    int line = e->line, col = e->col;
    memset(e, 0, sizeof *e);
    e->kind = EX_COMP;
    e->line = line;
    e->col = col;
    e->as.comp.elem = x;
    vec_push(&e->as.comp.clauses, cl);
    return 1;
}

/* sorted(xs, key=f, reverse=true), when nothing else is called sorted:
   rewritten in place to a value block { var __sN = xs; __sN.sort(key=f,
   reverse=true) } whose value is __sN (a copy only if xs is still used). */
static bool rewrite_sorted(Checker *c, Expr *e) {
    static int counter;
    Expr *callee = e->as.call.callee;
    if (!callee || callee->kind != EX_NAME || callee->as.name.name != intern_cstr("sorted") || callee->as.name.module ||
        resolve(c, callee->as.name.name).ref != REF_NONE)
        return false;
    int n = e->as.call.args.len;
    if (n < 1 || e->as.call.args.items[0].name) {
        err(c, e->line, e->col, "sorted() takes a list, then key= and reverse= if wanted: sorted(xs, key=fn(x) => x.age)");
        return false;
    }
    const char *name = intern_cstr(arena_printf(c->arena, "__s%d", ++counter));
    Stmt *let = arena_new(c->arena, Stmt);
    let->kind = ST_LET;
    let->line = e->line;
    let->col = e->col;
    let->as.let.name = name;
    let->as.let.name_line = e->line;
    let->as.let.name_col = e->col;
    let->as.let.is_var = true;
    let->as.let.init = e->as.call.args.items[0].value;
    Expr *ref = arena_new(c->arena, Expr);
    ref->kind = EX_NAME;
    ref->line = e->line;
    ref->col = e->col;
    ref->as.name.name = name;
    Expr *field = arena_new(c->arena, Expr);
    field->kind = EX_FIELD;
    field->line = e->line;
    field->col = e->col;
    field->as.field.object = ref;
    field->as.field.name = intern_cstr("sort");
    Expr *call = arena_new(c->arena, Expr);
    call->kind = EX_CALL;
    call->line = e->line;
    call->col = e->col;
    call->as.call.callee = field;
    for (int i = 1; i < n; i++) vec_push(&call->as.call.args, e->as.call.args.items[i]);
    Stmt *sort = arena_new(c->arena, Stmt);
    sort->kind = ST_EXPR;
    sort->line = e->line;
    sort->col = e->col;
    sort->as.expr.expr = call;
    Block *loop = arena_new(c->arena, Block);
    vec_push(loop, let);
    vec_push(loop, sort);
    int line = e->line, col = e->col;
    memset(e, 0, sizeof *e);
    e->kind = EX_COMP;
    e->line = line;
    e->col = col;
    e->as.comp.is_value = true;
    e->as.comp.loop = loop; /* checked by the EX_COMP case (block, not except) */
    return true;
}

/* (d1, n1) < (d2, n2): element by element, the first difference decides
   (a[0] < b[0] or (a[0] == b[0] and a[1] < b[1]) ...). The operands are
   read more than once, so they must be plain reads. Returns 1 when e was
   rewritten (to be checked again), 2 after an error, 0 if not a case. */
static Expr *mk_name(Checker *c, const char *name, int line, int col);
static void block_insert(Block *b, int i, Stmt *s);
static bool plain_read(const Expr *e) {
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_STRING: case EX_NAME: return true;
    case EX_FIELD: return plain_read(e->as.field.object);
    case EX_INDEX: return plain_read(e->as.index.object) && plain_read(e->as.index.index);
    case EX_UNARY: return plain_read(e->as.unary.operand);
    case EX_BINARY: return e->as.binary.op != TOK_AND && e->as.binary.op != TOK_OR && plain_read(e->as.binary.left) && plain_read(e->as.binary.right);
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (!plain_read(e->as.list.items.items[i])) return false;
        return true;
    default: return false;
    }
}

static Expr *tuple_part(Checker *c, Expr *t, int k) {
    if (t->kind == EX_TUPLE) return clone_expression(c->arena, t->as.list.items.items[k]);
    Expr *ix = arena_new(c->arena, Expr);
    ix->kind = EX_INT;
    ix->line = t->line;
    ix->col = t->col;
    ix->as.int_lit.value = (uint64_t)k;
    Expr *p = arena_new(c->arena, Expr);
    p->kind = EX_INDEX;
    p->line = t->line;
    p->col = t->col;
    p->as.index.object = clone_expression(c->arena, t);
    p->as.index.index = ix;
    return p;
}

static Expr *mk_binary(Checker *c, TokenKind op, Expr *l, Expr *r, int line, int col) {
    Expr *b = arena_new(c->arena, Expr);
    b->kind = EX_BINARY;
    b->line = line;
    b->col = col;
    b->as.binary.op = op;
    b->as.binary.left = l;
    b->as.binary.right = r;
    return b;
}

static int tuple_compare(Checker *c, Expr *e, TokenKind op, Expr *l, Expr *r) {
    Type *t = l->type;
    for (int k = 0; k < t->nelems; k++)
        if (!type_is_orderable(t->elems[k]) && t->elems[k]->kind != TY_TUPLE) {
            err(c, e->line, e->col, "tuples are ordered element by element, but %s has no order", t->elems[k]->name);
            return 2;
        }
    if (!plain_read(l) || !plain_read(r)) {
        err(c, e->line, e->col, "compare tuples held in variables or elements (each is read more than once)");
        return 2;
    }
    if (op == TOK_GT || op == TOK_GE) { /* a > b is b < a */
        Expr *s = l;
        l = r;
        r = s;
        op = op == TOK_GT ? TOK_LT : TOK_LE;
    }
    int n = t->nelems, line = e->line, col = e->col;
    Expr *acc = mk_binary(c, op, tuple_part(c, l, n - 1), tuple_part(c, r, n - 1), line, col);
    for (int k = n - 2; k >= 0; k--) {
        Expr *lt = mk_binary(c, TOK_LT, tuple_part(c, l, k), tuple_part(c, r, k), line, col);
        Expr *eq = mk_binary(c, TOK_EQEQ, tuple_part(c, l, k), tuple_part(c, r, k), line, col);
        acc = mk_binary(c, TOK_OR, lt, mk_binary(c, TOK_AND, eq, acc, line, col), line, col);
    }
    *e = *acc;
    return 1;
}

/* xs.sort() of tuples: stable sorts by each element, last to first, give the
   element-by-element order (run before the statement is checked). */
static void sort_tuples(Checker *c, Block *b, int i) {
    Stmt *s = b->items[i];
    if (s->kind != ST_EXPR || s->except || s->as.expr.expr->kind != EX_CALL) return;
    Expr *call = s->as.expr.expr, *f = call->as.call.callee;
    if (!f || f->kind != EX_FIELD || f->as.field.name != intern_cstr("sort") || f->as.field.object->kind != EX_NAME) return;
    for (int k = 0; k < call->as.call.args.len; k++)
        if (call->as.call.args.items[k].name != intern_cstr("reverse")) return; /* a key of its own: as written */
    Resolved r = resolve(c, f->as.field.object->as.name.name);
    Type *lt = r.ref == REF_LOCAL ? r.local->type : r.ref == REF_FIELD ? r.strukt->fields.items[r.field].type : NULL;
    if (!lt || lt->kind != TY_LIST || lt->elem->kind != TY_TUPLE) return;
    Type *t = lt->elem;
    for (int k = 0; k < t->nelems; k++)
        if (!type_is_orderable(t->elems[k])) return; /* sort() reports it */
    int line = s->line, col = s->col;
    for (int k = t->nelems - 1; k >= 0; k--) {
        Expr *lam = arena_new(c->arena, Expr); /* fn(__t) => __t[k] */
        lam->kind = EX_LAMBDA;
        lam->line = line;
        lam->col = col;
        Param prm = {0};
        prm.name = intern_cstr("__t");
        prm.line = line;
        prm.col = col;
        vec_push(&lam->as.lambda.params, prm);
        Expr *ix = arena_new(c->arena, Expr);
        ix->kind = EX_INT;
        ix->line = line;
        ix->col = col;
        ix->as.int_lit.value = (uint64_t)k;
        Expr *body = arena_new(c->arena, Expr);
        body->kind = EX_INDEX;
        body->line = line;
        body->col = col;
        body->as.index.object = mk_name(c, prm.name, line, col);
        body->as.index.index = ix;
        lam->as.lambda.body = body;
        Expr *nc = arena_new(c->arena, Expr);
        *nc = *call;
        memset(&nc->as.call.args, 0, sizeof nc->as.call.args);
        nc->as.call.callee = clone_expression(c->arena, f);
        for (int a = 0; a < call->as.call.args.len; a++) vec_push(&nc->as.call.args, call->as.call.args.items[a]);
        Arg ka = {0};
        ka.name = intern_cstr("key");
        ka.value = lam;
        ka.line = line;
        ka.col = col;
        vec_push(&nc->as.call.args, ka);
        Stmt *ns = arena_new(c->arena, Stmt);
        *ns = *s;
        ns->as.expr.expr = nc;
        if (k == t->nelems - 1) b->items[i] = ns;
        else block_insert(b, i + (t->nelems - 1 - k), ns);
    }
}

/* max(xs) / min(xs) of one list: a value block { __xsN = xs; var __mN =
   __xsN[0]; for __vN in __xsN: if __vN > __mN: __mN = __vN } (an empty
   list panics at [0], as Python's max([]) fails). */
static Expr *mk_name(Checker *c, const char *name, int line, int col) {
    Expr *e = arena_new(c->arena, Expr);
    e->kind = EX_NAME;
    e->line = line;
    e->col = col;
    e->as.name.name = name;
    return e;
}

static Stmt *mk_let(Checker *c, const char *name, bool is_var, Expr *init, int line, int col) {
    Stmt *s = arena_new(c->arena, Stmt);
    s->kind = ST_LET;
    s->line = line;
    s->col = col;
    s->as.let.name = name;
    s->as.let.name_line = line;
    s->as.let.name_col = col;
    s->as.let.is_var = is_var;
    s->as.let.init = init;
    return s;
}

static bool rewrite_minmax(Checker *c, Expr *e) {
    static int counter;
    Expr *callee = e->as.call.callee;
    if (!callee || callee->kind != EX_NAME || callee->as.name.module || e->as.call.args.len != 1 || e->as.call.args.items[0].name)
        return false;
    bool is_max = callee->as.name.name == intern_cstr("max");
    if (!is_max && callee->as.name.name != intern_cstr("min")) return false;
    if (resolve(c, callee->as.name.name).ref != REF_BUILTIN) return false;
    int line = e->line, col = e->col, k = ++counter;
    const char *xs = intern_cstr(arena_printf(c->arena, "__xs%d", k)), *m = intern_cstr(arena_printf(c->arena, "__mm%d", k)),
               *v = intern_cstr(arena_printf(c->arena, "__v%d", k));
    Expr *zero = arena_new(c->arena, Expr);
    zero->kind = EX_INT;
    zero->line = line;
    zero->col = col;
    Expr *first = arena_new(c->arena, Expr);
    first->kind = EX_INDEX;
    first->line = line;
    first->col = col;
    first->as.index.object = mk_name(c, xs, line, col);
    first->as.index.index = zero;
    Expr *cmp = arena_new(c->arena, Expr);
    cmp->kind = EX_BINARY;
    cmp->line = line;
    cmp->col = col;
    cmp->as.binary.op = is_max ? TOK_GT : TOK_LT;
    cmp->as.binary.left = mk_name(c, v, line, col);
    cmp->as.binary.right = mk_name(c, m, line, col);
    Stmt *set = arena_new(c->arena, Stmt);
    set->kind = ST_ASSIGN;
    set->line = line;
    set->col = col;
    set->as.assign.target = mk_name(c, m, line, col);
    set->as.assign.op = TOK_EQ;
    set->as.assign.value = mk_name(c, v, line, col);
    Stmt *iff = arena_new(c->arena, Stmt);
    iff->kind = ST_IF;
    iff->line = line;
    iff->col = col;
    vec_push(&iff->as.if_.conds, cmp);
    Block then = {0};
    vec_push(&then, set);
    vec_push(&iff->as.if_.blocks, then);
    Stmt *loop = arena_new(c->arena, Stmt);
    loop->kind = ST_FOR;
    loop->line = line;
    loop->col = col;
    loop->as.for_.var = v;
    loop->as.for_.var_line = line;
    loop->as.for_.var_col = col;
    loop->as.for_.iter = mk_name(c, xs, line, col);
    loop->as.for_.synthetic = true;
    vec_push(&loop->as.for_.body, iff);
    Block *b = arena_new(c->arena, Block);
    vec_push(b, mk_let(c, xs, false, e->as.call.args.items[0].value, line, col));
    vec_push(b, mk_let(c, m, true, first, line, col));
    vec_push(b, loop);
    memset(e, 0, sizeof *e);
    e->kind = EX_COMP;
    e->line = line;
    e->col = col;
    e->as.comp.is_value = true;
    e->as.comp.loop = b;
    e->as.comp.result_name = m;
    return true;
}

/* x = match c: / Red: 1 / Blue: 2 — a hidden variable (__mN, comp.result)
   that each case sets: the cases become assignments, the match runs as
   comp.loop, then the expression is the variable (like an except value). */
static void check_stmt(Checker *c, Stmt *s);
static void rewrite_range(Checker *c, Expr *e);
static bool has_float_lit(const Expr *e) {
    return e->kind == EX_FLOAT || (e->kind == EX_UNARY && has_float_lit(e->as.unary.operand)) ||
           (e->kind == EX_BINARY && is_untyped(e) && (has_float_lit(e->as.binary.left) || has_float_lit(e->as.binary.right)));
}
static Type *check_match_value(Checker *c, Expr *e, Type *expected) {
    static int counter;
    Stmt *m = e->as.comp.match;
    if (!m) return &type_error;
    Local *res = new_local(c, intern_cstr(arena_printf(c->arena, "__m%d", ++counter)), NULL, true, e->line, e->col);
    if (expected && expected->kind == TY_RESULT) expected = expected->elem; /* return match ... in a T! function */
    res->type = expected && expected->kind != TY_VOID && !is_error(expected) ? expected : NULL;
    bool any_float = false, all_untyped = true;
    for (int i = 0; i < m->as.match.arms.len; i++) {
        Block *b = &m->as.match.arms.items[i].body;
        Stmt *v = b->len == 1 ? b->items[0] : NULL;
        if (!v || v->kind != ST_EXPR) continue;
        Expr *x = v->as.expr.expr;
        any_float |= has_float_lit(x);
        all_untyped &= is_untyped(x);
        v->kind = ST_COMP_PUSH; /* checked as "res = value" */
        memset(&v->as, 0, sizeof v->as);
        v->as.push.target = res;
        v->as.push.value = x;
        v->as.push.set = true;
    }
    if (!res->type && any_float && all_untyped) res->type = &type_f64; /* 1 and 2.5: floats */
    check_stmt(c, m);
    if (!res->type) {
        err(c, e->line, e->col, "none of this match's cases gives a value");
        res->type = &type_error;
    }
    for (int i = 0; i < m->as.match.arms.len; i++) { /* each case: res = value */
        Block *b = &m->as.match.arms.items[i].body;
        Stmt *v = b->len == 1 ? b->items[0] : NULL;
        if (!v || v->kind != ST_COMP_PUSH) continue;
        Expr *x = v->as.push.value;
        Expr *t = arena_new(c->arena, Expr);
        t->kind = EX_NAME;
        t->line = x->line;
        t->col = x->col;
        t->type = res->type;
        t->as.name.name = res->name;
        t->as.name.ref = REF_LOCAL;
        t->as.name.local = res;
        v->kind = ST_ASSIGN;
        memset(&v->as, 0, sizeof v->as);
        v->as.assign.target = t;
        v->as.assign.op = TOK_EQ;
        v->as.assign.value = x;
    }
    Block *loop = arena_new(c->arena, Block);
    vec_push(loop, m);
    e->as.comp.loop = loop;
    e->as.comp.result = res;
    return res->type;
}

static Type *check_expr_inner(Checker *c, Expr *e, Type *expected) {
    if (expected && expected->kind == TY_OPTIONAL && e->kind != EX_NONE && e->kind != EX_COND)
        expected = expected->elem; /* x: u8? = 200 */
    switch (e->kind) {
    case EX_INT: {
        uint64_t v = e->as.int_lit.value;
        if (expected && (expected->kind == TY_INT || expected->kind == TY_FLOAT)) {
            if (expected->kind == TY_FLOAT || int_fits(v, false, expected)) return set(e, expected);
        }
        if (v > (uint64_t)INT64_MAX) {
            err(c, e->line, e->col, "%llu is too large for int; use u64 for numbers this big",
                (unsigned long long)v);
            return set(e, &type_i64);
        }
        return set(e, &type_i64);
    }
    case EX_FLOAT:
        if (expected && expected->kind == TY_FLOAT) return set(e, expected);
        return set(e, &type_f64);
    case EX_BOOL:
        return set(e, &type_bool);
    case EX_NONE:
        if (expected && expected->kind == TY_OPTIONAL) return set(e, expected);
        err(c, e->line, e->col, "'none' needs an optional type here, e.g.  x: int? = none");
        return set(e, &type_error);
    case EX_STRING:
        return set(e, &type_txt);
    case EX_INTERP:

        for (int i = 0; i < e->as.interp.parts.len; i++) {
            InterpPart *p = &e->as.interp.parts.items[i];
            if (!p->expr) continue;
            Type *t = check_expr(c, p->expr, NULL);
            if (!is_printable(t)) {
                err(c, p->expr->line, p->expr->col, "can't put a value of type %s into text", t->name);
                continue;
            }
            if (p->spec) {
                FormatSpec fs;
                if (!parse_format_spec(p->spec, &fs))
                    err(c, p->line, p->col, "bad format spec ':%s' (expected [<>^][0][width][.precision])", p->spec);
                else if (fs.precision >= 0 && t->kind != TY_FLOAT && !is_error(t))
                    err(c, p->line, p->col, "precision (.%d) only applies to floats, not %s", fs.precision, t->name);
                else if (fs.zero && !type_is_numeric(t) && !is_error(t))
                    err(c, p->line, p->col, "zero padding only applies to numbers, not %s", t->name);
            }
        }
        return set(e, &type_txt);
    case EX_NAME:
        return set(e, check_name(c, e));

    case EX_UNARY: {
        Expr *x = e->as.unary.operand;
        switch (e->as.unary.op) {
        case TOK_MINUS:
        case TOK_PLUS: {
            if (x->kind == EX_INT) { /* -128 must fit i8 as a whole */
                Type *t = (expected && type_is_numeric(expected)) ? expected : &type_i64;
                if (t->kind == TY_INT && !t->is_signed && e->as.unary.op == TOK_MINUS && x->as.int_lit.value != 0) {
                    if (expected) {
                        err(c, e->line, e->col, "%s can't hold negative numbers", t->name);
                        x->type = t;
                        return set(e, t);
                    }
                    t = &type_i64;
                }
                bool neg = e->as.unary.op == TOK_MINUS;
                if (t->kind == TY_INT && !int_fits(x->as.int_lit.value, neg, t)) {
                    err(c, e->line, e->col, "%s%llu doesn't fit in %s (%s)", neg ? "-" : "",
                        (unsigned long long)x->as.int_lit.value, t->name, int_range(c, t));
                }
                x->type = t;
                return set(e, t);
            }
            Type *t = check_expr(c, x, expected);
            if (is_error(t)) return set(e, t);
            if (!type_is_numeric(t)) {
                err(c, e->line, e->col, "'%s' needs a number, got %s", e->as.unary.op == TOK_MINUS ? "-" : "+", t->name);
                return set(e, &type_error);
            }
            if (e->as.unary.op == TOK_MINUS && t->kind == TY_INT && !t->is_signed) {
                err(c, e->line, e->col, "can't negate %s (it's unsigned)", t->name);
                return set(e, &type_error);
            }
            return set(e, t);
        }
        case TOK_NOT: {
            Type *t = check_expr(c, x, &type_bool);
            bool lam = false; /* checked again below: a lambda in it would be made twice */
            if (x->kind == EX_CALL)
                for (int i = 0; i < x->as.call.args.len; i++) lam |= x->as.call.args.items[i].value->kind == EX_LAMBDA;
            if (t->kind == TY_OPTIONAL && !lam && x->kind != EX_LAMBDA && x->kind != EX_COMP) { /* not p: p has no value (the other side of `if p:`) -> p == none */
                Expr *n = arena_new(c->arena, Expr);
                n->kind = EX_NONE;
                n->line = e->line;
                n->col = e->col;
                e->kind = EX_BINARY;
                e->as.binary.op = TOK_EQEQ;
                e->as.binary.left = x;
                e->as.binary.right = n;
                return check_expr(c, e, expected);
            }
            if (!is_error(t) && t->kind != TY_BOOL) {
                err(c, e->line, e->col, "'not' needs a bool, got %s", t->name);
                return set(e, &type_error);
            }
            return set(e, &type_bool);
        }
        case TOK_TILDE: {
            Type *t = check_expr(c, x, expected);
            if (!is_error(t) && !type_is_int(t)) {
                err(c, e->line, e->col, "'~' needs an integer, got %s", t->name);
                return set(e, &type_error);
            }
            return set(e, t);
        }
        default:
            return set(e, &type_error);
        }
    }

    case EX_BINARY: {
        if (e->as.binary.op == TOK_STAR && !e->as.binary.wrap) {
            int rl = repeat_list(c, e);
            if (rl == 1) return check_expr_inner(c, e, expected);
            if (rl == 2) return set(e, &type_error);
        }
        TokenKind op = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        bool arith =op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR || op == TOK_SLASHSLASH ||
                     op == TOK_PERCENT || op == TOK_STARSTAR || op == TOK_AMP || op == TOK_PIPE ||
                     op == TOK_CARET || op == TOK_SHL || op == TOK_SHR;
        Type *hint = (arith && expected && type_is_numeric(expected)) ? expected : NULL;
        if (op == TOK_AND || op == TOK_OR) hint = &type_bool;
        Type *lt = check_expr(c, l, hint);
        Type *rhint = hint;
        if (!rhint && type_is_numeric(lt) && op != TOK_SHL && op != TOK_SHR && !is_untyped(l)) rhint = lt;
        if (!rhint && lt->kind == TY_LIST && op != TOK_IN) rhint = lt; /* xs == [], xs + [4] */
        if (lt->kind == TY_OPTIONAL) rhint = op == TOK_QQ ? lt->elem : lt; /* p == none, p ?? 0 */
        check_expr(c, r, rhint);
        if ((op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE) && lt->kind == TY_TUPLE && r->type == lt) {
            int tr = tuple_compare(c, e, op, l, r);
            if (tr == 1) return check_expr_inner(c, e, expected);
            if (tr == 2) return set(e, &type_error);
        }
        if (op == TOK_STAR && !e->as.binary.wrap && ((lt->kind == TY_TXT && type_is_int(r->type)) || (type_is_int(lt) && r->type->kind == TY_TXT))) {
            /* "-" * 10 (or 10 * "-"): "-".repeat(10) */
            Expr *s = lt->kind == TY_TXT ? l : r, *n = s == l ? r : l;
            if (is_untyped(n)) coerce(c, n, &type_i64, false);
            Expr *callee = arena_new(c->arena, Expr);
            callee->kind = EX_FIELD;
            callee->line = e->line;
            callee->col = e->col;
            callee->type = &type_void;
            callee->as.field.object = s;
            callee->as.field.name = intern_cstr("repeat");
            memset(&e->as, 0, sizeof e->as);
            e->kind = EX_CALL;
            e->as.call.callee = callee;
            Arg a = {0};
            a.value = n;
            a.line = n->line;
            a.col = n->col;
            vec_push(&e->as.call.args, a);
            e->as.call.kind = CALL_BUILTIN;
            e->as.call.builtin = BI_REPEAT;
            e->as.call.receiver = s;
            if (n->type != &type_i64) expect_type(c, n, &type_i64, "count");
            return set(e, &type_txt);
        }
        Type *operand;
        if (e->as.binary.wrap && !is_error(lt) && !is_error(r->type) && (!type_is_int(lt) || !type_is_int(r->type))) {
            err(c, e->line, e->col, "%s%% works on integers (it wraps around instead of overflowing), not %s",
                op == TOK_PLUS ? "+" : op == TOK_MINUS ? "-" : "*", type_is_int(lt) ? r->type->name : lt->name);
            return set(e, &type_error);
        }
        Type *t = binary_type(c, op, l, r, e->line, e->col, &operand);
        e->as.binary.operand_type = operand;
        return set(e, t);
    }

    case EX_COND: {
        Type *ct = check_expr(c, e->as.cond.cond, &type_bool);
        if (!is_error(ct) && ct->kind != TY_BOOL)
            err(c, e->as.cond.cond->line, e->as.cond.cond->col, "condition must be bool, got %s", ct->name);
        Expr *a = e->as.cond.then, *b = e->as.cond.els;
        if (!expected && a->kind == EX_NONE && b->kind != EX_NONE) { /* none if c else x: an x? */
            check_expr(c, b, NULL);
            check_expr(c, a, is_error(b->type) || b->type->kind == TY_VOID || b->type->kind == TY_OPTIONAL ? b->type : option_of(b->type));
        } else {
            check_expr(c, a, expected);
            Type *bt = expected ? expected : (is_untyped(a) && b->kind != EX_NONE ? NULL : a->type);
            if (!expected && b->kind == EX_NONE && !is_error(a->type) && a->type->kind != TY_VOID && a->type->kind != TY_OPTIONAL)
                bt = option_of(a->type); /* x if c else none: an x? */
            check_expr(c, b, bt);
        }
        if (is_error(a->type) || is_error(b->type)) return set(e, &type_error);
        if (a->type->kind == TY_VOID || b->type->kind == TY_VOID) {
            err(c, e->line, e->col, "both sides of 'if ... else' must produce a value");
            return set(e, &type_error);
        }
        if (a->type == b->type) return set(e, a->type);
        if (b->type->kind == TY_OPTIONAL && b->type->elem == a->type) { /* x if c else none: an x? */
            expect_type(c, a, b->type, "value");
            return set(e, b->type);
        }
        if (a->type->kind == TY_OPTIONAL && a->type->elem == b->type) {
            expect_type(c, b, a->type, "value");
            return set(e, a->type);
        }
        if (type_is_numeric(a->type) && type_is_numeric(b->type)) {
            Type *t = unify(c, a, b, TOK_EQEQ, e->line, e->col);
            return set(e, t);
        }
        err(c, e->line, e->col, "both sides of 'if ... else' must have the same type, got %s and %s",
            a->type->name, b->type->name);
        return set(e, &type_error);
    }

    case EX_CALL: {
        c->call_expected = expected; /* Heap() where a Heap[int] is wanted */
        rewrite_range(c, e);
        if (e->kind == EX_RANGE) return check_expr_inner(c, e, expected);
        if (rewrite_sorted(c, e)) return check_expr_inner(c, e, expected);
        if (rewrite_minmax(c, e)) return check_expr_inner(c, e, expected);
        Type *t = check_call(c, e);
        if (e->as.call.kind == CALL_BUILTIN && e->as.call.builtin == BI_GET && e->as.call.args.len == 2 &&
            t->kind == TY_OPTIONAL) { /* d.get(k, default) -> d.get(k) ?? default */
            Expr *get = arena_new(c->arena, Expr);
            *get = *e;
            get->as.call.args.len = 1;
            get->type = t;
            Expr *dflt = e->as.call.args.items[1].value;
            memset(&e->as, 0, sizeof e->as);
            e->kind = EX_BINARY;
            e->as.binary.op = TOK_QQ;
            e->as.binary.left = get;
            e->as.binary.right = dflt;
            e->as.binary.operand_type = t;
            return set(e, t->elem);
        }
        if (c->regions.len) region_chan_call(c, e); /* it may send loop memory away */
        if (t->kind == TY_RESULT && e != c->allow_result_for) {
            err(c, e->line, e->col, "this call can fail (it returns %s), so its error must be handled", t->name);
            diag_note(c->diags, e->line, e->col, "write 'try ...' to pass the error up, or '... except e:' to handle it here");
            return set(e, t->elem->kind == TY_VOID ? &type_error : t->elem);
        }
        return set(e, t);
    }

    case EX_FIELD: {
        if (qualify(c, e)) return set(e, check_name(c, e)); /* geometry.PI */
        Expr *obj = e->as.field.object;
        qualify(c, obj); /* geometry.Color.Red */
        if (obj->kind == EX_NAME) {
            Resolved r = resolve_ref(c, obj);
            if (r.ref == REF_STRUCT) {
                err(c, e->line, e->col, "use a value of %s to read '%s' (static fields arrive later)", r.strukt->name,
                    e->as.field.name);
                return set(e, &type_error);
            }
            if (r.ref == REF_ENUM) { /* Color.Red */
                EnumDecl *ed = r.conv->enum_decl;
                store_resolved(obj, r);
                obj->type = &type_void;
                int v = find_variant(ed, e->as.field.name);
                if (v < 0) {
                    err(c, e->line, e->col, "%s has no variant '%s'", ed->name, e->as.field.name);
                    return set(e, &type_error);
                }
                if (ed->variants.items[v].fields.len > 0) {
                    err(c, e->line, e->col, "%s.%s carries data: write %s.%s(%s)", ed->name, e->as.field.name, ed->name,
                        e->as.field.name, field_list_text(c, &ed->variants.items[v].fields));
                    return set(e, &type_error);
                }
                e->as.field.variant_of = ed;
                e->as.field.field = v;
                return set(e, ed->type);
            }
        }
        Type *ot = check_expr(c, obj, NULL);
        if (is_error(ot)) return set(e, &type_error);
        if (ot->kind == TY_ERRVAL && e->as.field.name == intern_cstr("message")) return set(e, &type_txt);
        if (ot->kind == TY_INTERFACE) {
            err(c, e->line, e->col, "%s is an interface: it only has methods, so call %s() instead of reading a field", ot->name,
                e->as.field.name);
            return set(e, &type_error);
        }
        if (ot->kind != TY_STRUCT) {
            err(c, e->line, e->col, "%s has no field '%s'", ot->name, e->as.field.name);
            return set(e, &type_error);
        }
        int f = find_field(ot->decl, e->as.field.name);
        if (f < 0) {
            if (find_method(ot->decl, e->as.field.name))
                err(c, e->line, e->col, "'%s' is a method; call it with .%s()", e->as.field.name, e->as.field.name);
            else
                err(c, e->line, e->col, "%s has no field '%s'", ot->name, e->as.field.name);
            return set(e, &type_error);
        }
        e->as.field.field = f;
        return set(e, ot->decl->fields.items[f].type);
    }

    case EX_SAFE_FIELD: {
        Type *ot = check_expr(c, e->as.field.object, NULL);
        if (is_error(ot)) return set(e, ot);
        if (ot->kind != TY_OPTIONAL) {
            err(c, e->line, e->col, "'?.' is for optional values; %s always has a value, so use '.'", ot->name);
            return set(e, &type_error);
        }
        Type *st = ot->elem;
        int f = st->kind == TY_STRUCT ? find_field(st->decl, e->as.field.name) : -1;
        if (f < 0) {
            err(c, e->line, e->col, "%s has no field '%s'", st->name, e->as.field.name);
            return set(e, &type_error);
        }
        e->as.field.field = f;
        Type *ft = st->decl->fields.items[f].type;
        return set(e, ft->kind == TY_OPTIONAL ? ft : option_of(ft));
    }
    case EX_INDEX: {
        Expr *ix = e->as.index.index;
        Type *ot = check_expr(c, e->as.index.object, NULL);
        if (is_error(ot)) {
            if (ix->kind != EX_RANGE) check_expr(c, ix, NULL);
            return set(e, &type_error);
        }
        if (ot->kind == TY_PTR) { /* p[i]: raw, unchecked */
            if (ix->kind == EX_RANGE) {
                err(c, ix->line, ix->col, "raw pointers can't be sliced");
                return set(e, &type_error);
            }
            Type *it = check_expr(c, ix, &type_i64);
            if (!is_error(it) && it->kind != TY_INT) err(c, ix->line, ix->col, "a pointer index must be an integer, not %s", it->name);
            return set(e, ot->elem);
        }
        if (ot->kind == TY_TUPLE) { /* t[0]: the position must be a number written in the code */
            if (ix->kind != EX_INT) {
                err(c, ix->line, ix->col, "a tuple position must be a literal number like t[0]");
                return set(e, &type_error);
            }
            ix->type = &type_i64;
            if (ix->as.int_lit.value >= (uint64_t)ot->nelems) {
                err(c, ix->line, ix->col, "%s has %d elements, so t[%llu] doesn't exist", ot->name, ot->nelems,
                    (unsigned long long)ix->as.int_lit.value);
                return set(e, &type_error);
            }
            return set(e, ot->elems[ix->as.int_lit.value]);
        }
        if (ot->kind == TY_DICT) {
            if (ix->kind == EX_RANGE) {
                err(c, ix->line, ix->col, "dicts can't be sliced");
                return set(e, &type_error);
            }
            check_expr(c, ix, ot->key);
            expect_type(c, ix, ot->key, "dict key");
            return set(e, ot->elem);
        }
        if (ot->kind != TY_LIST && ot->kind != TY_TXT) {
            err(c, e->line, e->col, "%s can't be indexed with [...]", ot->name);
            return set(e, &type_error);
        }
        if (ix->kind == EX_RANGE) { /* slice: xs[a..b] */
            Expr *bounds[2] = {ix->as.range.lo, ix->as.range.hi};
            for (int i = 0; i < 2; i++) {
                if (!bounds[i]) continue; /* xs[..b] / xs[a..] */
                Type *bt = check_expr(c, bounds[i], &type_i64);
                if (!is_error(bt) && !type_is_int(bt))
                    err(c, bounds[i]->line, bounds[i]->col, "slice bounds must be integers, got %s", bt->name);
            }
            if (ix->as.range.inclusive) err(c, ix->line, ix->col, "slices use a..b (end excluded), not a..=b");
            ix->type = &type_void;
            return set(e, ot);
        }
        Type *it = check_expr(c, ix, &type_i64);
        if (!is_error(it) && !type_is_int(it))
            err(c, ix->line, ix->col, "an index must be an integer, got %s", it->name);
        return set(e, ot->kind == TY_LIST ? ot->elem : &type_txt);
    }
    case EX_RANGE:
        err(c, e->line, e->col, "ranges can only be used in for loops and slices (for now)");
        return set(e, &type_error);
    case EX_LIST: {
        ExprList *items = &e->as.list.items;
        Type *et = (expected && expected->kind == TY_LIST) ? expected->elem : NULL;
        if (items->len == 0) {
            if (!et) {
                err(c, e->line, e->col, "an empty list needs a type, e.g.  var xs: list[int] = []");
                return set(e, &type_error);
            }
            return set(e, expected);
        }
        if (!et) {
            /* infer: the widest typed element wins; literals adapt to it */
            bool any_float = false, deferred = false;
            for (int i = 0; i < items->len; i++) {
                Expr *it = items->items[i];
                if ((it->kind == EX_LIST && it->as.list.items.len == 0) || (it->kind == EX_DICT && it->as.dict.keys.len == 0)) {
                    deferred = true; /* [[1, 2], [], [3]]: an empty one takes its type from the others */
                    continue;
                }
                Type *t = check_expr(c, it, NULL);
                if (is_error(t)) continue;
                if (is_untyped(it)) {
                    if (t->kind == TY_FLOAT) any_float = true;
                    continue;
                }
                if (!et || widens(et, t)) et = t;
            }
            if (deferred) {
                for (int i = 0; i < items->len; i++) {
                    Expr *it = items->items[i];
                    if (!it->type) check_expr(c, it, et); /* no type from the others: it says what it needs */
                }
                if (!et)
                    for (int i = 0; i < items->len && !et; i++)
                        if (!is_error(items->items[i]->type)) et = items->items[i]->type;
                if (!et) return set(e, &type_error);
            }
            if (!et) et = any_float ? &type_f64 : &type_i64;
            if (et->kind == TY_VOID) {
                err(c, e->line, e->col, "list elements must be values");
                return set(e, &type_error);
            }
            for (int i = 0; i < items->len; i++) {
                Expr *it = items->items[i];
                if (is_error(it->type) || it->type == et || widens(it->type, et)) continue;
                if (is_untyped(it) && coerce(c, it, et, false)) continue;
                err(c, it->line, it->col, "list elements must all have the same type, but this is %s and the list holds %s",
                    it->type->name, et->name);
                break;
            }
        } else {
            for (int i = 0; i < items->len; i++) {
                check_expr(c, items->items[i], et);
                expect_type(c, items->items[i], et, "list element");
            }
        }
        int depth = 1; /* lists of lists ... more than 32 deep: the generated code would grow out of all proportion */
        for (Type *t = et; t && (t->kind == TY_LIST || t->kind == TY_OPTIONAL || t->kind == TY_DICT); t = t->elem) depth++;
        if (depth > 32) {
            if (depth == 33) err(c, e->line, e->col, "lists nested more than 32 deep aren't supported");
            return set(e, &type_error);
        }
        return set(e, list_of(et));
    }
    case EX_DICT: {
        ExprList *ks = &e->as.dict.keys, *vs = &e->as.dict.values;
        Type *kt = expected && expected->kind == TY_DICT ? expected->key : NULL;
        Type *vt = expected && expected->kind == TY_DICT ? expected->elem : NULL;
        if (ks->len == 0) {
            if (!kt) {
                err(c, e->line, e->col, "an empty dict needs a type, e.g.  var d: dict[txt, int] = {}");
                return set(e, &type_error);
            }
            return set(e, expected);
        }
        for (int pass = 0; pass < 2; pass++) { /* keys, then values */
            ExprList *xs = pass == 0 ? ks : vs;
            Type **target = pass == 0 ? &kt : &vt;
            if (!*target) {
                bool any_float = false;
                for (int i = 0; i < xs->len; i++) {
                    Type *t = check_expr(c, xs->items[i], NULL);
                    if (is_error(t)) continue;
                    if (is_untyped(xs->items[i])) {
                        any_float |= t->kind == TY_FLOAT;
                        continue;
                    }
                    if (!*target || widens(*target, t)) *target = t;
                }
                if (!*target) *target = any_float ? &type_f64 : &type_i64;
            } else {
                for (int i = 0; i < xs->len; i++) check_expr(c, xs->items[i], *target);
            }
            for (int i = 0; i < xs->len; i++)
                expect_type(c, xs->items[i], *target, pass == 0 ? "dict key" : "dict value");
        }
        if (is_error(kt) || is_error(vt)) return set(e, &type_error);
        if (!type_is_hashable(kt)) {
            err(c, e->line, e->col, "dict keys must be integers, txt or bool, not %s", kt->name);
            return set(e, &type_error);
        }
        return set(e, dict_of(kt, vt));
    }
    case EX_BOX:
        return e->type;
    case EX_LAMBDA:
        if (expected && expected->kind == TY_FN)
            return set(e, check_lambda(c, e, expected->elems, expected->nelems, expected->elem));
        return set(e, check_lambda(c, e, NULL, 0, NULL));
    case EX_TUPLE: {
        ExprList *items = &e->as.list.items;
        int n = items->len < 64 ? items->len : 64;
        Type *elems[64];
        Type *want = expected && expected->kind == TY_TUPLE && expected->nelems == n ? expected : NULL;
        for (int i = 0; i < n; i++) {
            Expr *it = items->items[i];
            Type *t = check_expr(c, it, want ? want->elems[i] : NULL);
            if (want) {
                expect_type(c, it, want->elems[i], "tuple element");
                t = want->elems[i];
            }
            if (is_error(t)) return set(e, &type_error);
            if (t->kind == TY_VOID) {
                err(c, it->line, it->col, "this doesn't produce a value to put in a tuple");
                return set(e, &type_error);
            }
            elems[i] = t;
        }
        return set(e, tuple_of(elems, n));
    }
    case EX_COMP: {
        if (e->as.comp.match) return set(e, check_match_value(c, e, expected));
        if (e->as.comp.is_value && !e->as.comp.except && e->as.comp.loop) { /* sorted(): a block, then its first variable */
            Block *loop = e->as.comp.loop;
            push_scope(c);
            check_block(c, loop);
            pop_scope(c);
            Local *res = loop->items[0]->as.let.local;
            for (int i = 0; e->as.comp.result_name && i < loop->len; i++)
                if (loop->items[i]->kind == ST_LET && loop->items[i]->as.let.name == e->as.comp.result_name) res = loop->items[i]->as.let.local;
            e->as.comp.result = res;
            if (!res || !res->type) return set(e, &type_error);
            return set(e, res->type);
        }
        if (e->as.comp.is_value) { /* (f() except e: fallback): __exN = f() except e: fallback, then __exN */
            static int ex_counter;
            Stmt *s = arena_new(c->arena, Stmt);
            s->kind = ST_LET;
            s->line = e->line;
            s->col = e->col;
            s->as.let.name = intern_cstr(arena_printf(c->arena, "__ex%d", ++ex_counter));
            s->as.let.name_line = e->line;
            s->as.let.name_col = e->col;
            s->as.let.init = e->as.comp.elem;
            s->except = e->as.comp.except;
            Block *loop = arena_new(c->arena, Block);
            vec_push(loop, s);
            push_scope(c);
            check_block(c, loop);
            pop_scope(c);
            e->as.comp.loop = loop;
            e->as.comp.result = s->as.let.local;
            if (!s->as.let.local || !s->as.let.local->type) return set(e, &type_error);
            return set(e, s->as.let.local->type);
        }
        /* [elem for x in xs if c] is checked (and later compiled) as a loop that
           adds each element to a hidden result variable */

        static int counter;
        push_scope(c);
        Local *res = new_local(c, intern_cstr(arena_printf(c->arena, "__comp%d", ++counter)), NULL, true, e->line, e->col);
        bool is_dict = e->as.comp.is_dict;
        if (expected && expected->kind == (is_dict ? TY_DICT : TY_LIST)) res->type = expected;
        Stmt *push = arena_new(c->arena, Stmt);
        push->kind = ST_COMP_PUSH;
        push->line = e->line;
        push->col = e->col;
        push->as.push.target = res;
        push->as.push.key = e->as.comp.key;
        push->as.push.value = e->as.comp.elem;
        Block inner = {0};
        vec_push(&inner, push);
        for (int i = e->as.comp.clauses.len - 1; i >= 0; i--) {
            CompClause *cl = &e->as.comp.clauses.items[i];
            Stmt *s = arena_new(c->arena, Stmt);
            s->line = cl->line;
            s->col = cl->col;
            if (cl->is_if) {
                s->kind = ST_IF;
                vec_push(&s->as.if_.conds, cl->expr);
                vec_push(&s->as.if_.blocks, inner);
            } else {
                s->kind = ST_FOR;
                s->as.for_.var = cl->var;
                s->as.for_.vars = cl->vars;
                s->as.for_.var_line = cl->line;
                s->as.for_.var_col = cl->col;
                s->as.for_.iter = cl->expr;
                s->as.for_.body = inner;
                s->as.for_.synthetic = true;
            }
            memset(&inner, 0, sizeof inner);
            vec_push(&inner, s);
        }
        Block *loop = arena_new(c->arena, Block);
        *loop = inner;
        check_block(c, loop);
        pop_scope(c);
        e->as.comp.loop = loop;
        e->as.comp.result = res;
        if (!res->type) res->type = &type_error;
        return set(e, res->type);
    }
    case EX_SPAWN: { /* spawn f(args): f runs on a thread of its own */
        Expr *x = e->as.spawn.call;
        region_spoil_all(c); /* the thread may outlive any loop iteration */
        if (c->arenas.len) err(c, e->line, e->col, "'spawn' can't be used inside 'with arena' (the thread could outlive its memory)");
        if (c->in_defer) err(c, e->line, e->col, "'spawn' can't be used in a deferred block");
        if (x->kind != EX_CALL) {
            err(c, e->line, e->col, "spawn takes a call of a function, e.g. spawn work(x)");
            check_expr(c, x, NULL);
            return set(e, &type_error);
        }
        Expr *saved = c->allow_result_for;
        c->allow_result_for = x; /* its failure arrives with wait() */
        Type *t = check_expr(c, x, NULL);
        c->allow_result_for = saved;
        if (is_error(t)) return set(e, t);
        FnDecl *fn = x->as.call.fn;
        if (x->as.call.kind != CALL_FN || !fn || fn->is_extern) {
            err(c, e->line, e->col, "spawn runs a function of your own by name (not a method, a function value or a C function)");
            return set(e, &type_error);
        }
        if (x->as.call.has_var_arg) {
            err(c, e->line, e->col, "a spawned function can't take var arguments: they'd change a variable from another thread");
            return set(e, &type_error);
        }
        if (c_module) c_module->uses_threads = true;
        return set(e, task_of(t));
    }
    case EX_TRY: {
        Expr *x = e->as.try_.operand;
        if (c->in_defer) err(c, e->line, e->col, "'try' can't pass errors out of a deferred block; use except");
        region_spoil_all(c);
        if (c->arenas.len) err(c, e->line, e->col, "'try' can't pass errors out of 'with arena' (their memory is freed with the block); use except");
        FnDecl *fn = c->fn;
        bool can_propagate = fn_can_fail(c);
        if (!can_propagate)
            err(c, e->line, e->col, "'try' passes errors up, so '%s' must be declared to fail: -> %s!",
                fn ? fn->name : "this", fn && fn->ret && fn->ret->kind != TY_VOID ? fn->ret->name : "");
        Expr *saved = c->allow_result_for;
        c->allow_result_for = x;
        Type *t = check_expr(c, x, NULL);
        c->allow_result_for = saved;
        if (is_error(t)) return set(e, t);
        if (t->kind != TY_RESULT) {
            err(c, e->line, e->col, "'try' is for calls that can fail (T!), but this is %s", t->name);
            return set(e, t);
        }
        return set(e, t->elem);
    }
    }
    return set(e, &type_error);
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void check_cond(Checker *c, Expr *cond, const char *what) {
    Type *t = check_expr(c, cond, &type_bool);
    if (is_error(t) || t->kind == TY_BOOL) return;
    err(c, cond->line, cond->col, "%s must be bool, got %s", what, t->name);
    if (type_is_numeric(t))
        diag_note(c->diags, cond->line, cond->col, "Messer has no truthiness; compare explicitly, e.g. x != 0");
    else if (t->kind == TY_TXT)
        diag_note(c->diags, cond->line, cond->col, "Messer has no truthiness; compare explicitly, e.g. s != \"\"");
    else if (t->kind == TY_OPTIONAL)
        diag_note(c->diags, cond->line, cond->col, "compare it with none: x != none (in an if or while, that also unwraps it inside)");
}

/* if p: / if p != none: on an optional local unwraps it inside the
   block. Returns the unwrapped local (or NULL). Rewrites if p: to
   if p != none:. */
static Local *check_if_cond(Checker *c, Expr **slot) {
    Expr *cond = *slot;
    Expr *name = NULL;
    if (cond->kind == EX_NAME) name = cond;
    else if (cond->kind == EX_BINARY && cond->as.binary.op == TOK_BANGEQ && cond->as.binary.right->kind == EX_NONE &&
             cond->as.binary.left->kind == EX_NAME)
        name = cond->as.binary.left;
    if (name) {
        Resolved r = resolve(c, name->as.name.name);
        if (r.ref == REF_LOCAL && r.local->type->kind == TY_OPTIONAL) {
            if (cond->kind == EX_NAME) {
                Expr *none = arena_new(c->arena, Expr);
                none->kind = EX_NONE;
                none->line = cond->line;
                none->col = cond->col;
                Expr *b = arena_new(c->arena, Expr);
                b->kind = EX_BINARY;
                b->line = cond->line;
                b->col = cond->col;
                b->as.binary.op = TOK_BANGEQ;
                b->as.binary.left = cond;
                b->as.binary.right = none;
                *slot = cond = b;
            }
            check_cond(c, cond, "if condition");
            Local *nl = arena_new(c->arena, Local);
            nl->name = r.local->name;
            nl->line = name->line;
            nl->col = name->col;
            nl->type = r.local->type->elem;
            nl->narrowed_from = r.local;
            nl->id = c->fn ? c->fn->local_count++ : 0;
            return nl;
        }
    }
    check_cond(c, cond, "if condition");
    return NULL;
}

static bool block_returns(const Block *b);

static bool has_break(const Block *b) {
    for (int i = 0; i < b->len; i++) {
        const Stmt *s = b->items[i];
        if (s->kind == ST_BREAK) return true;
        if (s->kind == ST_IF) {
            for (int j = 0; j < s->as.if_.blocks.len; j++)
                if (has_break(&s->as.if_.blocks.items[j])) return true;
            if (s->as.if_.has_else && has_break(&s->as.if_.else_block)) return true;
        }
        if (s->kind == ST_MATCH)
            for (int j = 0; j < s->as.match.arms.len; j++)
                if (has_break(&s->as.match.arms.items[j].body)) return true;
        if (s->kind == ST_UNSAFE && has_break(&s->as.unsafe.body)) return true;
        if (s->kind == ST_ARENA && has_break(&s->as.arena.body)) return true;
    }
    return false;
}

static bool stmt_returns(const Stmt *s) {
    switch (s->kind) {
    case ST_RETURN:
    case ST_RAISE:
        return true;
    case ST_IF:
        if (!s->as.if_.has_else) return false;
        for (int i = 0; i < s->as.if_.blocks.len; i++)
            if (!block_returns(&s->as.if_.blocks.items[i])) return false;
        return block_returns(&s->as.if_.else_block);
    case ST_WHILE: /* while true: without break never falls through */
        return s->as.while_.cond->kind == EX_BOOL && s->as.while_.cond->as.bool_lit &&
               !has_break(&s->as.while_.body);
    case ST_MATCH:
        if (!s->as.match.exhaustive) return false;
        for (int i = 0; i < s->as.match.arms.len; i++)
            if (!block_returns(&s->as.match.arms.items[i].body)) return false;
        return true;
    case ST_UNSAFE: return block_returns(&s->as.unsafe.body);
    case ST_ARENA: return block_returns(&s->as.arena.body);
    case ST_EXPR: { /* assert false (and a stub's body, fn f() -> int: ...) always panics */
        const Expr *e = s->as.expr.expr;
        if (!e || e->kind != EX_CALL || e->as.call.callee->kind != EX_NAME ||
            e->as.call.callee->as.name.name != intern_cstr("assert") || e->as.call.args.len < 1)
            return false;
        const Expr *cond = e->as.call.args.items[0].value;
        return cond->kind == EX_BOOL && !cond->as.bool_lit;
    }
    default:
        return false;
    }
}

/* match: every case is checked, bindings become immutable locals, and the
   cases must cover every possibility (all variants, or a `_` case). */
static void check_match(Checker *c, Stmt *s) {
    Expr *subj = s->as.match.subject;
    Type *t = check_expr(c, subj, NULL);
    s->as.match.exhaustive = true;
    if (is_error(t)) return;
    EnumDecl *ed = t->kind == TY_ENUM ? t->enum_decl : NULL;
    if (!ed && t->kind != TY_INT && t->kind != TY_TXT && t->kind != TY_BOOL) {
        err(c, subj->line, subj->col, "can't match on %s; match works on enums, integers, txt and bools", t->name);
        return;
    }
    bool *covered = ed ? arena_alloc(c->arena, sizeof(bool) * (size_t)(ed->variants.len + 1)) : NULL;
    bool wildcard = false, seen_true = false, seen_false = false;

    /* var names (List(var items)) change the subject where it is: it must be
       a place the program may change, and nothing else may reach it while a
       case runs */
    Local *var_root = NULL;
    bool var_self = false;
    for (int a = 0; a < s->as.match.arms.len && !s->as.match.by_ref; a++)
        for (int k = 0; k < s->as.match.arms.items[a].patterns.len; k++)
            for (int b = 0; b < s->as.match.arms.items[a].patterns.items[k].var_binds.len; b++)
                if (s->as.match.arms.items[a].patterns.items[k].var_binds.items[b]) s->as.match.by_ref = true;
    if (s->as.match.by_ref) {
        const char *rname;
        Mutability m = mutability(c, subj, &var_root, &var_self, &rname);
        if (m != MUT_YES) {
            explain_immutable(c, m, rname ? rname : "", subj->line, subj->col, "match with var names on");
            s->as.match.by_ref = false;
        } else {
            region_escape(c, var_root, var_self, NULL);
            if (arena_outer(c, var_root, var_self)) arena_error(c, rname, subj->line, subj->col, "match with var names on");
            if (var_self && c->fn) c->fn->writes_self = true;
        }
    }

    for (int a = 0; a < s->as.match.arms.len; a++) {
        MatchArm *arm = &s->as.match.arms.items[a];
        if (wildcard) err(c, arm->line, arm->col, "this case can never run: an earlier _ matches everything");
        push_scope(c);
        for (int k = 0; k < arm->patterns.len; k++) {
            Pattern *p = &arm->patterns.items[k];
            p->variant_index = -1;
            switch (p->kind) {
            case PAT_WILD:
                wildcard = true;
                break;
            case PAT_VARIANT: {
                if (!ed) {
                    err(c, p->line, p->col, "'%s' isn't a value of %s; use a literal like 1 or \"text\", or _",
                        p->variant, t->name);
                    break;
                }
                if (p->qualifier && p->qualifier != ed->name) {
                    err(c, p->line, p->col, "this match is on %s, not %s", ed->name, p->qualifier);
                    break;
                }
                int v = find_variant(ed, p->variant);
                if (v < 0) {
                    err(c, p->line, p->col, "%s has no variant '%s'", ed->name, p->variant);
                    break;
                }
                p->variant_index = v;
                if (covered[v]) err(c, p->line, p->col, "%s.%s is already handled above", ed->name, p->variant);
                covered[v] = true;
                Variant *var = &ed->variants.items[v];
                if (p->has_parens && var->fields.len == 0) {
                    err(c, p->line, p->col, "%s.%s carries no data; write just %s", ed->name, p->variant, p->variant);
                    break;
                }
                if (!p->has_parens) break; /* `Rect:` matches without looking at the data */
                if (p->binds.len != var->fields.len) {
                    err(c, p->line, p->col, "%s.%s carries %d value%s (%s), but the pattern names %d", ed->name,
                        p->variant, var->fields.len, var->fields.len == 1 ? "" : "s",
                        field_list_text(c, &var->fields), p->binds.len);
                    break;
                }
                for (int b = 0; b < p->binds.len; b++) {
                    const char *bn = p->binds.items[b];
                    Local *l = NULL;
                    if (bn != intern_cstr("_")) {
                        if (arm->patterns.len > 1) {
                            err(c, p->line, p->col, "a case with several patterns can't name values; use _");
                        } else if (can_declare(c, bn, p->line, p->col)) {
                            bool vb = b < p->var_binds.len && p->var_binds.items[b];
                            Type *ft = var->fields.items[b].type;
                            if (vb && !type_is_managed(ft)) {
                                err(c, p->line, p->col, "'var %s' needs text, a list, a dict or a value holding one; %s is a plain %s, so build a new %s.%s instead",
                                    bn, bn, ft->name, ed->name, p->variant);
                                vb = false;
                            } else if (vb && var->fields.items[b].boxed) {
                                err(c, p->line, p->col, "'var %s' can't change it in place: this %s inside %s is stored on its own and may be shared; build a new %s.%s instead",
                                    bn, ft->name, ed->name, ed->name, p->variant);
                                vb = false;
                            }
                            l = new_local(c, bn, ft, vb, p->line, p->col); /* var even when the subject was refused: one error, not two */
                            if (vb && s->as.match.by_ref) l->by_ref = true; /* points into the subject */
                        }
                    }
                    vec_push(&p->bind_locals, l);
                }
                break;
            }
            case PAT_LITERAL: {
                if (ed) {
                    err(c, p->line, p->col, "this match is on %s; use its variants as patterns", ed->name);
                    break;
                }
                Type *lt = check_expr(c, p->literal, t);
                if (lt->kind == TY_FLOAT) {
                    err(c, p->line, p->col, "floats can't be matched exactly; use if/elif with comparisons");
                    break;
                }
                expect_type(c, p->literal, t, "pattern");
                if (p->literal->kind == EX_BOOL) {
                    if (p->literal->as.bool_lit) seen_true = true;
                    else seen_false = true;
                }
                break;
            }
            }
        }
        check_block(c, &arm->body);
        if (s->as.match.by_ref && (var_root || var_self)) {
            Expr *u = own_mentions(&arm->body, var_root, var_self);
            if (u)
                err(c, u->line, u->col, "'%s' can't be used here: this case's var names change it in place (use them instead)",
                    var_self ? "self" : var_root->name);
        }
        pop_scope(c);
    }

    bool exhaustive = wildcard || (t->kind == TY_BOOL && seen_true && seen_false);
    if (ed && !exhaustive) {
        StrBuf missing = {0};
        int n = 0;
        for (int v = 0; v < ed->variants.len; v++)
            if (!covered[v]) sb_printf(&missing, "%s%s.%s", n++ ? ", " : "", ed->name, ed->variants.items[v].name);
        if (n == 0) exhaustive = true;
        else err(c, s->line, s->col, "match doesn't handle %s; add %s or a _ case", sb_cstr(&missing),
                 n == 1 ? "it" : "them");
        sb_free(&missing);
    } else if (!exhaustive) {
        err(c, s->line, s->col, "a match on %s needs a _ case for the values not listed", t->name);
    }
    s->as.match.exhaustive = true; /* errors were reported; don't add "missing return" on top */
    if (!exhaustive) s->as.match.exhaustive = false;
}

static bool block_returns(const Block *b) {
    for (int i = 0; i < b->len; i++)
        if (stmt_returns(b->items[i])) return true;
    return false;
}

static void check_stmt(Checker *c, Stmt *s);

/* alue except e: ... : value must be a call that can fail (T!). The
   result is T. When the statement stores the value (need_value), the
   block must end with a fallback value, or leave (return/raise/break). */
static Type *check_except_value(Checker *c, Stmt *s, Expr *value, Type *want, bool need_value) {
    ExceptClause *ex = s->except;
    Expr *saved = c->allow_result_for;
    c->allow_result_for = value;
    Type *t = check_expr(c, value, NULL);
    c->allow_result_for = saved;
    Type *u = t;
    if (t->kind == TY_RESULT) u = t->elem;
    else if (!is_error(t))
        err(c, ex->line, ex->col, "'except' handles calls that can fail (T!), but this is %s", t->name);
    Type *fallback = want ? want : u;

    push_scope(c);
    if (ex->name && ex->name != intern_cstr("_") && can_declare(c, ex->name, ex->line, ex->col))
        ex->local = new_local(c, ex->name, &type_errval, false, ex->line, ex->col);
    Block *b = &ex->body;
    int n = b->len;
    bool value_last = need_value && fallback->kind != TY_VOID && n > 0 && b->items[n - 1]->kind == ST_EXPR &&
                      !b->items[n - 1]->except;
    for (int i = 0; i < n - (value_last ? 1 : 0); i++) check_stmt(c, b->items[i]);
    if (value_last) {
        Expr *v = b->items[n - 1]->as.expr.expr;
        check_expr(c, v, fallback);
        expect_type(c, v, fallback, "fallback value");
        ex->value = v;
    } else if (need_value && fallback->kind != TY_VOID && !is_error(fallback)) {
        StmtKind k = n ? b->items[n - 1]->kind : ST_PASS;
        if (!(n && (stmt_returns(b->items[n - 1]) || k == ST_BREAK || k == ST_CONTINUE)))
            err(c, ex->line, ex->col, "the except block must end with a fallback value (%s), or return, raise, break or continue",
                fallback->name);
    }
    pop_scope(c);
    return is_error(t) ? t : u;
}

static void check_declaration(Checker *c, Stmt *s) {
    const char *name = s->as.let.name;
    Type *t;
    if (s->except) {
        Type *ann = s->as.let.ann ? resolve_value_type(c, s->as.let.ann) : NULL;
        Type *u = check_except_value(c, s, s->as.let.init, ann, true);
        t = ann ? ann : u;
        if (ann && !is_error(u) && u != ann && !widens(u, ann))
            err(c, s->line, s->col, "'%s' is %s, but this gives %s", name, ann->name, u->name);
        if (t->kind == TY_VOID) {
            err(c, s->line, s->col, "this doesn't produce a value to store in '%s'", name);
            t = &type_error;
        }
    } else if (s->as.let.ann) {
        t = resolve_value_type(c, s->as.let.ann);
        check_expr(c, s->as.let.init, t);
        expect_type(c, s->as.let.init, t, arena_printf(c->arena, "'%s'", name));
    } else {
        t = check_expr(c, s->as.let.init, NULL);
        if (t->kind == TY_VOID) {
            err(c, s->as.let.init->line, s->as.let.init->col, "this doesn't produce a value to store in '%s'", name);
            t = &type_error;
        }
    }
    if (can_declare(c, name, s->as.let.name_line, s->as.let.name_col))
        s->as.let.local = new_local(c, name, t, s->as.let.is_var, s->as.let.name_line, s->as.let.name_col);
    else
        s->as.let.local = new_local(c, intern_cstr("<shadow>"), t, s->as.let.is_var, s->as.let.name_line,
                                    s->as.let.name_col);
}

static void check_assign(Checker *c, Stmt *s) {
    Expr *target = s->as.assign.target, *value = s->as.assign.value;
    TokenKind op = s->as.assign.op;
    qualify(c, target);

    /* `x = value` with a new name declares x (immutable). */
    if (target->kind == EX_NAME && op == TOK_EQ) {
        Resolved r = resolve_ref(c, target);
        if (r.ref == REF_NONE && !target->as.name.module) {
            Type *t = s->except ? check_except_value(c, s, value, NULL, true) : check_expr(c, value, NULL);
            if (t->kind == TY_VOID) {
                err(c, value->line, value->col, "this doesn't produce a value to store in '%s'", target->as.name.name);
                t = &type_error;
            }
            if (c->in_const) return;
            Local *l = new_local(c, target->as.name.name, t, false, target->line, target->col);
            s->as.assign.declares = l;
            target->type = t;
            target->as.name.ref = REF_LOCAL;
            target->as.name.local = l;
            return;
        }
        if (r.ref == REF_BUILTIN) { /* shadowing a built-in: declare the variable */
            Type *t = s->except ? check_except_value(c, s, value, NULL, true) : check_expr(c, value, NULL);
            Local *l = new_local(c, target->as.name.name, t, false, target->line, target->col);
            s->as.assign.declares = l;
            target->type = t;
            target->as.name.ref = REF_LOCAL;
            target->as.name.local = l;
            return;
        }
        if (r.ref == REF_FN || r.ref == REF_STRUCT || r.ref == REF_TYPE || r.ref == REF_METHOD || r.ref == REF_ENUM) {
            err(c, target->line, target->col, "'%s' is already a %s; pick another name for the variable",
                target->as.name.name, r.ref == REF_STRUCT || r.ref == REF_TYPE ? "type" : "function");
            check_expr(c, value, NULL);
            return;
        }
    }

    Type *tt = check_expr(c, target, NULL);
    if (target->kind == EX_INDEX && !is_error(tt)) {
        if (target->as.index.object->type->kind == TY_TUPLE) {
            err(c, target->line, target->col, "tuples can't be changed; build a new one");
            check_expr(c, value, NULL);
            return;
        }
        if (target->as.index.object->type->kind == TY_TXT) {
            err(c, target->line, target->col, "txt can't be changed in place; build a new one, e.g. s = s[0..i] + \"x\"");
            check_expr(c, value, NULL);
            return;
        }
        if (target->as.index.index->kind == EX_RANGE) {
            err(c, target->line, target->col, "assigning to a slice isn't supported");
            check_expr(c, value, NULL);
            return;
        }
    }
    Local *root;
    bool self_rooted;
    const char *name;
    c->boxed_store = op == TOK_EQ && !s->except; /* p.left = v replaces the whole boxed field */
    Mutability m = mutability(c, target, &root, &self_rooted, &name);
    if (m != MUT_YES && !is_error(tt)) {
        explain_immutable(c, m, name ? name : "", target->line, target->col, "change");
        check_expr(c, value, tt);
        return;
    }
    if (self_rooted && c->fn) c->fn->writes_self = true;
    region_escape(c, root, self_rooted, NULL);
    if (arena_outer(c, root, self_rooted)) arena_error(c, name, target->line, target->col, "change");

    if (op == TOK_EQ) {
        if (s->except) {
            Type *u = check_except_value(c, s, value, tt, true);
            if (!is_error(u) && !is_error(tt) && u != tt && !widens(u, tt))
                err(c, s->line, s->col, "'%s' is %s, but this gives %s", name ? name : "target", tt->name, u->name);
            return;
        }
        check_expr(c, value, tt);
        expect_type(c, value, tt, name ? arena_printf(c->arena, "'%s'", name) : "assignment");
        return;
    }
    if (s->except) err(c, s->line, s->col, "'except' can't be used with %s; assign the value first", op_text(op));

    /* compound: x += v  is  x = x + v, and the result must still fit x's type */
    TokenKind bin;
    switch (op) {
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
    check_expr(c, value, (bin == TOK_SHL || bin == TOK_SHR) ? NULL : tt);
    if (is_error(tt) || is_error(value->type)) return;
    Type *operand;
    Type *rt = binary_type(c, bin, target, value, s->line, s->col, &operand);
    s->as.assign.operand_type = operand;
    if (!is_error(rt) && rt != tt) {
        err(c, s->line, s->col, "'%s %s= ...' would make %s, but '%s' is %s", name ? name : "x", op_text(bin),
            rt->name, name ? name : "x", tt->name);
        if (bin == TOK_SLASH && tt->kind == TY_INT)
            diag_note(c->diags, s->line, s->col, "use //= for integer division");
    }
}

/* for v in ch (a channel): values until it is closed and empty. Checked as
       while true:
           v = ch.recv()
           if v: <body>       (v is the value inside)
           else: break
   so every later pass sees a plain loop. ch is read each round, so it must
   be a variable or a field (no call that would run again). */
static void check_stmt(Checker *c, Stmt *s);
static void for_channel(Checker *c, Stmt *s) {
    Expr *ch = s->as.for_.iter;
    Expr *root = ch;
    while (root->kind == EX_FIELD) root = root->as.field.object;
    if (root->kind != EX_NAME || s->as.for_.vars.len || s->as.for_.index_name) {
        err(c, ch->line, ch->col, "a for loop over a channel needs one name and a channel variable: ch = ...; for v in ch:");
        return;
    }
    int line = s->line, col = s->col;
    Expr *field = arena_new(c->arena, Expr);
    field->kind = EX_FIELD;
    field->line = ch->line;
    field->col = ch->col;
    field->as.field.object = ch;
    field->as.field.name = intern_cstr("recv");
    Expr *recv = arena_new(c->arena, Expr);
    recv->kind = EX_CALL;
    recv->line = ch->line;
    recv->col = ch->col;
    recv->as.call.callee = field;
    Stmt *let = arena_new(c->arena, Stmt);
    let->kind = ST_LET;
    let->line = s->as.for_.var_line;
    let->col = s->as.for_.var_col;
    let->as.let.name = s->as.for_.var;
    let->as.let.name_line = s->as.for_.var_line;
    let->as.let.name_col = s->as.for_.var_col;
    let->as.let.init = recv;
    Expr *has = arena_new(c->arena, Expr);
    has->kind = EX_NAME;
    has->line = let->line;
    has->col = let->col;
    has->as.name.name = s->as.for_.var;
    Stmt *brk = arena_new(c->arena, Stmt);
    brk->kind = ST_BREAK;
    brk->line = line;
    brk->col = col;
    Stmt *iff = arena_new(c->arena, Stmt);
    iff->kind = ST_IF;
    iff->line = line;
    iff->col = col;
    vec_push(&iff->as.if_.conds, has);
    vec_push(&iff->as.if_.blocks, s->as.for_.body);
    vec_push(&iff->as.if_.else_block, brk);
    iff->as.if_.has_else = true;
    Expr *yes = arena_new(c->arena, Expr);
    yes->kind = EX_BOOL;
    yes->line = line;
    yes->col = col;
    yes->as.bool_lit = true;
    Block body = {0};
    vec_push(&body, let);
    vec_push(&body, iff);
    memset(&s->as, 0, sizeof s->as);
    s->kind = ST_WHILE;
    s->as.while_.cond = yes;
    s->as.while_.body = body;
    check_stmt(c, s);
}

/* range(n) / range(a, b) / range(a, b, step), when nothing else is called
   range: rewritten in place to 0..n / a..b / (a..b).step(step). */
static void rewrite_range(Checker *c, Expr *e) {
    if (e->kind != EX_CALL || !e->as.call.callee || e->as.call.callee->kind != EX_NAME ||
        e->as.call.callee->as.name.name != intern_cstr("range") || e->as.call.callee->as.name.module)
        return;
    int n = e->as.call.args.len;
    if (n < 1 || n > 3 || resolve(c, e->as.call.callee->as.name.name).ref != REF_NONE) return;
    for (int i = 0; i < n; i++)
        if (e->as.call.args.items[i].name) return;
    Expr *a0 = e->as.call.args.items[0].value;
    Expr *r = arena_new(c->arena, Expr);
    r->kind = EX_RANGE;
    r->line = e->line;
    r->col = e->col;
    if (n == 1) {
        Expr *zero = arena_new(c->arena, Expr);
        zero->kind = EX_INT;
        zero->line = a0->line;
        zero->col = a0->col;
        r->as.range.lo = zero;
        r->as.range.hi = a0;
    } else {
        r->as.range.lo = a0;
        r->as.range.hi = e->as.call.args.items[1].value;
    }
    if (n < 3) {
        *e = *r;
        return;
    }
    Expr *step = arena_new(c->arena, Expr); /* (a..b).step(s): e stays the call */
    step->kind = EX_FIELD;
    step->line = e->line;
    step->col = e->col;
    step->as.field.object = r;
    step->as.field.name = c->n_step;
    e->as.call.callee = step;
    e->as.call.args.items[0] = e->as.call.args.items[2];
    e->as.call.args.len = 1;
}

static void check_for(Checker *c, Stmt *s) {
    rewrite_range(c, s->as.for_.iter);
    /* for i, x in enumerate(xs), xs a list variable or field: loop over xs and
       count i (no list of pairs is built, and no element is copied) */
    Expr *en = s->as.for_.iter;
    if (s->as.for_.vars.len == 2 && en->kind == EX_CALL && !en->as.call.receiver && en->as.call.callee &&
        en->as.call.callee->kind == EX_NAME && en->as.call.callee->as.name.name == intern_cstr("enumerate") &&
        en->as.call.args.len == 1 && !en->as.call.args.items[0].name) {
        Expr *xs = en->as.call.args.items[0].value;
        Expr *root = xs;
        while (root->kind == EX_FIELD) root = root->as.field.object;
        if (resolve(c, intern_cstr("enumerate")).ref == REF_BUILTIN && root->kind == EX_NAME) {
            Type *xt = check_expr(c, xs, NULL);
            if (xt->kind == TY_LIST) {
                s->as.for_.iter = xs;
                s->as.for_.index_name = s->as.for_.vars.items[0];
                s->as.for_.var = s->as.for_.vars.items[1];
                s->as.for_.vars.len = 0;
            }
        }
    }
    if (s->as.for_.vars.len > 1) {
        static int counter;
        Stmt *un = arena_new(c->arena, Stmt);
        un->kind = ST_UNPACK;
        un->line = s->as.for_.var_line;
        un->col = s->as.for_.var_col;
        un->as.unpack.names = s->as.for_.vars;
        un->as.unpack.synthetic = s->as.for_.synthetic;
        for (int i = 0; i < s->as.for_.vars.len; i++) vec_push(&un->as.unpack.cols, s->as.for_.var_col);
        const char *hidden = intern_cstr(arena_printf(c->arena, "__for%d", ++counter));
        Expr *ref = arena_new(c->arena, Expr);
        ref->kind = EX_NAME;
        ref->line = un->line;
        ref->col = un->col;
        ref->as.name.name = hidden;
        un->as.unpack.value = ref;
        Block body = {0};
        vec_push(&body, un);
        for (int i = 0; i < s->as.for_.body.len; i++) vec_push(&body, s->as.for_.body.items[i]);
        s->as.for_.body = body;
        s->as.for_.var = hidden;
        s->as.for_.vars.len = 0;
        s->as.for_.synthetic = true;
    }
    Expr *it = s->as.for_.iter;
    Expr *range = NULL, *step = NULL;
    if (it->kind == EX_RANGE) {
        range = it;
    } else if (it->kind == EX_CALL && it->as.call.callee->kind == EX_FIELD &&
               it->as.call.callee->as.field.name == c->n_step &&
               it->as.call.callee->as.field.object->kind == EX_RANGE) {
        range = it->as.call.callee->as.field.object;
        if (it->as.call.args.len != 1 || it->as.call.args.items[0].name)
            err(c, it->line, it->col, "step() takes 1 argument");
        else
            step = it->as.call.args.items[0].value;
    }

    Type *t = &type_error;
    s->as.for_.iter_kind = FOR_RANGE;
    if (!range) {
        Type *it_t = check_expr(c, it, NULL);
        if (it_t->kind == TY_LIST) {
            s->as.for_.iter_kind = FOR_LIST;
            t = it_t->elem;
        } else if (it_t->kind == TY_DICT) {
            s->as.for_.iter_kind = FOR_DICT;
            t = it_t->key;
        } else if (it_t->kind == TY_TXT) {
            s->as.for_.iter_kind = FOR_TXT;
            t = &type_txt;
        } else if (it_t->kind == TY_CHAN) {
            for_channel(c, s);
            return;
        } else if (!is_error(it_t)) {
            err(c, it->line, it->col, "for loops go over ranges (0..n), lists, dicts or txt, not %s", it_t->name);
        }
    }
    if (range && (!range->as.range.lo || !range->as.range.hi)) {
        err(c, range->line, range->col, "a range in a for loop needs both ends, e.g. 0..n");
        range = NULL;
        t = &type_error;
    }
    if (range) {
        Expr *lo = range->as.range.lo, *hi = range->as.range.hi;
        check_expr(c, lo, NULL);
        check_expr(c, hi, is_untyped(lo) ? NULL : lo->type);
        t = unify(c, lo, hi, TOK_DOTDOT, range->line, range->col);
        if (!is_error(t) && !type_is_int(t)) {
            err(c, range->line, range->col, "ranges need integers, got %s", t->name);
            t = &type_error;
        }
        if (step) {
            check_expr(c, step, t);
            expect_type(c, step, t, "step");
        }
        s->as.for_.lo = lo;
        s->as.for_.hi = hi;
        s->as.for_.step = step;
        s->as.for_.inclusive = range->as.range.inclusive;
        range->type = &type_void;
        it->type = &type_void;
    }

    push_scope(c);
    if (!s->as.for_.synthetic) can_declare(c, s->as.for_.var, s->as.for_.var_line, s->as.for_.var_col);
    Local *l = new_local(c, s->as.for_.var, t, false, s->as.for_.var_line, s->as.for_.var_col);
    s->as.for_.local = l;
    vec_push(&c->loopvars, l);
    s->as.for_.index = NULL;
    if (s->as.for_.index_name && s->as.for_.index_name != intern_cstr("_") &&
        can_declare(c, s->as.for_.index_name, s->as.for_.var_line, s->as.for_.var_col)) {
        s->as.for_.index = new_local(c, s->as.for_.index_name, &type_i64, false, s->as.for_.var_line, s->as.for_.var_col);
        vec_push(&c->loopvars, s->as.for_.index);
    }
    c->loop_depth++;
    region_open(c, s);
    check_block(c, &s->as.for_.body);
    region_close(c, s);
    c->loop_depth--;
    c->loopvars.len -= s->as.for_.index ? 2 : 1;
    pop_scope(c);
}

static void check_stmt(Checker *c, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: {
        Expr *e = s->as.expr.expr;
        if (s->except) {
            check_except_value(c, s, e, NULL, false);
            break;
        }
        if (e->kind == EX_CALL && e->as.call.callee->kind == EX_INDEX && jx_intrinsic(c, e->as.call.callee, "__json_patch")) {
            if (check_json_patch(c, s)) check_stmt(c, s);
            break;
        }
        if (e->kind == EX_STRING) { /* a docstring (or text used as a comment), as in Python: nothing to run */
            s->kind = ST_PASS;
            break;
        }
        check_expr(c, e, NULL);
        if (e->kind != EX_CALL && !(e->kind == EX_TRY && e->as.try_.operand->kind == EX_CALL) && !is_error(e->type)) {
            if (e->kind == EX_SPAWN)
                err(c, e->line, e->col, "keep the task spawn gives (t = spawn ...) and t.wait() for it; a task nobody holds is waited for at once");
            else if (e->kind == EX_BINARY && e->as.binary.op == TOK_EQEQ)
                err(c, e->line, e->col, "this comparison does nothing; did you mean '=' to assign?");
            else
                err(c, e->line, e->col, "this expression does nothing");
        }
        break;
    }
    case ST_LET:
        check_declaration(c, s);
        break;
    case ST_ASSIGN: {
        Expr *t = s->as.assign.target, *v = s->as.assign.value;
        if (s->as.assign.op == TOK_EQ && !s->except && t->kind == EX_NAME && v->kind == EX_BINARY && v->as.binary.op == TOK_PLUS && !v->as.binary.wrap &&
            v->as.binary.left->kind == EX_NAME && v->as.binary.left->as.name.name == t->as.name.name && find_local(c, t->as.name.name)) {
            s->as.assign.op = TOK_PLUS_EQ; /* out = out + x is out += x: added in place, not copied (quadratic in a loop) */
            s->as.assign.value = v->as.binary.right;
        }
        check_assign(c, s);
        break;
    }
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            Local *nl = check_if_cond(c, &s->as.if_.conds.items[i]);
            vec_push(&s->as.if_.narrowed, nl);
            if (nl) {
                push_scope(c);
                vec_push(&c->locals, nl);
            }
            check_block(c, &s->as.if_.blocks.items[i]);
            if (nl) pop_scope(c);
        }
        if (s->as.if_.has_else) check_block(c, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        check_cond(c, s->as.while_.cond, "while condition");
        c->loop_depth++;
        region_open(c, s);
        check_block(c, &s->as.while_.body);
        region_close(c, s);
        c->loop_depth--;
        break;
    case ST_FOR:
        check_for(c, s);
        break;
    case ST_BREAK:
    case ST_CONTINUE:
        if (c->loop_depth == 0)
            err(c, s->line, s->col, "'%s' outside of a loop", s->kind == ST_BREAK ? "break" : "continue");
        break;
    case ST_RETURN: {
        FnDecl *fn = c->fn;
        Expr *v = s->as.ret.value;
        if (c->in_defer) {
            err(c, s->line, s->col, "a deferred block can't return; it runs while the block is being left");
            break;
        }
        if (fn && fn->infer_ret && !fn->ret) { /* the first return decides the return type */
            if (!v) {
                fn->ret = &type_void;
                break;
            }
            Type *t = check_expr(c, v, NULL);
            if (t->kind == TY_VOID) {
                err(c, v->line, v->col, "this doesn't produce a value to return");
                t = &type_error;
            }
            fn->ret = t;
            break;
        }
        Type *ret = fn && fn->ret ? fn->ret : &type_void;
        Type *core = ret->kind == TY_RESULT ? ret->elem : ret;
        if (v && type_is_managed(core)) region_spoil_all(c);
        if (c->arenas.len && v && type_is_managed(core))
            err(c, s->line, s->col, "can't return %s from inside 'with arena': its memory is freed when the block ends", core->name);
        if (!v) {
            if (ret->kind != TY_VOID && !is_error(ret) && !(ret->kind == TY_RESULT && ret->elem->kind == TY_VOID)) /* -> !: success */
                err(c, s->line, s->col, "'%s' must return a %s value", fn->name, ret->name);
            break;
        }
        check_expr(c, v, core->kind == TY_VOID ? NULL : core); /* return none from a T?! function: none is a T? */
        if (ret->kind == TY_VOID) {
            if (fn && fn->is_script)
                err(c, v->line, v->col, "top-level code can't return a value");
            else
                err(c, v->line, v->col, "'%s' has no return type, so it can't return a value", fn ? fn->name : "?");
            if (fn && !fn->is_script && !is_error(v->type) && v->type->kind != TY_VOID)
                diag_note(c->diags, fn->line, fn->col, "add one: fn %s(...) -> %s:", fn->name, v->type->name);
            break;
        }
        expect_type(c, v, ret, "return value");
        break;
    }
    case ST_PASS:
        break;
    case ST_MATCH:
        check_match(c, s);
        break;
    case ST_ARENA:
        vec_push(&c->arenas, c->locals.len);
        check_block(c, &s->as.arena.body);
        c->arenas.len--;
        break;
    case ST_UNSAFE:
        c->unsafe_depth++;
        check_block(c, &s->as.unsafe.body);
        c->unsafe_depth--;
        break;
    case ST_DEFER: {
        if (c->in_defer) {
            err(c, s->line, s->col, "defer can't be used inside another defer");
            break;
        }
        int loops = c->loop_depth;
        c->in_defer++;
        c->loop_depth = 0; /* break/continue can't leave a deferred block */
        check_block(c, &s->as.defer.body);
        c->loop_depth = loops;
        c->in_defer--;
        break;
    }
    case ST_UNPACK: {
        Expr *v = s->as.unpack.value;
        NameList *names = &s->as.unpack.names;
        int n = names->len;
        Type *t = check_expr(c, v, NULL);
        s->as.unpack.locals = arena_alloc(c->arena, sizeof(Local *) * (size_t)(n + 1));
        s->as.unpack.declares = arena_alloc(c->arena, sizeof(bool) * (size_t)(n + 1));
        if (is_error(t)) break;
        if (t->kind != TY_TUPLE) {
            err(c, v->line, v->col, "can't unpack %s into %d names; only tuples unpack", t->name, n);
            break;
        }
        if (t->nelems != n) {
            err(c, v->line, v->col, "%s has %d elements, but there are %d names", t->name, t->nelems, n);
            break;
        }
        for (int i = 0; i < n; i++) {
            const char *name = names->items[i];
            int col = s->as.unpack.cols.items[i];
            if (name == intern_cstr("_")) continue;
            Resolved r = resolve(c, name);
            if (r.ref == REF_LOCAL && !s->as.unpack.is_var && !s->as.unpack.synthetic) { /* assign an existing variable */
                Local *l = r.local;
                if (l->narrowed_from) explain_immutable(c, MUT_NARROWED, name, s->line, col, "change");
                else if (!l->is_var) explain_immutable(c, l->is_param ? MUT_PARAM : MUT_IMMUTABLE, name, s->line, col, "change");
                else if ((region_escape(c, l, false, NULL), arena_outer(c, l, false)))
                    arena_error(c, name, s->line, col, "change");
                else if (l->type != t->elems[i] && !widens(t->elems[i], l->type))
                    err(c, s->line, col, "'%s' is %s, but this element is %s", name, l->type->name, t->elems[i]->name);
                s->as.unpack.locals[i] = l;
                continue;
            }
            if (r.ref == REF_FIELD || r.ref == REF_SELF) {
                err(c, s->line, col, "unpack into a local variable, then assign the field");
                continue;
            }
            if (!s->as.unpack.synthetic && !can_declare(c, name, s->line, col)) continue;
            s->as.unpack.locals[i] = new_local(c, name, t->elems[i], s->as.unpack.is_var, s->line, col);
            s->as.unpack.declares[i] = true;
        }
        break;
    }
    case ST_COMP_PUSH: {
        Local *res = s->as.push.target;
        Type *want = res->type;
        if (want && is_error(want)) break;
        if (s->as.push.set) { /* a match value's case */
            Expr *v = s->as.push.value;
            Type *t = check_expr(c, v, want);
            if (want) expect_type(c, v, want, "case value");
            else if (is_error(t)) res->type = &type_error;
            else if (t->kind == TY_VOID) {
                err(c, v->line, v->col, "this doesn't produce a value for the match to give");
                res->type = &type_error;
            } else {
                res->type = t;
            }
            break;
        }
        if (s->as.push.key) { /* {k: v for ...} */
            Expr *k = s->as.push.key, *v = s->as.push.value;
            Type *kt = check_expr(c, k, want ? want->key : NULL);
            Type *vt = check_expr(c, v, want ? want->elem : NULL);
            if (want) {
                expect_type(c, k, want->key, "dict key");
                expect_type(c, v, want->elem, "dict value");
            } else if (is_error(kt) || is_error(vt)) {
                res->type = &type_error;
            } else if (!type_is_hashable(kt)) {
                err(c, k->line, k->col, "dict keys must be integers, txt or bool, not %s", kt->name);
                res->type = &type_error;
            } else if (vt->kind == TY_VOID) {
                err(c, v->line, v->col, "this doesn't produce a value to put in the dict");
                res->type = &type_error;
            } else {
                res->type = dict_of(kt, vt);
            }
        } else {
            Expr *v = s->as.push.value;
            Type *t = check_expr(c, v, want ? want->elem : NULL);
            if (want) expect_type(c, v, want->elem, "list element");
            else if (is_error(t)) res->type = &type_error;
            else if (t->kind == TY_VOID) {
                err(c, v->line, v->col, "this doesn't produce a value to put in the list");
                res->type = &type_error;
            } else res->type = list_of(t);
        }
        break;
    }
    case ST_RAISE: {
        Expr *v = s->as.raise.value;
        if (c->in_defer) err(c, s->line, s->col, "a deferred block can't raise; handle the error inside it with except");
        region_spoil_all(c);
        if (c->arenas.len) err(c, s->line, s->col, "can't raise inside 'with arena' (the error's memory is freed with the block); handle it with except");
        Type *t = check_expr(c, v, &type_errval);
        if (!is_error(t) && t->kind != TY_ERRVAL && t->kind != TY_TXT)
            err(c, v->line, v->col, "raise needs an Error or a message (txt), got %s", t->name);
        if (!fn_can_fail(c)) {
            FnDecl *fn = c->fn;
            err(c, s->line, s->col, "'%s' can't raise: declare that it can fail, e.g. -> %s!", fn ? fn->name : "this",
                fn && fn->ret && fn->ret->kind != TY_VOID ? fn->ret->name : "");
        }
        break;
    }
    }
}

/* ---- Narrowing optionals beyond `if x:` ----
   `if p.f != none:` (a field), `if x == none: return` (then the rest of the
   block) and `while x != none:` all become: a hidden variable holding the
   optional (__nN = p.f, which own.c usually borrows in place), narrowed by
   the ordinary `if __nN != none:`, with the optional's reads renamed to it up
   to the first statement that could change the optional (after that, reads
   see the optional again). Purely a rewrite before checking. */

/* A place holding an optional: a local, a field chain from a local or self,
   or a field of self by its bare name. Its type, statically (or NULL). */
static Type *narrow_place_type(Checker *c, Expr *e, const char **root, bool *self_root) {
    if (e->kind == EX_NAME) {
        if (e->as.name.module) return NULL;
        Resolved r = resolve(c, e->as.name.name);
        if (r.ref == REF_LOCAL && r.local->type) {
            *root = e->as.name.name;
            return r.local->type;
        }
        if (r.ref == REF_FIELD) {
            *self_root = true;
            return r.strukt->fields.items[r.field].type;
        }
        if (r.ref == REF_SELF) {
            *self_root = true;
            return r.strukt->type;
        }
        return NULL;
    }
    if (e->kind != EX_FIELD) return NULL;
    Type *t = narrow_place_type(c, e->as.field.object, root, self_root);
    if (!t || t->kind != TY_STRUCT) return NULL;
    int fi = find_field(t->decl, e->as.field.name);
    return fi < 0 ? NULL : t->decl->fields.items[fi].type;
}

typedef struct {
    Checker *c;
    Expr *place;      /* what is narrowed */
    const char *root; /* its local's name, or NULL when it starts at self */
    bool self_root;
    const char *hidden;
    int renamed;
    bool dry;         /* only count */
    bool fixed;       /* the root is an immutable local: nothing can change it */
} Narrow;

/* Same place as n->place? (A bare field name is the same as self.name.) */
static bool narrow_same(Narrow *n, const Expr *a, const Expr *b) {
    if (a->kind == EX_NAME && b->kind == EX_NAME) return a->as.name.name == b->as.name.name && !a->as.name.module;
    if (n->self_root && a->kind == EX_NAME && b->kind == EX_FIELD && b->as.field.object->kind == EX_NAME &&
        b->as.field.object->as.name.name == n->c->n_self)
        return a->as.name.name == b->as.field.name;
    if (n->self_root && b->kind == EX_NAME && a->kind == EX_FIELD) return narrow_same(n, b, a);
    if (a->kind == EX_FIELD && b->kind == EX_FIELD)
        return a->as.field.name == b->as.field.name && narrow_same(n, a->as.field.object, b->as.field.object);
    return false;
}

/* Does e start at the narrowed place's root (its local, or self)? */
static bool narrow_rooted(Narrow *n, const Expr *e) {
    while (e->kind == EX_FIELD || e->kind == EX_INDEX || e->kind == EX_SAFE_FIELD)
        e = e->kind == EX_INDEX ? e->as.index.object : e->as.field.object;
    if (e->kind != EX_NAME || e->as.name.module) return false;
    if (!n->self_root) return e->as.name.name == n->root;
    if (e->as.name.name == n->c->n_self) return true;
    FnDecl *fn = n->c->fn;
    return fn && fn->owner && find_field(fn->owner, e->as.name.name) >= 0;
}

static bool narrow_writes_block(Narrow *n, const Block *b);
/* Could evaluating e change the root? (Calls that could: methods on it, var
   arguments, a method of self when the place is in self.) */
static bool narrow_writes_expr(Narrow *n, const Expr *e) {
    if (!e || n->fixed) return false;
    switch (e->kind) {
    case EX_CALL: {
        const Expr *callee = e->as.call.callee;
        bool known = false; /* a call whose parameters are known not to be var */
        if (callee && callee->kind == EX_FIELD) {
            const Expr *o = callee->as.field.object;
            if (narrow_rooted(n, o)) return true; /* p.m(), p.xs.append(...) */
            if (narrow_writes_expr(n, o)) return true;
        } else if (callee && callee->kind == EX_NAME && !callee->as.name.module) {
            Resolved r = resolve(n->c, callee->as.name.name);
            if (r.ref == REF_METHOD && n->self_root) return true;
            if (r.ref == REF_BUILTIN || r.ref == REF_STRUCT || r.ref == REF_TYPE || r.ref == REF_LOCAL) known = true;
            if (r.ref == REF_FN && r.fn) {
                known = true;
                for (int i = 0; i < e->as.call.args.len && i < r.fn->params.len; i++)
                    if (r.fn->params.items[i].is_var && narrow_rooted(n, e->as.call.args.items[i].value)) return true;
            }
        } else if (callee && narrow_writes_expr(n, callee)) {
            return true;
        }
        for (int i = 0; i < e->as.call.args.len; i++) {
            const Expr *a = e->as.call.args.items[i].value;
            if (!known && narrow_rooted(n, a)) return true; /* it might be a var parameter */
            if (narrow_writes_expr(n, a)) return true;
        }
        return false;
    }
    case EX_UNARY: return narrow_writes_expr(n, e->as.unary.operand);
    case EX_BINARY: return narrow_writes_expr(n, e->as.binary.left) || narrow_writes_expr(n, e->as.binary.right);
    case EX_COND:
        return narrow_writes_expr(n, e->as.cond.cond) || narrow_writes_expr(n, e->as.cond.then) ||
               narrow_writes_expr(n, e->as.cond.els);
    case EX_FIELD: case EX_SAFE_FIELD: return narrow_writes_expr(n, e->as.field.object);
    case EX_INDEX: return narrow_writes_expr(n, e->as.index.object) || narrow_writes_expr(n, e->as.index.index);
    case EX_RANGE: return narrow_writes_expr(n, e->as.range.lo) || narrow_writes_expr(n, e->as.range.hi);
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (narrow_writes_expr(n, e->as.interp.parts.items[i].expr)) return true;
        return false;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (narrow_writes_expr(n, e->as.list.items.items[i])) return true;
        return false;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++)
            if (narrow_writes_expr(n, e->as.dict.keys.items[i]) || narrow_writes_expr(n, e->as.dict.values.items[i])) return true;
        return false;
    case EX_TRY: return narrow_writes_expr(n, e->as.try_.operand);
    case EX_SPAWN: return true;
    case EX_COMP:
        if (e->as.comp.match) return true; /* (rare: keep it simple) */
        if (e->as.comp.except || e->as.comp.loop) return true;
        if (narrow_writes_expr(n, e->as.comp.key) || narrow_writes_expr(n, e->as.comp.elem)) return true;
        for (int i = 0; i < e->as.comp.clauses.len; i++)
            if (narrow_writes_expr(n, e->as.comp.clauses.items[i].expr)) return true;
        return false;
    default: return false; /* lambdas copy what they capture */
    }
}

static bool narrow_writes_stmt(Narrow *n, const Stmt *s) {
    if (s->except) return true;
    switch (s->kind) {
    case ST_EXPR: return narrow_writes_expr(n, s->as.expr.expr);
    case ST_LET: return narrow_writes_expr(n, s->as.let.init);
    case ST_ASSIGN: return narrow_rooted(n, s->as.assign.target) || narrow_writes_expr(n, s->as.assign.target) ||
                           narrow_writes_expr(n, s->as.assign.value);
    case ST_UNPACK:
        for (int i = 0; i < s->as.unpack.names.len; i++)
            if (!n->self_root && s->as.unpack.names.items[i] == n->root) return true;
        return narrow_writes_expr(n, s->as.unpack.value);
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++)
            if (narrow_writes_expr(n, s->as.if_.conds.items[i]) || narrow_writes_block(n, &s->as.if_.blocks.items[i])) return true;
        return s->as.if_.has_else && narrow_writes_block(n, &s->as.if_.else_block);
    case ST_WHILE: return narrow_writes_expr(n, s->as.while_.cond) || narrow_writes_block(n, &s->as.while_.body);
    case ST_FOR: return narrow_writes_expr(n, s->as.for_.iter) || narrow_writes_block(n, &s->as.for_.body);
    case ST_RETURN: return narrow_writes_expr(n, s->as.ret.value);
    case ST_RAISE: return narrow_writes_expr(n, s->as.raise.value);
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) {
            const MatchArm *a = &s->as.match.arms.items[i];
            for (int k = 0; k < a->patterns.len; k++)
                for (int v = 0; v < a->patterns.items[k].var_binds.len; v++)
                    if (a->patterns.items[k].var_binds.items[v] && narrow_rooted(n, s->as.match.subject)) return true;
            if (narrow_writes_block(n, &a->body)) return true;
        }
        return narrow_writes_expr(n, s->as.match.subject);
    case ST_ARENA: return narrow_writes_block(n, &s->as.arena.body);
    case ST_UNSAFE: return narrow_writes_block(n, &s->as.unsafe.body);
    case ST_DEFER: return true; /* runs at the end, maybe after a change */
    default: return false;
    }
}

static bool narrow_writes_block(Narrow *n, const Block *b) {
    for (int i = 0; i < b->len; i++)
        if (narrow_writes_stmt(n, b->items[i])) return true;
    return false;
}

static void narrow_block(Narrow *n, Block *b);
/* Reads of the place become reads of the hidden variable, except where the
   optional itself is wanted: p?.x, p ?? d, p == none, not p. */
static void narrow_expr(Narrow *n, Expr *e) {
    if (!e) return;
    if (narrow_same(n, e, n->place)) {
        n->renamed++;
        if (!n->dry) {
            int line = e->line, col = e->col;
            memset(e, 0, sizeof *e);
            e->kind = EX_NAME;
            e->line = line;
            e->col = col;
            e->as.name.name = n->hidden;
        }
        return;
    }
    switch (e->kind) {
    case EX_CALL:
        narrow_expr(n, e->as.call.callee);
        for (int i = 0; i < e->as.call.args.len; i++) narrow_expr(n, e->as.call.args.items[i].value);
        break;
    case EX_UNARY:
        if (e->as.unary.op == TOK_NOT && narrow_same(n, e->as.unary.operand, n->place)) break;
        narrow_expr(n, e->as.unary.operand);
        break;
    case EX_BINARY: {
        TokenKind op = e->as.binary.op;
        Expr *l = e->as.binary.left, *r = e->as.binary.right;
        bool opt = op == TOK_QQ || op == TOK_AND || op == TOK_OR || /* p and ...: p as a condition */
                   ((op == TOK_EQEQ || op == TOK_BANGEQ) && (l->kind == EX_NONE || r->kind == EX_NONE));
        if (!(opt && narrow_same(n, l, n->place))) narrow_expr(n, l);
        if (!(opt && narrow_same(n, r, n->place))) narrow_expr(n, r);
        break;
    }
    case EX_COND:
        narrow_expr(n, e->as.cond.cond);
        narrow_expr(n, e->as.cond.then);
        narrow_expr(n, e->as.cond.els);
        break;
    case EX_FIELD: narrow_expr(n, e->as.field.object); break;
    case EX_SAFE_FIELD:
        if (!narrow_same(n, e->as.field.object, n->place)) narrow_expr(n, e->as.field.object);
        break;
    case EX_INDEX:
        narrow_expr(n, e->as.index.object);
        narrow_expr(n, e->as.index.index);
        break;
    case EX_RANGE:
        narrow_expr(n, e->as.range.lo);
        narrow_expr(n, e->as.range.hi);
        break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) narrow_expr(n, e->as.interp.parts.items[i].expr);
        break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) narrow_expr(n, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            narrow_expr(n, e->as.dict.keys.items[i]);
            narrow_expr(n, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: narrow_expr(n, e->as.try_.operand); break;
    case EX_COMP: /* not past a clause that reuses the name */
        if (e->as.comp.match || e->as.comp.except || e->as.comp.loop) break;
        for (int i = 0; i < e->as.comp.clauses.len; i++) {
            CompClause *cl = &e->as.comp.clauses.items[i];
            narrow_expr(n, cl->expr);
            if (cl->is_if) continue;
            bool shadows = !n->self_root && cl->var == n->root;
            for (int k = 0; k < cl->vars.len; k++) shadows |= !n->self_root && cl->vars.items[k] == n->root;
            if (shadows) return;
        }
        narrow_expr(n, e->as.comp.key);
        narrow_expr(n, e->as.comp.elem);
        break;
    default: break; /* not into lambdas: they capture by copy */
    }
}

static void narrow_stmt(Narrow *n, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: narrow_expr(n, s->as.expr.expr); break;
    case ST_LET: narrow_expr(n, s->as.let.init); break;
    case ST_ASSIGN:
        narrow_expr(n, s->as.assign.value);
        if (s->as.assign.target->kind != EX_NAME) narrow_expr(n, s->as.assign.target);
        break;
    case ST_UNPACK: narrow_expr(n, s->as.unpack.value); break;
    case ST_IF: /* `if p:` keeps testing the optional */
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            if (!narrow_same(n, s->as.if_.conds.items[i], n->place)) narrow_expr(n, s->as.if_.conds.items[i]);
            narrow_block(n, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) narrow_block(n, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        if (!narrow_same(n, s->as.while_.cond, n->place)) narrow_expr(n, s->as.while_.cond);
        narrow_block(n, &s->as.while_.body);
        break;
    case ST_FOR:
        narrow_expr(n, s->as.for_.iter);
        narrow_block(n, &s->as.for_.body);
        break;
    case ST_RETURN: narrow_expr(n, s->as.ret.value); break;
    case ST_RAISE: narrow_expr(n, s->as.raise.value); break;
    case ST_MATCH:
        narrow_expr(n, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) narrow_block(n, &s->as.match.arms.items[i].body);
        break;
    case ST_ARENA: narrow_block(n, &s->as.arena.body); break;
    case ST_UNSAFE: narrow_block(n, &s->as.unsafe.body); break;
    default: break;
    }
}

static void narrow_block(Narrow *n, Block *b) {
    for (int i = 0; i < b->len; i++) narrow_stmt(n, b->items[i]);
}

/* Rename in b from statement `from` until the first statement that could
   change the root; `p = value` there still reads the narrowed p in value. */
static int narrow_prefix(Narrow *n, Block *b, int from, bool dry) {
    n->dry = dry;
    n->renamed = 0;
    for (int i = from; i < b->len; i++) {
        Stmt *s = b->items[i];
        if (narrow_writes_stmt(n, s)) {
            if (s->kind == ST_ASSIGN && s->as.assign.op == TOK_EQ && !s->except && narrow_same(n, s->as.assign.target, n->place) &&
                !narrow_writes_expr(n, s->as.assign.value))
                narrow_expr(n, s->as.assign.value);
            break;
        }
        narrow_stmt(n, s);
    }
    return n->renamed;
}

static Expr *narrow_name(Checker *c, const char *name, int line, int col) {
    Expr *e = arena_new(c->arena, Expr);
    e->kind = EX_NAME;
    e->line = line;
    e->col = col;
    e->as.name.name = name;
    return e;
}

/* hidden != none */
static Expr *narrow_test(Checker *c, const char *hidden, TokenKind op, int line, int col) {
    Expr *none = arena_new(c->arena, Expr);
    none->kind = EX_NONE;
    none->line = line;
    none->col = col;
    Expr *b = arena_new(c->arena, Expr);
    b->kind = EX_BINARY;
    b->line = line;
    b->col = col;
    b->as.binary.op = op;
    b->as.binary.left = narrow_name(c, hidden, line, col);
    b->as.binary.right = none;
    return b;
}

static Stmt *narrow_let(Checker *c, const char *hidden, Expr *place) {
    Stmt *let = arena_new(c->arena, Stmt);
    let->kind = ST_LET;
    let->line = place->line;
    let->col = place->col;
    let->narrow_done = true;
    let->as.let.name = hidden;
    let->as.let.name_line = place->line;
    let->as.let.name_col = place->col;
    let->as.let.init = clone_expression(c->arena, place);
    return let;
}

/* The place a condition tests: `P != none` / `P` (want_none false) or
   `P == none` / `not P` (want_none true), P holding an optional. */
static Expr *narrow_cond_place(Checker *c, Expr *cond, bool want_none, Narrow *n) {
    Expr *p = NULL;
    if (!want_none && (cond->kind == EX_NAME || cond->kind == EX_FIELD)) p = cond;
    else if (want_none && cond->kind == EX_UNARY && cond->as.unary.op == TOK_NOT) p = cond->as.unary.operand;
    else if (cond->kind == EX_BINARY && cond->as.binary.op == (want_none ? TOK_EQEQ : TOK_BANGEQ) &&
             cond->as.binary.right->kind == EX_NONE)
        p = cond->as.binary.left;
    if (!p || (p->kind != EX_NAME && p->kind != EX_FIELD)) return NULL;
    n->root = NULL;
    n->self_root = false;
    Type *t = narrow_place_type(c, p, &n->root, &n->self_root);
    if (!t || t->kind != TY_OPTIONAL || (!n->root && !n->self_root)) return NULL;
    n->c = c;
    n->place = p;
    Local *rl = n->root ? find_local(c, n->root) : NULL;
    n->fixed = rl && !rl->is_var && !rl->by_ref; /* v = f() ... if not v: return ... v.lower(): v stays as it was */
    return p;
}

static void block_insert(Block *b, int i, Stmt *s) {
    vec_push(b, s);
    memmove(&b->items[i + 1], &b->items[i], (size_t)(b->len - 1 - i) * sizeof b->items[0]);
    b->items[i] = s;
}

static bool exits_block(const Block *b) {
    if (!b->len) return false;
    StmtKind k = b->items[b->len - 1]->kind;
    return k == ST_RETURN || k == ST_RAISE || k == ST_BREAK || k == ST_CONTINUE;
}

static void narrow_rewrite(Checker *c, Block *b, int i) {
    static int counter;
    Stmt *s = b->items[i];
    if (s->narrow_done) return;
    s->narrow_done = true;
    Narrow n = {0};
    if (s->kind == ST_WHILE) { /* while p != none: body  ->  while p != none: __wN = p; if __wN != none: body */
        Expr *p = narrow_cond_place(c, s->as.while_.cond, false, &n);
        if (!p) return;
        n.hidden = intern_cstr(arena_printf(c->arena, "__w%d", ++counter));
        if (!narrow_prefix(&n, &s->as.while_.body, 0, true)) {
            if (p == s->as.while_.cond) { /* while p: with nothing to narrow: still while p != none: */
                s->as.while_.cond = narrow_test(c, n.hidden, TOK_BANGEQ, p->line, p->col);
                s->as.while_.cond->as.binary.left = p;
            }
            return;
        }
        Expr *place = clone_expression(c->arena, p);
        narrow_prefix(&n, &s->as.while_.body, 0, false);
        if (p == s->as.while_.cond) { /* while p:  ->  while p != none: */
            s->as.while_.cond = narrow_test(c, n.hidden, TOK_BANGEQ, p->line, p->col);
            s->as.while_.cond->as.binary.left = p;
        }
        Stmt *inner = arena_new(c->arena, Stmt);
        inner->kind = ST_IF;
        inner->line = s->line;
        inner->col = s->col;
        inner->narrow_done = true;
        vec_push(&inner->as.if_.conds, narrow_test(c, n.hidden, TOK_BANGEQ, p->line, p->col));
        vec_push(&inner->as.if_.blocks, s->as.while_.body);
        Block body = {0};
        vec_push(&body, narrow_let(c, n.hidden, place));
        vec_push(&body, inner);
        s->as.while_.body = body;
        return;
    }
    if (s->kind != ST_IF) return;
    /* if p == none: <leaves>   rest   ->   __nN = p; if __nN != none: rest else: <leaves> */
    if (s->as.if_.conds.len == 1 && !s->as.if_.has_else && i + 1 < b->len && exits_block(&s->as.if_.blocks.items[0])) {
        Expr *p = narrow_cond_place(c, s->as.if_.conds.items[0], true, &n);
        if (p) {
            n.hidden = intern_cstr(arena_printf(c->arena, "__n%d", ++counter));
            if (narrow_prefix(&n, b, i + 1, true)) {
                Expr *place = clone_expression(c->arena, p);
                narrow_prefix(&n, b, i + 1, false);
                Block rest = {0};
                for (int k = i + 1; k < b->len; k++) vec_push(&rest, b->items[k]);
                b->len = i + 1;
                s->as.if_.else_block = s->as.if_.blocks.items[0];
                s->as.if_.has_else = true;
                s->as.if_.blocks.items[0] = rest;
                s->as.if_.conds.items[0] = narrow_test(c, n.hidden, TOK_BANGEQ, p->line, p->col);
                block_insert(b, i, narrow_let(c, n.hidden, place));
                return;
            }
        }
    }
    /* if p.f != none: block  ->  __nN = p.f; if __nN != none: block (fields; locals narrow as they are) */
    for (int k = 0; k < s->as.if_.conds.len; k++) {
        if (k > 0 && !repeatable(s->as.if_.conds.items[k - 1])) break;
        Expr *p = narrow_cond_place(c, s->as.if_.conds.items[k], false, &n);
        if (!p || (p->kind == EX_NAME && !n.self_root)) continue;
        n.hidden = intern_cstr(arena_printf(c->arena, "__n%d", ++counter));
        Block *blk = &s->as.if_.blocks.items[k];
        if (!narrow_prefix(&n, blk, 0, true)) continue;
        Expr *place = clone_expression(c->arena, p);
        narrow_prefix(&n, blk, 0, false);
        s->as.if_.conds.items[k] = narrow_test(c, n.hidden, TOK_BANGEQ, p->line, p->col);
        block_insert(b, i, narrow_let(c, n.hidden, place));
        i++;
    }
}

/* h[p], h[i] = h[i], h[p]: __upN = (h[i], h[p]) first (every value read
   before anything changes), then h[p] = __upN[0], h[i] = __upN[1]. */
static void unpack_places(Checker *c, Block *b, int i) {
    static int counter;
    Stmt *s = b->items[i];
    const char *name = intern_cstr(arena_printf(c->arena, "__up%d", ++counter));
    b->items[i] = mk_let(c, name, false, s->as.unpack.value, s->line, s->col);
    for (int k = s->as.unpack.targets.len - 1; k >= 0; k--) {
        Expr *t = s->as.unpack.targets.items[k];
        Expr *ix = arena_new(c->arena, Expr);
        ix->kind = EX_INT;
        ix->line = t->line;
        ix->col = t->col;
        ix->as.int_lit.value = (uint64_t)k;
        Expr *part = arena_new(c->arena, Expr);
        part->kind = EX_INDEX;
        part->line = t->line;
        part->col = t->col;
        part->as.index.object = mk_name(c, name, t->line, t->col);
        part->as.index.index = ix;
        Stmt *a = arena_new(c->arena, Stmt);
        a->kind = ST_ASSIGN;
        a->line = t->line;
        a->col = t->col;
        a->as.assign.target = t;
        a->as.assign.op = TOK_EQ;
        a->as.assign.value = part;
        block_insert(b, i + 1, a);
    }
}

static void check_block(Checker *c, Block *b) {
    push_scope(c);
    for (int i = 0; i < b->len; i++) {
        if (b->items[i]->kind == ST_UNPACK && b->items[i]->as.unpack.targets.len) unpack_places(c, b, i);
        if (b->items[i]->kind == ST_EXPR) sort_tuples(c, b, i);
        if (b->items[i]->kind == ST_IF || b->items[i]->kind == ST_WHILE) {
            narrow_rewrite(c, b, i);
            while (b->items[i]->kind == ST_LET && b->items[i]->narrow_done) check_stmt(c, b->items[i++]);
        }
        check_stmt(c, b->items[i]);
    }
    pop_scope(c);
}

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

static bool const_type_ok(Type *t) {
    if (t->kind == TY_LIST) return const_type_ok(t->elem);
    return t->kind == TY_INT || t->kind == TY_FLOAT || t->kind == TY_BOOL || t->kind == TY_TXT;
}

static void check_const(Checker *c, ConstDecl *cd) {
    if (cd->visit == 2) return;
    if (cd->visit == 1) {
        err(c, cd->line, cd->col, "constant '%s' depends on itself", cd->name);
        cd->type = &type_error;
        return;
    }
    cd->visit = 1;
    ModuleInfo *saved_mod = c->cur_mod;
    enter_module(c, cd->mod);
    FnDecl *saved_fn = c->fn;
    bool saved_const = c->in_const;
    /* a constant may be checked in the middle of a function: it sees none of
       that function's variables, only its own comprehension variables */
    LocalList locals = c->locals;
    IntList scopes = c->scopes;
    LocalList loopvars = c->loopvars;
    IntList arenas = c->arenas;
    struct LambdaCtx *lambda = c->lambda;
    int loop_depth = c->loop_depth;
    RegionList regions = c->regions;
    memset(&c->regions, 0, sizeof c->regions);
    memset(&c->locals, 0, sizeof c->locals);
    memset(&c->scopes, 0, sizeof c->scopes);
    memset(&c->loopvars, 0, sizeof c->loopvars);
    memset(&c->arenas, 0, sizeof c->arenas);
    c->lambda = NULL;
    c->loop_depth = 0;
    c->fn = NULL;
    c->in_const = true;
    push_scope(c);
    Type *t;
    if (cd->ann) {
        t = resolve_type(c, cd->ann);
        check_expr(c, cd->value, t);
        expect_type(c, cd->value, t, arena_printf(c->arena, "constant '%s'", cd->name));
    } else {
        t = check_expr(c, cd->value, NULL);
    }
    if (!is_error(t) && !const_type_ok(t)) {
        err(c, cd->line, cd->col, "constants can hold numbers, bools, txt and lists of them, not %s", t->name);
        t = &type_error;
    }
    cd->type = t;
    vec_free(&c->locals);
    vec_free(&c->scopes);
    vec_free(&c->loopvars);
    vec_free(&c->arenas);
    c->locals = locals;
    c->scopes = scopes;
    c->loopvars = loopvars;
    c->arenas = arenas;
    c->lambda = lambda;
    c->loop_depth = loop_depth;
    vec_free(&c->regions);
    c->regions = regions;
    c->fn = saved_fn;
    c->in_const = saved_const;
    enter_module(c, saved_mod);
    cd->visit = 2;
}

static void check_struct_layout(Checker *c, StructDecl *sd);
static void check_enum_layout(Checker *c, EnumDecl *ed);

/* The structs and enums a field of type t holds in place: itself, or inside
   an optional or a tuple (both stored inline, so Node? in Node is as
   infinite as Node). Lists, dicts and the rest hold theirs elsewhere. */
static void held_layout(Checker *c, Type *t) {
    if (!t) return;
    if (t->kind == TY_STRUCT) check_struct_layout(c, t->decl);
    else if (t->kind == TY_ENUM) check_enum_layout(c, t->enum_decl);
    else if (t->kind == TY_OPTIONAL) held_layout(c, t->elem);
    else if (t->kind == TY_TUPLE)
        for (int i = 0; i < t->nelems; i++) held_layout(c, t->elems[i]);
}

/* Is t's layout being worked out right now (a field of it would close a cycle)? */
static bool in_layout(Type *t) {
    return (t->kind == TY_STRUCT && t->decl->visit == 1) || (t->kind == TY_ENUM && t->enum_decl->visit == 1);
}

/* Do these fields need retain/release? Also checks the types they hold by
   value. A field that closes a cycle is boxed (Field.boxed) when the cycle
   can end: T? anywhere, or an enum's variant on the way (the other variants
   end it), whichever type is looked at first. Anything else that contains
   itself (next: Node in a struct, a tuple of itself) would be infinitely
   large. */
static bool fields_managed(Checker *c, FieldList *fields, bool in_enum) {
    bool managed = false;
    for (int i = 0; i < fields->len; i++) {
        Field *f = &fields->items[i];
        Type *t = f->type;
        if (!t) continue;
        Type *inner = t->kind == TY_OPTIONAL ? t->elem : t;
        if ((t->kind == TY_OPTIONAL || in_enum || inner->kind == TY_ENUM) && (inner->kind == TY_STRUCT || inner->kind == TY_ENUM) &&
            in_layout(inner)) {
            f->boxed = true;
            managed = true;
            continue;
        }
        held_layout(c, t);
        if (type_is_managed(t)) managed = true;
    }
    return managed;
}

static void check_struct_layout(Checker *c, StructDecl *sd) {
    if (sd->visit == 2 || sd->visit == 3) return; /* 3: being checked, already reported */
    enter_module(c, sd->mod);
    if (sd->visit == 1) {
        err(c, sd->line, sd->col, "struct %s contains itself, so it would be infinitely large", sd->name);
        diag_note(c->diags, sd->line, sd->col, "make the field optional (next: %s?) or hold it in a list (children: list[%s])", sd->name, sd->name);
        sd->visit = 3;
        return;
    }
    sd->visit = 1;
    sd->is_managed = fields_managed(c, &sd->fields, false);
    sd->visit = 2;
}

static void check_enum_layout(Checker *c, EnumDecl *ed) {
    if (ed->visit == 2 || ed->visit == 3) return; /* 3: being checked, already reported */
    enter_module(c, ed->mod);
    if (ed->visit == 1) {
        err(c, ed->line, ed->col, "enum %s contains itself, so it would be infinitely large", ed->name);
        diag_note(c->diags, ed->line, ed->col, "hold it in a list instead, e.g. items: list[%s]", ed->name);
        ed->visit = 3;
        return;
    }
    ed->visit = 1;
    bool managed = false;
    for (int i = 0; i < ed->variants.len; i++)
        if (fields_managed(c, &ed->variants.items[i].fields, true)) managed = true;
    ed->is_managed = managed;
    ed->visit = 2;
}

/* A default value is generated again at every call that uses it, so it
   can't contain code that becomes a function or a hidden loop. */
static bool default_ok(Expr *e) {
    if (!e) return true;
    switch (e->kind) {
    case EX_LAMBDA: case EX_COMP: return false;
    case EX_UNARY: return default_ok(e->as.unary.operand);
    case EX_BINARY: return default_ok(e->as.binary.left) && default_ok(e->as.binary.right);
    case EX_COND: return default_ok(e->as.cond.cond) && default_ok(e->as.cond.then) && default_ok(e->as.cond.els);
    case EX_FIELD: case EX_SAFE_FIELD: return default_ok(e->as.field.object);
    case EX_INDEX: return default_ok(e->as.index.object) && default_ok(e->as.index.index);
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (!default_ok(e->as.list.items.items[i])) return false;
        return true;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++)
            if (!default_ok(e->as.dict.keys.items[i]) || !default_ok(e->as.dict.values.items[i])) return false;
        return true;
    case EX_CALL:
        for (int i = 0; i < e->as.call.args.len; i++)
            if (!default_ok(e->as.call.args.items[i].value)) return false;
        return default_ok(e->as.call.callee);
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (!default_ok(e->as.interp.parts.items[i].expr)) return false;
        return true;
    default: return true;
    }
}

static void check_defaults(Checker *c, FnDecl *fn) {
    bool seen = false;
    for (int i = 0; i < fn->params.len; i++) {
        Param *p = &fn->params.items[i];
        if (!p->default_value) {
            if (seen) err(c, p->line, p->col, "parameter '%s' needs a default value too: parameters with defaults come last", p->name);
            continue;
        }
        seen = true;
        Expr *d = p->default_value;
        if (fn->is_extern) err(c, d->line, d->col, "extern functions can't have default values");
        else if (p->is_var) err(c, d->line, d->col, "var parameters can't have default values");
        else if (!default_ok(d)) err(c, d->line, d->col, "a default value can't contain a lambda or a comprehension");
        else {
            check_expr(c, d, p->local->type);
            expect_type(c, d, p->local->type, arena_printf(c->arena, "default value of '%s'", p->name));
        }
    }
}

static void check_signature(Checker *c, FnDecl *fn) {
    enter_module(c, fn->mod);
    if (fn->type_params.len) { /* fn f[T](...): checked per use, with T known */
        if (fn->owner) err(c, fn->line, fn->col, "methods can't have type parameters (the struct can: struct Box[T]:)");
        if (fn->is_extern) err(c, fn->line, fn->col, "extern functions can't have type parameters");
        for (int i = 0; i < fn->params.len; i++)
            if (!fn->params.items[i].type_expr)
                err(c, fn->params.items[i].line, fn->params.items[i].col, "parameter '%s' needs a type in a function with type parameters", fn->params.items[i].name);
        fn->is_generic = true;
        return;
    }
    bool untyped = false;
    for (int i = 0; i < fn->params.len; i++) untyped |= fn->params.items[i].type_expr == NULL;
    if (fn->is_extern) { /* C functions: numbers, bools and txt cross the boundary */
        for (int i = 0; i < fn->params.len; i++) {
            Param *p = &fn->params.items[i];
            if (!p->type_expr) {
                err(c, p->line, p->col, "extern function parameters need types");
                untyped = false;
                continue;
            }
            if (p->is_var) err(c, p->line, p->col, "extern functions can't take var parameters");
        }
    }
    if (untyped && !fn->owner) { /* generic: each use gets its own checked copy */
        fn->is_generic = true;
        for (int i = 0; i < fn->params.len; i++)
            if (fn->params.items[i].default_value)
                err(c, fn->params.items[i].line, fn->params.items[i].col,
                    "a parameter with a default value needs a type (generic functions can't have defaults yet)");
        for (int i = 0; i < fn->params.len; i++)
            for (int j = 0; j < i; j++)
                if (fn->params.items[j].name == fn->params.items[i].name)
                    err(c, fn->params.items[i].line, fn->params.items[i].col, "parameter '%s' is listed twice", fn->params.items[i].name);
        return;
    }
    for (int i = 0; i < fn->params.len; i++) {
        Param *p = &fn->params.items[i];
        for (int j = 0; j < i; j++)
            if (fn->params.items[j].name == p->name) err(c, p->line, p->col, "parameter '%s' is listed twice", p->name);
        Type *t;
        if (!p->type_expr) {
            err(c, p->line, p->col, "method parameter '%s' needs a type, e.g. %s: int (only functions can be generic)",
                p->name, p->name);
            t = &type_error;
        } else {
            t = resolve_value_type(c, p->type_expr);
        }
        Local *l = arena_new(c->arena, Local);
        l->name = p->name;
        l->line = p->line;
        l->col = p->col;
        l->type = t;
        l->is_var = p->is_var;
        l->is_param = true;
        l->by_ref = p->is_var || t->kind == TY_STRUCT;
        l->id = fn->local_count++;
        p->local = l;
    }
    fn->ret = fn->ret_expr ? resolve_type(c, fn->ret_expr) : &type_void;
    if (fn->is_extern) {
        for (int i = 0; i < fn->params.len; i++) {
            Type *t = fn->params.items[i].local->type;
            if (!is_error(t) && !type_is_numeric(t) && t->kind != TY_BOOL && t->kind != TY_TXT && t->kind != TY_PTR)
                err(c, fn->params.items[i].line, fn->params.items[i].col,
                    "extern functions take numbers, bool, txt or ptr[T], not %s", t->name);
        }
        Type *r = fn->ret;
        /* the one exception: net's socket keeper, a channel[int] the runtime makes (messer_rt.h) */
        bool keeper = r->kind == TY_CHAN && fn->c_name && !strcmp(fn->c_name, "msr_net_keeper");
        if (!is_error(r) && !keeper && r->kind != TY_VOID && !type_is_numeric(r) && r->kind != TY_BOOL && r->kind != TY_TXT && r->kind != TY_PTR)
            err(c, fn->line, fn->col, "extern functions return numbers, bool, txt, ptr[T] or nothing, not %s", r->name);
    } else {
        for (int i = 0; i < fn->params.len; i++) {
            Type *t = fn->params.items[i].local->type;
            if (t->kind == TY_PTR || ptr_nested(t))
                err(c, fn->params.items[i].line, fn->params.items[i].col,
                    "only extern functions can take raw pointers; keep ptr values inside the unsafe: block that made them");
        }
        if (fn->ret->kind == TY_PTR || ptr_nested(fn->ret))
            err(c, fn->line, fn->col, "only extern functions can return raw pointers");
    }
}

static void check_fn_body(Checker *c, FnDecl *fn) {
    c->fn = fn;
    c->unsafe_depth = 0; /* unsafe never reaches into another function */
    enter_module(c, fn->mod);
    c->locals.len = 0;
    c->scopes.len = 0;
    c->loop_depth = 0;
    push_scope(c);
    for (int i = 0; i < fn->params.len; i++) {
        Param *p = &fn->params.items[i];
        if (fn->owner && find_field(fn->owner, p->name) >= 0) {
            /* allowed: the parameter shadows the field; use self.name for the field */
        }
        vec_push(&c->locals, p->local);
    }
    check_block(c, &fn->body);
    bool may_fall_off = fn->ret && fn->ret->kind == TY_RESULT && fn->ret->elem->kind == TY_VOID; /* -> ! */
    if (fn->ret && fn->ret->kind != TY_VOID && !may_fall_off && !is_error(fn->ret) && !block_returns(&fn->body)) {
        bool just_pass = fn->body.len == 1 && fn->body.items[0]->kind == ST_PASS;
        err(c, fn->line, fn->col, "'%s' must return %s on every path, but the end of the function can be reached%s",
            fn->name, fn->ret->name,
            just_pass ? " (to write it later, make its body ... : it compiles, and stops the program if called)" : "");
    }
    pop_scope(c);
    c->fn = NULL;
}

static void check_duplicates(Checker *c) {
    Module *m = c->mod;
    typedef struct {
        const char *name;
        int line, col;
        ModuleInfo *mod;
    } G;
    Vec(G) seen = {0};
    for (int i = 0; i < m->consts.len; i++) vec_push(&seen, ((G){m->consts.items[i]->name, m->consts.items[i]->line, m->consts.items[i]->col, m->consts.items[i]->mod}));
    for (int i = 0; i < m->structs.len; i++) vec_push(&seen, ((G){m->structs.items[i]->name, m->structs.items[i]->line, m->structs.items[i]->col, m->structs.items[i]->mod}));
    for (int i = 0; i < m->fns.len; i++) vec_push(&seen, ((G){m->fns.items[i]->name, m->fns.items[i]->line, m->fns.items[i]->col, m->fns.items[i]->mod}));
    for (int i = 0; i < m->enums.len; i++) vec_push(&seen, ((G){m->enums.items[i]->name, m->enums.items[i]->line, m->enums.items[i]->col, m->enums.items[i]->mod}));
    for (int i = 0; i < m->ifaces.len; i++) vec_push(&seen, ((G){m->ifaces.items[i]->name, m->ifaces.items[i]->line, m->ifaces.items[i]->col, m->ifaces.items[i]->mod}));
    /* (module, name) -> the first G with it, in a hash table (a scan of the
       earlier ones per name grew with the square of the program) */
    size_t cap = 64;
    while (cap < (size_t)seen.len * 2 + 16) cap *= 2;
    int *first = malloc(sizeof(int) * cap);
    if (!first) {
        fprintf(stderr, "messer: out of memory\n");
        exit(1);
    }
    for (size_t k = 0; k < cap; k++) first[k] = -1;
    for (int i = 0; i < seen.len; i++) {
        G *g = &seen.items[i];
        enter_module(c, g->mod);
        size_t h = decl_hash(g->mod, g->name) & (cap - 1);
        while (first[h] >= 0 && !(seen.items[first[h]].mod == g->mod && seen.items[first[h]].name == g->name)) h = (h + 1) & (cap - 1);
        if (first[h] >= 0) {
            G *j = &seen.items[first[h]];
            err(c, g->line, g->col, "'%s' is already defined", g->name);
            diag_note(c->diags, j->line, j->col, "first defined here");
        } else {
            first[h] = i;
        }
        if (type_name_index(g->name) >= 0) err(c, g->line, g->col, "'%s' is a built-in type name", g->name);
        if (builtin_index(g->name) >= 0) err(c, g->line, g->col, "'%s' is a built-in function name", g->name);
    }
    free(first);
    vec_free(&seen);

    /* imports: names must exist, be public, and not clash with this file's own names */
    for (int i = 0; i < m->modules.len; i++) {
        ModuleInfo *mi = m->modules.items[i];
        enter_module(c, mi);
        for (int k = 0; k < mi->imports.len; k++) {
            ImportDecl *im = &mi->imports.items[k];
            if (!im->target) continue;
            if (!im->is_from) {
                if (lookup_decl(c, mi, im->alias).ref != REF_NONE)
                    err(c, im->line, im->col, "'%s' is both an imported module and a name in this file", im->alias);
                continue;
            }
            for (int n = 0; n < im->names.len; n++) {
                const char *name = im->names.items[n];
                int col = im->name_cols.items[n];
                if (lookup_decl(c, im->target, name).ref == REF_NONE)
                    err(c, im->line, col, "module %s has no '%s'", im->module, name);
                else if (is_private(name))
                    err(c, im->line, col, "'%s' is private to module %s (names starting with _ aren't exported)", name, im->module);
                else if (lookup_decl(c, mi, im->locals.items[n]).ref != REF_NONE)
                    err(c, im->line, col, "'%s' is imported from %s but also defined in this file", im->locals.items[n],
                        im->module);
            }
        }
    }
    for (int i = 0; i < m->enums.len; i++) {
        EnumDecl *ed = m->enums.items[i];
        enter_module(c, ed->mod);
        for (int a = 0; a < ed->variants.len; a++) {
            Variant *v = &ed->variants.items[a];
            for (int b = 0; b < a; b++)
                if (v->name == ed->variants.items[b].name)
                    err(c, v->line, v->col, "variant '%s' is defined twice", v->name);
            for (int f = 0; f < v->fields.len; f++)
                for (int g = 0; g < f; g++)
                    if (v->fields.items[f].name == v->fields.items[g].name)
                        err(c, v->fields.items[f].line, v->fields.items[f].col, "field '%s' is defined twice",
                            v->fields.items[f].name);
        }
        if (ed->variants.len == 0) err(c, ed->line, ed->col, "enum %s needs at least one variant", ed->name);
    }

    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *sd = m->structs.items[i];
        enter_module(c, sd->mod);
        for (int a = 0; a < sd->fields.len; a++) {
            for (int b = 0; b < a; b++)
                if (sd->fields.items[a].name == sd->fields.items[b].name)
                    err(c, sd->fields.items[a].line, sd->fields.items[a].col, "field '%s' is defined twice",
                        sd->fields.items[a].name);
            if (sd->fields.items[a].name == c->n_self)
                err(c, sd->fields.items[a].line, sd->fields.items[a].col, "a field can't be called 'self'");
        }
        for (int a = 0; a < sd->methods.len; a++) {
            FnDecl *md = sd->methods.items[a];
            for (int b = 0; b < a; b++)
                if (md->name == sd->methods.items[b]->name)
                    err(c, md->line, md->col, "method '%s' is defined twice", md->name);
            if (find_field(sd, md->name) >= 0)
                err(c, md->line, md->col, "'%s' is both a field and a method of %s", md->name, sd->name);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Lost changes: var n = tree.nodes[i]; n.seen = true -- n is a copy   */
/* (values aren't shared), so if nothing reads n after changing it,    */
/* the change goes nowhere. Almost always the program meant to change  */
/* tree.nodes[i]: a warning says so and how to write it back.          */
/* ------------------------------------------------------------------ */

typedef struct {
    Local *l;
    Stmt *decl;
    Expr *src;       /* the place it copies */
    int depth;       /* loops around the declaration */
    int first_change; /* earliest position from which a read sees a change (INT_MAX: none yet) */
    int last_read;
    Expr *change;    /* the first change, for the message */
    int last_change; /* latest position of a change (-1: none) */
    Expr *last_at;   /* that change's variable name, for the message */
    Expr *last_src;  /* what the variable copied then (NULL: its own value, no warning) */
    Expr *first_src; /* what it copied at the first change */
} LostVar;

typedef struct {
    Vec(LostVar) vars;
    Vec(int) loop_start; /* positions where the loops being walked start */
    int seq;
} Lost;

static LostVar *lost_var(Lost *x, Expr *e) {
    while (e->kind == EX_FIELD || e->kind == EX_INDEX) e = e->kind == EX_FIELD ? e->as.field.object : e->as.index.object;
    if (e->kind != EX_NAME || e->as.name.ref != REF_LOCAL) return NULL;
    for (int i = 0; i < x->vars.len; i++)
        if (x->vars.items[i].l == e->as.name.local) return &x->vars.items[i];
    return NULL;
}

static void lost_expr(Lost *x, Expr *e);
static void lost_block(Lost *x, Block *b);

/* A change of v at the current position: in a loop the declaration isn't
   in, every read from the loop's start on may see it. */
static void lost_changed(Lost *x, LostVar *v, Expr *at) {
    int pos = x->seq;
    if (x->loop_start.len > v->depth) pos = x->loop_start.items[v->depth];
    if (pos < v->first_change) v->first_change = pos;
    while (at->kind == EX_FIELD || at->kind == EX_INDEX) at = at->kind == EX_FIELD ? at->as.field.object : at->as.index.object;
    if (!v->change) { /* (the variable's name, for the message) */
        v->change = at;
        v->first_src = v->src;
    }
    if (pos >= v->last_change) {
        v->last_change = pos;
        v->last_at = at;
        v->last_src = v->src;
    }
}

/* p.f[i].g changed: the indexes are read, the variable isn't */
static void lost_place_parts(Lost *x, Expr *e) {
    while (e->kind == EX_FIELD || e->kind == EX_INDEX) {
        if (e->kind == EX_INDEX) lost_expr(x, e->as.index.index);
        e = e->kind == EX_FIELD ? e->as.field.object : e->as.index.object;
    }
    if (e->kind != EX_NAME) lost_expr(x, e);
}

static void lost_expr(Lost *x, Expr *e) {
    if (!e) return;
    x->seq++;
    switch (e->kind) {
    case EX_NAME: {
        LostVar *v = lost_var(x, e);
        if (v) v->last_read = x->seq;
        break;
    }
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) lost_expr(x, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: lost_expr(x, e->as.unary.operand); break;
    case EX_BINARY:
        lost_expr(x, e->as.binary.left);
        lost_expr(x, e->as.binary.right);
        break;
    case EX_COND:
        lost_expr(x, e->as.cond.cond);
        lost_expr(x, e->as.cond.then);
        lost_expr(x, e->as.cond.els);
        break;
    case EX_CALL: {
        Expr *recv = e->as.call.receiver;
        FnDecl *fn = e->as.call.fn;
        bool changes_recv = recv && ((e->as.call.kind == CALL_BUILTIN && e->as.call.has_var_arg) ||
                                     (e->as.call.kind == CALL_METHOD && fn && fn->is_mutating));
        lost_expr(x, e->as.call.callee);
        for (int i = 0; i < e->as.call.args.len; i++) {
            Expr *a = e->as.call.args.items[i].value;
            bool var_arg = fn && e->as.call.kind != CALL_BUILTIN && i < fn->params.len && fn->params.items[i].is_var;
            LostVar *v = var_arg ? lost_var(x, a) : NULL;
            if (v) {
                lost_place_parts(x, a);
                v->last_read = x->seq; /* the function sees what it had: a read too */
                lost_changed(x, v, a);
            } else {
                lost_expr(x, a);
            }
        }
        if (recv) {
            LostVar *v = changes_recv ? lost_var(x, recv) : NULL;
            if (v) {
                lost_place_parts(x, recv);
                lost_changed(x, v, recv);
            } else {
                lost_expr(x, recv);
            }
        }
        break;
    }
    case EX_FIELD:
    case EX_SAFE_FIELD: lost_expr(x, e->as.field.object); break;
    case EX_INDEX:
        lost_expr(x, e->as.index.object);
        lost_expr(x, e->as.index.index);
        break;
    case EX_RANGE:
        lost_expr(x, e->as.range.lo);
        lost_expr(x, e->as.range.hi);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) lost_expr(x, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            lost_expr(x, e->as.dict.keys.items[i]);
            lost_expr(x, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: lost_expr(x, e->as.try_.operand); break;
    case EX_BOX: lost_expr(x, e->as.box.operand); break;
    case EX_SPAWN: lost_expr(x, e->as.spawn.call); break;
    case EX_COMP:
        if (e->as.comp.loop) lost_block(x, e->as.comp.loop);
        break;
    case EX_LAMBDA: /* a lambda reads what it captures */
        for (int i = 0; i < e->as.lambda.captures.len; i++)
            for (int k = 0; k < x->vars.len; k++)
                if (x->vars.items[k].l == e->as.lambda.captures.items[i]) x->vars.items[k].last_read = INT_MAX;
        break;
    default: break;
    }
}

/* var x = <a part of another variable>: p.f, xs[i], d[k], a field of self */
static bool copies_a_part(Expr *e) {
    if (e->kind == EX_NAME) return e->as.name.ref == REF_FIELD;
    if (e->kind != EX_FIELD && e->kind != EX_INDEX) return false;
    Type *t = e->kind == EX_FIELD ? e->as.field.object->type : e->as.index.object->type;
    if (!t || !(t->kind == TY_STRUCT || t->kind == TY_LIST || t->kind == TY_DICT)) return false;
    while (e->kind == EX_FIELD || e->kind == EX_INDEX) e = e->kind == EX_FIELD ? e->as.field.object : e->as.index.object;
    return e->kind == EX_NAME && (e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD);
}

/* ... or another variable's whole value (var node = root) */
static bool copies_a_value(Expr *e, Local *self) {
    if (copies_a_part(e)) return true;
    return e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local && e->as.name.local != self;
}

static void lost_stmt(Lost *x, Stmt *s) {
    x->seq++;
    switch (s->kind) {
    case ST_EXPR: lost_expr(x, s->as.expr.expr); break;
    case ST_LET: {
        lost_expr(x, s->as.let.init);
        Local *l = s->as.let.local;
        if (l && l->is_var && s->as.let.init && (type_is_managed(l->type) || l->type->kind == TY_STRUCT) &&
            copies_a_value(s->as.let.init, l)) {
            LostVar v = {l, s, s->as.let.init, x->loop_start.len, INT_MAX, -1, NULL, -1, NULL, NULL, NULL};
            vec_push(&x->vars, v);
        }
        break;
    }
    case ST_ASSIGN: {
        Expr *t = s->as.assign.target;
        LostVar *v = (t->kind == EX_FIELD || t->kind == EX_INDEX) ? lost_var(x, t) : NULL;
        lost_expr(x, s->as.assign.value);
        if (v) {
            lost_place_parts(x, t);
            lost_changed(x, v, t);
        } else if (t->kind != EX_NAME) {
            lost_expr(x, t);
        } else if (s->as.assign.op == TOK_EQ) { /* node = node.children[ch]: now a copy of that (or a value of its own) */
            LostVar *w = lost_var(x, t);
            if (w) w->src = copies_a_value(s->as.assign.value, w->l) ? s->as.assign.value : NULL;
        }
        break;
    }
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            lost_expr(x, s->as.if_.conds.items[i]);
            lost_block(x, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) lost_block(x, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        vec_push(&x->loop_start, x->seq);
        lost_expr(x, s->as.while_.cond);
        lost_block(x, &s->as.while_.body);
        x->loop_start.len--;
        break;
    case ST_FOR:
        lost_expr(x, s->as.for_.iter);
        lost_expr(x, s->as.for_.lo);
        lost_expr(x, s->as.for_.hi);
        lost_expr(x, s->as.for_.step);
        vec_push(&x->loop_start, x->seq);
        lost_block(x, &s->as.for_.body);
        x->loop_start.len--;
        break;
    case ST_RETURN: lost_expr(x, s->as.ret.value); break;
    case ST_MATCH: {
        LostVar *v = s->as.match.by_ref ? lost_var(x, s->as.match.subject) : NULL;
        if (v) { /* var names change it */
            lost_place_parts(x, s->as.match.subject);
            lost_changed(x, v, s->as.match.subject);
        } else {
            lost_expr(x, s->as.match.subject);
        }
        for (int i = 0; i < s->as.match.arms.len; i++) lost_block(x, &s->as.match.arms.items[i].body);
        break;
    }
    case ST_RAISE: lost_expr(x, s->as.raise.value); break;
    case ST_COMP_PUSH:
        lost_expr(x, s->as.push.key);
        lost_expr(x, s->as.push.value);
        break;
    case ST_UNPACK: lost_expr(x, s->as.unpack.value); break;
    case ST_DEFER: { /* runs at the end: everything it reads, it reads last */
        int before = x->seq;
        lost_block(x, &s->as.defer.body);
        for (int i = 0; i < x->vars.len; i++)
            if (x->vars.items[i].last_read > before) x->vars.items[i].last_read = INT_MAX;
        break;
    }
    case ST_ARENA: lost_block(x, &s->as.arena.body); break;
    case ST_UNSAFE: lost_block(x, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) lost_block(x, &s->except->body);
}

static void lost_block(Lost *x, Block *b) {
    for (int i = 0; i < b->len; i++) lost_stmt(x, b->items[i]);
}

/* The place as written: tree.nodes[i], self.items["a"] ("..." for anything
   longer than a name or a literal inside brackets). */
static void place_text(StrBuf *sb, Expr *e) {
    switch (e->kind) {
    case EX_NAME: sb_printf(sb, "%s", e->as.name.name); break;
    case EX_FIELD:
        place_text(sb, e->as.field.object);
        sb_printf(sb, ".%s", e->as.field.name);
        break;
    case EX_INDEX: {
        place_text(sb, e->as.index.object);
        Expr *i = e->as.index.index;
        if (i->kind == EX_NAME) sb_printf(sb, "[%s]", i->as.name.name);
        else if (i->kind == EX_INT) sb_printf(sb, "[%lld]", (long long)i->as.int_lit.value);
        else if (i->kind == EX_STRING) sb_printf(sb, "[\"%.*s\"]", i->as.str.len, i->as.str.bytes);
        else sb_printf(sb, "[...]");
        break;
    }
    default: sb_printf(sb, "..."); break;
    }
}

static void lost_fn(Checker *c, FnDecl *fn) {
    if (!fn || fn->is_extern || fn->is_generic) return;
    Lost x = {0};
    lost_block(&x, &fn->body);
    for (int i = 0; i < x.vars.len; i++) {
        LostVar *v = &x.vars.items[i];
        Expr *at = v->change, *src = v->first_src;
        if (!v->change) continue;
        if (v->last_read >= v->first_change) { /* read after some change: is the last change read? */
            if (!v->last_src || v->last_read >= v->last_change) continue;
            at = v->last_at;
            src = v->last_src;
        }
        if (!src) continue;
        StrBuf sb = {0};
        place_text(&sb, src);
        enter_module(c, fn->mod);
        diag_warning(c->diags, at->line, at->col,
                     "this changes '%s', a copy of %s, and nothing uses '%s' afterwards: the change is lost",
                     v->l->name, sb.data, v->l->name);
        diag_note(c->diags, v->decl->line, v->decl->col,
                  "values are copied, not shared; to change %s, write it back when done: %s = %s",
                  sb.data, sb.data, v->l->name);
        sb_free(&sb);
    }
    vec_free(&x.vars);
    vec_free(&x.loop_start);
}

/* ------------------------------------------------------------------ */
/* Generic structs: struct Heap[T] is a pattern; each use with types   */
/* (Heap[int]) makes an instance, a struct of its own (C: S_Heap__g1)   */
/* that goes through the passes the program's structs went through so  */
/* far, then joins them; the backends only ever see instances.         */
/* ------------------------------------------------------------------ */

/* The checker's state around a function body, set aside while something
   else (a struct instance's defaults) is checked in the middle of it. */
typedef struct {
    FnDecl *fn;
    ModuleInfo *mod;
    bool in_const;
    int loop_depth, unsafe_depth, in_defer;
    RegionList regions;
    Expr *allow;
    LocalList locals, loopvars;
    IntList scopes, arenas;
    struct LambdaCtx *lambda;
    StructDecl *tbind;
} Saved;

static void save_state(Checker *c, Saved *s) {
    s->fn = c->fn;
    s->mod = c->cur_mod;
    s->in_const = c->in_const;
    s->loop_depth = c->loop_depth;
    s->unsafe_depth = c->unsafe_depth;
    s->in_defer = c->in_defer;
    s->regions = c->regions;
    s->allow = c->allow_result_for;
    s->locals = c->locals;
    s->loopvars = c->loopvars;
    s->scopes = c->scopes;
    s->arenas = c->arenas;
    s->lambda = c->lambda;
    s->tbind = c->tbind;
    memset(&c->regions, 0, sizeof c->regions);
    memset(&c->locals, 0, sizeof c->locals);
    memset(&c->loopvars, 0, sizeof c->loopvars);
    memset(&c->scopes, 0, sizeof c->scopes);
    memset(&c->arenas, 0, sizeof c->arenas);
    c->fn = NULL;
    c->in_const = false;
    c->loop_depth = c->unsafe_depth = c->in_defer = 0;
    c->allow_result_for = NULL;
    c->lambda = NULL;
}

static void restore_state(Checker *c, Saved *s) {
    vec_free(&c->regions);
    vec_free(&c->locals);
    vec_free(&c->loopvars);
    vec_free(&c->scopes);
    vec_free(&c->arenas);
    c->fn = s->fn;
    c->in_const = s->in_const;
    c->loop_depth = s->loop_depth;
    c->unsafe_depth = s->unsafe_depth;
    c->in_defer = s->in_defer;
    c->regions = s->regions;
    c->allow_result_for = s->allow;
    c->locals = s->locals;
    c->loopvars = s->loopvars;
    c->scopes = s->scopes;
    c->arenas = s->arenas;
    c->lambda = s->lambda;
    c->tbind = s->tbind;
    enter_module(c, s->mod);
}

/* Pass 2 for an instance: field types and method signatures, with its type
   parameters standing for its types. */
static void inst_signatures(Checker *c, StructDecl *s) {
    StructDecl *tb = c->tbind;
    ModuleInfo *mod = c->cur_mod;
    s->stage = 2;
    c->tbind = s;
    enter_module(c, s->mod);
    for (int f = 0; f < s->fields.len; f++) {
        Field *fd = &s->fields.items[f];
        fd->type = resolve_value_type(c, fd->type_expr);
        if (fd->type->kind == TY_PTR || ptr_nested(fd->type)) {
            err(c, fd->line, fd->col, "struct fields can't be raw pointers (they only live inside unsafe: blocks)");
            fd->type = &type_error;
        }
    }
    for (int k = 0; k < s->methods.len; k++) check_signature(c, s->methods.items[k]);
    c->tbind = tb;
    enter_module(c, mod);
}

static void check_struct_layout(Checker *c, StructDecl *sd);
static void inst_layout(Checker *c, StructDecl *s) {
    ModuleInfo *mod = c->cur_mod;
    s->stage = 3;
    check_struct_layout(c, s);
    enter_module(c, mod);
}

static void check_defaults(Checker *c, FnDecl *fn);
static void inst_defaults(Checker *c, StructDecl *s) {
    s->stage = 4;
    Saved sv;
    save_state(c, &sv);
    c->tbind = s;
    enter_module(c, s->mod);
    for (int k = 0; k < s->methods.len; k++) check_defaults(c, s->methods.items[k]);
    for (int f = 0; f < s->fields.len; f++) {
        Field *fd = &s->fields.items[f];
        if (!fd->default_value) continue;
        c->fn = NULL;
        c->locals.len = 0;
        check_expr(c, fd->default_value, fd->type);
        expect_type(c, fd->default_value, fd->type, arena_printf(c->arena, "default of '%s'", fd->name));
    }
    restore_state(c, &sv);
}

static void check_fn_body(Checker *c, FnDecl *fn);
static void inst_bodies(Checker *c, StructDecl *s) {
    s->stage = 5;
    StructDecl *tb = c->tbind;
    c->tbind = s;
    for (int k = 0; k < s->methods.len; k++) check_fn_body(c, s->methods.items[k]);
    c->tbind = tb;
}

/* A method of g, copied for the instance s (unchecked: the passes check it). */
static FnDecl *clone_method(Checker *c, FnDecl *m, StructDecl *s) {
    FnDecl *nm = arena_new(c->arena, FnDecl);
    *nm = *m;
    nm->owner = s;
    nm->body = clone_block(c->arena, &m->body);
    Param *ps = arena_alloc(c->arena, sizeof(Param) * (size_t)(m->params.len + 1));
    for (int i = 0; i < m->params.len; i++) {
        ps[i] = m->params.items[i];
        ps[i].type_expr = clone_type(c->arena, m->params.items[i].type_expr);
        ps[i].default_value = clone_expression(c->arena, m->params.items[i].default_value);
        ps[i].local = NULL;
    }
    nm->params.items = ps;
    nm->params.len = nm->params.cap = m->params.len;
    nm->ret_expr = clone_type(c->arena, m->ret_expr);
    nm->ret = NULL;
    memset(&nm->instances, 0, sizeof nm->instances);
    memset(&nm->self_calls, 0, sizeof nm->self_calls);
    nm->local_count = 0;
    nm->is_mutating = nm->writes_self = false;
    return nm;
}

/* The instance of generic struct g for these types: made once, then reused. */
static StructDecl *instantiate_struct(Checker *c, StructDecl *g, Type **types) {
    int n = g->type_params.len;
    for (int i = 0; i < g->instances.len; i++) {
        StructDecl *in = g->instances.items[i];
        bool same = true;
        for (int k = 0; k < n && same; k++) same = in->bindings[k] == types[k];
        if (same) return in;
    }
    StructDecl *s = arena_new(c->arena, StructDecl);
    *s = *g;
    memset(&s->type_params, 0, sizeof s->type_params);
    memset(&s->instances, 0, sizeof s->instances);
    s->generic_of = g;
    s->bindings = arena_alloc(c->arena, sizeof(Type *) * (size_t)(n + 1));
    memcpy(s->bindings, types, sizeof(Type *) * (size_t)n);
    s->instance_id = g->instances.len + 1;
    s->stage = 1;
    s->visit = 0;
    s->is_managed = false;
    Field *fs = arena_alloc(c->arena, sizeof(Field) * (size_t)(g->fields.len + 1));
    for (int f = 0; f < g->fields.len; f++) {
        fs[f] = g->fields.items[f];
        fs[f].type_expr = clone_type(c->arena, g->fields.items[f].type_expr);
        fs[f].default_value = clone_expression(c->arena, g->fields.items[f].default_value);
        fs[f].type = NULL;
    }
    s->fields.items = fs;
    s->fields.len = s->fields.cap = g->fields.len;
    memset(&s->methods, 0, sizeof s->methods);
    for (int k = 0; k < g->methods.len; k++) vec_push(&s->methods, clone_method(c, g->methods.items[k], s));
    StrBuf sb = {0};
    sb_printf(&sb, "%s[", g->name);
    for (int k = 0; k < n; k++) sb_printf(&sb, "%s%s", k ? ", " : "", types[k]->name);
    sb_printf(&sb, "]");
    Type *t = arena_new(c->arena, Type);
    t->kind = TY_STRUCT;
    t->name = arena_strndup(c->arena, sb.data, (size_t)sb.len);
    sb_free(&sb);
    t->decl = s;
    s->type = t;
    vec_push(&g->instances, s);
    vec_push(&c->insts, s);
    /* the passes already run for the program's structs (the rest: by them) */
    if (c->phase >= 2) inst_signatures(c, s);
    if (c->phase > 3) inst_layout(c, s);
    if (c->phase > 4) inst_defaults(c, s);
    return s;
}

/* A name that may be a generic struct: Heap[int] -> its instance. */
static Type *generic_use(Checker *c, TypeExpr *te, Type *t) {
    StructDecl *sd = t && t->kind == TY_STRUCT ? t->decl : NULL;
    if (!sd || !sd->type_params.len) {
        if (te->args.len) {
            err(c, te->line, te->col, "'%s' doesn't take type arguments", te->name);
            return &type_error;
        }
        return t;
    }
    if (!te->args.len) {
        if (c->tbind && c->tbind->generic_of == sd) return c->tbind->type; /* Heap inside Heap[int]'s own code */
        err(c, te->line, te->col, "%s is generic: say what it holds, e.g. %s[int]", sd->name, sd->name);
        return &type_error;
    }
    if (te->args.len != sd->type_params.len) {
        err(c, te->line, te->col, "%s takes %d type argument%s, got %d", sd->name, sd->type_params.len,
            sd->type_params.len == 1 ? "" : "s", te->args.len);
        return &type_error;
    }
    Type *types[16];
    for (int i = 0; i < te->args.len && i < 16; i++) {
        types[i] = resolve_value_type(c, te->args.items[i]);
        if (is_error(types[i])) return &type_error;
    }
    return instantiate_struct(c, sd, types)->type;
}

/* Heap[int] written as an expression (a constructor's callee) as a type. */
static TypeExpr *expr_to_type(Checker *c, Expr *e) {
    TypeExpr *t = arena_new(c->arena, TypeExpr);
    t->line = e->line;
    t->col = e->col;
    switch (e->kind) {
    case EX_NAME:
        t->kind = TE_NAME;
        t->name = e->as.name.name;
        if (t->name == intern_cstr("__resolved")) t->resolved = e->type; /* a type the checker already knows */
        return t;
    case EX_FIELD: /* geometry.Box */
        if (e->as.field.object->kind != EX_NAME) return NULL;
        t->kind = TE_NAME;
        t->qualifier = e->as.field.object->as.name.name;
        t->name = e->as.field.name;
        return t;
    case EX_INDEX: {
        TypeExpr *base = expr_to_type(c, e->as.index.object);
        if (!base || base->kind != TE_NAME || base->args.len) return NULL;
        Expr *ix = e->as.index.index;
        int n = ix->kind == EX_LIST ? ix->as.list.items.len : 1; /* Pair[int, txt]: the parser's list of type arguments */
        for (int i = 0; i < n; i++) {
            TypeExpr *a = expr_to_type(c, ix->kind == EX_LIST ? ix->as.list.items.items[i] : ix);
            if (!a) return NULL;
            vec_push(&base->args, a);
        }
        return base;
    }
    case EX_TUPLE: {
        t->kind = TE_TUPLE;
        for (int i = 0; i < e->as.list.items.len; i++) {
            TypeExpr *a = expr_to_type(c, e->as.list.items.items[i]);
            if (!a) return NULL;
            vec_push(&t->args, a);
        }
        return t;
    }
    default: return NULL;
    }
}

/* Box(5): the type parameters found from the arguments' types, field by
   field (T, list[T], T?, dict[K, V], tuples). Only arguments that can be
   checked twice harmlessly (literals, names, fields) are looked at. */
static bool simple_arg(const Expr *e) {
    return e->kind == EX_INT || e->kind == EX_FLOAT || e->kind == EX_STRING || e->kind == EX_BOOL || e->kind == EX_NAME ||
           (e->kind == EX_FIELD && simple_arg(e->as.field.object)) || (e->kind == EX_UNARY && simple_arg(e->as.unary.operand));
}

static void unify_te(StructDecl *g, TypeExpr *te, Type *t, Type **out) {
    if (!te || !t || is_error(t)) return;
    if (te->kind == TE_OPTIONAL) {
        unify_te(g, te->inner, t->kind == TY_OPTIONAL ? t->elem : t, out);
        return;
    }
    if (te->kind == TE_TUPLE && t->kind == TY_TUPLE && t->nelems == te->args.len) {
        for (int i = 0; i < te->args.len; i++) unify_te(g, te->args.items[i], t->elems[i], out);
        return;
    }
    if (te->kind != TE_NAME) return;
    if (!te->args.len && !te->qualifier) {
        for (int k = 0; k < g->type_params.len; k++)
            if (g->type_params.items[k] == te->name && !out[k]) out[k] = t;
        return;
    }
    if (te->name == intern_cstr("list") && t->kind == TY_LIST && te->args.len == 1) unify_te(g, te->args.items[0], t->elem, out);
    if (te->name == intern_cstr("dict") && t->kind == TY_DICT && te->args.len == 2) {
        unify_te(g, te->args.items[0], t->key, out);
        unify_te(g, te->args.items[1], t->elem, out);
    }
}

static StructDecl *infer_instance(Checker *c, Expr *e, StructDecl *g) {
    Type *want = c->call_expected;
    if (want && want->kind == TY_OPTIONAL) want = want->elem;
    if (want && want->kind == TY_STRUCT && want->decl->generic_of == g) return want->decl;
    Type *out[16] = {0};
    int n = e->as.call.args.len;
    for (int i = 0; i < n; i++) {
        Arg *a = &e->as.call.args.items[i];
        int f = -1;
        if (a->name) {
            for (int k = 0; k < g->fields.len; k++)
                if (g->fields.items[k].name == a->name) f = k;
        } else {
            f = i;
        }
        if (f < 0 || f >= g->fields.len || !simple_arg(a->value)) continue;
        Type *t = check_expr(c, a->value, NULL);
        unify_te(g, g->fields.items[f].type_expr, t, out);
    }
    for (int k = 0; k < g->type_params.len; k++)
        if (!out[k]) {
            err(c, e->line, e->col, "can't tell what %s holds here; say it: %s[%s](...)", g->name, g->name,
                g->type_params.len == 1 ? "int" : "int, txt");
            return NULL;
        }
    return instantiate_struct(c, g, out);
}

bool check_module(Module *m, Arena *arena, Diags *diags) {
    c_module = m;
    /* a fresh start: `messer test` checks many programs in one process, and
       a new module (or interned name) can reuse an old one's address */
    decl_mod = NULL;
    decl_built_for = -1;
    builtin_interned[0] = NULL;
    Checker C = {0};
    Checker *c = &C;
    list_types.len = 0; /* list types belong to one compilation (they can point at its structs) */
    option_types.len = 0;
    result_types.len = 0;
    ptr_types.len = 0;
    task_types.len = 0;
    chan_types.len = 0;
    dict_types.len = 0;
    iface_impls.len = 0;
    tuple_types.len = 0;
    fn_types.len = 0;
    fn_values.len = 0;
    c->arena = arena;
    c->diags = diags;
    c->mod = m;
    c->n_self = intern_cstr("self");
    c->n_step = intern_cstr("step");
    c->n_main = intern_cstr("main");
    enter_module(c, m->modules.len ? m->modules.items[0] : NULL);

    /* 1. names */
    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *sd = m->structs.items[i];
        Type *t = arena_new(arena, Type);
        t->kind = TY_STRUCT;
        t->name = sd->name;
        t->decl = sd;
        sd->type = t;
    }
    for (int i = 0; i < m->ifaces.len; i++) {
        IfaceDecl *id = m->ifaces.items[i];
        Type *t = arena_new(arena, Type);
        t->kind = TY_INTERFACE;
        t->name = id->name;
        t->iface = id;
        id->type = t;
    }
    for (int i = 0; i < m->enums.len; i++) {
        EnumDecl *ed = m->enums.items[i];
        Type *t = arena_new(arena, Type);
        t->kind = TY_ENUM;
        t->name = ed->name;
        t->enum_decl = ed;
        ed->type = t;
    }
    check_duplicates(c);

    /* 2. signatures */
    c->phase = 2;
    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *sd = m->structs.items[i];
        if (sd->type_params.len) continue; /* generic: per instance */
        enter_module(c, sd->mod);
        for (int f = 0; f < sd->fields.len; f++) {
            Field *fd = &sd->fields.items[f];
            fd->type = resolve_value_type(c, fd->type_expr);
            if (fd->type->kind == TY_PTR || ptr_nested(fd->type)) {
                err(c, fd->line, fd->col, "struct fields can't be raw pointers (they only live inside unsafe: blocks)");
                fd->type = &type_error;
            }
        }
        for (int k = 0; k < sd->methods.len; k++) check_signature(c, sd->methods.items[k]);
    }
    for (int i = 0; i < m->enums.len; i++) {
        EnumDecl *ed = m->enums.items[i];
        enter_module(c, ed->mod);
        for (int v = 0; v < ed->variants.len; v++) {
            FieldList *fl = &ed->variants.items[v].fields;
            for (int f = 0; f < fl->len; f++) {
                fl->items[f].type = resolve_value_type(c, fl->items[f].type_expr);
                if (fl->items[f].type->kind == TY_PTR || ptr_nested(fl->items[f].type)) {
                    err(c, fl->items[f].line, fl->items[f].col, "enum data can't be raw pointers");
                    fl->items[f].type = &type_error;
                }
            }
        }
    }
    for (int i = 0; i < m->ifaces.len; i++) {
        IfaceDecl *id = m->ifaces.items[i];
        for (int k = 0; k < id->methods.len; k++) {
            FnDecl *md = id->methods.items[k];
            for (int j = 0; j < k; j++)
                if (id->methods.items[j]->name == md->name) err(c, md->line, md->col, "method '%s' is listed twice", md->name);
            check_signature(c, md);
            if (md->is_generic) err(c, md->line, md->col, "interface methods need parameter types");
            for (int p = 0; p < md->params.len; p++)
                if (md->params.items[p].default_value)
                    err(c, md->params.items[p].line, md->params.items[p].col, "interface methods can't have default values");
        }
    }
    for (int i = 0; i < m->fns.len; i++) check_signature(c, m->fns.items[i]);
    if (m->main && m->main->is_script) m->main->ret = &type_void;
    if (m->main && !m->main->is_script) {
        FnDecl *mn = m->main;
        enter_module(c, mn->mod);
        if (mn->params.len > 0) err(c, mn->line, mn->col, "main takes no parameters");
        if (mn->ret && mn->ret->kind != TY_VOID && mn->ret != &type_i64 && mn->ret != result_of(&type_void) &&
            !is_error(mn->ret))
            err(c, mn->line, mn->col, "main must return nothing, int (the exit code), or ! (can fail)");
    }

    for (int i = 0; i < c->insts.len; i++)
        if (c->insts.items[i]->stage < 2) inst_signatures(c, c->insts.items[i]);

    /* 3. layouts */
    c->phase = 3;
    for (int i = 0; i < m->structs.len; i++)
        if (!m->structs.items[i]->type_params.len) check_struct_layout(c, m->structs.items[i]);
    for (int i = 0; i < c->insts.len; i++)
        if (c->insts.items[i]->stage < 3) inst_layout(c, c->insts.items[i]);
    for (int i = 0; i < m->enums.len; i++) check_enum_layout(c, m->enums.items[i]);

    /* 4. parameter defaults, constants and field defaults (types are all known now) */
    c->phase = 4;
    c->fn = NULL;
    c->locals.len = 0;
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len && !m->structs.items[i]->type_params.len; k++) {
            enter_module(c, m->structs.items[i]->mod);
            check_defaults(c, m->structs.items[i]->methods.items[k]);
        }
    for (int i = 0; i < m->fns.len; i++)
        if (!m->fns.items[i]->is_generic) {
            enter_module(c, m->fns.items[i]->mod);
            check_defaults(c, m->fns.items[i]);
        }
    for (int i = 0; i < m->consts.len; i++) check_const(c, m->consts.items[i]);
    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *sd = m->structs.items[i];
        if (sd->type_params.len) continue;
        enter_module(c, sd->mod);
        for (int f = 0; f < sd->fields.len; f++) {
            Field *fd = &sd->fields.items[f];
            if (!fd->default_value) continue;
            c->fn = NULL;
            c->locals.len = 0;
            check_expr(c, fd->default_value, fd->type);
            expect_type(c, fd->default_value, fd->type, arena_printf(arena, "default of '%s'", fd->name));
        }
    }

    for (int i = 0; i < c->insts.len; i++)
        if (c->insts.items[i]->stage < 4) inst_defaults(c, c->insts.items[i]);

    /* 5. bodies */
    c->phase = 5;
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len && !m->structs.items[i]->type_params.len; k++)
            check_fn_body(c, m->structs.items[i]->methods.items[k]);
    for (int i = 0; i < m->fns.len; i++)
        if (!m->fns.items[i]->is_generic && !m->fns.items[i]->is_extern) check_fn_body(c, m->fns.items[i]); /* generics: checked per use */
    if (m->main && m->main->is_script) check_fn_body(c, m->main);
    for (int i = 0; i < c->insts.len; i++) /* (checking a body can make more) */
        if (c->insts.items[i]->stage < 5) inst_bodies(c, c->insts.items[i]);
    { /* from here on the instances are the program's structs, and the patterns are gone */
        int k = 0;
        for (int i = 0; i < m->structs.len; i++)
            if (!m->structs.items[i]->type_params.len) m->structs.items[k++] = m->structs.items[i];
        m->structs.len = k;
        for (int i = 0; i < c->insts.len; i++) vec_push(&m->structs, c->insts.items[i]);
        vec_free(&c->insts);
    }

    /* 6. which methods mutate self, then calls that need a mutable receiver */
    Vec(FnDecl *) methods = {0};
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len; k++) {
            FnDecl *md = m->structs.items[i]->methods.items[k];
            md->is_mutating = md->writes_self;
            vec_push(&methods, md);
        }
    for (bool changed = true; changed;) {
        changed = false;
        for (int i = 0; i < methods.len; i++) {
            FnDecl *md = methods.items[i];
            if (md->is_mutating) continue;
            for (int k = 0; k < md->self_calls.len; k++)
                if (md->self_calls.items[k]->is_mutating) {
                    md->is_mutating = true;
                    changed = true;
                    break;
                }
        }
    }
    vec_free(&methods);
    /* An interface value is shared and read-only, so its methods can't change the struct. */
    for (int i = 0; i < c->conversions.len; i++) {
        ConvSite *cs = &c->conversions.items[i];
        enter_module(c, cs->mod);
        for (int k = 0; k < cs->f->methods.len; k++) {
            FnDecl *have = find_method(cs->s, cs->f->methods.items[k]->name);
            if (have && have->is_mutating) {
                err(c, cs->line, cs->col, "%s can't be used as %s: its %s() changes the %s, and interface values are read-only",
                    cs->s->name, cs->f->name, have->name, cs->s->name);
                break;
            }
        }
    }
    vec_free(&c->conversions);
    if (chan_types.len) /* the program has channels: a call that might reach one may send loop memory away */
        for (int i = 0; i < c->chan_spoil.len; i++) c->chan_spoil.items[i]->region = false;
    vec_free(&c->chan_spoil);
    for (int i = 0; i < c->deferred.len; i++) {
        Deferred *d = &c->deferred.items[i];
        if (d->method->is_mutating)
            for (int k = 0; k < d->spoil.len; k++) d->spoil.items[k]->region = false;
        vec_free(&d->spoil);
        if (!d->method->is_mutating) continue;
        d->call->as.call.has_var_arg = true;
        if (d->arena_outer) {
            enter_module(c, d->mod);
            Expr *at = d->call->as.call.receiver ? d->call->as.call.receiver : d->call;
            arena_error(c, d->recv_name ? d->recv_name : "self", at->line, at->col, arena_printf(c->arena, "call '%s()' on", d->method->name));
        }
        if (d->recv == MUT_YES) continue;
        enter_module(c, d->mod);
        Expr *at = d->call->as.call.receiver ? d->call->as.call.receiver : d->call;
        const char *action = arena_printf(arena, "call '%s()' on", d->method->name);
        explain_immutable(c, d->recv, d->recv_name ? d->recv_name : "", at->line, at->col, action);
        diag_note(diags, d->method->line, d->method->col, "'%s()' changes the %s", d->method->name,
                  d->method->owner->name);
    }

    vec_free(&c->locals);
    vec_free(&c->scopes);
    vec_free(&c->loopvars);
    vec_free(&c->deferred);
    vec_free(&c->regions);
    /* lost changes to copies (warnings) */
    if (diags->errors == 0) {
        for (int i = 0; i < m->structs.len; i++)
            for (int k = 0; k < m->structs.items[i]->methods.len; k++) lost_fn(c, m->structs.items[i]->methods.items[k]);
        for (int i = 0; i < m->fns.len; i++) lost_fn(c, m->fns.items[i]);
        if (m->main && m->main->is_script) lost_fn(c, m->main);
    }
    /* 7. constants: computed now, at compile time */
    if (diags->errors == 0) eval_consts(m, arena, diags);
    return diags->errors == 0;
}
