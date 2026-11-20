/*
 * The ownership pass (see own.h): which values can be read in place
 * instead of being shared with a reference count of their own.
 *
 * Messer has no references: a variable's value can only change through a
 * statement that names the variable (an assignment to it or to a part of
 * it, a `var` argument, a method that changes it). Functions can't see the
 * caller's variables and lambdas copy what they capture. So "nothing writes
 * y here" is a question about the text of the function, which this pass
 * answers by walking it.
 */

#include <string.h>

#include "own.h"
#include "check.h"

typedef struct {
    FnDecl *fn;
    Vec(Local *) bad_roots; /* match bindings and except names: not borrowed from */
} Own;

/* A narrowed optional (inside `if p:`) stands for the variable it unwraps. */
static Local *base(Local *l) {
    while (l && l->narrowed_from) l = l->narrowed_from;
    return l;
}

/* The variable a place belongs to: y for y, y.f, y[i], y.f[i].g. *self is set
   for self and its fields. NULL when e isn't a place. */
static Local *place_root(Expr *e, bool *self) {
    for (;;) {
        switch (e->kind) {
        case EX_NAME:
            if (e->as.name.ref == REF_LOCAL) return base(e->as.name.local);
            if (e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD) *self = true;
            return NULL;
        case EX_FIELD: e = e->as.field.object; break;
        case EX_INDEX: e = e->as.index.object; break;
        default: return NULL;
        }
    }
}

/* A place whose value can be read in place: a variable, a struct or tuple
   field, a list, dict or tuple element (not a character of a text, which is
   a new text, or an optional's field through ?.). */
static bool is_place(Expr *e) {
    switch (e->kind) {
    case EX_NAME:
        return e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD;
    case EX_FIELD: {
        Type *t = e->as.field.object->type;
        return t && (t->kind == TY_STRUCT || t->kind == TY_TUPLE) && is_place(e->as.field.object);
    }
    case EX_INDEX: {
        Type *t = e->as.index.object->type;
        return t && (t->kind == TY_LIST || t->kind == TY_DICT || t->kind == TY_TUPLE) && is_place(e->as.index.object);
    }
    default: return false;
    }
}

/* ---- does this code write the variable root (or self)? ---- */

typedef struct {
    Local *root;
    bool self;
    bool found;
} Writes;

static bool hits(Writes *w, Expr *target) {
    bool self = false;
    Local *r = place_root(target, &self);
    if (self) return w->self;
    return r && w->root && r == w->root;
}

static void w_block(Writes *w, Block *b);

