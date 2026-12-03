/*
 * messer fmt: one layout for Messer code.
 *
 * It keeps the lines where they are and changes only the spacing: four
 * spaces per block, one space around binary operators and after commas and
 * colons, none inside brackets or before a call's parenthesis, `f(x=1)` for
 * keyword arguments, two spaces before a trailing comment, no trailing
 * whitespace, at most two blank lines in a row (one inside a block), one
 * newline at the end. Strings (with their interpolations) and comments are
 * kept exactly as written.
 *
 * Safety: the result is lexed again and must give the same tokens as the
 * original, in the same blocks; otherwise the file is left as it is.
 */

#include "fmt.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "common.h"
#include "lexer.h"
#include "parser.h"

typedef struct {
    TokenKind kind;
    const char *s, *e; /* the source text (a string: with its quotes and r) */
    int line, end_line;
    int col0;          /* 0-based column of s */
    int depth;         /* block depth of the line it's in */
    bool first;        /* first of its logical line */
    bool unary;        /* an operator used as a prefix: -x, ~x, &x, *x, !x */
    bool glued;        /* nothing between it and the atom before it in the source */
    char ctx;          /* the innermost open bracket around it: '(', '[' (a list), 'i' (an index: xs[...]), '{' or 0 */
    bool def_parens;   /* ctx '(' is a function's parameter list */
} Atom;

typedef Vec(Token) Toks;
typedef Vec(Atom) AtomList;
typedef Vec(const char *) LineList;
typedef Vec(char *) PathList;

static bool lex_all(const char *src, size_t n, Toks *out) {
    static Lexer L;
    lexer_init(&L, src, n);
    for (;;) {
        Token t = lexer_next(&L);
        vec_push(out, t);
        if (t.kind == TOK_EOF) break;
    }
    return L.error_count == 0;
}

static bool is_value_kw(TokenKind k) { return k == TOK_TRUE || k == TOK_FALSE || k == TOK_NONE; }
static bool is_string_kind(TokenKind k) { return k == TOK_STRING || k == TOK_RAW_STRING || k == TOK_INTERP_START; }
static bool is_operator(TokenKind k) {
    switch (k) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_STARSTAR: case TOK_SLASH: case TOK_SLASHSLASH:
    case TOK_PERCENT: case TOK_AMP: case TOK_PIPE: case TOK_CARET: case TOK_TILDE: case TOK_SHL: case TOK_SHR:
    case TOK_PLUS_WRAP: case TOK_MINUS_WRAP: case TOK_STAR_WRAP: case TOK_EQ: case TOK_EQEQ: case TOK_BANGEQ:
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: case TOK_PLUS_EQ: case TOK_MINUS_EQ: case TOK_STAR_EQ:
    case TOK_SLASH_EQ: case TOK_SLASHSLASH_EQ: case TOK_PERCENT_EQ: case TOK_AMP_EQ: case TOK_PIPE_EQ:
    case TOK_CARET_EQ: case TOK_SHL_EQ: case TOK_SHR_EQ: case TOK_QQ: case TOK_ARROW: case TOK_FAT_ARROW:
    case TOK_DOTDOT: case TOK_DOTDOTEQ:
        return true;
    default:
        return false;
    }
}

/* the space between two atoms on one line */
static const char *space(const Atom *p, const Atom *c) {
    TokenKind P = p->kind, C = c->kind;
    if (C == TOK_COMMA || C == TOK_RPAREN || C == TOK_RBRACKET || C == TOK_RBRACE || C == TOK_DOT || C == TOK_QDOT ||
        C == TOK_COLON || C == TOK_QUESTION)
        return "";
    if (C == TOK_BANG && (P == TOK_IDENT || P == TOK_RBRACKET || P == TOK_RPAREN || P == TOK_QUESTION)) return ""; /* int! */
    if (P == TOK_IDENT && is_string_kind(C) && c->glued) return ""; /* f"..." (not Messer, but kept as written: the checker explains it) */
    if (P == TOK_LPAREN || P == TOK_LBRACKET || P == TOK_LBRACE || P == TOK_DOT || P == TOK_QDOT || P == TOK_AT) return "";
    if (p->unary) return "";
    if (P == TOK_COLON) return c->ctx == 'i' ? "" : " "; /* xs[1:3], but x: int, {k: v} and [f(x) except: 0 ...] */
    if (C == TOK_DOTDOT || C == TOK_DOTDOTEQ || P == TOK_DOTDOT || P == TOK_DOTDOTEQ) return ""; /* 0..n */
    if ((C == TOK_EQ && c->ctx == '(' && !c->def_parens) || (P == TOK_EQ && p->ctx == '(' && !p->def_parens)) return ""; /* f(x=1) */
    if (C == TOK_LPAREN && P == TOK_IDENT && !c->glued && p->e - p->s == 6 && !memcmp(p->s, "assert", 6)) return " "; /* assert (x) */
    if (C == TOK_LPAREN || C == TOK_LBRACKET) /* f(x), xs[i], list[int], fn(x) => ... */
        return P == TOK_IDENT || P == TOK_RPAREN || P == TOK_RBRACKET || P == TOK_FN || is_string_kind(P) || P == TOK_QUESTION ? "" : " ";
    return " ";
}

