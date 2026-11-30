/*
 * Projects and packages.
 *
 * A project is a folder with a messer.toml:
 *
 *     [package]
 *     name = "game"
 *     version = "0.1.0"
 *     main = "main.msr"          (what `messer run` runs with no file)
 *
 *     [dependencies]
 *     vec2 = { git = "https://github.com/someone/vec2", tag = "v1.0" }
 *
 * A dependency is a git repository (tag, branch or rev, or its default
 * branch), itself a project: `import vec2` is vec2.msr at its root, `import
 * vec2.extra` extra.msr. They're fetched into .messer/packages/<name>/, the
 * dependencies of dependencies too, and messer.lock records the exact
 * commit of each, so every build gets the same code until `messer update`.
 *
 * git runs with its arguments passed separately (no shell), and URLs that
 * look like options or name git's command-running transports are refused.
 */

#if !defined(_WIN32)
#define _DEFAULT_SOURCE 1
#define _DARWIN_C_SOURCE 1
#define _XOPEN_SOURCE 700
#endif
#include "pkg.h"

#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "common.h"
#include "parser.h"
#include "process.h"

/* ------------------------------------------------------------------ */
/* Files and folders                                                   */
/* ------------------------------------------------------------------ */

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}
static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}
static bool make_dir(const char *p) {
#ifdef _WIN32
    return CreateDirectoryA(p, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return mkdir(p, 0755) == 0 || is_dir(p);
#endif
}
static bool save(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t n = strlen(text);
    bool ok = fwrite(text, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}
static char *fmt(const char *f, ...) {
    StrBuf sb = {0};
    va_list ap;
    va_start(ap, f);
    sb_vprintf(&sb, f, ap);
    va_end(ap);
    if (!sb.data) return xstrdup("");
    return sb.data;
}

/* a folder and everything in it (only ever one under .messer/packages/) */
static void remove_tree(const char *path) {
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char *p = fmt("%s/%s", path, e->d_name);
            struct stat st;
#ifdef _WIN32
            SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL); /* git's objects are read-only */
#endif
            if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(p);
            else remove(p);
            free(p);
        }
        closedir(d);
    }
#ifdef _WIN32
    RemoveDirectoryA(path);
#else
    rmdir(path);
#endif
}

/* ------------------------------------------------------------------ */
/* A small TOML reader: [table], [[array]], key = "string" / 'string' /  */
/* number / true / false / { k = v, ... }. Each value is kept as text,  */
/* under "table.key" (an inline table's keys: "table.key.k"); the n-th  */
/* [[array]] is table "array#n".                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *table, *key, *value;
    int line;
} TomlEntry;
typedef Vec(TomlEntry) Toml;

static void toml_free(Toml *t) {
    for (int i = 0; i < t->len; i++) {
        free(t->items[i].table);
        free(t->items[i].key);
        free(t->items[i].value);
    }
    vec_free(t);
}

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

/* a key: bare (letters, digits, - _) or quoted */
static const char *toml_key(const char *p, StrBuf *out) {
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        while (*p && *p != q && *p != '\n') sb_putc(out, *p++);
        return *p == q ? p + 1 : NULL;
    }
    const char *s = p;
    while (isalnum((unsigned char)*p) || *p == '_' || *p == '-') sb_putc(out, *p++);
    return p > s ? p : NULL;
}

/* a value; returns where it ends, or NULL */
static const char *toml_value(const char *p, Toml *t, const char *table, const char *key, int line) {
    StrBuf v = {0};
    if (*p == '{') {
        p = skip_ws(p + 1);
        while (*p && *p != '}') {
            StrBuf k = {0};
            p = toml_key(p, &k);
            if (!p) return NULL;
            p = skip_ws(p);
            if (*p != '=') return NULL;
            char *sub = fmt("%s.%s", key, sb_cstr(&k));
            sb_free(&k);
            p = toml_value(skip_ws(p + 1), t, table, sub, line);
            free(sub);
            if (!p) return NULL;
            p = skip_ws(p);
            if (*p == ',') p = skip_ws(p + 1);
        }
        return *p == '}' ? p + 1 : NULL;
    }
    if (*p == '"') {
        p++;
        while (*p && *p != '"' && *p != '\n') {
            if (*p == '\\' && p[1]) {
                p++;
                sb_putc(&v, *p == 'n' ? '\n' : *p == 't' ? '\t' : *p);
                p++;
            } else {
                sb_putc(&v, *p++);
            }
        }
        if (*p != '"') return NULL;
        p++;
    } else if (*p == '\'') {
        p++;
        while (*p && *p != '\'' && *p != '\n') sb_putc(&v, *p++);
        if (*p != '\'') return NULL;
        p++;
    } else {
        while (*p && !strchr(" \t\r\n,}#", *p)) sb_putc(&v, *p++);
        if (!v.len) return NULL;
    }
    TomlEntry e = {xstrdup(table), xstrdup(key), xstrdup(sb_cstr(&v)), line};
    vec_push(t, e);
    sb_free(&v);
    return p;
}

