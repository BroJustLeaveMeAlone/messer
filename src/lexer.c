#include "lexer.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int col_of(const Lexer *L, const char *p) {
    return (int)(p - L->line_start) + 1;
}

static void error_at(Lexer *L, int line, int col, const char *fmt, ...) {
    if (L->error_count < LEXER_MAX_ERRORS) {
        LexError *e = &L->errors[L->error_count];
        e->line = line;
        e->col = col;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e->msg, sizeof e->msg, fmt, ap);
        va_end(ap);
    }
    L->error_count++;
}

static bool at_end(const Lexer *L) { return L->cur >= L->end; }
static char peek(const Lexer *L) { return at_end(L) ? '\0' : *L->cur; }
static char peek_at(const Lexer *L, int n) {
    return (L->end - L->cur) > n ? L->cur[n] : '\0';
}

static bool match(Lexer *L, char expected) {
    if (peek(L) != expected) return false;
    L->cur++;
    return true;
}

/* Call right after consuming a '\n'. */
static void new_line(Lexer *L) {
    L->line++;
    L->line_start = L->cur;
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_hex(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
/* Bytes >= 0x80 are UTF-8, so identifiers may use any script (e.g. Hebrew). */
static bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           (unsigned char)c >= 0x80;
}
static bool is_alnum(char c) { return is_alpha(c) || is_digit(c); }

/* ------------------------------------------------------------------ */
/* Bracket tracking                                                    */
/* ------------------------------------------------------------------ */

static void open_bracket(Lexer *L, char ch, int line, int col) {
    if (L->nesting < LEXER_MAX_OPEN) {
        L->open[L->nesting].ch = ch;
        L->open[L->nesting].line = line;
        L->open[L->nesting].col = col;
    }
    L->nesting++;
}

static void close_bracket(Lexer *L, char ch, int line, int col) {
    /* never close past the '{' of a string interpolation we're inside */
    int floor = L->interp_top > 0 ? L->interp[L->interp_top - 1].nesting : 0;
    if (L->nesting <= floor) {
        error_at(L, line, col, "unmatched '%c'", ch);
        return;
    }
    L->nesting--;
    if (L->nesting < LEXER_MAX_OPEN) {
        char o = L->open[L->nesting].ch;
        char want = o == '(' ? ')' : o == '[' ? ']' : '}';
        if (want != ch)
            error_at(L, line, col, "'%c' doesn't match the '%c' opened at line %d, column %d", ch, o,
                     L->open[L->nesting].line, L->open[L->nesting].col);
    }
}

static void report_unclosed(Lexer *L) {
    int i = L->nesting - 1;
    if (i >= 0 && i < LEXER_MAX_OPEN)
        error_at(L, L->open[i].line, L->open[i].col, "'%c' was never closed", L->open[i].ch);
    else
        error_at(L, L->line, col_of(L, L->cur), "a bracket was never closed");
}

/* Does the text at p (the start of a line, no indentation) begin with a
   keyword that starts a declaration or statement? Used to detect a bracket
   left open on an earlier line. */
static bool starts_statement(const char *p, const char *end) {
    static const char *const words[] = {"fn", "struct", "const", "if", "for", "while", "return",
                                        "var", "import", "from", "enum", "interface", "match"};
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        size_t n = strlen(words[i]);
        if ((size_t)(end - p) >= n && memcmp(p, words[i], n) == 0 &&
            ((size_t)(end - p) == n || !is_alnum(p[n])))
            return true;
    }
    return false;
}

static Token make(TokenKind kind, const char *start, int length, int line, int col) {
    Token t = {kind, start, length, line, col};
    return t;
}

/* A real token (not layout): the line now owes a NEWLINE. */
static Token emit(Lexer *L, TokenKind kind, const char *start, const char *stop,
                  int line, int col) {
    L->line_has_tokens = true;
    return make(kind, start, (int)(stop - start), line, col);
}

