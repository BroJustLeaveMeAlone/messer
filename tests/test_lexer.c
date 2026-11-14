/* Lexer tests. Each test lexes a snippet and compares the token stream,
   written as "KIND KIND(text) ...", against the expected string. */

#include <stdio.h>
#include <string.h>

#include "lexer.h"

static int tests_run, tests_failed;
static Lexer L; /* static: the struct is large */

static bool has_text(TokenKind k) {
    return k == TOK_IDENT || k == TOK_INT || k == TOK_FLOAT || k == TOK_STRING ||
           k == TOK_INTERP_START || k == TOK_INTERP_MID || k == TOK_INTERP_END ||
           k == TOK_FORMAT_SPEC;
}

static void put(char *buf, size_t cap, size_t *len, const char *s, size_t n) {
    for (size_t i = 0; i < n && *len + 1 < cap; i++) buf[(*len)++] = s[i];
    buf[*len] = '\0';
}

/* Lex `src` and render its tokens; real newlines/tabs inside text show as \n / \t. */
static void render(const char *src, char *out, size_t cap) {
    size_t len = 0;
    out[0] = '\0';
    lexer_init(&L, src, strlen(src));
    for (int guard = 0; guard < 100000; guard++) {
        Token t = lexer_next(&L);
        if (len) put(out, cap, &len, " ", 1);
        const char *name = token_kind_name(t.kind);
        put(out, cap, &len, name, strlen(name));
        if (has_text(t.kind)) {
            put(out, cap, &len, "(", 1);
            for (int i = 0; i < t.length; i++) {
                char c = t.start[i];
                if (c == '\n') put(out, cap, &len, "\\n", 2);
                else if (c == '\t') put(out, cap, &len, "\\t", 2);
                else if (c == '\r') put(out, cap, &len, "\\r", 2);
                else put(out, cap, &len, &c, 1);
            }
            put(out, cap, &len, ")", 1);
        }
        if (t.kind == TOK_EOF) return;
    }
    put(out, cap, &len, " <LEXER DID NOT REACH EOF>", 26);
}

static void print_errors(void) {
    int n = L.error_count < LEXER_MAX_ERRORS ? L.error_count : LEXER_MAX_ERRORS;
    for (int i = 0; i < n; i++)
        printf("    error %d:%d: %s\n", L.errors[i].line, L.errors[i].col, L.errors[i].msg);
}

/* Expect exactly these tokens and no errors. */
static void expect_tokens(const char *name, const char *src, const char *expected) {
    static char got[16384];
    render(src, got, sizeof got);
    tests_run++;
    if (strcmp(got, expected) != 0 || L.error_count != 0) {
        tests_failed++;
        printf("FAIL  %s\n  expected: %s\n  got:      %s\n", name, expected, got);
        print_errors();
    }
}

/* Expect at least one error whose first message contains `msg_part`,
   and (if `expected` is not NULL) these tokens. */
static void expect_error(const char *name, const char *src, const char *msg_part,
                         const char *expected) {
    static char got[16384];
    render(src, got, sizeof got);
    tests_run++;
    bool ok = L.error_count > 0 && strstr(L.errors[0].msg, msg_part) != NULL;
    if (expected && strcmp(got, expected) != 0) ok = false;
    if (!ok) {
        tests_failed++;
        printf("FAIL  %s\n  expected error containing: %s\n", name, msg_part);
        if (expected) printf("  expected: %s\n", expected);
        printf("  got:      %s\n", got);
        print_errors();
    }
}

/* Expect the n-th token (0-based) to be at line:col. */
static void expect_pos(const char *name, const char *src, int index, TokenKind kind, int line, int col) {
    lexer_init(&L, src, strlen(src));
    Token t = {0};
    for (int i = 0; i <= index; i++) t = lexer_next(&L);
    tests_run++;
    if (t.kind != kind || t.line != line || t.col != col) {
        tests_failed++;
        printf("FAIL  %s\n  expected %s at %d:%d, got %s at %d:%d\n", name, token_kind_name(kind),
               line, col, token_kind_name(t.kind), t.line, t.col);
    }
}

