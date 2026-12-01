/*
 * messer audit <file> [--all]: the security-relevant spots in a program.
 *
 * Messer programs are memory-safe and their integers are checked, so what is
 * left to look at is what a program does with the outside world. After the
 * checker has run, this walks the user's own modules (not the standard
 * library) and reports:
 *
 *   high    os.run / os.output with a command built from data: text with
 *           ; & | ` $( in it runs more commands (use os.run_args)
 *   high    sqlite SQL built from data (SQL injection: use ? values)
 *   medium  unsafe: blocks (raw memory, no checks); extern C functions;
 *           secrets written into the source (API keys, private keys,
 *           passwords assigned to names like password / token / api_key)
 *   high    verify=false on a network connection (no certificate check)
 *   info    (--all) files written or removed at paths built from data;
 *           regex patterns built from data without regex.check; servers
 *           listening on the network
 *
 * The exit code is 1 when there is something high or medium, so it can stop
 * a build pipeline.
 */

#include <ctype.h>
#include <string.h>

#include "audit.h"

typedef struct {
    FILE *out;
    bool all;
    int high, medium, info;
    ModuleInfo *mod;
    const char *secret_target; /* the variable, field or function being given a value, when its name says it's a secret */
} Audit;

static void report(Audit *A, int line, int col, const char *level, const char *what, const char *msg) {
    if (!strcmp(level, "info") && !A->all) {
        A->info++;
        return;
    }
    if (!strcmp(level, "high")) A->high++;
    else if (!strcmp(level, "medium")) A->medium++;
    else A->info++;
    fprintf(A->out, "%s:%d:%d: %s [%s]: %s\n", A->mod && A->mod->src ? A->mod->src->path : "?", line, col, level, what, msg);
}

/* text fixed in the source (a plain literal, or a constant) */
static bool fixed_text(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_STRING) return true;
    if (e->kind == EX_NAME && e->as.name.ref == REF_CONST) return true;
    if (e->kind == EX_BINARY && e->as.binary.op == TOK_PLUS) return fixed_text(e->as.binary.left) && fixed_text(e->as.binary.right);
    return false;
}

static bool has_prefix_run(const char *s, int len, const char *prefix, int min_after, const char *chars) {
    int pl = (int)strlen(prefix);
    for (int i = 0; i + pl <= len; i++) {
        if (memcmp(s + i, prefix, (size_t)pl) != 0) continue;
        int n = 0;
        while (i + pl + n < len && strchr(chars, s[i + pl + n]) && s[i + pl + n]) n++;
        if (n >= min_after) return true;
    }
    return false;
}

/* does a string literal look like a key or a private key? */
static const char *secret_kind(const char *s, int len) {
    const char *up = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    const char *word = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    if (has_prefix_run(s, len, "AKIA", 16, up)) return "an AWS access key";
    if (has_prefix_run(s, len, "ghp_", 30, word) || has_prefix_run(s, len, "github_pat_", 30, word)) return "a GitHub token";
    if (has_prefix_run(s, len, "xoxb-", 20, word) || has_prefix_run(s, len, "xoxp-", 20, word)) return "a Slack token";
    if (has_prefix_run(s, len, "sk-", 32, word)) return "an API secret key";
    if (has_prefix_run(s, len, "AIza", 30, word)) return "a Google API key";
    for (int i = 0; i + 11 <= len; i++)
        if (!memcmp(s + i, "PRIVATE KEY", 11)) return "a private key";
    return NULL;
}

static bool secret_name(const char *name) {
    char low[128];
    int n = 0;
    for (; name[n] && n < 127; n++) low[n] = (char)tolower((unsigned char)name[n]);
    low[n] = 0;
    const char *words[] = {"password", "passwd", "secret", "token", "api_key", "apikey", "private_key", "access_key"};
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (strstr(low, words[i])) return true;
    return false;
}

static void check_named_secret(Audit *A, const char *name, const Expr *v, int line, int col) {
    if (name && v && v->kind == EX_STRING && v->as.str.len >= 4 && secret_name(name)) {
        char msg[256];
        snprintf(msg, sizeof msg, "'%s' holds text written into the source; read secrets from the environment (sys.env) or a file kept out of version control", name);
        report(A, line, col, "medium", "secret", msg);
    }
}

static void walk_expr(Audit *A, Expr *e);
static void walk_block(Audit *A, Block *b);

