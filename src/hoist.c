/* hoist.c — loop clean-up for the native backend (gcc does this for the C
   backend), on the checked AST, before own.c and code generation:

   1. Tiny loops unrolled: `for d in -1..2:` with a short body that declares
      nothing, calls nothing and doesn't break/continue becomes one copy of
      the body per value, with d replaced by the number.
   2. Loop-invariant values hoisted: a costly value (with *, /, //, %, **,
      an element read or len()) whose variables the loop doesn't change is
      computed once, into a hidden variable just before the loop.
   3. Repeated values shared: a costly value written several times in one
      loop body is computed once at the top of the body.

   Moving a computation earlier must not add a panic (an index out of range,
   an overflow) the program wouldn't have had, or move one before output. So
   a value is only taken from a statement the loop runs on every round,
   from a place in it that is always evaluated, with only statements that
   call nothing and never jump before it; and hoisting needs a loop known to
   run at least once (constant bounds, or a guard on the bounds). */

#include "hoist.h"

#include <string.h>

typedef Vec(Local *) LocalVec;

typedef struct {
    Arena *arena;
    FnDecl *fn;
    int counter;
} H;

/* ---- what a block writes ---- */

typedef struct {
    LocalVec locals; /* written or declared inside */
    bool self;       /* self may change */
} Writes;

static bool has_local(LocalVec *v, Local *l) {
    for (int i = 0; i < v->len; i++)
        if (v->items[i] == l) return true;
    return false;
}

static void add_local(LocalVec *v, Local *l) {
    if (l && !has_local(v, l)) vec_push(v, l);
}

/* The variable a place starts at (NULL if it starts at self or elsewhere). */
static const Expr *place_root(const Expr *e) {
    while (e->kind == EX_FIELD || e->kind == EX_INDEX || e->kind == EX_SAFE_FIELD)
        e = e->kind == EX_INDEX ? e->as.index.object : e->as.field.object;
    return e;
}

static void wr_root(Writes *w, const Expr *target) {
    const Expr *r = place_root(target);
    if (r->kind != EX_NAME) return;
    if (r->as.name.ref == REF_LOCAL) add_local(&w->locals, r->as.name.local);
    else if (r->as.name.ref == REF_SELF || r->as.name.ref == REF_FIELD) w->self = true;
}

static void wr_block(Writes *w, Block *b);
static void wr_expr(Writes *w, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_CALL: {
        FnDecl *fn = e->as.call.fn;
        Expr *recv = e->as.call.receiver;
        if (e->as.call.kind == CALL_BUILTIN && e->as.call.has_var_arg && recv) wr_root(w, recv);
        if ((e->as.call.kind == CALL_METHOD) && fn && fn->is_mutating) {
            if (recv) wr_root(w, recv);
            else w->self = true;
        }
        if (fn && e->as.call.kind != CALL_BUILTIN)
            for (int i = 0; i < e->as.call.args.len && i < fn->params.len; i++)
                if (fn->params.items[i].is_var) wr_root(w, e->as.call.args.items[i].value);
        if (e->as.call.kind == CALL_VALUE || e->as.call.kind == CALL_IFACE) w->self = w->self || false;
        wr_expr(w, e->as.call.callee);
        if (recv) wr_expr(w, recv);
        for (int i = 0; i < e->as.call.args.len; i++) wr_expr(w, e->as.call.args.items[i].value);
        break;
    }
    case EX_UNARY: wr_expr(w, e->as.unary.operand); break;
    case EX_BINARY: wr_expr(w, e->as.binary.left); wr_expr(w, e->as.binary.right); break;
    case EX_COND: wr_expr(w, e->as.cond.cond); wr_expr(w, e->as.cond.then); wr_expr(w, e->as.cond.els); break;
    case EX_FIELD: case EX_SAFE_FIELD: wr_expr(w, e->as.field.object); break;
    case EX_INDEX: wr_expr(w, e->as.index.object); wr_expr(w, e->as.index.index); break;
    case EX_RANGE: wr_expr(w, e->as.range.lo); wr_expr(w, e->as.range.hi); break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) wr_expr(w, e->as.interp.parts.items[i].expr);
        break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) wr_expr(w, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            wr_expr(w, e->as.dict.keys.items[i]);
            wr_expr(w, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: wr_expr(w, e->as.try_.operand); break;
    case EX_BOX: wr_expr(w, e->as.box.operand); break;
    case EX_SPAWN: wr_expr(w, e->as.spawn.call); break;
    case EX_COMP:
        add_local(&w->locals, e->as.comp.result);
        if (e->as.comp.loop) wr_block(w, e->as.comp.loop);
        break;
    default: break; /* lambdas copy what they capture */
    }
}

static void wr_stmt(Writes *w, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: wr_expr(w, s->as.expr.expr); break;
    case ST_LET: add_local(&w->locals, s->as.let.local); wr_expr(w, s->as.let.init); break;
    case ST_ASSIGN:
        add_local(&w->locals, s->as.assign.declares);
        wr_root(w, s->as.assign.target);
        wr_expr(w, s->as.assign.target);
        wr_expr(w, s->as.assign.value);
        break;
    case ST_UNPACK:
        if (s->as.unpack.locals)
            for (int i = 0; i < s->as.unpack.names.len; i++) add_local(&w->locals, s->as.unpack.locals[i]);
        wr_expr(w, s->as.unpack.value);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            if (i < s->as.if_.narrowed.len) add_local(&w->locals, s->as.if_.narrowed.items[i]);
            wr_expr(w, s->as.if_.conds.items[i]);
            wr_block(w, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) wr_block(w, &s->as.if_.else_block);
        break;
    case ST_WHILE: wr_expr(w, s->as.while_.cond); wr_block(w, &s->as.while_.body); break;
    case ST_FOR:
        add_local(&w->locals, s->as.for_.local);
        add_local(&w->locals, s->as.for_.index);
        wr_expr(w, s->as.for_.iter);
        wr_expr(w, s->as.for_.lo);
        wr_expr(w, s->as.for_.hi);
        wr_expr(w, s->as.for_.step);
        wr_block(w, &s->as.for_.body);
        break;
    case ST_RETURN: wr_expr(w, s->as.ret.value); break;
    case ST_RAISE: wr_expr(w, s->as.raise.value); break;
    case ST_MATCH:
        if (s->as.match.by_ref) wr_root(w, s->as.match.subject);
        wr_expr(w, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) {
            MatchArm *a = &s->as.match.arms.items[i];
            for (int k = 0; k < a->patterns.len; k++)
                for (int b = 0; b < a->patterns.items[k].bind_locals.len; b++)
                    add_local(&w->locals, a->patterns.items[k].bind_locals.items[b]);
            wr_block(w, &a->body);
        }
        break;
    case ST_COMP_PUSH:
        add_local(&w->locals, s->as.push.target);
        wr_expr(w, s->as.push.key);
        wr_expr(w, s->as.push.value);
        break;
    case ST_DEFER: wr_block(w, &s->as.defer.body); break;
    case ST_ARENA: wr_block(w, &s->as.arena.body); break;
    case ST_UNSAFE: w->self = true; wr_block(w, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) {
        add_local(&w->locals, s->except->local);
        wr_block(w, &s->except->body);
    }
}

