/*
 * Recursive-descent parser with Pratt-style precedence climbing for
 * expressions. Works on the full token array from the lexer.
 *
 * Error recovery: the first error in a statement is reported, later ones in
 * the same statement are suppressed ("panic mode"), and parsing resumes at
 * the next line. A statement that opens a block skips the whole block.
 */

#include "parser.h"

#include <string.h>

#include "lexer.h"

typedef Vec(Token) TokenList;

typedef struct {
    Token *toks;
    int count, pos;
    Arena *arena;
    Diags *diags;
    bool panicking;
    int fn_depth; /* > 0 inside a function body */
    bool block_ended; /* a match value's cases just ended the statement's line */
    int nest;     /* > 0 inside brackets, call arguments, a lambda body or a return value: `except` there belongs to the expression */
    ModuleInfo *mod; /* stamped on every declaration */
    Stmt *last_ellipsis; /* the latest `...` statement (a pass written as ...) */
} Parser;

/* ------------------------------------------------------------------ */
/* Token helpers                                                       */
/* ------------------------------------------------------------------ */

static Token *cur(Parser *p) { return &p->toks[p->pos]; }
static Token *peek_n(Parser *p, int n) {
    int i = p->pos + n;
    return &p->toks[i < p->count ? i : p->count - 1];
}
static bool check(Parser *p, TokenKind k) { return cur(p)->kind == k; }
static Token *advance(Parser *p) {
    Token *t = cur(p);
    if (t->kind != TOK_EOF) p->pos++;
    return t;
}
static bool accept(Parser *p, TokenKind k) {
    if (!check(p, k)) return false;
    advance(p);
    return true;
}

static const char *describe(Parser *p, const Token *t) {
    switch (t->kind) {
    case TOK_EOF: return "end of file";
    case TOK_NEWLINE: return "end of line";
    case TOK_INDENT: return "an indented block";
    case TOK_DEDENT: return "end of block";
    case TOK_IDENT: return arena_printf(p->arena, "name '%.*s'", t->length, t->start);
    case TOK_INT: case TOK_FLOAT: return arena_printf(p->arena, "number %.*s", t->length, t->start);
    case TOK_STRING: case TOK_RAW_STRING: case TOK_INTERP_START: return "a string";
    default: return arena_printf(p->arena, "'%.*s'", t->length, t->start);
    }
}

static void error_at(Parser *p, int line, int col, const char *fmt, ...) {
    if (p->panicking) return;
    p->panicking = true;
    va_list ap;
    va_start(ap, fmt);
    StrBuf sb = {0};
    sb_vprintf(&sb, fmt, ap);
    va_end(ap);
    diag_error(p->diags, line, col, "%s", sb_cstr(&sb));
    sb_free(&sb);
}

#define error_tok(p, t, ...) error_at((p), (t)->line, (t)->col, __VA_ARGS__)

static Token *expect(Parser *p, TokenKind k, const char *what) {
    if (check(p, k)) return advance(p);
    error_tok(p, cur(p), "expected %s, found %s", what, describe(p, cur(p)));
    return NULL;
}

static void skip_block(Parser *p) {
    int depth = 0;
    do {
        if (check(p, TOK_INDENT)) depth++;
        else if (check(p, TOK_DEDENT)) depth--;
        advance(p);
    } while (depth > 0 && !check(p, TOK_EOF));
}

/* Skip to the start of the next statement (and over a block it opened). */
static void sync(Parser *p) {
    while (!check(p, TOK_NEWLINE) && !check(p, TOK_EOF) && !check(p, TOK_DEDENT) &&
           !check(p, TOK_INDENT))
        advance(p);
    accept(p, TOK_NEWLINE);
    if (check(p, TOK_INDENT)) skip_block(p);
    p->panicking = false;
}


static const char *tok_name(Token *t) { return intern(t->start, (size_t)t->length); }

/* ------------------------------------------------------------------ */
/* Node constructors                                                   */
/* ------------------------------------------------------------------ */

static Expr *new_expr(Parser *p, ExprKind k, int line, int col) {
    Expr *e = arena_new(p->arena, Expr);
    e->kind = k;
    e->line = line;
    e->col = col;
    return e;
}

static Stmt *new_stmt(Parser *p, StmtKind k, int line, int col) {
    Stmt *s = arena_new(p->arena, Stmt);
    s->kind = k;
    s->line = line;
    s->col = col;
    return s;
}

/* ------------------------------------------------------------------ */
/* Literals                                                            */
/* ------------------------------------------------------------------ */

static uint64_t parse_int_text(const char *s, int n, bool *overflow) {
    int base = 10, i = 0;
    if (n > 2 && s[0] == '0') {
        char b = s[1];
        if (b == 'x' || b == 'X') base = 16, i = 2;
        else if (b == 'b' || b == 'B') base = 2, i = 2;
        else if (b == 'o' || b == 'O') base = 8, i = 2;
    }
    uint64_t v = 0;
    *overflow = false;
    for (; i < n; i++) {
        char c = s[i];
        if (c == '_') continue;
        int d = (c >= '0' && c <= '9') ? c - '0'
              : (c >= 'a' && c <= 'f') ? c - 'a' + 10
              : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : 99;
        if (d >= base) break; /* the lexer already reported it */
        if (v > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) *overflow = true;
        v = v * (uint64_t)base + (uint64_t)d;
    }
    return v;
}