/* source position of a token's first character (a string's opening quote, or its r) */
static const char *tok_start(const char *const *line_starts, const Token *t) { return line_starts[t->line - 1] + t->col - 1; }

static int count_lines(const char *s, const char *e) {
    int n = 0;
    for (; s < e; s++) n += *s == '\n';
    return n;
}

/* Builds the atoms of src. False if it doesn't lex cleanly. */
static bool make_atoms(const char *src, size_t n, AtomList *atoms, LineList *lines) {
    /* the lexer's columns on the first line start after a byte order mark */
    vec_push(lines, n >= 3 && !memcmp(src, "\xEF\xBB\xBF", 3) ? src + 3 : src);
    for (size_t i = 0; i < n; i++)
        if (src[i] == '\n') vec_push(lines, src + i + 1);
    Toks toks = {0};
    if (!lex_all(src, n, &toks)) {
        vec_free(&toks);
        return false;
    }
    int depth = 0;
    bool first = true;
    struct Br {
        char ch;
        bool def;
    } stack[512];
    int sp = 0;
    TokenKind line_kw[2] = {TOK_EOF, TOK_EOF}; /* the logical line's first two kinds (fn / extern fn) */
    for (int i = 0; i < toks.len; i++) {
        Token *t = &toks.items[i];
        if (t->kind == TOK_EOF) break;
        if (t->kind == TOK_INDENT) { depth++; continue; }
        if (t->kind == TOK_DEDENT) { depth--; continue; }
        if (t->kind == TOK_NEWLINE) { first = true; continue; }
        Atom a = {0};
        a.kind = t->kind;
        a.line = t->line;
        a.s = tok_start(lines->items, t);
        a.e = t->start + t->length;
        if (t->kind == TOK_STRING || t->kind == TOK_RAW_STRING) {
            int quotes = (int)(t->start - a.s) - (t->kind == TOK_RAW_STRING ? 1 : 0);
            a.e = t->start + t->length + quotes;
        } else if (t->kind == TOK_INTERP_START) { /* the whole string, with what's interpolated, as one atom */
            int quotes = (int)(t->start - a.s), nest = 1;
            while (nest > 0 && i + 1 < toks.len) {
                Token *u = &toks.items[++i];
                if (u->kind == TOK_INTERP_START) nest++;
                else if (u->kind == TOK_INTERP_END) nest--;
                if (u->kind == TOK_EOF) break;
                if (nest == 0) a.e = u->start + u->length + quotes;
            }
            a.kind = TOK_STRING;
        }
        a.end_line = a.line + count_lines(a.s, a.e);
        a.col0 = t->col - 1;
        a.depth = depth;
        a.first = first;
        if (first) {
            line_kw[0] = t->kind;
            line_kw[1] = i + 1 < toks.len ? toks.items[i + 1].kind : TOK_EOF;
        }
        first = false;
        a.ctx = sp ? stack[sp - 1].ch : 0;
        a.def_parens = sp && stack[sp - 1].def;
        const Atom *prev = atoms->len ? &atoms->items[atoms->len - 1] : NULL;
        a.glued = prev && prev->e == a.s;
        /* an operator that doesn't follow a value is a prefix */
        bool after_value = prev && !a.first &&
                           (prev->kind == TOK_IDENT || prev->kind == TOK_INT || prev->kind == TOK_FLOAT || is_string_kind(prev->kind) ||
                            prev->kind == TOK_STRING || prev->kind == TOK_RPAREN || prev->kind == TOK_RBRACKET || prev->kind == TOK_RBRACE ||
                            is_value_kw(prev->kind) || prev->kind == TOK_QUESTION || (prev->kind == TOK_BANG && !prev->unary));
        if ((is_operator(a.kind) || a.kind == TOK_BANG) && a.kind != TOK_EQ && !after_value &&
            (a.kind == TOK_MINUS || a.kind == TOK_PLUS || a.kind == TOK_TILDE || a.kind == TOK_AMP || a.kind == TOK_STAR ||
             a.kind == TOK_STARSTAR || a.kind == TOK_BANG))
            a.unary = true;
        if (a.kind == TOK_LPAREN || a.kind == TOK_LBRACKET || a.kind == TOK_LBRACE) {
            bool def = false;
            if (a.kind == TOK_LPAREN) /* fn name(...) / fn name[T](...) at the line's level, or fn(...) => */
                def = (prev && prev->kind == TOK_FN) ||
                      (sp == 0 && (line_kw[0] == TOK_FN || (line_kw[0] == TOK_EXTERN && line_kw[1] == TOK_FN)));
            bool index = a.kind == TOK_LBRACKET && prev && !a.first &&
                         (prev->kind == TOK_IDENT || prev->kind == TOK_RPAREN || prev->kind == TOK_RBRACKET || is_string_kind(prev->kind) ||
                          prev->kind == TOK_QUESTION);
            if (sp < 512) stack[sp].ch = (char)(a.kind == TOK_LPAREN ? '(' : a.kind == TOK_LBRACKET ? (index ? 'i' : '[') : '{'), stack[sp].def = def;
            sp++;
        } else if ((a.kind == TOK_RPAREN || a.kind == TOK_RBRACKET || a.kind == TOK_RBRACE) && sp > 0) {
            sp--;
        }
        vec_push(atoms, a);
    }
    vec_free(&toks);
    return true;
}