static void wr_block(Writes *w, Block *b) {
    for (int i = 0; i < b->len; i++) wr_stmt(w, b->items[i]);
}

/* ---- values ---- */

static bool is_num(const Type *t) { return t && (t->kind == TY_INT || t->kind == TY_FLOAT || t->kind == TY_BOOL); }

/* Can e be computed before the loop (nothing in it changes inside)? */
static bool invariant(Writes *w, const Expr *e) {
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: return true;
    case EX_NAME:
        if (e->as.name.ref == REF_LOCAL) return e->as.name.local && !has_local(&w->locals, e->as.name.local);
        if (e->as.name.ref == REF_CONST) return is_num(e->type);
        if (e->as.name.ref == REF_SELF) return !w->self;
        if (e->as.name.ref == REF_FIELD) return !w->self && is_num(e->type);
        return false;
    case EX_UNARY:
        return (e->as.unary.op == TOK_MINUS || e->as.unary.op == TOK_NOT || e->as.unary.op == TOK_TILDE) && is_num(e->type) &&
               invariant(w, e->as.unary.operand);
    case EX_BINARY: {
        TokenKind op = e->as.binary.op;
        if (op == TOK_AND || op == TOK_OR || op == TOK_QQ || op == TOK_IN) return false;
        const Type *ot = e->as.binary.operand_type;
        return is_num(e->type) && is_num(ot) && invariant(w, e->as.binary.left) && invariant(w, e->as.binary.right);
    }
    case EX_INDEX: {
        const Expr *o = e->as.index.object;
        if (!o->type || o->type->kind != TY_LIST || e->as.index.index->kind == EX_RANGE) return false;
        if (!(is_num(e->type) || (e->type && e->type->kind == TY_LIST))) return false; /* numbers, or a row */
        return invariant(w, o) && invariant(w, e->as.index.index);
    }
    case EX_FIELD: {
        const Expr *o = e->as.field.object;
        if (!o->type || o->type->kind != TY_STRUCT || !is_num(e->type)) return false;
        if (o->type->decl->fields.items[e->as.field.field].boxed) return false;
        return invariant(w, o);
    }
    case EX_CALL:
        if (e->as.call.kind != CALL_BUILTIN || e->as.call.builtin != BI_LEN || e->as.call.args.len != 1) return false;
        return invariant(w, e->as.call.args.items[0].value);
    default: return false;
    }
}

/* Worth a variable: does it compute something more than adds and reads? */
static bool costly(const Expr *e) {
    switch (e->kind) {
    case EX_BINARY: {
        TokenKind op = e->as.binary.op;
        if (op == TOK_STAR || op == TOK_SLASH || op == TOK_SLASHSLASH || op == TOK_PERCENT || op == TOK_STARSTAR) return true;
        return costly(e->as.binary.left) || costly(e->as.binary.right);
    }
    case EX_UNARY: return costly(e->as.unary.operand);
    case EX_INDEX: return true;
    case EX_FIELD: return costly(e->as.field.object);
    case EX_CALL: return true; /* len() */
    default: return false;
    }
}

static bool same_expr(const Expr *a, const Expr *b) {
    if (a->kind != b->kind || a->type != b->type) return false;
    switch (a->kind) {
    case EX_INT: return a->as.int_lit.value == b->as.int_lit.value;
    case EX_FLOAT: return memcmp(&a->as.float_lit.value, &b->as.float_lit.value, sizeof(double)) == 0;
    case EX_BOOL: return a->as.bool_lit == b->as.bool_lit;
    case EX_NAME:
        return a->as.name.ref == b->as.name.ref && a->as.name.local == b->as.name.local && a->as.name.cnst == b->as.name.cnst &&
               a->as.name.field == b->as.name.field;
    case EX_UNARY: return a->as.unary.op == b->as.unary.op && same_expr(a->as.unary.operand, b->as.unary.operand);
    case EX_BINARY:
        return a->as.binary.op == b->as.binary.op && a->as.binary.wrap == b->as.binary.wrap &&
               a->as.binary.operand_type == b->as.binary.operand_type &&
               same_expr(a->as.binary.left, b->as.binary.left) && same_expr(a->as.binary.right, b->as.binary.right);
    case EX_INDEX: return same_expr(a->as.index.object, b->as.index.object) && same_expr(a->as.index.index, b->as.index.index);
    case EX_FIELD: return a->as.field.field == b->as.field.field && same_expr(a->as.field.object, b->as.field.object);
    case EX_CALL:
        return a->as.call.kind == CALL_BUILTIN && b->as.call.kind == CALL_BUILTIN && a->as.call.builtin == b->as.call.builtin &&
               a->as.call.args.len == 1 && b->as.call.args.len == 1 &&
               same_expr(a->as.call.args.items[0].value, b->as.call.args.items[0].value);
    default: return false;
    }
}

/* ---- statements that are safe to run past ---- */

static bool quiet_block(const Block *b);
/* No calls (other than len), no jumps, no defer: nothing after it can be
   seen to happen earlier, and every later statement runs. */
static bool quiet_expr(const Expr *e) {
    if (!e) return true;
    switch (e->kind) {
    case EX_CALL:
        if (!(e->as.call.kind == CALL_BUILTIN && (e->as.call.builtin == BI_LEN || e->as.call.builtin == BI_ABS ||
                                                  e->as.call.builtin == BI_MIN || e->as.call.builtin == BI_MAX)))
            return false;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (!quiet_expr(e->as.call.args.items[i].value)) return false;
        return true;
    case EX_UNARY: return quiet_expr(e->as.unary.operand);
    case EX_BINARY: return quiet_expr(e->as.binary.left) && quiet_expr(e->as.binary.right);
    case EX_COND: return quiet_expr(e->as.cond.cond) && quiet_expr(e->as.cond.then) && quiet_expr(e->as.cond.els);
    case EX_FIELD: case EX_SAFE_FIELD: return quiet_expr(e->as.field.object);
    case EX_INDEX: return quiet_expr(e->as.index.object) && quiet_expr(e->as.index.index);
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_NAME: case EX_NONE: case EX_STRING: return true;
    case EX_TUPLE: case EX_LIST:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (!quiet_expr(e->as.list.items.items[i])) return false;
        return true;
    default: return false;
    }
}