/* ------------------------------------------------------------------ */
/* Keywords                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *text;
    int len;
    TokenKind kind;
} Keyword;

#define KW(s, k) {s, (int)sizeof(s) - 1, k}
static const Keyword keywords[] = {
    KW("and", TOK_AND),       KW("as", TOK_AS),
    KW("break", TOK_BREAK),   KW("const", TOK_CONST),
    KW("continue", TOK_CONTINUE), KW("defer", TOK_DEFER),
    KW("elif", TOK_ELIF),     KW("else", TOK_ELSE),
    KW("enum", TOK_ENUM),     KW("except", TOK_EXCEPT),
    KW("extern", TOK_EXTERN),
    KW("false", TOK_FALSE),   KW("fn", TOK_FN),
    KW("for", TOK_FOR),       KW("from", TOK_FROM),
    KW("if", TOK_IF),         KW("import", TOK_IMPORT),
    KW("in", TOK_IN),         KW("interface", TOK_INTERFACE),
    KW("match", TOK_MATCH),   KW("none", TOK_NONE),
    KW("not", TOK_NOT),       KW("or", TOK_OR),
    KW("pass", TOK_PASS),     KW("raise", TOK_RAISE),
    KW("return", TOK_RETURN), KW("spawn", TOK_SPAWN),
    KW("struct", TOK_STRUCT),
    KW("true", TOK_TRUE),     KW("try", TOK_TRY),
    KW("unsafe", TOK_UNSAFE), KW("var", TOK_VAR),
    KW("while", TOK_WHILE),   KW("with", TOK_WITH),
};
#undef KW

static TokenKind keyword_kind(const char *s, int len) {
    if (len < 2 || len > 9) return TOK_IDENT; /* shortest "fn", longest "interface" */
    for (size_t i = 0; i < sizeof keywords / sizeof keywords[0]; i++) {
        const Keyword *k = &keywords[i];
        if (k->len == len && k->text[0] == s[0] && memcmp(k->text, s, (size_t)len) == 0)
            return k->kind;
    }
    return TOK_IDENT;
}

/* ------------------------------------------------------------------ */
/* Indentation                                                         */
/* ------------------------------------------------------------------ */

/*
 * At the start of a line: measure its indentation, skipping blank and
 * comment-only lines. Returns true (and sets *out) if the indentation change
 * produces an INDENT or DEDENT.
 */
