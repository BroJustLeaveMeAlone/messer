#include "common.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Memory                                                              */
/* ------------------------------------------------------------------ */

void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) fatal("out of memory");
    return p;
}

void *xrealloc(void *p, size_t size) {
    p = realloc(p, size ? size : 1);
    if (!p) fatal("out of memory");
    return p;
}

char *xstrdup(const char *s) {
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("messer: fatal: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

struct ArenaBlock {
    ArenaBlock *next;
    size_t used, size;
    _Alignas(16) unsigned char data[];
};

void *arena_alloc(Arena *a, size_t size) {
    size = (size + 15) & ~(size_t)15;
    ArenaBlock *b = a->head;
    if (!b || b->used + size > b->size) {
        size_t cap = size > 64 * 1024 ? size : 64 * 1024;
        b = xmalloc(sizeof(ArenaBlock) + cap);
        b->next = a->head;
        b->used = 0;
        b->size = cap;
        a->head = b;
    }
    void *p = b->data + b->used;
    b->used += size;
    memset(p, 0, size);
    return p;
}

char *arena_strndup(Arena *a, const char *s, size_t n) {
    char *p = arena_alloc(a, n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *arena_printf(Arena *a, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *p = arena_alloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return p;
}

void arena_free(Arena *a) {
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
}

void vec_grow_(void **items, int *cap, int need, size_t elem_size) {
    if (need <= *cap) return;
    int n = *cap ? *cap * 2 : 8;
    while (n < need) n *= 2;
    *items = xrealloc(*items, (size_t)n * elem_size);
    *cap = n;
}

/* ------------------------------------------------------------------ */
/* String builder                                                      */
/* ------------------------------------------------------------------ */

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t n = sb->cap ? sb->cap * 2 : 256;
    while (n < sb->len + extra + 1) n *= 2;
    sb->data = xrealloc(sb->data, n);
    sb->cap = n;
}

void sb_putc(StrBuf *sb, char c) {
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

void sb_putn(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

void sb_puts(StrBuf *sb, const char *s) { sb_putn(sb, s, strlen(s)); }

void sb_vprintf(StrBuf *sb, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    sb_reserve(sb, (size_t)n);
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
}

void sb_printf(StrBuf *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(sb, fmt, ap);
    va_end(ap);
}

void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

const char *sb_cstr(StrBuf *sb) { return sb->data ? sb->data : ""; }

/* ------------------------------------------------------------------ */
/* Interning                                                           */
/* ------------------------------------------------------------------ */

static struct {
    const char **slots;
    size_t cap, count;
} interned;

static uint64_t hash_bytes(const char *s, size_t n) {
    uint64_t h = 1469598103934665603ull; /* FNV-1a */
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void intern_insert(const char *p) {
    size_t mask = interned.cap - 1;
    size_t i = hash_bytes(p, strlen(p)) & mask;
    while (interned.slots[i]) i = (i + 1) & mask;
    interned.slots[i] = p;
}

const char *intern(const char *s, size_t n) {
    if (interned.count * 2 >= interned.cap) {
        const char **old = interned.slots;
        size_t old_cap = interned.cap;
        interned.cap = old_cap ? old_cap * 2 : 1024;
        interned.slots = xmalloc(interned.cap * sizeof *interned.slots);
        memset(interned.slots, 0, interned.cap * sizeof *interned.slots);
        for (size_t i = 0; i < old_cap; i++)
            if (old[i]) intern_insert(old[i]);
        free(old);
    }
    size_t mask = interned.cap - 1;
    size_t i = hash_bytes(s, n) & mask;
    while (interned.slots[i]) {
        const char *p = interned.slots[i];
        if (strncmp(p, s, n) == 0 && p[n] == '\0') return p;
        i = (i + 1) & mask;
    }
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    interned.slots[i] = p;
    interned.count++;
    return p;
}

const char *intern_cstr(const char *s) { return intern(s, strlen(s)); }

/* ------------------------------------------------------------------ */
/* Diagnostics                                                         */
/* ------------------------------------------------------------------ */

static void diag_add(Diags *d, bool note, bool warning, int line, int col, const char *fmt, va_list ap) {
    StrBuf sb = {0};
    sb_vprintf(&sb, fmt, ap);
    Diagnostic dg = {0};
    dg.line = line;
    dg.col = col;
    dg.is_note = note;
    dg.is_warning = warning;
    dg.seq = d->items.len;
    dg.msg = sb.data ? sb.data : xstrdup("");
    dg.src = d->src;
    if (note && d->items.len > 0) {
        dg.sort_line = vec_last(&d->items).sort_line;
        dg.sort_col = vec_last(&d->items).sort_col;
    } else {
        dg.sort_line = line;
        dg.sort_col = col;
    }
    vec_push(&d->items, dg);
    if (warning) d->warnings++;
    else if (!note) d->errors++;
}

void diag_error(Diags *d, int line, int col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    diag_add(d, false, false, line, col, fmt, ap);
    va_end(ap);
}

void diag_note(Diags *d, int line, int col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    diag_add(d, true, false, line, col, fmt, ap);
    va_end(ap);
}

void diag_warning(Diags *d, int line, int col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    diag_add(d, false, true, line, col, fmt, ap);
    va_end(ap);
}

static int diag_cmp(const void *a, const void *b) {
    const Diagnostic *x = a, *y = b;
    int fx = x->src ? x->src->order : 0, fy = y->src ? y->src->order : 0;
    if (fx != fy) return fx < fy ? -1 : 1;
    if (x->sort_line != y->sort_line) return x->sort_line < y->sort_line ? -1 : 1;
    if (x->sort_col != y->sort_col) return x->sort_col < y->sort_col ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void print_source_line(const Source *src, int line, int col, FILE *out) {
    if (!src || !src->text || line < 1) return;
    const char *p = src->text, *end = src->text + src->len;
    if (src->len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF)
        p += 3;
    for (int l = 1; p < end && l < line; p++)
        if (*p == '\n') l++;
    const char *eol = p;
    while (eol < end && *eol != '\n' && *eol != '\r') eol++;
    fprintf(out, "    %.*s\n    ", (int)(eol - p), p);
    for (int i = 0; i < col - 1 && p + i < eol; i++) fputc(p[i] == '\t' ? '\t' : ' ', out);
    fputs("^\n", out);
}

void diags_print(Diags *d, FILE *out) {
    qsort(d->items.items, (size_t)d->items.len, sizeof(Diagnostic), diag_cmp);
    int shown = 0;
    for (int i = 0; i < d->items.len; i++) {
        Diagnostic *dg = &d->items.items[i];
        if (!dg->is_note && !dg->is_warning && ++shown > 50) {
            fprintf(out, "... stopping after 50 errors\n");
            break;
        }
        const Source *src = dg->src ? dg->src : d->src;
        const char *path = src && src->path ? src->path : "<input>";
        fprintf(out, "%s:%d:%d: %s: %s\n", path, dg->line, dg->col, dg->is_note ? "note" : dg->is_warning ? "warning" : "error", dg->msg);
        if (dg->line > 0) print_source_line(src, dg->line, dg->col, out);
    }
    if (d->errors)
        fprintf(out, "%d error%s\n", d->errors, d->errors == 1 ? "" : "s");
}

void diags_free(Diags *d) {
    for (int i = 0; i < d->items.len; i++) free(d->items.items[i].msg);
    vec_free(&d->items);
    d->errors = 0;
    d->warnings = 0;
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = xmalloc((size_t)size + 1);
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[got] = '\0';
    *out_len = got;
    return buf;
}
