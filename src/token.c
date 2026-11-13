#include "token.h"

static const char *const kind_names[] = {
#define X(name) #name,
    MESSER_TOKEN_KINDS(X)
#undef X
};

const char *token_kind_name(TokenKind kind) {
    return (unsigned)kind < (unsigned)TOK__COUNT ? kind_names[kind] : "?";
}