static void check_call(Audit *A, Expr *e) {
    FnDecl *f = e->as.call.fn;
    if (!f || !f->mod || !f->mod->is_std) return;
    const char *mod = f->mod->name, *fn = f->generic_of ? f->generic_of->name : f->name;
    Expr *a0 = e->as.call.args.len ? e->as.call.args.items[0].value : NULL;
    if (!strcmp(mod, "os") && (!strcmp(fn, "run") || !strcmp(fn, "output")) && !fixed_text(a0))
        report(A, e->line, e->col, "high", "shell",
               "a shell command built from data: text with ; & | ` $( in it runs more commands. Pass the program and its arguments separately with os.run_args([...]) / os.output_args([...])");
    else if (!strcmp(mod, "os") && (!strcmp(fn, "run") || !strcmp(fn, "output")))
        report(A, e->line, e->col, "info", "shell", "runs a fixed shell command");
    if (((!strcmp(mod, "fs") && (!strcmp(fn, "write") || !strcmp(fn, "append") || !strcmp(fn, "remove"))) ||
         (!strcmp(mod, "os") && (!strcmp(fn, "remove_tree") || !strcmp(fn, "remove_dir") || !strcmp(fn, "rename")))) &&
        !fixed_text(a0))
        report(A, e->line, e->col, "info", "path", "a file changed at a path built from data: make sure it can't point outside where it should (\"..\", absolute paths)");
    if (((!strcmp(mod, "fs") && !strcmp(fn, "read")) || (!strcmp(mod, "os") && (!strcmp(fn, "list_dir") || !strcmp(fn, "walk") || !strcmp(fn, "size"))) ||
         (!strcmp(mod, "json") && !strcmp(fn, "load"))) &&
        !fixed_text(a0))
        report(A, e->line, e->col, "info", "path",
               "a file read at a path built from data: a request's path or a name from a user can reach any file (\"..\", absolute paths); build it with path.safe_join(folder, name)");
    if (!strcmp(mod, "path") && !strcmp(fn, "join") && e->as.call.args.len >= 2 && !fixed_text(e->as.call.args.items[1].value))
        report(A, e->line, e->col, "info", "path",
               "path.join(folder, x) with x from data: an absolute x replaces the folder and \"..\" leaves it; path.safe_join(folder, x) refuses both");
    if (!strcmp(mod, "os") && (!strcmp(fn, "run_args") || !strcmp(fn, "output_args"))) {
        Expr *prog = a0 && a0->kind == EX_LIST && a0->as.list.items.len ? a0->as.list.items.items[0] : NULL;
        if (!prog || !fixed_text(prog))
            report(A, e->line, e->col, "medium", "program",
                   "the program to run comes from data: whoever controls it chooses what runs. Name the program in the source: os.run_args([\"git\", ...])");
    }
    if (!strcmp(mod, "random") && A->secret_target && strcmp(fn, "token") && strcmp(fn, "secure_bytes") && strcmp(fn, "secure_between") && strcmp(fn, "seed")) {
        char msg[300];
        snprintf(msg, sizeof msg, "'%s' looks like a secret, but random.%s is guessable (its numbers follow from a few seen ones); use random.token, random.secure_bytes or random.secure_between",
                 A->secret_target, fn);
        report(A, e->line, e->col, "high", "random", msg);
    }
    if (!strcmp(mod, "websocket") && (!strcmp(fn, "upgrade") || !strcmp(fn, "serve") || !strcmp(fn, "serve_on"))) {
        bool origins = false;
        for (int i = 0; i < e->as.call.args.len; i++)
            if (!e->as.call.args.items[i].is_default && i < f->params.len && f->params.items[i].name && !strcmp(f->params.items[i].name, "origins")) origins = true;
        if (!origins)
            report(A, e->line, e->col, "info", "origin",
                   "a WebSocket server without origins=[...]: a browser lets any web page open one to it (with the visitor's cookies); list the pages of yours that may");
    }
    /* SQL text built from data (SQL injection): db.exec / run / query / one, and sqlite.query_as's SQL */
    Expr *sql = !strcmp(mod, "sqlite") && f->owner && (!strcmp(fn, "exec") || !strcmp(fn, "run") || !strcmp(fn, "query") || !strcmp(fn, "one")) ? a0
              : !strcmp(mod, "sqlite") && !f->owner && !strcmp(fn, "query_as") && e->as.call.args.len >= 2 ? e->as.call.args.items[1].value
                                                                                                      : NULL;
    if (sql && !fixed_text(sql))
        report(A, e->line, e->col, "high", "sql",
               "SQL built from data: a ' in it can change the statement (SQL injection). Put values in with ? and the list: db.run(\"... WHERE name = ?\", [sqlite.text(name)])");
    if (!strcmp(mod, "regex") && strcmp(fn, "check") && strcmp(fn, "escape") && a0 && !fixed_text(a0))
        report(A, e->line, e->col, "info", "regex", "a pattern built from data: an invalid one stops the program; check it first with regex.check (searches are never slow)");
    /* the network: certificate checks turned off, and servers */
    bool netmod = !strcmp(mod, "net") || !strcmp(mod, "http") || !strcmp(mod, "websocket");
    int vi = -1; /* verify's position (the checker puts keyword arguments in their places) */
    for (int k = 0; netmod && k < f->params.len; k++)
        if (f->params.items[k].name && !strcmp(f->params.items[k].name, "verify")) vi = k;
    for (int i = 0; netmod && i < e->as.call.args.len; i++) {
        Arg *a = &e->as.call.args.items[i];
        bool is_verify = a->name ? !strcmp(a->name, "verify") : i == vi;
        if (is_verify && !(a->value->kind == EX_BOOL && a->value->as.bool_lit))
            report(A, e->line, e->col, "high", "tls",
                   "verify=false: the server's certificate isn't checked, so anyone between the two computers can read and change everything. Trust a specific certificate with ca_file= instead");
    }
    if ((!strcmp(mod, "net") && (!strcmp(fn, "listen") || !strcmp(fn, "udp"))) || (!strcmp(mod, "http") && !strcmp(fn, "serve")) ||
        (!strcmp(mod, "websocket") && !strcmp(fn, "serve")))
        report(A, e->line, e->col, "info", "listen",
               "listens on the network: anyone who can reach this port can connect (host=\"127.0.0.1\" keeps it to this computer)");
}