/* the comment on line `line` after position from (NULL: none) */
static const char *comment_on(const LineList *lines, const char *src_end, int line, const char *from, const char **end) {
    const char *ls = lines->items[line - 1];
    const char *le = line < lines->len ? lines->items[line] : src_end;
    const char *p = from && from > ls ? from : ls;
    for (; p < le && *p != '\n'; p++)
        if (*p == '#') {
            const char *e = p;
            while (e < le && *e != '\n') e++;
            if (e > p && e[-1] == '\r') e--; /* (a comment is kept exactly: tests read text from them) */
            *end = e;
            return p;
        }
    return NULL;
}

static int line_indent_cols(const char *ls) {
    int c = 0;
    for (; *ls == ' ' || *ls == '\t'; ls++) c += *ls == '\t' ? 4 : 1;
    return c;
}

static void put_indent(StrBuf *o, int n) {
    for (int i = 0; i < n; i++) sb_putc(o, ' ');
}

/* The formatted text, or NULL if src doesn't lex. */
static char *format_text(const char *src, size_t n) {
    AtomList atoms = {0};
    LineList lines = {0};
    if (!make_atoms(src, n, &atoms, &lines)) {
        vec_free(&atoms);
        vec_free(&lines);
        return NULL;
    }
    const char *nl = memchr(src, '\r', n) && strstr(src, "\r\n") ? "\r\n" : "\n";
    const char *src_end = src + n;
    StrBuf o = {0};
    if (n >= 3 && !memcmp(src, "\xEF\xBB\xBF", 3)) sb_puts(&o, "\xEF\xBB\xBF");
    int cur_line = 0;   /* the source line the output is on (0: none yet) */
    const char *last_end = NULL;
    int blanks = 0;     /* blank lines waiting */
    bool any = false;   /* something written */
    int stmt_col = 0, stmt_indent = 0; /* the logical line's first atom: its column, and its new indent */
    int prev_col = 0, prev_indent = 0; /* the last code line's first column and new indent */

    for (int i = 0; i <= atoms.len; i++) {
        Atom *a = i < atoms.len ? &atoms.items[i] : NULL;
        if (a && cur_line && a->line <= cur_line) { /* same line */
            sb_puts(&o, space(&atoms.items[i - 1], a));
            sb_putn(&o, a->s, (size_t)(a->e - a->s));
            cur_line = a->end_line;
            last_end = a->e;
            continue;
        }
        /* end of a line: its comment */
        if (cur_line) {
            const char *ce, *c = comment_on(&lines, src_end, cur_line, last_end, &ce);
            if (c) { /* two spaces before it, or the gap it had if wider (comments lined up stay lined up) */
                int gap = 0;
                for (const char *g = c; g > last_end && (g[-1] == ' ' || g[-1] == '\t'); g--) gap++;
                put_indent(&o, gap > 2 ? gap : 2);
                sb_putn(&o, c, (size_t)(ce - c));
            }
            sb_puts(&o, nl);
        }
        /* where the next line goes */
        int indent = 0;
        if (a) {
            if (a->first) {
                indent = 4 * a->depth;
                stmt_col = a->col0;
                stmt_indent = indent;
            } else {
                indent = stmt_indent + (a->col0 > stmt_col ? a->col0 - stmt_col : 0);
            }
        }
        /* the lines in between: blank, or comments */
        int last = a ? a->line : lines.len + 1;
        for (int ln = cur_line + 1; ln < last && ln <= lines.len; ln++) {
            const char *ce, *c = comment_on(&lines, src_end, ln, NULL, &ce);
            if (!c) {
                blanks++;
                continue;
            }
            if (any && blanks) {
                int keep = (a && !a->first) || (a && a->depth > 0) ? 1 : 2;
                for (int k = 0; k < (blanks < keep ? blanks : keep); k++) sb_puts(&o, nl);
            }
            blanks = 0;
            int ccol = line_indent_cols(lines.items[ln - 1]);
            /* a comment hanging under the line before keeps that line's indent,
               or the next line's when that's deeper (where a second run would
               put it: formatting twice changes nothing) */
            int hang = prev_indent > indent ? prev_indent : indent;
            int cind = !a ? (ccol >= prev_col && any ? prev_indent : 0)
                       : (any && ccol >= prev_col && ccol > (a->first ? a->col0 : stmt_col) ? hang : indent);
            put_indent(&o, cind);
            sb_putn(&o, c, (size_t)(ce - c));
            sb_puts(&o, nl);
            any = true;
        }
        if (!a) break;
        if (any && blanks) {
            int keep = a->first && a->depth == 0 ? 2 : 1;
            for (int k = 0; k < (blanks < keep ? blanks : keep); k++) sb_puts(&o, nl);
        }
        blanks = 0;
        put_indent(&o, indent);
        sb_putn(&o, a->s, (size_t)(a->e - a->s));
        cur_line = a->end_line;
        last_end = a->e;
        prev_col = a->first ? a->col0 : prev_col;
        prev_indent = a->first ? indent : prev_indent;
        any = true;
    }
    vec_free(&atoms);
    vec_free(&lines);
    if (!o.data) return xstrdup("");
    return o.data;
}

