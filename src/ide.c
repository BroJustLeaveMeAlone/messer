/*
 * messer ide <file> [--stdin]: what an editor needs to know about each name
 * in a file, as JSON on stdout (errors go to stderr as usual).
 *
 * After the checker has run, the syntax tree knows every name's meaning:
 * which local, parameter, field, function or type it is, and its type. This
 * walks the tree of the main file and prints one entry per name:
 *   {"l":3,"c":5,"n":4,"k":"variable","name":"name","t":"txt",
 *    "sig":"...","doc":"...","df":"path","dl":1,"dc":1,"decl":true}
 * l/c: 1-based position, n: length, k: kind, t: type, sig: a function's
 * signature, doc: its documentation, df/dl/dc: where it is defined.
 * The editor keeps the first entry for a position (checker rewrites can
 * revisit the same name).
 *
 * Documentation is the run of `#` comment lines right above a declaration,
 * a `#` comment at the end of its line, or a """docstring""" as the first
 * statement of a function's body.
 */

#include <string.h>

#include "ide.h"

static Arena *ide_arena;

typedef struct {
    StrBuf out;
    bool first;
    ModuleInfo *cur; /* the module whose code is being walked */
    FnDecl *fn;      /* the function being walked */
} Ide;

static void js(StrBuf *b, const char *s) {
    sb_puts(b, "\"");
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') sb_printf(b, "\\%c", ch);
        else if (ch == '\n') sb_puts(b, "\\n");
        else if (ch == '\r') continue;
        else if (ch == '\t') sb_puts(b, "\\t");
        else if (ch < 32) sb_printf(b, "\\u%04x", ch);
        else sb_printf(b, "%c", ch);
    }
    sb_puts(b, "\"");
}

