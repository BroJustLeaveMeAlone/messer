/* tiny_ref.c: the tiny interpreter written by hand in C, as the baseline for
 * examples/tiny (same algorithm: tokens, a tree of nodes, a tree-walking
 * evaluator with a hash map per scope; text and lists are reference counted
 * and copied on write, so values behave as in the Messer version).
 *   gcc -O2 -o tiny_ref tiny_ref.c -lm && tiny_ref bench.tiny */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die(int line, const char *msg) {
    fprintf(stderr, "error: line %d: %s\n", line, msg);
    exit(1);
}

/* ---- text and lists: reference counted ---- */
typedef struct {
    int rc, len;
    char data[];
} Str;

static Str *str_new(const char *s, int n) {
    Str *t = malloc(sizeof(Str) + n + 1);
    t->rc = 1;
    t->len = n;
    memcpy(t->data, s, n);
    t->data[n] = 0;
    return t;
}
static void str_release(Str *s) {
    if (s && --s->rc == 0) free(s);
}

enum { V_NUM, V_STR, V_BOOL, V_NIL, V_LIST };
typedef struct List List;
typedef struct {
    int tag;
    union {
        double num;
        Str *s;
        int b;
        List *l;
    };
} Value;
struct List {
    int rc, len, cap;
    Value *items;
};

static Value nil_v(void) { Value v = {V_NIL, {0}}; return v; }
static Value num_v(double x) { Value v = {V_NUM, {.num = x}}; return v; }
static Value bool_v(int b) { Value v = {V_BOOL, {.b = b}}; return v; }

static void retain(Value v) {
    if (v.tag == V_STR) v.s->rc++;
    else if (v.tag == V_LIST) v.l->rc++;
}
static void release(Value v);
static void list_release(List *l) {
    if (--l->rc) return;
    for (int i = 0; i < l->len; i++) release(l->items[i]);
    free(l->items);
    free(l);
}
static void release(Value v) {
    if (v.tag == V_STR) str_release(v.s);
    else if (v.tag == V_LIST) list_release(v.l);
}
static List *list_new(int cap) {
    List *l = malloc(sizeof(List));
    l->rc = 1;
    l->len = 0;
    l->cap = cap < 4 ? 4 : cap;
    l->items = malloc(sizeof(Value) * l->cap);
    return l;
}
static void list_push(List *l, Value v) { /* v owned */
    if (l->len == l->cap) {
        l->cap *= 2;
        l->items = realloc(l->items, sizeof(Value) * l->cap);
    }
    l->items[l->len++] = v;
}
/* the list in *slot, unshared (copied when someone else holds it) */
static List *list_unique(List **slot) {
    List *l = *slot;
    if (l->rc == 1) return l;
    List *c = list_new(l->len);
    for (int i = 0; i < l->len; i++) {
        retain(l->items[i]);
        c->items[i] = l->items[i];
    }
    c->len = l->len;
    l->rc--;
    *slot = c;
    return c;
}

static int value_eq(Value a, Value b) {
    if (a.tag != b.tag) return 0;
    switch (a.tag) {
    case V_NUM: return a.num == b.num;
    case V_STR: return a.s->len == b.s->len && memcmp(a.s->data, b.s->data, a.s->len) == 0;
    case V_BOOL: return a.b == b.b;
    case V_NIL: return 1;
    default:
        if (a.l->len != b.l->len) return 0;
        for (int i = 0; i < a.l->len; i++)
            if (!value_eq(a.l->items[i], b.l->items[i])) return 0;
        return 1;
    }
}

