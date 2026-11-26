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
        return e->as.name.ref == REF_LOCAL || e->as.name.ref == REF_SELF || (e->as.name.ref == REF_FIELD && !field_boxed(e));
    case EX_FIELD: {
        Type *t = e->as.field.object->type;
        return t && (t->kind == TY_STRUCT || t->kind == TY_TUPLE) && !field_boxed(e) && is_place(e->as.field.object);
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
    Expr *place; /* optional: only writes that may reach this part of root count */
} Writes;

/* The fields and indexes from a place's variable outward (NULL: an index);
   -1 when there are too many to follow. */
static int place_steps(Expr *e, const char **st, int max) {
    int n;
    switch (e->kind) {
    case EX_NAME:
        if (e->as.name.ref != REF_FIELD) return 0;
        st[0] = e->as.name.name;
        return 1;
    case EX_FIELD:
        n = place_steps(e->as.field.object, st, max);
        if (n < 0 || n == max) return -1;
        st[n] = e->as.field.name;
        return n + 1;
    case EX_INDEX:
        n = place_steps(e->as.index.object, st, max);
        if (n < 0 || n == max) return -1;
        st[n] = NULL;
        return n + 1;
    default: return 0;
    }
}

/* self.evicted and self.data (or p.a and p.b) are different values: a write
   to one never touches the other. Elements (xs[i], xs[j]) may be the same. */
static bool disjoint(Expr *a, Expr *b) {
    const char *x[16], *y[16];
    int n = place_steps(a, x, 16), m = place_steps(b, y, 16);
    if (n < 0 || m < 0) return false;
    for (int i = 0; i < n && i < m; i++) {
        if (!x[i] || !y[i]) return false;
        if (strcmp(x[i], y[i]) != 0) return true;
    }
    return false;
}

static bool hits(Writes *w, Expr *target) {
    bool self = false;
    Local *r = place_root(target, &self);
    bool same = self ? w->self : (r && w->root && r == w->root);
    return same && !(w->place && disjoint(target, w->place));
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
        if (s->as.match.by_ref && hits(w, s->as.match.subject)) w->found = true; /* var names change it in place */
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
    /* d.get(k) reads a value of d's in place too (an optional around it) */
    bool get = init->kind == EX_CALL && init->as.call.kind == CALL_BUILTIN && init->as.call.builtin == BI_GET &&
               init->as.call.receiver && init->as.call.receiver->type && init->as.call.receiver->type->kind == TY_DICT &&
               is_place(init->as.call.receiver);
    if (l->is_var || !type_is_managed(l->type) || init->type != l->type || !(is_place(init) || get)) return;
    bool self = false;
    Local *r = place_root(get ? init->as.call.receiver : init, &self);
    if (!root_ok(o, r, self) || r == l) return;
    int last = i;
    for (int k = i + 1; k < b->len; k++) {
        Uses u = {l, 0, 0, false, false};
        u_stmt(&u, b->items[k]);
        if (u.bad) {
            l->why = WHY_LAMBDA_DEFER;
            return;
        }
        if (u.count) last = k;
    }
    Writes w = {self ? NULL : r, self, false, NULL};
    w_expr(&w, init);
    int k = i + 1;
    for (; k <= last && !w.found; k++) w_stmt(&w, b->items[k]);
    if (w.found) {
        l->why = WHY_SOURCE_WRITTEN;
        l->why_name = self ? "self" : r->name;
        l->why_line = k - 1 > i ? b->items[k - 1]->line : init->line;
        return;
    }
    /* r may not be moved while l is in use (into a variable that might die
       before l's last use); a move of r here, as in q = p at p's last use,
       is free anyway */
    if (r) {
        Uses ru = {r, 0, 0, false, false};
        u_expr(&ru, init);
        int m = i + 1;
        for (; m <= last && !ru.moves; m++) u_stmt(&ru, b->items[m]);
        if (ru.moves) {
            l->why = WHY_SOURCE_MOVED;
            l->why_name = r->name;
            l->why_line = m - 1 > i ? b->items[m - 1]->line : init->line;
            return;
        }
    }
    l->borrowed = true;
    l->why = WHY_NONE;
}

static void own_block(Own *o, Block *b);

/* ---- a loop body that leaves right after changing what it loops over ----
   for k in d: if old(k): d.remove(k); break -- the change is never seen by
   the iteration (it stops), so the loop reads d in place too. Between the
   change and leaving, nothing may read the loop's element or a variable
   declared in the body (they may point into what was changed), and no path
   may go round again (continue, or the end of the body). */

typedef Vec(Local *) LocalVec;
enum { LV_CLEAN, LV_DIRTY, LV_GONE }; /* a path: unchanged, changed, left the loop */

typedef struct {
    Writes w;        /* the variable looped over */
    LocalVec inner;  /* the element and the body's own variables */
    bool fail;
} Leave;

