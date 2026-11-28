#ifndef MESSER_NATIVE_H
#define MESSER_NATIVE_H

#include "ast.h"

/* Where the program runs. The generated code is the same x86-64 code with the
   Windows x64 calling convention everywhere; on Linux and macOS the runtime's
   functions take that convention too (__attribute__((ms_abi)), see
   runtime/native_rt.c), and what differs is the object format, how a thread
   finds its error slot, where tables of addresses go, and how C functions
   (extern fn) are called: through small wrappers in C (see NATIVE_C_SHIM). */
typedef enum { NT_WINDOWS, NT_LINUX, NT_MACOS } NativeTarget;

/* Lines of the assembly that start with this hold C code, which main.c
   compiles and links with the program: on Linux and macOS, a wrapper per C
   function the program calls, taking the Windows x64 convention. */
#define NATIVE_C_SHIM ";@c "

typedef struct {
    bool overflow_checks;    /* integer overflow panics (debug builds) */
    const char *source_name; /* shown in panic messages */
    NativeTarget target;
} NativeOptions;

/* Generate NASM x86-64 assembly (Windows x64 calling convention) for a
   checked module. Returns a malloc'd string, or NULL when the program uses
   something the native backend can't compile yet; then *why is set to a
   message like "lists yet (main.msr:4)". */
char *codegen_native(Module *m, Arena *arena, const NativeOptions *opts, char **why);

#endif
