#ifndef MESSER_OWN_H
#define MESSER_OWN_H

/*
 * The ownership pass: decisions about reference counting that both
 * backends share. It runs on one function (or lambda) at a time, after the
 * checker, and only sets flags in the tree; running it twice is harmless.
 *
 *  - Borrowed locals: `x = place` (x immutable, place a part of another
 *    variable: y, y.f, y[i], y.f[i].g ...) reads the value in place, with no
 *    reference of its own, when nothing writes y from the declaration to x's
 *    last use, and nothing may move y there. Local.borrowed.
 *  - Loops without a snapshot: `for x in place` loops over the value in
 *    place when the body never writes the variable it belongs to.
 *    Stmt.for_.borrow_iter.
 *  - Kept parameters (own_module): a parameter whose last use stores or
 *    returns it is passed owned (Local.sink), so a caller's temporary or last
 *    use moves straight in and the function moves it on; plain functions only
 *    (not methods, lambdas, or functions used as values).
 *  - Take and put back: var x = d[k] (or xs[i], p.f, d.get(k) ?? []) whose
 *    value goes back with d[k] = x before anything else touches d takes the
 *    value out, so changing x doesn't copy it. Local.take.
 *  - Moves: each variable's last use (Local.last_use and the fields around
 *    it), so storing a variable's value at its last use takes it over.
 */

#include "ast.h"

/* Once per program, before any own_fn: which parameters functions keep. */
void own_module(Module *m);

void own_fn(FnDecl *fn);

/* Why storing local l, read by e, can't move it (NULL: it can). */
const char *own_no_move(Local *l, Expr *e);

/* How many times e reads local l (a lambda capturing it counts twice). */
int own_count_uses(Local *l, Expr *e);

/* [1, 2, 3]: a list literal made only of constants of its element type
   (int, float, bool, txt), built once as static data. */
bool own_const_list(Expr *e);
/* One of its items: the value of an int / bool (iv) or float (fv). */
bool own_const_item(Expr *x, Type *t, int64_t *iv, double *fv);
/* Lays out the function's stack text and lists (lambdas excluded): each
   gets size(e) bytes (rounded to 8), Expr.slot = the end of its area in bytes
   from the areas' base; returns the bytes needed. */
int own_stack_layout(FnDecl *fn, int (*size)(Expr *e));
/* Bytes of a stack text area: longer text goes to the heap. */
#define OWN_STACK_TXT 120
/* The count a static list starts with: it never comes down to 1. */
#define OWN_STATIC_RC "4611686018427387904"

/* The first use of l (or of self, when self is set) in b, or NULL. */
Expr *own_mentions(Block *b, Local *l, bool self);

#endif