/* Reads path into t. False with *err_line set when a line can't be read
   (0: no file). */
static bool toml_read(const char *path, Toml *t, int *err_line) {
    size_t n;
    char *text = read_file(path, &n);
    *err_line = 0;
    if (!text) return false;
    char table[256] = "";
    Vec(char *) arrays = {0}; /* [[name]] seen so far, to number them */
    Vec(int) counts = {0};
    int line = 0;
    bool ok = true;
    const char *start = text;
    if (n >= 3 && !memcmp(text, "\xEF\xBB\xBF", 3)) start += 3; /* a byte order mark (Notepad, PowerShell) */
    for (const char *p = start; *p && ok;) {
        line++;
        const char *eol = strchr(p, '\n');
        if (!eol) eol = p + strlen(p);
        const char *q = skip_ws(p);
        if (*q == '[') {
            bool arr = q[1] == '[';
            q += arr ? 2 : 1;
            StrBuf name = {0};
            while (q < eol && *q != ']') sb_putc(&name, *q++);
            if (arr) {
                int k = 0;
                for (; k < arrays.len && strcmp(arrays.items[k], sb_cstr(&name)); k++) {}
                if (k == arrays.len) {
                    vec_push(&arrays, xstrdup(sb_cstr(&name)));
                    vec_push(&counts, 0);
                }
                snprintf(table, sizeof table, "%s#%d", sb_cstr(&name), counts.items[k]++);
            } else {
                snprintf(table, sizeof table, "%s", sb_cstr(&name));
            }
            sb_free(&name);
        } else if (*q && *q != '#' && *q != '\r' && *q != '\n') {
            StrBuf k = {0};
            q = toml_key(q, &k);
            if (q) q = skip_ws(q);
            if (!q || *q != '=') ok = false;
            else {
                q = toml_value(skip_ws(q + 1), t, table, sb_cstr(&k), line);
                if (!q) ok = false;
                else {
                    q = skip_ws(q);
                    if (*q && *q != '#' && *q != '\r' && *q != '\n') ok = false;
                }
            }
            sb_free(&k);
        }
        p = *eol ? eol + 1 : eol;
    }
    if (!ok) *err_line = line;
    for (int i = 0; i < arrays.len; i++) free(arrays.items[i]);
    vec_free(&arrays);
    vec_free(&counts);
    free(text);
    return ok;
}

static const char *toml_get(const Toml *t, const char *table, const char *key) {
    for (int i = 0; i < t->len; i++)
        if (!strcmp(t->items[i].table, table) && !strcmp(t->items[i].key, key)) return t->items[i].value;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Projects                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char *name, *git, *tag, *branch, *rev;
    char *from; /* the lock: what rev was found from ("tag v1.0", "branch main", "rev ...", "default") */
} Dep;
typedef Vec(Dep) DepList;

static void dep_free(Dep *d) {
    free(d->name);
    free(d->git);
    free(d->tag);
    free(d->branch);
    free(d->rev);
    free(d->from);
}

/* what a dependency's commit is chosen by, as the lock records it */
static char *dep_from(const Dep *d) {
    return d->tag ? fmt("tag %s", d->tag) : d->branch ? fmt("branch %s", d->branch) : d->rev ? fmt("rev %s", d->rev) : xstrdup("default");
}
static void deps_free(DepList *l) {
    for (int i = 0; i < l->len; i++) dep_free(&l->items[i]);
    vec_free(l);
}
static char *dup_or_null(const char *s) { return s ? xstrdup(s) : NULL; }

static bool valid_name(const char *s) {
    if (!s || !(isalpha((unsigned char)*s) || *s == '_')) return false;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '_') return false;
    return true;
}

