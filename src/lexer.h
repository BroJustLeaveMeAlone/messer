#ifndef MESSER_LEXER_H
#define MESSER_LEXER_H

#include <stdbool.h>
#include <stddef.h>

#include "token.h"

/*
 * The Messer lexer turns source text into tokens, on demand.
 *
 * - Python-style blocks: emits NEWLINE at the end of each logical line, and
 *   INDENT / DEDENT when indentation changes. Blank and comment-only lines are
 *   ignored, and newlines inside (), [] and {} don't end a line.
 * - Zero-copy: tokens point into the source buffer, which must outlive them.
 * - Never stops on errors: problems are recorded in `errors` and lexing
 *   continues, so one run reports every mistake.
 */

#define LEXER_MAX_INDENT 128 /* nested block depth */
#define LEXER_MAX_INTERP 32  /* nested "{...}" inside strings */
#define LEXER_MAX_ERRORS 64  /* errors stored (error_count keeps counting) */
#define LEXER_MAX_OPEN 256   /* open brackets whose positions are remembered */

typedef struct {
    int line, col;
    char msg[160];
} LexError;

typedef struct {
    char quote;  /* the string's quote character */
    bool triple; /* """...""" string */
    int nesting; /* bracket nesting level just inside the '{' */
} InterpFrame;

typedef struct {
    const char *src, *cur, *end;
    const char *line_start; /* start of the current line, for columns */
    int line;

    int indent_stack[LEXER_MAX_INDENT]; /* indent_stack[0] is always 0 */
    int indent_top;
    int pending_dedents;
    char indent_char; /* ' ' or '\t' once the file has chosen; 0 before */
    bool at_line_start;
    bool line_has_tokens; /* a NEWLINE is owed at the end of this line */
    int nesting;          /* depth of open ( [ { */
    struct {
        char ch;
        int line, col;
    } open[LEXER_MAX_OPEN]; /* where each open bracket is (first LEXER_MAX_OPEN) */

    InterpFrame interp[LEXER_MAX_INTERP];
    int interp_top;

    LexError errors[LEXER_MAX_ERRORS];
    int error_count;
} Lexer;

void lexer_init(Lexer *L, const char *src, size_t length);
Token lexer_next(Lexer *L); /* returns TOK_EOF forever once the input is done */

#endif