static void inner_locals(LocalVec *v, Block *b);
static void inner_stmt(LocalVec *v, Stmt *s) {
    switch (s->kind) {
    case ST_LET: if (s->as.let.local) vec_push(v, s->as.let.local); break;
    case ST_ASSIGN: if (s->as.assign.declares) vec_push(v, s->as.assign.declares); break;
    case ST_UNPACK:
        if (s->as.unpack.locals)
            for (int i = 0; i < s->as.unpack.names.len; i++)
                if (s->as.unpack.locals[i]) vec_push(v, s->as.unpack.locals[i]);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.blocks.len; i++) inner_locals(v, &s->as.if_.blocks.items[i]);
        for (int i = 0; i < s->as.if_.narrowed.len; i++)
            if (s->as.if_.narrowed.items[i]) vec_push(v, s->as.if_.narrowed.items[i]);
        if (s->as.if_.has_else) inner_locals(v, &s->as.if_.else_block);
        break;
    case ST_WHILE: inner_locals(v, &s->as.while_.body); break;
    case ST_FOR:
        if (s->as.for_.local) vec_push(v, s->as.for_.local);
        inner_locals(v, &s->as.for_.body);
        break;
    case ST_MATCH:
        for (int i = 0; i < s->as.match.arms.len; i++) {
            MatchArm *a = &s->as.match.arms.items[i];
            for (int p = 0; p < a->patterns.len; p++)
                for (int k = 0; k < a->patterns.items[p].bind_locals.len; k++)
                    if (a->patterns.items[p].bind_locals.items[k]) vec_push(v, a->patterns.items[p].bind_locals.items[k]);
            inner_locals(v, &a->body);
        }
        break;
    case ST_DEFER: inner_locals(v, &s->as.defer.body); break;
    case ST_ARENA: inner_locals(v, &s->as.arena.body); break;
    case ST_UNSAFE: inner_locals(v, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) {
        if (s->except->local) vec_push(v, s->except->local);
        inner_locals(v, &s->except->body);
    }
}
static void inner_locals(LocalVec *v, Block *b) {
    for (int i = 0; i < b->len; i++) inner_stmt(v, b->items[i]);
}

static bool lv_writes_expr(Leave *x, Expr *e) {
    Writes w = x->w;
    w.found = false;
    w_expr(&w, e);
    return w.found;
}
static bool lv_writes(Leave *x, Stmt *s) {
    Writes w = x->w;
    w.found = false;
    w_stmt(&w, s);
    return w.found;
}

static int lv_join(int a, int b) {
    if (a == LV_GONE) return b;
    if (b == LV_GONE) return a;
    return a > b ? a : b;
}

static int lv_block(Leave *x, Block *b, int st);

static int lv_stmt(Leave *x, Stmt *s, int st) {
    if (x->fail || st == LV_GONE) return st;
    if (st == LV_DIRTY) /* after the change: nothing that may point into it */
        for (int i = 0; i < x->inner.len; i++) {
            Local *l = x->inner.items[i];
            if (!type_is_managed(l->type)) continue;
            Uses u = {l, 0, 0, false, false};
            u_stmt(&u, s);
            if (u.count) {
                x->fail = true;
                return st;
            }
        }
    switch (s->kind) {
    case ST_BREAK:
    case ST_RETURN:
    case ST_RAISE: return LV_GONE;
    case ST_CONTINUE:
        if (st == LV_DIRTY) x->fail = true;
        return LV_GONE; /* unchanged: the next round is as if nothing happened */
    case ST_IF: {
        int out = LV_GONE;
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            if (lv_writes_expr(x, s->as.if_.conds.items[i])) x->fail = true;
            out = lv_join(out, lv_block(x, &s->as.if_.blocks.items[i], st));
        }
        out = lv_join(out, s->as.if_.has_else ? lv_block(x, &s->as.if_.else_block, st) : st);
        return out;
    }
    case ST_MATCH: {
        if (lv_writes_expr(x, s->as.match.subject) || (s->as.match.by_ref && lv_writes(x, s))) {
            x->fail = true;
            return st;
        }
        int out = st; /* (as if no case ran) */
        for (int i = 0; i < s->as.match.arms.len; i++) out = lv_join(out, lv_block(x, &s->as.match.arms.items[i].body, st));
        return out;
    }
    case ST_ARENA: return lv_block(x, &s->as.arena.body, st);
    case ST_UNSAFE: return lv_block(x, &s->as.unsafe.body, st);
    case ST_WHILE:
    case ST_FOR:
    case ST_DEFER:
        if (lv_writes(x, s)) x->fail = true; /* a change inside an inner loop or a defer: not followed */
        return st;
    default:
        if (s->except) {
            if (lv_writes(x, s)) {
                x->fail = true;
                return st;
            }
            return lv_join(st, lv_block(x, &s->except->body, st));
        }
        return lv_writes(x, s) ? LV_DIRTY : st;
    }
}

static int lv_block(Leave *x, Block *b, int st) {
    for (int i = 0; i < b->len && !x->fail; i++) st = lv_stmt(x, b->items[i], st);
    return st;
}

/* Does every change of the loop's variable in body leave the loop at once? */
static bool leaves_after_change(Writes w, Local *elem, Block *body) {
    Leave x = {w, {0}, false};
    if (elem) vec_push(&x.inner, elem);
    inner_locals(&x.inner, body);
    int st = lv_block(&x, body, LV_CLEAN);
    bool ok = !x.fail && st != LV_DIRTY;
    vec_free(&x.inner);
    return ok;
}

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
        /* (self in a changing method too: every write to it is in the text) */
        if (!(self || root_ok(o, r, self))) break;
        Writes w = {self ? NULL : r, self, false, it};
        w_expr(&w, it);
        if (w.found) break;
        w_block(&w, &s->as.for_.body);
        bool changed = w.found;
        w.found = false;
        s->as.for_.borrow_iter = !changed || leaves_after_change(w, s->as.for_.local, &s->as.for_.body);
        break;
    }
    case ST_MATCH: {
        for (int i = 0; i < s->as.match.arms.len; i++) own_block(o, &s->as.match.arms.items[i].body);
        /* match on a place nothing in the cases writes or moves: read where it
           is (no copy); its names borrow from it */
        s->as.match.in_place = false;
        Expr *subj = s->as.match.subject;
        if (s->as.match.by_ref || !subj->type || !type_is_managed(subj->type) || !is_place(subj)) break;
        bool self = false;
        Local *r = place_root(subj, &self);
        if (!root_ok(o, r, self)) break;
        Writes w = {self ? NULL : r, self, false, NULL};
        w_expr(&w, subj);
        for (int i = 0; i < s->as.match.arms.len && !w.found; i++) w_block(&w, &s->as.match.arms.items[i].body);
        if (w.found) break;
        if (r) {
            Uses ru = {r, 0, 0, false, false};
            for (int i = 0; i < s->as.match.arms.len && !ru.moves; i++)
                for (int k = 0; k < s->as.match.arms.items[i].body.len && !ru.moves; k++) u_stmt(&ru, s->as.match.arms.items[i].body.items[k]);
            if (ru.moves) break;
        }
        s->as.match.in_place = true;
        break;
    }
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