static void walk_expr(Audit *A, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EX_STRING: {
        const char *k = secret_kind(e->as.str.bytes, e->as.str.len);
        if (k) {
            char msg[200];
            snprintf(msg, sizeof msg, "this text looks like %s; secrets in source code end up in version control and in the program", k);
            report(A, e->line, e->col, "medium", "secret", msg);
        }
        break;
    }
    case EX_CALL:
        check_call(A, e);
        walk_expr(A, e->as.call.callee);
        if (e->as.call.receiver) walk_expr(A, e->as.call.receiver);
        for (int i = 0; i < e->as.call.args.len; i++)
            if (!e->as.call.args.items[i].is_default) walk_expr(A, e->as.call.args.items[i].value);
        break;
    case EX_INTERP:
        for (int i = 0; i < e->as.interp.parts.len; i++) walk_expr(A, e->as.interp.parts.items[i].expr);
        break;
    case EX_UNARY: walk_expr(A, e->as.unary.operand); break;
    case EX_BINARY:
        walk_expr(A, e->as.binary.left);
        walk_expr(A, e->as.binary.right);
        break;
    case EX_COND:
        walk_expr(A, e->as.cond.cond);
        walk_expr(A, e->as.cond.then);
        walk_expr(A, e->as.cond.els);
        break;
    case EX_FIELD: case EX_SAFE_FIELD: walk_expr(A, e->as.field.object); break;
    case EX_INDEX:
        walk_expr(A, e->as.index.object);
        walk_expr(A, e->as.index.index);
        break;
    case EX_RANGE:
        walk_expr(A, e->as.range.lo);
        walk_expr(A, e->as.range.hi);
        break;
    case EX_LIST: case EX_TUPLE:
        for (int i = 0; i < e->as.list.items.len; i++) walk_expr(A, e->as.list.items.items[i]);
        break;
    case EX_DICT:
        for (int i = 0; i < e->as.dict.keys.len; i++) {
            walk_expr(A, e->as.dict.keys.items[i]);
            walk_expr(A, e->as.dict.values.items[i]);
        }
        break;
    case EX_TRY: walk_expr(A, e->as.try_.operand); break;
    case EX_BOX: walk_expr(A, e->as.box.operand); break;
    case EX_SPAWN: walk_expr(A, e->as.spawn.call); break;
    case EX_COMP:
        if (e->as.comp.loop) walk_block(A, e->as.comp.loop);
        else {
            for (int i = 0; i < e->as.comp.clauses.len; i++) walk_expr(A, e->as.comp.clauses.items[i].expr);
            walk_expr(A, e->as.comp.key);
            walk_expr(A, e->as.comp.elem);
        }
        if (e->as.comp.except) walk_block(A, &e->as.comp.except->body);
        break;
    case EX_LAMBDA: walk_expr(A, e->as.lambda.body); break;
    default: break;
    }
}