/* a git URL Messer will pass to git: not an option, and not one of git's
   transports that run commands (ext::, fd::) */
static bool safe_url(const char *u) {
    return u && *u && *u != '-' && !strstr(u, "::") && !strpbrk(u, "\n\r");
}

/* the dependencies in a messer.toml ([dependencies] name = { git = ... }) */
static bool read_deps(const char *toml_path, DepList *out, bool quiet) {
    Toml t = {0};
    int bad;
    if (!toml_read(toml_path, &t, &bad)) {
        if (bad && !quiet) fprintf(stderr, "messer: %s:%d: can't read this line (TOML: key = \"value\")\n", toml_path, bad);
        toml_free(&t);
        return bad == 0; /* no file: no dependencies */
    }
    bool ok = true;
    for (int i = 0; i < t.len; i++) {
        TomlEntry *e = &t.items[i];
        if (strcmp(e->table, "dependencies")) continue;
        const char *dot = strchr(e->key, '.');
        if (!dot || strcmp(dot, ".git")) continue;
        char *name = xstrdup(e->key);
        name[dot - e->key] = '\0';
        char *k_tag = fmt("%s.tag", name), *k_branch = fmt("%s.branch", name), *k_rev = fmt("%s.rev", name);
        Dep d = {name, xstrdup(e->value), dup_or_null(toml_get(&t, "dependencies", k_tag)),
                 dup_or_null(toml_get(&t, "dependencies", k_branch)), dup_or_null(toml_get(&t, "dependencies", k_rev)), NULL};
        free(k_tag);
        free(k_branch);
        free(k_rev);
        if (!valid_name(d.name)) {
            if (!quiet) fprintf(stderr, "messer: %s:%d: '%s' can't be a package name (it's what you import: letters, digits and _)\n",
                                toml_path, e->line, d.name);
            ok = false;
        } else if (!safe_url(d.git)) {
            if (!quiet) fprintf(stderr, "messer: %s:%d: the git URL of '%s' isn't allowed\n", toml_path, e->line, d.name);
            ok = false;
        }
        vec_push(out, d);
    }
    for (int i = 0; i < t.len; i++) { /* dependencies written another way */
        TomlEntry *e = &t.items[i];
        if (strcmp(e->table, "dependencies") || strchr(e->key, '.')) continue;
        if (!quiet) fprintf(stderr, "messer: %s:%d: write a dependency as %s = { git = \"<url>\" } (optionally tag, branch or rev)\n",
                            toml_path, e->line, e->key);
        ok = false;
    }
    toml_free(&t);
    return ok;
}

/* messer.lock: [[package]] name, git, rev */
static void read_lock(const char *path, DepList *out) {
    Toml t = {0};
    int bad;
    if (toml_read(path, &t, &bad)) {
        for (int i = 0;; i++) {
            char *tb = fmt("package#%d", i);
            const char *name = toml_get(&t, tb, "name"), *git = toml_get(&t, tb, "git"), *rev = toml_get(&t, tb, "rev"),
                       *from = toml_get(&t, tb, "from");
            free(tb);
            if (!name) break;
            if (!git || !rev || !valid_name(name) || !safe_url(git)) continue;
            Dep d = {xstrdup(name), xstrdup(git), NULL, NULL, xstrdup(rev), xstrdup(from ? from : "default")};
            vec_push(out, d);
        }
    }
    toml_free(&t);
}

static int dep_cmp(const void *a, const void *b) { return strcmp(((const Dep *)a)->name, ((const Dep *)b)->name); }

static bool write_lock(const char *path, DepList *l) {
    qsort(l->items, (size_t)l->len, sizeof(Dep), dep_cmp);
    StrBuf sb = {0};
    sb_puts(&sb, "# Written by messer: the exact commit of every package this project uses.\n"
                 "# Keep it in version control; `messer update` moves it forward.\n");
    for (int i = 0; i < l->len; i++)
        sb_printf(&sb, "\n[[package]]\nname = \"%s\"\ngit = \"%s\"\nfrom = \"%s\"\nrev = \"%s\"\n", l->items[i].name, l->items[i].git,
                  l->items[i].from ? l->items[i].from : "default", l->items[i].rev);
    bool ok = save(path, sb_cstr(&sb));
    sb_free(&sb);
    return ok;
}