/* ---- a growable byte buffer ---- */
typedef struct {
    char *p;
    int len, cap;
} Buf;
static void buf_put(Buf *b, const char *s, int n) {
    if (b->len + n + 1 > b->cap) {
        b->cap = (b->len + n + 1) * 2;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
}
static void show(Buf *b, Value v, int quoted) {
    char tmp[64];
    switch (v.tag) {
    case V_NUM:
        if (v.num == floor(v.num) && fabs(v.num) < 1e15) snprintf(tmp, sizeof tmp, "%lld", (long long)v.num);
        else snprintf(tmp, sizeof tmp, "%.17g", v.num);
        buf_put(b, tmp, strlen(tmp));
        break;
    case V_STR:
        if (quoted) buf_put(b, "\"", 1);
        buf_put(b, v.s->data, v.s->len);
        if (quoted) buf_put(b, "\"", 1);
        break;
    case V_BOOL: buf_put(b, v.b ? "true" : "false", v.b ? 4 : 5); break;
    case V_NIL: buf_put(b, "nil", 3); break;
    default:
        buf_put(b, "[", 1);
        for (int i = 0; i < v.l->len; i++) {
            if (i) buf_put(b, ", ", 2);
            show(b, v.l->items[i], 1);
        }
        buf_put(b, "]", 1);
    }
}

static char *dupn(const char *s, int n) {
    char *d = malloc(n + 1);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

/* ---- tokens ---- */
enum { T_NUM, T_STR, T_NAME, T_KW, T_OP, T_EOF };
typedef struct {
    int kind, line;
    char *text;
} Token;
static const char *KEYWORDS[] = {"fn", "let", "if", "else", "while", "for", "in", "return", "true", "false",
                                 "nil", "and", "or", "not", "break", "continue"};

static Token *lex(const char *src, int *count) {
    int cap = 256, n = 0, line = 1, i = 0, len = strlen(src);
    Token *t = malloc(sizeof(Token) * cap);
#define PUSH(k, s, l)                                   \
    do {                                                \
        if (n == cap) t = realloc(t, sizeof(Token) * (cap *= 2)); \
        t[n].kind = k;                                  \
        t[n].line = line;                               \
        t[n].text = dupn(s, l);                             \
        n++;                                            \
    } while (0)
    while (i < len) {
        char c = src[i];
        if (c == '\n') line++, i++;
        else if (c == ' ' || c == '\t' || c == '\r') i++;
        else if (c == '#') while (i < len && src[i] != '\n') i++;
        else if (c >= '0' && c <= '9') {
            int s = i;
            while (i < len && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.')) i++;
            PUSH(T_NUM, src + s, i - s);
        } else if (c == '_' || (c | 32) >= 'a' && (c | 32) <= 'z') {
            int s = i;
            while (i < len && (src[i] == '_' || ((src[i] | 32) >= 'a' && (src[i] | 32) <= 'z') || (src[i] >= '0' && src[i] <= '9'))) i++;
            int kw = 0;
            for (size_t k = 0; k < sizeof KEYWORDS / sizeof *KEYWORDS; k++)
                if ((int)strlen(KEYWORDS[k]) == i - s && !strncmp(KEYWORDS[k], src + s, i - s)) kw = 1;
            PUSH(kw ? T_KW : T_NAME, src + s, i - s);
        } else if (c == '"') {
            i++;
            Buf b = {0};
            while (i < len && src[i] != '"') {
                char ch = src[i];
                if (ch == '\\' && i + 1 < len) {
                    i++;
                    ch = src[i] == 'n' ? '\n' : src[i] == 't' ? '\t' : src[i];
                } else if (ch == '\n') line++;
                buf_put(&b, &ch, 1);
                i++;
            }
            if (i >= len) die(line, "this text never ends");
            i++;
            PUSH(T_STR, b.p ? b.p : "", b.len);
            free(b.p);
        } else {
            if (i + 1 < len) {
                char two[3] = {c, src[i + 1], 0};
                if (!strcmp(two, "==") || !strcmp(two, "!=") || !strcmp(two, "<=") || !strcmp(two, ">=") ||
                    !strcmp(two, "+=") || !strcmp(two, "-=")) {
                    PUSH(T_OP, two, 2);
                    i += 2;
                    continue;
                }
            }
            if (!strchr("+-*/%<>=()[]{},.;", c)) die(line, "unexpected character");
            PUSH(T_OP, src + i, 1);
            i++;
        }
    }
    PUSH(T_EOF, "", 0);
    *count = n;
    return t;
}

/* ---- the tree ---- */
enum { N_NUM, N_STR, N_BOOL, N_NIL, N_NAME, N_LIST, N_INDEX, N_UNARY, N_BINARY, N_CALL, N_FNDEF, N_LET, N_ASSIGN,
       N_SETINDEX, N_PUSH, N_IF, N_WHILE, N_FOR, N_RETURN, N_BREAK, N_CONTINUE, N_EXPR };
typedef struct Node Node;
typedef struct {
    Node **v;
    int n, cap;
} Nodes;
struct Node {
    int kind, line;
    double num;
    int b;
    char *name, *op;
    Str *str;
    Nodes kids, then, els, body;
    char **params;
    int nparams;
};
static void nodes_push(Nodes *ns, Node *x) {
    if (ns->n == ns->cap) ns->v = realloc(ns->v, sizeof(Node *) * (ns->cap = ns->cap ? ns->cap * 2 : 4));
    ns->v[ns->n++] = x;
}
static Node *node(int kind, int line) {
    Node *x = calloc(1, sizeof(Node));
    x->kind = kind;
    x->line = line;
    return x;
}

typedef struct {
    Token *t;
    int pos;
} Parser;
static int at(Parser *p, const char *s) {
    Token *k = &p->t[p->pos];
    return (k->kind == T_OP || k->kind == T_KW) && !strcmp(k->text, s);
}
static void expect(Parser *p, const char *s) {
    if (!at(p, s)) die(p->t[p->pos].line, "unexpected token");
    p->pos++;
}
static char *name(Parser *p) {
    if (p->t[p->pos].kind != T_NAME) die(p->t[p->pos].line, "expected a name");
    return p->t[p->pos++].text;
}
static Node *expr(Parser *p);
static Node *statement(Parser *p);
static Nodes block(Parser *p) {
    Nodes out = {0};
    expect(p, "{");
    while (!at(p, "}")) {
        if (p->t[p->pos].kind == T_EOF) die(p->t[p->pos].line, "expected '}'");
        nodes_push(&out, statement(p));
    }
    p->pos++;
    return out;
}
static Node *if_rest(Parser *p) {
    int line = p->t[p->pos].line;
    p->pos++;
    Node *x = node(N_IF, line);
    nodes_push(&x->kids, expr(p));
    x->then = block(p);
    if (at(p, "else")) {
        p->pos++;
        if (at(p, "if")) nodes_push(&x->els, if_rest(p));
        else x->els = block(p);
    }
    return x;
}
static Node *statement(Parser *p) {
    Token *tok = &p->t[p->pos];
    int line = tok->line;
    if (tok->kind == T_KW) {
        if (!strcmp(tok->text, "fn")) {
            p->pos++;
            Node *x = node(N_FNDEF, line);
            x->name = name(p);
            expect(p, "(");
            x->params = malloc(sizeof(char *) * 16);
            while (!at(p, ")")) {
                x->params[x->nparams++] = name(p);
                if (!at(p, ")")) expect(p, ",");
            }
            p->pos++;
            x->body = block(p);
            return x;
        }
        if (!strcmp(tok->text, "let")) {
            p->pos++;
            Node *x = node(N_LET, line);
            x->name = name(p);
            expect(p, "=");
            nodes_push(&x->kids, expr(p));
            return x;
        }
        if (!strcmp(tok->text, "if")) return if_rest(p);
        if (!strcmp(tok->text, "while")) {
            p->pos++;
            Node *x = node(N_WHILE, line);
            nodes_push(&x->kids, expr(p));
            x->body = block(p);
            return x;
        }
        if (!strcmp(tok->text, "for")) {
            p->pos++;
            Node *x = node(N_FOR, line);
            x->name = name(p);
            expect(p, "in");
            nodes_push(&x->kids, expr(p));
            x->body = block(p);
            return x;
        }
        if (!strcmp(tok->text, "return")) {
            p->pos++;
            Node *x = node(N_RETURN, line);
            if (!at(p, "}")) nodes_push(&x->kids, expr(p));
            return x;
        }
        if (!strcmp(tok->text, "break")) return p->pos++, node(N_BREAK, line);
        if (!strcmp(tok->text, "continue")) return p->pos++, node(N_CONTINUE, line);
    }
    if (tok->kind == T_NAME) {
        Token *nxt = &p->t[p->pos + 1];
        if (nxt->kind == T_OP && (!strcmp(nxt->text, "=") || !strcmp(nxt->text, "+=") || !strcmp(nxt->text, "-="))) {
            p->pos += 2;
            Node *x = node(N_ASSIGN, line);
            x->name = tok->text;
            x->op = nxt->text;
            nodes_push(&x->kids, expr(p));
            return x;
        }
        if (nxt->kind == T_OP && !strcmp(nxt->text, ".") && !strcmp(p->t[p->pos + 2].text, "push")) {
            p->pos += 3;
            expect(p, "(");
            Node *x = node(N_PUSH, line);
            x->name = tok->text;
            nodes_push(&x->kids, expr(p));
            expect(p, ")");
            return x;
        }
        if (nxt->kind == T_OP && !strcmp(nxt->text, "[")) {
            int save = p->pos;
            p->pos += 2;
            Node *idx = expr(p);
            expect(p, "]");
            if (at(p, "=")) {
                p->pos++;
                Node *x = node(N_SETINDEX, line);
                x->name = tok->text;
                nodes_push(&x->kids, idx);
                nodes_push(&x->kids, expr(p));
                return x;
            }
            p->pos = save;
        }
    }
    Node *x = node(N_EXPR, line);
    nodes_push(&x->kids, expr(p));
    return x;
}
static Node *unary(Parser *p);
static const char *LEVELS[5][7] = {{"or"}, {"and"}, {"==", "!=", "<", "<=", ">", ">="}, {"+", "-"}, {"*", "/", "%"}};
static Node *binary(Parser *p, int level) {
    if (level == 5) return unary(p);
    Node *left = binary(p, level + 1);
    for (;;) {
        Token *tok = &p->t[p->pos];
        int hit = 0;
        if (tok->kind == T_OP || tok->kind == T_KW)
            for (int k = 0; k < 7 && LEVELS[level][k]; k++) hit |= !strcmp(LEVELS[level][k], tok->text);
        if (!hit) return left;
        p->pos++;
        Node *x = node(N_BINARY, tok->line);
        x->op = tok->text;
        nodes_push(&x->kids, left);
        nodes_push(&x->kids, binary(p, level + 1));
        left = x;
    }
}
static Node *primary(Parser *p);
static Node *unary(Parser *p) {
    Token *tok = &p->t[p->pos];
    if (at(p, "-") || at(p, "not")) {
        p->pos++;
        Node *x = node(N_UNARY, tok->line);
        x->op = tok->text;
        nodes_push(&x->kids, unary(p));
        return x;
    }
    Node *x = primary(p);
    while (at(p, "[")) {
        int line = p->t[p->pos].line;
        p->pos++;
        Node *ix = node(N_INDEX, line);
        nodes_push(&ix->kids, x);
        nodes_push(&ix->kids, expr(p));
        expect(p, "]");
        x = ix;
    }
    return x;
}
static Node *primary(Parser *p) {
    Token *tok = &p->t[p->pos++];
    if (tok->kind == T_NUM) {
        Node *x = node(N_NUM, tok->line);
        x->num = strtod(tok->text, NULL);
        return x;
    }
    if (tok->kind == T_STR) {
        Node *x = node(N_STR, tok->line);
        x->str = str_new(tok->text, strlen(tok->text));
        return x;
    }
    if (tok->kind == T_NAME) {
        if (at(p, "(")) {
            p->pos++;
            Node *x = node(N_CALL, tok->line);
            x->name = tok->text;
            while (!at(p, ")")) {
                nodes_push(&x->kids, expr(p));
                if (!at(p, ")")) expect(p, ",");
            }
            p->pos++;
            return x;
        }
        Node *x = node(N_NAME, tok->line);
        x->name = tok->text;
        return x;
    }
    if (tok->kind == T_KW) {
        if (!strcmp(tok->text, "true") || !strcmp(tok->text, "false")) {
            Node *x = node(N_BOOL, tok->line);
            x->b = tok->text[0] == 't';
            return x;
        }
        if (!strcmp(tok->text, "nil")) return node(N_NIL, tok->line);
    }
    if (tok->kind == T_OP && !strcmp(tok->text, "(")) {
        Node *x = expr(p);
        expect(p, ")");
        return x;
    }
    if (tok->kind == T_OP && !strcmp(tok->text, "[")) {
        Node *x = node(N_LIST, tok->line);
        while (!at(p, "]")) {
            nodes_push(&x->kids, expr(p));
            if (!at(p, "]")) expect(p, ",");
        }
        p->pos++;
        return x;
    }
    die(tok->line, "expected a value");
    return NULL;
}
static Node *expr(Parser *p) { return binary(p, 0); }

/* ---- scopes: hash maps from names to values ---- */
typedef struct {
    char *key; /* NULL: empty */
    uint64_t hash;
    Value val;
} Slot;
typedef struct {
    Slot *s;
    int n, cap;
} Map;
static uint64_t hash_str(const char *s) {
    uint64_t h = 1469598103934665603ull;
    while (*s) h = (h ^ (unsigned char)*s++) * 1099511628211ull;
    return h;
}
static Slot *map_find(Map *m, const char *k, uint64_t h) {
    if (!m->cap) return NULL;
    for (int i = h & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        if (!m->s[i].key) return NULL;
        if (m->s[i].hash == h && !strcmp(m->s[i].key, k)) return &m->s[i];
    }
}
static void map_put(Map *m, char *k, uint64_t h, Value v) { /* v owned */
    Slot *f = map_find(m, k, h);
    if (f) {
        release(f->val);
        f->val = v;
        return;
    }
    if ((m->n + 1) * 2 > m->cap) {
        Map b = {calloc(m->cap ? m->cap * 2 : 8, sizeof(Slot)), 0, m->cap ? m->cap * 2 : 8};
        for (int i = 0; i < m->cap; i++)
            if (m->s[i].key) map_put(&b, m->s[i].key, m->s[i].hash, m->s[i].val);
        free(m->s);
        *m = b;
    }
    int i = h & (m->cap - 1);
    while (m->s[i].key) i = (i + 1) & (m->cap - 1);
    m->s[i].key = k;
    m->s[i].hash = h;
    m->s[i].val = v;
    m->n++;
}
static void map_free(Map *m) {
    for (int i = 0; i < m->cap; i++)
        if (m->s[i].key) release(m->s[i].val);
    free(m->s);
}

/* ---- the evaluator ---- */
typedef struct {
    char *name;
    char **params;
    int nparams;
    Nodes *body;
} Func;
static Func funcs[256];
static int nfuncs;
static Map globals;
static Map frames[10000];
static int nframes;
static int returning, breaking;
static Value ret;
static long calls;

static Map *scope(void) { return nframes ? &frames[nframes - 1] : &globals; }
static Value lookup(const char *n, int line) {
    uint64_t h = hash_str(n);
    Slot *s = nframes ? map_find(&frames[nframes - 1], n, h) : NULL;
    if (!s) s = map_find(&globals, n, h);
    if (!s) die(line, "not defined");
    retain(s->val);
    return s->val;
}
static Slot *place(const char *n, int line) {
    uint64_t h = hash_str(n);
    Slot *s = nframes ? map_find(&frames[nframes - 1], n, h) : NULL;
    if (!s) s = map_find(&globals, n, h);
    if (!s) die(line, "not defined (use let)");
    return s;
}
static int truthy(Value v) {
    switch (v.tag) {
    case V_NUM: return v.num != 0;
    case V_STR: return v.s->len > 0;
    case V_BOOL: return v.b;
    case V_NIL: return 0;
    default: return v.l->len > 0;
    }
}
static Value binop(const char *op, Value a, Value b, int line) { /* a, b owned */
    Value r = nil_v();
    if (!strcmp(op, "==") || !strcmp(op, "!=")) {
        int eq = value_eq(a, b);
        r = bool_v(op[0] == '=' ? eq : !eq);
    } else if (a.tag == V_NUM && b.tag == V_NUM) {
        double x = a.num, y = b.num;
        switch (op[0]) {
        case '+': r = num_v(x + y); break;
        case '-': r = num_v(x - y); break;
        case '*': r = num_v(x * y); break;
        case '/': if (y == 0) die(line, "division by zero"); r = num_v(x / y); break;
        case '%': if (y == 0) die(line, "division by zero"); r = num_v(x - y * floor(x / y)); break;
        case '<': r = bool_v(op[1] ? x <= y : x < y); break;
        case '>': r = bool_v(op[1] ? x >= y : x > y); break;
        default: die(line, "bad operator");
        }
    } else if (a.tag == V_STR && op[0] == '+') {
        Buf bf = {0};
        buf_put(&bf, a.s->data, a.s->len);
        show(&bf, b, 0);
        r.tag = V_STR;
        r.s = str_new(bf.p, bf.len);
        free(bf.p);
    } else if (a.tag == V_STR && b.tag == V_STR) {
        int c = strcmp(a.s->data, b.s->data);
        switch (op[0]) {
        case '<': r = bool_v(op[1] ? c <= 0 : c < 0); break;
        case '>': r = bool_v(op[1] ? c >= 0 : c > 0); break;
        default: die(line, "bad operator on text");
        }
    } else if (a.tag == V_LIST && b.tag == V_LIST && op[0] == '+') {
        List *l = list_new(a.l->len + b.l->len);
        for (int i = 0; i < a.l->len; i++) retain(a.l->items[i]), list_push(l, a.l->items[i]);
        for (int i = 0; i < b.l->len; i++) retain(b.l->items[i]), list_push(l, b.l->items[i]);
        r.tag = V_LIST;
        r.l = l;
    } else {
        die(line, "can't use this operator on these values");
    }
    release(a);
    release(b);
    return r;
}
static void exec_block(Nodes *body);
static Value eval(Node *n);
static Value call(Node *n) {
    Value vals[64];
    int nv = n->kids.n;
    for (int i = 0; i < nv; i++) vals[i] = eval(n->kids.v[i]);
    Value r = nil_v();
    if (!strcmp(n->name, "print")) {
        Buf b = {0};
        for (int i = 0; i < nv; i++) {
            if (i) buf_put(&b, " ", 1);
            show(&b, vals[i], 0);
        }
        buf_put(&b, "\n", 1);
        fwrite(b.p, 1, b.len, stdout);
        free(b.p);
    } else if (!strcmp(n->name, "len")) {
        r = num_v(vals[0].tag == V_LIST ? vals[0].l->len : vals[0].s->len);
    } else if (!strcmp(n->name, "range")) {
        int k = (int)vals[0].num;
        List *l = list_new(k);
        for (int i = 0; i < k; i++) list_push(l, num_v(i));
        r.tag = V_LIST;
        r.l = l;
    } else if (!strcmp(n->name, "str")) {
        Buf b = {0};
        show(&b, vals[0], 0);
        r.tag = V_STR;
        r.s = str_new(b.p ? b.p : "", b.len);
        free(b.p);
    } else {
        Func *f = NULL;
        for (int i = 0; i < nfuncs; i++)
            if (!strcmp(funcs[i].name, n->name)) f = &funcs[i];
        if (!f) die(n->line, "no such function");
        if (f->nparams != nv) die(n->line, "wrong number of values");
        Map *fr = &frames[nframes++];
        memset(fr, 0, sizeof *fr);
        for (int i = 0; i < nv; i++) {
            retain(vals[i]);
            map_put(fr, f->params[i], hash_str(f->params[i]), vals[i]);
        }
        calls++;
        exec_block(f->body);
        map_free(fr);
        nframes--;
        if (returning) {
            returning = 0;
            r = ret;
            ret = nil_v();
        }
    }
    for (int i = 0; i < nv; i++) release(vals[i]);
    return r;
}
static Value eval(Node *n) {
    switch (n->kind) {
    case N_NUM: return num_v(n->num);
    case N_STR: { Value v = {V_STR, {.s = n->str}}; n->str->rc++; return v; }
    case N_BOOL: return bool_v(n->b);
    case N_NIL: return nil_v();
    case N_NAME: return lookup(n->name, n->line);
    case N_LIST: {
        List *l = list_new(n->kids.n);
        for (int i = 0; i < n->kids.n; i++) list_push(l, eval(n->kids.v[i]));
        Value v = {V_LIST, {.l = l}};
        return v;
    }
    case N_INDEX: {
        Value o = eval(n->kids.v[0]), ix = eval(n->kids.v[1]);
        int i = (int)ix.num;
        Value r;
        if (o.tag == V_LIST) {
            if (i < 0 || i >= o.l->len) die(n->line, "index out of range");
            r = o.l->items[i];
            retain(r);
        } else if (o.tag == V_STR) {
            if (i < 0 || i >= o.s->len) die(n->line, "index out of range");
            r.tag = V_STR;
            r.s = str_new(o.s->data + i, 1);
        } else {
            die(n->line, "can't index this");
        }
        release(o);
        return r;
    }
    case N_UNARY: {
        Value x = eval(n->kids.v[0]);
        if (n->op[0] == 'n') {
            int t = truthy(x);
            release(x);
            return bool_v(!t);
        }
        if (x.tag != V_NUM) die(n->line, "can't negate");
        return num_v(-x.num);
    }
    case N_BINARY: {
        if (!strcmp(n->op, "and") || !strcmp(n->op, "or")) {
            Value a = eval(n->kids.v[0]);
            if (truthy(a) == (n->op[0] == 'o')) return a;
            release(a);
            return eval(n->kids.v[1]);
        }
        Value a = eval(n->kids.v[0]);
        Value b = eval(n->kids.v[1]);
        return binop(n->op, a, b, n->line);
    }
    case N_CALL: return call(n);
    default: die(n->line, "not a value"); return nil_v();
    }
}
static void exec(Node *st) {
    switch (st->kind) {
    case N_FNDEF: {
        Func *f = NULL;
        for (int i = 0; i < nfuncs; i++)
            if (!strcmp(funcs[i].name, st->name)) f = &funcs[i];
        if (!f) f = &funcs[nfuncs++];
        f->name = st->name;
        f->params = st->params;
        f->nparams = st->nparams;
        f->body = &st->body;
        break;
    }
    case N_LET: {
        Value v = eval(st->kids.v[0]);
        map_put(scope(), st->name, hash_str(st->name), v);
        break;
    }
    case N_ASSIGN: {
        Value v = eval(st->kids.v[0]);
        Slot *s = place(st->name, st->line);
        if (st->op[0] != '=') {
            retain(s->val);
            char op[2] = {st->op[0], 0};
            v = binop(op, s->val, v, st->line);
            s = place(st->name, st->line);
        }
        release(s->val);
        s->val = v;
        break;
    }
    case N_SETINDEX: {
        Value ix = eval(st->kids.v[0]);
        Value v = eval(st->kids.v[1]);
        Slot *s = place(st->name, st->line);
        if (s->val.tag != V_LIST) die(st->line, "not a list");
        List *l = list_unique(&s->val.l);
        int i = (int)ix.num;
        if (i < 0 || i >= l->len) die(st->line, "index out of range");
        release(l->items[i]);
        l->items[i] = v;
        break;
    }
    case N_PUSH: {
        Value v = eval(st->kids.v[0]);
        Slot *s = place(st->name, st->line);
        if (s->val.tag != V_LIST) die(st->line, "not a list");
        list_push(list_unique(&s->val.l), v);
        break;
    }
    case N_IF: {
        Value c = eval(st->kids.v[0]);
        int t = truthy(c);
        release(c);
        exec_block(t ? &st->then : &st->els);
        break;
    }
    case N_WHILE:
        for (;;) {
            Value c = eval(st->kids.v[0]);
            int t = truthy(c);
            release(c);
            if (!t) break;
            exec_block(&st->body);
            if (returning) return;
            if (breaking == 1) {
                breaking = 0;
                break;
            }
            breaking = 0;
        }
        break;
    case N_FOR: {
        Value seq = eval(st->kids.v[0]);
        if (seq.tag != V_LIST) die(st->line, "can't loop over this");
        for (int i = 0; i < seq.l->len; i++) {
            retain(seq.l->items[i]);
            map_put(scope(), st->name, hash_str(st->name), seq.l->items[i]);
            exec_block(&st->body);
            if (returning) break;
            if (breaking == 1) {
                breaking = 0;
                break;
            }
            breaking = 0;
        }
        release(seq);
        break;
    }
    case N_RETURN:
        ret = st->kids.n ? eval(st->kids.v[0]) : nil_v();
        returning = 1;
        break;
    case N_BREAK: breaking = 1; break;
    case N_CONTINUE: breaking = 2; break;
    default: release(eval(st->kids.v[0])); break;
    }
}
static void exec_block(Nodes *body) {
    for (int i = 0; i < body->n; i++) {
        exec(body->v[i]);
        if (returning || breaking) return;
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        printf("usage: tiny_ref <program.tiny>\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        printf("can't read %s\n", argv[1]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *src = malloc(n + 1);
    src[fread(src, 1, n, f)] = 0;
    fclose(f);
    int ntok;
    Token *toks = lex(src, &ntok);
    Parser p = {toks, 0};
    Nodes prog = {0};
    while (toks[p.pos].kind != T_EOF) nodes_push(&prog, statement(&p));
    exec_block(&prog);
    printf("(%ld calls)\n", calls);
    return 0;
}
