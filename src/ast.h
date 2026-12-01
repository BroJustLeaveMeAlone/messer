#ifndef MESSER_AST_H
#define MESSER_AST_H

/*
 * The syntax tree. The parser builds it; the checker fills in the
 * "set by the checker" fields (types, resolved names, call targets);
 * the code generator reads both.
 */

#include "common.h"
#include "token.h"

typedef struct Type Type;
typedef struct TypeExpr TypeExpr;
typedef struct Expr Expr;
typedef struct Stmt Stmt;
typedef struct FnDecl FnDecl;
typedef struct StructDecl StructDecl;
typedef struct ConstDecl ConstDecl;
typedef struct EnumDecl EnumDecl;
typedef struct IfaceDecl IfaceDecl;
typedef struct ModuleInfo ModuleInfo;
typedef struct Local Local;
/* Local.why: why the ownership pass couldn't avoid a reference (--explain) */
enum { WHY_NONE, WHY_LAMBDA_DEFER, WHY_SOURCE_WRITTEN, WHY_SOURCE_MOVED, WHY_KEPT_USE, WHY_CAPTURED, WHY_IN_DEFER };

typedef Vec(Expr *) ExprList;
typedef Vec(Stmt *) Block;
typedef Vec(const char *) NameList;
typedef Vec(StructDecl *) StructList;
typedef Vec(ConstDecl *) ConstList;
typedef Vec(EnumDecl *) EnumList;
typedef Vec(IfaceDecl *) IfaceList;

/* ------------------------------------------------------------------ */
/* Semantic types                                                      */
/* ------------------------------------------------------------------ */

typedef enum {
    TY_ERROR, /* poison: an error was already reported */
    TY_VOID,  /* "no value": functions without a return type */
    TY_BOOL,
    TY_INT,
    TY_FLOAT,
    TY_TXT,
    TY_STRUCT,
    TY_LIST,
    TY_ENUM,
    TY_OPTIONAL, /* T? : elem is T */
    TY_RESULT,   /* T! : elem is T (or the void type for `-> !`) */
    TY_ERRVAL,   /* the built-in Error type (holds a message) */
    TY_DICT,     /* dict[key, elem] */
    TY_INTERFACE,
    TY_TUPLE, /* (int, txt): elems */
    TY_FN,    /* fn(int, txt) -> bool: parameter types in elems, result in elem */
    TY_PTR,   /* ptr[T]: a raw pointer to T (inside unsafe only); T in elem */
    TY_TASK,  /* task[R]: a running spawn f(...); R (f's return type, possibly R! or nothing) in elem */
    TY_CHAN,  /* channel[T]: a shared queue of T values between threads; T in elem */
} TypeKind;

struct Type {
    TypeKind kind;
    const char *name; /* "int", "u8", "Player", ... */
    int bits;         /* TY_INT / TY_FLOAT */
    bool is_signed;   /* TY_INT */
    StructDecl *decl; /* TY_STRUCT */
    Type *elem;       /* TY_LIST: element type; TY_OPTIONAL: the wrapped type */
    EnumDecl *enum_decl; /* TY_ENUM */
    Type *key;           /* TY_DICT: key type (elem is the value type) */
    IfaceDecl *iface;    /* TY_INTERFACE */
    Type **elems;        /* TY_TUPLE */
    int nelems;
};

/* ------------------------------------------------------------------ */
/* Type syntax (what the programmer wrote)                             */
/* ------------------------------------------------------------------ */

typedef enum {
    TE_NAME,     /* int, Player, list[int] */
    TE_OPTIONAL, /* T? */
    TE_RESULT,   /* T!  (inner is NULL for a bare `!`) */
    TE_REF,      /* &T */
    TE_TUPLE,    /* (T1, T2): the types are in args */
    TE_FN,       /* fn(T1, T2) -> R: parameters in args, result in inner (NULL: none) */
} TypeExprKind;

