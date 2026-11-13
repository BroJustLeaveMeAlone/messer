/* ast_dump: print the syntax tree as indented S-expressions. */

#include "ast.h"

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
    }
}

static void dump_expr(const Expr *e, FILE *out);

static void dump_expr(const Expr *e, FILE *out) {
    if (!e) {
        fputs("_", out);
        return;
    }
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
        fprintf(out, "(%s ", token_kind_name(e->as.binary.op));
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
    case EX_LIST:
        fputs("(list", out);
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

void ast_dump(const Module *m, FILE *out) {
    for (int i = 0; i < m->consts.len; i++) {
        const ConstDecl *c = m->consts.items[i];
        fprintf(out, "(const %s ", c->name);
        dump_type(c->ann, out);
        fputc(' ', out);
        dump_expr(c->value, out);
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
