#ifndef MESSER_NATIVE_H
#define MESSER_NATIVE_H

#include "ast.h"

typedef struct {
    bool overflow_checks;    /* integer overflow panics (debug builds) */
    const char *source_name; /* shown in panic messages */
} NativeOptions;

/* Generate NASM x86-64 assembly (Windows x64 calling convention) for a
   checked module. Returns a malloc'd string, or NULL when the program uses
   something the native backend can't compile yet; then *why is set to a
   message like "lists yet (main.msr:4)". */
char *codegen_native(Module *m, Arena *arena, const NativeOptions *opts, char **why);

#endif
