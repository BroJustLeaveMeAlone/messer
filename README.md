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

**Quick reference: [docs/CHEATSHEET.md](docs/CHEATSHEET.md).** How the compiler works: [docs/COMPILER.md](docs/COMPILER.md).

No type annotations needed for variables, no `free`, no garbage collector:
the compiler infers types, and inserts every memory release itself.

## Quick start

You need `gcc` (on Windows, MSYS2's `mingw-w64-ucrt-x86_64-gcc` works) and
GNU make.

```bash
mingw32-make            # or: make   (builds build/messer)
build/messer run examples/hello.msr
build/messer run examples/shop.msr
build/messer run examples/calculator.msr
build/messer build examples/fib.msr --release    # -> examples/fib.exe
```

| Command | What it does |
|---|---|
| `messer run file.msr [args]` | compile and run |
| `messer build file.msr [-o out] [--release] [--emit-c]` | build an executable (and optionally keep the generated C) |
| `messer build file.msr --native [--emit-asm]` | generate x86-64 assembly directly (NASM) instead of C; numbers, bools, text, lists, structs, dicts, enums, optionals, errors, tuples, lambdas, defer, interfaces, sized numbers, `var` parameters, raw pointers, the standard library, functions and loops so far |
| `messer check file.msr` | report errors only |
| `messer test dir` | run test programs (see [Testing](#testing)) |
| `messer lex` / `messer parse` | show tokens / the syntax tree |

`--release` turns off integer-overflow checks. Set `MESSER_CC` to use a
different C compiler (e.g. `clang`).

## Editor support

VS Code: `powershell -File editors\vscode\package.ps1 -Install` installs syntax colors,
indentation, errors underlined on save and a Run button for `.msr` files (see
[editors/vscode](editors/vscode/README.md)).

## Speed

Naive recursive `fib(35)` on the development machine:

| | time |
|---|---|
| Messer `--release` | ~0.24 s |
| Messer with overflow checks | ~0.22 s |
| hand-written C, `gcc -O2` | ~0.20 s |
| Python 3 | ~1.36 s |

## What works today (phases 1–5 are complete)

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
- **Constants run at compile time:** `const PRIMES = [n for n in 2..100 if is_prime(n)]`
  calls your function while compiling; the program only contains the finished list
- **Lists:** `[1, 2, 3]`, `xs[-1]`, `xs[1..3]`, `append`/`pop`/`insert`/`sort`/
  `reverse`, `in`, `+`, `==`, `sum`, `for x in xs`. Copying is cheap and safe:
  copies share memory until one side changes (copy on write)
- **Dicts:** `{"amos": 30}`, `d[k]`, `d[k] = v`, `get` (returns `V?`), `keys`,
  `values`, `remove`, `in`; ordered by insertion like Python
- **Enums and `match`:** variants that carry data, `Shape.Circle(2.0)`, and a
  `match` the compiler checks for missing cases; literal patterns (`1 | 2:`,
  `"quit":`) and `_`
- **Optionals:** `Player?` and `none`; `if p:` unwraps `p` inside the block;
  `p?.hp` and `p?.hp ?? 0`. No null crashes: a `none` can't sneak into a `Player`
- **Errors as values:** `fn load() -> Config!`, `raise "msg"`, `try load()` to pass an
  error up, `load() except e: fallback` to handle it. A call that can fail can't be
  ignored, and errors cost a flag check, not stack unwinding
- **Interfaces:** `interface Shape: fn area() -> float`. Any struct with matching
  methods fits automatically, checked at compile time; `list[Shape]` holds mixed shapes
- **Modules:** `import geometry` (loads `geometry.msr` next to your file),
  `import geometry as geo`, `from geometry import Circle`; `_names` are private
- **Generic functions:** leave out parameter types (`fn add(a, b)`) and each use
  compiles a specialized copy, as fast as hand-typed code
- **Lambdas and closures:** `nums.map(fn(x) => x * x)`, `filter`, `any`, `all`,
  function types `fn(int) -> int`
- **Comprehensions and tuples:** `[x * x for x in xs if x > 0]`, `{k: v for ...}`,
  `return a, b`, `q, r = divmod(17, 5)`, `enumerate`, `zip`, `d.items()`
- **`defer`** and **`with arena`** (everything allocated in the block is freed
  in one go, and the compiler proves nothing escapes)
- **Standard library** written in Messer: `math`, `text`, `fs`, `time`,
  `random`, `sys`, `heap`, `log`, `os`, `path`, `json`, `collections`, `datetime`, `csv`, `scan`; `extern fn` calls C directly
- **`unsafe:`** when you want C: `alloc[u8](4096)`, `free`, raw `p[i]`, buffers
  for C functions, no bounds or overflow checks; pointers can't escape the block
- **`--explain`:** `messer explain app.msr` shows, line by line, what was moved,
  shared, boxed or computed at compile time, and why
- **Helpful errors:** every error points at the code (in the right file) and many
  suggest the fix

Phase 5 (struct-of-arrays layout, field reordering, SIMD) is complete.
**In progress, phase 6:** a native x86-64 backend (`--native`): Messer writes
the machine code itself and NASM assembles it. It compiles `int`, `float`,
`bool`, `txt`, lists, structs, dicts, enums (with `match`), optionals and
errors, tuples, lambdas, `defer`, interfaces and the standard library, with
output identical to the C backend, at about 0.96× the time of plain C on average (faster
on binarytrees and text building). Both backends share an ownership pass that borrows,
moves and hands values over instead of counting references wherever the
program's text shows it is safe. Then phase 7: the compiler rewritten in Messer (see
[DESIGN.md](DESIGN.md) §9).

## How fast

Measured against C, Node and Python on 10 benchmarks (2026-11-28, details in
[bench/README.md](bench/README.md)): about **0.80× C** on average with the C backend
and **0.96× C** with the native backend, faster than C on allocation-heavy and
text-building code, faster than Node on all 10, and about **28× faster than Python**,
while using about as much memory as C (2–8× less than Python, 4–8× less than Node).

## A real program

[examples/tiny](examples/tiny) is an interpreter for a small scripting
language (functions, recursion, lists, text), about 700 lines of Messer in
four modules, with a hand-written C version beside it as the baseline. It runs
as part of the tests on both backends, and `tiny_par.msr` runs several programs
at once with threads (`spawn` / `wait()`; threads hand each other values through `channel[T]`):

```
messer run examples/tiny/tiny.msr -- examples/tiny/bench.tiny
```

## How memory works

Numbers, bools, optionals and structs of them live on the stack. Text, lists
and dicts (and anything holding them) are reference counted, and the
**compiler** writes every
retain/release: temporaries are freed at the end of their statement, variables
at the end of their block, and `return`/`break`/`continue` free everything
they leave. Nothing is left for a garbage collector. The test suite checks that
every program ends with zero live allocations.

The compiler avoids most of that work, from the program text alone, with no
annotations: a variable's last use moves its value (no counting at all), a
variable that reads part of another one borrows it, a function that keeps a
parameter gets it handed over, text that is only read (printed, compared,
looked up) is built on the stack, constant lists are built once, `s += x`
grows text in place, lists and dicts copy only when a shared one is changed,
loops whose iterations keep nothing get a memory region per iteration
automatically, and `with arena` does the same for any block you choose. What
is still counted is what is really shared: binarytrees changes no reference
count at all (it only frees, as C does). `messer explain` shows which of
these happened where.

## Project layout

```
src/
  lexer.c     text -> tokens (INDENT/DEDENT, interpolated strings)
  parser.c    tokens -> syntax tree, with error recovery
  loader.c    the main file plus every module it imports
  check.c     names, type inference, mutability, errors
  consteval.c runs constants at compile time
  codegen.c   syntax tree -> C, including all memory management (+ --explain)
  process.c   running gcc and programs (Windows + POSIX)
  main.c      the `messer` command
lib/                  the standard library, written in Messer (math, text, fs, time, random, sys, heap, log, os, path, json, collections, datetime, csv, scan)
runtime/messer_rt.h   embedded in every program: text, math, printing, panics
tools/embed.c         bakes the runtime into the compiler
tests/                lexer unit tests + Messer test programs
examples/             programs to try
DESIGN.md             the language design and roadmap
docs/CHEATSHEET.md    every command, type, operator, built-in and method
docs/COMPILER.md      how the compiler works inside
CHANGELOG.md          what each phase added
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