/* the project around the current folder (its folder, with a separator at
   the end), or NULL after saying so */
static char *current_root(bool say) {
    Arena a = {0};
    const char *r = loader_project_root(&a, "");
    char *root = r ? xstrdup(r) : NULL;
    arena_free(&a);
    if (!root && say) fprintf(stderr, "messer: this folder isn't in a project (no messer.toml here or above): run messer init first\n");
    return root;
}

/* ------------------------------------------------------------------ */
/* git                                                                 */
/* ------------------------------------------------------------------ */

static bool git_missing_said;

static int git(const char *const *args, const char *out_path) {
    const char *argv[24];
    int n = 0;
    argv[n++] = "git";
    argv[n++] = "-c";
    argv[n++] = "protocol.ext.allow=never";
    argv[n++] = "-c";
    argv[n++] = "protocol.fd.allow=never";
    for (int i = 0; args[i] && n < 22; i++) argv[n++] = args[i];
    argv[n] = NULL;
    char *err = temp_path(".log");
    int code = run_process(argv, out_path, err);
    if (code == -1 && !git_missing_said) {
        fprintf(stderr, "messer: packages are fetched with git, and git isn't installed (or isn't on PATH): "
                        "https://git-scm.com/downloads\n");
        git_missing_said = true;
    } else if (code != 0) {
        size_t len;
        char *msg = read_file(err, &len);
        if (msg && len) fprintf(stderr, "%s", msg);
        free(msg);
    }
    remove(err);
    free(err);
    return code;
}

/* the commit checked out in dir, or NULL */
static char *git_head(const char *dir) {
    char *out = temp_path(".txt");
    const char *args[] = {"-C", dir, "rev-parse", "HEAD", NULL};
    char *rev = NULL;
    if (git(args, out) == 0) {
        size_t n;
        char *s = read_file(out, &n);
        if (s) {
            while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = '\0';
            if (n >= 7) rev = s;
            else free(s);
        }
    }
    remove(out);
    free(out);
    return rev;
}

/* dir holds d's repository at d->rev if set (the locked commit), else at
   its tag / branch / default branch, which becomes d->rev */
static bool fetch_dep(Dep *d, const char *dir) {
    if (!is_dir(dir)) {
        fprintf(stderr, "messer: fetching %s (%s)\n", d->name, d->git);
        const char *args[] = {"clone", "--quiet", "--", d->git, dir, NULL};
        if (git(args, NULL) != 0) {
            fprintf(stderr, "messer: couldn't fetch %s from %s\n", d->name, d->git);
            remove_tree(dir);
            return false;
        }
    }
    char *want = d->rev ? xstrdup(d->rev) : d->tag ? fmt("refs/tags/%s", d->tag) : d->branch ? fmt("origin/%s", d->branch) : NULL;
    char *have = git_head(dir);
    if (want && (!have || !d->rev || strncmp(have, want, strlen(want)))) {
        const char *co[] = {"-C", dir, "checkout", "--quiet", "--detach", want, NULL};
        if (git(co, NULL) != 0) { /* not here yet: fetch, then again */
            const char *fe[] = {"-C", dir, "fetch", "--quiet", "--tags", "origin", NULL};
            if (git(fe, NULL) != 0 || git(co, NULL) != 0) {
                fprintf(stderr, "messer: %s has no %s %s\n", d->name, d->rev ? "commit" : d->tag ? "tag" : "branch",
                        d->rev ? d->rev : d->tag ? d->tag : d->branch);
                free(want);
                free(have);
                return false;
            }
        }
        free(have);
        have = git_head(dir);
    }
    free(want);
    if (!have) return false;
    free(d->rev);
    d->rev = have;
    return true;
}

/* Every package the project at root needs, its dependencies' too, fetched
   at the locked commits (others resolved now); messer.lock rewritten. */
