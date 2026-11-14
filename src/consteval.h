#ifndef MESSER_CONSTEVAL_H
#define MESSER_CONSTEVAL_H

#include "ast.h"

/* Run every constant's expression at compile time and store the result in
   ConstDecl.folded. Reports an error for each constant that can't be
   computed. Call after a successful type check. */
bool eval_consts(Module *m, Arena *arena, Diags *diags);

#endif