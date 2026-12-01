/* ast_dump: print the syntax tree as indented S-expressions.
   clone_*: deep copies of unchecked trees (generic functions are copied once
   per specialization, and each copy is checked on its own). */

#include "ast.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Deep copies                                                         */
/* ------------------------------------------------------------------ */

/* Give a copied Vec its own array. */
#define CLONE_VEC(a, v)                                                              \
    do {                                                                             \
        if ((v).len) {                                                               \
            size_t bytes_ = sizeof *(v).items * (size_t)(v).len;                     \
            void *copy_ = arena_alloc((a), bytes_);                                  \
            memcpy(copy_, (v).items, bytes_);                                        \
            *(void **)&(v).items = copy_;                                            \
            (v).cap = (v).len;                                                       \
        } else {                                                                     \
            (v).items = NULL;                                                        \
            (v).cap = 0;                                                             \
        }                                                                            \
    } while (0)

/* Arena memory can't be realloc'd: give vecs that the checker grows a heap array. */
#define HEAP_VEC(v)                                                                  \
    do {                                                                             \
        if ((v).len) {                                                               \
            void *copy_ = xmalloc(sizeof *(v).items * (size_t)(v).len);              \
            memcpy(copy_, (v).items, sizeof *(v).items * (size_t)(v).len);           \
            *(void **)&(v).items = copy_;                                            \
            (v).cap = (v).len;                                                       \
        } else {                                                                     \
            (v).items = NULL;                                                        \
            (v).cap = 0;                                                             \
        }                                                                            \
    } while (0)

TypeExpr *clone_type(Arena *a, const TypeExpr *t) {
    if (!t) return NULL;
    TypeExpr *c = arena_new(a, TypeExpr);
    *c = *t;
    CLONE_VEC(a, c->args);
    for (int i = 0; i < c->args.len; i++) c->args.items[i] = clone_type(a, c->args.items[i]);
    c->inner = clone_type(a, t->inner);
    return c;
}

static Expr *clone_expr(Arena *a, const Expr *e);
static Stmt *clone_stmt(Arena *a, const Stmt *s);

static void clone_list(Arena *a, ExprList *l) {
    CLONE_VEC(a, *l);
    for (int i = 0; i < l->len; i++) l->items[i] = clone_expr(a, l->items[i]);
}