static void stack_text(FnDecl *fn);
typedef Vec(FnDecl *) FnList;
static void reads_only_params(FnList *all);

void own_fn(FnDecl *fn) {
    if (!fn || fn->is_extern) return;
    Own o = {fn, {0}};
    scan_fn(fn); /* last uses first: a borrow must not stop a move */
    collect_bad(&o, &fn->body);
    own_block(&o, &fn->body);
    take_block(&fn->body);
    stack_text(fn);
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

/* Where a use is: the branch arms around it, outermost first. */
typedef struct {
    Stmt *s; /* an if or match */
    int arm;
} Arm;
typedef Vec(Arm) ArmList;

typedef struct {
    Local *l;
    Expr *e;
    Stmt *stmt;
    int loops;
    Arm *path;
    int depth;
} UseRec;

typedef struct {
    int loops;
    int in_defer;
    Stmt *stmt;
    Local *counting; /* counting mode: only count the uses of this variable */
    int count;
    Expr *found;
    ArmList arms;          /* the branch arms the scan is in */
    Vec(UseRec) uses;      /* every use, in source order (for path_last) */
} Scan;

static void scan_block(Scan *s, Block *b);

/* One arm of an if or match: uses in different arms never both run. */
static void scan_arm(Scan *s, Stmt *st, int arm, Block *b) {
    if (s->counting) {
        scan_block(s, b);
        return;
    }
    Arm a = {st, arm};
    vec_push(&s->arms, a);
    scan_block(s, b);
    s->arms.len--;
}

static void scan_decl(Scan *s, Local *l) {
    if (!l || s->counting) return;
    l->movable = true;
    l->decl_loops = s->loops;
    l->last_use = NULL;
    l->last_stmt = NULL;
}

static void scan_use(Scan *s, Expr *e) {
    Local *l = base(e->as.name.local); /* inside if p: the unwrapped p is a use of p (its last use may move p's value out) */
    if (s->counting) {
        if (l == s->counting) {
            s->count++;
            s->found = e;
        }
        return;
    }
    if (!l || l->last_use == e) return; /* the same expression reached twice */
    if (s->in_defer) l->no_move = true;
    UseRec r = {l, e, s->stmt, s->loops, NULL, s->arms.len};
    if (r.depth) {
        r.path = malloc(sizeof(Arm) * (size_t)r.depth);
        memcpy(r.path, s->arms.items, sizeof(Arm) * (size_t)r.depth);
    }
    vec_push(&s->uses, r);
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
            /* the unwrapped p reads p in place: its uses count as p's (scan_use), so p moves only at the last of them */
            scan_arm(s, st, i, &st->as.if_.blocks.items[i]);
        }
        if (st->as.if_.has_else) scan_arm(s, st, st->as.if_.conds.len, &st->as.if_.else_block);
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
        for (int i = 0; i < st->as.match.arms.len; i++) scan_arm(s, st, i, &st->as.match.arms.items[i].body);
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
    Scan c = {0, 0, NULL, l, 0, NULL, {0}, {0}};
    scan_expr(&c, next->as.assign.value);
    if (c.count) return;
    scan_stmt(&c, st);
    if (st->kind == ST_ASSIGN && st->as.assign.target->kind == EX_NAME && st->as.assign.target->as.name.local == l) return;
    if (c.count == 1) c.found->as.name.overwritten_next = true;
}

static void mark_self_replace(Stmt *st);
static void scan_block(Scan *s, Block *b) {
    for (int i = 0; i < b->len; i++) {
        if (!s->counting) mark_self_replace(b->items[i]);
        scan_stmt(s, b->items[i]);
        if (!s->counting && i + 1 < b->len) mark_overwrite(b->items[i], b->items[i + 1]);
    }
}

/* Can use b run after use a? Not when they are in different arms of the
   same if or match. */
static bool exclusive(UseRec *a, UseRec *b) {
    for (int k = 0; k < a->depth && k < b->depth; k++) {
        if (a->path[k].s != b->path[k].s) return false; /* different statements, one after the other */
        if (a->path[k].arm != b->path[k].arm) return true;
    }
    return false;
}

static bool dict_key_target(Stmt *st, Expr *e) {
    if (!st || st->kind != ST_ASSIGN || st->as.assign.op != TOK_EQ || st->except) return false;
    Expr *t = st->as.assign.target;
    return t->kind == EX_INDEX && t->as.index.index == e && t->as.index.object->type && t->as.index.object->type->kind == TY_DICT;
}

