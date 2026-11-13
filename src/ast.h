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
typedef struct Local Local;

typedef Vec(Expr *) ExprList;
typedef Vec(Stmt *) Block;
typedef Vec(const char *) NameList;
typedef Vec(StructDecl *) StructList;
typedef Vec(ConstDecl *) ConstList;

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
} TypeKind;

struct Type {
    TypeKind kind;
    const char *name; /* "int", "u8", "Player", ... */
    int bits;         /* TY_INT / TY_FLOAT */
    bool is_signed;   /* TY_INT */
    StructDecl *decl; /* TY_STRUCT */
    Type *elem;       /* TY_LIST: element type */
};

/* ------------------------------------------------------------------ */
/* Type syntax (what the programmer wrote)                             */
/* ------------------------------------------------------------------ */

typedef enum {
    TE_NAME,     /* int, Player, list[int] */
    TE_OPTIONAL, /* T? */
    TE_RESULT,   /* T! */
    TE_REF,      /* &T */
} TypeExprKind;

struct TypeExpr {
    TypeExprKind kind;
    int line, col;
    const char *name;       /* TE_NAME */
    Vec(TypeExpr *) args;   /* TE_NAME generic arguments */
    TypeExpr *inner;        /* TE_OPTIONAL / TE_RESULT / TE_REF */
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
    int id;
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
} ExprKind;

typedef struct {
    const char *text; /* text part (decoded); NULL for an expression part */
    int len;
    Expr *expr;       /* expression part */
    const char *spec; /* format spec after ':' (raw), or NULL */
    int line, col;
} InterpPart;

typedef struct {
    const char *name; /* keyword argument name, or NULL */
    Expr *value;
    int line, col;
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
} RefKind;

typedef enum {
    CALL_FN,
    CALL_METHOD,
    CALL_CONSTRUCT,
    CALL_BUILTIN,
    CALL_CONVERT,
} CallKind;

typedef enum {
    BI_NONE,
    BI_PRINT,
    BI_LEN,
    BI_ABS,
    BI_MIN,
    BI_MAX,
    BI_ASSERT,
    BI_INPUT,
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
} Builtin;

struct Expr {
    ExprKind kind;
    int line, col;
    Type *type; /* set by the checker */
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
            /* set by the checker */
            RefKind ref;
            Local *local;
            FnDecl *fn;
            StructDecl *strukt;
            ConstDecl *cnst;
            int field;
            Builtin builtin;
            Type *conv; /* REF_TYPE */
        } name;
        struct {
            TokenKind op;
            Expr *operand;
        } unary;
        struct {
            TokenKind op;
            Expr *left, *right;
            Type *operand_type; /* set by the checker: both sides become this */
        } binary;
        struct {
            Expr *cond, *then, *els;
        } cond;
        struct {
            Expr *callee;
            Vec(Arg) args;
            /* set by the checker */
            CallKind kind;
            FnDecl *fn;         /* CALL_FN, CALL_METHOD */
            StructDecl *strukt; /* CALL_CONSTRUCT */
            Builtin builtin;    /* CALL_BUILTIN */
            Type *conv;         /* CALL_CONVERT target */
            Expr *receiver;     /* CALL_METHOD / txt methods; NULL = implicit self */
            Expr **field_values; /* CALL_CONSTRUCT: one per field, NULL = use default */
            bool has_var_arg;   /* some argument is passed `var` (or a mutating receiver) */
        } call;
        struct {
            Expr *object;
            const char *name;
            int field; /* set by the checker */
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
    } as;
};

/* ------------------------------------------------------------------ */
/* Statements                                                          */
/* ------------------------------------------------------------------ */

enum { FOR_RANGE, FOR_LIST, FOR_TXT };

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
} StmtKind;

struct Stmt {
    StmtKind kind;
    int line, col;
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
        } if_;
        struct {
            Expr *cond;
            Block body;
        } while_;
        struct {
            const char *var;
            int var_line, var_col;
            Expr *iter;
            Block body;
            /* set by the checker */
            Local *local;
            int iter_kind; /* FOR_RANGE, FOR_LIST, FOR_TXT */
            Expr *lo, *hi, *step;
            bool inclusive;
        } for_;
        struct {
            Expr *value;
        } ret;
    } as;
};

/* ------------------------------------------------------------------ */
/* Declarations                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    int line, col;
    TypeExpr *type_expr;
    bool is_var;
    Local *local; /* set by the checker */
} Param;

struct FnDecl {
    const char *name;
    int line, col;
    Vec(Param) params;
    TypeExpr *ret_expr; /* NULL: returns nothing */
    Block body;
    StructDecl *owner;  /* methods: the struct they belong to */
    bool is_script;     /* the implicit main made of top-level statements */
    NameList decorators;

    /* set by the checker */
    Type *ret;
    bool writes_self;            /* assigns to a field of self directly */
    bool is_mutating;            /* writes_self, or calls a mutating method on self */
    Vec(FnDecl *) self_calls;    /* methods of the same struct called on self */
    int local_count;
};

typedef struct {
    const char *name;
    int line, col;
    TypeExpr *type_expr;
    Expr *default_value; /* or NULL */
    Type *type;          /* set by the checker */
} Field;

struct StructDecl {
    const char *name;
    int line, col;
    Vec(Field) fields;
    Vec(FnDecl *) methods;
    /* set by the checker */
    Type *type;
    bool is_managed; /* contains txt (directly or nested): needs retain/release */
    int visit;       /* cycle detection */
};

struct ConstDecl {
    const char *name;
    int line, col;
    TypeExpr *ann;
    Expr *value;
    Type *type; /* set by the checker */
    int visit;  /* 0 = unchecked, 1 = in progress, 2 = done */
};

typedef struct {
    Vec(FnDecl *) fns;
    Vec(StructDecl *) structs;
    Vec(ConstDecl *) consts;
    FnDecl *main;   /* `fn main` or the implicit script main; may be NULL */
    Block script;   /* top-level statements */
    int script_line;
} Module;

/* Print the tree as indented S-expressions (for `messer parse`). */
void ast_dump(const Module *m, FILE *out);

#endif
