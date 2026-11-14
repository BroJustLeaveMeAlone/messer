#ifndef MESSER_CODEGEN_H
#define MESSER_CODEGEN_H

#include "ast.h"

typedef struct {
    bool overflow_checks; /* integer overflow panics (debug builds) */
    const char *source_name; /* shown in panic messages */
    StrBuf *explain;         /* if set: the --explain report is written here */
} CodegenOptions;

/* Generate a complete, self-contained C program for a checked module.
   Returns a malloc'd string. */
char *codegen_c(Module *m, Arena *arena, const CodegenOptions *opts);

#endif