static void put_utf8(StrBuf *sb, uint32_t cp) {
    if (cp < 0x80) {
        sb_putc(sb, (char)cp);
    } else if (cp < 0x800) {
        sb_putc(sb, (char)(0xC0 | (cp >> 6)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(sb, (char)(0xE0 | (cp >> 12)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(sb, (char)(0xF0 | (cp >> 18)));
        sb_putc(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

/* Decode escapes and {{ }} in string text. The lexer already validated it. */
static const char *decode_string(Parser *p, const char *s, int n, int *out_len) {
    StrBuf sb = {0};
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if ((c == '{' || c == '}') && i + 1 < n && s[i + 1] == c) {
            sb_putc(&sb, c);
            i++;
        } else if (c == '\\' && i + 1 < n) {
            char e = s[++i];
            switch (e) {
            case 'n': sb_putc(&sb, '\n'); break;
            case 't': sb_putc(&sb, '\t'); break;
            case 'r': sb_putc(&sb, '\r'); break;
            case '0': sb_putc(&sb, '\0'); break;
            case '\n': break;                       /* line continuation */
            case '\r': if (i + 1 < n && s[i + 1] == '\n') i++; break;
            case 'u': {
                uint32_t cp = 0;
                int j = i + 1;
                if (j < n && s[j] == '{') {
                    for (j++; j < n && s[j] != '}'; j++) {
                        char h = s[j];
                        cp = cp * 16 + (uint32_t)((h >= '0' && h <= '9') ? h - '0'
                                                : (h >= 'a' && h <= 'f') ? h - 'a' + 10
                                                : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : 0);
                    }
                    i = j;
                }
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
                put_utf8(&sb, cp);
                break;
            }
            default: sb_putc(&sb, e); break;        /* \\ \" \' */
            }
        } else {
            sb_putc(&sb, c);
        }
    }
    *out_len = (int)sb.len;
    const char *r = arena_strndup(p->arena, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return r;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

static TypeExpr *parse_type(Parser *p) {
    Token *t = cur(p);
    TypeExpr *te = arena_new(p->arena, TypeExpr);
    te->line = t->line;
    te->col = t->col;

    if (accept(p, TOK_BANG)) { /* -> !   (returns nothing, but can fail) */
        te->kind = TE_RESULT;
        te->inner = NULL;
        return te;
    }
    if (accept(p, TOK_AMP)) {
        te->kind = TE_REF;
        te->inner = parse_type(p);
        return te;
    }
    if (accept(p, TOK_FN)) { /* fn(int, txt) -> bool */
        te->kind = TE_FN;
        if (!expect(p, TOK_LPAREN, "'(' after fn")) return te;
        if (!check(p, TOK_RPAREN)) {
            do {
                vec_push(&te->args, parse_type(p));
            } while (accept(p, TOK_COMMA));
        }
        expect(p, TOK_RPAREN, "')'");
        if (accept(p, TOK_ARROW)) te->inner = parse_type(p);
        goto suffixes;
    }
    if (accept(p, TOK_LPAREN)) { /* (int, txt) */
        te->kind = TE_TUPLE;
        do {
            if (check(p, TOK_RPAREN)) break;
            vec_push(&te->args, parse_type(p));
        } while (accept(p, TOK_COMMA));
        expect(p, TOK_RPAREN, "')' to close the tuple type");
        if (te->args.len < 2) error_tok(p, t, "a tuple type needs at least two types, e.g. (int, txt)");
        goto suffixes;
    }
    Token *name = expect(p, TOK_IDENT, "a type");
    te->kind = TE_NAME;
    te->name = name ? tok_name(name) : intern_cstr("?");
    if (name && check(p, TOK_DOT)) { /* geometry.Circle */
        advance(p);
        Token *member = expect(p, TOK_IDENT, "a type name after '.'");
        if (member) {
            te->qualifier = te->name;
            te->name = tok_name(member);
        }
    }
    if (name && accept(p, TOK_LBRACKET)) {
        do {
            vec_push(&te->args, parse_type(p));
        } while (accept(p, TOK_COMMA));
        expect(p, TOK_RBRACKET, "']'");
    }
suffixes:
    for (;;) {
        Token *q = cur(p);
        TypeExprKind k;
        if (q->kind == TOK_QUESTION) k = TE_OPTIONAL;
        else if (q->kind == TOK_BANG) k = TE_RESULT;
        else break;
        advance(p);
        TypeExpr *outer = arena_new(p->arena, TypeExpr);
        outer->kind = k;
        outer->line = q->line;
        outer->col = q->col;
        outer->inner = te;
        te = outer;
    }
    return te;
}

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

enum {
    PREC_NONE = 0,
    PREC_OR = 1,
    PREC_AND = 2,
    PREC_NOT = 3,
    PREC_COMPARE = 4,
    PREC_RANGE = 5,
    PREC_COALESCE = 6,
    PREC_BITOR = 7,
    PREC_BITXOR = 8,
    PREC_BITAND = 9,
    PREC_SHIFT = 10,
    PREC_ADD = 11,
    PREC_MUL = 12,
    PREC_UNARY = 13,
    PREC_POWER = 14,
};

static int infix_prec(TokenKind k) {
    switch (k) {
    case TOK_OR: return PREC_OR;
    case TOK_AND: return PREC_AND;
    case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: case TOK_IN:
        return PREC_COMPARE;
    case TOK_DOTDOT: case TOK_DOTDOTEQ: return PREC_RANGE;
    case TOK_QQ: return PREC_COALESCE;
    case TOK_PIPE: return PREC_BITOR;
    case TOK_CARET: return PREC_BITXOR;
    case TOK_AMP: return PREC_BITAND;
    case TOK_SHL: case TOK_SHR: return PREC_SHIFT;
    case TOK_PLUS: case TOK_MINUS: case TOK_PLUS_WRAP: case TOK_MINUS_WRAP: return PREC_ADD;
    case TOK_STAR_WRAP: case TOK_STAR: case TOK_SLASH: case TOK_SLASHSLASH: case TOK_PERCENT: return PREC_MUL;
    case TOK_STARSTAR: return PREC_POWER;
    default: return PREC_NONE;
    }
}

static Expr *parse_expr(Parser *p);
static Expr *parse_binary(Parser *p, int min_prec);

static Expr *error_expr(Parser *p, Token *t) {
    error_tok(p, t, "expected an expression, found %s", describe(p, t));
    Expr *e = new_expr(p, EX_NONE, t->line, t->col);
    return e;
}

static Expr *parse_inner(Parser *p);
static void parse_args(Parser *p, Expr *call) {
    /* the '(' is already consumed */
    if (!check(p, TOK_RPAREN)) {
        do {
            if (check(p, TOK_RPAREN)) break; /* trailing comma */
            Token *t = cur(p);
            Arg a = {0};
            a.line = t->line;
            a.col = t->col;
            if (t->kind == TOK_IDENT && peek_n(p, 1)->kind == TOK_EQ) {
                a.name = tok_name(t);
                advance(p);
                advance(p);
            }
            a.value = parse_inner(p);
            vec_push(&call->as.call.args, a);
        } while (accept(p, TOK_COMMA));
    }
    expect(p, TOK_RPAREN, "')' to close the call");
}

static Expr *parse_interp(Parser *p) {
    Token *start = advance(p); /* INTERP_START */
    Expr *e = new_expr(p, EX_INTERP, start->line, start->col);
    InterpPart text = {0};
    text.text = decode_string(p, start->start, start->length, &text.len);
    text.line = start->line;
    text.col = start->col;
    vec_push(&e->as.interp.parts, text);
    for (;;) {
        InterpPart part = {0};
        part.line = cur(p)->line;
        part.col = cur(p)->col;
        part.expr = parse_expr(p);
        if (check(p, TOK_FORMAT_SPEC)) {
            Token *spec = advance(p);
            part.spec = arena_strndup(p->arena, spec->start, (size_t)spec->length);
        }
        vec_push(&e->as.interp.parts, part);
        Token *t = cur(p);
        if (t->kind == TOK_INTERP_MID || t->kind == TOK_INTERP_END) {
            advance(p);
            InterpPart tp = {0};
            tp.text = decode_string(p, t->start, t->length, &tp.len);
            tp.line = t->line;
            tp.col = t->col;
            vec_push(&e->as.interp.parts, tp);
            if (t->kind == TOK_INTERP_END) break;
        } else {
            error_tok(p, t, "expected '}' to close the {...} in the string, found %s", describe(p, t));
            break;
        }
    }
    return e;
}

/* the clauses after a comprehension's element: for x in xs [if c] [for ...] */
static void parse_comp_clauses(Parser *p, Expr *e) {
    while (check(p, TOK_FOR) || (e->as.comp.clauses.len > 0 && check(p, TOK_IF))) {
        Token *t = advance(p);
        CompClause cl = {0};
        cl.line = t->line;
        cl.col = t->col;
        if (t->kind == TOK_IF) {
            cl.is_if = true;
            cl.expr = parse_binary(p, PREC_OR);
        } else {
            bool parens = check(p, TOK_LPAREN) && peek_n(p, 1)->kind == TOK_IDENT && peek_n(p, 2)->kind == TOK_COMMA;
            if (parens) advance(p); /* for (k, v) in ... */
            Token *name = expect(p, TOK_IDENT, "a loop variable name");
            if (!name) return;
            cl.var = tok_name(name);
            cl.line = name->line;
            cl.col = name->col;
            if (check(p, TOK_COMMA)) { /* for k, v in ... */
                vec_push(&cl.vars, cl.var);
                while (accept(p, TOK_COMMA)) {
                    Token *n2 = expect(p, TOK_IDENT, "a loop variable name");
                    if (!n2) return;
                    vec_push(&cl.vars, tok_name(n2));
                }
            }
            if (parens && !expect(p, TOK_RPAREN, "')' after the loop variables")) return;
            if (!expect(p, TOK_IN, "'in'")) return;
            cl.expr = parse_binary(p, PREC_OR); /* not parse_expr: a following if is a filter */
        }
        vec_push(&e->as.comp.clauses, cl);
    }
}

static Expr *parse_match_value(Parser *p);

static Expr *parse_primary(Parser *p) {
    Token *t = cur(p);
    Expr *e;
    switch (t->kind) {
    case TOK_INT: {
        advance(p);
        e = new_expr(p, EX_INT, t->line, t->col);
        bool overflow;
        e->as.int_lit.value = parse_int_text(t->start, t->length, &overflow);
        if (overflow) error_tok(p, t, "integer literal is too large (max is 18446744073709551615)");
        return e;
    }
    case TOK_FLOAT: {
        advance(p);
        e = new_expr(p, EX_FLOAT, t->line, t->col);
        char buf[128];
        int n = 0;
        for (int i = 0; i < t->length && n < (int)sizeof buf - 1; i++)
            if (t->start[i] != '_') buf[n++] = t->start[i];
        buf[n] = '\0';
        e->as.float_lit.value = strtod(buf, NULL);
        return e;
    }
    case TOK_STRING:
        advance(p);
        e = new_expr(p, EX_STRING, t->line, t->col);
        e->as.str.bytes = decode_string(p, t->start, t->length, &e->as.str.len);
        return e;
    case TOK_RAW_STRING: { /* r"...": the bytes as written (line breaks as \n) */
        advance(p);
        e = new_expr(p, EX_STRING, t->line, t->col);
        char *b = arena_alloc(p->arena, (size_t)t->length + 1);
        int n = 0;
        for (int i = 0; i < t->length; i++)
            if (t->start[i] != '\r') b[n++] = t->start[i];
        b[n] = '\0';
        e->as.str.bytes = b;
        e->as.str.len = n;
        return e;
    }
    case TOK_INTERP_START:
        return parse_interp(p);
    case TOK_TRUE:
    case TOK_FALSE:
        advance(p);
        e = new_expr(p, EX_BOOL, t->line, t->col);
        e->as.bool_lit = t->kind == TOK_TRUE;
        return e;
    case TOK_NONE:
        advance(p);
        return new_expr(p, EX_NONE, t->line, t->col);
    case TOK_IDENT:
        advance(p);
        if ((cur(p)->kind == TOK_STRING || cur(p)->kind == TOK_INTERP_START) && t->start[t->length] == '"' &&
            t->length == 1 && (t->start[0] == 'f' || t->start[0] == 'r' || t->start[0] == 'b')) { /* f"x={x}" */
            error_tok(p, t, t->start[0] == 'f' ? "every Messer string is an f-string already: drop the f (\"x={x}\")"
                                               : "Messer has no %c\"...\" strings: write \"...\" (escape with \\)",
                      t->start[0]);
            return parse_primary(p);
        }
        e = new_expr(p, EX_NAME, t->line, t->col);
        e->as.name.name = tok_name(t);
        if (e->as.name.name == intern_cstr("channel") && check(p, TOK_LBRACKET)) {
            /* channel[T](): the brackets hold a type when a call follows them */
            int k = 0, depth = 0;
            for (;; k++) {
                TokenKind tk = peek_n(p, k)->kind;
                if (tk == TOK_EOF || tk == TOK_NEWLINE) break;
                if (tk == TOK_LBRACKET) depth++;
                if (tk == TOK_RBRACKET && --depth == 0) break;
            }
            if (peek_n(p, k)->kind == TOK_RBRACKET && peek_n(p, k + 1)->kind == TOK_LPAREN) {
                advance(p); /* [ */
                TypeExpr *te = parse_type(p);
                expect(p, TOK_RBRACKET, "']' after the channel's element type");
                Token *lp = expect(p, TOK_LPAREN, "'(' (channel[T]() makes a channel)");
                Expr *call = new_expr(p, EX_CALL, lp ? lp->line : t->line, lp ? lp->col : t->col);
                call->as.call.callee = e;
                call->as.call.type_arg = te;
                if (lp) parse_args(p, call);
                return call;
            }
        }
        return e;
    case TOK_LPAREN: {
        advance(p);
        e = parse_inner(p);
        if (check(p, TOK_COMMA)) { /* (a, b) */
            Expr *tup = new_expr(p, EX_TUPLE, t->line, t->col);
            vec_push(&tup->as.list.items, e);
            while (accept(p, TOK_COMMA)) {
                if (check(p, TOK_RPAREN)) break;
                vec_push(&tup->as.list.items, parse_inner(p));
            }
            e = tup;
        }
        expect(p, TOK_RPAREN, "')'");
        return e;
    }
    case TOK_LBRACKET: {
        advance(p);
        e = new_expr(p, EX_LIST, t->line, t->col);
        if (!check(p, TOK_RBRACKET)) {
            Expr *first = parse_inner(p);
            if (check(p, TOK_FOR)) { /* [x * 2 for x in xs] */
                e->kind = EX_COMP;
                memset(&e->as, 0, sizeof e->as);
                e->as.comp.elem = first;
                parse_comp_clauses(p, e);
                expect(p, TOK_RBRACKET, "']' to close the list comprehension");
                return e;
            }
            vec_push(&e->as.list.items, first);
            while (accept(p, TOK_COMMA)) {
                if (check(p, TOK_RBRACKET)) break;
                vec_push(&e->as.list.items, parse_inner(p));
            }
        }
        expect(p, TOK_RBRACKET, "']' to close the list");
        return e;
    }
    case TOK_LBRACE: {
        advance(p);
        e = new_expr(p, EX_DICT, t->line, t->col);
        if (!check(p, TOK_RBRACE)) {
            /* the first entry is read once: {k: v for ...} or a dict literal
               (reading it again for the literal would double the work at
               every level of nesting: {{{{...}}}} would never finish) */
            Expr *k = parse_expr(p);
            expect(p, TOK_COLON, "':' between key and value");
            Expr *v = parse_expr(p);
            if (check(p, TOK_FOR)) { /* {k: v for x in xs} */
                e->kind = EX_COMP;
                memset(&e->as, 0, sizeof e->as);
                e->as.comp.is_dict = true;
                e->as.comp.key = k;
                e->as.comp.elem = v;
                parse_comp_clauses(p, e);
                expect(p, TOK_RBRACE, "'}' to close the dict comprehension");
                return e;
            }
            vec_push(&e->as.dict.keys, k);
            vec_push(&e->as.dict.values, v);
            while (accept(p, TOK_COMMA)) {
                if (check(p, TOK_RBRACE)) break;
                vec_push(&e->as.dict.keys, parse_expr(p));
                expect(p, TOK_COLON, "':' between key and value");
                vec_push(&e->as.dict.values, parse_expr(p));
            }
        }
        expect(p, TOK_RBRACE, "'}' to close the dict");
        return e;
    }
    case TOK_MATCH: /* x = match c: (cases follow, one value each) */
        return parse_match_value(p);
    case TOK_FN: { /* fn(x, y: int) => x + y */
        advance(p);
        e = new_expr(p, EX_LAMBDA, t->line, t->col);
        if (!expect(p, TOK_LPAREN, "'(' after fn")) return e;
        if (!check(p, TOK_RPAREN)) {
            do {
                Token *n = expect(p, TOK_IDENT, "a parameter name");
                if (!n) return e;
                Param prm = {0};
                prm.name = tok_name(n);
                prm.line = n->line;
                prm.col = n->col;
                if (accept(p, TOK_COLON)) prm.type_expr = parse_type(p);
                vec_push(&e->as.lambda.params, prm);
            } while (accept(p, TOK_COMMA));
        }
        expect(p, TOK_RPAREN, "')' after the parameters");
        if (!expect(p, TOK_FAT_ARROW, "'=>' and an expression (a lambda is fn(x) => expression)")) return e;
        e->as.lambda.body = parse_inner(p);
        return e;
    }
    default:
        return error_expr(p, t);
    }
}

static Expr *parse_postfix(Parser *p, Expr *e) {
    for (;;) {
        if (p->block_ended) return e; /* a match value's cases ended the line */
        Token *t = cur(p);
        if (t->kind == TOK_LPAREN) {
            advance(p);
            Expr *call = new_expr(p, EX_CALL, t->line, t->col);
            call->as.call.callee = e;
            parse_args(p, call);
            e = call;
        } else if (t->kind == TOK_DOT || t->kind == TOK_QDOT) {
            advance(p);
            if (cur(p)->kind != TOK_IDENT && cur(p)->length > 0 && ((cur(p)->start[0] >= 'a' && cur(p)->start[0] <= 'z') || cur(p)->start[0] == '_')) {
                error_tok(p, cur(p), "'%.*s' is a reserved word in Messer, so it can't name a field or method; pick another name",
                          cur(p)->length, cur(p)->start);
                return e;
            }
            Token *name = expect(p, TOK_IDENT, "a field or method name after '.'");
            if (!name) return e;
            Expr *f = new_expr(p, t->kind == TOK_DOT ? EX_FIELD : EX_SAFE_FIELD, name->line, name->col);
            f->as.field.object = e;
            f->as.field.name = tok_name(name);
            e = f;
        } else if (t->kind == TOK_LBRACKET) {
            advance(p);
            Expr *ix = new_expr(p, EX_INDEX, t->line, t->col);
            ix->as.index.object = e;
            if (check(p, TOK_COLON)) { /* xs[:3], xs[::-1] */
                error_tok(p, cur(p), "slices are written with ..: xs[..3], xs[2..], xs[a..b]; for a reversed copy: var r = xs, then r.reverse()");
                return e;
            }
            if (check(p, TOK_DOTDOT) || check(p, TOK_DOTDOTEQ)) { /* xs[..3]: from the start */
                Token *op = advance(p);
                Expr *r = new_expr(p, EX_RANGE, op->line, op->col);
                r->as.range.inclusive = op->kind == TOK_DOTDOTEQ;
                r->as.range.hi = check(p, TOK_RBRACKET) ? NULL : parse_expr(p);
                ix->as.index.index = r;
            } else {
                ix->as.index.index = parse_inner(p);
                if (check(p, TOK_COMMA)) { /* Pair[int, txt](...): type arguments, as a tuple */
                    Expr *tup = new_expr(p, EX_LIST, ix->as.index.index->line, ix->as.index.index->col); /* (a list: not a tuple) */
                    vec_push(&tup->as.list.items, ix->as.index.index);
                    while (accept(p, TOK_COMMA)) vec_push(&tup->as.list.items, parse_inner(p));
                    ix->as.index.index = tup;
                }
                if (check(p, TOK_COLON)) { /* xs[1:3] */
                    error_tok(p, cur(p), "slices are written with ..: xs[a..b] (the end not included), xs[..3], xs[2..]");
                    return e;
                }
            }
            expect(p, TOK_RBRACKET, "']'");
            e = ix;
        } else {
            return e;
        }
    }
}

static Expr *parse_unary_operand(Parser *p) { return parse_postfix(p, parse_primary(p)); }

static Expr *parse_prefix(Parser *p) {
    Token *t = cur(p);
    switch (t->kind) {
    case TOK_NOT: {
        advance(p);
        Expr *e = new_expr(p, EX_UNARY, t->line, t->col);
        e->as.unary.op = TOK_NOT;
        e->as.unary.operand = parse_binary(p, PREC_COMPARE);
        return e;
    }
    case TOK_MINUS:
    case TOK_PLUS:
    case TOK_TILDE: {
        advance(p);
        Expr *e = new_expr(p, EX_UNARY, t->line, t->col);
        e->as.unary.op = t->kind;
        e->as.unary.operand = parse_binary(p, PREC_UNARY);
        return e;
    }
    case TOK_SPAWN: { /* spawn f(args) */
        advance(p);
        Expr *e = new_expr(p, EX_SPAWN, t->line, t->col);
        e->as.spawn.call = parse_binary(p, PREC_UNARY);
        return e;
    }
    case TOK_TRY: {
        advance(p);
        if (check(p, TOK_COLON)) {
            error_tok(p, t, "Messer has no try: blocks; handle the call that can fail where it is: "
                            "value = f() except e: fallback, or try f() to pass the error up");
            return error_expr(p, cur(p));
        }
        Expr *e = new_expr(p, EX_TRY, t->line, t->col);
        e->as.try_.operand = parse_binary(p, PREC_UNARY);
        return e;
    }
    case TOK_BANG:
        error_tok(p, t, "use 'not' for logical negation");
        advance(p);
        return parse_binary(p, PREC_COMPARE);
    case TOK_AMP:
        error_tok(p, t, "'&' borrows are written in types only, e.g. fn f(x: &list[int])");
        advance(p);
        return parse_binary(p, PREC_UNARY);
    default:
        return parse_unary_operand(p);
    }
}

static bool is_compare(TokenKind k) { return infix_prec(k) == PREC_COMPARE; }

static Expr *parse_binary(Parser *p, int min_prec) {
    Expr *left = parse_prefix(p);
    for (;;) {
        if (p->block_ended) return left;
        Token *op = cur(p);
        if (op->kind == TOK_IDENT && tok_name(op) == intern_cstr("is")) { /* x is None */
            error_tok(p, op, "compare with == and != (x == none, x != none); Messer has no 'is'");
            return left;
        }
        if (op->kind == TOK_NOT && peek_n(p, 1)->kind == TOK_IN) { /* a not in b  ==  not (a in b) */
            if (PREC_COMPARE < min_prec) return left;
            advance(p);
            advance(p);
            Expr *b = new_expr(p, EX_BINARY, op->line, op->col);
            b->as.binary.op = TOK_IN;
            b->as.binary.left = left;
            b->as.binary.right = parse_binary(p, PREC_COMPARE + 1);
            Expr *n = new_expr(p, EX_UNARY, op->line, op->col);
            n->as.unary.op = TOK_NOT;
            n->as.unary.operand = b;
            left = n;
            continue;
        }
        int prec = infix_prec(op->kind);
        if (prec == PREC_NONE || prec < min_prec) return left;
        advance(p);

        if (op->kind == TOK_DOTDOT || op->kind == TOK_DOTDOTEQ) {
            Expr *r = new_expr(p, EX_RANGE, op->line, op->col);
            r->as.range.lo = left;
            r->as.range.hi = check(p, TOK_RBRACKET) ? NULL : parse_binary(p, prec + 1); /* xs[2..]: to the end */
            r->as.range.inclusive = op->kind == TOK_DOTDOTEQ;
            left = r;
            continue;
        }

        Expr *right;
        if (op->kind == TOK_STARSTAR) right = parse_binary(p, PREC_UNARY); /* right-assoc, allows 2 ** -1 */
        else if (op->kind == TOK_QQ) right = parse_binary(p, prec);       /* right-assoc */
        else right = parse_binary(p, prec + 1);

        Expr *b = new_expr(p, EX_BINARY, op->line, op->col);
        b->as.binary.op = op->kind;
        if (op->kind == TOK_PLUS_WRAP || op->kind == TOK_MINUS_WRAP || op->kind == TOK_STAR_WRAP) { /* +% -% *%: the operator, wrapping */
            b->as.binary.op = op->kind == TOK_PLUS_WRAP ? TOK_PLUS : op->kind == TOK_MINUS_WRAP ? TOK_MINUS : TOK_STAR;
            b->as.binary.wrap = true;
        }
        b->as.binary.left = left;
        b->as.binary.right = right;
        left = b;

        if (is_compare(op->kind) && is_compare(cur(p)->kind))
            error_tok(p, cur(p), "chained comparisons like a < b < c aren't supported; write a < b and b < c");
    }
}

static Expr *parse_expr(Parser *p);

/* An expression, or several separated by commas (a tuple without parentheses). */
static Expr *parse_value(Parser *p) {
    Expr *e = parse_expr(p);
    if (p->block_ended || !check(p, TOK_COMMA)) return e;
    Expr *tup = new_expr(p, EX_TUPLE, e->line, e->col);
    vec_push(&tup->as.list.items, e);
    while (accept(p, TOK_COMMA)) vec_push(&tup->as.list.items, parse_expr(p));
    return tup;
}

/* value except e: fallback, inside an expression: a value comprehension (the
   checker gives it a block with one statement, __exN = value except e:
   fallback, so every later pass handles it like the statement form). */
static Stmt *new_stmt(Parser *p, StmtKind kind, int line, int col);
static Expr *parse_except_expr(Parser *p, Expr *value) {
    Token *t = advance(p); /* except */
    Expr *e = new_expr(p, EX_COMP, t->line, t->col);
    e->as.comp.is_value = true;
    e->as.comp.elem = value;
    ExceptClause *ex = arena_new(p->arena, ExceptClause);
    ex->line = t->line;
    ex->col = t->col;
    if (check(p, TOK_IDENT) && peek_n(p, 1)->kind == TOK_COLON) ex->name = tok_name(advance(p));
    if (!expect(p, TOK_COLON, "':' after except (value except e: fallback)")) return value;
    Expr *fallback = parse_expr(p);
    Stmt *s = new_stmt(p, ST_EXPR, fallback->line, fallback->col);
    s->as.expr.expr = fallback;
    vec_push(&ex->body, s);
    e->as.comp.except = ex;
    return e;
}

static Expr *parse_expr(Parser *p) {
    Expr *e = parse_binary(p, PREC_OR);
    if (p->block_ended) return e;
    if (check(p, TOK_IF)) { /* a if cond else b */
        Token *t = advance(p);
        Expr *c = new_expr(p, EX_COND, t->line, t->col);
        c->as.cond.then = e;
        c->as.cond.cond = parse_binary(p, PREC_OR);
        if (expect(p, TOK_ELSE, "'else' in 'a if condition else b'"))
            c->as.cond.els = parse_expr(p);
        else
            c->as.cond.els = new_expr(p, EX_NONE, t->line, t->col);
        e = c;
    }
    if (p->nest > 0 && check(p, TOK_EXCEPT)) e = parse_except_expr(p, e);
    return e;
}

/* An expression where `except` belongs to it rather than to the statement. */
static Expr *parse_inner(Parser *p) {
    p->nest++;
    Expr *e = parse_expr(p);
    p->nest--;
    return e;
}

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

static void parse_statement(Parser *p, Block *out);

static void parse_block(Parser *p, Block *out) {
    if (accept(p, TOK_NEWLINE)) {
        if (!expect(p, TOK_INDENT, "an indented block")) return;
        while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF)) parse_statement(p, out);
        accept(p, TOK_DEDENT);
        return;
    }
    /* `if x: return 1` â€” one simple statement on the same line */
    Token *t = cur(p);
    if (t->kind == TOK_IF || t->kind == TOK_WHILE || t->kind == TOK_FOR) {
        error_tok(p, t, "put '%.*s' on its own line, in an indented block", t->length, t->start);
        return;
    }
    parse_statement(p, out);
}

static bool is_assign_op(TokenKind k) {
    switch (k) {
    case TOK_EQ: case TOK_PLUS_EQ: case TOK_MINUS_EQ: case TOK_STAR_EQ: case TOK_SLASH_EQ:
    case TOK_SLASHSLASH_EQ: case TOK_PERCENT_EQ: case TOK_AMP_EQ: case TOK_PIPE_EQ:
    case TOK_CARET_EQ: case TOK_SHL_EQ: case TOK_SHR_EQ:
        return true;
    default:
        return false;
    }
}

static void parse_block(Parser *p, Block *out);

/* except e: / except: after a statement whose value can fail */
static void parse_except(Parser *p, Stmt *s) {
    if (!check(p, TOK_EXCEPT)) return;
    Token *t = advance(p);
    ExceptClause *ex = arena_new(p->arena, ExceptClause);
    ex->line = t->line;
    ex->col = t->col;
    if (check(p, TOK_IDENT)) ex->name = tok_name(advance(p));
    if (!expect(p, TOK_COLON, "':' after except")) return;
    s->except = ex;
    parse_block(p, &ex->body);
}

/* a, b = value   /   var a, b = value  (the names are already known to be there) */
static Stmt *parse_unpack(Parser *p, bool is_var) {
    Token *start = cur(p);
    if (is_var) advance(p);
    bool parens = accept(p, TOK_LPAREN);
    Stmt *s = new_stmt(p, ST_UNPACK, start->line, start->col);
    s->as.unpack.is_var = is_var;
    do {
        Token *n = expect(p, TOK_IDENT, "a name to unpack into");
        if (!n) return NULL;
        vec_push(&s->as.unpack.names, tok_name(n));
        vec_push(&s->as.unpack.cols, n->col);
    } while (accept(p, TOK_COMMA));
    if (parens && !expect(p, TOK_RPAREN, "')' after the names")) return NULL;
    if (!expect(p, TOK_EQ, "'=' after the names")) return NULL;
    s->as.unpack.value = parse_value(p);
    return s;
}

static Stmt *parse_let(Parser *p, bool is_var) {
    Token *start = cur(p);
    if (is_var && peek_n(p, 1)->kind == TOK_IDENT && peek_n(p, 2)->kind == TOK_COMMA) return parse_unpack(p, true);
    if (is_var) advance(p);
    Token *name = expect(p, TOK_IDENT, "a variable name");
    if (!name) return NULL;
    Stmt *s = new_stmt(p, ST_LET, start->line, start->col);
    s->as.let.name = tok_name(name);
    s->as.let.name_line = name->line;
    s->as.let.name_col = name->col;
    s->as.let.is_var = is_var;
    if (accept(p, TOK_COLON)) s->as.let.ann = parse_type(p);
    if (!accept(p, TOK_EQ)) {
        error_tok(p, cur(p), "'%s' needs an initial value: write %s = ...", s->as.let.name,
                  s->as.let.name);
        return NULL;
    }
    s->as.let.init = parse_value(p);
    parse_except(p, s);
    return s;
}

/* Statements that fit on one line. */
static bool is_comparison(TokenKind k);
static Stmt *assert_compare(Parser *p, Token *t, Expr *call, Expr *cmp, int first, int last);

static Stmt *parse_simple(Parser *p) {
    Token *t = cur(p);
    switch (t->kind) {
    case TOK_PASS: {
        advance(p);
        Stmt *s = new_stmt(p, ST_PASS, t->line, t->col);
        if (t->length == 3) p->last_ellipsis = s; /* `...`, not `pass` */
        return s;
    }
    case TOK_BREAK:
        advance(p);
        return new_stmt(p, ST_BREAK, t->line, t->col);
    case TOK_CONTINUE:
        advance(p);
        return new_stmt(p, ST_CONTINUE, t->line, t->col);
    case TOK_RETURN: {
        advance(p);
        Stmt *s = new_stmt(p, ST_RETURN, t->line, t->col);
        if (!check(p, TOK_NEWLINE)) {
            p->nest++; /* return f() except e: fallback */
            s->as.ret.value = parse_value(p);
            p->nest--;
        }
        return s;
    }
    case TOK_VAR:
        return parse_let(p, true);
    case TOK_RAISE: {
        advance(p);
        Stmt *s = new_stmt(p, ST_RAISE, t->line, t->col);
        s->as.raise.value = parse_expr(p);
        return s;
    }
    case TOK_LPAREN: /* (a, b) = ... */
        if (peek_n(p, 1)->kind == TOK_IDENT && peek_n(p, 2)->kind == TOK_COMMA) {
            int k = 1;
            while (peek_n(p, k)->kind == TOK_IDENT && peek_n(p, k + 1)->kind == TOK_COMMA) k += 2;
            if (peek_n(p, k)->kind == TOK_IDENT && peek_n(p, k + 1)->kind == TOK_RPAREN && peek_n(p, k + 2)->kind == TOK_EQ)
                return parse_unpack(p, false);
        }
        break;
    case TOK_IDENT: {
        if (peek_n(p, 1)->kind == TOK_COLON) return parse_let(p, false); /* x: int = 5 */
        if (peek_n(p, 1)->kind == TOK_COMMA) { /* a, b = ... (names only; places go below) */
            int k = 0;
            while (peek_n(p, k)->kind == TOK_IDENT && peek_n(p, k + 1)->kind == TOK_COMMA) k += 2;
            if (peek_n(p, k)->kind == TOK_IDENT && (peek_n(p, k + 1)->kind == TOK_EQ || peek_n(p, k + 1)->kind == TOK_NEWLINE))
                return parse_unpack(p, false);
        }
        TokenKind nk = peek_n(p, 1)->kind;
        if (tok_name(t) == intern_cstr("assert") && nk != TOK_LPAREN && nk != TOK_NEWLINE && nk != TOK_DOT &&
            nk != TOK_LBRACKET && !is_assign_op(nk) && infix_prec(nk) == PREC_NONE) {
            /* assert cond   /   assert cond, "message": the call assert(cond, "message") */
            advance(p);
            Expr *name = new_expr(p, EX_NAME, t->line, t->col);
            name->as.name.name = tok_name(t);
            Expr *call = new_expr(p, EX_CALL, t->line, t->col);
            call->as.call.callee = name;
            Arg a = {0};
            int first = p->pos;
            a.value = parse_expr(p);
            a.line = a.value->line;
            a.col = a.value->col;
            if (!check(p, TOK_COMMA) && a.value && a.value->kind == EX_BINARY && is_comparison(a.value->as.binary.op))
                return assert_compare(p, t, call, a.value, first, p->pos - 1);
            vec_push(&call->as.call.args, a);
            if (accept(p, TOK_COMMA)) {
                Arg m = {0};
                m.value = parse_expr(p);
                m.line = m.value->line;
                m.col = m.value->col;
                vec_push(&call->as.call.args, m);
            }
            Stmt *s = new_stmt(p, ST_EXPR, t->line, t->col);
            s->as.expr.expr = call;
            return s;
        }
        break;
    }
    default:
        break;
    }

    Expr *e = parse_expr(p);
    if (check(p, TOK_COMMA) && (e->kind == EX_NAME || e->kind == EX_FIELD || e->kind == EX_INDEX)) {
        /* h[p], h[i] = h[i], h[p]: places to unpack into */
        Stmt *s = new_stmt(p, ST_UNPACK, e->line, e->col);
        vec_push(&s->as.unpack.targets, e);
        while (accept(p, TOK_COMMA)) {
            Expr *x = parse_expr(p);
            if (x->kind != EX_NAME && x->kind != EX_FIELD && x->kind != EX_INDEX)
                error_at(p, x->line, x->col, "can't assign to this; each target must be a name, a field or an element");
            vec_push(&s->as.unpack.targets, x);
        }
        if (!expect(p, TOK_EQ, "'=' after the targets")) return NULL;
        s->as.unpack.value = parse_value(p);
        return s;
    }
    Token *op = cur(p);
    if (is_assign_op(op->kind)) {
        advance(p);
        if (e->kind != EX_NAME && e->kind != EX_FIELD && e->kind != EX_INDEX)
            error_at(p, e->line, e->col, "can't assign to this; the left side must be a name or a field");
        Stmt *s = new_stmt(p, ST_ASSIGN, e->line, e->col);
        s->as.assign.target = e;
        s->as.assign.op = op->kind;
        if (op->kind != TOK_EQ) p->nest++; /* total += f() except: 0 (a block can't follow +=) */
        s->as.assign.value = parse_value(p);
        if (op->kind != TOK_EQ) p->nest--;
        parse_except(p, s);
        return s;
    }
    Stmt *s = new_stmt(p, ST_EXPR, e->line, e->col);
    s->as.expr.expr = e;
    parse_except(p, s);
    return s;
}

/* assert left == right (or != < <= > >=) without a message: on failure it
   says the condition as written and the value of each side that isn't a
   literal. Written as
       if true:
           __assert_left = left      (only a side that calls something:
           __assert_right = right     evaluated once, before the test)
           assert __assert_left == __assert_right, "<condition>\n  left:  {...}\n  right: {...}"
   the message being built only when the assertion fails. */
static bool is_comparison(TokenKind k) {
    return k == TOK_EQEQ || k == TOK_BANGEQ || k == TOK_LT || k == TOK_LE || k == TOK_GT || k == TOK_GE;
}
static bool assert_literal(const Expr *e) {
    switch (e->kind) {
    case EX_INT: case EX_FLOAT: case EX_BOOL: case EX_NONE: case EX_STRING: case EX_INTERP:
    case EX_LIST: case EX_DICT: case EX_TUPLE: case EX_LAMBDA: case EX_RANGE:
        return true;
    case EX_UNARY: return assert_literal(e->as.unary.operand);
    default: return false;
    }
}
static bool assert_plain(const Expr *e) { /* reading it again gives the same value */
    if (e->kind == EX_NAME) return true;
    if (e->kind == EX_FIELD) return assert_plain(e->as.field.object);
    return false;
}
static bool is_string_token(TokenKind k) {
    return k == TOK_STRING || k == TOK_RAW_STRING || k == TOK_INTERP_START || k == TOK_INTERP_MID || k == TOK_INTERP_END;
}
static Stmt *assert_compare(Parser *p, Token *t, Expr *call, Expr *cmp, int first, int last) {
    /* the condition's source text: from its first token to its last (the
       quotes of a string at either end included) */
    const char *b = p->toks[first].start, *e = p->toks[last].start + p->toks[last].length;
    if (is_string_token(p->toks[first].kind))
        while (b > p->toks[first].start - 3 && b[-1] != '\n' && *b != '"' && *b != '\'') b--;
    if (is_string_token(p->toks[last].kind) && (*e == '"' || *e == '\'')) e++;
    Stmt *blk = new_stmt(p, ST_IF, t->line, t->col);
    Expr *yes = new_expr(p, EX_BOOL, t->line, t->col);
    yes->as.bool_lit = true;
    vec_push(&blk->as.if_.conds, yes);
    Block body = {0};
    InterpPart head = {0};
    head.text = arena_strndup(p->arena, b, (size_t)(e - b));
    head.len = (int)(e - b);
    Expr *msg = new_expr(p, EX_INTERP, t->line, t->col);
    vec_push(&msg->as.interp.parts, head);
    Expr **sides[2] = {&cmp->as.binary.left, &cmp->as.binary.right};
    static const char *const vars[2] = {"__assert_left", "__assert_right"}, *const labels[2] = {"\n  left:  ", "\n  right: "};
    for (int i = 0; i < 2; i++) {
        Expr *s = *sides[i], *shown;
        if (!s || assert_literal(s)) continue;
        if (assert_plain(s)) {
            shown = clone_expression(p->arena, s);
        } else {
            Stmt *as = new_stmt(p, ST_ASSIGN, s->line, s->col);
            Expr *target = new_expr(p, EX_NAME, s->line, s->col);
            target->as.name.name = intern_cstr(vars[i]);
            as->as.assign.target = target;
            as->as.assign.op = TOK_EQ;
            as->as.assign.value = s;
            vec_push(&body, as);
            Expr *use = new_expr(p, EX_NAME, s->line, s->col);
            use->as.name.name = target->as.name.name;
            *sides[i] = use;
            shown = new_expr(p, EX_NAME, s->line, s->col);
            shown->as.name.name = target->as.name.name;
        }
        InterpPart label = {0}, value = {0};
        label.text = labels[i];
        label.len = (int)strlen(labels[i]);
        value.expr = shown;
        value.line = s->line;
        value.col = s->col;
        vec_push(&msg->as.interp.parts, label);
        vec_push(&msg->as.interp.parts, value);
    }
    Arg c = {0}, m = {0};
    c.value = cmp;
    c.line = cmp->line;
    c.col = cmp->col;
    m.value = msg;
    m.line = t->line;
    m.col = t->col;
    vec_push(&call->as.call.args, c);
    vec_push(&call->as.call.args, m);
    Stmt *as = new_stmt(p, ST_EXPR, t->line, t->col);
    as->as.expr.expr = call;
    vec_push(&body, as);
    vec_push(&blk->as.if_.blocks, body);
    return blk;
}

static Stmt *parse_if(Parser *p) {
    Token *t = advance(p); /* if */
    Stmt *s = new_stmt(p, ST_IF, t->line, t->col);
    for (;;) {
        vec_push(&s->as.if_.conds, parse_expr(p));
        if (!expect(p, TOK_COLON, "':' after the condition")) return NULL;
        Block b = {0};
        parse_block(p, &b);
        vec_push(&s->as.if_.blocks, b);
        if (!accept(p, TOK_ELIF)) break;
    }
    if (accept(p, TOK_ELSE)) {
        if (!expect(p, TOK_COLON, "':' after else")) return NULL;
        s->as.if_.has_else = true;
        parse_block(p, &s->as.if_.else_block);
    }
    return s;
}

static Stmt *parse_while(Parser *p) {
    Token *t = advance(p);
    Stmt *s = new_stmt(p, ST_WHILE, t->line, t->col);
    s->as.while_.cond = parse_expr(p);
    if (!expect(p, TOK_COLON, "':' after the condition")) return NULL;
    parse_block(p, &s->as.while_.body);
    return s;
}

static Stmt *parse_for(Parser *p) {
    Token *t = advance(p);
    bool parens = check(p, TOK_LPAREN) && peek_n(p, 1)->kind == TOK_IDENT && peek_n(p, 2)->kind == TOK_COMMA;
    if (parens) advance(p); /* for (i, x) in ... */
    Token *name = expect(p, TOK_IDENT, "a loop variable name");
    if (!name) return NULL;
    Stmt *s = new_stmt(p, ST_FOR, t->line, t->col);
    s->as.for_.var = tok_name(name);
    if (check(p, TOK_COMMA)) { /* for i, x in ... */
        vec_push(&s->as.for_.vars, tok_name(name));
        while (accept(p, TOK_COMMA)) {
            Token *n2 = expect(p, TOK_IDENT, "a loop variable name");
            if (!n2) return NULL;
            vec_push(&s->as.for_.vars, tok_name(n2));
        }
    }
    if (parens && !expect(p, TOK_RPAREN, "')' after the loop variables")) return NULL;
    s->as.for_.var_line = name->line;
    s->as.for_.var_col = name->col;
    if (!expect(p, TOK_IN, "'in'")) return NULL;
    s->as.for_.iter = parse_expr(p);
    if (!expect(p, TOK_COLON, "':'")) return NULL;
    parse_block(p, &s->as.for_.body);
    return s;
}

/* _   Circle(r, _)   Shape.Circle(r)   Empty   42   -1   "quit"   true */
static bool parse_pattern(Parser *p, Pattern *pat) {
    Token *t = cur(p);
    memset(pat, 0, sizeof *pat);
    pat->line = t->line;
    pat->col = t->col;
    if (t->kind == TOK_IDENT) {
        advance(p);
        const char *name = tok_name(t);
        if (name == intern_cstr("_")) {
            pat->kind = PAT_WILD;
            return true;
        }
        pat->kind = PAT_VARIANT;
        pat->variant = name;
        if (accept(p, TOK_DOT)) {
            Token *v = expect(p, TOK_IDENT, "a variant name");
            if (!v) return false;
            pat->qualifier = name;
            pat->variant = tok_name(v);
        }
        if (accept(p, TOK_LPAREN)) {
            pat->has_parens = true;
            if (!check(p, TOK_RPAREN)) {
                do {
                    bool is_var = accept(p, TOK_VAR); /* var name: changes the value where it is */
                    Token *b = expect(p, TOK_IDENT, "a name for the variant's value (or _)");
                    if (!b) return false;
                    vec_push(&pat->binds, tok_name(b));
                    vec_push(&pat->var_binds, is_var);
                } while (accept(p, TOK_COMMA));
            }
            if (!expect(p, TOK_RPAREN, "')' to close the pattern")) return false;
        }
        return true;
    }
    if (t->kind == TOK_INT || t->kind == TOK_FLOAT || t->kind == TOK_STRING || t->kind == TOK_RAW_STRING || t->kind == TOK_TRUE ||
        t->kind == TOK_FALSE || t->kind == TOK_MINUS) {
        pat->kind = PAT_LITERAL;
        pat->literal = parse_prefix(p);
        return true;
    }
    error_tok(p, t, "expected a pattern (a variant like Circle(r), a literal like 42, or _), found %s",
              describe(p, t));
    return false;
}

/* match x: with values for cases (x = match c: / Red: 1 / Blue: 2): a value
   comprehension holding the match statement, each case one expression
   statement (the checker turns them into assignments to a hidden variable) */
static Stmt *parse_match_cases(Parser *p, bool values);
static Expr *parse_match_value(Parser *p) {
    Token *t = cur(p);
    Expr *e = new_expr(p, EX_COMP, t->line, t->col);
    e->as.comp.is_value = true;
    int nest = p->nest;
    p->nest = 0;
    e->as.comp.match = parse_match_cases(p, true);
    p->nest = nest;
    p->block_ended = true;
    return e;
}

static Stmt *parse_match(Parser *p) { return parse_match_cases(p, false); }

static Stmt *parse_match_cases(Parser *p, bool values) {
    Token *t = advance(p); /* match */
    Stmt *s = new_stmt(p, ST_MATCH, t->line, t->col);
    s->as.match.subject = parse_expr(p);
    if (!expect(p, TOK_COLON, "':' after the value to match")) return NULL;
    if (!expect(p, TOK_NEWLINE, values ? "a new line after 'match ...:' (a match that gives a value ends its line)"
                                       : "a new line after 'match ...:'"))
        return NULL;
    if (!expect(p, TOK_INDENT, "indented cases")) return NULL;
    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF)) {
        p->panicking = false;
        int start = p->pos;
        MatchArm arm = {0};
        arm.line = cur(p)->line;
        arm.col = cur(p)->col;
        bool ok = true;
        do {
            Pattern pat;
            if (!parse_pattern(p, &pat)) {
                ok = false;
                break;
            }
            vec_push(&arm.patterns, pat);
        } while (accept(p, TOK_PIPE));
        if (ok && expect(p, TOK_COLON, "':' after the pattern")) {
            if (values) { /* Red: 1   /   _: raise "..." */
                Token *vt = cur(p);
                Stmt *v;
                if (vt->kind == TOK_RAISE) {
                    advance(p);
                    v = new_stmt(p, ST_RAISE, vt->line, vt->col);
                    v->as.raise.value = parse_expr(p);
                } else {
                    p->nest++;
                    Expr *x = parse_expr(p);
                    p->nest--;
                    v = new_stmt(p, ST_EXPR, x->line, x->col);
                    v->as.expr.expr = x;
                }
                vec_push(&arm.body, v);
                if (vt->kind == TOK_NEWLINE)
                    diag_note(p->diags, vt->line, vt->col, "in a match that gives a value, each case is one value on the same line: Red: 1");
                else if (!p->panicking && expect(p, TOK_NEWLINE, "end of line after the case's value"))
                    vec_push(&s->as.match.arms, arm);
            } else {
                parse_block(p, &arm.body);
                vec_push(&s->as.match.arms, arm);
            }
        }
        if (p->panicking) sync(p);
        if (p->pos == start) advance(p);
    }
    accept(p, TOK_DEDENT);
    return s;
}

static void parse_statement(Parser *p, Block *out) {
    p->panicking = false;
    p->block_ended = false;
    int start = p->pos;
    Token *t = cur(p);
    Stmt *s = NULL;
    bool compound = false;

    switch (t->kind) {
    case TOK_IF: s = parse_if(p); compound = true; break;
    case TOK_WHILE: s = parse_while(p); compound = true; break;
    case TOK_FOR: s = parse_for(p); compound = true; break;
    case TOK_MATCH: s = parse_match(p); compound = true; break;
    case TOK_WITH: { /* with arena: */
        advance(p);
        Token *what = cur(p);
        if (what->kind != TOK_IDENT || tok_name(what) != intern_cstr("arena")) {
            error_tok(p, what, "only 'with arena:' is supported (other with-blocks come later)");
            break;
        }
        advance(p);
        if (!expect(p, TOK_COLON, "':' after 'with arena'")) break;
        s = new_stmt(p, ST_ARENA, t->line, t->col);
        parse_block(p, &s->as.arena.body);
        compound = true;
        break;
    }
    case TOK_UNSAFE: /* unsafe: block */
        advance(p);
        if (!expect(p, TOK_COLON, "':' after 'unsafe'")) break;
        s = new_stmt(p, ST_UNSAFE, t->line, t->col);
        parse_block(p, &s->as.unsafe.body);
        compound = true;
        break;
    case TOK_DEFER: { /* defer stmt   /   defer: block */
        advance(p);
        s = new_stmt(p, ST_DEFER, t->line, t->col);
        if (accept(p, TOK_COLON)) {
            parse_block(p, &s->as.defer.body);
        } else {
            Stmt *inner = parse_simple(p);
            if (inner) vec_push(&s->as.defer.body, inner);
            if (!p->panicking) expect(p, TOK_NEWLINE, "end of line");
        }
        compound = true;
        break;
    }
    case TOK_FN:
        error_tok(p, t, "functions can't be declared inside functions; use a lambda (name = fn(x) => ...) or a top-level function");
        break;
    case TOK_STRUCT: case TOK_CONST: case TOK_IMPORT: case TOK_FROM: case TOK_ENUM:
    case TOK_INTERFACE: case TOK_AT:
        error_tok(p, t, "'%.*s' must be at the top level of the file, not inside a block", t->length, t->start);
        break;
    case TOK_INDENT:
        error_tok(p, t, "unexpected indentation");
        skip_block(p);
        p->panicking = false;
        return;
    case TOK_EXCEPT:
        error_tok(p, t, "except goes right after the call that can fail: value = f() except e: fallback (Messer has no try: blocks)");
        break;
    default:
        if (t->kind == TOK_IDENT && peek_n(p, 1)->kind == TOK_IDENT) { /* class A: / def f(): */
            const char *w = tok_name(t);
            if (w == intern_cstr("class")) {
                error_tok(p, t, "Messer has struct, not class: struct %.*s: with fields, then methods (fn ...) inside",
                          peek_n(p, 1)->length, peek_n(p, 1)->start);
                break;
            }
            if (w == intern_cstr("def")) {
                error_tok(p, t, "functions start with fn: fn %.*s(...):", peek_n(p, 1)->length, peek_n(p, 1)->start);
                break;
            }
            /* txt line = input() / int n = 0 (C, Java): the type goes after the name, if at all */
            TokenKind after = peek_n(p, 2)->kind;
            if (after == TOK_EQ || after == TOK_NEWLINE || after == TOK_EOF) {
                Token *n = peek_n(p, 1);
                error_tok(p, t, "Messer puts the type after the name, and it's usually inferred: write %.*s = ... "
                                "(or %.*s: %s = ...)",
                          n->length, n->start, n->length, n->start, w);
                break;
            }
        }
        if (t->kind == TOK_IDENT && peek_n(p, 1)->kind == TOK_LBRACKET) { /* list[int] xs = [] */
            int k = 1, depth = 0;
            for (;; k++) {
                TokenKind kk = peek_n(p, k)->kind;
                if (kk == TOK_LBRACKET) depth++;
                else if (kk == TOK_RBRACKET && --depth == 0) break;
                else if (kk == TOK_NEWLINE || kk == TOK_EOF) { k = 0; break; }
            }
            if (k && peek_n(p, k + 1)->kind == TOK_IDENT && peek_n(p, k + 2)->kind == TOK_EQ) {
                Token *n = peek_n(p, k + 1);
                error_tok(p, t, "Messer puts the type after the name: write %.*s: %.*s = ...", n->length, n->start,
                          (int)(peek_n(p, k)->start + peek_n(p, k)->length - t->start), t->start);
                break;
            }
        }
        p->block_ended = false;
        s = parse_simple(p);
        if (s && s->except) break; /* the except block already ended the line */
        if (p->block_ended) { /* x = match c: and its cases */
            p->block_ended = false;
            break;
        }
        if (s && !p->panicking && !check(p, TOK_NEWLINE))
            error_tok(p, cur(p), "expected end of line, found %s", describe(p, cur(p)));
        if (!p->panicking) accept(p, TOK_NEWLINE);
        break;
    }
    (void)compound;
    if (s) vec_push(out, s);
    if (p->panicking) sync(p);
    if (p->pos == start) advance(p); /* always make progress */
}

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

static FnDecl *parse_fn(Parser *p, StructDecl *owner, bool header_only) {
    advance(p); /* fn */
    Token *name = expect(p, TOK_IDENT, "a function name");
    if (!name) return NULL;
    FnDecl *fn = arena_new(p->arena, FnDecl);
    fn->mod = p->mod;
    fn->name = tok_name(name);
    fn->line = name->line;
    fn->col = name->col;
    fn->owner = owner;
    if (accept(p, TOK_LBRACKET)) { /* fn decode[T](...): type parameters, given at each call */
        do {
            Token *tp = expect(p, TOK_IDENT, "a type parameter name, as in fn first[T](xs: list[T]) -> T");
            if (!tp) return NULL;
            vec_push(&fn->type_params, tok_name(tp));
        } while (accept(p, TOK_COMMA));
        if (!expect(p, TOK_RBRACKET, "']' after the type parameters")) return NULL;
    }

    if (!expect(p, TOK_LPAREN, "'(' after the function name")) return NULL;
    if (!check(p, TOK_RPAREN)) {
        do {
            if (check(p, TOK_RPAREN)) break;
            Param prm = {0};
            prm.is_var = accept(p, TOK_VAR);
            Token *pn = expect(p, TOK_IDENT, "a parameter name");
            if (!pn) return NULL;
            prm.name = tok_name(pn);
            prm.line = pn->line;
            prm.col = pn->col;
            if (prm.name == intern_cstr("self")) {
                error_tok(p, pn, "'self' is implicit in methods; leave it out of the parameter list");
                return NULL;
            }
            if (accept(p, TOK_COLON)) prm.type_expr = parse_type(p);
            if (accept(p, TOK_EQ)) prm.default_value = parse_expr(p);
            vec_push(&fn->params, prm);
        } while (accept(p, TOK_COMMA));
    }
    if (!expect(p, TOK_RPAREN, "')' after the parameters")) return NULL;
    if (accept(p, TOK_ARROW)) {
        Token *rt = cur(p);
        /* -> none / -> None (Python) / -> void (C): returning nothing is written without -> */
        if (rt->kind == TOK_NONE || (rt->kind == TOK_IDENT && (tok_name(rt) == intern_cstr("None") ||
                                                              tok_name(rt) == intern_cstr("void")))) {
            error_tok(p, rt, "a function that returns nothing has no '->': write fn %s(...):"
                             "  (one that may return nothing returns T?, as in -> txt?, and says return none)",
                      fn->name);
            return NULL;
        }
        fn->ret_expr = parse_type(p);
    }
    if (header_only) { /* interface methods: a signature, no body */
        if (check(p, TOK_COLON)) {
            error_tok(p, cur(p), "interface methods have no body; end the line after the signature");
            return NULL;
        }
        expect(p, TOK_NEWLINE, "end of line after the method signature");
        return fn;
    }
    if (!expect(p, TOK_COLON, "':' to start the function body")) return NULL;

    p->fn_depth++;
    parse_block(p, &fn->body);
    p->fn_depth--;
    if (fn->ret_expr && fn->body.len == 1 && fn->body.items[0] == p->last_ellipsis) {
        /* fn f() -> int: ...   a stub: it compiles, and calling it stops the program
           (assert false, "..."), until the body is written */
        Stmt *dots = fn->body.items[0];
        Expr *name = new_expr(p, EX_NAME, dots->line, dots->col);
        name->as.name.name = intern_cstr("assert");
        Expr *call = new_expr(p, EX_CALL, dots->line, dots->col);
        call->as.call.callee = name;
        Arg cond = {0}, msg = {0};
        cond.value = new_expr(p, EX_BOOL, dots->line, dots->col);
        cond.value->as.bool_lit = false;
        msg.value = new_expr(p, EX_STRING, dots->line, dots->col);
        char *text = arena_alloc(p->arena, strlen(fn->name) + 64);
        sprintf(text, "%s isn't written yet (its body is ...)", fn->name);
        msg.value->as.str.bytes = text;
        msg.value->as.str.len = (int)strlen(text);
        cond.line = msg.line = dots->line;
        cond.col = msg.col = dots->col;
        vec_push(&call->as.call.args, cond);
        vec_push(&call->as.call.args, msg);
        Stmt *s = new_stmt(p, ST_EXPR, dots->line, dots->col);
        s->as.expr.expr = call;
        fn->body.items[0] = s;
    }
    if (fn->body.len && fn->body.items[0]->kind == ST_EXPR && fn->body.items[0]->as.expr.expr &&
        fn->body.items[0]->as.expr.expr->kind == EX_STRING) /* the checker makes the statement a pass */
        fn->doc = fn->body.items[0]->as.expr.expr->as.str.bytes;
    return fn;
}

static void parse_decorators(Parser *p, NameList *out) {
    while (check(p, TOK_AT)) {
        advance(p);
        Token *name = expect(p, TOK_IDENT, "a decorator name after '@'");
        if (!name) return;
        vec_push(out, tok_name(name));
        if (!expect(p, TOK_NEWLINE, "end of line after the decorator")) return;
    }
}

static StructDecl *parse_struct(Parser *p) {
    advance(p); /* struct */
    Token *name = expect(p, TOK_IDENT, "a struct name");
    if (!name) return NULL;
    StructDecl *sd = arena_new(p->arena, StructDecl);
    sd->mod = p->mod;
    sd->name = tok_name(name);
    sd->line = name->line;
    sd->col = name->col;
    if (accept(p, TOK_LBRACKET)) { /* struct Heap[T]: generic, made per use */
        do {
            Token *tp = expect(p, TOK_IDENT, "a type parameter name, as in struct Box[T]:");
            if (!tp) return NULL;
            vec_push(&sd->type_params, tok_name(tp));
        } while (accept(p, TOK_COMMA));
        if (!expect(p, TOK_RBRACKET, "']' after the type parameters")) return NULL;
    }
    if (!expect(p, TOK_COLON, "':' after the struct name")) return NULL;
    if (!expect(p, TOK_NEWLINE, "a new line after 'struct ...:'")) return NULL;
    if (!expect(p, TOK_INDENT, "indented fields and methods")) return NULL;

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF)) {
        p->panicking = false;
        int start = p->pos;
        Token *t = cur(p);
        if (t->kind == TOK_FN || t->kind == TOK_AT) {
            NameList decos = {0};
            parse_decorators(p, &decos);
            if (!p->panicking && check(p, TOK_FN)) {
                FnDecl *m = parse_fn(p, sd, false);
                if (m) {
                    m->decorators = decos;
                    vec_push(&sd->methods, m);
                }
            } else if (!p->panicking) {
                error_tok(p, cur(p), "expected 'fn' after decorators");
            }
        } else if (t->kind == TOK_PASS) {
            advance(p);
            expect(p, TOK_NEWLINE, "end of line");
        } else if ((t->kind == TOK_STRING || t->kind == TOK_RAW_STRING) && !sd->doc && !sd->fields.len && !sd->methods.len) {
            Expr *d = parse_expr(p); /* """docstring""" */
            if (d && d->kind == EX_STRING) sd->doc = d->as.str.bytes;
            expect(p, TOK_NEWLINE, "end of line after the docstring");
        } else if (t->kind == TOK_IDENT) {
            advance(p);
            Field f = {0};
            f.name = tok_name(t);
            f.line = t->line;
            f.col = t->col;
            if (expect(p, TOK_COLON, "':' and a type after the field name")) {
                f.type_expr = parse_type(p);
                if (accept(p, TOK_EQ)) f.default_value = parse_expr(p);
                if (expect(p, TOK_NEWLINE, "end of line after the field")) vec_push(&sd->fields, f);
            }
        } else {
            error_tok(p, t, "expected a field (name: type) or a method (fn ...) in struct %s, found %s",
                      sd->name, describe(p, t));
        }
        if (p->panicking) sync(p);
        if (p->pos == start) advance(p);
    }
    accept(p, TOK_DEDENT);
    return sd;
}

static IfaceDecl *parse_interface(Parser *p) {
    advance(p); /* interface */
    Token *name = expect(p, TOK_IDENT, "an interface name");
    if (!name) return NULL;
    IfaceDecl *id = arena_new(p->arena, IfaceDecl);
    id->mod = p->mod;
    id->name = tok_name(name);
    id->line = name->line;
    id->col = name->col;
    if (!expect(p, TOK_COLON, "':' after the interface name")) return NULL;
    if (!expect(p, TOK_NEWLINE, "a new line after 'interface ...:'")) return NULL;
    if (!expect(p, TOK_INDENT, "indented method signatures")) return NULL;
    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF)) {
        p->panicking = false;
        int start = p->pos;
        Token *t = cur(p);
        if (t->kind == TOK_FN) {
            FnDecl *m = parse_fn(p, NULL, true);
            if (m) vec_push(&id->methods, m);
        } else if (t->kind == TOK_PASS) {
            advance(p);
            expect(p, TOK_NEWLINE, "end of line");
        } else {
            error_tok(p, t, "expected a method signature (fn name(...) -> type) in interface %s, found %s", id->name,
                      describe(p, t));
        }
        if (p->panicking) sync(p);
        if (p->pos == start) advance(p);
    }
    accept(p, TOK_DEDENT);
    return id;
}

