#ifndef MESSER_COMMON_H
#define MESSER_COMMON_H

/* Shared building blocks: memory, growable arrays, strings, diagnostics. */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* ---- memory ---- */

void *xmalloc(size_t size);
void *xrealloc(void *p, size_t size);
char *xstrdup(const char *s);
_Noreturn void fatal(const char *fmt, ...);

/* An arena hands out memory that is all freed at once. The compiler puts the
   AST, types and generated names here: no individual frees needed. */
typedef struct ArenaBlock ArenaBlock;
typedef struct {
    ArenaBlock *head;
} Arena;

void *arena_alloc(Arena *a, size_t size); /* zero-filled */
char *arena_strndup(Arena *a, const char *s, size_t n);
char *arena_printf(Arena *a, const char *fmt, ...);
void arena_free(Arena *a);

#define arena_new(a, T) ((T *)arena_alloc((a), sizeof(T)))

/* ---- growable arrays ----
   typedef Vec(int) IntList;  IntList v = {0};  vec_push(&v, 42);  v.items[0] */

#define Vec(T)     \
    struct {       \
        T *items;  \
        int len;   \
        int cap;   \
    }

void vec_grow_(void **items, int *cap, int need, size_t elem_size);

#define vec_push(v, x)                                                                   \
    (vec_grow_((void **)&(v)->items, &(v)->cap, (v)->len + 1, sizeof *(v)->items),       \
     (v)->items[(v)->len++] = (x))
#define vec_last(v) ((v)->items[(v)->len - 1])
#define vec_free(v) (free((v)->items), (v)->items = NULL, (v)->len = (v)->cap = 0)

/* ---- string builder ---- */

typedef struct {
    char *data;
    size_t len, cap;
} StrBuf;

void sb_putc(StrBuf *sb, char c);
void sb_putn(StrBuf *sb, const char *s, size_t n);
void sb_puts(StrBuf *sb, const char *s);
void sb_printf(StrBuf *sb, const char *fmt, ...);
void sb_vprintf(StrBuf *sb, const char *fmt, va_list ap);
void sb_free(StrBuf *sb);
const char *sb_cstr(StrBuf *sb); /* never NULL */

/* ---- interned strings ----
   Equal strings get the same pointer, so names compare with ==. */

const char *intern(const char *s, size_t n);
const char *intern_cstr(const char *s);

/* ---- source files and diagnostics ---- */

typedef struct {
    const char *path;
    const char *text;
    size_t len;
    int order; /* files print their errors in load order */
} Source;

typedef struct {
    int line, col;           /* where it points */
    int sort_line, sort_col; /* notes sort with the error they belong to */
    int seq;
    bool is_note;
    bool is_warning; /* compiling goes on */
    char *msg;
    const Source *src; /* the file it's in */
} Diagnostic;

typedef struct {
    const Source *src; /* the file new diagnostics belong to */
    Vec(Diagnostic) items;
    int errors;
    int warnings;
} Diags;

void diag_error(Diags *d, int line, int col, const char *fmt, ...);
void diag_note(Diags *d, int line, int col, const char *fmt, ...); /* attaches to the last error */
void diag_warning(Diags *d, int line, int col, const char *fmt, ...); /* reported, but the program still compiles */
void diags_print(Diags *d, FILE *out);
void diags_free(Diags *d);

/* Read a whole file; NUL-terminated. Returns NULL on failure. */
char *read_file(const char *path, size_t *out_len);

#endif