static void w_expr(Writes *w, Expr *e) {
    if (!e || w->found) return;
    switch (e->kind) {
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) w_expr(w, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: w_expr(w, e->as.unary.operand); break;
    case EX_BINARY:
        w_expr(w, e->as.binary.left);
        w_expr(w, e->as.binary.right);
        break;
    case EX_COND:
        w_expr(w, e->as.cond.cond);
        w_expr(w, e->as.cond.then);
        w_expr(w, e->as.cond.els);
        break;
    case EX_CALL: {
        Expr *callee = e->as.call.callee, *recv = e->as.call.receiver;
        if (e->as.call.has_var_arg) { /* changes its receiver or a var argument */
            if (recv && hits(w, recv)) w->found = true;
            if (!recv && callee && callee->kind == EX_NAME && callee->as.name.ref == REF_METHOD && w->self) w->found = true;
            if (callee && callee->kind == EX_FIELD && hits(w, callee->as.field.object)) w->found = true;
            for (int i = 0; i < e->as.call.args.len; i++)
                if (hits(w, e->as.call.args.items[i].value)) w->found = true;
        }
        w_expr(w, callee);
        if (recv) w_expr(w, recv);
        for (int i = 0; i < e->as.call.args.len; i++) w_expr(w, e->as.call.args.items[i].value);
        break;
    }
    case EX_FIELD:
    case EX_SAFE_FIELD: w_expr(w, e->as.field.object); break;
    case EX_INDEX:
        w_expr(w, e->as.index.object);
        w_expr(w, e->as.index.index);
        break;
    case EX_RANGE:
        w_expr(w, e->as.range.lo);
        w_expr(w, e->as.range.hi);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) w_expr(w, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            w_expr(w, e->as.dict.keys.items[i]);
            w_expr(w, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: w_expr(w, e->as.try_.operand); break;
    case EX_BOX: w_expr(w, e->as.box.operand); break;
    case EX_COMP:
        if (e->as.comp.loop) w_block(w, e->as.comp.loop);
        break;
    default: break; /* a lambda's body changes only its own copies */
    }
}

static void w_stmt(Writes *w, Stmt *s) {
    if (w->found) return;
    switch (s->kind) {
    case ST_EXPR: w_expr(w, s->as.expr.expr); break;
    case ST_LET: w_expr(w, s->as.let.init); break;
    case ST_ASSIGN:
        if (!s->as.assign.declares && hits(w, s->as.assign.target)) w->found = true;
        w_expr(w, s->as.assign.target);
        w_expr(w, s->as.assign.value);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            w_expr(w, s->as.if_.conds.items[i]);
            w_block(w, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) w_block(w, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        w_expr(w, s->as.while_.cond);
        w_block(w, &s->as.while_.body);
        break;
    case ST_FOR:
        w_expr(w, s->as.for_.iter);
        w_expr(w, s->as.for_.lo);
        w_expr(w, s->as.for_.hi);
        w_expr(w, s->as.for_.step);
        w_block(w, &s->as.for_.body);
        break;
    case ST_RETURN: w_expr(w, s->as.ret.value); break;
    case ST_MATCH:
        w_expr(w, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) w_block(w, &s->as.match.arms.items[i].body);
        break;
    case ST_RAISE: w_expr(w, s->as.raise.value); break;
    case ST_COMP_PUSH:
        if (w->root && base(s->as.push.target) == w->root) w->found = true;
        w_expr(w, s->as.push.key);
        w_expr(w, s->as.push.value);
        break;
    case ST_UNPACK:
        if (s->as.unpack.locals)
            for (int i = 0; i < s->as.unpack.names.len; i++)
                if (s->as.unpack.locals[i] && !s->as.unpack.declares[i] && w->root && base(s->as.unpack.locals[i]) == w->root)
                    w->found = true;
        w_expr(w, s->as.unpack.value);
        break;
    case ST_DEFER: w_block(w, &s->as.defer.body); break;
    case ST_ARENA: w_block(w, &s->as.arena.body); break;
    case ST_UNSAFE: w_block(w, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) w_block(w, &s->except->body);
}

static void w_block(Writes *w, Block *b) {
    for (int i = 0; i < b->len && !w->found; i++) w_stmt(w, b->items[i]);
}

/* ---- uses of a variable: how many, and whether a defer or lambda sees it ---- */

typedef struct {
    Local *l;
    int count;
    int in_defer;
    bool bad;
    bool moves; /* a use that may move l (its last use, or one the next statement overwrites) */
} Uses;

static void u_block(Uses *u, Block *b);

static void u_expr(Uses *u, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref == REF_LOCAL && base(e->as.name.local) == u->l) {
            u->count++;
            if (u->in_defer) u->bad = true;
            if (e->as.name.local == u->l && !own_no_move(u->l, e)) u->moves = true;
        }
        break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) u_expr(u, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: u_expr(u, e->as.unary.operand); break;
    case EX_BINARY:
        u_expr(u, e->as.binary.left);
        u_expr(u, e->as.binary.right);
        break;
    case EX_COND:
        u_expr(u, e->as.cond.cond);
        u_expr(u, e->as.cond.then);
        u_expr(u, e->as.cond.els);
        break;
    case EX_CALL:
        u_expr(u, e->as.call.callee);
        if (e->as.call.receiver) u_expr(u, e->as.call.receiver);
        for (int i = 0; i < e->as.call.args.len; i++) u_expr(u, e->as.call.args.items[i].value);
        break;
    case EX_FIELD:
    case EX_SAFE_FIELD: u_expr(u, e->as.field.object); break;
    case EX_INDEX:
        u_expr(u, e->as.index.object);
        u_expr(u, e->as.index.index);
        break;
    case EX_RANGE:
        u_expr(u, e->as.range.lo);
        u_expr(u, e->as.range.hi);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) u_expr(u, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            u_expr(u, e->as.dict.keys.items[i]);
            u_expr(u, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: u_expr(u, e->as.try_.operand); break;
    case EX_BOX: u_expr(u, e->as.box.operand); break;
    case EX_COMP:
        if (e->as.comp.loop) u_block(u, e->as.comp.loop);
        break;
    case EX_LAMBDA:
        for (int i = 0; i < e->as.lambda.captures.len; i++)
            if (base(e->as.lambda.captures.items[i]) == u->l) {
                u->count++;
                u->bad = true;
            }
        break;
    default: break;
    }
}

static void u_stmt(Uses *u, Stmt *s) {
    switch (s->kind) {
    case ST_EXPR: u_expr(u, s->as.expr.expr); break;
    case ST_LET: u_expr(u, s->as.let.init); break;
    case ST_ASSIGN:
        u_expr(u, s->as.assign.target);
        u_expr(u, s->as.assign.value);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            u_expr(u, s->as.if_.conds.items[i]);
            u_block(u, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) u_block(u, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        u_expr(u, s->as.while_.cond);
        u_block(u, &s->as.while_.body);
        break;
    case ST_FOR:
        u_expr(u, s->as.for_.iter);
        u_expr(u, s->as.for_.lo);
        u_expr(u, s->as.for_.hi);
        u_expr(u, s->as.for_.step);
        u_block(u, &s->as.for_.body);
        break;
    case ST_RETURN: u_expr(u, s->as.ret.value); break;
    case ST_MATCH:
        u_expr(u, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) u_block(u, &s->as.match.arms.items[i].body);
        break;
    case ST_RAISE: u_expr(u, s->as.raise.value); break;
    case ST_COMP_PUSH:
        u_expr(u, s->as.push.key);
        u_expr(u, s->as.push.value);
        break;
    case ST_UNPACK: u_expr(u, s->as.unpack.value); break;
    case ST_DEFER:
        u->in_defer++;
        u_block(u, &s->as.defer.body);
        u->in_defer--;
        break;
    case ST_ARENA: u_block(u, &s->as.arena.body); break;
    case ST_UNSAFE: u_block(u, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) u_block(u, &s->except->body);
}

static void u_block(Uses *u, Block *b) {
    for (int i = 0; i < b->len; i++) u_stmt(u, b->items[i]);
}

static void scan_fn(FnDecl *fn);
const char *own_no_move(Local *l, Expr *e);
static void take_block(Block *b);

/* ---- the decisions ---- */

static bool root_ok(Own *o, Local *r, bool self) {
    if (self) return !o->fn->is_mutating;
    if (!r) return false;
    for (int i = 0; i < o->bad_roots.len; i++)
        if (o->bad_roots.items[i] == r) return false;
    return true;
}

/* x = place at b[i]: borrowed if nothing from here to x's last use in this
   block writes the place's variable. */
static void try_borrow(Own *o, Block *b, int i, Local *l, Expr *init) {
    if (!l) return;
    l->borrowed = false;
    if (l->is_var || !type_is_managed(l->type) || init->type != l->type || !is_place(init)) return;
    bool self = false;
    Local *r = place_root(init, &self);
    if (!root_ok(o, r, self) || r == l) return;
    int last = i;
    for (int k = i + 1; k < b->len; k++) {
        Uses u = {l, 0, 0, false, false};
        u_stmt(&u, b->items[k]);
        if (u.bad) return;
        if (u.count) last = k;
    }
    Writes w = {self ? NULL : r, self, false};
    w_expr(&w, init);
    for (int k = i + 1; k <= last && !w.found; k++) w_stmt(&w, b->items[k]);
    if (w.found) return;
    /* r may not be moved while l is in use (into a variable that might die
       before l's last use); a move of r here, as in q = p at p's last use,
       is free anyway */
    if (r) {
        Uses ru = {r, 0, 0, false, false};
        u_expr(&ru, init);
        for (int k = i + 1; k <= last && !ru.moves; k++) u_stmt(&ru, b->items[k]);
        if (ru.moves) return;
    }
    l->borrowed = true;
}

static void own_block(Own *o, Block *b);

static void own_stmt(Own *o, Stmt *s) {
    switch (s->kind) {
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) own_block(o, &s->as.if_.blocks.items[i]);
        if (s->as.if_.has_else) own_block(o, &s->as.if_.else_block);
        break;
    case ST_WHILE: own_block(o, &s->as.while_.body); break;
    case ST_FOR: {
        own_block(o, &s->as.for_.body);
        s->as.for_.borrow_iter = false;
        Expr *it = s->as.for_.iter;
        if (s->as.for_.iter_kind == FOR_RANGE || !it || !is_place(it)) break;
        bool self = false;
        Local *r = place_root(it, &self);
        if (!root_ok(o, r, self)) break;
        Writes w = {self ? NULL : r, self, false};
        w_expr(&w, it);
        w_block(&w, &s->as.for_.body);
        s->as.for_.borrow_iter = !w.found;
        break;
    }
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) own_block(o, &s->as.match.arms.items[i].body);
        break;
    case ST_DEFER: own_block(o, &s->as.defer.body); break;
    case ST_ARENA: own_block(o, &s->as.arena.body); break;
    case ST_UNSAFE: own_block(o, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) own_block(o, &s->except->body);
}

static void own_block(Own *o, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        own_stmt(o, s);
        if (s->except) continue;
        if (s->kind == ST_LET && !s->as.let.is_var && s->as.let.local) try_borrow(o, b, i, s->as.let.local, s->as.let.init);
        else if (s->kind == ST_ASSIGN && s->as.assign.declares && s->as.assign.op == TOK_EQ)
            try_borrow(o, b, i, s->as.assign.declares, s->as.assign.value);
    }
}

/* Variables bound by match patterns and except clauses: never borrowed from. */
static void collect_bad(Own *o, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        if (s->except) {
            if (s->except->local) vec_push(&o->bad_roots, s->except->local);
            collect_bad(o, &s->except->body);
        }
        switch (s->kind) {
        case ST_IF:
            for (int k = 0; k < s->as.if_.blocks.len; k++) collect_bad(o, &s->as.if_.blocks.items[k]);
            if (s->as.if_.has_else) collect_bad(o, &s->as.if_.else_block);
            break;
        case ST_WHILE: collect_bad(o, &s->as.while_.body); break;
        case ST_FOR: collect_bad(o, &s->as.for_.body); break;
        case ST_MATCH:
            for (int k = 0; k < s->as.match.arms.len; k++) {
                MatchArm *a = &s->as.match.arms.items[k];
                for (int p = 0; p < a->patterns.len; p++)
                    for (int q = 0; q < a->patterns.items[p].bind_locals.len; q++)
                        if (a->patterns.items[p].bind_locals.items[q]) vec_push(&o->bad_roots, a->patterns.items[p].bind_locals.items[q]);
                collect_bad(o, &a->body);
            }
            break;
        case ST_DEFER: collect_bad(o, &s->as.defer.body); break;
        case ST_ARENA: collect_bad(o, &s->as.arena.body); break;
        case ST_UNSAFE: collect_bad(o, &s->as.unsafe.body); break;
        default: break;
        }
    }
}

void own_fn(FnDecl *fn) {
    if (!fn || fn->is_extern) return;
    Own o = {fn, {0}};
    scan_fn(fn); /* last uses first: a borrow must not stop a move */
    collect_bad(&o, &fn->body);
    own_block(&o, &fn->body);
    take_block(&fn->body);
    vec_free(&o.bad_roots);
}

/* ------------------------------------------------------------------ */
/* Last-use scan: storing a variable's value at its last use moves it  */
/* (no retain now, no release later) instead of sharing it.            */
/*                                                                     */
/* The scan walks a function body in source order and remembers, per  */
/* variable, its last use. Without loops, source order is execution    */
/* order, so a use is the last one to run when it's the last in the    */
/* text and the loops around it are the loops around the declaration.  */
/* Variables used in a defer (runs later) or captured by a lambda are  */
/* never moved, and the last use must be the only one in its statement */
/* (f(x, x) reads x twice).                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    int loops;
    int in_defer;
    Stmt *stmt;
    Local *counting; /* counting mode: only count the uses of this variable */
    int count;
    Expr *found;
} Scan;

