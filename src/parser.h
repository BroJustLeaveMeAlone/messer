#ifndef MESSER_PARSER_H
#define MESSER_PARSER_H

#include "ast.h"

/* Lex and parse a whole source file into `out`. All nodes live in `arena`.
   Errors (from the lexer and the parser) go to `diags`. Returns true when
   there were no errors. */
bool parse_module(const Source *src, Arena *arena, Diags *diags, Module *out);

#endif