struct TypeExpr {
    TypeExprKind kind;
    int line, col;
    const char *name;       /* TE_NAME */
    const char *qualifier;  /* TE_NAME: geometry in geometry.Circle, or NULL */
    Vec(TypeExpr *) args;   /* TE_NAME generic arguments */
    TypeExpr *inner;        /* TE_OPTIONAL / TE_RESULT / TE_REF */
    Type *resolved;         /* made by the checker for code it writes: the type itself, no name to look up */
};

/* ------------------------------------------------------------------ */
/* Locals (variables, parameters, loop variables)                      */
/* ------------------------------------------------------------------ */

struct Local {
    const char *name;
    int line, col;
    Type *type;
    bool is_var;   /* mutable */
    bool is_param;
    bool by_ref;   /* passed as a pointer: var params and struct params */
    Local *narrowed_from; /* inside `if p:`, the unwrapped p shadows the optional one */
    int id;
    /* set by codegen's last-use scan (moves instead of copies) */
    bool movable;      /* declared by `x = e` / `var x = e` / unpacking: owns its value */
    bool no_move;      /* used by a defer or captured by a lambda */
    int decl_loops;    /* loops around the declaration */
    int last_loops;    /* loops around the last use */
    int last_stmt_uses; /* uses inside the statement of the last use */
    Expr *last_use;
    Stmt *last_stmt;
    /* set by the ownership pass (own.c) */
    bool borrowed; /* x = <part of another variable>: reads it in place, no reference of its own */
    bool sink;     /* a parameter the function keeps (stores or returns): callers pass it owned */
    bool take;     /* var x = place ... place = x: x takes the value out (leaving it empty) and puts it back */
    bool reads_only; /* a txt parameter the function only reads (prints, compares, looks up): stack text may be passed */
    /* own.c, for --explain: why it holds a reference of its own (WHY_*), and
       the variable and line responsible */
    int why;
    const char *why_name;
    int why_line;
};

/* ------------------------------------------------------------------ */
/* Expressions                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    EX_INT,
    EX_FLOAT,
    EX_BOOL,
    EX_NONE,
    EX_STRING,
    EX_INTERP,
    EX_NAME,
    EX_UNARY,
    EX_BINARY,
    EX_COND, /* a if c else b */
    EX_CALL,
    EX_FIELD,
    EX_SAFE_FIELD, /* a?.b */
    EX_INDEX,
    EX_RANGE,
    EX_LIST,
    EX_DICT,
    EX_TRY,
    EX_BOX, /* added by the checker: a struct value used as an interface */
    EX_SPAWN, /* spawn f(args): runs the call on a new thread, gives a task[R] */
    EX_COMP, /* [x * 2 for x in xs if x > 0]  /  {k: v for ...} */
    EX_TUPLE, /* (a, b): the items are in as.list */
    EX_LAMBDA, /* fn(x) => x * 2 */
} ExprKind;

typedef struct {
    const char *text; /* text part (decoded); NULL for an expression part */
    int len;
    Expr *expr;       /* expression part */
    const char *spec; /* format spec after ':' (raw), or NULL */
    int line, col;
} InterpPart;

typedef struct {
    const char *name;
    int line, col;
    TypeExpr *type_expr;
    bool is_var;
    Expr *default_value; /* fn f(n: int = 10): evaluated at each call that leaves it out, or NULL */
    Local *local; /* set by the checker */
} Param;

typedef Vec(Param) ParamList;

/* one `for x in iter` or `if cond` clause of a comprehension */
typedef struct {
    bool is_if;
    const char *var; /* for: the loop variable */
    NameList vars;   /* for k, v in ...: all the names */
    int line, col;
    Expr *expr;      /* for: what it loops over; if: the condition */
} CompClause;

typedef struct {
    const char *name; /* keyword argument name, or NULL */
    Expr *value;
    int line, col;
    bool is_default; /* filled in by the checker from the parameter's default (already checked) */
} Arg;