static bool quiet_stmt(const Stmt *s) {
    if (s->except) return false;
    switch (s->kind) {
    case ST_EXPR: return quiet_expr(s->as.expr.expr);
    case ST_LET: return quiet_expr(s->as.let.init);
    case ST_ASSIGN: return quiet_expr(s->as.assign.target) && quiet_expr(s->as.assign.value);
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++)
            if (!quiet_expr(s->as.if_.conds.items[i]) || !quiet_block(&s->as.if_.blocks.items[i])) return false;
        return !s->as.if_.has_else || quiet_block(&s->as.if_.else_block);
    case ST_PASS: return true;
    default: return false; /* loops (they may not finish), jumps, defer, match... */
    }
}

static bool quiet_block(const Block *b) {
    for (int i = 0; i < b->len; i++)
        if (!quiet_stmt(b->items[i])) return false;
    return true;
}

/* ---- making hidden variables ---- */

static Local *new_hidden(H *h, Expr *init) {
    Local *l = arena_new(h->arena, Local);
    l->name = intern_cstr(arena_printf(h->arena, "__h%d", ++h->counter));
    l->line = init->line;
    l->col = init->col;
    l->type = init->type;
    l->id = h->fn->local_count++;
    return l;
}

static Stmt *new_let(H *h, Local *l, Expr *init) {
    Stmt *s = arena_new(h->arena, Stmt);
    s->kind = ST_LET;
    s->line = init->line;
    s->col = init->col;
    s->narrow_done = true;
    s->as.let.name = l->name;
    s->as.let.name_line = l->line;
    s->as.let.name_col = l->col;
    s->as.let.init = init;
    s->as.let.local = l;
    return s;
}

static void make_name(Expr *e, Local *l) {
    int line = e->line, col = e->col;
    memset(e, 0, sizeof *e);
    e->kind = EX_NAME;
    e->line = line;
    e->col = col;
    e->type = l->type;
    e->as.name.name = l->name;
    e->as.name.ref = REF_LOCAL;
    e->as.name.local = l;
}

typedef struct {
    Expr *expr;  /* the value (moved into the let) */
    Local *l;
} Hoisted;
typedef Vec(Hoisted) HoistVec;

/* Replace, at the places always evaluated, the values that pass `want`
   with hidden variables (one per distinct value, in out). */
typedef struct {
    H *h;
    Writes *w;     /* hoisting: what the loop changes; NULL: sharing within a body */
    HoistVec *out;
    Expr **cands;  /* sharing: values seen twice or more */
    int ncands;
} Pick;

static Local *pick_local(Pick *p, Expr *e) {
    for (int i = 0; i < p->out->len; i++)
        if (same_expr(p->out->items[i].expr, e)) return p->out->items[i].l;
    Expr *copy = arena_new(p->h->arena, Expr);
    *copy = *e;
    Hoisted hd = {copy, new_hidden(p->h, copy)};    vec_push(p->out, hd);
    return hd.l;
}

static bool wanted(Pick *p, Expr *e) {
    if (!costly(e)) return false;
    if (p->w) return invariant(p->w, e);
    for (int i = 0; i < p->ncands; i++)
        if (same_expr(p->cands[i], e)) return true;
    return false;
}

/* Only the parts every evaluation of e runs. */
static void pick_expr(Pick *p, Expr *e) {
    if (!e) return;
    if (wanted(p, e)) {
        make_name(e, pick_local(p, e));
        return;
    }
    switch (e->kind) {
    case EX_UNARY: pick_expr(p, e->as.unary.operand); break;
    case EX_BINARY:
        pick_expr(p, e->as.binary.left);
        if (e->as.binary.op != TOK_AND && e->as.binary.op != TOK_OR && e->as.binary.op != TOK_QQ) pick_expr(p, e->as.binary.right);
        break;
    case EX_COND: pick_expr(p, e->as.cond.cond); break;
    case EX_FIELD: pick_expr(p, e->as.field.object); break;
    case EX_INDEX:
        pick_expr(p, e->as.index.object);
        pick_expr(p, e->as.index.index);
        break;
    case EX_CALL:
        for (int i = 0; i < e->as.call.args.len; i++) pick_expr(p, e->as.call.args.items[i].value);
        break;
    default: break;
    }
}

/* Statements from the start of the body while the previous ones are quiet. */
static void pick_body(Pick *p, Block *body) {
    for (int i = 0; i < body->len; i++) {
        Stmt *s = body->items[i];
        if (!quiet_stmt(s)) break;
        switch (s->kind) {
        case ST_EXPR: pick_expr(p, s->as.expr.expr); break;
        case ST_LET: pick_expr(p, s->as.let.init); break;
        case ST_ASSIGN:
            pick_expr(p, s->as.assign.value);
            if (s->as.assign.target->kind == EX_INDEX) pick_expr(p, s->as.assign.target->as.index.index);
            break;
        case ST_IF: pick_expr(p, s->as.if_.conds.items[0]); break;
        default: break;
        }
    }
}

/* ---- counting repeats, for sharing ---- */

typedef Vec(Expr *) ExprVec;

static void count_expr(ExprVec *seen, ExprVec *twice, Expr *e) {
    if (!e) return;
    if (costly(e) && (is_num(e->type) || (e->kind == EX_INDEX && e->type && e->type->kind == TY_LIST)) && e->kind != EX_CALL) {
        bool dup = false;
        for (int i = 0; i < seen->len && !dup; i++) dup = same_expr(seen->items[i], e);
        if (dup) {
            bool have = false;
            for (int i = 0; i < twice->len && !have; i++) have = same_expr(twice->items[i], e);
            if (!have) vec_push(twice, e);
        } else {
            vec_push(seen, e);
        }
    }
    switch (e->kind) {
    case EX_UNARY: count_expr(seen, twice, e->as.unary.operand); break;
    case EX_BINARY:
        count_expr(seen, twice, e->as.binary.left);
        count_expr(seen, twice, e->as.binary.right);
        break;
    case EX_FIELD: count_expr(seen, twice, e->as.field.object); break;
    case EX_INDEX:
        count_expr(seen, twice, e->as.index.object);
        count_expr(seen, twice, e->as.index.index);
        break;
    case EX_CALL:
        for (int i = 0; i < e->as.call.args.len; i++) count_expr(seen, twice, e->as.call.args.items[i].value);
        break;
    default: break;
    }
}

