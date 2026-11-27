#ifndef MESSER_TOKEN_H
#define MESSER_TOKEN_H

/*
 * Every token kind in one list. X(name) becomes the enum value TOK_name,
 * and token_kind_name() returns "name".
 */
#define MESSER_TOKEN_KINDS(X)                                          \
    /* layout (Python-style blocks) */                                 \
    X(EOF) X(NEWLINE) X(INDENT) X(DEDENT)                              \
                                                                       \
    /* names and literals */                                           \
    X(IDENT) X(INT) X(FLOAT) X(STRING) X(RAW_STRING)                                \
                                                                       \
    /* interpolated strings: "a {x} b {y:.2} c" lexes as               \
       INTERP_START("a ") x INTERP_MID(" b ") y FORMAT_SPEC(".2")      \
       INTERP_END(" c") */                                             \
    X(INTERP_START) X(INTERP_MID) X(INTERP_END) X(FORMAT_SPEC)         \
                                                                       \
    /* keywords */                                                     \
    X(AND) X(AS) X(BREAK) X(CONST) X(CONTINUE) X(DEFER) X(ELIF)        \
    X(ELSE) X(ENUM) X(EXCEPT) X(EXTERN) X(FALSE) X(FN) X(FOR) X(FROM) X(IF)      \
    X(IMPORT) X(IN) X(INTERFACE) X(MATCH) X(NONE) X(NOT) X(OR)         \
    X(PASS) X(RAISE) X(RETURN) X(SPAWN) X(STRUCT) X(TRUE) X(TRY) X(UNSAFE)      \
    X(VAR) X(WHILE) X(WITH)                                            \
                                                                       \
    /* brackets and punctuation */                                     \
    X(LPAREN) X(RPAREN) X(LBRACKET) X(RBRACKET) X(LBRACE) X(RBRACE)    \
    X(COMMA) X(COLON) X(DOT) X(DOTDOT) X(DOTDOTEQ) X(ARROW)            \
    X(FAT_ARROW) X(AT)                                                 \
                                                                       \
    /* arithmetic and bitwise */                                       \
    X(PLUS) X(MINUS) X(STAR) X(STARSTAR) X(SLASH) X(SLASHSLASH)        \
    X(PERCENT) X(AMP) X(PIPE) X(CARET) X(TILDE) X(SHL) X(SHR)          \
    X(PLUS_WRAP) X(MINUS_WRAP) X(STAR_WRAP) /* +% -% *%: wrap around */ \
                                                                       \
    /* comparison and assignment */                                    \
    X(EQ) X(EQEQ) X(BANG) X(BANGEQ) X(LT) X(LE) X(GT) X(GE)            \
    X(PLUS_EQ) X(MINUS_EQ) X(STAR_EQ) X(SLASH_EQ) X(SLASHSLASH_EQ)     \
    X(PERCENT_EQ) X(AMP_EQ) X(PIPE_EQ) X(CARET_EQ) X(SHL_EQ) X(SHR_EQ) \
                                                                       \
    /* optionals: T?  a ?? b  a?.b */                                  \
    X(QUESTION) X(QQ) X(QDOT)

typedef enum {
#define X(name) TOK_##name,
    MESSER_TOKEN_KINDS(X)
#undef X
    TOK__COUNT
} TokenKind;

typedef struct {
    TokenKind kind;
    const char *start; /* points into the source; for strings: the text without quotes */
    int length;        /* in bytes */
    int line;          /* 1-based */
    int col;           /* 1-based, in bytes */
} Token;

const char *token_kind_name(TokenKind kind);

#endif