static void walk_stmt(Audit *A, Stmt *s) {
    if (!s) return;
    switch (s->kind) {
    case ST_EXPR: walk_expr(A, s->as.expr.expr); break;
    case ST_LET: {
        check_named_secret(A, s->as.let.name, s->as.let.init, s->line, s->col);
        const char *outer = A->secret_target;
        if (s->as.let.name && secret_name(s->as.let.name)) A->secret_target = s->as.let.name;
        walk_expr(A, s->as.let.init);
        A->secret_target = outer;
        break;
    }
    case ST_ASSIGN: {
        Expr *t = s->as.assign.target;
        const char *name = t->kind == EX_NAME ? t->as.name.name : t->kind == EX_FIELD ? t->as.field.name : NULL;
        check_named_secret(A, name, s->as.assign.value, s->line, s->col);
        walk_expr(A, t);
        const char *outer = A->secret_target;
        if (name && secret_name(name)) A->secret_target = name;
        walk_expr(A, s->as.assign.value);
        A->secret_target = outer;
        break;
    }
    case ST_IF:
        for (int i = 0; i < s->as.if_.conds.len; i++) {
            walk_expr(A, s->as.if_.conds.items[i]);
            walk_block(A, &s->as.if_.blocks.items[i]);
        }
        if (s->as.if_.has_else) walk_block(A, &s->as.if_.else_block);
        break;
    case ST_WHILE:
        walk_expr(A, s->as.while_.cond);
        walk_block(A, &s->as.while_.body);
        break;
    case ST_FOR:
        walk_expr(A, s->as.for_.iter);
        walk_block(A, &s->as.for_.body);
        break;
    case ST_RETURN: walk_expr(A, s->as.ret.value); break;
    case ST_RAISE: walk_expr(A, s->as.raise.value); break;
    case ST_MATCH:
        walk_expr(A, s->as.match.subject);
        for (int i = 0; i < s->as.match.arms.len; i++) walk_block(A, &s->as.match.arms.items[i].body);
        break;
    case ST_COMP_PUSH:
        walk_expr(A, s->as.push.key);
        walk_expr(A, s->as.push.value);
        break;
    case ST_UNPACK:
        for (int i = 0; i < s->as.unpack.targets.len; i++) walk_expr(A, s->as.unpack.targets.items[i]);
        walk_expr(A, s->as.unpack.value);
        break;
    case ST_DEFER: walk_block(A, &s->as.defer.body); break;
    case ST_ARENA: walk_block(A, &s->as.arena.body); break;
    case ST_UNSAFE:
        report(A, s->line, s->col, "medium", "unsafe",
               "an unsafe: block: raw memory with no bounds or overflow checks; a mistake here can corrupt memory like in C");
        walk_block(A, &s->as.unsafe.body);
        break;
    default: break;
    }
    if (s->except) walk_block(A, &s->except->body);
}

static void walk_block(Audit *A, Block *b) {
    for (int i = 0; b && i < b->len; i++) walk_stmt(A, b->items[i]);
}

static void walk_fn(Audit *A, FnDecl *f) {
    if (!f || !f->mod || f->mod->is_std || f->is_generic) return;
    A->mod = f->mod;
    if (f->is_extern) {
        char msg[256];
        snprintf(msg, sizeof msg, "extern function '%s' calls C (%s): its memory safety is up to the C code", f->name, f->c_name ? f->c_name : f->name);
        report(A, f->line, f->col, "medium", "extern", msg);
        return;
    }
    A->secret_target = secret_name(f->name) ? f->name : NULL; /* fn new_token(): what it returns is a secret */
    walk_block(A, &f->body);
    A->secret_target = NULL;
}

int audit_report(Module *m, bool all, bool release, FILE *out) {
    Audit A = {out, all, 0, 0, 0, NULL, NULL};
    for (int i = 0; i < m->consts.len; i++) {
        ConstDecl *k = m->consts.items[i];
        if (!k->mod || k->mod->is_std) continue;
        A.mod = k->mod;
        check_named_secret(&A, k->name, k->value, k->line, k->col);
        walk_expr(&A, k->value);
    }
    for (int i = 0; i < m->structs.len; i++) {
        StructDecl *s = m->structs.items[i];
        if (!s->mod || s->mod->is_std) continue;
        A.mod = s->mod;
        for (int k = 0; k < s->fields.len; k++) {
            check_named_secret(&A, s->fields.items[k].name, s->fields.items[k].default_value, s->fields.items[k].line, s->fields.items[k].col);
            walk_expr(&A, s->fields.items[k].default_value);
        }
        for (int k = 0; k < s->methods.len; k++) walk_fn(&A, s->methods.items[k]);
    }
    for (int i = 0; i < m->fns.len; i++) walk_fn(&A, m->fns.items[i]);
    for (int i = 0; i < m->instances.len; i++) walk_fn(&A, m->instances.items[i]);
    if (m->main && m->main->is_script) walk_fn(&A, m->main);
    if (release)
        fprintf(out, "note: --release turns off integer-overflow checks; bounds checks, memory safety and the other checks stay on\n");
    fprintf(out, "audit: %d high, %d medium, %d info%s\n", A.high, A.medium, A.info, A.all ? "" : " (--all shows info)");
    return A.high || A.medium ? 1 : 0;
}
