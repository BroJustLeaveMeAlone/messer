# Inputs for the self-hosted compiler's checks

Broken programs on purpose: each one takes the lexer down an error path (an
unterminated string, a bad escape, mixed indentation, a bracket left open...).
`parse_*` do the same for the parser (every error message, and the odd forms
it rewrites). `make test-selfhost` runs `messer lex` / `messerc lex` and
`messer parse` / `messerc parse` on them and on every other `.msr` file in
the repository, and compares the output.