static void scan_block(Scan *s, Block *b);

static void scan_decl(Scan *s, Local *l) {
    if (!l || s->counting) return;
    l->movable = true;
    l->decl_loops = s->loops;
    l->last_use = NULL;
    l->last_stmt = NULL;
}

static void scan_use(Scan *s, Expr *e) {
    Local *l = e->as.name.local;
    if (s->counting) {
        if (l == s->counting) {
            s->count++;
            s->found = e;
        }
        return;
    }
    if (!l || l->last_use == e) return; /* the same expression reached twice */
    if (s->in_defer) l->no_move = true;
    if (l->last_stmt == s->stmt) l->last_stmt_uses++;
    else {
        l->last_stmt = s->stmt;
        l->last_stmt_uses = 1;
    }
    l->last_use = e;
    l->last_loops = s->loops;
}

static void scan_expr(Scan *s, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref == REF_LOCAL) scan_use(s, e);
        break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) scan_expr(s, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: scan_expr(s, e->as.unary.operand); break;
    case EX_BINARY:
        scan_expr(s, e->as.binary.left);
        scan_expr(s, e->as.binary.right);
        break;
    case EX_COND:
        scan_expr(s, e->as.cond.cond);
        scan_expr(s, e->as.cond.then);
        scan_expr(s, e->as.cond.els);
        break;
    case EX_CALL: {
        Expr *callee = e->as.call.callee, *recv = e->as.call.receiver;
        scan_expr(s, callee);
        if (recv && !(callee && callee->kind == EX_FIELD && callee->as.field.object == recv)) scan_expr(s, recv);
        for (int i = 0; i < e->as.call.args.len; i++) scan_expr(s, e->as.call.args.items[i].value);
        break;
    }
    case EX_FIELD:
    case EX_SAFE_FIELD: scan_expr(s, e->as.field.object); break;
    case EX_INDEX:
        scan_expr(s, e->as.index.object);
        scan_expr(s, e->as.index.index);
        break;
    case EX_RANGE:
        scan_expr(s, e->as.range.lo);
        scan_expr(s, e->as.range.hi);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) scan_expr(s, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            scan_expr(s, e->as.dict.keys.items[i]);
            scan_expr(s, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: scan_expr(s, e->as.try_.operand); break;
    case EX_BOX: scan_expr(s, e->as.box.operand); break;
    case EX_COMP: {
        int before = s->count;
        if (e->as.comp.loop) scan_block(s, e->as.comp.loop);
        if (s->counting && s->count > before) s->count += 2; /* used in a loop: never a single use */
        break;
    }
    case EX_LAMBDA: /* copies the captured variables when it's made */
        for (int i = 0; i < e->as.lambda.captures.len; i++) {
            Local *l = e->as.lambda.captures.items[i];
            if (s->counting) s->count += l == s->counting ? 2 : 0;
            else l->no_move = true;
        }
        break;
    default: break;
    }
}