static EnumDecl *parse_enum(Parser *p) {
    advance(p); /* enum */
    Token *name = expect(p, TOK_IDENT, "an enum name");
    if (!name) return NULL;
    EnumDecl *ed = arena_new(p->arena, EnumDecl);
    ed->mod = p->mod;
    ed->name = tok_name(name);
    ed->line = name->line;
    ed->col = name->col;
    if (!expect(p, TOK_COLON, "':' after the enum name")) return NULL;
    if (!expect(p, TOK_NEWLINE, "a new line after 'enum ...:'")) return NULL;
    if (!expect(p, TOK_INDENT, "indented variants")) return NULL;

    while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF)) {
        p->panicking = false;
        int start = p->pos;
        Token *t = cur(p);
        if (t->kind == TOK_IDENT) {
            advance(p);
            Variant v = {0};
            v.name = tok_name(t);
            v.line = t->line;
            v.col = t->col;
            if (accept(p, TOK_LPAREN) && !check(p, TOK_RPAREN)) {
                do {
                    Token *fname = expect(p, TOK_IDENT, "a field name");
                    if (!fname) break;
                    Field f = {0};
                    f.name = tok_name(fname);
                    f.line = fname->line;
                    f.col = fname->col;
                    if (!expect(p, TOK_COLON, "':' and a type, e.g. Circle(r: float)")) break;
                    f.type_expr = parse_type(p);
                    vec_push(&v.fields, f);
                } while (accept(p, TOK_COMMA));
                expect(p, TOK_RPAREN, "')'");
            } else if (check(p, TOK_RPAREN)) {
                advance(p);
            }
            if (!p->panicking && expect(p, TOK_NEWLINE, "end of line after the variant")) vec_push(&ed->variants, v);
        } else if (t->kind == TOK_PASS) {
            advance(p);
            expect(p, TOK_NEWLINE, "end of line");
        } else if (t->kind == TOK_FN) {
            error_tok(p, t, "enums can't have methods yet; write a function that takes the enum and uses match");
        } else {
            error_tok(p, t, "expected a variant (e.g. Circle(r: float) or Empty) in enum %s, found %s", ed->name,
                      describe(p, t));
        }
        if (p->panicking) sync(p);
        if (p->pos == start) advance(p);
    }
    accept(p, TOK_DEDENT);
    return ed;
}