static bool resolve(const char *root) {
    char *toml = fmt("%smesser.toml", root), *lock_path = fmt("%smesser.lock", root);
    char *pkgs = fmt("%s.messer/packages", root);
    DepList queue = {0}, lock = {0}, done = {0};
    bool ok = read_deps(toml, &queue, false);
    read_lock(lock_path, &lock);
    if (ok && queue.len) {
        char *dot = fmt("%s.messer", root);
        make_dir(dot);
        make_dir(pkgs);
        free(dot);
    }
    for (int i = 0; ok && i < queue.len; i++) {
        Dep *d = &queue.items[i];
        bool dup = false;
        for (int k = 0; k < done.len && !dup; k++) {
            if (strcmp(done.items[k].name, d->name)) continue;
            dup = true;
            if (strcmp(done.items[k].git, d->git)) {
                fprintf(stderr, "messer: two packages are both called '%s': %s and %s\n", d->name, done.items[k].git, d->git);
                ok = false;
            }
        }
        if (dup) continue;
        char *from = dep_from(d); /* before a locked rev is filled in */
        for (int k = 0; k < lock.len; k++) /* the locked commit, unless where it comes from changed */
            if (!strcmp(lock.items[k].name, d->name) && !strcmp(lock.items[k].git, d->git) && !strcmp(lock.items[k].from, from) && !d->rev)
                d->rev = xstrdup(lock.items[k].rev);
        char *dir = fmt("%s/%s", pkgs, d->name);
        if (!fetch_dep(d, dir)) {
            ok = false;
            free(dir);
            free(from);
            break;
        }
        char *sub = fmt("%s/messer.toml", dir); /* its own dependencies */
        DepList more = {0};
        if (!read_deps(sub, &more, false)) ok = false;
        for (int k = 0; k < more.len; k++) vec_push(&queue, more.items[k]);
        vec_free(&more);
        d = &queue.items[i]; /* the queue may have moved */
        char *entry = fmt("%s/%s.msr", dir, d->name);
        if (!is_file(entry)) fprintf(stderr, "messer: note: package %s has no %s.msr, so `import %s` won't work (its other modules can be imported as %s.<module>)\n",
                                     d->name, d->name, d->name, d->name);
        free(entry);
        free(sub);
        free(dir);
        Dep kept = {xstrdup(d->name), xstrdup(d->git), NULL, NULL, xstrdup(d->rev), from};
        vec_push(&done, kept);
    }
    if (ok && (done.len || is_file(lock_path)) && !write_lock(lock_path, &done)) {
        fprintf(stderr, "messer: cannot write %s\n", lock_path);
        ok = false;
    }
    if (ok) { /* packages no longer needed go */
        DIR *dd = opendir(pkgs);
        struct dirent *e;
        while (dd && (e = readdir(dd))) {
            if (e->d_name[0] == '.') continue;
            bool used = false;
            for (int k = 0; k < done.len && !used; k++) used = !strcmp(done.items[k].name, e->d_name);
            if (!used) {
                char *p = fmt("%s/%s", pkgs, e->d_name);
                remove_tree(p);
                free(p);
            }
        }
        if (dd) closedir(dd);
    }
    deps_free(&queue);
    deps_free(&lock);
    deps_free(&done);
    free(toml);
    free(lock_path);
    free(pkgs);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

/* .gitignore gets .messer/ (the fetched packages) */
static void ignore_packages(const char *dir) {
    char *gi = fmt("%s.gitignore", dir);
    size_t n;
    char *text = read_file(gi, &n);
    if (!text || !strstr(text, ".messer/")) {
        StrBuf sb = {0};
        if (text) sb_puts(&sb, text);
        if (text && n && text[n - 1] != '\n') sb_putc(&sb, '\n');
        sb_puts(&sb, "# packages fetched by messer (messer.lock says which)\n.messer/\n");
        save(gi, sb_cstr(&sb));
        sb_free(&sb);
    }
    free(text);
    free(gi);
}

/* dir: the folder (ending in a separator, or "" for the current one) */
int pkg_cmd_init(const char *dir, bool quiet) {
    char *toml = fmt("%smesser.toml", dir);
    if (is_file(toml)) {
        fprintf(stderr, "messer: %s is already there\n", toml);
        free(toml);
        return 1;
    }
    Arena a = {0};
    char buf[4096];
#ifdef _WIN32
    if (!_fullpath(buf, *dir ? dir : ".", sizeof buf)) strcpy(buf, "project");
#else
    if (!realpath(*dir ? dir : ".", buf)) strcpy(buf, "project");
#endif
    size_t bl = strlen(buf);
    while (bl > 1 && (buf[bl - 1] == '/' || buf[bl - 1] == '\\')) buf[--bl] = '\0';
    const char *base = buf;
    for (const char *c = buf; *c; c++)
        if (*c == '/' || *c == '\\') base = c + 1;
    StrBuf name = {0}; /* the folder's name, as a name you could import */
    for (const char *c = base; *c; c++) sb_putc(&name, isalnum((unsigned char)*c) ? (char)tolower((unsigned char)*c) : '_');
    if (!name.len || isdigit((unsigned char)name.data[0])) sb_puts(&name, "_project");
    char *text = fmt("[package]\nname = \"%s\"\nversion = \"0.1.0\"\nmain = \"main.msr\"\n\n"
                     "[dependencies]\n# name = { git = \"https://github.com/someone/name\", tag = \"v1.0\" }\n",
                     sb_cstr(&name));
    bool ok = save(toml, text);
    if (ok) ignore_packages(dir);
    if (!ok) fprintf(stderr, "messer: cannot write %s\n", toml);
    else if (!quiet) printf("made %s (project '%s')\n", toml, sb_cstr(&name));
    free(text);
    sb_free(&name);
    free(toml);
    arena_free(&a);
    return ok ? 0 : 1;
}

int pkg_cmd_new(const char *name) {
    if (!valid_name(name)) {
        fprintf(stderr, "messer: a project's name is something you could import: letters, digits and _ (not '%s')\n", name);
        return 1;
    }
    if (is_dir(name) || is_file(name)) {
        fprintf(stderr, "messer: '%s' is already there\n", name);
        return 1;
    }
    char *tests = fmt("%s/tests", name), *dir = fmt("%s/", name);
    bool ok = make_dir(name) && make_dir(tests) && pkg_cmd_init(dir, true) == 0;
    char *main_path = fmt("%s/main.msr", name), *lib_path = fmt("%s/%s.msr", name, name), *test_path = fmt("%s/tests/%s_test.msr", name, name);
    char *lib = fmt("\"\"\"%s: what it does.\"\"\"\n\nfn greeting(who: txt) -> txt:\n    \"\"\"A friendly line for who.\"\"\"\n"
                    "    return \"Hello, {who}!\"\n", name);
    char *mainf = fmt("import %s\n\nfn main():\n    print(%s.greeting(\"world\"))\n", name, name);
    char *test = fmt("import %s\n\nfn test_greeting():\n    assert %s.greeting(\"Ada\") == \"Hello, Ada!\"\n", name, name);
    ok = ok && save(lib_path, lib) && save(main_path, mainf) && save(test_path, test);
    if (ok) {
        printf("made %s/ with messer.toml, main.msr, %s.msr and tests/%s_test.msr\n\n", name, name, name);
        printf("  cd %s\n  messer run        (runs main.msr)\n  messer test       (runs the tests)\n", name);
    } else {
        fprintf(stderr, "messer: couldn't make the project '%s'\n", name);
    }
    free(tests);
    free(dir);
    free(main_path);
    free(lib_path);
    free(test_path);
    free(lib);
    free(mainf);
    free(test);
    return ok ? 0 : 1;
}

/* messer.toml's [dependencies] with one more line (or one line less) */
static bool edit_deps(const char *toml, const char *name, const char *line) {
    size_t n;
    char *text = read_file(toml, &n);
    if (!text) return false;
    StrBuf out = {0};
    bool in_deps = false, placed = false, had_table = false;
    for (const char *p = text; *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p + 1) : strlen(p);
        const char *q = skip_ws(p);
        if (*q == '[') {
            if (in_deps && line && !placed) {
                sb_printf(&out, "%s\n", line);
                placed = true;
            }
            in_deps = !strncmp(q, "[dependencies]", 14);
            had_table |= in_deps;
        } else if (in_deps) {
            StrBuf k = {0};
            const char *e = toml_key(q, &k);
            bool same = e && !strcmp(sb_cstr(&k), name);
            sb_free(&k);
            if (same) { /* replaced (or removed) */
                if (line && !placed) {
                    sb_printf(&out, "%s\n", line);
                    placed = true;
                }
                p += len;
                continue;
            }
        }
        sb_putn(&out, p, len);
        if (!eol && len) sb_putc(&out, '\n');
        p += len;
    }
    if (line && !placed) {
        if (!had_table) sb_puts(&out, "\n[dependencies]\n");
        else if (!in_deps) sb_puts(&out, "\n[dependencies]\n"); /* (not reached: placed at the next table) */
        sb_printf(&out, "%s\n", line);
    }
    bool ok = save(toml, sb_cstr(&out));
    sb_free(&out);
    free(text);
    return ok;
}