static Expr *clone_expr(Arena *a, const Expr *e) {
    if (!e) return NULL;
    Expr *c = arena_new(a, Expr);
    *c = *e;
    c->type = NULL;
    switch (e->kind) {
    case EX_INTERP:
        CLONE_VEC(a, c->as.interp.parts);
        for (int i = 0; i < c->as.interp.parts.len; i++)
            c->as.interp.parts.items[i].expr = clone_expr(a, c->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: c->as.unary.operand = clone_expr(a, e->as.unary.operand); break;
    case EX_BINARY:
        c->as.binary.left = clone_expr(a, e->as.binary.left);
        c->as.binary.right = clone_expr(a, e->as.binary.right);
        break;
    case EX_COND:
        c->as.cond.cond = clone_expr(a, e->as.cond.cond);
        c->as.cond.then = clone_expr(a, e->as.cond.then);
        c->as.cond.els = clone_expr(a, e->as.cond.els);
        break;
    case EX_CALL:
        c->as.call.callee = clone_expr(a, e->as.call.callee);
        HEAP_VEC(c->as.call.args); /* the checker grows it (keyword arguments, defaults) */
        for (int i = 0; i < c->as.call.args.len; i++)
            c->as.call.args.items[i].value = clone_expr(a, c->as.call.args.items[i].value);
        break;
    case EX_FIELD:
    case EX_SAFE_FIELD: c->as.field.object = clone_expr(a, e->as.field.object); break;
    case EX_INDEX:
        c->as.index.object = clone_expr(a, e->as.index.object);
        c->as.index.index = clone_expr(a, e->as.index.index);
        break;
    case EX_RANGE:
        c->as.range.lo = clone_expr(a, e->as.range.lo);
        c->as.range.hi = clone_expr(a, e->as.range.hi);
        break;
    case EX_TUPLE:
    case EX_LIST: clone_list(a, &c->as.list.items); break;
    case EX_LAMBDA:
        CLONE_VEC(a, c->as.lambda.params);
        for (int i = 0; i < c->as.lambda.params.len; i++) {
            c->as.lambda.params.items[i].type_expr = clone_type(a, c->as.lambda.params.items[i].type_expr);
            c->as.lambda.params.items[i].local = NULL;
        }
        c->as.lambda.body = clone_expr(a, e->as.lambda.body);
        c->as.lambda.fn = NULL;
        memset(&c->as.lambda.captures, 0, sizeof c->as.lambda.captures);
        break;
    case EX_DICT:
        clone_list(a, &c->as.dict.keys);
        clone_list(a, &c->as.dict.values);
        break;
    case EX_TRY: c->as.try_.operand = clone_expr(a, e->as.try_.operand); break;
    case EX_SPAWN: c->as.spawn.call = clone_expr(a, e->as.spawn.call); break;
    case EX_BOX: c->as.box.operand = clone_expr(a, e->as.box.operand); break;
    case EX_COMP:
        c->as.comp.key = clone_expr(a, e->as.comp.key);
        c->as.comp.elem = clone_expr(a, e->as.comp.elem);
        CLONE_VEC(a, c->as.comp.clauses);
        for (int i = 0; i < c->as.comp.clauses.len; i++)
            c->as.comp.clauses.items[i].expr = clone_expr(a, c->as.comp.clauses.items[i].expr);
        if (e->as.comp.match) c->as.comp.match = clone_stmt(a, e->as.comp.match);
        if (e->as.comp.except) {
            c->as.comp.except = arena_new(a, ExceptClause);
            *c->as.comp.except = *e->as.comp.except;
            c->as.comp.except->local = NULL;
            c->as.comp.except->value = NULL;
            c->as.comp.except->body = clone_block(a, &e->as.comp.except->body);
        }
        c->as.comp.loop = NULL;
        c->as.comp.result = NULL;
        break;
    default: break;
    }
    return c;
}

static Stmt *clone_stmt(Arena *a, const Stmt *s) {
    Stmt *c = arena_new(a, Stmt);
    *c = *s;
    if (s->except) {
        c->except = arena_new(a, ExceptClause);
        *c->except = *s->except;
        c->except->local = NULL;
        c->except->value = NULL;
        c->except->body = clone_block(a, &s->except->body);
    }
    switch (s->kind) {
    case ST_EXPR: c->as.expr.expr = clone_expr(a, s->as.expr.expr); break;
    case ST_LET:
        c->as.let.ann = clone_type(a, s->as.let.ann);
        c->as.let.init = clone_expr(a, s->as.let.init);
        c->as.let.local = NULL;
        break;
    case ST_ASSIGN:
        c->as.assign.target = clone_expr(a, s->as.assign.target);
        c->as.assign.value = clone_expr(a, s->as.assign.value);
        c->as.assign.declares = NULL;
        break;
    case ST_IF:
        clone_list(a, &c->as.if_.conds);
        CLONE_VEC(a, c->as.if_.blocks);
        for (int i = 0; i < c->as.if_.blocks.len; i++)
            c->as.if_.blocks.items[i] = clone_block(a, &s->as.if_.blocks.items[i]);
        c->as.if_.else_block = clone_block(a, &s->as.if_.else_block);
        c->as.if_.narrowed.items = NULL;
        c->as.if_.narrowed.len = c->as.if_.narrowed.cap = 0;
        break;
    case ST_WHILE:
        c->as.while_.cond = clone_expr(a, s->as.while_.cond);
        c->as.while_.body = clone_block(a, &s->as.while_.body);
        break;
    case ST_FOR:
        CLONE_VEC(a, c->as.for_.vars);
        c->as.for_.iter = clone_expr(a, s->as.for_.iter);
        c->as.for_.body = clone_block(a, &s->as.for_.body);
        break;
    case ST_RETURN: c->as.ret.value = clone_expr(a, s->as.ret.value); break;
    case ST_RAISE: c->as.raise.value = clone_expr(a, s->as.raise.value); break;
    case ST_DEFER: c->as.defer.body = clone_block(a, &s->as.defer.body); break;
    case ST_ARENA: c->as.arena.body = clone_block(a, &s->as.arena.body); break;
    case ST_UNSAFE: c->as.unsafe.body = clone_block(a, &s->as.unsafe.body); break;
    case ST_UNPACK:
        c->as.unpack.value = clone_expr(a, s->as.unpack.value);
        clone_list(a, &c->as.unpack.targets);
        HEAP_VEC(c->as.unpack.cols);
        c->as.unpack.locals = NULL;
        c->as.unpack.declares = NULL;
        break;
    case ST_MATCH:
        c->as.match.subject = clone_expr(a, s->as.match.subject);
        CLONE_VEC(a, c->as.match.arms);
        for (int i = 0; i < c->as.match.arms.len; i++) {
            MatchArm *arm = &c->as.match.arms.items[i];
            CLONE_VEC(a, arm->patterns);
            for (int k = 0; k < arm->patterns.len; k++) {
                Pattern *p = &arm->patterns.items[k];
                p->literal = clone_expr(a, p->literal);
                p->bind_locals.items = NULL;
                p->bind_locals.len = p->bind_locals.cap = 0;
            }
            arm->body = clone_block(a, &s->as.match.arms.items[i].body);
        }
        break;
    default: break;
    }
    return c;
}

Block clone_block(Arena *a, const Block *b) {
    Block c = *b;
    HEAP_VEC(c);
    for (int i = 0; i < c.len; i++) c.items[i] = clone_stmt(a, b->items[i]);
    return c;
}

Expr *clone_expression(Arena *a, const Expr *e) { return clone_expr(a, e); }

static void indent(FILE *out, int depth) {
    for (int i = 0; i < depth; i++) fputs("  ", out);
}

static void dump_bytes(FILE *out, const char *s, int n) {
    fputc('"', out);
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\n') fputs("\\n", out);
        else if (c == '\t') fputs("\\t", out);
        else if (c == '"') fputs("\\\"", out);
        else if (c == '\\') fputs("\\\\", out);
        else if ((unsigned char)c < 0x20) fprintf(out, "\\x%02x", (unsigned char)c);
        else fputc(c, out);
    }
    fputc('"', out);
}