/* ---- the three steps ---- */

static void opt_block(H *h, Block *b);

/* Replace a loop variable by a number in a copy of the body. */
static void subst_expr(H *h, Expr *e, Local *var, int64_t v) {
    if (!e) return;
    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local == var) {
        Type *t = e->type;
        int line = e->line, col = e->col;
        memset(e, 0, sizeof *e);
        e->line = line;
        e->col = col;
        e->type = t;
        if (v >= 0) {
            e->kind = EX_INT;
            e->as.int_lit.value = (uint64_t)v;
        } else {
            Expr *n = arena_new(h->arena, Expr);
            n->kind = EX_INT;
            n->line = line;
            n->col = col;
            n->type = t;
            n->as.int_lit.value = (uint64_t)(-v);
            e->kind = EX_UNARY;
            e->as.unary.op = TOK_MINUS;
            e->as.unary.operand = n;
        }
        return;
    }
    switch (e->kind) {
    case EX_UNARY: subst_expr(h, e->as.unary.operand, var, v); break;
    case EX_BINARY: subst_expr(h, e->as.binary.left, var, v); subst_expr(h, e->as.binary.right, var, v); break;
    case EX_COND:
        subst_expr(h, e->as.cond.cond, var, v);
        subst_expr(h, e->as.cond.then, var, v);
        subst_expr(h, e->as.cond.els, var, v);
        break;
    case EX_FIELD: case EX_SAFE_FIELD: subst_expr(h, e->as.field.object, var, v); break;
    case EX_INDEX: subst_expr(h, e->as.index.object, var, v); subst_expr(h, e->as.index.index, var, v); break;
    case EX_CALL:
        for (int i = 0; i < e->as.call.args.len; i++) subst_expr(h, e->as.call.args.items[i].value, var, v);
        break;
    case EX_TUPLE: case EX_LIST:
        for (int i = 0; i < e->as.list.items.len; i++) subst_expr(h, e->as.list.items.items[i], var, v);
        break;
    default: break;
    }
}

static void subst_block(H *h, Block *b, Local *var, int64_t v);
static void subst_stmt(H *h, Stmt *s, Local *var, int64_t v) {
    switch (s->kind) {
    case ST_EXPR: subst_expr(h, s->as.expr.expr, var, v); break;
    case ST_ASSIGN: subst_expr(h, s->as.assign.target, var, v); subst_expr(h, s->as.assign.value, var, v); break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            subst_expr(h, s->as.if_.conds.items[i], var, v);
            subst_block(h, &s->as.if_.blocks.items[i], var, v);
        }
        if (s->as.if_.has_else) subst_block(h, &s->as.if_.else_block, var, v);
        break;
    default: break;
    }
}

static void subst_block(H *h, Block *b, Local *var, int64_t v) {
    for (int i = 0; i < b->len; i++) subst_stmt(h, b->items[i], var, v);
}

/* A constant: an int literal, or minus one. */
static bool const_int(const Expr *e, int64_t *v) {
    if (e->kind == EX_INT && e->as.int_lit.value <= (uint64_t)INT64_MAX) {
        *v = (int64_t)e->as.int_lit.value;
        return true;
    }
    if (e->kind == EX_UNARY && e->as.unary.op == TOK_MINUS && e->as.unary.operand->kind == EX_INT &&
        e->as.unary.operand->as.int_lit.value <= (uint64_t)INT64_MAX) {
        *v = -(int64_t)e->as.unary.operand->as.int_lit.value;
        return true;
    }
    return false;
}

/* Bodies small and plain enough to copy: assignments to outer variables,
   ifs of those; no declarations, calls, jumps or narrowing. */
static bool unroll_ok_block(const Block *b, int *count);
static bool unroll_ok_stmt(const Stmt *s, int *count) {
    if (s->except || ++*count > 8) return false;
    switch (s->kind) {
    case ST_EXPR: return false;
    case ST_ASSIGN: return !s->as.assign.declares && quiet_expr(s->as.assign.target) && quiet_expr(s->as.assign.value);
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++)
            if ((i < s->as.if_.narrowed.len && s->as.if_.narrowed.items[i]) || !quiet_expr(s->as.if_.conds.items[i]) ||
                !unroll_ok_block(&s->as.if_.blocks.items[i], count))
                return false;
        return !s->as.if_.has_else || unroll_ok_block(&s->as.if_.else_block, count);
    case ST_PASS: return true;
    default: return false;
    }
}

static bool unroll_ok_block(const Block *b, int *count) {
    for (int i = 0; i < b->len; i++)
        if (!unroll_ok_stmt(b->items[i], count)) return false;
    return true;
}

/* A copy of a checked body that keeps everything the checker set (only
   the statement and expression kinds unroll_ok allows). */
static Expr *dup_expr(H *h, const Expr *e) {
    if (!e) return NULL;
    Expr *c = arena_new(h->arena, Expr);
    *c = *e;
    switch (e->kind) {
    case EX_UNARY: c->as.unary.operand = dup_expr(h, e->as.unary.operand); break;
    case EX_BINARY:
        c->as.binary.left = dup_expr(h, e->as.binary.left);
        c->as.binary.right = dup_expr(h, e->as.binary.right);
        break;
    case EX_COND:
        c->as.cond.cond = dup_expr(h, e->as.cond.cond);
        c->as.cond.then = dup_expr(h, e->as.cond.then);
        c->as.cond.els = dup_expr(h, e->as.cond.els);
        break;
    case EX_FIELD: case EX_SAFE_FIELD: c->as.field.object = dup_expr(h, e->as.field.object); break;
    case EX_INDEX:
        c->as.index.object = dup_expr(h, e->as.index.object);
        c->as.index.index = dup_expr(h, e->as.index.index);
        break;
    case EX_CALL:
        memset(&c->as.call.args, 0, sizeof c->as.call.args);
        for (int i = 0; i < e->as.call.args.len; i++) {
            Arg a = e->as.call.args.items[i];
            a.value = dup_expr(h, a.value);
            vec_push(&c->as.call.args, a);
        }
        c->as.call.callee = dup_expr(h, e->as.call.callee);
        if (e->as.call.receiver) c->as.call.receiver = dup_expr(h, e->as.call.receiver);
        break;
    case EX_TUPLE: case EX_LIST:
        memset(&c->as.list.items, 0, sizeof c->as.list.items);
        for (int i = 0; i < e->as.list.items.len; i++) vec_push(&c->as.list.items, dup_expr(h, e->as.list.items.items[i]));
        break;
    default: break;
    }
    return c;
}