/* Same tokens, in the same blocks? */
static bool same_program(const char *a, size_t an, const char *b, size_t bn) {
    Toks ta = {0}, tb = {0};
    bool ok = lex_all(a, an, &ta) && lex_all(b, bn, &tb) && ta.len == tb.len;
    for (int i = 0; ok && i < ta.len; i++) {
        Token *x = &ta.items[i], *y = &tb.items[i];
        bool layout = x->kind == TOK_NEWLINE || x->kind == TOK_INDENT || x->kind == TOK_DEDENT; /* (their text is whitespace) */
        ok = x->kind == y->kind && (layout || (x->length == y->length && (!x->length || !memcmp(x->start, y->start, (size_t)x->length))));
        if (!ok && getenv("MESSER_FMT_DEBUG"))
            fprintf(stderr, "  token %d differs: line %d %s '%.*s' -> line %d %s '%.*s'\n", i, x->line, token_kind_name(x->kind),
                    x->length, x->start, y->line, token_kind_name(y->kind), y->length, y->start);
    }
    if (getenv("MESSER_FMT_DEBUG") && ta.len != tb.len) fprintf(stderr, "  %d tokens -> %d\n", ta.len, tb.len);
    vec_free(&ta);
    vec_free(&tb);
    return ok;
}

/* 0: already formatted, 1: changed (or would be), -1: left alone (said why).
   to_stdout: the formatted text is printed instead (the file isn't touched). */