static void dump_type(const TypeExpr *t, FILE *out) {
    if (!t) {
        fputs("_", out);
        return;
    }
    switch (t->kind) {
    case TE_NAME:
        fputs(t->name, out);
        if (t->args.len) {
            fputc('[', out);
            for (int i = 0; i < t->args.len; i++) {
                if (i) fputs(", ", out);
                dump_type(t->args.items[i], out);
            }
            fputc(']', out);
        }
        break;
    case TE_OPTIONAL: dump_type(t->inner, out); fputc('?', out); break;
    case TE_RESULT: if (t->inner) dump_type(t->inner, out); fputc('!', out); break;
    case TE_REF: fputc('&', out); dump_type(t->inner, out); break;
    case TE_FN:
        fputs("fn(", out);
        for (int i = 0; i < t->args.len; i++) {
            if (i) fputs(", ", out);
            dump_type(t->args.items[i], out);
        }
        fputc(')', out);
        if (t->inner) {
            fputs(" -> ", out);
            dump_type(t->inner, out);
        }
        break;
    case TE_TUPLE:
        fputc('(', out);
        for (int i = 0; i < t->args.len; i++) {
            if (i) fputs(", ", out);
            dump_type(t->args.items[i], out);
        }
        fputc(')', out);
        break;
    }
}

static void dump_expr(const Expr *e, FILE *out);
static void dump_expr_kind(const Expr *e, FILE *out);
static bool dump_types; /* ast_dump_typed */

static void dump_expr(const Expr *e, FILE *out) {
    if (!e) {
        fputs("_", out);
        return;
    }
    dump_expr_kind(e, out);
    if (dump_types && e->type) fprintf(out, ":%s", e->type->name);
}