static void scan_stmt(Scan *s, Stmt *st) {
    Stmt *outer = s->stmt;
    s->stmt = st;
    switch (st->kind) {
    case ST_EXPR: scan_expr(s, st->as.expr.expr); break;
    case ST_LET:
        scan_expr(s, st->as.let.init);
        break;
    case ST_ASSIGN: {
        Expr *t = st->as.assign.target;
        scan_expr(s, st->as.assign.value);
        if (!(st->as.assign.op == TOK_EQ && t->kind == EX_NAME)) scan_expr(s, t); /* x = ... only writes x */
        break;
    }
    case ST_IF:
        for (int i = 0; i < st->as.if_.conds.len; i++) {
            scan_expr(s, st->as.if_.conds.items[i]);
            if (!s->counting && i < st->as.if_.narrowed.len && st->as.if_.narrowed.items[i]) {
                Local *n = st->as.if_.narrowed.items[i];
                if (n->narrowed_from) n->narrowed_from->no_move = true; /* the unwrapped copy borrows it */
            }
            scan_block(s, &st->as.if_.blocks.items[i]);
        }
        if (st->as.if_.has_else) scan_block(s, &st->as.if_.else_block);
        break;
    case ST_WHILE:
        s->loops++;
        scan_expr(s, st->as.while_.cond);
        scan_block(s, &st->as.while_.body);
        s->loops--;
        break;
    case ST_FOR:
        scan_expr(s, st->as.for_.iter);
        s->loops++;
        scan_block(s, &st->as.for_.body);
        s->loops--;
        break;
    case ST_RETURN: scan_expr(s, st->as.ret.value); break;
    case ST_MATCH:
        scan_expr(s, st->as.match.subject);
        for (int i = 0; i < st->as.match.arms.len; i++) scan_block(s, &st->as.match.arms.items[i].body);
        break;
    case ST_RAISE: scan_expr(s, st->as.raise.value); break;
    case ST_COMP_PUSH:
        scan_expr(s, st->as.push.key);
        scan_expr(s, st->as.push.value);
        break;
    case ST_UNPACK: scan_expr(s, st->as.unpack.value); break;
    case ST_DEFER:
        s->in_defer++;
        scan_block(s, &st->as.defer.body);
        s->in_defer--;
        break;
    case ST_ARENA: scan_block(s, &st->as.arena.body); break;
    case ST_UNSAFE: scan_block(s, &st->as.unsafe.body); break;
    default: break;
    }
    if (st->except) scan_block(s, &st->except->body);
    s->stmt = outer;
    /* declarations take effect after their statement */
    if (st->kind == ST_LET) scan_decl(s, st->as.let.local);
    if (st->kind == ST_ASSIGN) scan_decl(s, st->as.assign.declares);
    if (st->kind == ST_UNPACK && st->as.unpack.locals)
        for (int i = 0; i < st->as.unpack.names.len; i++)
            if (st->as.unpack.declares[i]) scan_decl(s, st->as.unpack.locals[i]);
}