static int fmt_file(const char *path, bool check, bool to_stdout) {
    size_t n;
    char *src = read_file(path, &n);
    if (!src) {
        fprintf(stderr, "messer fmt: cannot read %s\n", path);
        return -1;
    }
    char *out = format_text(src, n);
    int rc;
    if (!out) {
        fprintf(stderr, "messer fmt: %s has errors (messer check %s): left as it is\n", path, path);
        rc = -1;
    } else if (to_stdout) {
        bool same = !strcmp(out, src);
        if (!same && !same_program(src, n, out, strlen(out))) {
            fprintf(stderr, "messer fmt: couldn't format %s safely (a bug in messer fmt)\n", path);
            fwrite(src, 1, n, stdout);
            rc = -1;
        } else {
            fwrite(out, 1, strlen(out), stdout);
            rc = same ? 0 : 1;
        }
    } else if (!strcmp(out, src)) {
        rc = 0;
    } else if (!same_program(src, n, out, strlen(out))) {
        fprintf(stderr, "messer fmt: couldn't format %s safely (a bug in messer fmt): left as it is\n", path);
        rc = -1;
    } else if (check) {
        printf("would format %s\n", path);
        rc = 1;
    } else {
        FILE *f = fopen(path, "wb");
        bool ok = f && fwrite(out, 1, strlen(out), f) == strlen(out);
        if (f && fclose(f) != 0) ok = false;
        if (ok) {
            printf("formatted %s\n", path);
            rc = 1;
        } else {
            fprintf(stderr, "messer fmt: cannot write %s\n", path);
            rc = -1;
        }
    }
    free(out);
    free(src);
    return rc;
}

static void find_msr(const char *dir, PathList *out, int depth) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *nm = e->d_name;
        if (nm[0] == '.' || !strcmp(nm, "build") || !strcmp(nm, "node_modules")) continue;
        StrBuf sb = {0};
        sb_printf(&sb, "%s/%s", dir, nm);
        struct stat st;
        size_t len = strlen(nm);
        if (stat(sb.data, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (depth < 20) find_msr(sb.data, out, depth + 1);
            sb_free(&sb);
        } else if (len > 4 && !strcmp(nm + len - 4, ".msr")) {
            vec_push(out, sb.data);
        } else {
            sb_free(&sb);
        }
    }
    closedir(d);
}

static int cmp_path(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* messer fmt --stdin: the editor's text in, the formatted text out (nothing,
   and exit 1, if it can't be formatted) */
static int fmt_stdin(void) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    StrBuf in = {0};
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_putn(&in, buf, n);
    const char *src = sb_cstr(&in);
    char *out = format_text(src, in.len);
    int rc = 1;
    if (!out) fprintf(stderr, "messer fmt: the code has errors, so it wasn't formatted\n");
    else if (strcmp(out, src) && !same_program(src, in.len, out, strlen(out))) fprintf(stderr, "messer fmt: couldn't format this safely\n");
    else {
        fwrite(out, 1, strlen(out), stdout);
        fflush(stdout);
        rc = 0;
    }
    free(out);
    sb_free(&in);
    return rc;
}

int fmt_cmd(int argc, char **argv) {
    for (int i = 0; i < argc; i++)
        if (!strcmp(argv[i], "--stdin")) return fmt_stdin();
    bool check = false, to_stdout = false;
    PathList files = {0};
    int named = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--check")) {
            check = true;
            continue;
        }
        if (!strcmp(argv[i], "--stdout")) {
            to_stdout = true;
#ifdef _WIN32
            _setmode(_fileno(stdout), _O_BINARY); /* the file's own line endings, not \r\n added to each */
#endif
            continue;
        }
        named++;
        struct stat st;
        if (stat(argv[i], &st) == 0 && S_ISDIR(st.st_mode)) find_msr(argv[i], &files, 0);
        else vec_push(&files, xstrdup(argv[i]));
    }
    if (!named) { /* the project, or this folder */
        Arena a = {0};
        const char *root = loader_project_root(&a, "");
        char *dir = xstrdup(root ? root : ".");
        size_t dl = strlen(dir);
        if (dl > 1 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\')) dir[dl - 1] = '\0';
        find_msr(dir, &files, 0);
        free(dir);
        arena_free(&a);
    }
    qsort(files.items, (size_t)files.len, sizeof(char *), cmp_path);
    int changed = 0, bad = 0;
    for (int i = 0; i < files.len; i++) {
        int r = fmt_file(files.items[i], check, to_stdout);
        if (r > 0) changed++;
        if (r < 0) bad++;
        free(files.items[i]);
    }
    if (!files.len) fprintf(stderr, "messer fmt: no .msr files here\n");
    else if (to_stdout) {
    } else if (!changed && !bad) printf("%d file%s already formatted\n", files.len, files.len == 1 ? "" : "s");
    vec_free(&files);
    fflush(stdout);
    return bad || (check && changed) ? 1 : 0;
}