static void dump_expr_kind(const Expr *e, FILE *out) {
    switch (e->kind) {
    case EX_INT: fprintf(out, "%llu", (unsigned long long)e->as.int_lit.value); break;
    case EX_FLOAT: fprintf(out, "%g", e->as.float_lit.value); break;
    case EX_BOOL: fputs(e->as.bool_lit ? "true" : "false", out); break;
    case EX_NONE: fputs("none", out); break;
    case EX_STRING: dump_bytes(out, e->as.str.bytes, e->as.str.len); break;
    case EX_INTERP:
        fputs("(interp", out);
        for (int i = 0; i < e->as.interp.parts.len; i++) {
            const InterpPart *p = &e->as.interp.parts.items[i];
            fputc(' ', out);
            if (p->expr) {
                fputc('{', out);
                dump_expr(p->expr, out);
                if (p->spec) fprintf(out, ":%s", p->spec);
                fputc('}', out);
            } else {
                dump_bytes(out, p->text, p->len);
            }
        }
        fputc(')', out);
        break;
    case EX_NAME: fputs(e->as.name.name, out); break;
    case EX_UNARY:
        fprintf(out, "(%s ", token_kind_name(e->as.unary.op));
        dump_expr(e->as.unary.operand, out);
        fputc(')', out);
        break;
    case EX_BINARY:
        fprintf(out, "(%s%s ", token_kind_name(e->as.binary.op), e->as.binary.wrap ? "_WRAP" : "");
        dump_expr(e->as.binary.left, out);
        fputc(' ', out);
        dump_expr(e->as.binary.right, out);
        fputc(')', out);
        break;
    case EX_COND:
        fputs("(if ", out);
        dump_expr(e->as.cond.cond, out);
        fputc(' ', out);
        dump_expr(e->as.cond.then, out);
        fputc(' ', out);
        dump_expr(e->as.cond.els, out);
        fputc(')', out);
        break;
    case EX_CALL:
        fputs("(call ", out);
        dump_expr(e->as.call.callee, out);
        for (int i = 0; i < e->as.call.args.len; i++) {
            const Arg *a = &e->as.call.args.items[i];
            fputc(' ', out);
            if (a->name) fprintf(out, "%s=", a->name);
            dump_expr(a->value, out);
        }
        fputc(')', out);
        break;
    case EX_FIELD:
    case EX_SAFE_FIELD:
        fputs(e->kind == EX_FIELD ? "(. " : "(?. ", out);
        dump_expr(e->as.field.object, out);
        fprintf(out, " %s)", e->as.field.name);
        break;
    case EX_INDEX:
        fputs("(index ", out);
        dump_expr(e->as.index.object, out);
        fputc(' ', out);
        dump_expr(e->as.index.index, out);
        fputc(')', out);
        break;
    case EX_RANGE:
        fputs(e->as.range.inclusive ? "(..= " : "(.. ", out);
        dump_expr(e->as.range.lo, out);
        fputc(' ', out);
        dump_expr(e->as.range.hi, out);
        fputc(')', out);
        break;
    case EX_TUPLE:
    case EX_LIST:
        fputs(e->kind == EX_LIST ? "(list" : "(tuple", out);
        for (int i = 0; i < e->as.list.items.len; i++) {
            fputc(' ', out);
            dump_expr(e->as.list.items.items[i], out);
        }
        fputc(')', out);
        break;
    case EX_DICT:
        fputs("(dict", out);
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            fputc(' ', out);
            dump_expr(e->as.dict.keys.items[i], out);
            fputc(':', out);
            dump_expr(e->as.dict.values.items[i], out);
        }
        fputc(')', out);
        break;
    case EX_COMP:
        if (e->as.comp.match) {
            fputs("(match-value)", out);
            break;
        }
        fputs(e->as.comp.is_value ? "(except " : e->as.comp.is_dict ? "(dict-comp " : "(list-comp ", out);
        if (e->as.comp.key) {
            dump_expr(e->as.comp.key, out);
            fputc(':', out);
        }
        dump_expr(e->as.comp.elem, out);
        for (int i = 0; i < e->as.comp.clauses.len; i++) {
            const CompClause *cl = &e->as.comp.clauses.items[i];
            if (cl->is_if) fputs(" if ", out);
            else fprintf(out, " for %s in ", cl->var);
            dump_expr(cl->expr, out);
        }
        fputc(')', out);
        break;
    case EX_LAMBDA:
        fputs("(lambda (", out);
        for (int i = 0; i < e->as.lambda.params.len; i++) fprintf(out, "%s%s", i ? " " : "", e->as.lambda.params.items[i].name);
        fputs(") ", out);
        dump_expr(e->as.lambda.body, out);
        fputc(')', out);
        break;
    case EX_BOX:
        fputs("(box ", out);
        dump_expr(e->as.box.operand, out);
        fputc(')', out);
        break;
    case EX_TRY:
        fputs("(try ", out);
        dump_expr(e->as.try_.operand, out);
        fputc(')', out);
        break;
    case EX_SPAWN:
        fputs("(spawn ", out);
        dump_expr(e->as.spawn.call, out);
        fputc(')', out);
        break;
    }
}