static bool handle_indentation(Lexer *L, Token *out) {
    L->at_line_start = false;
    for (;;) {
        const char *p = L->cur;
        int width = 0;
        bool spaces = false, tabs = false;
        while (p < L->end && (*p == ' ' || *p == '\t')) {
            if (*p == ' ') spaces = true; else tabs = true;
            width++;
            p++;
        }
        if (p >= L->end) { /* trailing whitespace at end of file */
            L->cur = p;
            return false;
        }
        if (*p == '\n' || *p == '\r' || *p == '#') { /* blank or comment-only line */
            while (p < L->end && *p != '\n') p++;
            L->cur = p;
            if (p >= L->end) return false;
            L->cur++;
            new_line(L);
            continue;
        }
        L->cur = p;

        if (width > 0) {
            if (spaces && tabs) {
                error_at(L, L->line, 1, "indentation mixes tabs and spaces");
            } else {
                char c = tabs ? '\t' : ' ';
                if (L->indent_char == 0) {
                    L->indent_char = c;
                } else if (L->indent_char != c) {
                    error_at(L, L->line, 1, "indentation uses %s here but %s earlier in the file",
                             tabs ? "tabs" : "spaces", tabs ? "spaces" : "tabs");
                }
            }
        }

        int line = L->line, col = col_of(L, p);
        int top = L->indent_stack[L->indent_top];
        if (width > top) {
            if (L->indent_top + 1 >= LEXER_MAX_INDENT) {
                error_at(L, line, col, "blocks are nested too deeply");
                return false;
            }
            L->indent_stack[++L->indent_top] = width;
            *out = make(TOK_INDENT, p, 0, line, col);
            return true;
        }
        if (width < top) {
            int dedents = 0;
            while (L->indent_top > 0 && L->indent_stack[L->indent_top] > width) {
                L->indent_top--;
                dedents++;
            }
            if (L->indent_stack[L->indent_top] != width)
                error_at(L, line, col, "dedent does not match any outer indentation level");
            L->pending_dedents = dedents - 1;
            *out = make(TOK_DEDENT, p, 0, line, col);
            return true;
        }
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Whitespace and comments                                             */
/* ------------------------------------------------------------------ */

static void skip_space(Lexer *L) {
    while (!at_end(L)) {
        char c = *L->cur;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f') {
            L->cur++;
        } else if (c == '#') {
            while (!at_end(L) && *L->cur != '\n') L->cur++;
        } else if (c == '\\' && (peek_at(L, 1) == '\n' ||
                                 (peek_at(L, 1) == '\r' && peek_at(L, 2) == '\n'))) {
            /* explicit line continuation */
            L->cur += peek_at(L, 1) == '\r' ? 3 : 2;
            new_line(L);
        } else if (c == '\n' && L->nesting > 0) {
            /* Inside brackets a newline doesn't end the line... unless we're in
               the {expression} of a one-line string, which can't span lines. */
            if (L->interp_top > 0 && !L->interp[L->interp_top - 1].triple) {
                InterpFrame f = L->interp[--L->interp_top];
                L->nesting = f.nesting - 1;
                error_at(L, L->line, col_of(L, L->cur),
                         "string interpolation '{' was not closed before the end of the line");
                continue;
            }
            if (L->interp_top == 0 && starts_statement(L->cur + 1, L->end)) {
                /* a new statement at column 1: an earlier bracket was left open */
                report_unclosed(L);
                L->nesting = 0;
                return;
            }
            L->cur++;
            new_line(L);
        } else {
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Numbers                                                             */
/* ------------------------------------------------------------------ */

static bool is_base_digit(char c, int base) {
    switch (base) {
    case 2: return c == '0' || c == '1';
    case 8: return c >= '0' && c <= '7';
    case 16: return is_hex(c);
    default: return is_digit(c);
    }
}

static Token lex_number(Lexer *L, const char *start, int line, int col) {
    TokenKind kind = TOK_INT;
    char p = peek(L);

    if (start[0] == '0' && (p == 'x' || p == 'X' || p == 'b' || p == 'B' || p == 'o' || p == 'O')) {
        int base = (p == 'x' || p == 'X') ? 16 : (p == 'b' || p == 'B') ? 2 : 8;
        L->cur++;
        const char *digits = L->cur;
        while (is_base_digit(peek(L), base) || peek(L) == '_') L->cur++;
        if (L->cur == digits) error_at(L, line, col, "expected digits after '0%c'", p);
    } else {
        while (is_digit(peek(L)) || peek(L) == '_') L->cur++;
        /* "1.5" is a float, but "0..10" is a range and "x.y" is field access */
        if (peek(L) == '.' && is_digit(peek_at(L, 1))) {
            kind = TOK_FLOAT;
            L->cur++;
            while (is_digit(peek(L)) || peek(L) == '_') L->cur++;
        }
        char e1 = peek_at(L, 1);
        if ((peek(L) == 'e' || peek(L) == 'E') &&
            (is_digit(e1) || ((e1 == '+' || e1 == '-') && is_digit(peek_at(L, 2))))) {
            kind = TOK_FLOAT;
            L->cur += is_digit(e1) ? 1 : 2;
            while (is_digit(peek(L)) || peek(L) == '_') L->cur++;
        }
    }

    if (is_alnum(peek(L))) { /* e.g. 123abc, 0b102 */
        error_at(L, line, col_of(L, L->cur), "invalid character '%c' in number literal", peek(L));
        while (is_alnum(peek(L))) L->cur++;
    }

    for (const char *q = start; q < L->cur; q++) {
        if (*q == '_' && (q + 1 == L->cur || q[1] == '_')) {
            error_at(L, line, col, "'_' must sit between digits (no doubles or trailing '_')");
            break;
        }
    }
    return emit(L, kind, start, L->cur, line, col);
}

/* ------------------------------------------------------------------ */
/* Strings                                                             */
/* ------------------------------------------------------------------ */

/* At a backslash inside a string: check the escape and step over it. */
static void lex_escape(Lexer *L) {
    int line = L->line, col = col_of(L, L->cur);
    L->cur++; /* the backslash */
    if (at_end(L)) return;
    char e = *L->cur;
    switch (e) {
    case 'n': case 't': case 'r': case '0': case '\\': case '"': case '\'':
        L->cur++;
        return;
    case '\n': /* backslash-newline: the string continues on the next line */
        L->cur++;
        new_line(L);
        return;
    case '\r':
        if (peek_at(L, 1) == '\n') {
            L->cur += 2;
            new_line(L);
            return;
        }
        break;
    case 'u': {
        L->cur++;
        int digits = 0;
        if (match(L, '{'))
            while (is_hex(peek(L))) { L->cur++; digits++; }
        if (digits < 1 || digits > 6 || !match(L, '}'))
            error_at(L, line, col, "invalid unicode escape (expected \\u{...} with 1-6 hex digits)");
        return;
    }
    default:
        break;
    }
    if (e == '{' || e == '}')
        error_at(L, line, col, "unknown escape sequence '\\%c' (write %c%c for a literal '%c')", e, e, e, e);
    else
        error_at(L, line, col, "unknown escape sequence '\\%c'", e);
    L->cur++;
}

/*
 * Scan string text up to the closing quote (-> STRING or INTERP_END) or up to
 * an interpolation '{' (-> INTERP_START or INTERP_MID). `first` says whether
 * this is the beginning of the string or a resume after '}'.
 */
static Token lex_string_body(Lexer *L, char quote, bool triple, bool first, int line, int col) {
    const char *text = L->cur;
    TokenKind done_kind = first ? TOK_STRING : TOK_INTERP_END;

    for (;;) {
        if (at_end(L) || (*L->cur == '\n' && !triple)) {
            if (!first)
                error_at(L, line, col, "unterminated string; '{' inside a string starts a value: write {{ for a literal brace");
            else
                error_at(L, line, col, triple ? "unterminated string (missing closing %c%c%c)"
                                              : "unterminated string (missing closing %c)",
                         quote, quote, quote);
            return emit(L, done_kind, text, L->cur, line, col);
        }
        char c = *L->cur;
        if (c == quote && (!triple || (peek_at(L, 1) == quote && peek_at(L, 2) == quote))) {
            const char *stop = L->cur;
            L->cur += triple ? 3 : 1;
            return emit(L, done_kind, text, stop, line, col);
        }
        if (c == '\\') {
            lex_escape(L);
            continue;
        }
        if (c == '{') {
            if (peek_at(L, 1) == '{') { /* "{{" is a literal brace */
                L->cur += 2;
                continue;
            }
            /* "{" and "{}" can't be interpolations: text. ("{" is told from
               "{"nested"}" by what follows the quote: the string's end.) */
            char after = L->cur + 2 < L->end ? L->cur[2] : '\n';
            if ((peek_at(L, 1) == quote && !triple && strchr("),:]} \t\r\n;", after)) || peek_at(L, 1) == '}') {
                L->cur += peek_at(L, 1) == '}' ? 2 : 1;
                continue;
            }
            if (L->interp_top >= LEXER_MAX_INTERP) {
                error_at(L, L->line, col_of(L, L->cur), "string interpolation nested too deeply");
                L->cur++;
                continue;
            }
            const char *stop = L->cur;
            open_bracket(L, '{', L->line, col_of(L, L->cur));
            L->cur++;
            InterpFrame f = {quote, triple, L->nesting};
            L->interp[L->interp_top++] = f;
            return emit(L, first ? TOK_INTERP_START : TOK_INTERP_MID, text, stop, line, col);
        }
        L->cur++;
        if (c == '\n') new_line(L); /* only reachable in triple-quoted strings */
    }
}

/* r"..." / r"""..."""": the text exactly as written: no escapes, no {interpolation}. */
static Token lex_raw_string(Lexer *L, int line, int col) {
    L->cur++; /* the quote after r */
    bool triple = peek(L) == '"' && peek_at(L, 1) == '"';
    if (triple) L->cur += 2;
    const char *text = L->cur;
    for (;;) {
        if (at_end(L) || (*L->cur == '\n' && !triple)) {
            error_at(L, line, col, triple ? "unterminated raw string (missing closing \"\"\")" : "unterminated raw string (missing closing \")");
            return emit(L, TOK_RAW_STRING, text, L->cur, line, col);
        }
        if (*L->cur == '"' && (!triple || (peek_at(L, 1) == '"' && peek_at(L, 2) == '"'))) {
            const char *stop = L->cur;
            L->cur += triple ? 3 : 1;
            return emit(L, TOK_RAW_STRING, text, stop, line, col);
        }
        if (*L->cur == '\n') new_line(L);
        L->cur++;
    }
}

static Token lex_string(Lexer *L, char quote, int line, int col) {
    bool triple = false;
    if (quote == '"' && peek(L) == '"' && peek_at(L, 1) == '"') {
        L->cur += 2;
        triple = true;
    }
    if (quote == '\'') error_at(L, line, col, "Messer strings use double quotes: \"...\"");
    return lex_string_body(L, quote, triple, true, line, col);
}

/* ------------------------------------------------------------------ */
/* Main entry points                                                   */
/* ------------------------------------------------------------------ */

void lexer_init(Lexer *L, const char *src, size_t length) {
    memset(L, 0, sizeof *L);
    L->src = L->cur = src;
    L->end = src + length;
    if (length >= 3 && (unsigned char)src[0] == 0xEF && (unsigned char)src[1] == 0xBB &&
        (unsigned char)src[2] == 0xBF)
        L->cur += 3; /* UTF-8 byte order mark */
    L->line_start = L->cur;
    L->line = 1;
    L->at_line_start = true;
}

#define TOK(kind_expr)                                          \
    do {                                                        \
        TokenKind k_ = (kind_expr);                             \
        return emit(L, k_, start, L->cur, line, col);           \
    } while (0)

Token lexer_next(Lexer *L) {
    Token tok;

    if (L->pending_dedents > 0) {
        L->pending_dedents--;
        return make(TOK_DEDENT, L->cur, 0, L->line, col_of(L, L->cur));
    }
    if (L->at_line_start && handle_indentation(L, &tok)) return tok;

    for (;;) {
        skip_space(L);
        const char *start = L->cur;
        int line = L->line, col = col_of(L, start);

        if (at_end(L)) {
            if (L->interp_top > 0) {
                error_at(L, line, col, "unterminated string interpolation at end of file");
                L->interp_top = 0;
                L->nesting = 0;
            }
            if (L->nesting > 0) {
                report_unclosed(L);
                L->nesting = 0;
            }
            if (L->line_has_tokens) {
                L->line_has_tokens = false;
                return make(TOK_NEWLINE, start, 0, line, col);
            }
            if (L->indent_top > 0) {
                L->indent_top--;
                return make(TOK_DEDENT, start, 0, line, col);
            }
            return make(TOK_EOF, start, 0, line, col);
        }

        char c = *L->cur++;

        if (c == '\n') {
            new_line(L);
            if (L->nesting > 0) continue;
            L->at_line_start = true;
            if (L->line_has_tokens) {
                L->line_has_tokens = false;
                return make(TOK_NEWLINE, start, 1, line, col);
            }
            if (handle_indentation(L, &tok)) return tok;
            continue;
        }

        if (c == 'r' && peek(L) == '"') return lex_raw_string(L, line, col);
        if (is_alpha(c)) {
            while (is_alnum(peek(L))) L->cur++;
            TOK(keyword_kind(start, (int)(L->cur - start)));
        }
        if (is_digit(c)) return lex_number(L, start, line, col);
        if (c == '"' || c == '\'') return lex_string(L, c, line, col);

        /* Inside a string's {expression}, at its own bracket level:
           '}' resumes the string and ':' starts a format spec. */
        if (L->interp_top > 0 && L->nesting == L->interp[L->interp_top - 1].nesting) {
            InterpFrame *f = &L->interp[L->interp_top - 1];
            if (c == '}') {
                InterpFrame done = *f;
                L->interp_top--;
                L->nesting--;
                return lex_string_body(L, done.quote, done.triple, false, line, col);
            }
            if (c == ':') {
                const char *spec = L->cur;
                while (!at_end(L) && *L->cur != '}' && *L->cur != '\n' && *L->cur != f->quote)
                    L->cur++;
                if (peek(L) != '}') error_at(L, line, col, "format spec must end with '}'");
                return emit(L, TOK_FORMAT_SPEC, spec, L->cur, line, col);
            }
        }

        switch (c) {
        case '(': open_bracket(L, c, line, col); TOK(TOK_LPAREN);
        case '[': open_bracket(L, c, line, col); TOK(TOK_LBRACKET);
        case '{': open_bracket(L, c, line, col); TOK(TOK_LBRACE);
        case ')': close_bracket(L, c, line, col); TOK(TOK_RPAREN);
        case ']': close_bracket(L, c, line, col); TOK(TOK_RBRACKET);
        case '}': close_bracket(L, c, line, col); TOK(TOK_RBRACE);
        case ',': TOK(TOK_COMMA);
        case ':': TOK(TOK_COLON);
        case '~': TOK(TOK_TILDE);
        case '@': TOK(TOK_AT);
        case '.':
            if (match(L, '.')) {
                if (match(L, '.')) TOK(TOK_PASS); /* ... : a placeholder, the same as pass (as in Python) */
                TOK(match(L, '=') ? TOK_DOTDOTEQ : TOK_DOTDOT);
            }
            TOK(TOK_DOT);
        case '+':
            if (match(L, '%')) TOK(TOK_PLUS_WRAP);
            TOK(match(L, '=') ? TOK_PLUS_EQ : TOK_PLUS);
        case '-':
            if (match(L, '>')) TOK(TOK_ARROW);
            if (match(L, '%')) TOK(TOK_MINUS_WRAP);
            TOK(match(L, '=') ? TOK_MINUS_EQ : TOK_MINUS);
        case '*':
            if (match(L, '*')) TOK(TOK_STARSTAR);
            if (match(L, '%')) TOK(TOK_STAR_WRAP);
            TOK(match(L, '=') ? TOK_STAR_EQ : TOK_STAR);
        case '/':
            if (match(L, '/')) TOK(match(L, '=') ? TOK_SLASHSLASH_EQ : TOK_SLASHSLASH);
            TOK(match(L, '=') ? TOK_SLASH_EQ : TOK_SLASH);
        case '%': TOK(match(L, '=') ? TOK_PERCENT_EQ : TOK_PERCENT);
        case '&': TOK(match(L, '=') ? TOK_AMP_EQ : TOK_AMP);
        case '|': TOK(match(L, '=') ? TOK_PIPE_EQ : TOK_PIPE);
        case '^': TOK(match(L, '=') ? TOK_CARET_EQ : TOK_CARET);
        case '<':
            if (match(L, '<')) TOK(match(L, '=') ? TOK_SHL_EQ : TOK_SHL);
            TOK(match(L, '=') ? TOK_LE : TOK_LT);
        case '>':
            if (match(L, '>')) TOK(match(L, '=') ? TOK_SHR_EQ : TOK_SHR);
            TOK(match(L, '=') ? TOK_GE : TOK_GT);
        case '=':
            if (match(L, '=')) TOK(TOK_EQEQ);
            TOK(match(L, '>') ? TOK_FAT_ARROW : TOK_EQ);
        case '!': TOK(match(L, '=') ? TOK_BANGEQ : TOK_BANG);
        case '?':
            if (match(L, '?')) TOK(TOK_QQ);
            TOK(match(L, '.') ? TOK_QDOT : TOK_QUESTION);
        default:
            break;
        }

        if (c >= 0x20 && c < 0x7f)
            error_at(L, line, col, "unexpected character '%c'", c);
        else
            error_at(L, line, col, "unexpected byte 0x%02X", (unsigned)(unsigned char)c);
        /* skip it and keep going */
    }
}