static Block dup_block(H *h, const Block *b);
static Stmt *dup_stmt(H *h, const Stmt *s) {
    Stmt *c = arena_new(h->arena, Stmt);
    *c = *s;
    switch (s->kind) {
    case ST_ASSIGN:
        c->as.assign.target = dup_expr(h, s->as.assign.target);
        c->as.assign.value = dup_expr(h, s->as.assign.value);
        break;
    case ST_IF:
        memset(&c->as.if_.conds, 0, sizeof c->as.if_.conds);
        memset(&c->as.if_.blocks, 0, sizeof c->as.if_.blocks);
        memset(&c->as.if_.narrowed, 0, sizeof c->as.if_.narrowed);
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            vec_push(&c->as.if_.conds, dup_expr(h, s->as.if_.conds.items[i]));
            vec_push(&c->as.if_.blocks, dup_block(h, &s->as.if_.blocks.items[i]));
            vec_push(&c->as.if_.narrowed, (Local *)NULL);
        }
        c->as.if_.else_block = dup_block(h, &s->as.if_.else_block);
        break;
    default: break;
    }
    return c;
}

static Block dup_block(H *h, const Block *b) {
    Block c = {0};
    for (int i = 0; i < b->len; i++) vec_push(&c, dup_stmt(h, b->items[i]));
    return c;
}

/* for d in a..b (constant, at most 4 rounds): the body once per value.
   Returns the statements to put in place of the loop, or NULL. */
static Block *unroll(H *h, Stmt *s) {
    if (s->kind != ST_FOR || s->as.for_.iter_kind != FOR_RANGE || s->as.for_.step || s->as.for_.index)
        return NULL;
    int64_t lo, hi;
    if (!const_int(s->as.for_.lo, &lo) || !const_int(s->as.for_.hi, &hi)) return NULL;
    if (s->as.for_.inclusive) hi++;
    if (hi <= lo || hi - lo > 4) return NULL;
    int count = 0;
    if (!unroll_ok_block(&s->as.for_.body, &count)) return NULL;
    Block *out = arena_new(h->arena, Block);
    for (int64_t v = lo; v < hi; v++) {
        Block copy = dup_block(h, &s->as.for_.body);
        subst_block(h, &copy, s->as.for_.local, v);
        for (int i = 0; i < copy.len; i++) vec_push(out, copy.items[i]);
    }
    return out;
}

/* Does the loop run at least once? (Constant bounds that say so.) */
static bool runs_once(const Stmt *s) {
    if (s->kind != ST_FOR || s->as.for_.iter_kind != FOR_RANGE || s->as.for_.step) return false;
    int64_t lo, hi;
    if (!const_int(s->as.for_.lo, &lo) || !const_int(s->as.for_.hi, &hi)) return false;
    return s->as.for_.inclusive ? lo <= hi : lo < hi;
}

/* Values the loop doesn't change, computed before it. Returns the lets to
   put in front of the loop. */
static HoistVec hoist_loop(H *h, Stmt *s) {
    HoistVec out = {0};
    if (!runs_once(s)) return out;
    Writes w = {0};
    wr_stmt(&w, s); /* the loop variable counts as changed */
    Pick p = {h, &w, &out, NULL, 0};
    pick_body(&p, &s->as.for_.body);
    vec_free(&w.locals);
    return out;
}

/* Values repeated in a body, computed once at its top. */
static void share_body(H *h, Block *body) {
    ExprVec seen = {0}, twice = {0};
    Writes w = {0};
    wr_block(&w, body);
    for (int i = 0; i < body->len; i++) {
        Stmt *s = body->items[i];
        if (!quiet_stmt(s)) break;
        Expr *e = s->kind == ST_EXPR ? s->as.expr.expr : s->kind == ST_LET ? s->as.let.init
                : s->kind == ST_ASSIGN ? s->as.assign.value : NULL;
        if (e) count_expr(&seen, &twice, e);
    }
    /* only values nothing in the body changes (else a later copy differs) */
    /* Copies: picking turns the body's own node into a name in place, and a
       candidate that is that node would stop matching the later copies (its
       children are never changed: a picked value is replaced whole). */
    int n = 0;
    for (int i = 0; i < twice.len; i++)
        if (invariant(&w, twice.items[i])) {
            Expr *c = arena_new(h->arena, Expr);
            *c = *twice.items[i];
            twice.items[n++] = c;
        }
    twice.len = n;
    if (twice.len) {
        HoistVec out = {0};
        Pick p = {h, NULL, &out, twice.items, twice.len};
        pick_body(&p, body);
        if (out.len) {
            Block nb = {0};
            for (int i = 0; i < out.len; i++) vec_push(&nb, new_let(h, out.items[i].l, out.items[i].expr));
            for (int i = 0; i < body->len; i++) vec_push(&nb, body->items[i]);
            *body = nb;
        }
        vec_free(&out);
    }
    vec_free(&seen);
    vec_free(&twice);
}

static void opt_stmt(H *h, Stmt *s) {
    switch (s->kind) {
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) opt_block(h, &s->as.if_.blocks.items[i]);
        if (s->as.if_.has_else) opt_block(h, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        opt_block(h, &s->as.while_.body);
        share_body(h, &s->as.while_.body);
        break;
    case ST_FOR: opt_block(h, &s->as.for_.body); break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) opt_block(h, &s->as.match.arms.items[i].body);
        break;
    case ST_ARENA: opt_block(h, &s->as.arena.body); break;
    case ST_UNSAFE: break; /* raw memory: left exactly as written */
    case ST_DEFER: opt_block(h, &s->as.defer.body); break;
    default: break;
    }
}