/* messer add <git url> [name] [--tag T | --branch B | --rev R] */
int pkg_cmd_add(int argc, char **argv) {
    const char *url = NULL, *name = NULL, *tag = NULL, *branch = NULL, *rev = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--tag") && i + 1 < argc) tag = argv[++i];
        else if (!strcmp(argv[i], "--branch") && i + 1 < argc) branch = argv[++i];
        else if (!strcmp(argv[i], "--rev") && i + 1 < argc) rev = argv[++i];
        else if (!url) url = argv[i];
        else if (!name) name = argv[i];
        else {
            fprintf(stderr, "messer: what is '%s'? (messer add <git url> [name] [--tag T | --branch B | --rev R])\n", argv[i]);
            return 1;
        }
    }
    if (!url) {
        fprintf(stderr, "messer: add what? messer add <git url> [name] [--tag v1.0 | --branch main | --rev <commit>]\n");
        return 1;
    }
    if (!safe_url(url)) {
        fprintf(stderr, "messer: '%s' isn't a git URL Messer will use\n", url);
        return 1;
    }
    if (!!tag + !!branch + !!rev > 1) {
        fprintf(stderr, "messer: give one of --tag, --branch and --rev\n");
        return 1;
    }
    char *derived = NULL;
    if (!name) { /* the URL's last part: https://github.com/x/vec2.git -> vec2 */
        size_t n = strlen(url);
        while (n && (url[n - 1] == '/' || url[n - 1] == '\\')) n--;
        size_t s = n;
        while (s && url[s - 1] != '/' && url[s - 1] != '\\' && url[s - 1] != ':') s--;
        derived = xstrdup(url + s);
        derived[n - s] = '\0';
        size_t dl = strlen(derived);
        if (dl > 4 && !strcmp(derived + dl - 4, ".git")) derived[dl - 4] = '\0';
        for (char *c = derived; *c; c++)
            if (*c == '-' || *c == '.') *c = '_';
        name = derived;
    }
    if (!valid_name(name)) {
        fprintf(stderr, "messer: '%s' can't be the package's name (it's what you import); give one: messer add %s <name>\n", name, url);
        free(derived);
        return 1;
    }
    char *root = current_root(true);
    if (!root) {
        free(derived);
        return 1;
    }
    char *toml = fmt("%smesser.toml", root), *pkg_dir = fmt("%s.messer/packages/%s", root, name);
    bool had_dir = is_dir(pkg_dir);
    char *line = fmt("%s = { git = \"%s\"%s%s%s }", name, url, tag ? ", tag = \"" : branch ? ", branch = \"" : rev ? ", rev = \"" : "",
                     tag ? tag : branch ? branch : rev ? rev : "", tag || branch || rev ? "\"" : "");
    size_t n;
    char *before = read_file(toml, &n);
    int rc = 1;
    if (!edit_deps(toml, name, line)) {
        fprintf(stderr, "messer: cannot change %s\n", toml);
    } else if (!resolve(root)) {
        if (before) save(toml, before); /* as it was */
        if (!had_dir) remove_tree(pkg_dir);
        fprintf(stderr, "messer: %s wasn't added\n", name);
    } else {
        printf("added %s: import %s\n", name, name);
        rc = 0;
    }
    free(before);
    free(line);
    free(toml);
    free(pkg_dir);
    free(root);
    free(derived);
    return rc;
}

