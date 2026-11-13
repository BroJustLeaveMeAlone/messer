# Messer

**Write like Python. Run like C. Never manage memory unless you want to.**

Messer (from Hebrew מֶסֶר, *message*; pronounced **MEH-ser**) is a compiled
programming language with Python's comfortable syntax and C's speed. The
compiler is written in C, generates C, and produces native executables.

```msr
struct Player:
    name: txt
    hp: int = 100

    fn heal(amount: int):
        hp += amount

var p = Player("Amos")
p.heal(20)
print("{p.name} has {p.hp} hp")   # Amos has 120 hp
```

No type annotations needed for variables, no `free`, no garbage collector:
the compiler infers types, and inserts every memory release itself.

## Quick start

You need `gcc` (on Windows, MSYS2's `mingw-w64-ucrt-x86_64-gcc` works) and
GNU make.

```bash
mingw32-make            # or: make   (builds build/messer)
build/messer run examples/hello.msr
build/messer run examples/shop.msr
build/messer build examples/fib.msr --release    # -> examples/fib.exe
```

| Command | What it does |
|---|---|
| `messer run file.msr [args]` | compile and run |
| `messer build file.msr [-o out] [--release] [--emit-c]` | build an executable (and optionally keep the generated C) |
| `messer check file.msr` | report errors only |
| `messer test dir` | run test programs (see [Testing](#testing)) |
| `messer lex` / `messer parse` | show tokens / the syntax tree |

`--release` turns off integer-overflow checks. Set `MESSER_CC` to use a
different C compiler (e.g. `clang`).

## Speed

Naive recursive `fib(35)` on the development machine:

| | time |
|---|---|
| Messer `--release` | ~0.24 s |
| Messer with overflow checks | ~0.22 s |
| hand-written C, `gcc -O2` | ~0.20 s |
| Python 3 | ~1.36 s |

## What works today (phase 1)

- **Python-style syntax:** indentation blocks, `#` comments, `and`/`or`/`not`,
  `x if cond else y`, `for i in 0..10` / `1..=10` / `(10..0).step(-2)`
- **Variables:** `x = 5` is immutable, `var x = 5` is mutable; types are inferred
- **Types:** `int`, `float`, `bool`, `txt`, plus `i8`–`i64`, `u8`–`u64`, `f32`, `f64`.
  Number literals adapt to context (`pixel: u8 = 255`), small→big conversions are
  implicit, everything else is explicit (`int(x)`, `u8(n)`), with range checks
- **Math like Python:** `7 / 2 == 3.5`, `-7 // 2 == -4`, `-7 % 3 == 2`, `2 ** 10`.
  Integer overflow and division by zero stop the program with a clear message
- **Text:** `"hi {name}"` interpolation with format specs (`{x:.2}`, `{n:>5}`,
  `{n:05}`), `+`, comparisons, `len` (counts characters, including Hebrew),
  `upper`, `lower`, `trim`, `contains`, `starts_with`, `ends_with`, `replace`, `repeat`
- **Functions:** typed parameters, return types, recursion, `var` parameters
  that change the caller's variable
- **Structs:** fields with defaults, constructors with keyword arguments,
  methods with implicit `self`, value semantics (copies are independent), and
  printing as `Player(name="Amos", hp=100)`
- **Mutation is checked:** the compiler infers which methods change their struct
  and only allows calling them on `var` values
- **Constants:** `const SIZE = 4`
- **Helpful errors:** every error points at the code and many suggest the fix

Coming next (see [DESIGN.md](DESIGN.md) §9): lists, dicts, enums and `match`,
optional `T?` and error `T!` types, interfaces, modules, generics, and
the smarter memory tiers (regions, reuse analysis, struct-of-arrays layout).

## How memory works

Numbers, bools and structs of them live on the stack. Text (and structs
containing text) is reference counted, and the **compiler** writes every
retain/release: temporaries are freed at the end of their statement, variables
at the end of their block, and `return`/`break`/`continue` free everything
they leave. Nothing is left for a garbage collector. The test suite checks that
every program ends with zero live allocations.

## Project layout

```
src/
  lexer.c     text -> tokens (INDENT/DEDENT, interpolated strings)
  parser.c    tokens -> syntax tree, with error recovery
  check.c     names, type inference, mutability, errors
  codegen.c   syntax tree -> C, including all memory management
  process.c   running gcc and programs (Windows + POSIX)
  main.c      the `messer` command
runtime/messer_rt.h   embedded in every program: text, math, printing, panics
tools/embed.c         bakes the runtime into the compiler
tests/                lexer unit tests + Messer test programs
examples/             programs to try
DESIGN.md             the language design and roadmap
```

## Testing

```bash
mingw32-make test
```

runs the lexer unit tests and every program in `tests/programs/`. A test
program states what it expects in comments:

```msr
print(7 // 2)
# expect: 3

x = 1
x = 2
# expect-error: can't change 'x': it's immutable

print(1 // 0)
# expect-panic: division by zero
```

A program also fails if it leaks memory.