/* Inner loops first, so what they hoist can move again. */
static void opt_block(H *h, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        opt_stmt(h, s);
        if (s->kind != ST_FOR) continue;
        Block *un = unroll(h, s);
        if (un) { /* the loop becomes its copies */
            Block nb = {0};
            for (int k = 0; k < i; k++) vec_push(&nb, b->items[k]);
            for (int k = 0; k < un->len; k++) vec_push(&nb, un->items[k]);
            for (int k = i + 1; k < b->len; k++) vec_push(&nb, b->items[k]);
            *b = nb;
            i += un->len - 1;
            continue;
        }
        share_body(h, &s->as.for_.body);
        HoistVec hv = hoist_loop(h, s);
        if (hv.len) {
            Block nb = {0};
            for (int k = 0; k < i; k++) vec_push(&nb, b->items[k]);
            for (int k = 0; k < hv.len; k++) vec_push(&nb, new_let(h, hv.items[k].l, hv.items[k].expr));
            for (int k = i; k < b->len; k++) vec_push(&nb, b->items[k]);
            *b = nb;
            i += hv.len;
        }
        vec_free(&hv);
    }
}

/* ---- accessors inlined (before the loop steps) ----
   m.get(r, c) whose method body is `return data[r * n + c]` becomes
   m.data[r * m.n + c]; m.set(r, c, v) whose body is one assignment into
   self becomes that assignment on m. Only for a receiver that is a variable
   or a field path, call-free arguments, a call-free body using each
   parameter exactly once (so each argument is still evaluated once). */
static int param_index(FnDecl *f, const Local *l) {
    for (int i = 0; i < f->params.len; i++)
        if (f->params.items[i].local == l) return i;
    return -1;
}

static void count_params(FnDecl *f, const Expr *e, int *uses) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME: {
        int i = e->as.name.ref == REF_LOCAL ? param_index(f, e->as.name.local) : -1;
        if (i >= 0) uses[i]++;
        else if (e->as.name.ref == REF_LOCAL) uses[63]++; /* a local of the method's own: not inlinable */
        break;
    }
    case EX_UNARY: count_params(f, e->as.unary.operand, uses); break;
    case EX_BINARY: count_params(f, e->as.binary.left, uses); count_params(f, e->as.binary.right, uses); break;
    case EX_FIELD: count_params(f, e->as.field.object, uses); break;
    case EX_INDEX: count_params(f, e->as.index.object, uses); count_params(f, e->as.index.index, uses); break;
    case EX_CALL:
        for (int i = 0; i < e->as.call.args.len; i++) count_params(f, e->as.call.args.items[i].value, uses);
        break;
    default: break;
    }
}

/* Only these kinds inside an accessor (all copied by dup_expr). */
static bool plain_body_expr(const Expr *e) {
    if (!e) return true;
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: return true;
    case EX_NAME: return e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_FIELD || e->as.name.ref == REF_SELF || e->as.name.ref == REF_CONST;
    case EX_UNARY: return plain_body_expr(e->as.unary.operand);
    case EX_BINARY:
        return e->as.binary.op != TOK_AND && e->as.binary.op != TOK_OR && e->as.binary.op != TOK_QQ &&
               plain_body_expr(e->as.binary.left) && plain_body_expr(e->as.binary.right);
    case EX_FIELD: return !field_boxed(e) && plain_body_expr(e->as.field.object);
    case EX_INDEX:
        return e->as.index.index->kind != EX_RANGE && e->as.index.object->type && e->as.index.object->type->kind == TY_LIST &&
               plain_body_expr(e->as.index.object) && plain_body_expr(e->as.index.index);
    default: return false;
    }
}

static bool plain_arg(const Expr *e) {
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: return true;
    case EX_NAME: return e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_FIELD || e->as.name.ref == REF_CONST;
    case EX_UNARY: return plain_arg(e->as.unary.operand);
    case EX_BINARY: return e->as.binary.op != TOK_AND && e->as.binary.op != TOK_OR && e->as.binary.op != TOK_QQ &&
                           plain_arg(e->as.binary.left) && plain_arg(e->as.binary.right);
    case EX_FIELD: return !field_boxed(e) && plain_arg(e->as.field.object);
    case EX_INDEX: return e->as.index.index->kind != EX_RANGE && plain_arg(e->as.index.object) && plain_arg(e->as.index.index);
    default: return false;
    }
}

/* A receiver that can be written twice: a variable, self, or fields of them. */
static bool plain_receiver(const Expr *e) {
    while (e->kind == EX_FIELD && !field_boxed(e)) e = e->as.field.object;
    return e->kind == EX_NAME && (e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD) &&
           !(e->as.name.ref == REF_LOCAL && e->as.name.local && e->as.name.local->narrowed_from);
}

/* The method's body expression with the call's receiver and arguments put in. */
static void put_in(H *h, FnDecl *f, Expr *e, Expr *recv, Expr **args) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME: {
        int i = e->as.name.ref == REF_LOCAL ? param_index(f, e->as.name.local) : -1;
        if (i >= 0) {
            *e = *dup_expr(h, args[i]);
        } else if (e->as.name.ref == REF_SELF) {
            *e = *dup_expr(h, recv);
        } else if (e->as.name.ref == REF_FIELD) { /* data -> recv.data */
            Expr *obj = dup_expr(h, recv);
            const char *name = e->as.name.name;
            int field = e->as.name.field;
            Type *t = e->type;
            int line = e->line, col = e->col;
            memset(e, 0, sizeof *e);
            e->kind = EX_FIELD;
            e->line = line;
            e->col = col;
            e->type = t;
            e->as.field.object = obj;
            e->as.field.name = name;
            e->as.field.field = field;
        }
        break;
    }
    case EX_UNARY: put_in(h, f, e->as.unary.operand, recv, args); break;
    case EX_BINARY: put_in(h, f, e->as.binary.left, recv, args); put_in(h, f, e->as.binary.right, recv, args); break;
    case EX_FIELD: put_in(h, f, e->as.field.object, recv, args); break;
    case EX_INDEX: put_in(h, f, e->as.index.object, recv, args); put_in(h, f, e->as.index.index, recv, args); break;
    default: break;
    }
}

/* The method f is an accessor this can inline: one `return v` (a number) or
   one assignment into self, plain, each parameter used once. */