int pkg_cmd_install(void) {
    char *root = current_root(true);
    if (!root) return 1;
    bool ok = resolve(root);
    if (ok) printf("packages ready\n");
    free(root);
    return ok ? 0 : 1;
}

/* forget the locked commit of name (or of every package), then resolve:
   each moves to the newest of its tag / branch / default branch */
int pkg_cmd_update(const char *name) {
    char *root = current_root(true);
    if (!root) return 1;
    char *lock_path = fmt("%smesser.lock", root);
    DepList lock = {0}, keep = {0};
    read_lock(lock_path, &lock);
    bool found = !name;
    for (int i = 0; i < lock.len; i++) {
        if (name && strcmp(lock.items[i].name, name)) {
            vec_push(&keep, lock.items[i]);
        } else {
            found = true;
            char *dir = fmt("%s.messer/packages/%s", root, lock.items[i].name);
            const char *fe[] = {"-C", dir, "fetch", "--quiet", "--tags", "origin", NULL};
            if (is_dir(dir)) git(fe, NULL);
            const char *co[] = {"-C", dir, "checkout", "--quiet", "--detach", "origin/HEAD", NULL};
            if (is_dir(dir)) git(co, NULL);
            free(dir);
            dep_free(&lock.items[i]);
        }
    }
    vec_free(&lock);
    int rc = 1;
    if (!found) fprintf(stderr, "messer: there's no package '%s' in messer.lock\n", name);
    else if (!write_lock(lock_path, &keep)) fprintf(stderr, "messer: cannot write %s\n", lock_path);
    else if (resolve(root)) {
        printf("updated %s\n", name ? name : "every package");
        rc = 0;
    }
    deps_free(&keep);
    free(lock_path);
    free(root);
    return rc;
}

