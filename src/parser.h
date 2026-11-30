#ifndef MESSER_PARSER_H
#define MESSER_PARSER_H

#include "ast.h"

/* Lex and parse one source file, adding its declarations to `out` and its
   imports to `mi`. All nodes live in `arena`. Errors go to `diags`.
   Returns true when this file had no errors. */
bool parse_module(const Source *src, Arena *arena, Diags *diags, Module *out, ModuleInfo *mi);

/* Load a program: the main file and every module it imports (recursively).
   Returns true when everything parsed without errors. */
bool load_program(const char *path, Arena *arena, Diags *diags, Module *out);

/* Where `import name` looks when name.msr isn't next to the importing file. */
void loader_set_lib_dir(const char *dir);
void loader_set_override(const char *path, const char *text, size_t len);
/* the project folder holding dir (the nearest with a messer.toml, ending in a separator), or NULL */
const char *loader_project_root(Arena *a, const char *dir);

#endif