static Stmt *accessor_body(FnDecl *f, bool want_value) {
    if (!f || !f->owner || f->is_extern || f->is_generic || f->is_lambda || f->body.len != 1 || f->params.len > 8) return NULL;
    Stmt *s = f->body.items[0];
    if (s->except) return NULL;
    for (int i = 0; i < f->params.len; i++)
        if (f->params.items[i].is_var || f->params.items[i].default_value) return NULL;
    int uses[64] = {0};
    if (want_value) {
        if (s->kind != ST_RETURN || !s->as.ret.value || !is_num(s->as.ret.value->type) || !f->ret || f->ret != s->as.ret.value->type ||
            !plain_body_expr(s->as.ret.value))
            return NULL;
        count_params(f, s->as.ret.value, uses);
    } else {
        if (s->kind != ST_ASSIGN || s->as.assign.declares || !plain_body_expr(s->as.assign.value) || !plain_body_expr(s->as.assign.target))
            return NULL;
        const Expr *r = place_root(s->as.assign.target);
        if (r->kind != EX_NAME || (r->as.name.ref != REF_FIELD && r->as.name.ref != REF_SELF)) return NULL;
        count_params(f, s->as.assign.target, uses);
        count_params(f, s->as.assign.value, uses);
    }
    if (uses[63]) return NULL;
    for (int i = 0; i < f->params.len; i++)
        if (uses[i] != 1) return NULL;
    return s;
}

static bool call_args_ok(Expr *call, FnDecl *f, Expr **args) {
    if (call->as.call.args.len != f->params.len || !call->as.call.receiver || !plain_receiver(call->as.call.receiver)) return false;
    for (int i = 0; i < f->params.len; i++) {
        args[i] = call->as.call.args.items[i].value;
        if (args[i]->type != f->params.items[i].local->type || !plain_arg(args[i])) return false;
    }
    return true;
}

static void acc_block(H *h, Block *b);
static void acc_expr(H *h, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_CALL: {
        for (int i = 0; i < e->as.call.args.len; i++) acc_expr(h, e->as.call.args.items[i].value);
        FnDecl *f = e->as.call.fn;
        Expr *args[8];
        if (e->as.call.kind != CALL_METHOD || !f || f->is_mutating) break;
        Stmt *s = accessor_body(f, true);
        if (!s || !call_args_ok(e, f, args)) break;
        Expr *v = dup_expr(h, s->as.ret.value);
        put_in(h, f, v, e->as.call.receiver, args);
        *e = *v;
        break;
    }
    case EX_UNARY: acc_expr(h, e->as.unary.operand); break;
    case EX_BINARY: acc_expr(h, e->as.binary.left); acc_expr(h, e->as.binary.right); break;
    case EX_COND: acc_expr(h, e->as.cond.cond); acc_expr(h, e->as.cond.then); acc_expr(h, e->as.cond.els); break;
    case EX_FIELD: case EX_SAFE_FIELD: acc_expr(h, e->as.field.object); break;
    case EX_INDEX: acc_expr(h, e->as.index.object); acc_expr(h, e->as.index.index); break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) acc_expr(h, e->as.interp.parts.items[i].expr);
        break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) acc_expr(h, e->as.list.items.items[i]);
        break;
    default: break; /* not into lambdas or comprehensions */
    }
}

static void acc_stmt(H *h, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: {
        Expr *e = s->as.expr.expr;
        acc_expr(h, e);
        FnDecl *f = e->kind == EX_CALL ? e->as.call.fn : NULL;
        Expr *args[8];
        if (s->except || e->kind != EX_CALL || e->as.call.kind != CALL_METHOD || !f || !f->is_mutating) break;
        Stmt *body = accessor_body(f, false);
        if (!body || !call_args_ok(e, f, args)) break;
        Expr *t = dup_expr(h, body->as.assign.target), *v = dup_expr(h, body->as.assign.value);
        put_in(h, f, t, e->as.call.receiver, args);
        put_in(h, f, v, e->as.call.receiver, args);
        s->kind = ST_ASSIGN; /* m.set(r, c, x)  ->  m.data[r * m.n + c] = x */
        memset(&s->as, 0, sizeof s->as);
        s->as.assign.target = t;
        s->as.assign.op = body->as.assign.op;
        s->as.assign.value = v;
        s->as.assign.operand_type = body->as.assign.operand_type;
        break;
    }
    case ST_LET: acc_expr(h, s->as.let.init); break;
    case ST_ASSIGN: acc_expr(h, s->as.assign.target); acc_expr(h, s->as.assign.value); break;
    case ST_RETURN: acc_expr(h, s->as.ret.value); break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            acc_expr(h, s->as.if_.conds.items[i]);
            acc_block(h, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) acc_block(h, &s->as.if_.else_block);
        break;
    case ST_WHILE: acc_expr(h, s->as.while_.cond); acc_block(h, &s->as.while_.body); break;
    case ST_FOR: acc_block(h, &s->as.for_.body); break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) acc_block(h, &s->as.match.arms.items[i].body);
        break;
    case ST_ARENA: acc_block(h, &s->as.arena.body); break;
    default: break;
    }
}

static void acc_block(H *h, Block *b) {
    for (int i = 0; i < b->len; i++) acc_stmt(h, b->items[i]);
}

/* ---- indexes with calls in compound assignments ----
   heat[int(p.y)][int(p.x)] += 1.0: the native backend reads the target
   twice (old value, then the store), so an index that calls something goes
   into a hidden variable first. Only when the value calls nothing (else the
   calls' order could show). */
static bool has_call_expr(const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EX_CALL: case EX_COMP: case EX_LAMBDA: case EX_SPAWN: case EX_TRY: return true;
    case EX_UNARY: return has_call_expr(e->as.unary.operand);
    case EX_BINARY: return has_call_expr(e->as.binary.left) || has_call_expr(e->as.binary.right);
    case EX_COND: return has_call_expr(e->as.cond.cond) || has_call_expr(e->as.cond.then) || has_call_expr(e->as.cond.els);
    case EX_FIELD: case EX_SAFE_FIELD: return has_call_expr(e->as.field.object);
    case EX_INDEX: return has_call_expr(e->as.index.object) || has_call_expr(e->as.index.index);
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++)
            if (has_call_expr(e->as.interp.parts.items[i].expr)) return true;
        return false;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++)
            if (has_call_expr(e->as.list.items.items[i])) return true;
        return false;
    default: return false;
    }
}

static void idx_block(H *h, Block *b);
static void idx_stmt_blocks(H *h, Stmt *s) {
    switch (s->kind) {
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) idx_block(h, &s->as.if_.blocks.items[i]);
        if (s->as.if_.has_else) idx_block(h, &s->as.if_.else_block);
        break;
    case ST_WHILE: idx_block(h, &s->as.while_.body); break;
    case ST_FOR: idx_block(h, &s->as.for_.body); break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) idx_block(h, &s->as.match.arms.items[i].body);
        break;
    case ST_ARENA: idx_block(h, &s->as.arena.body); break;
    case ST_DEFER: idx_block(h, &s->as.defer.body); break;
    default: break;
    }
}

