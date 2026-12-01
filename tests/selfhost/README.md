# Inputs for the self-hosted compiler's checks

Broken programs on purpose: each one takes the lexer down an error path (an
unterminated string, a bad escape, mixed indentation, a bracket left open...).
`make test-selfhost` runs `messer lex` and `messerc lex` on them and on every
other `.msr` file in the repository, and compares the output.