/* import geometry [as geo]   /   from geometry import Circle, area as surface
   import game.physics: the file game/physics.msr (see loader.c), used as
   physics (the last part) unless named with 'as' */
static void parse_import(Parser *p, ModuleInfo *mi) {
    Token *t = advance(p);
    ImportDecl im = {0};
    im.line = t->line;
    im.col = t->col;
    im.is_from = t->kind == TOK_FROM;
    Token *name = expect(p, TOK_IDENT, "a module name");
    if (!name) return;
    StrBuf path = {0};
    sb_printf(&path, "%.*s", name->length, name->start);
    const char *last = tok_name(name);
    while (accept(p, TOK_DOT)) {
        Token *part = expect(p, TOK_IDENT, "a module name after '.' (import folder.module)");
        if (!part) {
            sb_free(&path);
            return;
        }
        sb_printf(&path, ".%.*s", part->length, part->start);
        last = tok_name(part);
    }
    im.module = intern(sb_cstr(&path), path.len);
    sb_free(&path);
    im.alias = last;
    if (im.is_from) {
        if (!expect(p, TOK_IMPORT, "'import' after 'from <module>'")) return;
        if (accept(p, TOK_STAR)) { /* from random import *: every public name */
            im.star = true;
        } else do {
            Token *n = expect(p, TOK_IDENT, "a name to import");
            if (!n) return;
            vec_push(&im.names, tok_name(n));
            vec_push(&im.name_cols, n->col);
            const char *local = tok_name(n);
            if (accept(p, TOK_AS)) { /* from text import pad_left as pad */
                Token *alias = expect(p, TOK_IDENT, "a name after 'as'");
                if (!alias) return;
                local = tok_name(alias);
            }
            vec_push(&im.locals, local);
        } while (accept(p, TOK_COMMA));
    } else if (accept(p, TOK_AS)) {
        Token *alias = expect(p, TOK_IDENT, "a name after 'as'");
        if (!alias) return;
        im.alias = tok_name(alias);
    }
    if (!expect(p, TOK_NEWLINE, "end of line after the import")) return;
    vec_push(&mi->imports, im);
}