/* use(x) followed by x = <something without x>: the value x had is never
   read again, so the one use of x in the first statement may move it, even
   in a loop (the flush in parts.append(cur) + cur = ""). */
static void mark_overwrite(Stmt *st, Stmt *next) {
    if (next->kind != ST_ASSIGN || next->as.assign.op != TOK_EQ || next->as.assign.declares || next->except) return;
    Expr *t = next->as.assign.target;
    if (t->kind != EX_NAME || t->as.name.ref != REF_LOCAL || !t->as.name.local) return;
    if (st->except || !(st->kind == ST_EXPR || st->kind == ST_LET || st->kind == ST_ASSIGN || st->kind == ST_COMP_PUSH)) return;
    Local *l = t->as.name.local;
    Scan c = {0, 0, NULL, l, 0, NULL};
    scan_expr(&c, next->as.assign.value);
    if (c.count) return;
    scan_stmt(&c, st);
    if (st->kind == ST_ASSIGN && st->as.assign.target->kind == EX_NAME && st->as.assign.target->as.name.local == l) return;
    if (c.count == 1) c.found->as.name.overwritten_next = true;
}

static void scan_block(Scan *s, Block *b) {
    for (int i = 0; i < b->len; i++) {
        scan_stmt(s, b->items[i]);
        if (!s->counting && i + 1 < b->len) mark_overwrite(b->items[i], b->items[i + 1]);
    }
}

static void scan_fn(FnDecl *fn) {
    Scan s = {0};
    for (int i = 0; i < fn->params.len; i++) /* a kept parameter owns its value, like a variable */
        if (fn->params.items[i].local && fn->params.items[i].local->sink) scan_decl(&s, fn->params.items[i].local);
    scan_block(&s, &fn->body);
}

int own_count_uses(Local *l, Expr *e) {
    Scan c = {0};
    c.counting = l;
    scan_expr(&c, e);
    return c.count;
}

/* Why storing local l (read by e) can't be a move, or NULL if it can, as far
   as the function's text says (a backend adds what only it knows). */
const char *own_no_move(Local *l, Expr *e) {
    if ((l->is_param && !l->sink) || l->by_ref) return "a parameter: borrowed from the caller";
    if (l->borrowed) return "it reads another variable in place";
    if (l->narrowed_from || !l->movable) return "a loop or pattern variable";
    if (l->no_move) return "used by a defer or a lambda";
    if (!e->as.name.overwritten_next) {
        if (l->last_use != e) return "used again later";
        if (l->last_loops != l->decl_loops) return "inside a loop";
        if (l->last_stmt_uses != 1) return "used twice in this statement";
    }
    return NULL;
}

/* ---- kept parameters (own_module) ---- */

typedef void (*ExprFn)(Expr *e, void *ctx);
static void each_block(Block *b, ExprFn f, void *ctx);

/* Every expression, statements and lambdas included; a function named as
   the callee of a call is not visited (it isn't used as a value there). */
static void each_expr(Expr *e, ExprFn f, void *ctx) {
    if (!e) return;
    f(e, ctx);
    switch (e->kind) {
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) each_expr(e->as.interp.parts.items[i].expr, f, ctx);
        break;
    case EX_UNARY: each_expr(e->as.unary.operand, f, ctx); break;
    case EX_BINARY:
        each_expr(e->as.binary.left, f, ctx);
        each_expr(e->as.binary.right, f, ctx);
        break;
    case EX_COND:
        each_expr(e->as.cond.cond, f, ctx);
        each_expr(e->as.cond.then, f, ctx);
        each_expr(e->as.cond.els, f, ctx);
        break;
    case EX_CALL: {
        Expr *callee = e->as.call.callee;
        if (callee && !(callee->kind == EX_NAME && (callee->as.name.ref == REF_FN || callee->as.name.ref == REF_METHOD)))
            each_expr(callee, f, ctx);
        if (e->as.call.receiver) each_expr(e->as.call.receiver, f, ctx);
        for (int i = 0; i < e->as.call.args.len; i++) each_expr(e->as.call.args.items[i].value, f, ctx);
        break;
    }
    case EX_FIELD:
    case EX_SAFE_FIELD: each_expr(e->as.field.object, f, ctx); break;
    case EX_INDEX:
        each_expr(e->as.index.object, f, ctx);
        each_expr(e->as.index.index, f, ctx);
        break;
    case EX_RANGE:
        each_expr(e->as.range.lo, f, ctx);
        each_expr(e->as.range.hi, f, ctx);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) each_expr(e->as.list.items.items[i], f, ctx);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            each_expr(e->as.dict.keys.items[i], f, ctx);
            each_expr(e->as.dict.values.items[i], f, ctx);
        }
        break;
    case EX_TRY: each_expr(e->as.try_.operand, f, ctx); break;
    case EX_BOX: each_expr(e->as.box.operand, f, ctx); break;
    case EX_COMP:
        if (e->as.comp.loop) each_block(e->as.comp.loop, f, ctx);
        break;
    case EX_LAMBDA:
        if (e->as.lambda.fn) each_block(&e->as.lambda.fn->body, f, ctx);
        else each_expr(e->as.lambda.body, f, ctx);
        break;
    default: break;
    }
}