typedef enum {
    REF_NONE,
    REF_LOCAL,
    REF_SELF,   /* `self` inside a method */
    REF_FIELD,  /* a field of self, used without `self.` */
    REF_CONST,
    REF_FN,
    REF_METHOD, /* a method of self, called without `self.` */
    REF_STRUCT,
    REF_BUILTIN,
    REF_TYPE,   /* a built-in type name used as a conversion: int(x) */
    REF_ENUM,   /* an enum's name, as in Shape.Circle(...) */
    REF_MODULE, /* an imported module's name, as in geometry.area() */
} RefKind;

typedef enum {
    CALL_FN,
    CALL_METHOD,
    CALL_CONSTRUCT,
    CALL_BUILTIN,
    CALL_CONVERT,
    CALL_VARIANT, /* Shape.Circle(2.0) */
    CALL_IFACE,   /* shape.area() where shape is an interface value */
    CALL_VALUE,   /* f(x) where f holds a function */
} CallKind;

typedef enum {
    BI_NONE,
    BI_PRINT,
    BI_WAIT,  /* task.wait() */
    BI_DONE,  /* task.done(): has the thread finished? */
    BI_CHAN_NEW, /* channel[T]() */
    BI_SEND,  /* ch.send(v) */
    BI_RECV,  /* ch.recv() -> T? */
    BI_CLOSE, /* ch.close() */
    BI_LEN,
    BI_ABS,
    BI_MIN,
    BI_MAX,
    BI_ASSERT,
    BI_INPUT,
    BI_ORD, /* ord(ch): code point */
    BI_CHR, /* chr(n): one character */
    /* txt methods */
    BI_UPPER,
    BI_LOWER,
    BI_TRIM,
    BI_CONTAINS,
    BI_STARTS_WITH,
    BI_ENDS_WITH,
    BI_REPLACE,
    BI_REPEAT,
    BI_SUM,
    /* list methods */
    BI_APPEND,
    BI_POP,
    BI_INSERT,
    BI_CLEAR,
    BI_REVERSE,
    BI_SORT,
    /* dict methods */
    BI_GET,
    BI_KEYS,
    BI_VALUES,
    BI_REMOVE,
    BI_ITEMS,
    BI_ENUMERATE,
    BI_ZIP,
    BI_MAP,
    BI_FILTER,
    BI_ANY,
    BI_ALL,
    BI_ALLOC, /* alloc[T](n), inside unsafe */
    BI_FREE,  /* free(p), inside unsafe */
} Builtin;