/* path_last: a use that is the last one on every path through it (later
   uses are all in other arms of an if or match around it), in the loops of
   the declaration and alone in its statement, may move the variable like its
   last use: `if key in d: ... else: d[key] = v` hands key to the dict. */
static void mark_path_last(Scan *s) {
    for (int i = 0; i < s->uses.len; i++) {
        UseRec *u = &s->uses.items[i];
        Local *l = u->l;
        if (u->loops != l->decl_loops || !l->movable) continue;
        bool key = dict_key_target(u->stmt, u->e); /* d[k] = v: v is computed before k is stored */
        bool ok = true;
        for (int j = 0; j < s->uses.len && ok; j++) {
            UseRec *v = &s->uses.items[j];
            if (v->l != l || j == i) continue;
            if (v->stmt == u->stmt) ok = key && j < i; /* used twice in this statement: only reads in the value before */
            else if (j > i && !exclusive(u, v)) ok = false;
        }
        if (ok) u->e->as.name.path_last = true;
    }
    for (int i = 0; i < s->uses.len; i++) free(s->uses.items[i].path);
    vec_free(&s->uses);
    vec_free(&s->arms);
}

static void scan_fn(FnDecl *fn) {
    Scan s = {0};
    for (int i = 0; i < fn->params.len; i++) /* a kept parameter owns its value, like a variable */
        if (fn->params.items[i].local && fn->params.items[i].local->sink) scan_decl(&s, fn->params.items[i].local);
    scan_block(&s, &fn->body);
    mark_path_last(&s);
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
    if (l->narrowed_from || !l->movable) return "it is part of another value (a list being looped over, a matched value or an unwrapped optional), which keeps it too";
    if (l->no_move) return "used by a defer or a lambda";
    if (!e->as.name.overwritten_next && !e->as.name.path_last) {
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

static void (*stmt_hook)(Stmt *s, void *ctx); /* when set: called for every statement each_block reaches */

static void each_stmt(Stmt *s, ExprFn f, void *ctx) {
    if (stmt_hook) stmt_hook(s, ctx);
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
static IfaceList *own_ifaces; /* methods an interface names may be called through a vtable */

static bool iface_method(FnDecl *fn) {
    if (!own_ifaces) return true;
    for (int i = 0; i < own_ifaces->len; i++) {
        IfaceDecl *d = own_ifaces->items[i];
        for (int k = 0; k < d->methods.len; k++)
            if (!strcmp(d->methods.items[k]->name, fn->name)) return true;
    }
    return false;
}

static bool plain_fn(FnDecl *fn) { /* used as a value too: the value calls a thunk that lends (codegen, native) */
    return fn && !fn->is_extern && !fn->is_lambda && !fn->is_generic && !fn->is_script && (!fn->owner || !iface_method(fn));
}

/* Is e, read at p's last use, stored there (so an owned p would move)? */
typedef struct {
    Local *p;
    bool found;
} Kept;

static void kept_at(Kept *k, Expr *x) {
    if (x && x->kind == EX_NAME && x->as.name.ref == REF_LOCAL && base(x->as.name.local) == k->p && x == k->p->last_use) k->found = true;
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
            else if ((ck == CALL_FN || ck == CALL_METHOD) && plain_fn(fn) && i < fn->params.len && fn->params.items[i].local &&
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

static void own_module_fn(FnDecl *fn, FnList *all) {
    if (fn) vec_push(all, fn);
}

/* x = f(..., x, ...): the statement replaces x once the value is made, so its
   one read there may move x, even in a loop (root = insert(root, k)). Not
   when a failure could leave the statement early (try, except): x would be
   left empty. */
static void has_try(Expr *e, void *ctx) {
    if (e->kind == EX_TRY || (e->kind == EX_COMP && e->as.comp.except)) *(bool *)ctx = true;
}

static void mark_self_replace(Stmt *st) {
    if (st->kind != ST_ASSIGN || st->as.assign.op != TOK_EQ || st->as.assign.declares || st->except) return;
    Expr *t = st->as.assign.target;
    if (t->kind != EX_NAME || t->as.name.ref != REF_LOCAL || !t->as.name.local || !type_is_managed(t->type)) return;
    Expr *v = st->as.assign.value;
    if (v->kind != EX_CALL || (v->as.call.kind != CALL_FN && v->as.call.kind != CALL_METHOD)) return; /* x = f(x), not x = x */
    bool tries = false;
    each_expr(st->as.assign.value, has_try, &tries);
    if (tries) return;
    Scan c = {0};
    c.counting = t->as.name.local;
    scan_expr(&c, st->as.assign.value);
    if (c.count == 1 && c.found) c.found->as.name.overwritten_next = true;
}

/* ---- moving a value out of its box ----
   `n.left = insert(n.left, k)`, left a boxed field (Field.boxed) and the
   argument going to a kept parameter: the field is replaced as soon as the
   call returns, so its value is moved out of the box (the box freed, or
   given up if shared) instead of copied with a count for every part. Only
   when nothing else in the statement can see the variable, and the call
   can't fail (a caught failure would see the field empty). */
static void mentions_local(Expr *e, void *ctx) {
    void **c = ctx;
    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local == c[0]) c[1] = e;
}

static bool same_field_place(const Expr *a, const Expr *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == EX_NAME) return a->as.name.ref == REF_LOCAL && a->as.name.local == b->as.name.local;
    if (a->kind == EX_FIELD) return a->as.field.field == b->as.field.field && same_field_place(a->as.field.object, b->as.field.object);
    return false;
}

static void box_take_stmt(Stmt *s) {
    if (s->kind != ST_ASSIGN || s->as.assign.op != TOK_EQ || s->except) return;
    Expr *t = s->as.assign.target, *v = s->as.assign.value;
    if (t->kind != EX_FIELD || !field_boxed(t) || v->kind != EX_CALL) return;
    const Expr *r = t;
    while (r->kind == EX_FIELD) r = r->as.field.object;
    if (r->kind != EX_NAME || r->as.name.ref != REF_LOCAL || !r->as.name.local) return;
    Local *root = r->as.name.local;
    FnDecl *fn = v->as.call.fn;
    if ((v->as.call.kind != CALL_FN && v->as.call.kind != CALL_METHOD) || !fn || fn->is_extern || !fn->ret ||
        fn->ret->kind == TY_RESULT)
        return;
    int at = -1;
    for (int i = 0; i < v->as.call.args.len; i++) {
        Expr *a = v->as.call.args.items[i].value;
        if (same_field_place(a, t)) {
            if (at >= 0) return; /* twice */
            at = i;
            continue;
        }
        void *c[2] = {root, NULL};
        each_expr(a, mentions_local, c);
        if (c[1]) return;
    }
    if (at < 0 || at >= fn->params.len) return;
    Local *p = fn->params.items[at].local;
    if (!p || !p->sink || fn->params.items[at].is_var || v->as.call.args.items[at].value->type != p->type) return;
    if (v->as.call.receiver) {
        void *c[2] = {root, NULL};
        each_expr(v->as.call.receiver, mentions_local, c);
        if (c[1]) return;
    }
    if (v->as.call.kind == CALL_METHOD && !v->as.call.receiver) return; /* a method of self: self isn't a local, but keep it plain */
    v->as.call.args.items[at].value->take = true;
}

static void box_take_block(Block *b) {
    for (int i = 0; i < b->len; i++) {
        Stmt *s = b->items[i];
        box_take_stmt(s);
        switch (s->kind) {
        case ST_IF:
            for (int k = 0; k < s->as.if_.blocks.len; k++) box_take_block(&s->as.if_.blocks.items[k]);
            if (s->as.if_.has_else) box_take_block(&s->as.if_.else_block);
            break;
        case ST_WHILE: box_take_block(&s->as.while_.body); break;
        case ST_FOR: box_take_block(&s->as.for_.body); break;
        case ST_MATCH:
            for (int k = 0; k < s->as.match.arms.len; k++) box_take_block(&s->as.match.arms.items[k].body);
            break;
        case ST_ARENA: box_take_block(&s->as.arena.body); break;
        case ST_UNSAFE: box_take_block(&s->as.unsafe.body); break;
        default: break; /* not in defer: it runs while leaving */
        }
    }
}

void own_module(Module *m) {
    FnList all = {0};
    own_ifaces = &m->ifaces;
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
    reads_only_params(&all);
    for (int i = 0; i < all.len; i++)
        if (!all.items[i]->is_extern && !all.items[i]->is_generic) box_take_block(&all.items[i]->body);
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
        return e->as.field.object->type && e->as.field.object->type->kind == TY_STRUCT && !field_boxed(e) &&
               changeable_place(e->as.field.object, root, keys);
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
            Writes w = {NULL, false, false, NULL};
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

/* ---- constant list literals ----
   [1, 2, 3] or ["a", "b"] made only of literals of the element's own type is
   built once, as static data both backends emit: a list buffer whose count
   starts so high it never reaches 1 (so it's never freed, and changing a
   variable that holds it copies it first, as for any shared list). */

static bool same_scalar(Type *a, Type *b) {
    return a && b && a->kind == b->kind && a->bits == b->bits && a->is_signed == b->is_signed;
}

bool own_const_item(Expr *x, Type *t, int64_t *iv, double *fv) {
    bool neg = false;
    if (x->kind == EX_UNARY && x->as.unary.op == TOK_MINUS) {
        neg = true;
        x = x->as.unary.operand;
    }
    switch (t->kind) {
    case TY_INT:
        if (t->bits != 64 || !t->is_signed || x->kind != EX_INT || !same_scalar(x->type, t)) return false;
        if (iv) *iv = neg ? (int64_t)(0 - x->as.int_lit.value) : (int64_t)x->as.int_lit.value;
        return true;
    case TY_FLOAT:
        if (t->bits != 64 || x->kind != EX_FLOAT || !same_scalar(x->type, t)) return false;
        if (fv) *fv = neg ? -x->as.float_lit.value : x->as.float_lit.value;
        return true;
    case TY_BOOL:
        if (neg || x->kind != EX_BOOL) return false;
        if (iv) *iv = x->as.bool_lit;
        return true;
    case TY_TXT: return !neg && x->kind == EX_STRING;
    default: return false;
    }
}

bool own_const_list(Expr *e) {
    if (e->kind != EX_LIST || !e->type || e->type->kind != TY_LIST || e->as.list.items.len == 0) return false;
    for (int i = 0; i < e->as.list.items.len; i++)
        if (!own_const_item(e->as.list.items.items[i], e->type->elem, NULL, NULL)) return false;
    return true;
}

/* ---- text kept on the stack ----
   Text built by interpolation that is only read, never kept, needs no buffer
   of its own: "{x},{y}" used as a dict key to look up, printed, compared, or
   passed to a parameter the function only reads is built in a buffer on the
   stack (a long one still goes to the heap). Its txt has no counted buffer,
   so nothing counts it either. Reading: an argument of print / len /
   contains / starts_with / ends_with, d.get(k), d[k] (not d[k] = v), a side
   of == != < <= > >= in, a part of another interpolation, or a reads_only
   parameter. A variable k = "..." qualifies when every use of it reads it
   (not in a defer, not captured). */

typedef Vec(Expr *) ExprVec;
typedef Vec(Stmt *) StmtVec;

typedef struct {
    Local *l;        /* counting: uses of l, and how many of them read */
    int uses, reads;
    ExprVec targets; /* assignment targets: d[k] = v keeps k */
    StmtVec lets;    /* k = "..." */
    StmtVec defers;
    StmtVec fors;    /* for x in <iter>: reading a list of numbers */
    bool captured;
    ExprVec read;    /* uses of l found reading (for --explain: the first that doesn't) */
    Expr *keeps;     /* the first use of l that doesn't only read it */
} Stk;

static bool scalar_type(Type *t) { return t && (t->kind == TY_INT || t->kind == TY_FLOAT || t->kind == TY_BOOL); }
static bool num_list(Type *t) { return t && t->kind == TY_LIST && scalar_type(t->elem); }

/* What can live on the stack when it's only read: text being built (an
   interpolation, a + b, txt(x) of a non-text) and lists of numbers or bools
   being built ([a, b, c] that isn't constant: those are static data). */
static bool stack_candidate(Expr *e) {
    if (!e || !e->type) return false;
    switch (e->kind) {
    case EX_INTERP: return e->type->kind == TY_TXT;
    case EX_BINARY: return e->type->kind == TY_TXT && e->as.binary.op == TOK_PLUS;
    case EX_CALL:
        return e->type->kind == TY_TXT && e->as.call.kind == CALL_CONVERT && e->as.call.args.len == 1 &&
               e->as.call.args.items[0].value->type && e->as.call.args.items[0].value->type->kind != TY_TXT &&
               e->as.call.args.items[0].value->type->kind != TY_ERRVAL;
    case EX_LIST: return num_list(e->type) && e->as.list.items.len > 0 && !own_const_list(e);
    default: return false;
    }
}

static bool callee_reads(Expr *call, int i) {
    CallKind ck = call->as.call.kind;
    FnDecl *fn = call->as.call.fn;
    if ((ck != CALL_FN && ck != CALL_METHOD) || !fn || fn->is_extern || fn->is_generic || fn->is_script) return false;
    return i < fn->params.len && fn->params.items[i].local && fn->params.items[i].local->reads_only &&
           !fn->params.items[i].is_var;
}

static bool is_target(Stk *st, Expr *e) {
    for (int i = 0; i < st->targets.len; i++)
        if (st->targets.items[i] == e) return true;
    return false;
}

/* Does p only read its operand c (never keep it, never hand out a view)? */
static bool reads_child(Stk *st, Expr *p, Expr *c) {
    switch (p->kind) {
    case EX_CALL: {
        Builtin b = p->as.call.builtin;
        if (p->as.call.kind == CALL_BUILTIN) {
            if (b == BI_PRINT || b == BI_LEN) return true;
            if (b == BI_CONTAINS || b == BI_STARTS_WITH || b == BI_ENDS_WITH) return true;
            if (b == BI_GET) return p->as.call.args.len > 0 && c == p->as.call.args.items[0].value;
            if (b == BI_SUM) return num_list(c->type);
            return false;
        }
        for (int i = 0; i < p->as.call.args.len; i++)
            if (p->as.call.args.items[i].value == c) return callee_reads(p, i);
        return false;
    }
    case EX_BINARY:
        switch (p->as.binary.op) {
        case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: case TOK_IN: return true;
        case TOK_PLUS: /* text built on the stack copies its parts; a + b of lists copies the numbers */
            return (p->type && p->type->kind == TY_TXT && p->stack) || num_list(c->type);
        default: return false;
        }
    case EX_INDEX:
        if (is_target(st, p)) return false;
        if (c == p->as.index.index) return p->as.index.object->type && p->as.index.object->type->kind == TY_DICT;
        return c == p->as.index.object && num_list(c->type) && p->as.index.index->kind != EX_RANGE; /* xs[i]: a number */
    case EX_INTERP: return true;
    default: return false;
    }
}

typedef void (*ChildFn)(Stk *st, Expr *p, Expr *c);

static void each_child(Stk *st, Expr *p, ChildFn f) {
    switch (p->kind) {
    case EX_CALL: {
        Expr *r = p->as.call.receiver, *callee = p->as.call.callee;
        if (r) f(st, p, r);
        if (r && callee && callee->kind == EX_FIELD && callee->as.field.object == r) f(st, p, r); /* each_expr reaches it twice */
        for (int i = 0; i < p->as.call.args.len; i++) f(st, p, p->as.call.args.items[i].value);
        break;
    }
    case EX_BINARY:
        f(st, p, p->as.binary.left);
        f(st, p, p->as.binary.right);
        break;
    case EX_INDEX:
        f(st, p, p->as.index.object);
        f(st, p, p->as.index.index);
        break;
    case EX_INTERP:
        for (int i = 0; i < p->as.interp.parts.len; i++)
            if (p->as.interp.parts.items[i].expr) f(st, p, p->as.interp.parts.items[i].expr);
        break;
    default: break;
    }
}

static bool is_txt_type(Type *t) { return t && t->kind == TY_TXT; }

static void stk_collect(Stmt *s, void *ctx) {
    Stk *st = ctx;
    if (s->kind == ST_ASSIGN) {
        vec_push(&st->targets, s->as.assign.target);
        if (s->as.assign.declares && s->as.assign.op == TOK_EQ && stack_candidate(s->as.assign.value)) vec_push(&st->lets, s);
    } else if (s->kind == ST_DEFER) vec_push(&st->defers, s);
    else if (s->kind == ST_FOR && s->as.for_.iter && num_list(s->as.for_.iter->type)) vec_push(&st->fors, s);
    else if (s->kind == ST_LET && s->as.let.local && stack_candidate(s->as.let.init)) vec_push(&st->lets, s);
}

static void stk_none(Expr *e, void *ctx) { (void)e, (void)ctx; }

static void mark_tmp_child(Stk *st, Expr *p, Expr *c) {
    if (stack_candidate(c) && reads_child(st, p, c)) c->stack = true;
}

static void mark_tmp(Expr *e, void *ctx) { each_child(ctx, e, mark_tmp_child); }

static void count_child(Stk *st, Expr *p, Expr *c) {
    if (c && c->kind == EX_NAME && c->as.name.ref == REF_LOCAL && c->as.name.local == st->l && reads_child(st, p, c)) {
        st->reads++;
        vec_push(&st->read, c);
    }
}

static void count_uses(Expr *e, void *ctx) {
    Stk *st = ctx;
    if (e->kind == EX_NAME && e->as.name.ref == REF_LOCAL && e->as.name.local == st->l) {
        st->uses++;
        bool read = false;
        for (int i = 0; i < st->read.len && !read; i++) read = st->read.items[i] == e;
        if (!read && !st->keeps) st->keeps = e;
    }
    if (e->kind == EX_LAMBDA)
        for (int i = 0; i < e->as.lambda.captures.len; i++)
            if (e->as.lambda.captures.items[i] == st->l) st->captured = true;
    each_child(st, e, count_child);
}

/* Does every use of l (in body) only read it? */
static bool only_read(Stk *st, Local *l, Block *body, bool defers_ok, int decls, Expr *decl) {
    st->l = l;
    st->uses = st->reads = 0;
    st->captured = false;
    st->keeps = NULL;
    st->read.len = 0;
    if (decl) vec_push(&st->read, decl); /* x = ... names x to declare it */
    for (int i = 0; i < st->fors.len; i++) vec_push(&st->read, st->fors.items[i]->as.for_.iter);
    each_block(body, count_uses, st);
    for (int i = 0; i < st->fors.len; i++) { /* for x in l: reads a list of numbers */
        Expr *it = st->fors.items[i]->as.for_.iter;
        if (it->kind == EX_NAME && it->as.name.ref == REF_LOCAL && it->as.name.local == l) st->reads++;
    }
    bool ok = !st->captured && st->uses - decls == st->reads; /* x = "..." names x once to declare it */
    if (ok && !defers_ok) {
        st->uses = 0;
        for (int i = 0; i < st->defers.len; i++) each_block(&st->defers.items[i]->as.defer.body, count_uses, st);
        ok = st->uses == 0;
        if (!ok) l->why = WHY_IN_DEFER;
    } else if (!ok) {
        l->why = st->captured ? WHY_CAPTURED : st->keeps ? WHY_KEPT_USE : WHY_NONE;
        l->why_line = st->keeps ? st->keeps->line : 0;
    }
    st->l = NULL;
    return ok;
}

static void stk_free(Stk *st) {
    vec_free(&st->targets);
    vec_free(&st->lets);
    vec_free(&st->defers);
    vec_free(&st->fors);
    vec_free(&st->read);
}

static void stk_scan(Stk *st, Block *body) {
    stmt_hook = stk_collect;
    each_block(body, stk_none, st);
    stmt_hook = NULL;
}

/* own_module: txt parameters a function only reads (repeated until nothing
   changes, as passing one on to another reads_only parameter reads it). */
static void reads_only_params(FnList *all) {
    for (bool changed = true; changed;) {
        changed = false;
        for (int i = 0; i < all->len; i++) {
            FnDecl *fn = all->items[i];
            if (fn->is_extern || fn->is_generic || fn->is_script) continue;
            Stk st = {0};
            bool scanned = false;
            for (int k = 0; k < fn->params.len; k++) {
                Local *p = fn->params.items[k].local;
                if (!p || p->reads_only || p->sink || p->is_var || fn->params.items[k].is_var || !(is_txt_type(p->type) || num_list(p->type))) continue;
                if (!scanned) {
                    stk_scan(&st, &fn->body);
                    scanned = true;
                }
                if (only_read(&st, p, &fn->body, true, 0, NULL)) {
                    p->reads_only = true;
                    changed = true;
                }
            }
            stk_free(&st);
        }
    }
}

static void stack_text(FnDecl *fn) {
    Stk st = {0};
    stk_scan(&st, &fn->body);
    each_block(&fn->body, mark_tmp, &st);
    for (int i = 0; i < st.fors.len; i++) { /* for x in [a, b, c] */
        Expr *it = st.fors.items[i]->as.for_.iter;
        if (stack_candidate(it)) it->stack = true;
    }
    for (int i = 0; i < st.lets.len; i++) {
        Stmt *s = st.lets.items[i];
        bool decl = s->kind == ST_ASSIGN;
        Local *l = decl ? s->as.assign.declares : s->as.let.local;
        Expr *init = decl ? s->as.assign.value : s->as.let.init;
        if (l->is_var || l->type != init->type) continue;
        if (only_read(&st, l, &fn->body, false, decl ? 1 : 0, decl ? s->as.assign.target : NULL)) init->stack = true;
    }
    stk_free(&st);
}

/* Number the stack text of one function (not its lambdas, which have their
   own frames): native code gives each its own area. */
static void slot_expr(Expr *e, int *n);

static void slot_block(Block *b, int *n);

static void slot_kids(Expr *e, int *n) {
    switch (e->kind) {
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) slot_expr(e->as.interp.parts.items[i].expr, n);
        break;
    case EX_UNARY: slot_expr(e->as.unary.operand, n); break;
    case EX_BINARY:
        slot_expr(e->as.binary.left, n);
        slot_expr(e->as.binary.right, n);
        break;
    case EX_COND:
        slot_expr(e->as.cond.cond, n);
        slot_expr(e->as.cond.then, n);
        slot_expr(e->as.cond.els, n);
        break;
    case EX_CALL:
        slot_expr(e->as.call.callee, n);
        slot_expr(e->as.call.receiver, n);
        for (int i = 0; i < e->as.call.args.len; i++) slot_expr(e->as.call.args.items[i].value, n);
        break;
    case EX_FIELD:
    case EX_SAFE_FIELD: slot_expr(e->as.field.object, n); break;
    case EX_INDEX:
        slot_expr(e->as.index.object, n);
        slot_expr(e->as.index.index, n);
        break;
    case EX_RANGE:
        slot_expr(e->as.range.lo, n);
        slot_expr(e->as.range.hi, n);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) slot_expr(e->as.list.items.items[i], n);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            slot_expr(e->as.dict.keys.items[i], n);
            slot_expr(e->as.dict.values.items[i], n);
        }
        break;
    case EX_TRY: slot_expr(e->as.try_.operand, n); break;
    case EX_BOX: slot_expr(e->as.box.operand, n); break;
    case EX_COMP:
        if (e->as.comp.loop) slot_block(e->as.comp.loop, n);
        break;
    default: break; /* lambdas: their own function */
    }
}

static int (*slot_size)(Expr *e);

static void slot_expr(Expr *e, int *n) {
    if (!e) return;
    if (e->stack) {
        *n += (slot_size(e) + 7) & ~7;
        e->slot = *n;
    }
    slot_kids(e, n);
}

static void slot_stmt(Stmt *s, int *n) {
    switch (s->kind) {
    case ST_EXPR: slot_expr(s->as.expr.expr, n); break;
    case ST_LET: slot_expr(s->as.let.init, n); break;
    case ST_ASSIGN:
        slot_expr(s->as.assign.target, n);
        slot_expr(s->as.assign.value, n);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            slot_expr(s->as.if_.conds.items[i], n);
            slot_block(&s->as.if_.blocks.items[i], n);
        }
        if (s->as.if_.has_else) slot_block(&s->as.if_.else_block, n);
        break;
    case ST_WHILE:
        slot_expr(s->as.while_.cond, n);
        slot_block(&s->as.while_.body, n);
        break;
    case ST_FOR:
        slot_expr(s->as.for_.iter, n);
        slot_expr(s->as.for_.lo, n);
        slot_expr(s->as.for_.hi, n);
        slot_expr(s->as.for_.step, n);
        slot_block(&s->as.for_.body, n);
        break;
    case ST_RETURN: slot_expr(s->as.ret.value, n); break;
    case ST_MATCH:
        slot_expr(s->as.match.subject, n);
        for (int i = 0; i < s->as.match.arms.len; i++) slot_block(&s->as.match.arms.items[i].body, n);
        break;
    case ST_RAISE: slot_expr(s->as.raise.value, n); break;
    case ST_COMP_PUSH:
        slot_expr(s->as.push.key, n);
        slot_expr(s->as.push.value, n);
        break;
    case ST_UNPACK: slot_expr(s->as.unpack.value, n); break;
    case ST_DEFER: slot_block(&s->as.defer.body, n); break;
    case ST_ARENA: slot_block(&s->as.arena.body, n); break;
    case ST_UNSAFE: slot_block(&s->as.unsafe.body, n); break;
    default: break;
    }
    if (s->except) slot_block(&s->except->body, n);
}