static void dump_block(const Block *b, FILE *out, int depth);

static void dump_stmt(const Stmt *s, FILE *out, int depth) {
    indent(out, depth);
    switch (s->kind) {
    case ST_EXPR:
        dump_expr(s->as.expr.expr, out);
        fputc('\n', out);
        break;
    case ST_LET:
        fprintf(out, "(%s %s ", s->as.let.is_var ? "var" : "let", s->as.let.name);
        dump_type(s->as.let.ann, out);
        fputc(' ', out);
        dump_expr(s->as.let.init, out);
        fputs(")\n", out);
        break;
    case ST_ASSIGN:
        fprintf(out, "(%s ", s->as.assign.op == TOK_EQ ? "=" : token_kind_name(s->as.assign.op));
        dump_expr(s->as.assign.target, out);
        fputc(' ', out);
        dump_expr(s->as.assign.value, out);
        fputs(")\n", out);
        break;
    case ST_IF:
        fputs("(if\n", out);
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            indent(out, depth + 1);
            dump_expr(s->as.if_.conds.items[i], out);
            fputc('\n', out);
            dump_block(&s->as.if_.blocks.items[i], out, depth + 2);
        }
        if (s->as.if_.has_else) {
            indent(out, depth + 1);
            fputs("else\n", out);
            dump_block(&s->as.if_.else_block, out, depth + 2);
        }
        indent(out, depth);
        fputs(")\n", out);
        break;
    case ST_WHILE:
        fputs("(while ", out);
        dump_expr(s->as.while_.cond, out);
        fputc('\n', out);
        dump_block(&s->as.while_.body, out, depth + 1);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case ST_FOR:
        fprintf(out, "(for %s ", s->as.for_.var);
        dump_expr(s->as.for_.iter, out);
        fputc('\n', out);
        dump_block(&s->as.for_.body, out, depth + 1);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case ST_BREAK: fputs("(break)\n", out); break;
    case ST_CONTINUE: fputs("(continue)\n", out); break;
    case ST_PASS: fputs("(pass)\n", out); break;
    case ST_RETURN:
        fputs("(return ", out);
        dump_expr(s->as.ret.value, out);
        fputs(")\n", out);
        break;
    case ST_COMP_PUSH:
        fputs("(push)\n", out);
        break;
    case ST_ARENA:
        fputs("(arena\n", out);
        dump_block(&s->as.arena.body, out, depth + 1);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case ST_UNSAFE:
        fputs("(unsafe\n", out);
        dump_block(&s->as.unsafe.body, out, depth + 1);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case ST_DEFER:
        fputs("(defer\n", out);
        dump_block(&s->as.defer.body, out, depth + 1);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case ST_UNPACK:
        fputs(s->as.unpack.is_var ? "(unpack var" : "(unpack", out);
        for (int i = 0; i < s->as.unpack.names.len; i++) fprintf(out, " %s", s->as.unpack.names.items[i]);
        fputc(' ', out);
        dump_expr(s->as.unpack.value, out);
        fputs(")\n", out);
        break;
    case ST_RAISE:
        fputs("(raise ", out);
        dump_expr(s->as.raise.value, out);
        fputs(")\n", out);
        break;
    case ST_MATCH:
        fputs("(match ", out);
        dump_expr(s->as.match.subject, out);
        fputc('\n', out);
        for (int i = 0; i < s->as.match.arms.len; i++) {
            const MatchArm *arm = &s->as.match.arms.items[i];
            indent(out, depth + 1);
            for (int k = 0; k < arm->patterns.len; k++) {
                const Pattern *p = &arm->patterns.items[k];
                if (k) fputs(" | ", out);
                if (p->kind == PAT_WILD) fputc('_', out);
                else if (p->kind == PAT_LITERAL) dump_expr(p->literal, out);
                else {
                    if (p->qualifier) fprintf(out, "%s.", p->qualifier);
                    fputs(p->variant, out);
                    if (p->has_parens) {
                        fputc('(', out);
                        for (int b = 0; b < p->binds.len; b++) fprintf(out, "%s%s", b ? ", " : "", p->binds.items[b]);
                        fputc(')', out);
                    }
                }
            }
            fputs(":\n", out);
            dump_block(&arm->body, out, depth + 2);
        }
        indent(out, depth);
        fputs(")\n", out);
        break;
    }
}