int main(void) {
    /* ---- basics ---- */
    expect_tokens("assignment", "x = 5\n", "IDENT(x) EQ INT(5) NEWLINE EOF");
    expect_tokens("no trailing newline", "x = 5", "IDENT(x) EQ INT(5) NEWLINE EOF");
    expect_tokens("empty file", "", "EOF");
    expect_tokens("only comments and blanks", "\n\n# just a comment\n   \n", "EOF");
    expect_tokens("keywords",
                  "and as break const continue defer elif else enum except extern false fn for from if "
                  "import in interface match none not or pass raise return struct true try unsafe "
                  "var while with\n",
                  "AND AS BREAK CONST CONTINUE DEFER ELIF ELSE ENUM EXCEPT EXTERN FALSE FN FOR FROM IF "
                  "IMPORT IN INTERFACE MATCH NONE NOT OR PASS RAISE RETURN STRUCT TRUE TRY UNSAFE "
                  "VAR WHILE WITH NEWLINE EOF");
    expect_tokens("near-keywords are identifiers", "fnx iff _ self Var interfaces\n",
                  "IDENT(fnx) IDENT(iff) IDENT(_) IDENT(self) IDENT(Var) IDENT(interfaces) NEWLINE EOF");
    expect_tokens("hebrew identifier", "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D = 1\n",
                  "IDENT(\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D) EQ INT(1) NEWLINE EOF");
    expect_tokens("utf-8 BOM is skipped", "\xEF\xBB\xBFx = 1\n", "IDENT(x) EQ INT(1) NEWLINE EOF");

    /* ---- indentation ---- */
    expect_tokens("simple block", "if a:\n    b\nc\n",
                  "IF IDENT(a) COLON NEWLINE INDENT IDENT(b) NEWLINE DEDENT IDENT(c) NEWLINE EOF");
    expect_tokens("dedents at end of file", "fn f():\n    if x:\n        y\n",
                  "FN IDENT(f) LPAREN RPAREN COLON NEWLINE INDENT IF IDENT(x) COLON NEWLINE "
                  "INDENT IDENT(y) NEWLINE DEDENT DEDENT EOF");
    expect_tokens("double dedent mid-file", "if a:\n    if b:\n        c\nd\n",
                  "IF IDENT(a) COLON NEWLINE INDENT IF IDENT(b) COLON NEWLINE INDENT IDENT(c) "
                  "NEWLINE DEDENT DEDENT IDENT(d) NEWLINE EOF");
    expect_tokens("blank and comment lines ignored", "a\n\n   # comment\n    \nb  # trailing\n",
                  "IDENT(a) NEWLINE IDENT(b) NEWLINE EOF");
    expect_tokens("comment at column 0 inside a block", "if a:\n    b\n# note\n    c\n",
                  "IF IDENT(a) COLON NEWLINE INDENT IDENT(b) NEWLINE IDENT(c) NEWLINE DEDENT EOF");
    expect_tokens("newlines inside brackets", "f(1,\n      2)\n",
                  "IDENT(f) LPAREN INT(1) COMMA INT(2) RPAREN NEWLINE EOF");
    expect_tokens("multi-line list", "x = [\n    1,\n    2,\n]\ny\n",
                  "IDENT(x) EQ LBRACKET INT(1) COMMA INT(2) COMMA RBRACKET NEWLINE IDENT(y) NEWLINE EOF");
    expect_tokens("backslash continuation", "a = 1 + \\\n    2\n",
                  "IDENT(a) EQ INT(1) PLUS INT(2) NEWLINE EOF");
    expect_tokens("CRLF line endings", "if a:\r\n    b\r\n",
                  "IF IDENT(a) COLON NEWLINE INDENT IDENT(b) NEWLINE DEDENT EOF");
    expect_tokens("tab indentation", "if a:\n\tb\n",
                  "IF IDENT(a) COLON NEWLINE INDENT IDENT(b) NEWLINE DEDENT EOF");
    expect_tokens("struct with method",
                  "struct Player:\n"
                  "    name: txt\n"
                  "    hp: int = 100\n"
                  "\n"
                  "    fn heal(amount: int):\n"
                  "        hp += amount\n",
                  "STRUCT IDENT(Player) COLON NEWLINE INDENT IDENT(name) COLON IDENT(txt) NEWLINE "
                  "IDENT(hp) COLON IDENT(int) EQ INT(100) NEWLINE FN IDENT(heal) LPAREN "
                  "IDENT(amount) COLON IDENT(int) RPAREN COLON NEWLINE INDENT IDENT(hp) PLUS_EQ "
                  "IDENT(amount) NEWLINE DEDENT DEDENT EOF");

    /* ---- numbers and operators ---- */
    expect_tokens("numbers", "42 1_000_000 0xFF 0b1010 0o17 3.14 1e10 2.5e-3 6.02E+23\n",
                  "INT(42) INT(1_000_000) INT(0xFF) INT(0b1010) INT(0o17) FLOAT(3.14) FLOAT(1e10) "
                  "FLOAT(2.5e-3) FLOAT(6.02E+23) NEWLINE EOF");
    expect_tokens("ranges and dots", "0..10 1..=n items[2..5] x.y 1.5.z\n",
                  "INT(0) DOTDOT INT(10) INT(1) DOTDOTEQ IDENT(n) IDENT(items) LBRACKET INT(2) "
                  "DOTDOT INT(5) RBRACKET IDENT(x) DOT IDENT(y) FLOAT(1.5) DOT IDENT(z) NEWLINE EOF");
    expect_tokens("operators",
                  "+ += - -= -> * ** *= / // //= /= % %= == = != ! => < <= << <<= > >= >> >>= "
                  "& &= | |= ^ ^= ~ ? ?? ?. @ . , :\n",
                  "PLUS PLUS_EQ MINUS MINUS_EQ ARROW STAR STARSTAR STAR_EQ SLASH SLASHSLASH "
                  "SLASHSLASH_EQ SLASH_EQ PERCENT PERCENT_EQ EQEQ EQ BANGEQ BANG FAT_ARROW LT LE "
                  "SHL SHL_EQ GT GE SHR SHR_EQ AMP AMP_EQ PIPE PIPE_EQ CARET CARET_EQ TILDE "
                  "QUESTION QQ QDOT AT DOT COMMA COLON NEWLINE EOF");
    expect_tokens("optional return type", "fn find(n: txt) -> Player?:\n",
                  "FN IDENT(find) LPAREN IDENT(n) COLON IDENT(txt) RPAREN ARROW IDENT(Player) "
                  "QUESTION COLON NEWLINE EOF");
    expect_tokens("try / except", "cfg = try load(p) except e:\n",
                  "IDENT(cfg) EQ TRY IDENT(load) LPAREN IDENT(p) RPAREN EXCEPT IDENT(e) COLON NEWLINE EOF");
    expect_tokens("safe access and default", "hp = p?.hp ?? 0\n",
                  "IDENT(hp) EQ IDENT(p) QDOT IDENT(hp) QQ INT(0) NEWLINE EOF");

    /* ---- strings ---- */
    expect_tokens("plain string", "\"hello\"\n", "STRING(hello) NEWLINE EOF");
    expect_tokens("empty string", "\"\"\n", "STRING() NEWLINE EOF");
    expect_tokens("interpolation", "\"hi {name}, you have {count + 1} msgs\"",
                  "INTERP_START(hi ) IDENT(name) INTERP_MID(, you have ) IDENT(count) PLUS INT(1) "
                  "INTERP_END( msgs) NEWLINE EOF");
    expect_tokens("format spec", "\"pi is {pi:.2}\"",
                  "INTERP_START(pi is ) IDENT(pi) FORMAT_SPEC(.2) INTERP_END() NEWLINE EOF");
    expect_tokens("literal braces", "\"literal {{braces}}\"",
                  "STRING(literal {{braces}}) NEWLINE EOF");
    expect_tokens("escapes kept raw", "\"a\\n\\t\\\"q\\\" \\u{1F600}\"",
                  "STRING(a\\n\\t\\\"q\\\" \\u{1F600}) NEWLINE EOF");
    expect_tokens("nested interpolation", "\"a {f(\"b {x}\")} c\"",
                  "INTERP_START(a ) IDENT(f) LPAREN INTERP_START(b ) IDENT(x) INTERP_END() RPAREN "
                  "INTERP_END( c) NEWLINE EOF");
    expect_tokens("dict inside interpolation", "\"{ {\"k\": 1}[\"k\"] }\"",
                  "INTERP_START() LBRACE STRING(k) COLON INT(1) RBRACE LBRACKET STRING(k) RBRACKET "
                  "INTERP_END() NEWLINE EOF");
    expect_tokens("triple-quoted string", "x = \"\"\"line1\nline2\"\"\"\ny\n",
                  "IDENT(x) EQ STRING(line1\\nline2) NEWLINE IDENT(y) NEWLINE EOF");
    expect_tokens("triple-quoted with interpolation", "\"\"\"a\n{x}\nb\"\"\"\n",
                  "INTERP_START(a\\n) IDENT(x) INTERP_END(\\nb) NEWLINE EOF");

    /* ---- positions ---- */
    const char *pos_src = "a\n\nfn f():\n    x\n";
    expect_pos("position of fn", pos_src, 2, TOK_FN, 3, 1);
    expect_pos("position of f", pos_src, 3, TOK_IDENT, 3, 4);
    expect_pos("position of x", pos_src, 9, TOK_IDENT, 4, 5);
    expect_pos("line after triple string", "s = \"\"\"a\nb\"\"\"\nz\n", 4, TOK_IDENT, 3, 1);

    /* ---- errors (lexing always continues) ---- */
    expect_error("unterminated string", "x = \"abc\ny\n", "unterminated string",
                 "IDENT(x) EQ STRING(abc) NEWLINE IDENT(y) NEWLINE EOF");
    expect_error("unterminated triple string", "\"\"\"abc\n", "unterminated string", NULL);
    expect_error("bad dedent", "if a:\n    b\n  c\n", "does not match", NULL);
    expect_error("tabs after spaces", "if a:\n    b\nif c:\n\td\n", "indentation uses", NULL);
    expect_error("tabs and spaces on one line", "if a:\n \tb\n", "mixes tabs and spaces", NULL);
    expect_error("unexpected character", "a $ b\n", "unexpected character '$'",
                 "IDENT(a) IDENT(b) NEWLINE EOF");
    expect_error("single quotes", "'x'\n", "double quotes", "STRING(x) NEWLINE EOF");
    expect_error("unknown escape", "\"\\q\"\n", "unknown escape", NULL);
    expect_error("escaped brace hint", "\"\\{\"\n", "{{", NULL);
    expect_error("bad unicode escape", "\"\\u{}\"\n", "unicode escape", NULL);
    expect_error("letters in number", "123abc\n", "invalid character 'a'", NULL);
    expect_error("bad binary digit", "0b102\n", "invalid character '2'", NULL);
    expect_error("empty hex", "0x\n", "expected digits", NULL);
    expect_error("double underscore", "1__0\n", "'_'", NULL);
    expect_error("trailing underscore", "1_\n", "'_'", NULL);
    expect_error("interpolation not closed", "\"a {x\ny\n", "not closed",
                 "INTERP_START(a ) IDENT(x) NEWLINE IDENT(y) NEWLINE EOF");

    expect_error("bracket never closed at EOF", "x = (1 +\n2\n", "'(' was never closed", NULL);
    expect_error("unclosed bracket recovers at next statement", "fn f(x: int:\n    return 1\nfn g():\n",
                 "'(' was never closed",
                 "FN IDENT(f) LPAREN IDENT(x) COLON IDENT(int) COLON RETURN INT(1) NEWLINE "
                 "FN IDENT(g) LPAREN RPAREN COLON NEWLINE EOF");
    expect_error("unmatched closer", "x = 1)\n", "unmatched ')'", NULL);
    expect_error("mismatched closer", "x = (1]\n", "doesn't match the '('", NULL);
    expect_error("closer inside interpolation", "\"{x)}\"\n", "unmatched ')'", NULL);

    printf("%d/%d lexer tests passed\n", tests_run - tests_failed, tests_run);
    return tests_failed ? 1 : 0;
}