int pkg_cmd_remove(const char *name) {
    char *root = current_root(true);
    if (!root) return 1;
    char *toml = fmt("%smesser.toml", root);
    DepList deps = {0};
    read_deps(toml, &deps, true);
    bool there = false;
    for (int i = 0; i < deps.len; i++) there |= !strcmp(deps.items[i].name, name);
    deps_free(&deps);
    int rc = 1;
    if (!there) fprintf(stderr, "messer: '%s' isn't in %s's dependencies\n", name, toml);
    else if (!edit_deps(toml, name, NULL)) fprintf(stderr, "messer: cannot change %s\n", toml);
    else if (resolve(root)) {
        printf("removed %s\n", name);
        rc = 0;
    }
    free(toml);
    free(root);
    return rc;
}

bool pkg_ensure(const char *path) {
    Arena a = {0};
    const char *slash = NULL;
    for (const char *c = path; *c; c++)
        if (*c == '/' || *c == '\\') slash = c;
    const char *dir = slash ? arena_strndup(&a, path, (size_t)(slash - path + 1)) : "";
    const char *r = loader_project_root(&a, dir);
    char *root = r ? xstrdup(r) : NULL;
    arena_free(&a);
    if (!root) return true;
    char *toml = fmt("%smesser.toml", root), *lock_path = fmt("%smesser.lock", root);
    DepList deps = {0}, lock = {0};
    bool ok = read_deps(toml, &deps, false), missing = false;
    read_lock(lock_path, &lock);
    for (int i = 0; ok && i < deps.len + lock.len && !missing; i++) {
        const char *n = i < deps.len ? deps.items[i].name : lock.items[i - deps.len].name;
        char *d = fmt("%s.messer/packages/%s", root, n);
        missing = !is_dir(d);
        free(d);
    }
    if (ok && deps.len && !lock.len) missing = true; /* never resolved */
    if (ok && missing) ok = resolve(root);
    deps_free(&deps);
    deps_free(&lock);
    free(toml);
    free(lock_path);
    free(root);
    return ok;
}

char *pkg_default_main(void) {
    char *root = current_root(false);
    if (!root) {
        fprintf(stderr, "messer: which file? messer run <file.msr> (or, in a project made with messer new / messer init, "
                        "just messer run)\n");
        return NULL;
    }
    char *toml = fmt("%smesser.toml", root);
    Toml t = {0};
    int bad;
    toml_read(toml, &t, &bad);
    const char *m = toml_get(&t, "package", "main");
    Arena a = {0};
    const char *here = loader_project_root(&a, ""); /* the same as root: is the current folder the project's? */
    char cwd[4096] = "";
#ifdef _WIN32
    if (!_fullpath(cwd, ".", sizeof cwd)) cwd[0] = 0;
#else
    if (!realpath(".", cwd)) cwd[0] = 0;
#endif
    size_t cl = strlen(cwd);
    bool at_root = here && cl && !strncmp(here, cwd, cl) && strlen(here) == cl + 1;
    arena_free(&a);
    char *path = at_root ? xstrdup(m ? m : "main.msr") : fmt("%s%s", root, m ? m : "main.msr"); /* messages show main.msr, not its whole path */
    if (!is_file(path)) {
        fprintf(stderr, "messer: the project's main file %s isn't there (messer.toml's main = \"...\" names it)\n", path);
        free(path);
        path = NULL;
    }
    toml_free(&t);
    free(toml);
    free(root);
    return path;
}