/* The text of line `line` (1-based) of a source: start and length. */
static const char *line_at(const Source *src, int line, int *len) {
    const char *p = src->text, *end = src->text + src->len;
    if (end - p >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3; /* a byte-order mark: the lexer skips it too */
    for (int l = 1; l < line && p < end; p++)
        if (*p == '\n') l++;
    const char *e = p;
    while (e < end && *e != '\n') e++;
    *len = (int)(e - p);
    if (*len > 0 && p[*len - 1] == '\r') (*len)--;
    return p;
}

/* Length of the name written at line/col (identifier characters). */
static int name_len(const Source *src, int line, int col) {
    int len;
    const char *t = line_at(src, line, &len);
    int i = col - 1, n = 0;
    while (i + n < len && (t[i + n] == '_' || (t[i + n] >= 'a' && t[i + n] <= 'z') || (t[i + n] >= 'A' && t[i + n] <= 'Z') ||
                           (t[i + n] >= '0' && t[i + n] <= '9') || (unsigned char)t[i + n] >= 0x80))
        n++;
    return n;
}

/* `# ...` at the end of a line (outside strings), or NULL */
static void trailing_comment(StrBuf *doc, const char *t, int len) {
    bool in = false;
    for (int i = 0; i < len; i++) {
        if (t[i] == '"' && (i == 0 || t[i - 1] != '\\')) in = !in;
        if (!in && t[i] == '#') {
            int k = i + 1;
            while (k < len && t[k] == ' ') k++;
            if (doc->len) sb_puts(doc, "\n");
            sb_printf(doc, "%.*s", len - k, t + k);
            return;
        }
    }
}

/* The comments above line `line` and at its end. */
static const char *doc_at(const Source *src, int line, Arena *a) {
    if (!src) return NULL;
    StrBuf doc = {0};
    int first = line;
    for (int l = line - 1; l >= 1; l--) {
        int len;
        const char *t = line_at(src, l, &len);
        int i = 0;
        while (i < len && (t[i] == ' ' || t[i] == '\t')) i++;
        if (i >= len || t[i] != '#') break;
        first = l;
    }
    for (int l = first; l < line; l++) {
        int len;
        const char *t = line_at(src, l, &len);
        int i = 0;
        while (i < len && (t[i] == ' ' || t[i] == '\t')) i++;
        i++; /* # */
        if (i < len && t[i] == ' ') i++;
        if (doc.len) sb_puts(&doc, "\n");
        sb_printf(&doc, "%.*s", len - i, t + i);
    }
    int len;
    const char *t = line_at(src, line, &len);
    trailing_comment(&doc, t, len);
    if (!doc.len) return NULL;
    const char *r = arena_strndup(a, sb_cstr(&doc), (size_t)doc.len);
    sb_free(&doc);
    return r;
}

static const char *tname(const Type *t) { return t && t->name && t->kind != TY_VOID ? t->name : NULL; }

/* A docstring with the indentation of its later lines taken off (as
   Python's inspect.cleandoc does). */
static const char *cleandoc(const char *s) {
    if (!s || !strchr(s, '\n')) return s;
    int min = 1 << 30;
    for (const char *p = strchr(s, '\n'); p; p = strchr(p + 1, '\n')) {
        int n = 0;
        while (p[1 + n] == ' ' || p[1 + n] == '\t') n++;
        if (p[1 + n] && p[1 + n] != '\n' && n < min) min = n;
    }
    if (min == 1 << 30) min = 0;
    StrBuf b = {0};
    for (const char *p = s; *p; p++) {
        sb_printf(&b, "%c", *p);
        if (*p == '\n')
            for (int k = 0; k < min && (p[1] == ' ' || p[1] == '\t'); k++) p++;
    }
    const char *r = arena_strndup(ide_arena, sb_cstr(&b), (size_t)b.len);
    sb_free(&b);
    return r;
}

static const char *struct_doc(StructDecl *s) {
    const char *d = doc_at(s->mod ? s->mod->src : NULL, s->line, ide_arena);
    if (s->doc) return d ? arena_printf(ide_arena, "%s\n\n%s", cleandoc(s->doc), d) : cleandoc(s->doc);
    return d;
}

static void emit(Ide *I, int line, int col, const char *kind, const char *name, const char *type, const char *sig,
                 const char *doc, const ModuleInfo *dm, int dl, int dc, bool decl) {
    if (!I->cur || !I->cur->is_root || line <= 0 || col <= 0 || !name) return;
    if (name[0] == '_' && name[1] == '_') return; /* the checker's hidden variables */
    int n = name_len(I->cur->src, line, col);
    if (n <= 0) return;
    StrBuf *b = &I->out;
    sb_puts(b, I->first ? "\n" : ",\n");
    I->first = false;
    sb_printf(b, "{\"l\":%d,\"c\":%d,\"n\":%d,\"k\":", line, col, n);
    js(b, kind);
    sb_puts(b, ",\"name\":");
    js(b, name);
    if (type) {
        sb_puts(b, ",\"t\":");
        js(b, type);
    }
    if (sig) {
        sb_puts(b, ",\"sig\":");
        js(b, sig);
    }
    if (doc) {
        sb_puts(b, ",\"doc\":");
        js(b, doc);
    }
    if (dm && dl > 0) {
        sb_puts(b, ",\"df\":");
        js(b, dm->src->path);
        sb_printf(b, ",\"dl\":%d,\"dc\":%d", dl, dc);
    }
    if (decl) sb_puts(b, ",\"decl\":true");
    sb_puts(b, "}");
}

/* fn name(a: int, b) -> txt */
static const char *signature(FnDecl *f, Arena *a) {
    StrBuf b = {0};
    sb_printf(&b, "fn %s%s%s(", f->owner ? f->owner->name : "", f->owner ? "." : "", f->name);
    for (int i = 0; i < f->params.len; i++) {
        Param *p = &f->params.items[i];
        const char *t = p->local && p->local->type ? tname(p->local->type) : NULL;
        sb_printf(&b, "%s%s%s%s%s", i ? ", " : "", p->is_var ? "var " : "", p->name, t ? ": " : "", t ? t : "");
        if (p->default_value) sb_puts(&b, " = ...");
    }
    sb_puts(&b, ")");
    if (f->ret && f->ret->kind != TY_VOID && tname(f->ret)) sb_printf(&b, " -> %s", tname(f->ret));
    const char *r = arena_strndup(a, sb_cstr(&b), (size_t)b.len);
    sb_free(&b);
    return r;
}

static const char *fn_doc(FnDecl *f) {
    const char *d = doc_at(f->mod ? f->mod->src : NULL, f->line, ide_arena);
    if (f->doc) return d ? arena_printf(ide_arena, "%s\n\n%s", cleandoc(f->doc), d) : cleandoc(f->doc); /* """docstring""" */
    return d;
}

static void emit_fn_ref(Ide *I, int line, int col, FnDecl *f) {
    if (!f) return;
    FnDecl *g = f->generic_of ? f->generic_of : f;
    emit(I, line, col, f->owner ? "method" : "function", f->name, NULL, signature(f, ide_arena), fn_doc(g), g->mod, g->line, g->col,
         false);
}

static void emit_local(Ide *I, int line, int col, Local *l, Type *seen, bool decl) {
    if (!l) return;
    Local *d = l->narrowed_from ? l->narrowed_from : l;
    const char *kind = l->is_param ? "parameter" : l->is_var ? "var" : "variable";
    emit(I, line, col, kind, d->name, tname(seen ? seen : l->type), NULL, NULL, I->cur, d->line, d->col, decl);
}

static void emit_field(Ide *I, int line, int col, StructDecl *s, int fi) {
    if (!s || fi < 0 || fi >= s->fields.len) return;
    Field *f = &s->fields.items[fi];
    StructDecl *g = s->generic_of ? s->generic_of : s;
    Field *gf = fi < g->fields.len ? &g->fields.items[fi] : f;
    emit(I, line, col, "field", f->name, tname(f->type), arena_printf(ide_arena, "%s.%s", s->type ? tname(s->type) : s->name, f->name),
         doc_at(g->mod ? g->mod->src : NULL, gf->line, ide_arena), g->mod, gf->line, gf->col, false);
}

static void walk_block(Ide *I, Block *b);
static void walk_expr(Ide *I, Expr *e);

static void walk_args(Ide *I, Expr *e) {
    for (int i = 0; i < e->as.call.args.len; i++)
        if (!e->as.call.args.items[i].is_default) walk_expr(I, e->as.call.args.items[i].value);
}

static void walk_call(Ide *I, Expr *e) {
    Expr *c = e->as.call.callee;
    switch (e->as.call.kind) {
    case CALL_FN:
    case CALL_METHOD:
        if (c && c->kind == EX_FIELD) {
            walk_expr(I, c->as.field.object);
            emit_fn_ref(I, c->line, c->col, e->as.call.fn);
        } else if (c && c->kind == EX_NAME) {
            emit_fn_ref(I, c->line, c->col, e->as.call.fn);
        } else {
            walk_expr(I, c);
        }
        if (e->as.call.receiver && (!c || c->kind != EX_FIELD || c->as.field.object != e->as.call.receiver))
            walk_expr(I, e->as.call.receiver);
        break;
    case CALL_CONSTRUCT: {
        StructDecl *s = e->as.call.strukt;
        StructDecl *g = s && s->generic_of ? s->generic_of : s;
        Expr *n = c && c->kind == EX_FIELD ? c : c;
        if (c && c->kind == EX_FIELD) walk_expr(I, c->as.field.object);
        if (n && s)
            emit(I, n->line, n->col, "struct", g->name, s->type ? tname(s->type) : NULL, NULL, struct_doc(g),
                 g->mod, g->line, g->col, false);
        break;
    }
    case CALL_BUILTIN:
        if (c && c->kind == EX_FIELD) {
            walk_expr(I, c->as.field.object);
            emit(I, c->line, c->col, "method", c->as.field.name, tname(e->type), NULL, "built-in", NULL, 0, 0, false);
        } else if (c && c->kind == EX_NAME) {
            emit(I, c->line, c->col, "builtin", c->as.name.name, tname(e->type), NULL, "built-in function", NULL, 0, 0, false);
        }
        if (e->as.call.receiver && (!c || c->kind != EX_FIELD || c->as.field.object != e->as.call.receiver))
            walk_expr(I, e->as.call.receiver);
        break;
    case CALL_VARIANT:
        if (c && c->kind == EX_FIELD) {
            walk_expr(I, c->as.field.object);
            emit(I, c->line, c->col, "variant", c->as.field.name, tname(e->type), NULL, NULL, NULL, 0, 0, false);
        } else if (c && c->kind == EX_NAME) {
            emit(I, c->line, c->col, "variant", c->as.name.name, tname(e->type), NULL, NULL, NULL, 0, 0, false);
        }
        break;
    case CALL_CONVERT:
        if (c && c->kind == EX_NAME) emit(I, c->line, c->col, "type", c->as.name.name, NULL, NULL, "conversion", NULL, 0, 0, false);
        break;
    default:
        walk_expr(I, c);
        if (e->as.call.receiver) walk_expr(I, e->as.call.receiver);
        break;
    }
    walk_args(I, e);
}

static void walk_expr(Ide *I, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_NAME:
        switch (e->as.name.ref) {
        case REF_LOCAL: emit_local(I, e->line, e->col, e->as.name.local, e->type, false); break;
        case REF_SELF: emit(I, e->line, e->col, "self", "self", tname(e->type), NULL, NULL, NULL, 0, 0, false); break;
        case REF_FIELD:
            if (I->fn && I->fn->owner) emit_field(I, e->line, e->col, I->fn->owner, e->as.name.field);
            break;
        case REF_CONST: {
            ConstDecl *k = e->as.name.cnst;
            if (k) emit(I, e->line, e->col, "constant", k->name, tname(k->type), NULL, doc_at(k->mod ? k->mod->src : NULL, k->line, ide_arena), k->mod,
                        k->line, k->col, false);
            break;
        }
        case REF_FN:
        case REF_METHOD: emit_fn_ref(I, e->line, e->col, e->as.name.fn); break;
        case REF_STRUCT: {
            StructDecl *s = e->as.name.strukt;
            if (s) emit(I, e->line, e->col, "struct", s->name, NULL, NULL, struct_doc(s), s->mod, s->line,
                        s->col, false);
            break;
        }
        case REF_MODULE: {
            ModuleInfo *m = e->as.name.module;
            emit(I, e->line, e->col, "module", e->as.name.name, NULL, NULL, m ? doc_at(m->src, 1, ide_arena) : NULL, m, 1, 1, false);
            break;
        }
        case REF_ENUM: emit(I, e->line, e->col, "enum", e->as.name.name, tname(e->type), NULL, NULL, NULL, 0, 0, false); break;
        case REF_TYPE: emit(I, e->line, e->col, "type", e->as.name.name, NULL, NULL, NULL, NULL, 0, 0, false); break;
        case REF_BUILTIN: emit(I, e->line, e->col, "builtin", e->as.name.name, NULL, NULL, "built-in function", NULL, 0, 0, false); break;
        default: break;
        }
        break;
    case EX_FIELD:
    case EX_SAFE_FIELD: {
        Expr *o = e->as.field.object;
        walk_expr(I, o);
        if (e->as.field.variant_of) {
            emit(I, e->line, e->col, "variant", e->as.field.name, tname(e->type), NULL, NULL, NULL, 0, 0, false);
            break;
        }
        const Type *ot = o ? o->type : NULL;
        if (ot && ot->kind == TY_OPTIONAL) ot = ot->elem;
        if (ot && ot->kind == TY_STRUCT && ot->decl) emit_field(I, e->line, e->col, ot->decl, e->as.field.field);
        else if (o && o->kind == EX_NAME && o->as.name.ref == REF_MODULE)
            emit(I, e->line, e->col, "constant", e->as.field.name, tname(e->type), NULL, NULL, NULL, 0, 0, false);
        break;
    }
    case EX_CALL: walk_call(I, e); break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) walk_expr(I, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: walk_expr(I, e->as.unary.operand); break;
    case EX_BINARY:
        walk_expr(I, e->as.binary.left);
        walk_expr(I, e->as.binary.right);
        break;
    case EX_COND:
        walk_expr(I, e->as.cond.cond);
        walk_expr(I, e->as.cond.then);
        walk_expr(I, e->as.cond.els);
        break;
    case EX_INDEX:
        walk_expr(I, e->as.index.object);
        walk_expr(I, e->as.index.index);
        break;
    case EX_RANGE:
        walk_expr(I, e->as.range.lo);
        walk_expr(I, e->as.range.hi);
        break;
    case EX_LIST:
    case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) walk_expr(I, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            walk_expr(I, e->as.dict.keys.items[i]);
            walk_expr(I, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: walk_expr(I, e->as.try_.operand); break;
    case EX_BOX: walk_expr(I, e->as.box.operand); break;
    case EX_SPAWN: walk_expr(I, e->as.spawn.call); break;
    case EX_COMP:
        if (e->as.comp.loop) {
            walk_block(I, e->as.comp.loop);
        } else {
            for (int i = 0; i < e->as.comp.clauses.len; i++) walk_expr(I, e->as.comp.clauses.items[i].expr);
            walk_expr(I, e->as.comp.key);
            walk_expr(I, e->as.comp.elem);
        }
        if (e->as.comp.except) walk_block(I, &e->as.comp.except->body);
        break;
    case EX_LAMBDA: {
        FnDecl *f = e->as.lambda.fn;
        if (f)
            for (int i = 0; i < f->params.len; i++)
                emit_local(I, f->params.items[i].line, f->params.items[i].col, f->params.items[i].local, NULL, true);
        walk_expr(I, e->as.lambda.body);
        break;
    }
    default: break;
    }
}

static void walk_stmt(Ide *I, Stmt *s) {
    if (!s) return;
    switch (s->kind) {
    case ST_EXPR: walk_expr(I, s->as.expr.expr); break;
    case ST_LET:
        emit_local(I, s->as.let.name_line, s->as.let.name_col, s->as.let.local, NULL, true);
        walk_expr(I, s->as.let.init);
        break;
    case ST_ASSIGN:
        if (s->as.assign.declares && s->as.assign.target->kind == EX_NAME)
            emit_local(I, s->as.assign.target->line, s->as.assign.target->col, s->as.assign.declares, NULL, true);
        walk_expr(I, s->as.assign.target);
        walk_expr(I, s->as.assign.value);
        break;
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            walk_expr(I, s->as.if_.conds.items[i]);
            walk_block(I, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) walk_block(I, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        walk_expr(I, s->as.while_.cond);
        walk_block(I, &s->as.while_.body);
        break;
    case ST_FOR:
        if (s->as.for_.var_line > 0 && s->as.for_.local) emit_local(I, s->as.for_.var_line, s->as.for_.var_col, s->as.for_.local, NULL, true);
        walk_expr(I, s->as.for_.iter);
        walk_block(I, &s->as.for_.body);
        break;
    case ST_RETURN: walk_expr(I, s->as.ret.value); break;
    case ST_RAISE: walk_expr(I, s->as.raise.value); break;
    case ST_MATCH:
        walk_expr(I, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) walk_block(I, &s->as.match.arms.items[i].body);
        break;
    case ST_COMP_PUSH:
        walk_expr(I, s->as.push.key);
        walk_expr(I, s->as.push.value);
        break;
    case ST_UNPACK:
        if (s->as.unpack.locals)
            for (int i = 0; i < s->as.unpack.names.len && i < s->as.unpack.cols.len; i++)
                if (s->as.unpack.locals[i]) emit_local(I, s->line, s->as.unpack.cols.items[i], s->as.unpack.locals[i], NULL, true);
        for (int i = 0; i < s->as.unpack.targets.len; i++) walk_expr(I, s->as.unpack.targets.items[i]);
        walk_expr(I, s->as.unpack.value);
        break;
    case ST_DEFER: walk_block(I, &s->as.defer.body); break;
    case ST_ARENA: walk_block(I, &s->as.arena.body); break;
    case ST_UNSAFE: walk_block(I, &s->as.unsafe.body); break;
    default: break;
    }
    if (s->except) {
        if (s->except->local) emit_local(I, s->except->line, s->except->col, s->except->local, NULL, true);
        walk_block(I, &s->except->body);
    }
}

static void walk_block(Ide *I, Block *b) {
    for (int i = 0; b && i < b->len; i++) walk_stmt(I, b->items[i]);
}

static void walk_fn(Ide *I, FnDecl *f, bool body) {
    if (!f || f->is_lambda) return;
    I->cur = f->mod;
    I->fn = f;
    if (!f->is_script) {
        FnDecl *g = f->generic_of ? f->generic_of : f;
        emit(I, g->line, g->col, f->owner ? "method" : "function", f->name, NULL, signature(f, ide_arena), fn_doc(g), g->mod, g->line, g->col, true);
        for (int i = 0; i < f->params.len; i++) {
            Param *p = &f->params.items[i];
            if (p->local) emit_local(I, p->line, p->col, p->local, NULL, true);
            walk_expr(I, p->default_value);
        }
    }
    if (body && !f->is_generic) walk_block(I, &f->body);
}

static void walk_struct(Ide *I, StructDecl *s) {
    StructDecl *g = s->generic_of ? s->generic_of : s;
    I->cur = g->mod;
    I->fn = NULL;
    emit(I, g->line, g->col, "struct", g->name, NULL, NULL, struct_doc(g), g->mod, g->line, g->col, true);
    for (int i = 0; i < s->fields.len; i++) {
        Field *f = &s->fields.items[i];
        I->cur = g->mod;
        emit_field(I, f->line, f->col, s, i);
        walk_expr(I, f->default_value);
    }
    for (int i = 0; i < s->methods.len; i++) walk_fn(I, s->methods.items[i], true);
}

void ide_report(Module *m, Arena *arena, FILE *out) {
    ide_arena = arena;
    Ide I = {{0}, true, NULL, NULL};
    sb_puts(&I.out, "{\"symbols\": [");
    for (int i = 0; i < m->consts.len; i++) {
        ConstDecl *k = m->consts.items[i];
        I.cur = k->mod;
        I.fn = NULL;
        emit(&I, k->line, k->col, "constant", k->name, tname(k->type), NULL, doc_at(k->mod ? k->mod->src : NULL, k->line, arena), k->mod, k->line,
             k->col, true);
        walk_expr(&I, k->value);
    }
    for (int i = 0; i < m->enums.len; i++) {
        EnumDecl *d = m->enums.items[i];
        I.cur = d->mod;
        emit(&I, d->line, d->col, "enum", d->name, NULL, NULL, doc_at(d->mod ? d->mod->src : NULL, d->line, arena), d->mod, d->line, d->col, true);
        for (int v = 0; v < d->variants.len; v++) {
            Variant *va = &d->variants.items[v];
            emit(&I, va->line, va->col, "variant", va->name, d->name, NULL, doc_at(d->mod ? d->mod->src : NULL, va->line, arena), d->mod, va->line,
                 va->col, true);
        }
    }
    for (int i = 0; i < m->ifaces.len; i++) {
        IfaceDecl *d = m->ifaces.items[i];
        I.cur = d->mod;
        emit(&I, d->line, d->col, "interface", d->name, NULL, NULL, doc_at(d->mod ? d->mod->src : NULL, d->line, arena), d->mod, d->line, d->col,
             true);
        for (int k = 0; k < d->methods.len; k++) walk_fn(&I, d->methods.items[k], false);
    }
    for (int i = 0; i < m->structs.len; i++) walk_struct(&I, m->structs.items[i]);
    for (int i = 0; i < m->fns.len; i++) walk_fn(&I, m->fns.items[i], true);
    for (int i = 0; i < m->instances.len; i++) walk_fn(&I, m->instances.items[i], true);
    if (m->main && m->main->is_script) walk_fn(&I, m->main, true);
    sb_puts(&I.out, "\n],\n\"types\": {");
    /* each struct's fields and methods, and each enum's variants, for completion after a dot */
    bool first = true;
    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *s = m->structs.items[i];
        if (s->type_params.len || !s->type || !tname(s->type)) continue;
        StructDecl *g = s->generic_of ? s->generic_of : s;
        StrBuf *b = &I.out;
        sb_puts(b, first ? "\n" : ",\n");
        first = false;
        js(b, tname(s->type));
        sb_puts(b, ": {\"fields\": [");
        for (int k = 0; k < s->fields.len; k++) {
            Field *fd = &s->fields.items[k];
            sb_puts(b, k ? ", {\"name\": " : "{\"name\": ");
            js(b, fd->name);
            if (tname(fd->type)) {
                sb_puts(b, ", \"t\": ");
                js(b, tname(fd->type));
            }
            const char *d = k < g->fields.len ? doc_at(g->mod ? g->mod->src : NULL, g->fields.items[k].line, arena) : NULL;
            if (d) {
                sb_puts(b, ", \"doc\": ");
                js(b, d);
            }
            sb_puts(b, "}");
        }
        sb_puts(b, "], \"methods\": [");
        for (int k = 0; k < s->methods.len; k++) {
            FnDecl *mf = s->methods.items[k];
            sb_puts(b, k ? ", {\"name\": " : "{\"name\": ");
            js(b, mf->name);
            sb_puts(b, ", \"sig\": ");
            js(b, signature(mf, arena));
            const char *d = fn_doc(mf->generic_of ? mf->generic_of : mf);
            if (d) {
                sb_puts(b, ", \"doc\": ");
                js(b, d);
            }
            sb_puts(b, "}");
        }
        sb_puts(b, "]}");
    }
    for (int i = 0; i < m->enums.len; i++) {
        EnumDecl *d = m->enums.items[i];
        StrBuf *b = &I.out;
        sb_puts(b, first ? "\n" : ",\n");
        first = false;
        js(b, d->name);
        sb_puts(b, ": {\"variants\": [");
        for (int v = 0; v < d->variants.len; v++) {
            if (v) sb_puts(b, ", ");
            js(b, d->variants.items[v].name);
        }
        sb_puts(b, "]}");
    }
    sb_puts(&I.out, "\n},\n\"modules\": {");
    /* each imported module's public names, for completion after "json." */
    first = true;
    ModuleInfo *root = m->modules.len ? m->modules.items[0] : NULL;
    for (int i = 0; root && i < root->imports.len; i++) {
        ImportDecl *im = &root->imports.items[i];
        if (im->is_from || !im->target) continue;
        ModuleInfo *t = im->target;
        StrBuf *b = &I.out;
        sb_puts(b, first ? "\n" : ",\n");
        first = false;
        js(b, im->alias);
        sb_puts(b, ": [");
        bool any = false;
#define MEMBER(kind, nm, sig, ty, doc)                       \
        do {                                                 \
            sb_puts(b, any ? ", {\"k\": " : "{\"k\": ");     \
            any = true;                                      \
            js(b, kind);                                     \
            sb_puts(b, ", \"name\": ");                      \
            js(b, nm);                                       \
            if (sig) { sb_puts(b, ", \"sig\": "); js(b, sig); } \
            if (ty) { sb_puts(b, ", \"t\": "); js(b, ty); }  \
            if (doc) { sb_puts(b, ", \"doc\": "); js(b, doc); } \
            sb_puts(b, "}");                                 \
        } while (0)
        for (int k = 0; k < m->fns.len; k++) {
            FnDecl *f = m->fns.items[k];
            if (f->mod != t || f->owner || f->is_lambda || f->name[0] == '_') continue;
            MEMBER("function", f->name, signature(f, arena), (const char *)NULL, fn_doc(f));
        }
        for (int k = 0; k < m->consts.len; k++) {
            ConstDecl *cd = m->consts.items[k];
            if (cd->mod != t || cd->name[0] == '_') continue;
            MEMBER("constant", cd->name, (const char *)NULL, tname(cd->type), doc_at(t->src, cd->line, arena));
        }
        for (int k = 0; k < m->structs.len; k++) {
            StructDecl *s = m->structs.items[k];
            if (s->mod != t || s->generic_of || s->name[0] == '_') continue;
            MEMBER("struct", s->name, (const char *)NULL, (const char *)NULL, struct_doc(s));
        }
        for (int k = 0; k < m->enums.len; k++) {
            EnumDecl *d = m->enums.items[k];
            if (d->mod != t || d->name[0] == '_') continue;
            MEMBER("enum", d->name, (const char *)NULL, (const char *)NULL, doc_at(t->src, d->line, arena));
        }
#undef MEMBER
        sb_puts(b, "]");
    }
    sb_puts(&I.out, "\n}}\n");
    fputs(sb_cstr(&I.out), out);
    sb_free(&I.out);
}
