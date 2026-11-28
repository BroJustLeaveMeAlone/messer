/*
 * Loading a program: the main file plus every module it imports.
 *
 * `import geometry` in dir/main.msr loads dir/geometry.msr. Each file is
 * parsed once (a module imported from several places is shared), all
 * declarations go into one Module (each stamped with its ModuleInfo), and
 * import cycles are reported with the whole chain.
 */

#include <stdlib.h>
#include <string.h>

#include "parser.h"

static const char *std_lib_dir; /* the standard library: lib/ next to the compiler */

void loader_set_lib_dir(const char *dir) { std_lib_dir = dir; }

/* messer ide --stdin: the editor's unsaved text stands in for one file */
static const char *override_path, *override_text;
static size_t override_len;
void loader_set_override(const char *path, const char *text, size_t len) {
    override_path = path;
    override_text = text;
    override_len = len;
}

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

typedef struct {
    Arena *arena;
    Diags *diags;
    Module *out;
    Vec(ModuleInfo *) stack; /* modules being loaded right now (for cycles) */
    int order;
} Loader;

/* "dir/sub/main.msr" -> "dir/sub/" ; "main.msr" -> "" */
static const char *dir_of(Arena *a, const char *path) {
    const char *slash = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') slash = p;
    return slash ? arena_strndup(a, path, (size_t)(slash - path + 1)) : "";
}

/* "dir/main.msr" -> "main" */
static const char *module_name_of(Arena *a, const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    const char *dot = strrchr(base, '.');
    return arena_strndup(a, base, dot ? (size_t)(dot - base) : strlen(base));
}

static ModuleInfo *load(Loader *L, const char *path, const char *name, bool is_root) {
    for (int i = 0; i < L->out->modules.len; i++)
        if (strcmp(L->out->modules.items[i]->src->path, path) == 0) return L->out->modules.items[i];

    size_t len;
    char *text;
    if (override_path && !strcmp(path, override_path)) {
        text = malloc(override_len + 1);
        memcpy(text, override_text, override_len);
        text[override_len] = '\0';
        len = override_len;
    } else {
        text = read_file(path, &len);
    }
    if (!text) return NULL;
    Source *src = arena_new(L->arena, Source);
    src->path = arena_strndup(L->arena, path, strlen(path));
    src->text = arena_strndup(L->arena, text, len);
    src->len = len;
    src->order = L->order++;
    free(text);

    ModuleInfo *mi = arena_new(L->arena, ModuleInfo);
    mi->name = intern_cstr(name);
    mi->prefix = is_root ? "" : arena_printf(L->arena, "%s__", name);
    mi->src = src;
    mi->is_root = is_root;
    vec_push(&L->out->modules, mi);

    L->diags->src = src;
    parse_module(src, L->arena, L->diags, L->out, mi);

    vec_push(&L->stack, mi);
    const char *dir = dir_of(L->arena, path);
    for (int i = 0; i < mi->imports.len; i++) {
        ImportDecl *im = &mi->imports.items[i];
        const char *child = arena_printf(L->arena, "%s%s.msr", dir, im->module);
        if (!file_exists(child) && std_lib_dir) { /* not next to the importer: the standard library */
            const char *std = arena_printf(L->arena, "%s/%s.msr", std_lib_dir, im->module);
            if (file_exists(std)) child = std;
        }
        int in_stack = -1;
        for (int k = 0; k < L->stack.len; k++)
            if (strcmp(L->stack.items[k]->src->path, child) == 0) in_stack = k;
        L->diags->src = src;
        if (in_stack >= 0) {
            StrBuf chain = {0};
            for (int k = in_stack; k < L->stack.len; k++) sb_printf(&chain, "%s -> ", L->stack.items[k]->name);
            sb_puts(&chain, im->module);
            diag_error(L->diags, im->line, im->col, "import cycle: %s", sb_cstr(&chain));
            diag_note(L->diags, im->line, im->col, "move what both modules need into a third module that both import");
            sb_free(&chain);
            continue;
        }
        if (strcmp(im->module, mi->name) == 0 && is_root) {
            diag_error(L->diags, im->line, im->col, "a module can't import itself");
            continue;
        }
        im->target = load(L, child, im->module, false);
        if (im->target && std_lib_dir && strncmp(child, std_lib_dir, strlen(std_lib_dir)) == 0) im->target->is_std = true;
        L->diags->src = src;
        if (!im->target) diag_error(L->diags, im->line, im->col, "can't find module '%s' (looked for %s)", im->module, child);
    }
    L->stack.len--;
    return mi;
}

bool load_program(const char *path, Arena *arena, Diags *diags, Module *out) {
    memset(out, 0, sizeof *out);
    Loader L = {0};
    L.arena = arena;
    L.diags = diags;
    L.out = out;
    ModuleInfo *root = load(&L, path, module_name_of(arena, path), true);
    vec_free(&L.stack);
    if (!root) return false;
    diags->src = root->src;
    return diags->errors == 0;
}