static void each_stmt(Stmt *s, ExprFn f, void *ctx) {
    switch (s->kind) {
    case ST_EXPR: each_expr(s->as.expr.expr, f, ctx); break;
    case ST_LET: each_expr(s->as.let.init, f, ctx); break;
    case ST_ASSIGN:
        each_expr(s->as.assign.target, f, ctx);
        each_expr(s->as.assign.value, f, ctx);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            each_expr(s->as.if_.conds.items[i], f, ctx);
            each_block(&s->as.if_.blocks.items[i], f, ctx);
        }
        if (s->as.if_.has_else) each_block(&s->as.if_.else_block, f, ctx);
        break;
    case ST_WHILE:
        each_expr(s->as.while_.cond, f, ctx);
        each_block(&s->as.while_.body, f, ctx);
        break;
    case ST_FOR:
        each_expr(s->as.for_.iter, f, ctx);
        each_expr(s->as.for_.lo, f, ctx);
        each_expr(s->as.for_.hi, f, ctx);
        each_expr(s->as.for_.step, f, ctx);
        each_block(&s->as.for_.body, f, ctx);
        break;
    case ST_RETURN: each_expr(s->as.ret.value, f, ctx); break;
    case ST_MATCH:
        each_expr(s->as.match.subject, f, ctx);
        for (int i = 0; i < s->as.match.arms.len; i++) each_block(&s->as.match.arms.items[i].body, f, ctx);
        break;
    case ST_RAISE: each_expr(s->as.raise.value, f, ctx); break;
    case ST_COMP_PUSH:
        each_expr(s->as.push.key, f, ctx);
        each_expr(s->as.push.value, f, ctx);
        break;
    case ST_UNPACK: each_expr(s->as.unpack.value, f, ctx); break;
    case ST_DEFER: each_block(&s->as.defer.body, f, ctx); break;
    case ST_ARENA: each_block(&s->as.arena.body, f, ctx); break;
    case ST_UNSAFE: each_block(&s->as.unsafe.body, f, ctx); break;
    default: break;
    }
    if (s->except) each_block(&s->except->body, f, ctx);
}

static void each_block(Block *b, ExprFn f, void *ctx) {
    for (int i = 0; i < b->len; i++) each_stmt(b->items[i], f, ctx);
}

static void mark_value(Expr *e, void *ctx) {
    (void)ctx;
    if (e->kind == EX_NAME && e->as.name.ref == REF_FN && e->as.name.fn) e->as.name.fn->as_value = true;
}

/* A function whose parameters may be passed owned: called only directly,
   by name, with one calling convention. */
static bool plain_fn(FnDecl *fn) {
    return fn && !fn->is_extern && !fn->is_lambda && !fn->owner && !fn->as_value && !fn->is_generic && !fn->is_script;
}

/* Is e, read at p's last use, stored there (so an owned p would move)? */
typedef struct {
    Local *p;
    bool found;
} Kept;

static void kept_at(Kept *k, Expr *x) {
    if (x && x->kind == EX_NAME && x->as.name.ref == REF_LOCAL && x->as.name.local == k->p && x == k->p->last_use) k->found = true;
}

static void kept_expr(Expr *e, void *ctx) {
    Kept *k = ctx;
    switch (e->kind) {
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) kept_at(k, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            kept_at(k, e->as.dict.keys.items[i]);
            kept_at(k, e->as.dict.values.items[i]);
        }
        break;
    case EX_CALL: {
        CallKind ck = e->as.call.kind;
        Builtin b = e->as.call.builtin;
        FnDecl *fn = e->as.call.fn;
        for (int i = 0; i < e->as.call.args.len; i++) {
            Expr *a = e->as.call.args.items[i].value;
            if (ck == CALL_CONSTRUCT || ck == CALL_VARIANT || (ck == CALL_BUILTIN && (b == BI_APPEND || b == BI_INSERT)))
                kept_at(k, a);
            else if (ck == CALL_FN && plain_fn(fn) && i < fn->params.len && fn->params.items[i].local &&
                     fn->params.items[i].local->sink)
                kept_at(k, a);
        }
        break;
    }
    default: break;
    }
}

static void kept_stmts(Kept *k, Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        switch (s->kind) {
        case ST_RETURN: kept_at(k, s->as.ret.value); break;
        case ST_LET: kept_at(k, s->as.let.init); break;
        case ST_ASSIGN:
            if (s->as.assign.op == TOK_EQ) kept_at(k, s->as.assign.value);
            break;
        case ST_COMP_PUSH:
            kept_at(k, s->as.push.key);
            kept_at(k, s->as.push.value);
            break;
        case ST_IF:
            for (int j = 0; j < s->as.if_.blocks.len; j++) kept_stmts(k, &s->as.if_.blocks.items[j]);
            if (s->as.if_.has_else) kept_stmts(k, &s->as.if_.else_block);
            break;
        case ST_WHILE: kept_stmts(k, &s->as.while_.body); break;
        case ST_FOR: kept_stmts(k, &s->as.for_.body); break;
        case ST_MATCH:
            for (int j = 0; j < s->as.match.arms.len; j++) kept_stmts(k, &s->as.match.arms.items[j].body);
            break;
        case ST_ARENA: kept_stmts(k, &s->as.arena.body); break;
        case ST_UNSAFE: kept_stmts(k, &s->as.unsafe.body); break;
        default: break; /* defer bodies run later: their uses never move */
        }
        if (s->except) kept_stmts(k, &s->except->body);
    }
}