struct Expr {
    ExprKind kind;
    int line, col;
    Type *type; /* set by the checker */
    bool stack; /* own.c: a text or list only read, never kept: built on the stack */
    bool take;  /* own.c: a boxed field read in `p.f = g(p.f)`: moved out of its box (the slot is replaced right after) */
    int slot;   /* native: where in the frame (own_stack_layout: bytes below the areas' base) */
    union {
        struct {
            uint64_t value;
        } int_lit;
        struct {
            double value;
        } float_lit;
        bool bool_lit;
        struct {
            const char *bytes; /* decoded, may contain NUL */
            int len;
        } str;
        struct {
            Vec(InterpPart) parts;
        } interp;
        struct {
            const char *name; /* interned */
            ModuleInfo *module; /* geometry.area: the module it's looked up in (set by the checker) */
            /* set by the checker */
            RefKind ref;
            Local *local;
            FnDecl *fn;
            StructDecl *strukt;
            ConstDecl *cnst;
            int field;
            Builtin builtin;
            Type *conv; /* REF_TYPE */
            bool overwritten_next; /* set by codegen: the next statement assigns this variable, so this use may move it */
            bool path_last; /* own.c: no use of the variable can run after this one (later ones are in other branches) */
        } name;
        struct {
            TokenKind op;
            Expr *operand;
        } unary;
        struct {
            TokenKind op;
            Expr *left, *right;
            Type *operand_type; /* set by the checker: both sides become this */
            bool wrap;          /* +% -% *%: integers wrap around instead of overflowing */
        } binary;
        struct {
            Expr *cond, *then, *els;
        } cond;
        struct {
            Expr *callee;
            Vec(Arg) args;
            TypeExpr *type_arg; /* channel[T](): the type written in the brackets */
            /* set by the checker */
            CallKind kind;
            FnDecl *fn;         /* CALL_FN, CALL_METHOD */
            StructDecl *strukt; /* CALL_CONSTRUCT */
            Builtin builtin;    /* CALL_BUILTIN */
            Type *conv;         /* CALL_CONVERT target */
            Expr *receiver;     /* CALL_METHOD / txt methods; NULL = implicit self */
            Expr **field_values; /* CALL_CONSTRUCT: one per field, NULL = use default */
            bool has_var_arg;   /* some argument is passed `var` (or a mutating receiver) */
            bool desc;          /* xs.sort(reverse=true): largest first (with a key: args[0] holds the keys) */
            EnumDecl *enum_decl; /* CALL_VARIANT */
            int variant;
        } call;
        struct {
            Expr *object;
            const char *name;
            int field;           /* set by the checker */
            EnumDecl *variant_of; /* set by the checker: Color.Red (a variant without data) */
        } field;
        struct {
            Expr *object, *index;
        } index;
        struct {
            Expr *lo, *hi;
            bool inclusive;
        } range;
        struct {
            ExprList items;
        } list;
        struct {
            ExprList keys, values;
        } dict;
        struct {
            Expr *operand;
        } try_;
        struct {
            Expr *call; /* a call of a named function */
            int id;     /* set by codegen: which spawn site */
        } spawn;
        struct {
            Expr *operand; /* the struct value */
        } box;
        struct {
            ParamList params;
            Expr *body;
            /* set by the checker */
            FnDecl *fn;            /* the lambda as a function: its parameters, result and body */
            Vec(Local *) captures; /* outer variables it uses (copied in when it's made) */
            int id;
        } lambda;
        struct {
            bool is_dict;
            bool is_value; /* value except e: fallback inside an expression: elem is the value */
            struct ExceptClause *except;
            Stmt *match; /* is_value: `match x:` whose cases are values (each case body is one expression statement) */
            const char *result_name; /* is_value block (sorted(), max(xs)): the let that holds the value (NULL: the first) */
            Expr *key;  /* dict comprehensions */
            Expr *elem; /* the element (or the dict value) */
            Vec(CompClause) clauses;
            /* set by the checker: the loop that builds the result */
            Block *loop;
            Local *result;
        } comp;
    } as;
};

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

enum { FOR_RANGE, FOR_LIST, FOR_TXT, FOR_DICT };

typedef enum {
    ST_EXPR,
    ST_LET,    /* var x = e   /   x: T = e */
    ST_ASSIGN, /* x = e  (declares x if new)  /  x += e  /  a.b = e */
    ST_IF,
    ST_WHILE,
    ST_FOR,
    ST_BREAK,
    ST_CONTINUE,
    ST_RETURN,
    ST_PASS,
    ST_MATCH,
    ST_RAISE,
    ST_COMP_PUSH, /* made by the checker: add one element to a comprehension's result */
    ST_UNPACK,    /* a, b = value   /   var a, b = value */
    ST_DEFER,     /* defer stmt  /  defer: block — runs when the enclosing block is left */
    ST_ARENA,     /* with arena: block — its allocations are freed together at the end */
    ST_UNSAFE,    /* unsafe: block — raw pointers, no bounds or overflow checks */
} StmtKind;

/* match patterns:  _   Circle(r)   Shape.Circle(_)   Empty   42   -1   "quit"   true */
typedef enum {
    PAT_WILD,
    PAT_VARIANT,
    PAT_LITERAL,
} PatternKind;