static void idx_block(H *h, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        idx_stmt_blocks(h, s);
        if (s->kind != ST_ASSIGN || s->as.assign.op == TOK_EQ || s->except || has_call_expr(s->as.assign.value)) continue;
        Block lets = {0};
        for (Expr *t = s->as.assign.target; t->kind == EX_INDEX || t->kind == EX_FIELD;
             t = t->kind == EX_INDEX ? t->as.index.object : t->as.field.object) {
            if (t->kind != EX_INDEX || !has_call_expr(t->as.index.index) || t->as.index.index->kind == EX_RANGE) continue;
            Expr *ix = t->as.index.index, *copy = arena_new(h->arena, Expr);
            *copy = *ix;
            Local *l = new_hidden(h, copy);
            make_name(ix, l);
            vec_push(&lets, new_let(h, l, copy));
        }
        if (!lets.len) continue;
        Block nb = {0}; /* the outermost index was found first: it runs last, as it did */
        for (int k = 0; k < i; k++) vec_push(&nb, b->items[k]);
        for (int k = lets.len - 1; k >= 0; k--) vec_push(&nb, lets.items[k]);
        for (int k = i; k < b->len; k++) vec_push(&nb, b->items[k]);
        i += lets.len;
        *b = nb;
    }
}

/* ---- long sums into an accumulator ----
   n = up[cl] + up[c] + up[cr] + mid[cl] + ...: between terms the running
   total of a long chain lives in a stack slot (each term may call the
   runtime). As `var acc = up[cl]; acc += up[c]; ...` it is a variable the
   backend keeps in a register. Same order, same overflow checks. */
static bool is_i64t(const Type *t) { return t && t->kind == TY_INT && t->bits == 64 && t->is_signed; }

static int chain_terms(Expr *e, Expr **terms, TokenKind *ops, int max) {
    int n = 0;
    Expr *rev[32];
    TokenKind rop[32];
    while (e->kind == EX_BINARY && (e->as.binary.op == TOK_PLUS || e->as.binary.op == TOK_MINUS) && !e->as.binary.wrap &&
           is_i64t(e->type) && is_i64t(e->as.binary.operand_type) && n < max - 1) {
        rev[n] = e->as.binary.right;
        rop[n++] = e->as.binary.op;
        e = e->as.binary.left;
    }
    terms[0] = e;
    ops[0] = TOK_PLUS;
    for (int i = 0; i < n; i++) {
        terms[i + 1] = rev[n - 1 - i];
        ops[i + 1] = rop[n - 1 - i];
    }
    return n + 1;
}

static Stmt *new_acc_step(H *h, Local *l, TokenKind op, Expr *v) {
    Stmt *s = arena_new(h->arena, Stmt);
    s->kind = ST_ASSIGN;
    s->line = v->line;
    s->col = v->col;
    s->narrow_done = true;
    Expr *t = arena_new(h->arena, Expr);
    t->line = v->line;
    t->col = v->col;
    make_name(t, l);
    s->as.assign.target = t;
    s->as.assign.op = op == TOK_PLUS ? TOK_PLUS_EQ : TOK_MINUS_EQ;
    s->as.assign.value = v;
    s->as.assign.operand_type = l->type;
    return s;
}

static void chain_block(H *h, Block *b);
static void chain_stmt_blocks(H *h, Stmt *s) {
    switch (s->kind) {
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) chain_block(h, &s->as.if_.blocks.items[i]);
        if (s->as.if_.has_else) chain_block(h, &s->as.if_.else_block);
        break;
    case ST_WHILE: chain_block(h, &s->as.while_.body); break;
    case ST_FOR: chain_block(h, &s->as.for_.body); break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) chain_block(h, &s->as.match.arms.items[i].body);
        break;
    case ST_ARENA: chain_block(h, &s->as.arena.body); break;
    default: break;
    }
}

static void chain_block(H *h, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        chain_stmt_blocks(h, s);
        if (s->except) continue;
        Expr **slot = NULL;
        if (s->kind == ST_LET) slot = &s->as.let.init;
        else if (s->kind == ST_ASSIGN && s->as.assign.op == TOK_EQ && s->as.assign.target->kind == EX_NAME &&
                 s->as.assign.target->as.name.ref == REF_LOCAL)
            slot = &s->as.assign.value;
        if (!slot || !*slot || (*slot)->kind != EX_BINARY) continue;
        Expr *terms[32];
        TokenKind ops[32];
        int n = chain_terms(*slot, terms, ops, 32);
        int heavy = 0;
        for (int k = 1; k < n; k++) heavy += terms[k]->kind != EX_NAME && terms[k]->kind != EX_INT;
        if (n < 4 || heavy < 2) continue;
        Local *l = new_hidden(h, terms[0]);
        l->type = (*slot)->type;
        l->is_var = true;
        Block nb = {0};
        for (int k = 0; k < i; k++) vec_push(&nb, b->items[k]);
        vec_push(&nb, new_let(h, l, terms[0]));
        for (int k = 1; k < n; k++) vec_push(&nb, new_acc_step(h, l, ops[k], terms[k]));
        Expr *nm = arena_new(h->arena, Expr);
        nm->line = (*slot)->line;
        nm->col = (*slot)->col;
        make_name(nm, l);
        *slot = nm;
        for (int k = i; k < b->len; k++) vec_push(&nb, b->items[k]);
        i += n;
        *b = nb;
    }
}

static void hoist_fn(H *h, FnDecl *fn) {
    if (!fn || fn->is_extern || fn->is_generic) return;
    h->fn = fn;
    idx_block(h, &fn->body);
    acc_block(h, &fn->body);
    opt_block(h, &fn->body);
    share_body(h, &fn->body);
    chain_block(h, &fn->body);
}

void hoist_module(Module *m, Arena *arena) {
    H h = {arena, NULL, 0};
    for (int i = 0; i < m->fns.len; i++) hoist_fn(&h, m->fns.items[i]);
    for (int i = 0; i < m->instances.len; i++) hoist_fn(&h, m->instances.items[i]);
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len; k++) hoist_fn(&h, m->structs.items[i]->methods.items[k]);
    if (m->main) hoist_fn(&h, m->main);
}