static void slot_block(Block *b, int *n) {
    for (int i = 0; i < b->len; i++) slot_stmt(b->items[i], n);
}

int own_stack_layout(FnDecl *fn, int (*size)(Expr *e)) {
    int n = 0;
    slot_size = size;
    slot_block(&fn->body, &n);
    return n;
}

/* ---- for the checker: a match with var names ----
   The first expression in b that uses variable l (or self, when self is
   set), or NULL. While a case's var names point into the subject, nothing
   else may reach it. */
typedef struct {
    Local *l;
    bool self;
    Expr *found;
} Mention;

static void mention_expr(Expr *e, void *ctx) {
    Mention *m = ctx;
    if (m->found || (e->kind != EX_NAME && e->kind != EX_CALL)) return;
    if (e->kind == EX_NAME) {
        if (m->l && e->as.name.ref == REF_LOCAL && e->as.name.local == m->l) m->found = e;
        if (m->self && (e->as.name.ref == REF_SELF || e->as.name.ref == REF_FIELD)) m->found = e;
    } else if (m->self && e->as.call.kind == CALL_METHOD && !e->as.call.receiver) {
        m->found = e; /* a method of self, called on self */
    }
}

Expr *own_mentions(Block *b, Local *l, bool self) {
    Mention m = {l, self, NULL};
    each_block(b, mention_expr, &m);
    return m.found;
}