typedef struct {
    PatternKind kind;
    int line, col;
    const char *qualifier; /* PAT_VARIANT: "Shape" in Shape.Circle, or NULL */
    const char *variant;   /* PAT_VARIANT */
    NameList binds;        /* PAT_VARIANT: names for the payload fields ("_" skips) */
    Vec(bool) var_binds;   /* parallel to binds: `var name` changes the payload where it is */
    bool has_parens;
    Expr *literal;         /* PAT_LITERAL */
    /* set by the checker */
    int variant_index;
    Vec(Local *) bind_locals; /* parallel to binds; NULL for "_" */
} Pattern;

typedef struct {
    Vec(Pattern) patterns; /* a | b | c */
    Block body;
    int line, col;
} MatchArm;

/* ... except e: handles a T! failure right where the call is */
typedef struct ExceptClause {
    const char *name; /* the error's name, or NULL */
    int line, col;
    Block body;
    /* set by the checker */
    Local *local;
    Expr *value; /* the block's last expression: the fallback value (or NULL) */
} ExceptClause;

struct Stmt {
    StmtKind kind;
    int line, col;
    bool region; /* ST_FOR / ST_WHILE, set by the checker: each iteration gets its own memory region */
    bool narrow_done; /* checker: the narrowing rewrite has looked at this statement */
    ExceptClause *except; /* ST_EXPR, ST_LET, ST_ASSIGN: handles a T! value */
    union {
        struct {
            Expr *expr;
        } expr;
        struct {
            const char *name;
            int name_line, name_col;
            bool is_var;
            TypeExpr *ann;
            Expr *init;
            Local *local; /* set by the checker */
        } let;
        struct {
            Expr *target;
            TokenKind op; /* TOK_EQ or a compound operator like TOK_PLUS_EQ */
            Expr *value;
            Local *declares;    /* set by the checker: `x = e` that introduces x */
            Type *operand_type; /* set by the checker: compound ops */
        } assign;
        struct {
            ExprList conds;
            Vec(Block) blocks;
            Block else_block;
            bool has_else;
            Vec(Local *) narrowed; /* set by the checker: per condition, the unwrapped local or NULL */
        } if_;
        struct {
            Expr *cond;
            Block body;
        } while_;
        struct {
            const char *var;
            int var_line, var_col;
            NameList vars; /* for a, b in ...: every name (var is then a hidden tuple) */
            Expr *iter;
            Block body;
            bool synthetic; /* made for a comprehension: its variable may reuse an outer name */
            /* set by the checker */
            Local *local;
            int iter_kind; /* FOR_RANGE, FOR_LIST, FOR_TXT */
            Expr *lo, *hi, *step;
            bool inclusive;
            bool borrow_iter; /* set by own.c: the body never changes what it loops over, so no snapshot */
            const char *index_name; /* for i, x in enumerate(xs): the checker loops over xs and counts i itself */
            Local *index;           /* i (NULL for _ or a plain loop): 0, 1, 2... set by the loop */
        } for_;
        struct {
            Expr *value;
        } ret;
        struct {
            Expr *subject;
            Vec(MatchArm) arms;
            bool exhaustive; /* set by the checker */
            bool by_ref;     /* set by the checker: a pattern has var names, so the subject is matched where it is */
            bool in_place;   /* set by own.c: nothing in the cases changes or moves the subject's variable: no copy */
        } match;
        struct {
            Expr *value;
        } raise;
        struct {
            Local *target;
            Expr *key; /* dict comprehensions */
            Expr *value;
            bool set;  /* a match value's case: target = value (the checker then makes it an assignment) */
        } push;
        struct {
            NameList names; /* `_` skips an element */
            Vec(int) cols;
            bool is_var;
            bool synthetic; /* made for `for a, b in`: the names may reuse outer names */
            ExprList targets; /* h[p], h[i] = ...: places instead of names (the checker makes it a tuple, then assignments) */
            Expr *value;
            /* set by the checker: per name, the local it declares or assigns (NULL for _) */
            Local **locals;
            bool *declares;
        } unpack;
        struct {
            Block body;
        } defer;
        struct {
            Block body;
        } arena;
        struct {
            Block body;
        } unsafe;
    } as;
};

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */


struct FnDecl {
    const char *name;
    int line, col;
    ModuleInfo *mod;
    ParamList params;
    TypeExpr *ret_expr; /* NULL: returns nothing */
    Block body;
    StructDecl *owner;  /* methods: the struct they belong to */
    bool is_script;     /* the implicit main made of top-level statements */
    bool is_extern;     /* extern fn: implemented in C (no body) */
    bool is_lambda;     /* made by the checker for fn(x) => ... */
    const char *c_name; /* extern: the C function's name */
    const char *doc;    /* """docstring""" first in the body, or NULL */
    NameList type_params; /* fn decode[T](...): types given at each call, decode[Player](j) */
    Type **tbindings;     /* an instance of such a function: what its type_params stand for */
    NameList decorators;

    /* set by the checker */
    bool is_generic;           /* some parameter has no type: checked per use (see instances) */
    FnDecl *generic_of;        /* an instance: the generic function it was made from */
    Vec(FnDecl *) instances;   /* a generic: its specialized copies */
    bool infer_ret;            /* no return type written: take it from the return statements */
    int instance_id;
    Type *ret;
    bool writes_self;            /* assigns to a field of self directly */
    bool is_mutating;            /* writes_self, or calls a mutating method on self */
    Vec(FnDecl *) self_calls;    /* methods of the same struct called on self */
    bool as_value;               /* set by own.c: used as a function value somewhere (its calling convention is fixed) */
    int local_count;
};

typedef struct {
    const char *name;
    int line, col;
    TypeExpr *type_expr;
    Expr *default_value; /* or NULL */
    Type *type;          /* set by the checker */
    bool boxed;          /* set by the checker: the field closes a cycle (left: Node? in Node, or
                            Tree in a variant of Tree), so it holds a counted pointer to a box of
                            the value (box_of), NULL for none, instead of the value itself */
} Field;

/* The type a boxed field's box holds: T for a T? field, else the field's type. */
static inline Type *box_of(const Field *f) { return f->type->kind == TY_OPTIONAL ? f->type->elem : f->type; }

typedef Vec(Field) FieldList;

struct StructDecl {
    const char *name;
    int line, col;
    ModuleInfo *mod;
    FieldList fields;
    Vec(FnDecl *) methods;
    NameList type_params; /* struct Heap[T]: T (a generic struct, made per use: Heap[int]) */
    const char *doc;      /* """docstring""" first in the body, or NULL */
    /* set by the checker */
    Type *type;
    bool is_managed; /* contains txt (directly or nested): needs retain/release */
    int visit;       /* cycle detection */
    StructDecl *generic_of;  /* an instance (Heap[int]): the struct it was made from */
    Type **bindings;         /* an instance: the types its type_params stand for */
    int instance_id;         /* an instance: 1, 2... (C names S_Heap__g1) */
    Vec(StructDecl *) instances;
    int stage;               /* an instance: checker passes done (2 signatures .. 5 bodies) */
};

typedef struct {
    const char *name;
    int line, col;
    FieldList fields; /* the data the variant carries (may be empty) */
} Variant;

struct EnumDecl {
    const char *name;
    int line, col;
    ModuleInfo *mod;
    Vec(Variant) variants;
    /* set by the checker */
    Type *type;
    bool is_managed;
    int visit;
};

struct IfaceDecl {
    const char *name;
    int line, col;
    ModuleInfo *mod;
    Vec(FnDecl *) methods; /* signatures only */
    Type *type; /* set by the checker */
};

struct ConstDecl {
    const char *name;
    int line, col;
    ModuleInfo *mod;
    TypeExpr *ann;
    Expr *value;
    Type *type; /* set by the checker */
    int visit;  /* 0 = unchecked, 1 = in progress, 2 = done */
    Expr *folded; /* the value computed at compile time (a literal or a list of them) */
};

