#ifndef MESSER_HOIST_H
#define MESSER_HOIST_H

#include "ast.h"

/* Loop clean-up for the native backend: tiny constant loops unrolled,
   loop-invariant values computed before the loop, repeated values shared. */
void hoist_module(Module *m, Arena *arena);

#endif