static ConstDecl *parse_const(Parser *p) {
    advance(p); /* const */
    Token *name = expect(p, TOK_IDENT, "a constant name");
    if (!name) return NULL;
    ConstDecl *c = arena_new(p->arena, ConstDecl);
    c->mod = p->mod;
    c->name = tok_name(name);
    c->line = name->line;
    c->col = name->col;
    if (accept(p, TOK_COLON)) c->ann = parse_type(p);
    if (!expect(p, TOK_EQ, "'=' and a value")) return NULL;
    c->value = parse_expr(p);
    if (!expect(p, TOK_NEWLINE, "end of line")) return NULL;
    return c;
}

bool parse_module(const Source *src, Arena *arena, Diags *diags, Module *out, ModuleInfo *mi) {
    int errors_before = diags->errors;

    /* Lex everything up front: simple lookahead, and lexer errors in order. */
    static Lexer L;
    lexer_init(&L, src->text, src->len);
    TokenList toks = {0};
    for (;;) {
        Token t = lexer_next(&L);
        vec_push(&toks, t);
        if (t.kind == TOK_EOF) break;
    }
    int nerr = L.error_count < LEXER_MAX_ERRORS ? L.error_count : LEXER_MAX_ERRORS;
    for (int i = 0; i < nerr; i++) diag_error(diags, L.errors[i].line, L.errors[i].col, "%s", L.errors[i].msg);

    Parser P = {0};
    Parser *p = &P;
    p->toks = toks.items;
    p->count = toks.len;
    p->arena = arena;
    p->diags = diags;
    p->mod = mi;

    FnDecl *explicit_main = NULL;
    Block script = {0};
    int script_line = 0;
    while (!check(p, TOK_EOF)) {
        p->panicking = false;
        int start = p->pos;
        Token *t = cur(p);
        switch (t->kind) {
        case TOK_FN:
        case TOK_AT: {
            NameList decos = {0};
            parse_decorators(p, &decos);
            if (p->panicking) break;
            if (!check(p, TOK_FN)) {
                error_tok(p, cur(p), "expected 'fn' after decorators");
                break;
            }
            FnDecl *fn = parse_fn(p, NULL, false);
            if (!fn) break;
            fn->decorators = decos;

            vec_push(&out->fns, fn);
            if (fn->name == intern_cstr("main") && mi->is_root) explicit_main = fn;
            break;
        }
        case TOK_EXTERN: { /* extern fn sqrt(x: float) -> float   /   extern "c_name" fn ... */
            advance(p);
            const char *c_name = NULL;
            if (check(p, TOK_STRING)) {
                Token *s = advance(p);
                c_name = arena_strndup(arena, s->start, (size_t)s->length);
            }
            if (!check(p, TOK_FN)) {
                error_tok(p, cur(p), "expected 'fn' after extern");
                break;
            }
            FnDecl *fn = parse_fn(p, NULL, true);
            if (!fn) break;
            fn->is_extern = true;
            fn->c_name = c_name ? c_name : fn->name;
            vec_push(&out->fns, fn);
            break;
        }
        case TOK_STRUCT: {
            StructDecl *sd = parse_struct(p);
            if (sd) vec_push(&out->structs, sd);
            break;
        }
        case TOK_CONST: {
            ConstDecl *c = parse_const(p);
            if (c) vec_push(&out->consts, c);
            break;
        }
        case TOK_IMPORT:
        case TOK_FROM:
            parse_import(p, mi);
            break;
        case TOK_ENUM: {
            EnumDecl *ed = parse_enum(p);
            if (ed) vec_push(&out->enums, ed);
            break;
        }
        case TOK_INTERFACE: {
            IfaceDecl *id = parse_interface(p);
            if (id) vec_push(&out->ifaces, id);
            break;
        }
        case TOK_INDENT:
            error_tok(p, t, "unexpected indentation");
            skip_block(p);
            p->panicking = false;
            break;
        default:
            if ((t->kind == TOK_STRING || t->kind == TOK_RAW_STRING) && p->pos + 1 < p->count &&
                (p->toks[p->pos + 1].kind == TOK_NEWLINE || p->toks[p->pos + 1].kind == TOK_EOF)) {
                advance(p); /* a string on its own line at the top: the file's docstring (or a comment) */
                advance(p);
                break;
            }
            if (!mi->is_root) {
                error_tok(p, t, "an imported module can only declare things (fn, struct, enum, interface, const); put this code in a function");
                break;
            }
            if (script.len == 0) script_line = t->line;
            parse_statement(p, &script);
            break;
        }
        if (p->panicking) sync(p);
        if (p->pos == start) advance(p);
    }

    if (explicit_main && script.len > 0) {
        diag_error(diags, script_line, 1, "top-level statements can't be mixed with 'fn main'; move them into main");
    }
    if (explicit_main) {
        out->main = explicit_main;
    } else if (script.len > 0) {
        FnDecl *m = arena_new(arena, FnDecl);
        m->mod = mi;
        m->name = intern_cstr("main");
        m->line = script_line;
        m->col = 1;
        m->is_script = true;
        m->body = script;
        out->main = m;
        out->script = script;
        out->script_line = script_line;
    }

    vec_free(&toks); /* tokens point into the source, not this array */
    return diags->errors == errors_before;
}
