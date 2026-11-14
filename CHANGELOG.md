# Changelog

What each stage of Messer added. Details: [docs/CHEATSHEET.md](docs/CHEATSHEET.md);
reasons: the decision log in [DESIGN.md](DESIGN.md).

## Phase 3

- Generic functions: `fn add(a, b)` (one compiled copy per type combination;
  return type inferred from the returns)
- List and dict comprehensions
- Tuples, `return a, b`, unpacking and swaps, `enumerate`, `zip`, `d.items()`
- `extern fn` for C functions
- Standard library in `lib/`: `math`, `text`, `fs`, `time`, `random`, `sys`
- `defer`
- Lambdas `fn(x) => ...`, function types, closures, `map`/`filter`/`any`/`all`
- `with arena`: region memory freed in one go, escapes checked at compile time
- Docs: cheat sheet and compiler guide

## Phase 2

- Lists and dicts with copy-on-write value semantics
- Enums with data and exhaustive `match`
- Optionals `T?` (`none`, `if p:` unwrapping, `?.`, `??`)
- Errors as values `T!` (`raise`, `try`, `except`)
- Implicit interfaces
- Modules (`import`, `import as`, `from ... import`, `_private`)
- Locals may shadow built-in functions

## Phase 1

- Lexer, parser, type checker, C code generator; `messer run/build/check/test`
- `int`/`float`/`bool`/`txt` and sized numbers; literals that adapt to context
- Functions, `var` parameters, structs with methods, inferred mutating methods
- Interpolated text with format specs; Python-style `//` and `%`
- Compiler-managed memory (reference counting with every retain/release
  inserted by the compiler), overflow checks, panics with source lines