static void dump_block(const Block *b, FILE *out, int depth) {
    for (int i = 0; i < b->len; i++) dump_stmt(b->items[i], out, depth);
}

static void dump_fn(const FnDecl *fn, FILE *out, int depth) {
    indent(out, depth);
    fprintf(out, "(fn %s (", fn->name);
    for (int i = 0; i < fn->params.len; i++) {
        const Param *p = &fn->params.items[i];
        if (i) fputc(' ', out);
        fprintf(out, "%s%s:", p->is_var ? "var " : "", p->name);
        dump_type(p->type_expr, out);
    }
    fputs(") -> ", out);
    dump_type(fn->ret_expr, out);
    fputc('\n', out);
    dump_block(&fn->body, out, depth + 1);
    indent(out, depth);
    fputs(")\n", out);
}

void ast_dump_typed(const Module *m, FILE *out) {
    dump_types = true;
    ast_dump(m, out);
    dump_types = false;
}

void ast_dump(const Module *m, FILE *out) {
    for (int i = 0; i < m->consts.len; i++) {
        const ConstDecl *c = m->consts.items[i];
        fprintf(out, "(const %s ", c->name);
        dump_type(c->ann, out);
        fputc(' ', out);
        dump_expr(c->value, out);
        if (dump_types && c->folded) { /* the value computed at compile time */
            fputs(" = ", out);
            dump_expr(c->folded, out);
        }
        fputs(")\n", out);
    }
    for (int i = 0; i < m->enums.len; i++) {
        const EnumDecl *e = m->enums.items[i];
        fprintf(out, "(enum %s\n", e->name);
        for (int j = 0; j < e->variants.len; j++) {
            const Variant *v = &e->variants.items[j];
            fprintf(out, "  (%s", v->name);
            for (int k = 0; k < v->fields.len; k++) {
                fprintf(out, " %s:", v->fields.items[k].name);
                dump_type(v->fields.items[k].type_expr, out);
            }
            fputs(")\n", out);
        }
        fputs(")\n", out);
    }
    for (int i = 0; i < m->structs.len; i++) {
        const StructDecl *s = m->structs.items[i];
        fprintf(out, "(struct %s\n", s->name);
        for (int j = 0; j < s->fields.len; j++) {
            const Field *f = &s->fields.items[j];
            fprintf(out, "  (field %s ", f->name);
            dump_type(f->type_expr, out);
            fputc(' ', out);
            dump_expr(f->default_value, out);
            fputs(")\n", out);
        }
        for (int j = 0; j < s->methods.len; j++) dump_fn(s->methods.items[j], out, 1);
        fputs(")\n", out);
    }
    for (int i = 0; i < m->fns.len; i++) dump_fn(m->fns.items[i], out, 0);
    if (m->main && m->main->is_script) {
        fputs("(script\n", out);
        dump_block(&m->main->body, out, 1);
        fputs(")\n", out);
    }
}
