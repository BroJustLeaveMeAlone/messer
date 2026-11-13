/* messer: the Messer compiler driver. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "lexer.h"
#include "parser.h"
#include "check.h"

#define MESSER_VERSION "0.0.1"

/* path:line:col: error: msg, then the source line with a caret under the spot. */
static void report_error(const char *path, const char *src, size_t len, const LexError *e) {
    fprintf(stderr, "%s:%d:%d: error: %s\n", path, e->line, e->col, e->msg);

    const char *p = src, *end = src + len;
    if (len >= 3 && (unsigned char)src[0] == 0xEF && (unsigned char)src[1] == 0xBB &&
        (unsigned char)src[2] == 0xBF)
        p += 3;
    for (int line = 1; p < end && line < e->line; p++)
        if (*p == '\n') line++;
    const char *eol = p;
    while (eol < end && *eol != '\n' && *eol != '\r') eol++;

    fprintf(stderr, "    %.*s\n    ", (int)(eol - p), p);
    for (int i = 0; i < e->col - 1 && p + i < eol; i++)
        fputc(p[i] == '\t' ? '\t' : ' ', stderr);
    fputs("^\n", stderr);
}

static void print_text(const char *s, int n) {
    for (int i = 0; i < n; i++) {
        switch (s[i]) {
        case '\n': fputs("\\n", stdout); break;
        case '\t': fputs("\\t", stdout); break;
        case '\r': fputs("\\r", stdout); break;
        default: fputc(s[i], stdout);
        }
    }
}

static int cmd_lex(const char *path) {
    size_t len;
    char *src = read_file(path, &len);
    if (!src) {
        fprintf(stderr, "messer: cannot read '%s'\n", path);
        return 1;
    }

    static Lexer L; /* static: the struct is large */
    lexer_init(&L, src, len);

    int count = 0;
    for (;;) {
        Token t = lexer_next(&L);
        count++;
        printf("%5d:%-4d %-14s ", t.line, t.col, token_kind_name(t.kind));
        switch (t.kind) {
        case TOK_STRING: case TOK_INTERP_START: case TOK_INTERP_MID: case TOK_INTERP_END:
            putchar('"');
            print_text(t.start, t.length);
            putchar('"');
            break;
        case TOK_FORMAT_SPEC:
            putchar(':');
            print_text(t.start, t.length);
            break;
        case TOK_NEWLINE: case TOK_INDENT: case TOK_DEDENT: case TOK_EOF:
            break;
        default:
            print_text(t.start, t.length);
        }
        putchar('\n');
        if (t.kind == TOK_EOF) break;
    }

    int shown = L.error_count < LEXER_MAX_ERRORS ? L.error_count : LEXER_MAX_ERRORS;
    for (int i = 0; i < shown; i++) report_error(path, src, len, &L.errors[i]);
    if (L.error_count > shown)
        fprintf(stderr, "... and %d more errors\n", L.error_count - shown);

    printf("\n%d tokens, %d error%s\n", count, L.error_count, L.error_count == 1 ? "" : "s");
    free(src);
    return L.error_count ? 1 : 0;
}

static int cmd_parse(const char *path, bool check_only) {
    size_t len;
    char *text = read_file(path, &len);
    if (!text) {
        fprintf(stderr, "messer: cannot read '%s'\n", path);
        return 1;
    }
    Source src = {path, text, len};
    Diags diags = {0};
    diags.src = &src;
    Arena arena = {0};
    Module m;
    bool ok = parse_module(&src, &arena, &diags, &m);
    if (ok && check_only) ok = check_module(&m, &arena, &diags);
    else ast_dump(&m, stdout);
    if (!ok) diags_print(&diags, stderr);
    diags_free(&diags);
    arena_free(&arena);
    free(text);
    return ok ? 0 : 1;
}

static void usage(void) {
    puts("Messer " MESSER_VERSION "\n"
         "\n"
         "usage:\n"
         "  messer lex <file.msr>    print the tokens of a source file\n"
         "  messer version           print the version\n"
         "  messer help              show this message");
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8); /* show UTF-8 source text correctly */
#endif
    if (argc < 2 || strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return argc < 2 ? 1 : 0;
    }
    if (strcmp(argv[1], "version") == 0 || strcmp(argv[1], "--version") == 0) {
        puts("messer " MESSER_VERSION);
        return 0;
    }
    if (strcmp(argv[1], "parse") == 0 && argc == 3) return cmd_parse(argv[2], false);
    if (strcmp(argv[1], "check") == 0 && argc == 3) return cmd_parse(argv[2], true);
    if (strcmp(argv[1], "lex") == 0) {
        if (argc != 3) {
            fputs("usage: messer lex <file.msr>\n", stderr);
            return 1;
        }
        return cmd_lex(argv[2]);
    }
    fprintf(stderr, "messer: unknown command '%s' (try 'messer help')\n", argv[1]);
    return 1;
}