/* import geometry [as geo]   /   from geometry import Circle, area */
typedef struct {
    const char *module; /* the module's name (its file is <name>.msr next to the importer) */
    const char *alias;  /* the name it's used by: module, or the s name */
    int line, col;
    bool is_from;
    bool star;      /* from ... import *: every public name */
    NameList names; /* from ... import names */
    NameList locals; /* what each is called here: the same name, or the one after 'as' */
    Vec(int) name_cols;
    ModuleInfo *target; /* set by the loader */
} ImportDecl;

struct ModuleInfo {
    const char *name;   /* "geometry"; the main file's base name for the root */
    const char *prefix; /* added to C names: "" for the main file, "geometry__" otherwise */
    Source *src;
    Vec(ImportDecl) imports;
    bool is_root;
    bool is_std; /* from the standard library (left out of --explain) */
};

typedef struct {
    Vec(FnDecl *) fns;
    Vec(StructDecl *) structs;
    Vec(ConstDecl *) consts;
    EnumList enums;
    IfaceList ifaces;
    Vec(ModuleInfo *) modules; /* every file in the program; [0] is the main file */
    Vec(FnDecl *) instances;   /* specialized copies of generic functions (set by the checker) */
    FnDecl *main;   /* `fn main` or the implicit script main; may be NULL */
    bool uses_threads; /* set by the checker: the program spawns (counts become atomic, runtime state per thread) */
    Vec(FnDecl *) tests; /* messer test: the main file's test_ functions; main then runs the one named by argv[1] */
    Block script;   /* top-level statements */
    int script_line;
} Module;

/* Is e a read of a boxed field (p.left, or left alone in a method)? It's a
   value then, not a place: nothing borrows, takes or writes through it. */
static inline bool field_boxed(const Expr *e) {
    if (e->kind == EX_FIELD) {
        const Type *t = e->as.field.object->type;
        return t && t->kind == TY_STRUCT && t->decl && e->as.field.field >= 0 && e->as.field.field < t->decl->fields.len &&
               t->decl->fields.items[e->as.field.field].boxed;
    }
    if (e->kind == EX_NAME && e->as.name.ref == REF_FIELD && e->as.name.strukt)
        return e->as.name.strukt->fields.items[e->as.name.field].boxed;
    return false;
}

/* A function as a stack trace names it: main, Player.move, helper.pick,
   <lambda>, <top level>; and its file's name (root: the name the program
   was given as). */
static inline void fn_trace_name(const FnDecl *fn, char *buf, size_t n) {
    const FnDecl *f = fn->generic_of ? fn->generic_of : fn;
    if (f->is_lambda) snprintf(buf, n, "<lambda>");
    else if (f->is_script) snprintf(buf, n, "<top level>");
    else if (f->owner) snprintf(buf, n, "%s.%s", f->owner->generic_of ? f->owner->generic_of->name : f->owner->name, f->name);
    else if (f->mod && !f->mod->is_root) snprintf(buf, n, "%s.%s", f->mod->name, f->name);
    else snprintf(buf, n, "%s", f->name);
}
static inline const char *fn_trace_file(const FnDecl *fn, const char *root_name) {
    if (!fn->mod || fn->mod->is_root || !fn->mod->src || !fn->mod->src->path) return root_name;
    const char *p = fn->mod->src->path, *b = p;
    for (; *p; p++)
        if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}

/* Deep copies (for specializing generic functions). */
Block clone_block(Arena *a, const Block *b);
Expr *clone_expression(Arena *a, const Expr *e);
TypeExpr *clone_type(Arena *a, const TypeExpr *t);

/* Print the tree as indented S-expressions (for `messer parse`). */
void ast_dump(const Module *m, FILE *out);
/* The same after checking, each expression followed by :its type (messer
   check --dump: what the compiler written in Messer is compared with). */
void ast_dump_typed(const Module *m, FILE *out);

#endif
