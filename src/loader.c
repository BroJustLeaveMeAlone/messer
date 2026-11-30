/*
 * Loading a program: the main file plus every module it imports.
 *
 * `import geometry` in dir/main.msr loads dir/geometry.msr; `import
 * game.physics` loads game/physics.msr. A module is looked for, in order:
 * next to the file that imports it; in its project's root (the nearest
 * folder above it with a messer.toml); in the packages of the program's
 * project (.messer/packages/<name>/: `import vec2` is vec2/vec2.msr there,
 * `import vec2.extra` vec2/extra.msr); in the standard library. Each file
 * is parsed once (a module imported from several places, or by two paths,
 * is shared), all declarations go into one Module (each stamped with its
 * ModuleInfo), and import cycles are reported with the whole chain.
 */

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <limits.h>
#include <unistd.h>
#endif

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
    Vec(const char *) abs;   /* each loaded module's absolute path (same order as out->modules) */
    const char *packages;    /* the program's project's .messer/packages/ folder, or NULL */
    int order;
} Loader;

/* The absolute form of a path, for telling whether two paths are one file. */
static const char *abs_path(Arena *a, const char *path) {
    char buf[4096];
#ifdef _WIN32
    if (!_fullpath(buf, path, sizeof buf)) return path;
    for (char *c = buf; *c; c++)
        if (*c == '/') *c = '\\';
#else
    if (!realpath(path, buf)) return path;
#endif
    return arena_strndup(a, buf, strlen(buf));
}

/* The project folder a file belongs to: the nearest folder at or above
   dir (ending in a separator, or "" for the current one) that holds a
   messer.toml, with a separator at the end; NULL if there's none. */
const char *loader_project_root(Arena *a, const char *dir) {
    const char *d = abs_path(a, *dir ? dir : ".");
    char *cur = arena_strndup(a, d, strlen(d));
    for (;;) {
        size_t n = strlen(cur);
        while (n > 1 && (cur[n - 1] == '/' || cur[n - 1] == '\\')) cur[--n] = '\0';
        const char *toml = arena_printf(a, "%s/messer.toml", cur);
        if (file_exists(toml)) return arena_printf(a, "%s/", cur);
        char *slash = NULL;
        for (char *c = cur; *c; c++)
            if (*c == '/' || *c == '\\') slash = c;
        if (!slash || slash == cur || (slash == cur + 2 && cur[1] == ':')) return NULL; /* the top of the disk */
        *slash = '\0';
    }
}

/* where import `module` (dotted) from a file in dir could be: the next place
   to look after `step` (0 first), or NULL when there's nowhere left */
static const char *candidate(Loader *L, const char *dir, const char *module, int *step) {
    StrBuf rel = {0};
    for (const char *c = module; *c; c++) sb_putc(&rel, *c == '.' ? '/' : *c);
    const char *r = NULL;
    while (!r && *step < 4) {
        int s = (*step)++;
        if (s == 0) {
            r = arena_printf(L->arena, "%s%s.msr", dir, sb_cstr(&rel));
        } else if (s == 1) {
            const char *root = loader_project_root(L->arena, dir);
            if (root) r = arena_printf(L->arena, "%s%s.msr", root, sb_cstr(&rel));
        } else if (s == 2 && L->packages) {
            const char *dot = strchr(module, '.');
            size_t first = dot ? (size_t)(dot - module) : strlen(module);
            const char *pkg = arena_printf(L->arena, "%s%.*s/", L->packages, (int)first, module);
            r = dot ? arena_printf(L->arena, "%s%s.msr", pkg, sb_cstr(&rel) + first + 1)
                    : arena_printf(L->arena, "%s%.*s.msr", pkg, (int)first, module);
        } else if (s == 3 && std_lib_dir) {
            r = arena_printf(L->arena, "%s/%s.msr", std_lib_dir, sb_cstr(&rel));
        }
    }
    sb_free(&rel);
    return r;
}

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
    const char *abs = abs_path(L->arena, path);
    for (int i = 0; i < L->out->modules.len; i++)
        if (strcmp(L->abs.items[i], abs) == 0) return L->out->modules.items[i];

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
    if (is_root) {
        mi->prefix = "";
    } else { /* C names: game.physics -> game__physics__; two modules of one name (other folders) get a number */
        StrBuf pre = {0};
        for (const char *c = name; *c; c++) sb_puts(&pre, *c == '.' ? "__" : (char[]){*c, 0});
        const char *base = arena_strndup(L->arena, sb_cstr(&pre), pre.len);
        sb_free(&pre);
        mi->prefix = arena_printf(L->arena, "%s__", base);
        for (int k = 2;; k++) {
            bool taken = false;
            for (int i = 0; i < L->out->modules.len && !taken; i++) taken = !strcmp(L->out->modules.items[i]->prefix, mi->prefix);
            if (!taken) break;
            mi->prefix = arena_printf(L->arena, "%s_%d__", base, k);
        }
    }
    mi->src = src;
    mi->is_root = is_root;
    vec_push(&L->out->modules, mi);
    vec_push(&L->abs, abs);

    L->diags->src = src;
    parse_module(src, L->arena, L->diags, L->out, mi);

    vec_push(&L->stack, mi);
    const char *dir = dir_of(L->arena, path);
    for (int i = 0; i < mi->imports.len; i++) {
        ImportDecl *im = &mi->imports.items[i];
        const char *child = NULL, *c;
        StrBuf looked = {0};
        Vec(const char *) seen = {0}; /* (the project root is often the importer's folder) */
        for (int step = 0; (c = candidate(L, dir, im->module, &step)) != NULL;) {
            const char *ca = abs_path(L->arena, c);
            bool again = false;
            for (int k = 0; k < seen.len && !again; k++) again = !strcmp(seen.items[k], ca);
            if (again) continue;
            vec_push(&seen, ca);
            sb_printf(&looked, "%s%s", looked.len ? ", " : "", c);
            if (file_exists(c)) {
                child = c;
                break;
            }
        }
        vec_free(&seen);
        if (!child) {
            L->diags->src = src;
            diag_error(L->diags, im->line, im->col, "can't find module '%s' (looked for %s)", im->module, sb_cstr(&looked));
            sb_free(&looked);
            continue;
        }
        sb_free(&looked);
        const char *child_abs = abs_path(L->arena, child);
        int in_stack = -1;
        for (int k = 0; k < L->stack.len; k++)
            for (int j = 0; j < L->out->modules.len; j++)
                if (L->out->modules.items[j] == L->stack.items[k] && strcmp(L->abs.items[j], child_abs) == 0) in_stack = k;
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
        if (!im->target) diag_error(L->diags, im->line, im->col, "can't read module '%s' (%s)", im->module, child);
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
    const char *proj = loader_project_root(arena, dir_of(arena, path));
    if (proj) L.packages = arena_printf(arena, "%s.messer/packages/", proj);
    ModuleInfo *root = load(&L, path, module_name_of(arena, path), true);
    vec_free(&L.stack);
    vec_free(&L.abs);
    if (!root) return false;
    diags->src = root->src;
    return diags->errors == 0;
}