static bool param_kept(FnDecl *fn, Local *p) {
    if (!p || p->sink || p->is_var || p->by_ref || !type_is_managed(p->type)) return false;
    if (!p->last_use || p->no_move || p->last_loops != 0 || p->last_stmt_uses != 1) return false;
    Kept k = {p, false};
    kept_stmts(&k, &fn->body);
    each_block(&fn->body, kept_expr, &k);
    return k.found;
}

typedef Vec(FnDecl *) FnList;

static void own_module_fn(FnDecl *fn, FnList *all) {
    if (fn) vec_push(all, fn);
}

void own_module(Module *m) {
    FnList all = {0};
    for (int i = 0; i < m->fns.len; i++) own_module_fn(m->fns.items[i], &all);
    for (int i = 0; i < m->instances.len; i++) own_module_fn(m->instances.items[i], &all);
    for (int i = 0; i < m->structs.len; i++)
        for (int k = 0; k < m->structs.items[i]->methods.len; k++) own_module_fn(m->structs.items[i]->methods.items[k], &all);
    if (m->main) own_module_fn(m->main, &all);
    for (int i = 0; i < all.len; i++) {
        FnDecl *fn = all.items[i];
        if (fn->is_extern) continue;
        each_block(&fn->body, mark_value, NULL);
        for (int k = 0; k < fn->params.len; k++)
            if (fn->params.items[k].default_value) each_expr(fn->params.items[k].default_value, mark_value, NULL);
    }
    each_block(&m->script, mark_value, NULL);
    for (int i = 0; i < all.len; i++)
        if (plain_fn(all.items[i])) scan_fn(all.items[i]);
    /* a parameter kept by passing it on to another function's kept
       parameter: repeat until nothing changes */
    for (bool changed = true; changed;) {
        changed = false;
        for (int i = 0; i < all.len; i++) {
            FnDecl *fn = all.items[i];
            if (!plain_fn(fn)) continue;
            for (int k = 0; k < fn->params.len; k++) {
                Local *p = fn->params.items[k].local;
                if (param_kept(fn, p)) {
                    p->sink = true;
                    changed = true;
                }
            }
        }
    }
    vec_free(&all);
}
/* ---- take a value out, change it, put it back ----
   var l = d[k] (or xs[i], p.f, d.get(k) ?? [] ...) followed, in the same
   block, by d[k] = l at l's last use, with nothing in between touching d or
   leaving the block early: l takes the value out of its place (which is left
   empty, as nothing can see it) instead of sharing it, so changing l doesn't
   copy it. */

static bool same_key(Expr *a, Expr *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case EX_INT: return a->as.int_lit.value == b->as.int_lit.value;
    case EX_STRING: return a->as.str.len == b->as.str.len && !memcmp(a->as.str.bytes, b->as.str.bytes, (size_t)a->as.str.len);
    case EX_NAME: return a->as.name.ref == REF_LOCAL && b->as.name.ref == REF_LOCAL && base(a->as.name.local) == base(b->as.name.local);
    default: return false;
    }
}

static bool key_ok(Expr *k) {
    return k->kind == EX_INT || k->kind == EX_STRING || (k->kind == EX_NAME && k->as.name.ref == REF_LOCAL);
}

static bool same_place(Expr *a, Expr *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case EX_NAME: return a->as.name.ref == REF_LOCAL && b->as.name.ref == REF_LOCAL && base(a->as.name.local) == base(b->as.name.local);
    case EX_FIELD: return a->as.field.field == b->as.field.field && same_place(a->as.field.object, b->as.field.object);
    case EX_INDEX: return same_key(a->as.index.index, b->as.index.index) && same_place(a->as.index.object, b->as.index.object);
    default: return false;
    }
}

/* A place whose variable this function may change: a var local or var
   parameter, then struct fields and list or dict elements with simple keys.
   Its variable and the keys' variables go to *root and keys. */
typedef Vec(Local *) LocalList;

static bool changeable_place(Expr *e, Local **root, LocalList *keys) {
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref != REF_LOCAL || !e->as.name.local || !e->as.name.local->is_var || e->as.name.local->narrowed_from) return false;
        *root = e->as.name.local;
        return true;
    case EX_FIELD:
        return e->as.field.object->type && e->as.field.object->type->kind == TY_STRUCT && changeable_place(e->as.field.object, root, keys);
    case EX_INDEX: {
        Type *t = e->as.index.object->type;
        if (!t || (t->kind != TY_LIST && t->kind != TY_DICT) || !key_ok(e->as.index.index)) return false;
        if (e->as.index.index->kind == EX_NAME) vec_push(keys, base(e->as.index.index->as.name.local));
        return changeable_place(e->as.index.object, root, keys);
    }
    default: return false;
    }
}

/* Does this code leave the range early (return, raise, a failure handled
   elsewhere, break/continue of a loop outside it)? */
typedef struct {
    int loops;
    bool found;
} Exits;

static void x_block(Exits *x, Block *b);

static void x_expr(Expr *e, void *ctx) {
    if (e->kind == EX_TRY) ((Exits *)ctx)->found = true;
}

static void x_stmt(Exits *x, Stmt *s) {
    if (s->except) x->found = true;
    switch (s->kind) {
    case ST_RETURN: case ST_RAISE: x->found = true; break;
    case ST_BREAK: case ST_CONTINUE:
        if (!x->loops) x->found = true;
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) x_block(x, &s->as.if_.blocks.items[i]);
        if (s->as.if_.has_else) x_block(x, &s->as.if_.else_block);
        break;
    case ST_WHILE:
    case ST_FOR:
        x->loops++;
        x_block(x, s->kind == ST_WHILE ? &s->as.while_.body : &s->as.for_.body);
        x->loops--;
        break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) x_block(x, &s->as.match.arms.items[i].body);
        break;
    case ST_DEFER: x_block(x, &s->as.defer.body); break;
    case ST_ARENA: x_block(x, &s->as.arena.body); break;
    case ST_UNSAFE: x_block(x, &s->as.unsafe.body); break;
    default: break;
    }
    Block one = {&s, 1, 1};
    each_block(&one, x_expr, x);
}

static void x_block(Exits *x, Block *b) {
    for (int i = 0; i < b->len && !x->found; i++) x_stmt(x, b->items[i]);
}

/* The place l = init reads, if it can be taken: init itself, or d[k] for
   d.get(k) ?? <an empty list, an empty dict or a text literal>. */
static Expr *take_source(Expr *init, Expr **dict, Expr **key) {
    *dict = *key = NULL;
    if (init->kind == EX_INDEX || init->kind == EX_FIELD) return init;
    if (init->kind != EX_BINARY || init->as.binary.op != TOK_QQ) return NULL;
    Expr *g = init->as.binary.left, *d = init->as.binary.right;
    if (g->kind != EX_CALL || g->as.call.kind != CALL_BUILTIN || g->as.call.builtin != BI_GET || !g->as.call.receiver ||
        g->as.call.args.len != 1)
        return NULL;
    bool simple = (d->kind == EX_LIST && d->as.list.items.len == 0) || (d->kind == EX_DICT && d->as.dict.keys.len == 0) ||
                  d->kind == EX_STRING;
    if (!simple || d->type != init->type) return NULL;
    *dict = g->as.call.receiver;
    *key = g->as.call.args.items[0].value;
    return NULL;
}

static void try_take(Block *b, int i, Local *l, Expr *init) {
    l->take = false;
    if (!l->is_var || !type_is_managed(l->type) || init->type != l->type) return;
    Expr *dict, *key, *src = take_source(init, &dict, &key);
    Local *root = NULL;
    LocalList keys = {0};
    bool ok = src ? changeable_place(src, &root, &keys)
                  : dict && key_ok(key) && dict->type && dict->type->kind == TY_DICT && changeable_place(dict, &root, &keys);
    if (ok && !src && key->kind == EX_NAME) vec_push(&keys, base(key->as.name.local));
    for (int k = i + 1; ok && k < b->len; k++) {
        Stmt *s = b->items[k];
        Uses u = {root, 0, 0, false, false};
        u_stmt(&u, s);
        if (!u.count) {
            Exits x = {0, false};
            x_stmt(&x, s);
            Writes w = {NULL, false, false};
            for (int q = 0; q < keys.len && !w.found; q++) {
                w.root = keys.items[q];
                w_stmt(&w, s);
            }
            if (x.found || w.found) ok = false;
            continue;
        }
        /* the first statement touching the place's variable must put l back */
        Expr *t = s->kind == ST_ASSIGN ? s->as.assign.target : NULL, *v = t ? s->as.assign.value : NULL;
        bool back = t && s->as.assign.op == TOK_EQ && !s->except && v->kind == EX_NAME && v->as.name.ref == REF_LOCAL &&
                    v->as.name.local == l && l->last_use == v && !own_no_move(l, v);
        if (back) back = src ? same_place(t, src) : t->kind == EX_INDEX && same_place(t->as.index.object, dict) && same_key(t->as.index.index, key);
        if (back) l->take = true;
        break;
    }
    vec_free(&keys);
}

static void take_block(Block *b);

static void take_stmt(Stmt *s) {
    switch (s->kind) {
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) take_block(&s->as.if_.blocks.items[i]);
        if (s->as.if_.has_else) take_block(&s->as.if_.else_block);
        break;
    case ST_WHILE: take_block(&s->as.while_.body); break;
    case ST_FOR: take_block(&s->as.for_.body); break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) take_block(&s->as.match.arms.items[i].body);
        break;
    case ST_DEFER: take_block(&s->as.defer.body); break;
    case ST_ARENA: take_block(&s->as.arena.body); break;
    case ST_UNSAFE: take_block(&s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) take_block(&s->except->body);
}

static void take_block(Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        take_stmt(s);
        if (s->except) continue;
        if (s->kind == ST_LET && s->as.let.local) try_take(b, i, s->as.let.local, s->as.let.init);
        else if (s->kind == ST_ASSIGN && s->as.assign.declares && s->as.assign.op == TOK_EQ)
            try_take(b, i, s->as.assign.declares, s->as.assign.value);
    }
}