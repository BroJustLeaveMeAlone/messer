# Messer — Language Design Document

> **Status:** v0.4 · 2026-11-13 · phases 1 and 2 done (see §9.1, §9.2)
> **Name:** Messer — from Hebrew מֶסֶר (*meser*, "message"): a language is a message to the machine.
> Pronounced **MEH-ser**, stress on the first syllable. File extension: `.msr`. Compiler command: `messer`.

---

## 1. Vision

**Write like Python. Run like C. Never manage memory unless you want to.**

Most languages make you pick a side:

| Language | Who does the work | Cost |
|---|---|---|
| C | The programmer | Effort, bugs |
| Python | The runtime, while the program runs | Speed |
| Rust | The programmer proves safety to the compiler | Learning curve |

Messer takes a fourth path: **the compiler is the expert.** The programmer states *intent*;
the compiler decides memory strategy, data layout and specialization — always choosing the
cheapest strategy it can *prove* is safe — and reports what it chose.

### Why Python syntax doesn't have to be slow

Python is slow because of its *runtime model*, not its syntax:
dynamic typing (type checks on every operation), boxed values (every int is a heap object),
dictionary-backed objects (field access = hash lookup), and reference counting/GC everywhere.

Messer keeps Python's *look* and adopts C's *model*: static types (inferred), flat structs at
fixed offsets, values on the stack by default, no hidden runtime work.

---

## 2. Core principles

1. **Easy by default, fast by default, control on demand.** The comfortable layer covers ~95% of code; the control layer (`with arena`, `unsafe`, explicit layout) is there for the hot 5%.
2. **No user-visible references by default (mutable value semantics).** Everything behaves like a value. This means no hidden aliasing — the single decision that unlocks most of the compiler's optimizations (§6).
3. **No hidden costs.** Every allocation strategy the compiler picks can be shown with `--explain`.
4. **Nothing silently fails.** No null crashes (`T?`), no ignored errors (`T!`).
5. **Every compiler phase ships a working language.** Build in layers; never a big-bang rewrite.

---

## 3. Syntax — decided

### 3.1 Blocks and comments
Indentation + colon, exactly like Python. `#` starts a comment.

```msr
if score > 90:
    print("A")
elif score > 80:
    print("B")
else:
    print("C")
```

### 3.2 Variables
Bare assignment declares an **immutable** binding. `var` declares a mutable one.

```msr
count = 10          # immutable
name = "Amos"
var total = 0       # mutable
total += count

count = 11          # compile error: count is immutable
totl = 5            # declares a new binding (unused-variable warning catches typos)
```

Immutable-by-default gives the compiler freedom to share, move and place values optimally.

### 3.3 Basic types

| Type | Meaning | Notes |
|---|---|---|
| `int` | 64-bit signed integer | Overflow panics in debug builds |
| `float` | 64-bit IEEE float | |
| `bool` | `true` / `false` | |
| `txt` | UTF-8 text | Immutable, cheap to copy (shared buffer) |
| `list[T]` | Growable contiguous array | Like Python list, but one element type |
| `dict[K, V]` | Hash map | |

Sized types for control: `i8 i16 i32 i64`, `u8 u16 u32 u64`, `f32 f64`.
Fixed-size arrays: `[T; N]` (stack-allocated).

```msr
age: int = 30           # annotation optional — inferred anyway
price = 9.99            # float
name: txt = "Amos"
scores = [90, 85]       # list[int]
ages = {"amos": 30}     # dict[txt, int]
pixel: u8 = 255
```

Division: `/` always returns `float`; `//` is integer (floor) division — same as Python 3.

### 3.4 Functions
Keyword `fn`. Parameter and return types may be omitted — the function is then
**generic by default** and specialized per call site (see §5.2).

```msr
fn area(w: float, h: float) -> float:
    return w * h

fn add(a, b):           # generic: add_int, add_float... generated as needed
    return a + b
```

Parameters are read-only. A `var` parameter is passed *in-out*: the caller sees the changes.

```msr
fn reset(var p: Player):
    p.hp = 100

var hero = Player("Amos")
reset(hero)             # caller can see `var` in the signature — no surprises
```

### 3.5 Structs with methods
Data and methods in one block. `self` is implicit. **No inheritance.**
Memory layout is a flat C struct (and may be optimized further — §6.3).

```msr
struct Player:
    name: txt
    hp: int = 100

    fn heal(amount: int):
        hp += amount            # modifies self → method is "mutating" (inferred)

    fn is_alive() -> bool:
        return hp > 0

var p = Player("Amos")          # constructor generated from fields
p.heal(20)                      # OK: p is var
q = Player("Dana")
q.heal(5)                       # compile error: q is immutable, heal mutates
```

### 3.6 Interfaces (implicit)
Any type with the right methods satisfies an interface automatically — Go-style,
checked at compile time.

```msr
interface Shape:
    fn area() -> float

struct Circle:
    r: float
    fn area() -> float:
        return 3.14159 * r * r

fn total(shapes: list[Shape]) -> float:     # Circle fits Shape automatically
    var sum = 0.0
    for s in shapes:
        sum += s.area()
    return sum
```

Calls through an interface are statically dispatched whenever the compiler can prove the
concrete type; otherwise via a small vtable.

### 3.7 Optional values: `T?`
Only `T?` can be `none`. The compiler forces a check before use. Zero runtime cost
(`Player?` is a nullable pointer; `int?` adds a flag only where used).

```msr
fn find(name: txt) -> Player?:
    ...

p = find("Amos")
if p:
    print(p.hp)         # p is narrowed to Player here
hp = p?.hp ?? 0         # safe access + default
```

### 3.8 Errors as values: `T!`
**`?` = might be missing. `!` = might fail.**

```msr
fn load(path: txt) -> Config!:
    text = try read_file(path)      # on error: return it to the caller
    return parse(text)

cfg = load("app.cfg") except e:     # handle inline; block's value is the fallback
    print("error: {e}")
    Config.default()

fn fail_example() -> int!:
    raise Error("bad input")        # produce an error value
```

- Errors cannot be ignored: using a `T!` without `try` / `except` is a compile error.
- Cost: a returned flag — no stack unwinding, no hidden control flow.
- **Bugs panic** (out-of-range index, failed assertion, overflow in debug): the program stops with a clear message and stack trace.

### 3.9 Enums and pattern matching
Enums can carry data. `match` must be exhaustive (compiler-checked) and compiles to a jump table.

```msr
enum Shape:
    Circle(r: float)
    Rect(w: float, h: float)
    Empty

fn area(s: Shape) -> float:
    match s:
        Circle(r): return 3.14159 * r * r
        Rect(w, h): return w * h
        Empty: return 0.0
```

### 3.10 Loops and ranges

```msr
for i in 0..10:             # 0 to 9
    print(i)
for i in 1..=10:            # 1 to 10
    print(i)
for i in (0..100).step(5):
    ...
for i, item in items.enumerate():
    ...
while running:
    ...

middle = items[2..5]        # slicing (a view, no copy)
```

`break`, `continue` as in Python. Range loops compile to plain C `for` loops.

### 3.11 Logic and literals
`and`, `or`, `not`; literals `true`, `false`, `none` (all lowercase).

```msr
if ready and not paused:
    start()
```

### 3.12 Strings
Every string interpolates `{expr}`; `{{` / `}}` for literal braces. Format specs after `:`.
Interpolation is lowered at compile time — no runtime format parsing.

```msr
print("hi {name}, you have {count + 1} msgs")
print("pi is {pi:.2}")
print("literal {{braces}}")
```

---

## 4. Syntax — proposed defaults (not yet confirmed)

| Feature | Proposal | Example |
|---|---|---|
| Modules | One file = one module | `import math`, `from math import sqrt` |
| Visibility | Public by default; `_name` is module-private (Python convention, but enforced) | `fn _helper():` |
| Lambdas | `fn(x) => expr` | `items.map(fn(x) => x * 2)` |
| Explicit generics | Square brackets, constraints via interfaces | `fn max[T: Comparable](a: T, b: T) -> T:` |
| Constants | `const` = compile-time constant | `const MAX_HP = 100` |
| Compile-time code | `const` functions / blocks run at compile time | `const TABLE = build_table()` |
| Entry point | Top-level statements in the main file form `main` (script feel); `fn main()` also allowed | |
| Comprehensions | Python-style | `sq = [x * x for x in 0..10 if x % 2 == 0]` |
| Tuples | Parentheses, destructuring | `(a, b) = (1, 2)`, `fn divmod(a, b) -> (int, int):` |
| `defer` | Run at scope exit | `defer file.close()` |

---

## 5. Type system

### 5.1 Static, inferred
Every expression has a type known at compile time. Annotations are only *required* where
inference can't decide (e.g. an empty list: `var xs: list[int] = []`).

### 5.2 Generic by default (monomorphization)
Un-annotated parameters make a function generic. The compiler generates one specialized copy
per distinct combination of argument types actually used — the same machine code as
hand-written C, at the cost of compile time. Errors are reported at the call site with the
inferred types shown.

### 5.3 What's deliberately excluded (to stay fast)
- Runtime dynamism: no `eval`, no adding fields at runtime, no monkey-patching.
- Heterogeneous lists without a declared type: `[1, "a"]` needs an `enum`.
- Arbitrary-precision ints by default (use a `BigInt` library type when needed).
- Inheritance (use interfaces + composition).

---

## 6. Memory model

### 6.1 Mutable value semantics
In the default layer there are no pointers or references. Assignment and passing behave like
copies; the compiler turns them into **moves** or **shares** whenever the original is not
used again or not modified. Because two names can never alias the same mutable memory,
the compiler may freely move, reorder, vectorize and re-layout data.

### 6.2 Automatic memory tiers
For every allocation, the compiler picks the **cheapest tier it can prove safe**:

| Tier | Strategy | Runtime cost | Chosen when |
|---|---|---|---|
| 0 | Registers / stack | Free | Value never escapes (escape analysis) |
| 1 | Inferred regions | ~Free (bulk-freed) | Values that die together, e.g. all temps of one loop iteration |
| 2 | Unique ownership + move | Free | Exactly one owner at a time |
| 3 | Reference counting + in-place reuse | Small | Value is genuinely shared |
| 4 | Manual | Your call | Only inside `unsafe` |

Tier 3 uses **reuse analysis** (from Koka/Lean 4's Perceus): when a refcount is 1, an
"immutable-looking" update like `xs = xs.map(f)` reuses the memory in place.

**Borrowing** sits between tiers 2 and 3: a variable that reads part of another one, while
nothing can change that other one, holds no reference at all (decision 97). Because values
have no references, the compiler proves this from the function's text alone.

Tier 3 is also the **safety net**: anything the compiler can't place in a cheaper tier still
works correctly — it's just slightly slower, and `--explain` says so.

The user never writes `free`.

### 6.3 Control layer — opt in when you want

```msr
with arena:                     # everything allocated here is freed in one shot at block end
    tree = parse(file)
    process(tree)

with layout(soa):               # override the compiler's layout choice
    var particles = [...]

fn dot(a: list[f32], b: list[f32]) -> f32:      # parameters are borrowed already (no copy, read-only)
    ...

unsafe:                         # full C: raw pointers, manual alloc/free
    buf = alloc[u8](4096)
    defer free(buf)
```

---

## 7. Performance features

### 7.1 Whole-program compilation
The compiler sees the entire program at once, enabling cross-function ownership inference,
full specialization, devirtualization and aggressive inlining. (Large projects will need
incremental caching — later phase.)

### 7.2 Compiler-chosen data layout
Because there's no aliasing, the compiler may:
- store `list[Struct]` as **struct-of-arrays** when loops access fields independently (cache- and SIMD-friendly) — something C programmers do by hand;
- reorder struct fields to minimize padding;
- split rarely-used ("cold") fields away from hot ones.

### 7.3 Compile-time execution
Any pure function can run at compile time (`const`), e.g. to precompute lookup tables.

### 7.4 `--explain`
The compiler reports every decision that affects performance:

```
$ messer build main.msr --explain
main.msr:14  `report`     → region (freed per loop iteration)
main.msr:22  `cache`      → refcounted (shared by 2 owners)  ← in hot loop
main.msr:30  `[Particle]` → struct-of-arrays, loop vectorized (AVX2)
```

### 7.5 Everything together

```msr
struct Particle:
    pos: Vec3
    vel: Vec3
    mass: f32

fn step(var particles, dt):
    for p in particles:
        p.pos += p.vel * dt

var ps = [Particle.random() for _ in 0..1_000_000]
for frame in 0..1000:
    step(ps, 0.016)
    report = summarize(ps)      # temps → region, freed each iteration
    print(report)
```

No types, pointers or frees written — the compiler: stores `ps` as SoA, vectorizes `step`,
passes `ps` without copying, and bulk-frees `summarize`'s temporaries every frame.

---

## 8. Compiler architecture

- **Implementation language:** C (C11), no external dependencies beyond a C compiler.
- **Backend (default):** emit C, then call `gcc` / `clang -O2`. We get decades of optimizer work for free and C-level speed immediately.
- **Backend (`--native`):** x86-64 assembly written by the compiler itself, assembled with NASM, for full independence.

### Pipeline (as built)

```
source (.msr)
  → Loader         the main file and every module it imports (once each, cycles reported)
  → Lexer          text → tokens; INDENT / DEDENT / NEWLINE for Python-style blocks
  → Parser         tokens → AST (recursive descent + precedence climbing), docstrings
  → Checker        names, inference, generics made per use, narrowing, T? / T!,
                   interfaces, mutability; rewrites Python habits into plain Messer
  → Consteval      runs every const at compile time
  → Ownership      moves at last use, borrows, hand-overs, regions (shared by both backends)
  → C backend      one C file (runtime + program) → gcc
  → or: Hoist      loop clean-up (unroll, hoist, share) → native backend → NASM → link
```

There is no separate IR: both backends read the checked, annotated AST. `messer
ide` stops after the checker and reports what it knows about each name to
editors.

---

## 9. Roadmap

Every phase produces a working language.

| Phase | Goal | Memory | Output |
|---|---|---|---|
| **1** ✅ | Lexer, parser, type inference, functions, structs, control flow, `int/float/bool/txt` | Stack + compiler-inserted refcounting for text | C |
| **2** ✅ | `list`, `dict`, enums + `match`, `T?`, `T!`, interfaces, modules | Copy-on-write for lists and dicts ✅; + ownership and moves (fewer refcount operations) | C |
| **3** ✅ | Generics by default ✅, comprehensions ✅, tuples ✅, standard library ✅ (math, text, fs, time, random, sys), `defer` ✅, lambdas ✅, `with arena` ✅ | `with arena` regions ✅ (inferred regions moved to phase 4) | C |
| **4** ✅ | `--explain` ✅, compile-time execution ✅ (constants), `unsafe` ✅ | Moves on last use ✅, in-place `txt +=` ✅ (first reuse analysis), inferred regions for loops ✅ | C |
| **5** ✅ | Loops checked once + SIMD through the C compiler ✅, field reordering ✅, automatic SoA layout ✅ | | C |
| **6** 🚧 | Native backend: the whole language ✅ (every test program, example and library module, same output as the C backend), ownership inference ✅, optimizer passes ✅ (loop versioning, regions per iteration, unrolling, hoisting, inlining), 0.96× C on the benchmarks; left: struct-of-arrays lists natively, ARM (x86-64 Windows, Linux and macOS done) | Same ownership pass as the C backend; reference counting only for what is really shared | NASM x86-64 |
| **6b** 🚧 | Libraries and tooling: `os`, `path`, `json`, `csv`, `datetime`, `collections`, `heap`, `log`, `scan` ✅; VS Code extension with hover types, errors as you type, go to definition ✅ (`messer ide`); next: `regex`, command-line arguments, HTTP | | |
| **7** 🚧 | Self-hosting: the compiler written in Messer (`compiler/`), stage by stage against the C compiler's output (§9.8); lexer ✅, parser ✅, checker ✅, C backend ✅, driver ✅ (it builds itself), native backend ✅, fmt ✅, audit ✅, ide ✅, packages ✅ | | C, then native |

### 9.1 Phase 1: what was built (2026-11-13)

- **Whole pipeline** in C11 with no dependencies: lexer → parser → checker →
  C code generator → `gcc` → native executable. Commands: `messer run`, `build`
  (`--release`, `--emit-c`), `check`, `test`, `lex`, `parse`.
- **Memory:** values on the stack; `txt` (and structs holding `txt`) use reference
  counting where **the compiler** inserts every retain/release. Temporaries die at
  the end of their statement, variables at the end of their block, and
  `return`/`break`/`continue` release whatever they leave. Fresh values are
  moved without a retain. `trim()` returns a view that shares its buffer.
  This is tier 3 from §6.2, the safety net. Later phases move most
  values into the cheaper tiers.
- **Runtime** (`runtime/messer_rt.h`) is embedded into the compiler executable and
  then into every generated program, so programs depend only on libc.
- **Testing:** `messer test` runs Messer programs that state their expected
  output, compile errors or panics in comments, and fails any program that ends
  with live allocations. 25 programs + 60 lexer unit tests.
- **Speed:** recursive `fib(35)` runs within ~10–20% of hand-written `gcc -O2` C,
  ~6× faster than Python.

### 9.2 Phase 2: what was built

- **Lists** `list[T]`: specialized C helpers per element type (no boxing),
  negative indexes and slices like Python, `append`/`pop`/`insert`/`clear`/
  `reverse`/`sort`/`contains`, `in`, `+`, `==`, `sum`, `for x in xs`.
  **Copy on write:** `b = a` shares the buffer; the first write to either side
  copies it, so value semantics cost nothing until they matter. A list adds
  indirection, so a struct can hold a list of itself (trees).
- **Dicts** `dict[K, V]`: insertion-ordered (an entry array plus an
  open-addressing index), copy on write, `get` → `V?`, `keys`/`values`/
  `remove`/`clear`, `in`, `==`, `for k in d`.
- **Enums** with data, compiled to tagged unions, and an exhaustive `match`
  (variant patterns with bindings, literal patterns, `|`, `_`).
- **Optionals** `T?`: a `{has, value}` struct; `if p:` unwrapping; `?.`, `??`.
- **Errors** `T!`: a `{ok, value | error}` struct; `raise`, `try`, `except`.
  `try` frees every pending value on the way out.
- txt indexing and slicing by character (views that share the buffer), struct
  and enum `==`.
- **Interfaces** (implicit, Go-style): a struct fits when its methods match by
  name, parameter types and return type. An interface value is a box (a
  reference-counted copy of the struct) plus a vtable of generated thunks.
- **Modules**: one file = one module, `import x` / `import x as y` /
  `from x import a, b`, qualified names in expressions and types, `_private`
  names, shared loading, cycle detection, errors reported in the right file.
- 50 test programs, all leak-checked; `examples/calculator.msr` uses most of it.

### 9.3 Phase 3: what was built

- **Generic functions:** untyped parameters make a function generic; each call
  with new argument types makes a specialized copy (monomorphization), and the
  return type is inferred from the `return`s.
- **Comprehensions** for lists and dicts, **tuples** (multiple returns,
  unpacking, swaps, `enumerate`, `zip`, `items`).
- **`extern fn`** and a **standard library** written in Messer over a small set
  of C natives: `math`, `text`, `fs`, `time`, `random`, `sys`.
- **`defer`**, emitted on every exit path.
- **Lambdas and closures** (`fn(x) => ...`), function types, named functions as
  values, `map`/`filter`/`any`/`all`.
- **`with arena`:** all allocations go through one allocator with a small
  header, so a block can switch to bump allocation and free everything at its
  end; the checker proves nothing managed escapes.
- 63 test programs, all leak-checked.

### 9.4 Phase 4: what was built

- **`--explain`** (`messer explain file.msr`, or `build --explain`): every
  decision that costs or saves memory and time, per line, with reasons, and a
  summary. Tests can check it with `# expect-explain:`.
- **Moves on last use:** storing a variable at its last use (or right before
  it's reassigned) moves the value instead of adding a reference. Besides
  saving the retain/release pair, the moved value stays uniquely owned, so a
  later change to it doesn't trigger a copy-on-write copy.
- **In-place `txt +=`:** a text nobody else holds grows in its own buffer with
  doubling capacity: building text in a loop went from quadratic to linear
  (100k appends: 333 ms → 27 ms; 2M appends: over 20 s → 33 ms).
- **Compile-time constants:** `const` runs real code (functions, loops, lists,
  comprehensions) in an interpreter inside the compiler; the program contains
  only the result.
- **`unsafe:`** blocks: `ptr[T]`, `alloc[T](n)`, `free(p)`, raw `p[i]`,
  pointers to and from `extern fn`, and no bounds or overflow checks inside.
  Pointers can't leave the block (checked on every expression).
- No `&T` (decision 67).
- **Inferred regions:** a loop whose iterations keep nothing they allocate
  gets a region per iteration, with a 256 KB budget and pooled chunks
  (decision 68). Text-heavy loops: 183 → 124 ms; even a loop with one tiny
  allocation per iteration: 694 → 485 ms.
- 71 test programs, all leak-checked.

### 9.4b Testing round

Edge-case probes (numbers, text, collections, gotchas from other languages,
memory) and a benchmark suite against C, Node and Python (`bench/`). Fixed:
quadratic `text.split`, silent crashes on stack overflow, double lookups in
list updates and dicts, missing default/keyword arguments and open-ended
slices. Result: ~1.13× C on average, 81 test programs. A speed round after it
(sharing checks once per loop, appends straight into the text) brought it to
~1.08× C; two other ideas were measured, didn't help, and were dropped.

### 9.5 Not built yet

Regions for whole functions or call trees (only loop iterations get them so
far), methods on enums, calling `Type.method()`, `match` as a value inside
brackets, lambdas that change captured variables (by design, they copy); at
compile time: structs, dicts, optionals, errors, `match` and float-to-text.
(Built since this list was first written: `except` inside expressions,
narrowing after `if not p: return`, generic structs, wrapping operators.)

### 9.5b Libraries and tooling (2026-11-27/28)

After two rounds of outside testers, the work turned to what makes the
language pleasant day to day (decisions 171–177): wrapping operators
`+% -% *%`, `ord`/`chr`, raw strings, docstrings, and narrowing that holds
through method calls; standard modules `os`, `path`, `json`, `csv`,
`datetime`, `collections`, `heap`, `log` and `scan`, all written in Messer
(each one also found a compiler gap that was fixed rather than worked
around); `messer ide` and a VS Code extension (hover types, errors as you
type, go to definition, colors by meaning); and the benchmarks re-run with
the native backend and peak memory: 0.80× C (C backend), 0.96× C (native),
about 28× faster than Python, memory close to C.

### 9.6 Phase 6 (in progress): the native backend

**First slice (2026-11-14):** `messer build --native` writes NASM x86-64
assembly (`src/native.c`), assembles it with NASM and links it with the
runtime prebuilt as an object (`runtime/native_rt.c`). It covers `int`,
`float`, `bool`, functions (recursion, stack arguments, extern C math),
`if`/`while`/range `for`, `break`/`continue`, constants, `unsafe:`, and
`print` with interpolation and format specs. Anything else is refused with
the feature and the line.

- **Same behavior as the C backend:** same output, the same panic messages
  and lines for overflow, division, shifts, steps, `int(nan)` and assertions,
  and the same exit codes; checked by `tests/programs/native_scalars.msr` in
  debug and release, and by 21 one-line panic programs compared across both
  backends.
- **Code quality without an optimizer:** most-used locals in callee-saved
  registers (weighted by loop depth), operands used in place, temporaries in
  scratch registers when no call can intervene, conditions as jumps.
  fib(35) takes 148 ms against the C backend's 106 ms at `-O3`; mandelbrot
  takes 2× (gcc reuses `zr*zr` between the loop test and the body; there is
  no common-subexpression pass here yet).
- **Second slice, text (2026-11-15):** `txt` locals, parameters and results,
  `+`, `+=`, comparisons, `in`, `len`, `s[i]`, `s[a..b]`, the text methods,
  f-strings and `txt(x)` as values, `for c in s`. Reference counting is
  inserted by `native.c` itself (decision 81); the leak check in every test
  run proves it balances. `tests/programs/native_text.msr` covers sharing,
  self-assignment, appends to shared text, returns from inside loops and
  temporaries in loop conditions. Appending a million numbers: 117 ms native
  vs 110 ms with C (171 ms before formatting straight into the text).
- **Third slice, lists (2026-11-15):** lists of numbers, bools, text and
  lists: literals, comprehensions, indexing and element assignment (nested
  too), slices, `+`, `==`, `in`, the list methods, `for x in xs`, `var` list
  parameters. One runtime buffer layout names its element kind, so a single
  set of functions serves every list type (decision 82). Copy on write,
  snapshot loops, the evaluation order of `xs[i] = v` and reading `m` before
  `m.pop()` in an argument list all match the C backend, checked by
  `native_lists.msr` and 14 panic and aliasing programs compared across
  both backends. The sieve, arrays and sort benchmarks now compile natively:
  sort 431 ms vs 410 ms (C), sieve 204 vs 127, arrays 487 vs 122 (gcc
  vectorizes; native code checks bounds on every access).
- **Fourth slice, structs (2026-11-15):** constructors with defaults and
  keyword arguments, fields read and assigned at any depth, methods that
  change the struct or not, `==`, printing, lists of structs, structs holding
  lists of themselves, struct parameters and results. Fields are laid out in
  declaration order; each struct gets a descriptor the runtime walks to
  retain, release, compare and print it (decision 83). `native_structs.msr`
  and a set of panic and aliasing programs (element and field
  self-assignment, copy on write through fields, temporaries in loop
  conditions, methods on temporaries, six-argument methods returning
  structs) give identical output and exit codes with both backends. nbody,
  particles and binarytrees now compile natively, at 4.2×, 6.5× and 3.8× the
  C backend's time: the C backend stores `list[P]` as one array per field
  and gcc vectorizes, while native code finds and bounds-checks the element
  again for every field it touches.
- **Fifth slice, dicts (2026-11-15):** `int`, `bool` and `txt` keys, any
  supported value, literals, comprehensions, element reads and writes at any
  depth, the dict methods except `items()`, `for k in d`, and
  `d.get(k) ?? default`. One runtime dict for every kind (decision 84),
  laid out like the C backend's. `native_dicts.msr` and a set of panic
  programs (missing keys of each type, nested missing keys, compound updates
  whose value prints before the lookup panics) match the C backend. wordfreq
  compiles natively: 284 ms vs 190 ms.
- **Sixth slice, enums and optionals (2026-11-15):** enums with or without
  data, `match` (variant patterns with bindings, literal patterns on ints,
  bools and text, `_`, `A | B`), optionals of every supported type (`none`,
  `if p:` unwrapping, `?.`, `??`, `== none`, `d.get(k)` as a value). Both
  join the struct registry with a descriptor form of their own (decision 85),
  so lists, dicts, fields, copies and printing needed no new code.
  `native_enums.msr` (references inside payloads, an enum holding a list of
  itself, the matched variable reassigned inside its arm, `break` /
  `continue` / `return` in arms, optionals of numbers, text, lists, structs
  and enums) matches the C backend with no leaks, debug and release.
- **Seventh slice (2026-11-15): errors.** `T!` and `!` functions and
  methods, `raise` (text, `Error(...)`, a caught error raised again), `try`
  anywhere in an expression, `except` with or without a name, with a
  fallback or leaving with `return` / `break` / `continue` / `raise`, into
  locals, elements, fields and dict entries, and `fn main() -> !`. A failing
  function returns like a successful one; the error waits in a runtime slot
  and a flag the caller tests after the call (decision 86), and the way out
  is the same as `return`'s, so the reference counting needed nothing new.
  `native_errors.msr` (every result kind, errors passing through frames
  that hold text and lists, re-raising, methods that fail halfway) and
  `native_error_main.msr` match the C backend with no leaks, debug and
  release. Writing them found four bugs outside the native backend, fixed
  for both: `try f()` alone on a line (for a `-> !` function) was rejected
  as doing nothing, `return none` didn't compile in a `-> T?!` function,
  `d[k] = f() except ...` looked the key up instead of inserting it, and
  `Error == Error` produced invalid C.
- **Eighth slice (2026-11-15): tuples.** Tuple values of every supported
  type, `t[0]`, `return a, b`, unpacking and swaps, `==`, printing, tuples
  inside lists, dicts, fields and optionals, `enumerate`, `zip` and
  `d.items()`. A tuple is a struct-registry entry whose fields are its
  elements (decision 87), so only building, unpacking and the three list
  builders were new code. `native_tuples.msr` (text and lists inside, swaps
  and rotations of managed values, unpacking from variables, tuples of
  enums and structs, `T!` tuple results) matches the C backend with no
  leaks, debug and release.
- **Ninth slice (2026-11-15): lambdas and function values.** Closures that
  copy text, lists, structs, floats, bools, optionals, dicts, tuples and
  other closures; curried and nested lambdas; named functions as values
  (also ones that can fail); functions in fields, lists, dicts and tuples,
  passed, returned and swapped through `var` parameters; `map`, `filter`,
  `any` and `all`. A function value is a pointer to a counted closure whose
  code gets the closure in r10 (decision 88), so a named function is its own
  closure code and calls through a value cost one indirect call.
  `native_lambdas.msr` matches the C backend with no leaks, debug and
  release; `lambdas.msr` now also runs natively. Writing it found a C
  backend bug, fixed: a function type whose parameters or result were a
  list, an optional, a result or a dict was declared before those types, so
  the generated C didn't compile.
- **Tenth slice (2026-11-15): defer.** Deferred blocks run when their block
  is left by falling off its end, `break`, `continue`, `return` (after the
  result is computed) or an error passing through, newest first. Each exit
  generates the pending blocks in place (decision 89); a failure with
  deferred blocks pending gets an inline fail stub that sets the error
  aside while they run, so `except` inside a deferred block still works.
  `native_defer.msr` (errors through three frames, returns from nested
  loops, results computed before the deferred blocks change their
  variables, failing calls inside a deferred block while failing) and
  `native_defer_exit.msr` (an unhandled error at the top level) match the C
  backend with no leaks, debug and release; `defer.msr` and `arena.msr` now
  also run natively.
- **Eleventh slice (2026-11-15): interfaces.** Structs boxed as interface
  values, method calls through them (any result and argument kind, methods
  that can fail), interface values in lists, dicts, fields, optionals,
  tuples, closures and deferred blocks. An interface value is a pointer to
  a counted box with the closure header, and the vtable lists the struct's
  own methods (decision 90). `native_interfaces.msr` matches the C backend
  with no leaks, debug and release; `interfaces.msr`, `modules.msr` and
  `edge_memory.msr` now also run natively.
- **Twelfth slice (2026-11-15): sized numbers.** `i8`-`u64` and `f32`
  everywhere numbers go: arithmetic checked against each type's range with
  the C backend's messages (wrapping in `--release` and `unsafe:`), `u64`
  with unsigned instructions, shifts and `~` that wrap, conversions, and
  sized values in lists (at their own width), structs, dicts, optionals,
  tuples, enums and closures. Integers stay extended to 64 bits and are
  fitted after each operation; an `f32` is a double rounded to `f32` after
  each operation (decision 91). `native_sized.msr` and three panic tests
  match the C backend with no leaks, debug and release; `ints.msr`,
  `edge_numbers.msr`, `edge_gotchas.msr`, `const_eval.msr`,
  `consts_and_main.msr`, `panic_u8_overflow.msr` and `panic_convert.msr` now
  also run natively.
- **Thirteenth slice (2026-11-16): `var` number parameters and `ptr[T]`.**
  A number, bool or float passed as `var` goes as the address of a word slot
  holding it: the callee copies it in on entry and writes it back on every
  way out (also when it fails, as in C), and the caller stores the slot
  back into the variable, field or element, at that place's own width
  (decision 92). `alloc[T](n)`, `free(p)` and `p[i]` work for every number
  width, bools and structs of them, including nested fields like
  `ps[i].pos.x += 1`, elements passed as `var`, and pointers handed to C
  functions; a `ptr[S]` whose struct C would lay out differently is refused
  at the call. Writing to a `var txt` parameter with `+=` also wrote to the
  wrong address before; fixed. `native_var_params.msr` and
  `native_pointers.msr` match the C backend with no leaks, debug and
  release; `functions.msr` now runs natively, and `unsafe.msr` and
  `struct_layout.msr` give the same output (the test runner still skips
  them for their C-only `--explain` notes).
- **Fourteenth slice (2026-11-20): the standard library.** The library's
  functions written in C (`extern "msr_..."` in `lib/`: files, text search
  and parsing, random numbers, arguments, environment, time, `sys.exit`)
  are called through small wrappers in the native runtime that take `txt`
  by address and return it through the result address, like Messer
  functions (decision 93). Every module in `lib/` now compiles natively.
  `native_library.msr` matches the C backend with no leaks, debug and
  release; `slices_and_text.msr`, `stdlib.msr` and `regions.msr` now run
  natively (`regions.msr` gives the same output; the runner skips it for its
  C-only `--explain` notes). Every test the native backend skips now does so
  only for those notes.
- **Fifteenth slice (2026-11-20): first optimizer pass.** Measured on
  `bench/` first (native was 1.1× to 4.8× plain C), then:
  - **Loop versioning** (decision 94): a `for i in a..b` loop whose lists
    are only indexed in its body is generated twice. Before the fast copy,
    each list is checked once (not empty, `b` within its length, unshared
    when the body writes to it); each then has a pointer to `xs[i]` in a
    register, moved one element on with `i`, so `xs[i]` and `ps[i].x` are
    single loads and stores. If a check fails the ordinary loop runs, so
    panics and copy-on-write behave as before.
  - **`movapd` for register copies** (and zeroing before `cvtsi2sd`):
    `movsd` between registers waits for the destination's old value, which
    chained every float expression through `xmm0`.
  - **Inline appends** when the list is unshared and has room.
  - **The last argument** of a call goes straight into its register.
  arrays 459 → 160 ms, nbody 328 → 103, particles 610 → 171, mandelbrot
  330 → 144, sieve 202 → 150, fib 73 → 58; now 1.1× to 2× plain C except
  wordfreq (3×). New test `native_fast_loops.msr`.
- **Sixteenth slice (2026-11-20): the slow cases.** The three benchmarks
  still far behind:
  - **Regions per loop iteration** (decision 95): loops the checker marks
    `region` get one natively too. Locals live in the function's frame, so
    each iteration releases the managed variables declared in its body
    before the region ends, and so do `break`, `continue` and `return`
    (innermost loop first, after its deferred blocks). A loop whose calls
    go only to functions that allocate nothing (`block_allocates_with`,
    shared with the C backend's test) counts as allocating nothing, so it
    gets no region of its own.
  - **binarytrees** also needed: a `for x in xs` variable that borrows its
    element (the loop's snapshot keeps it alive), list literals allocated
    at their exact size, retain and release of lists and text inline with
    the free on a cold path, and per-struct retain/release code for structs
    with one counted field. `break` and `continue` now release the
    temporaries of the conditions they leave (a leak the checker's
    `regions.msr` showed natively).
  - **`while` versioning** (decision 96): `while v < hi:` (or `<=`) whose
    body ends with `v += step` (a positive literal or a variable the body
    doesn't change, and `hi` likewise) is versioned like a range loop.
  - **Dicts:** text and int keys are compared inline, and `d[k] = v` copies
    the table and releases the old value only when needed.
  binarytrees 1029 → 520 ms (0.66× plain C), wordfreq 3× → 1.7× plain C,
  sieve 1.8× → 1.3×. New test `native_slow_paths.msr`.
- **Next slices:** inlining small functions, common subexpressions, a Linux
  (System V) variant, and linking without gcc.

### 9.7 Making reference counting the exception

§6.2 promises that reference counting is the safety net, used only for
values that are really shared. Measuring (programs built with
`-DMSR_COUNT_RC` count every reference count change) showed it was the
default instead: binarytrees made 22 M changes, wordfreq 12 M. Steps:

- **The ownership pass** `own.c` (decisions 97, 98), shared by both
  backends: moves at last use (now native too), **borrowed variables**
  (`x = y.f[i]` reads in place while nothing changes `y`), loops that read
  their list in place when the body doesn't change it, and dict keys copied
  only when new. binarytrees 22.3 M → 7.4 M (what is left frees the trees),
  wordfreq 12 M → 6 thousand; native binarytrees 520 → 477 ms. New test
  `ownership.msr`.
- **Kept parameters** (decision 99): a parameter a function keeps (its last
  use stores or returns it, directly or by passing it to another kept
  parameter) is passed owned, so a caller's last use or temporary moves
  straight in and the value has one owner across the call (§6.2 tier 2
  across functions).
- **Take and put back** (decision 100): `var l = d.get(k) ?? []; l.append(x);
  d[k] = l` (and the same with `d[k]`, `xs[i]`, `p.f`) takes the value out
  of its place instead of sharing it, so the change happens in place instead
  of copying the list each time.
- **Methods keep parameters too** (decision 99 widened): a method's kept
  parameter is passed owned unless an interface declares a method of that
  name (a vtable call has one calling convention).
- **Text on the stack** (decision 101), **constant lists built once**
  (decision 102), **split pieces counted once** (decision 103), and **frees
  counted apart from count changes** (decision 104).
  binarytrees now makes no reference count changes (only its 7.4 M frees,
  as C), strbuild 6 instead of 2 M; the test programs 173 thousand changes
  plus 245 thousand frees, where the first pass counted 822 thousand of both.
  Text lookups in a loop without a region: native 2,101 → 574 ms; a constant
  list in a hot loop: 102 → 26 ms (C), 374 → 74 ms (native). New sections 8-11
  of `ownership.msr`.
- **Finding what is left** (decisions 105, 106): a counting build that
  records each change's call site (`-DMSR_COUNT_RC_SITES`) showed two
  patterns behind most remaining changes: copies of arguments around calls
  that nothing could change, and moves blocked by uses in other branches.
  Fixing both took the test programs from 173 thousand changes to 30
  thousand, dict_stress from 156 thousand to 18 thousand (what remains there
  is real sharing: snapshots of a dict that keeps changing).
- **More on the stack** (decision 107): `a + b` and `txt(x)` of text that is
  only read, and lists of numbers that are only read.
- **Functions used as values keep their parameters** (decision 108) and
  `--explain` **says why a reference was kept** (decision 109).
- **What stays counted, on purpose:** a value really held in two places
  (`b = a` with both still used, one text stored in two dicts, a snapshot
  of a dict that keeps changing). Messer's values are copies, so the only
  alternative to sharing with a count is copying, which costs far more than
  one increment. The count is what makes those copies lazy.
- **A real program** (decisions 110-116): `examples/tiny`, an interpreter
  for a small language written the natural way. Its first run took 7.4 s
  (a list inside an enum inside a dict was copied on every change);
  `var` names in patterns took it to 262 ms; matches in place, fixed names,
  enumerate without pairs and `try` handing its value on took its count
  changes from 14.1 M to 1.25 M and the time to 105 ms (C backend). Native
  went from 301 ms to about 240: per-type retain/release replaced the
  descriptor walk; the rest of its gap is the missing optimizer
  (inlining, register use), not memory.
- **Threads** (decisions 117, 118): `spawn f(args)` / `t.wait()`. Values
  are shared between threads, not copied; programs that spawn count
  atomically. Both backends (decision 121 for native).
- **Closer to C** (decisions 119, 120): against a hand-written C version of
  the interpreter, Messer's C backend went from 2.3× to 1.7× and native
  from 4.0× to 2.7× (CPU time). What's left in the C backend is mostly the
  size of values (a txt is 24 bytes, so the interpreter's values are 32
  where C's are 16); in native, the optimizer it doesn't have yet.

### 9.8 Phase 7: self-hosting (started 2026-12-01)

The compiler is rewritten in Messer, in `compiler/`, as a port of the C
compiler, not a redesign: every stage must give exactly the output of its C
counterpart, so each one is checked against something that already works
(the test programs, the examples, the library and the compiler's own
sources).

| Stage | Checked with | Status |
|---|---|---|
| Lexer | `messer lex`: every token, position and error | ✅ |
| Parser (and the loader) | `messer parse`: the tree printout | ✅ |
| Checker (and constant folding) | `messer check --dump`: the errors, and the checked tree with every expression's type and each constant's value | ✅ |
| Ownership, constants | the C they lead to | ✅ |
| C backend | `messer emit-c`: the generated C, byte for byte, with and without `--release` | ✅ |
| Driver (`build`, `run`, `test`, `explain`, the build cache) | `messerc test tests/programs` prints what `messer test` prints; `messer explain` on every file; `messerc` builds itself and the result makes the same C | ✅ |
| Native backend (`--native`, and the loop clean-up before it) | `messer emit-c --native`: the assembly, byte for byte, for Windows, Linux and macOS, with and without `--release`; `messerc test tests/programs --native`; `messerc` built with `--native` makes the same C and assembly | ✅ |
| `messer fmt` | `messer fmt --stdout` and `--stdin` on every file and on thousands of randomly re-spaced copies (formatting twice changes nothing); `--check`, folders, the project, writing in place | ✅ |
| `messer audit`, `messer ide` | `messer audit [--all]` and `messer ide [--stdin]` on every file (`--stdin` with edited text too) | ✅ |
| Packages (`new`, `init`, `add`, `install`, `update`, `remove`, `run` / `build` / `test` in a project) | the same steps in two copies of a project against local git repositories: the messages, exit codes and the files written (`messer.toml`, `messer.lock`, the fetched packages) | ✅ |
| The bootstrap, and the C sources retired | a compiler built by gcc from `messer-bootstrap.c` writes that file again; `messer` is built from the last release's bootstrap, and it and the compiler it builds do the same on every command and file | ✅ |

- **The tree lives in flat lists.** Messer values are copied, not shared,
  and the checker rewrites the tree in place all the time. So nodes sit in
  lists and point at each other by index: a rewrite is one write to a list
  element, and walking stays fast.
- **The loader comes with the parser.** `messer parse` prints every module
  a program imports, so the parser stage ports the loader too: the same
  search order, the same error messages, the same paths in them.
- **A dump to compare against.** `messer check` alone says little on a
  correct file, so `messer check --dump` prints the tree after checking:
  every rewrite the checker made, every expression's type, every
  constant's computed value. The Messer checker must print the same.
- **What the C library does, the runtime does.** A few things the C compiler
  gets from C (`strtod`, `%g`, absolute paths, the compiler's own path) are
  runtime functions the Messer compiler calls, so the results can't drift
  (decision 195).
- **The runtime is read, not embedded.** The C compiler carries `runtime/messer_rt.h`
  inside its executable; the Messer one reads it from `runtime/` next to the
  standard library, so the two can't hold different copies (decision 196).
- **Source as bytes.** Positions are byte offsets, as in the C compiler, so
  columns and token text match on any UTF-8 input.
- **The driver runs programs the way the C one does.** Running gcc with its
  messages in a file, running a test with its output and errors in files,
  setting an environment variable for the programs it starts, and the
  temporary files' names are runtime functions (`msr_os_run_to`,
  `msr_os_setenv`, `msr_os_temp_path`, `msr_os_make_exe`), ports of
  `process.c`, so exit codes (a crash on Linux: 128 + the signal) and file
  handling are the same (decision 197).
- **Built by itself.** `messerc` builds `messerc`; the two executables differ
  only in the link time stamp, the checksum and the temporary C file's name.
- **The native backend's pointers become keys.** `native.c` (with `hoist.c`,
  the loop clean-up that runs before it) is the largest stage. Where the C
  finds a value's home by a pointer, the port uses a key made of a kind and
  an index (a local, a `for` loop's hidden end or step, a match subject), so
  the same lookups find the same homes. One thing in the C made the assembly
  depend on the C library: locals of equal weight were ordered by `qsort`,
  which orders ties differently on Windows and Linux; ties now keep the
  order the locals were found in (decision 198). `messer emit-c --native`
  prints the assembly to compare.
- **Bootstrapping.** The C compiler stays as stage 0 until the Messer one
  builds itself and gives the same output as stage 0 does. Then its generated
  C (`messer-bootstrap.c`, attached to each release rather than kept in the
  repository, decision 201) is what a fresh checkout builds from, still with
  only gcc, and the C sources retire.
- **Then the rest.** The native backend, `fmt`, `ide`, `audit` and the
  package commands are ported after the C backend, each checked the same way.

---

## 10. Open questions

- **Concurrency model:** threads + message passing? async/await? data-parallel `for` loops? (Value semantics makes data races much easier to prevent.)
- **Standard library scope** for v1 (I/O, strings, math, collections).
- **Package manager / build tool.**
- **Interop with C:** calling C libraries directly (likely easy given the C backend).
- Confirm or change the **proposed defaults** in §4.

---

## 11. Decision log

| # | Decision | Chosen | Rejected | Reason |
|---|---|---|---|---|
| 1 | Execution model | Compiled | Interpreted | Speed |
| 2 | Variables | Bare = immutable, `var` = mutable | Pure Python, `let`/`var`, `:=` | Python feel + optimizer freedom |
| 3 | Function keyword | `fn` | `def`, `func` | Short, modern |
| 4 | Blocks | Indentation + colon | No colon, `end` | Python familiarity |
| 5 | Type names | `int float bool txt list dict` | `num`/`dec` | `num` implies decimals; `dec` implies exact decimal math |
| 6 | User types | `struct` with methods inside, implicit `self`, no inheritance | `class`, separate `impl` | Comfy + flat memory layout |
| 7 | Polymorphism | Implicit interfaces | Explicit traits | Duck-typing feel, compile-time checked |
| 8 | Errors | Values (`T!`, `try`, `except`) + panics for bugs | Exceptions | Visible, cheap, no unwinding vs. automatic memory |
| 9 | Null | `T?` + `none` | Anything nullable | No null crashes; no hidden overhead on plain values |
| 10 | Ranges | `0..10`, `0..=10` | `range()` | Short; doubles as slice syntax |
| 11 | Logic | `and/or/not`, `true/false` | `True/False`, `&&` | Python words, consistent lowercase |
| 12 | Strings | Always interpolate `{x}` | f-strings only | Less noise; compile-time lowering |
| 13 | Enums | Data-carrying + exhaustive `match` | Plain constants | Safe, fast jump tables |
| 14 | Compiler language | C | NASM | Asm compiler doesn't make *output* faster; C is far more productive |
| 15 | Initial backend | Emit C | LLVM, native | Fastest path to C-level speed; native comes in phase 6 |
| 16 | Name | Messer (`.msr`) | Kal, Keter | Hebrew "message", first-syllable stress; Kal is an existing language, Keter a known Haskell tool |

### Decisions made while building phase 1

| # | Decision | Chosen | Reason |
|---|---|---|---|
| 17 | Variable scope | Block scope: a variable lives until its block ends | Lets memory be freed as early as possible; use `x = a if c else b` (added) instead of assigning in both branches |
| 18 | Conditional expression | Python's `a if cond else b` | Needed with block scoping; familiar |
| 19 | `/`, `//`, `%` | `/` always gives a float; `//` and `%` round toward −∞ like Python (`-7 // 2 == -4`) | Python behavior, no surprises |
| 20 | Division by zero | Integers: panic. Floats: IEEE (`inf`, `nan`) | Integers have no "infinity"; floats stay as fast as C |
| 21 | Integer overflow | Panics in normal builds; wraps with `--release` | Safe while developing, full speed when shipping |
| 22 | Implicit conversions | Only lossless widening (`i32→int`, `int→float`, `u8→u16`...). Everything else needs `int(x)`, `u8(x)`..., which panic if the value doesn't fit | Comfy where it's safe, explicit where data could be lost |
| 23 | Number literals | Untyped until used: `pixel: u8 = 255`, `x: float = 1`, `big: u64 = ...`; out-of-range literals are compile errors | No casts needed for constants |
| 24 | Truthiness | None: `if n:` is an error with a hint to write `n != 0` | Avoids a classic bug source; conditions are always bool |
| 25 | Mutating methods | Inferred from the body (assigning a field, or calling another mutating method); calling one needs a `var` value | No `mut self` boilerplate, still checked |
| 26 | `var` parameters | Passed by reference; the argument must be a `var` variable and can't appear twice in the same call | Lets the compiler assume no aliasing |
| 27 | `self` | Implicit, but `self.x` is allowed (needed when a parameter has the same name as a field) | Python feel with an escape hatch |
| 28 | Keyword arguments | For struct constructors only (for now): `Player("Amos", hp=50)` | Most useful place; functions later |
| 29 | `len(txt)` | Counts characters (code points), so `len("שלום") == 4` | What people mean by "length" |
| 30 | Printing structs | `Player(name="Amos", hp=100)`: valid Messer that would construct the same value | Readable and copy-pasteable |
| 31 | Constants | Numbers, bools and txt computed from literals and other constants (no function calls) | Keeps them compile-time-able (phase 4 evaluates them in the compiler) |
| 32 | `upper()` / `lower()` | ASCII letters only for now | Full Unicode case mapping needs tables; later |
| 33 | List and dict copies | Copy on write: copies share memory until one side writes | Value semantics (no aliasing surprises) at reference speed |
| 34 | `for x in xs` | Iterates a snapshot; changing `xs` inside the loop doesn't affect it | Follows from value semantics; no "changed during iteration" errors |
| 35 | Indexing | Python-style: `xs[-1]`, slices `xs[a..b]` that clamp; txt indexes and slices count characters and share the buffer | Familiar; correct for Hebrew/emoji; no copies |
| 36 | Enum values | `Shape.Circle(2.0)` / `Color.Red`; patterns may drop the enum name (`Circle(r):`); `Rect:` matches without binding | Unambiguous construction, concise patterns |
| 37 | `match` | A statement; must cover every case (or `_`); literal patterns for ints/txt/bool, not floats | Exhaustiveness catches bugs; float equality is a trap |
| 38 | Unwrapping `T?` | `if p:` / `if p != none:` on a variable; `p` can't be reassigned inside | Safe without `if let` syntax; field access needs a variable first |
| 39 | Error values | Built-in `Error` with a `message`; `raise "text"` is shorthand | Simple now; typed error enums (`T!E`) can come later |
| 40 | `except` | Statement-level only; the block's last line is the fallback value, or it must leave | Keeps expressions simple; reads top to bottom |
| 41 | Unhandled errors | At the top level: print `error: ...`, exit code 1 (panics use 101) | Like an uncaught Python exception |
| 42 | `T!` placement | Only as a return type | Errors must be handled before a value is stored |
| 43 | Dict keys | Integers, txt, bool; insertion-ordered | Hashable and predictable; Python's ordering |
| 44 | `d[k]` on a missing key | Panics showing the key; use `d.get(k)` (`V?`) or `k in d` | Same as Python's KeyError, but `get` is type-safe |
| 45 | Interface values | A shared, read-only box holding a copy of the struct; converting copies, so later changes to the original don't show | Matches value semantics; sharing the box is safe because it never changes |
| 46 | Mutating methods and interfaces | A method that changes its struct can't satisfy an interface | Follows from read-only boxes; keeps interface calls side-effect-free on the value |
| 47 | Interface conversion | Implicit wherever a value is stored or passed, or explicit `Shape(x)` | Duck typing feel, checked at compile time |
| 48 | Modules | One file = one module, found next to the importing file; only the main file has top-level code and `fn main` | Simple mental model, no search paths |
| 49 | Privacy | Names starting with `_` aren't exported | Python's convention, now enforced |
| 50 | Built-in names | Local variables may shadow built-in functions (`sum`, `max`, `input`) | Python allows it; these are common variable names |
| 51 | Generic functions | Untyped parameters make a function generic; one compiled copy per type combination; the body is checked per use; without `->` the return type comes from the returns | The design's `fn add(a, b)` with C speed; inference keeps it Python-light |
| 52 | Comprehensions | `[e for x in xs if c]` and `{k: v for ...}` with any number of `for`/`if` clauses; the loop variable is local to the comprehension | Python's syntax; compiled as a plain loop, so no overhead |
| 53 | Tuples | `(int, txt)`; `return a, b`; `a, b = ...` unpacks (new names are immutable unless `var a, b = ...`); constant positions `t[0]`; immutable | Multiple returns and swaps the Python way; fixed positions keep them as cheap as a struct |
| 54 | Pair helpers | `enumerate(xs)`, `zip(xs, ys)` and `d.items()` return lists of tuples | Familiar; compose with `for a, b in` |
| 55 | C interop | `extern fn` with numbers, bool and txt; optional C name | Reuse the C world (libm) with zero overhead; enough to build the library |
| 56 | Standard library | Written in Messer in `lib/`, on top of a few runtime natives; found after the importing file's folder | Readable, extensible, and the same language users write |
| 57 | Library errors | Natives set an error flag that the Messer wrapper turns into `T!` | Keeps the C boundary to plain types while users get normal error handling |
| 58 | `defer` | Runs when the enclosing block is left by any path, newest first, before variables are freed; can't jump out | Cleanup that can't be forgotten, compiled inline at each exit (no runtime cost) |
| 59 | Lambdas | `fn(x) => expr` (one expression); function types `fn(T) -> R`; parameter types inferred from use | Short and Python-like (but `fn` instead of `lambda`, matching function declarations) |
| 60 | Closures | Captured variables are copied when the lambda is made and can't be changed by it | Value semantics: no shared mutable state, no surprises, safe to store and pass anywhere |
| 61 | `with arena` | A dynamic region: every allocation while the block runs (also in called functions) comes from bump-allocated chunks freed at block end; the checker forbids managed values escaping (stores to outer variables, returns, raise/try) | Gives C-arena speed for throwaway work without any unsafety; dynamic scope means library code benefits without changes; refcounting stays on, so values freed early inside the block still behave correctly |
| 62 | `--explain` | A report built from notes the code generator writes at the moment it decides (move or share, box, closure, arena, generic copy, folded constant), with the reason when the cheap option wasn't possible | The report can't drift from what the compiler really does, and "why wasn't this moved" is the question a user needs answered |
| 63 | Constants run at compile time | `const` may call any of the program's functions; an interpreter in the compiler runs them, and a constant that can't be computed is a compile error with the reason | §7.3's promise with no new syntax: `const` already means "fixed before the program runs", so making it really computed then (instead of at startup) is the natural meaning. Errors instead of a silent run-time fallback keep `const` predictable |
| 64 | Moves on last use | Decided per use from a source-order scan: last use at the declaration's loop depth, or a use followed by reassignment; never for parameters, loop/pattern variables, captures or variables used by `defer` | Simple, local and safe rules catch the common cases (`return out`, building a struct, the append-then-reset flush) without a full data-flow analysis; anything uncertain falls back to sharing, which is always correct |
| 65 | In-place `txt +=` | Grow the buffer when its reference count is 1, otherwise copy | Same idea as copy-on-write lists and Perceus-style reuse: value semantics stay exact, and the common accumulation loop becomes linear |
| 66 | `unsafe` | A lexical block where `ptr[T]` values, `alloc`/`free`, unchecked indexing and wrapping arithmetic are allowed; pointers can never leave the block (not returned, stored, captured or passed to Messer functions; only to `extern fn`) | Gives C-level control and C interop where someone asks for it, while the rest of the program keeps every guarantee: unsafety can't spread through values, and functions called from the block stay checked |
| 67 | No `&T` borrows | Dropped from the plan | Every parameter is already a read-only borrow (no copy, no reference count) and `var` parameters cover mutation, so `&T` would add syntax with no new meaning. `&T` in a type now gets an error that says so |
| 68 | Inferred regions for loops | Each iteration of a loop gets its own region when the `with arena` escape rules hold for its body (checked silently, per loop) and the body allocates; regions have a 256 KB budget, after which memory comes from the heap; finished regions return their chunks to a pool | Loop iterations are where values most often "die together" (§6.2 tier 1). Reusing the arena checker makes the inference exactly as safe as `with arena`. The budget bounds memory for long iterations, and pooling makes a region per iteration cheap enough to win even on tiny loops |
| 69 | Default values evaluated per call | A parameter's default is generated at each call that leaves it out; keyword arguments reorder to parameter order | Python evaluates defaults once, which makes `def f(xs=[])` share one list across calls, one of its best-known traps. Fresh evaluation is what people expect, and with value semantics it costs nothing extra |
| 70 | ASCII flag on text buffers | Each buffer lazily records whether it's all ASCII; then character positions are byte positions | Characters (not bytes) stay the unit users see, without paying the UTF-8 walk on the common case. Found by benchmarking: a split over 8 MB of text was quadratic |
| 71 | Crashes become panics | Stack overflow and bad pointers are caught, output is flushed, and a panic message is printed; programs get an 8 MB stack on Windows too | A silent exit code with lost output was the worst failure mode found in testing |
| 72 | Sharing checks once per loop | A list used inside a loop only as `x[i]` and `len(x)` is made unshared before the loop; its writes then skip the copy-on-write check (bounds are still checked) | Copy-on-write costs a check on every write; when nothing in the loop can share the list, one check before the loop gives the same result. nbody 102 → 76 ms |
| 73 | Appends write into the text | `s += "{...}"` and `s += txt(x)` format directly into `s` | The temporary text was most of the cost of building text. strbuild matches C |
| 74 | Dict index slots carry a hash tag | Slot = (top half of the hash << 32) \| (entry + 2); entries keep their hash; lookups inlined; text keys hashed with FNV-1a folded (ints keep splitmix) | Most probes are rejected from the index alone; growing never rehashes. |
| 75 | Dicts resist collision attacks | Hashing uses a secret seed per run (from the CPU's RDRAND, else the OS), made lazily with the first dict; a dict whose insert probes past 100 slots switches to SipHash-1-3 with a random 128-bit key | Fast hashing for everyone, and no denial of service from crafted keys: 40,000 attack keys took 1.9 s before (quadratic) and 27 ms after, even when the attacker knows the seed. Iteration is insertion-ordered, so the seed never shows in output; MESSER_HASH_SEED fixes it like PYTHONHASHSEED |
| 76 | Loops checked once | `for i in a..b` over lists indexed by `i ± k` gets one bounds test before the loop and two versions of the loop: unchecked (through `restrict` pointers) and ordinary; release builds use `-O3` | Bounds checks themselves are cheap, but they stop the C compiler from vectorizing. Versioning keeps every check's effect (the ordinary loop panics at the same step) while the common case runs at C speed. Value semantics make `restrict` true, which C code can't usually promise |
| 77 | Field reordering | Struct and enum-variant fields are laid out largest alignment first; structs reachable through `ptr[T]` keep declared order | Less padding means more elements per cache line, for free: no program can observe the order. The exception keeps C interop in `unsafe` predictable |
| 78 | Struct-of-arrays chosen by the compiler | A `list[S]` is stored as one array per field when S has at least two fields, all numbers or bools, no `ptr[S]` use, and its field uses are mostly in streaming loops (`ps[i].x` where `i` is the loop's own variable and the loop indexes the list no other way) rather than pairwise loops, whole-element access or one-off access. Whole elements are gathered/scattered; a method or `var` argument on `ps[i]` works on a copy that is stored back at the end of the statement (also on the error path) | Field loops touch only the fields they use and vectorize per field (particles: 132 → 91 ms, faster than C's array-of-structs). Value semantics make copy-out/write-back exact, so no program restrictions are needed. Pairwise loops like nbody (`bs[i].x - bs[j].x`) are faster with the ordinary layout (71 vs 93 ms), which is why the choice counts streaming uses. `MESSER_NO_SOA=1` / `MESSER_SOA_ALL=1` force either layout, so tests compare both |
| 79 | Native backend reuses the C runtime | `--native` generates assembly for the program but links the existing runtime, compiled once into an object; generated code calls `msrn_*` helpers for printing and long operations | Rewriting the runtime in assembly first | Identical float printing, formatting and panic text for free, so the two backends can be compared line by line; the backend grows one language feature at a time, and the runtime can later be written in Messer itself (phase 7) |
| 80 | Native backend: one slice at a time, refusing the rest | Unsupported features stop the build with the feature and the line; only functions reachable from `main` are compiled | Falling back to the C backend silently; compiling everything up front | A silent fallback would hide what native code covers. Compiling only reachable functions lets programs import the standard library before all of it is supported |
| 81 | Native txt: owned locals, borrowed parameters, statement temporaries | A txt stays in memory and is passed by address; each local owns one reference (new value made owned, old released, then copied); parameters are borrowed; results come through a hidden out address; temporaries die at the end of their statement, and conditions that make them release them before jumping | Moves on last use and per-block lifetimes like the C backend | The simplest rule that is provably balanced, with the leak check as the proof. Locals living until the function ends costs some memory, not correctness; the C backend's finer lifetimes can come later with the optimizer |
| 82 | Native lists: one generic runtime | A native list is a pointer to a buffer `{rc, len, cap, kind, data[]}` whose `kind` names the element type; every list operation is one runtime function for all element types, and the generated code reads and writes elements inline with a bounds check and a slow path into the runtime | Generating helpers per list type as the C backend does | Assembly per list type would multiply the backend's size for every element type; with the kind in the buffer, release, copy, compare, sort and print recurse through nested lists by themselves. Inline element access keeps the hot path out of the runtime |
| 83 | Native structs: declaration-order layout, runtime descriptors | A native struct is its fields in declaration order, each 8-byte aligned; the compiler emits a descriptor per struct (size, fields' offsets, kinds and names) and the runtime retains, releases, compares and prints any struct by walking it; small stubs hand the descriptor over so generated code treats a struct like any managed value | Generating retain/release/eq/repr per struct in assembly; the C backend's reordered layout and struct-of-arrays lists | Descriptors extend decision 82's "kind" to structs: a list of structs, a struct in a struct and a struct holding a list of itself all work with no new runtime code per type. Reordering fields and splitting lists into arrays are layout optimizations, which belong to the planned optimizer pass |
| 84 | Native dicts: one runtime dict for every key and value kind | The native dict is the C backend's design (insertion-ordered entries, open-addressing index, copy on write, SipHash under attack) written once in the runtime, parameterized by the key and value kinds stored in the buffer | Generating a specialized table per dict type in assembly | Same reasoning as lists (decision 82): one implementation, nested values for free. The cost is a switch on the kind per hash and compare (wordfreq 1.5× the C backend); specializing the common key types can come with the optimizer |
| 85 | Native enums and optionals: struct-registry values with a tag word | An enum is its variant's number (8 bytes) followed by that variant's fields; `T?` is a has-value word followed by the `T`; both get descriptors (a form field added to decision 83's) that the runtime follows to the live variant or value. All zero is a valid value of each, so `none` is an empty temporary. A `T` stored where a `T?` is wanted is wrapped by the code generator where the value meets its destination | A 4-byte tag like the C backend's; optionals as nullable pointers; an AST pass that inserts explicit wrap nodes | Riding on the struct machinery made every container, copy, comparison and print work with no per-type code. An 8-byte tag keeps every field 8-aligned with no special cases. Wrapping in the generator keeps the shared tree untouched for the C backend |
| 86 | Native errors: a pending-error slot and a flag | A function that can fail returns its value exactly like one that can't; on failure it leaves the error (an owned txt) in the runtime's `msrn_err`, sets the byte `msrn_failing` and leaves by the normal return path. Every call of such a function is followed by one compare-and-jump: to the except block handling it, or to a stub that releases the live temporaries and returns (or, where nothing can fail, prints the error and exits) | A result struct `{ok, value, err}` like the C backend's; returning the flag in a register; stack unwinding | One slot is enough because nothing but releases runs between a failure and its handler. Values keep their usual registers and result temporaries, so `try` costs a compare and a never-taken jump, and failing reuses the `return` path's cleanup instead of a second one |
| 87 | Native tuples: struct-registry values | A tuple is laid out like a struct whose fields are its elements, with a descriptor form of its own (printed `(a, b)`); `t[i]`, whose index is always a constant, is a field access; `enumerate` / `zip` / `items` are one runtime function that reads the tuple's descriptor | Tuples as a separate kind with their own runtime support; passing tuples in registers | Like enums and optionals (decision 85), riding on the struct code made copies, comparisons, printing and containers work at once. Register passing can come with the optimizer |
| 88 | Native function values: counted closures, called with the closure in r10 | A function value is a pointer to a runtime closure `{rc, captures descriptor, code, captured values}`; the code is called with the normal convention plus the closure in r10. Named functions and lambdas that capture nothing are static closures that are never counted; a capturing lambda copies its variables into a new closure, laid out as a tuple whose descriptor the runtime uses to release them | The C backend's `{fn, env}` pair (16 bytes, two words to copy and pass); passing the environment as a hidden first argument, with a thunk per named function used as a value | One word is one more managed kind like a list, so every container, field and copy handled it at once. r10 is free in the Windows x64 convention (it is also the static-chain register of other compilers), so no thunks: a named function is its own closure code |
| 89 | Native defer: generated at every exit, error set aside | Each way out of a block (its end, `break`/`continue`, `return`, a failure leaving the function) generates the pending deferred blocks in place, newest first; on a failure the pending error is moved to a frame slot while they run and put back after | A runtime stack of deferred closures; one shared cleanup block per function reached by jumps with a "where to next" variable | Like the C backend, the cost is only code size: no runtime bookkeeping, and every deferred block is ordinary straight-line code the register allocator already understands. Setting the error aside keeps the one-slot error design (decision 86) correct when a deferred block calls something that can fail |
| 90 | Native interfaces: one pointer to a counted box, vtables of the struct's own methods | An interface value points at `{rc, struct descriptor, vtable, struct copy}`, the closure header (decision 88), so the runtime retains, releases and prints boxes with the code it has. The vtable holds the struct's method symbols directly; a call passes box + 24 as `self` and finds the vtable at `[self - 8]` | The C backend's `{box, vtable}` pair with a thunk per method; a separate box layout | Native methods already take `self` by address, so the thunks the C backend needs (to turn `void *` into the struct pointer) would only add a jump. Sharing the closure header kept the runtime change to one constructor |
| 193 | New libraries reuse what's inside Messer, and vendor only SQLite | `hash` and `crypto` call mbedTLS (already vendored for TLS) through a second hook table in the TLS glue; `sqlite` vendors the official amalgamation, built once like mbedTLS and linked only into programs whose externs name it (`MSR_SQLITE`); compression is Messer's own DEFLATE in the runtime (`MSR_ZIP`, compiled only when used); `toml`, `uuid`, `bytes`, `term`, the gzip and zip formats are Messer code. Handles to databases and statements are table slots, like sockets | Vendoring zlib or miniz; libsodium for crypto; a TOML library in C; exposing raw pointers to Messer code | Every dependency is code to update and audit: mbedTLS was already there, SQLite has no substitute, and DEFLATE is a few hundred lines that, tested against zlib both ways, give the same ratio. Writing the formats in Messer keeps them memory-safe and exercises the language |
| 200 | The compiler written in Messer does everything `messer` does | With `audit`, `ide` and the package commands ported, every command of the C compiler has its port in `compiler/`. The runtime gets `msr_os_writable` (Windows won't delete git's read-only object files otherwise) for removing a package's folder. `tools/selfhost.msr` takes `{}` for where the file goes in a command (`audit {} --all`). | 2026-12-03 |
| 201 | The bootstrap is the compiler's own C, attached to each release | `messer emit-c compiler/messerc.msr -o messer-bootstrap.c` gives one 7.3 MB C file (the runtime inside) that any C compiler turns into `messer`, so building Messer needs no older `messer`. It is the same on every system, so one file serves Windows, Linux and macOS. It is a release file (with its SHA-256) rather than a file in the repository: regenerated with every compiler change, it would add megabytes to the history each time. A compiler built from it must write the same file again (`make test-bootstrap`). The compiler in Messer reads the runtime from `runtime/messer_rt.h` instead of carrying it inside, so the downloads and `make install` carry that file. | 2026-12-03 |
| 202 | The C sources retire; `make` builds Messer with the last release's compiler | `src/` (and its lexer unit tests and the runtime embedder) is deleted. `make` fetches the release named in the Makefile (`BOOTSTRAP_TAG`), checks `messer-bootstrap.c` against `BOOTSTRAP_SHA256`, builds it with gcc (stage 0), has stage 0 write `compiler/` as C and builds `messer` from that. Pinning a release and its hash (not "latest") makes a build repeatable and a changed download fail. The compiler's own code may use only what that release understands; moving the pin forward is a one-line change after a release. With no C compiler to compare against, `test-selfhost` compares `messer` (built by stage 0) with the compiler `messer` builds from itself, on every command and file. | 2026-12-03 |
| 203 | Compiler passes take the tree, they don't share it | A pass that holds the program tree in a struct (`Loader`, `Checker`, `Eval`) hands it on by taking it: `tree = ev.tree` is followed by `ev.tree = ast.Tree()` whenever `ev` lives on, and the commands take the tree and diagnostics out of the loader. `tools/compile_speed.ps1` times the compiler on itself and on the tests, and is run before and after compiler changes | Leaving the second reference (each append to a shared list copies it whole: constant folding copied all 155,000 expressions once per constant, 96% of `messer check` on the compiler); making the ownership pass move fields out of structs that are still used | Copy on write is cheap only while values aren't shared; an extra holder that lives on turns every append into a copy of the list. Taking is one line where the holder outlives the hand-off, and it made `check` on the compiler 36 times faster (8.5 s to 0.24 s) and `emit-c` 19 times (8.8 s to 0.47 s), with the same output | 2026-12-05 |
| 204 | `match` gives a value inside brackets | When `match` appears inside brackets and its `:` ends the line, the lexer lexes the cases like statements (newlines and indentation count, with the open brackets set aside) until the indentation returns to the line that opened it, or the bracket closes on the last case's line; it marks the last DEDENT, so the parser knows the brackets go on | Keeping `v = match x:` first; a one-line form (`match x { ... }`); parentheses around each case | Python programmers write `print(match x:` and expect it to work; the cases keep the same look as everywhere else. Only the lexer and one parser check change, so the checker and both backends needed nothing new | 2026-12-05 |
| 205 | Operators on structs are methods with Python's names, rewritten by the checker | `a + b` on a struct with `__add__` becomes the call `a.__add__(b)` in the checker (`__radd__`... for a struct on the right only, `__contains__` for `in`, `__getitem__` / `__setitem__` for indexing, `__len__`, `__neg__`, `__invert__`, `__str__` for `print`, interpolation and `txt()`); missing comparisons come from `__lt__`, `!=` from `__eq__`, and `a += b` is `a = a + b`. Without `__eq__`, `==` compares the fields as before | Operator declarations (`fn +(o: Vec)`); plain names (`add`, `lt`), which would take ordinary method names like `Set.add`; an operator interface per operator | Python programmers already know the names, and the dunders can't clash with ordinary methods. Rewriting to calls in the checker means both backends, `explain` and the IDE need nothing new. Comparisons built by swapping sides would change the order of evaluation, so they are refused when both sides have side effects | 2026-12-05 |
| 206 | Generators become state machines in the checker | A function with `yield` returns `iter[T]`. The checker first checks the body as written (its errors, and what each name is), then builds a hidden struct from a copy of the body taken before: a field per variable that is declared where a `yield` can stop (plus the loop positions of `for` loops around a `yield`), and a `__next__() -> T?` that loads the fields into locals, runs a `while true` of states (an `if`/`while`/`for` holding a `yield` becomes states; statements without one stay as written) and saves the locals before each `yield`. The function's body becomes `return <the struct>(0, its parameters, zeros)`; a method's generator holds a copy of `self`. `for` loops then use the iterator protocol | Threads or channels per generator; coroutines with their own stacks; collecting the values into a list | No new runtime and nothing new in either backend: the result is ordinary Messer code, so `--native`, `--explain` and the ownership pass handle it, and a generator costs a struct and a call per value. Fields are loaded into locals so narrowing (`if x:`) works as written and lists change in place (the field is emptied while the local holds the value). Each generator is its own struct, so `iter[T]` can't yet be a parameter's type | 2026-12-05 |
| 207 | `messer doc` reads the source, not the checked tree, and writes Markdown only | It parses (no checking), takes each public declaration's header as written in the source, and the same comments `messer ide` shows: the `#` lines above, the comment at the end of the line, a docstring. The file's top comment or docstring is the introduction; lines indented two or more spaces are code | Signatures rebuilt from checked types; HTML output | Parsing only works on code that doesn't build yet and is fast; the source shows defaults and comments as the author wrote them. Markdown reads well as plain text, on GitHub and in editors, and anything that wants HTML can convert it |
| 208 | `messer bench` times in-process rounds; `--profile` instruments every function | A bench_ function is called through a pointer the optimizer can't see through, in rounds grown until one takes 50 ms; the best of 5 rounds is reported. `--profile` puts a timer in each function, stopped by a cleanup handler (as stack-trace frames are), so every way out is counted; own time is total minus callees' time, and recursion counts the outermost call's total | A sampling profiler; timing whole processes | Exact call counts and per-function time with no tools to install, on every platform gcc and clang run; the timer costs some nanoseconds per call, which the report's own times include for tiny functions. Best-of-rounds is steadier than an average when other programs run |
| 209 | `bigint`, `decimal`, `template`, `image` and `window` are written in Messer, with C only for the system side | `bigint` keeps base-10^9 limbs (products fit in an int); `decimal` is a `BigInt` and a scale; `template` takes its data as `json.Json`, so `json.encode` passes any struct; `image` packs a pixel as one int `0xRRGGBBAA` and writes PNG through `gzip`; `window` copies the picture into raw memory for a small C file (Win32, or X11 found with `dlopen`) compiled in only when imported | Binding GMP, mpdecimal, a template engine, libpng, SDL or raylib | Nothing to download or install, the same on every system, and readable: each library is one Messer file. The speed is enough for what they are for (1000! in 0.7 ms, a megapixel PNG saved in 0.12 s); a binding can come later where it is not |
| 210 | WebAssembly (`--wasm`) goes through the C backend to clang and wasi-libc (WASI preview 1); `messer run`/`test` run it with Node.js through a small runner, `runtime/messer_wasi.mjs` | The C the backend already writes compiles for wasm32 once the runtime leaves out what WASI lacks (terminal modes, processes, signals, the stack limit); the stack (64 MB, as elsewhere) sits below the data, so running out of it traps instead of overwriting globals, and its pointer is exported so the runner can flush what was printed after a trap; the runner runs the program on a thread with a 1 GB engine stack. Programs needing threads, the network, sqlite or window are refused before building; crypto calls fail with an error | Emscripten; a WebAssembly backend written in Messer, like `--native`; wasmtime as the only runner | Nothing new to learn or ship: the same C, the same output and panics (all 219 test programs it can run pass; 18 that need threads, the network, sqlite, window or other programs are skipped, each with its reason), one `.wasm` for any WASI runtime. Node.js is often already installed; `MESSER_WASM_RUN` takes another runner |
| 211 | Native speed: whole lists of structs freed in one stub, struct results built where they go, float pairs loaded in halves | A list of structs with nothing else pointing into them is freed by a per-type `LX<n>` stub that releases each element's fields in a loop and then the buffer (`msrn_list_free`), instead of a runtime call per element. `return S(...)` builds the struct straight in the caller's slot when nothing in it can fail half-way. A call in a list literal writes its struct result straight into the element. Two 8-byte fields loaded as a pair that overlap a pair stored just before are loaded as two halves (`movsd` + `movhpd`) instead of not being paired | Leaving these to the C backend (`--native` stays the fast compiler, the C backend the fast program); laying structs out as separate arrays per field, as the C backend does for particles | binarytrees went from 1.35x to 1.04x C, particles from 1.33x to 1.12x hand-written C. The struct-of-arrays layout would close the rest of particles but changes how every list of structs is stored; it waits until a program needs it. `2 * x` on floats is `x + x`, so no constant is loaded |
| 212 | Smarter editing from the same report: rename, references across files, signature help, type hints and quick fixes all come from `messer ide`'s list of names, which now includes every place a name is written (types in annotations, `from` imports, keyword arguments) | Rename and references run `messer ide` on the folder's `.msr` files that contain the name as a word, four at a time, and match places by where the name is defined; locals stay in their file; names outside the folder (the standard library) can't be renamed; an edit is made only where the file still says the old name. Signature help reads the call being typed from the text and the last good report; quick fixes read the error and its notes | A language server (LSP) in Messer that keeps the program in memory; renaming by searching the text | One source of truth: the checker already knows what every name means, and a rename that misses a place breaks the program, so the report had to list them all. Starting the compiler per file is fast enough (0.05 s for a small file, 0.25 s for one with more imports), needs no server to keep alive, and the plain-JavaScript extension stays dependency-free. An LSP server would let other editors share the work; it can be built on the same report later |
| 213 | WebAssembly gets crypto, SQLite, threads and the network: the libraries are built for wasm once (`make wasm-libs`); threads use wasi-threads with the WASI SDK; sockets go through one import, `messer.net`, that Messer's Node runner serves | mbedTLS (no platform entropy: `getentropy` through `mbedtls_hardware_poll`; `mbedtls_ms_time` from the monotonic clock) and SQLite compile for wasm32 into `build/wasm/` and, with threads, `build/wasm-mt/`. A program that spawns is built for `wasm32-wasip1-threads` with an imported shared memory (up to 4 GB); the runner makes the memory and starts a worker per `thread-spawn`. `runtime/messer_wasi_net.h` maps the BSD socket calls the runtime makes (and the TLS glue's) to `messer.net(op, a, b, c, in, inlen, out, outcap)`; the calling thread waits on its own SharedArrayBuffer (`Atomics.wait`) while the runner's main thread does the work with Node's `net`, `dgram` and `dns`, then wakes it. A panic on a thread ends the whole program (wasm has no setjmp) | WASI 0.2 sockets with wasmtime; asyncify to make blocking calls out of Node's callbacks; leaving these out of `--wasm` | WASI 0.2 sockets need a component-model runtime and a different libc target, and leave Node out; asyncify makes every program bigger and slower to serve the few that use the network. One synchronous import keeps the runtime's socket code the same on every system, so the TLS, HTTP and WebSocket libraries work unchanged; the price is that net programs need Messer's runner |
| 214 | `messer lsp`: a Language Server Protocol server written in Messer, checking in-process; the VS Code extension becomes its client | The server reads JSON-RPC from stdin through the runtime's own buffered reader, keeps open files' text, checks a file on open and save and once typing pauses for 250 ms, and answers every request from `ide_report`'s names (the same list decision 212 made complete), converting byte columns to UTF-16. Files that aren't open are checked from disk once and kept until they change. `extension.js` is a hand-written LSP client (no npm packages): it starts the server, sends text, turns answers into VS Code objects, and restarts the server if it stops (up to 5 times in 3 minutes) | Keep running `messer ide` per file from the extension (decision 212); use the `vscode-languageclient` package; a server in C | One server gives every editor (Neovim, Helix, Emacs, Sublime) what VS Code has, and keeping it in one process means no compiler start per keystroke or per file in a rename. The compiler has no module-level state, so checking repeatedly in one process is safe. Writing it in Messer keeps the compiler one program; the client stays dependency-free so the extension still packages without npm. Building it found `ide_report` looking lines up from the top of the file for each name: a line table made the compiler's own source report in 0.5 s instead of 8.4 s |
| 215 | What WASI lacks, the runner gives: other programs, raw keys, a window in the browser; setjmp from WebAssembly's exceptions | Two more imports beside `messer.net`: `messer.sys` (a thread starts a program itself with `spawnSync`, in the program's folder and environment; the main thread reads one key in raw mode and gives the terminal's size) and `messer.win` (the main thread serves a page on 127.0.0.1, opens the browser, sends each picture over a WebSocket and keeps the keys and mouse until the next poll). A function the program doesn't use is dropped with its import, so a program that uses none of them still runs in any WASI runtime. Threaded builds with the WASI SDK use wasi-libc's setjmp (`-mllvm -wasm-enable-sjlj`, `-lsetjmp`), so a request's panic jumps back as in native builds. On Windows the runner lists folders itself when Node's WASI can't, opens every drive, and gives TLS Node's and Windows' certificate authorities. `os.name()` is the system the runner is on | Leave these out of WebAssembly (as before); a window as a terminal picture; a native helper process for the window | A WebAssembly program should do what the same program built for the system does: the runner is already a host for sockets, and the same request-and-wait channel carries processes, keys and pictures. A browser page is the one window every system with Node.js can show without native code. Programs started are the host's, so `os.name()` names the host: that is what a program asks it for |
| 216 | Several windows at once, and macOS | The window library's system side keeps up to 16 windows, each a slot with its own picture, keys and mouse; a program's `Window` holds its slot's number. Each system gives five functions (open, read every pending event, show, title, close), and the shared part does the rest: an event goes to the slot whose system window it names (Win32: the window's user data; X11: the event's window; AppKit: the event's NSWindow). A key pressed on a window becomes its hit at that window's next `is_open()`, so a program that polls two windows loses none. X11 keeps one display connection while any window is open. macOS is AppKit called through `objc_msgSend` from plain C, with the libraries loaded by `dlopen` as X11's are, so building needs no SDK headers or link flags; the picture is a layer's contents, scaled without smoothing. With `--wasm` the runner serves each window's page at `/n/` from one server | One window at a time (as before); an Objective-C file for macOS; a server per window for WebAssembly | Tools and games often want a second window (a map, a palette, a debug view), and per-window state costs nothing for one. Plain C keeps macOS on the same build path as the other systems: no `-framework` flags and no Objective-C compiler. Numbering pages by how many windows the program opened keeps a page left from a closed window away from a newer one |
| 199 | `messer fmt` fixes found by the port; raw standard streams | Porting `fmt` turned up two bugs in it: a comment line under a line that opens a block was indented one way the first time and another the second (now it takes the deeper of the two indents, so formatting twice changes nothing), and a file starting with a byte order mark and a string read past its end (the first line's columns now start after the mark). The compiler written in Messer gets `msr_io_read_stdin` and `msr_io_write_raw` (stdout without `\r` added on Windows) for `fmt --stdin` / `--stdout`. | 2026-12-03 |
| 198 | `--native` gives the same assembly on every system | The register allocator sorts a function's locals by weight; equal weights came out in whatever order the C library's `qsort` left them, which differs between C libraries. Ties are now broken by the order the locals were found in, so the assembly is the same everywhere and the compiler written in Messer matches it with any correct sort. The Messer driver also needs to know the processor (`--native` makes x86-64 code only): `msr_os_arch` in the runtime says `x86_64`, `arm64` or `other`. | 2026-12-03 |
| 197 | The self-hosted driver runs programs through runtime functions | `msr_os_run_to` (a program with its output and errors in files), `msr_os_setenv`, `msr_os_temp_path` and `msr_os_make_exe`, ports of `process.c`; a crash on Linux exits 128 + the signal there, as in the C driver | Running gcc through `os.run` and a shell redirection; new public `os` functions | `messerc test` must report exactly what `messer test` reports, crash exit codes included, and no shell may read the paths. They stay internal until the standard library wants them |
| 196 | The self-hosted C backend reads the runtime from `runtime/` | `messerc emit-c` reads `runtime/messer_rt.h` from next to the standard library (found the way the loader finds `lib/`) and writes it into the program, as `messer` writes its embedded copy; `messer emit-c` prints the generated C, runtime included, so the two backends are compared on whole programs | Embedding the header in `messerc` as a generated Messer constant; comparing only the program part | One file on disk is one runtime: an embedded copy could go stale between builds, and a 300 KB string constant would slow every build of the compiler. Comparing the whole output also checks the header lines (`MSR_THREADS`, `MSR_NET`...) |
| 195 | The self-hosted compiler calls C for what C computes | `msr_c_strtod`, `msr_c_fmt_g` (`%.*g`), `msr_os_abs` and `msr_os_exe` in the runtime; the parser reads floats and the dump prints them through them | Reimplementing float parsing and `%g` in Messer | The output must match the C compiler byte for byte, and correctly rounded decimal conversion is easy to get almost right. They are general enough for the C backend's float literals later |
| 194 | Self-hosting as a port checked against the C compiler | `compiler/*.msr` mirrors the C compiler stage by stage (lexer, parser, checker, ownership, C backend, driver); each stage's output must equal the C stage's on every `.msr` file in the repository; the tree is kept in flat lists with index links; positions are byte offsets | A fresh redesign around an intermediate representation; porting only the front end and calling the C backends through `extern` | A port has an oracle at every step, so months of work never go unchecked. Value semantics make pointer-linked trees awkward to rewrite in place, and flat lists make rewrites single writes. A redesign can follow once the port builds itself |
| 192 | `messer fmt` normalizes spacing only, and proves it changed nothing else | The formatter keeps every token on its line and rewrites the whitespace between them (indentation from the lexer's blocks; continuation lines keep their offset from the statement's start; spacing from the two tokens and the bracket around them). Strings, interpolations and comments are copied byte for byte. Before writing, the result is lexed again and must give the same token sequence, blocks included | Re-printing from the syntax tree, which can also wrap long lines (comments have to be re-attached, and every construct needs printing code that must never drop anything); leaving trailing-comment alignment to the formatter | A spacing-only formatter can't break code it doesn't understand, and the token check turns any bug into "left as it is" rather than a changed program. Keeping line breaks respects how people group long calls; wrapping can come later on top of the same safety check |
| 191 | Packages are git repositories, fetched into the project and pinned by commit; dotted imports are folders | `messer.toml` lists dependencies as `name = { git = url, tag/branch/rev }`; they and their own dependencies are cloned into `.messer/packages/<name>/` (one copy per name: the first found wins, two sources under one name is an error) and `messer.lock` records each commit and what it was resolved from, so a changed tag or branch resolves again and nothing else moves until `messer update`. `import a.b` is `a/b.msr`, looked for next to the importer, at the importer's project root (nearest `messer.toml` above it), in the packages (`a` = the package) and in the standard library. Modules are told apart by absolute path, and their C prefix is made unique | A central registry (needs hosting, accounts, name policy: later, when there are packages to list); semantic version ranges with a solver (git tags already name versions; pinning commits is what makes builds repeat); a global package cache shared by projects (harder to reason about and to delete); Python-style nested module objects for `a.b` | Git is what people already publish code with, and pinning commits gives reproducible builds with no infrastructure. Keeping packages inside the project makes a project self-contained and its packages easy to inspect. Binding `import a.b` to `b` keeps `module.name` access unchanged in the checker and both backends |
| 190 | Test functions run one per process; `assert a == b` shows its sides | A file with top-level `fn test_*()` functions is compiled once with a `main` that runs the test named by `argv[1]` (both backends; `msr_test_is`); the runner starts the executable once per test and reports each. `assert left op right` without a message is rewritten by the parser into a block that keeps a side that calls something in a temporary (evaluated once, as before), asserts the comparison of the temporaries and builds the message (the condition's source text and each non-literal side's value) only on failure | Running every test in one process with panics recovered (a crash, stack overflow or corrupted state would take the rest with it; the panic guard is per thread and leaks what it unwinds); a test module with its own syntax or decorators; showing the values through a runtime helper per type in both backends | A process per test costs a few milliseconds and makes every failure independent, including crashes. Doing the assert message as source rewriting reuses interpolation, which already prints every printable type the same way in both backends |
| 189 | Stack traces from frames the program keeps itself | Unless built with `--release`, each Messer function (and lambda, and inlined call in the native backend) keeps `{caller's frame, &{name, file}, line}` in its own stack memory, linked into the thread's error block as it starts and unlinked as it returns (a `cleanup` attribute in C, the one exit in native code); each statement stores its line. A panic or crash walks the chain. The main stack is 64 MB on every system | Unwinding the machine stack at the panic (`_Unwind_Backtrace`, `CaptureStackBackTrace`) and mapping addresses to lines through debug information (DWARF on Linux, PDB-less on MinGW, separate dSYM files on macOS); keeping traces in `--release` too; a thread-local variable for the innermost frame | Debug-info traces cost nothing at run time but need a line table read at panic time in three formats, and macOS doesn't keep it in the executable. Our own frames cost a few stores per call (a recursive fib about 25% at `-O1`), are the same in both backends, also fix the file named for a panic inside a module (it named the main file), and are off where speed is the point. This compiler's thread-locals on Windows are a function call per access, so the frame lives in the error block that already has a two-instruction path. The 24 bytes per call made 100,000-deep recursion overflow 8 MB, hence the larger stack |
| 188 | Hardening after a whole-project review: panics end one connection, strict HTTP, deferred TLS handshakes, one rule for broken UTF-8, iterative frees, a build cache | A thread that serves a connection can arm a guard (`msr_net_panic_guard`); a panic then answers 500 (or just closes a WebSocket), and `__builtin_longjmp`s back to the start of the thread, which ends; what it held leaks, and the leak check is off after one. HTTP parsing refuses anything two readers could take differently (TE with CL, non-`chunked` encodings, bad header names, folded lines, chunk-size junk) and gives all headers one deadline (`Conn.deadline`). A TLS server sets each connection up at accept and runs the handshake on its first read or write, on its own thread; server settings are counted so connections outlive the listener. `random` state and its seeded flag are per thread; secure numbers come from the system (`rand_s`, `arc4random_buf`, `/dev/urandom`). A character is a non-continuation byte (or a continuation byte after three or none) and up to three continuation bytes after it: valid UTF-8 is unchanged and every byte of broken text belongs to exactly one character, so `len`, `for`, `[i]` and `ord` agree. A box released while another of its type is being released is queued and freed by the outer loop. Executables are cached under a hash of the generated code, the options, the toolchain and the compiler | A process per connection or a forked worker (heavy, not portable); recovering panics everywhere (panics are bugs: only servers, where one bad request shouldn't stop everyone); rejecting broken UTF-8 at the boundary (txt deliberately holds bytes: network data, files); a dependency-tracking cache keyed on the sources | Each fix keeps its cost where the risk is: the guard is a setjmp per thread, parsing rules are a few comparisons, the per-thread random is a TLS variable. Hashing the generated code makes the cache right without tracking imports or the runtime: anything that changes the executable changes the code or the toolchain |
| 187 | Servers: a thread per connection reaped with `t.done()`; sockets kept by a counted runtime keeper; WebSockets upgraded inside an `http` handler | The accept loop spawns a task per connection and keeps the tasks in a list, dropping the finished ones (`t.done()`, which never waits) so it never waits on one connection before the next; `max_clients` caps them. A connection waits for its next request a second at a time and stops when the listener is closed, so a stopping server doesn't wait out idle clients. `net`'s structs hold, next to their handle, a `channel[int]` the runtime makes (`msr_net_keeper`) whose drop closes the handle: copies share it, the last release closes the socket, and an earlier `close()` makes that a no-op through the handle's generation. `Request.conn` carries the connection; `websocket.upgrade(req, on_socket)` writes the 101 over it, runs `on_socket` on the connection's thread and returns a 101 response, which tells the server the connection was taken over. Lambdas can fail (`fn(x) => try f(x)`, or any lambda where an `R!` function is wanted), which `websocket.serve` needs to hand `upgrade` to `http.serve_on` | A pool of threads each accepting (decision 186's first version: caps threads, but a long WebSocket holds a whole worker); destructors on structs (a struct is a value, copied freely, so a destructor would run once per copy); a new counted type for sockets in both backends; a function-valued `upgrade` field on `Response` | `done()` was the one missing piece for a thread per connection: the rest is ordinary tasks and lists. Reusing the channel's counted handle and drop hook gave self-closing sockets without a new type in the checker or either backend (one extern is allowed to return it). Running the WebSocket inside the handler keeps one server, one thread model and one set of limits for pages and sockets |
| 186 | Networking in Messer, TLS through a vendored mbedTLS hooked in at link time | `net` (TCP, UDP, lookup) is a small C layer in the runtime (`MSR_NET`, only in programs that call it); sockets are table handles with generations; Windows loads `ws2_32.dll` on first use. URL, HTTP and WebSocket parsing are Messer (`url`, `http`, `websocket`). TLS is Mbed TLS 3.6 LTS in `runtime/vendor/mbedtls`, built once with Messer's glue (`messer_tls.c`) into a library the driver links into network programs; the glue fills a table of functions (`msr_tls_hook`) from a constructor, so the runtime never names mbedTLS. Roots: the Windows store, the Linux CA bundle, `/etc/ssl/cert.pem`, or `SSL_CERT_FILE` / `ca_file` | Each system's TLS (three code paths; OpenSSL missing or different on Linux); OpenSSL everywhere (several MB, shipped on Windows); parsing HTTP in C; mbedTLS 4.x (its crypto moved to a separate project with a heavier build); `curl` | One TLS on every system with the same messages; programs without the network neither link it nor compile it. The C surface only moves bytes, so hostile input meets Messer's checked code. Certificate checks are on unless `verify=false`, which `messer audit` flags |
| 185 | `--native` on Linux and Intel Macs: the same code, with the runtime taking the Windows x64 convention | The generated code is unchanged: Windows x64 calls everywhere. The runtime's exported functions are `__attribute__((ms_abi))` (`MSRN` in `native_rt.c`), so gcc/clang bridge to the System V convention inside them; a C function a program calls (`extern fn`) gets a one-line `ms_abi` wrapper in C, written into the assembly as `;@c` lines that the driver compiles; `pow` goes through the runtime. Per system: NASM `-f elf64` / `-f macho64 --gprefix _`; `main` moves argc/argv from rdi/rsi; tables of addresses go to `.data.rel.ro` (Linux, made read-only after loading) or `.data` (macOS); a thread finds its error slot in two loads, as on Windows: fs:0 plus the offset of a thread-local variable (Linux) or a pthread key at gs:[8 * key] (macOS); a spawned thread starts through a System V trampoline. On ARM `--native` says it makes x86-64 code | A second code generator for System V (every call, argument and register rule twice: 420 KB of generator); compiling the runtime with `-mabi=ms` (its calls into the C library would then be wrong) | One generator keeps both backends' output identical on every system; Windows output is byte for byte what it was. A runtime call costs a few more instructions on Linux and macOS (the C side saves rsi, rdi and xmm6-15 when it calls the C library), which only the runtime's short functions notice |
| 184 | `...` is a placeholder like `pass`; `-> none` and `txt x = ...` get hints | The lexer turns `...` into the `pass` token, so it works everywhere `pass` does (bodies, empty structs and interfaces, `match` cases). A function with a return type whose whole body is `...` becomes `assert false, "f isn't written yet (its body is ...)"` (a stub, like Rust's `todo!()`); `assert false` ends a path for the return check, and the constant evaluator runs `assert`. `-> none` / `-> None` / `-> void` and a type before the name (`txt x = ...`, `list[int] xs = []`) are parse errors that show the Messer spelling | `...` as a value (Python's `Ellipsis`: no use without it); accepting `-> none` as "returns nothing" (two spellings for one thing, and `none` is a value of optionals); accepting `txt x = ...` (a second declaration form) | `...` is how Python people write "to do"; the two errors were the first things a new user tripped on, with messages that didn't say what to write |
| 183 | Ship a C toolchain inside the Windows download; build from source on Linux/macOS | `toolchain\` (gcc, binutils, mingw-w64, NASM from MSYS2, no C++/docs/LTO compiler) next to `bin\`, used before PATH; `install.ps1` / `install.sh` one-liners; `make install PREFIX=`; on POSIX the compiler calls `cc` and finds `lib/` through `/proc/self/exe` | Asking users to install MSYS2 (the step most people stop at); a self-written linker (years of work); Zig as the C compiler (one more language's toolchain to track) | "Install and use it" has to mean one command. On Linux and macOS a C compiler is already there or one package away, so building from source is the simple path |
| 182 | Security: hardened executables, a shell-free `os.run_args`, `messer audit` | Every build gets stack canaries, fortify, ASLR and NX; tools and programs named without a folder are found on PATH only; `audit` reports what the language can't rule out (shells with data, `unsafe`, `extern`, secrets) and exits 1 for CI; fuzzers and a UB-sanitized test run guard the compiler | Leaving hardening to users' C flags (nobody sets them); removing `os.run` (shell commands are sometimes what you want: kept, with `audit` flagging data in them) | The language already rules out memory and overflow bugs; these close the rest of the usual ways in, and make the remaining risks visible instead of silent |
| 181 | Structs to and from JSON through checker built-ins | `json.encode`/`decode[T]` are Messer code; four built-ins only the standard library may call turn a type into ordinary code (helpers per kind, an object literal or a constructor call per struct, `if`s for defaulted fields) that is then checked normally | Runtime reflection (descriptors exist only in the native backend; decoding would need a generic constructor in both); a general macro or reflection feature (a large design question); asking users to write `to_json`/`from_json` by hand | Python can't do this with its built-ins; here a struct needs no annotations, and since the result is plain checked code, both backends, ownership and speed come for free |
| 180 | Functions with type parameters `fn f[T](...)` | Written `f[int](...)` at the call; each set of types gets a checked copy (`fbind` resolves `T`); every parameter needs a type | Inferring `T` from the expected type (`p: Player = decode(j)`: hidden and fragile); only untyped generics (they can't name a type that isn't in the arguments) | Needed to say what to decode into; the same form as generic structs (`Heap[int]`) |
| 179 | `regex` on a linear-time engine | A Pike VM (Thompson NFA with captures) in the runtime, patterns compiled once and cached per thread; leftmost-first results like Python's; ASCII class bitmaps and a first-byte skip for speed; size limits on patterns and counts | A backtracking engine like Python's `re` (faster on easy patterns, but a crafted pattern or input makes it run for hours: ReDoS); writing it in Messer (slower) | Safety is the point: a program that searches user input can't be frozen by it. Backreferences and lookaround, the features that need backtracking, are left out |
| 178 | The logo: the Hebrew mem with a code prompt, teal and amber | `assets/logo`: an SVG master, a thick-stroke version for 16–32 px, PNGs and an `.ico` rendered from the same shapes; used for `messer.exe`, the VS Code extension and `.msr` file icons | An envelope M (Gmail's mark is one), a paper plane (Telegram), a speech bubble with `>_` (a stock pattern), a bare mem (generic) | The name means *message*; the mem is its first letter and also reads as an M, and the prompt says it's a programming language. No widely known mark uses a mem |
| 177 | Editor support comes from the compiler (`messer ide`) | After checking, one walk of the syntax tree prints each name's position, kind, type, signature, definition and docs as JSON; `--stdin` takes the editor's unsaved text. The VS Code extension is plain JavaScript over it (hover, diagnostics, definition, highlights, outline, semantic tokens), packaged by a script without npm | A separate language server reimplementing name resolution and types (two copies of the rules, drifting apart); the Language Server Protocol now (more machinery than one editor needs; the JSON can feed an LSP wrapper later) | The checker already knows everything an editor shows; asking it keeps hover types exactly what the compiler infers, including narrowed optionals and generic instances |
| 176 | `json`, `collections`, `datetime`, `csv` written in Messer | `json`: one `Json` struct (kind + fields) whose `get`/`at` return null for anything missing, so lookups chain without optionals; `collections.Deque` is two lists (front reversed); `datetime` keeps a clock reading plus its UTC offset and does the calendar with exact day counts; `csv` is one pass over the characters | An enum for JSON values (no methods, so every lookup would be a `match`); C implementations (more surface in two backends; Messer-written parsers run at tens of MB/s, enough for files people read) | The library doubles as a test of the language: each module found something (empty-list typing, narrowing through methods, raw strings) that was fixed in the compiler instead of worked around |
| 175 | Raw strings `r"..."` and `r"""..."""` | No escapes and no interpolation; a raw string can't contain its own closing quote (use the triple form). The lexer only looks for `r"` at the start of a word, so a variable named `r` is unaffected | Only `{{` and `\"` (JSON in the source became unreadable: the first `json` test had 60 escapes on one line); a different prefix | Python's spelling, which users already know |
| 174 | Convenience modules `log`, `os`, `path`; C only where the OS is needed | `log.info(...)` takes its level from `LOG_LEVEL`, a `Logger` struct carries its own; `os` wraps a few POSIX/Windows calls (`msr_os_*`, failures through `msr_native_fail` as in `fs`) and does the rest (`make_dirs`, `walk`, `remove_tree`) in Messer; `path` is pure text work | Module-level variables for the log level (modules have no state, by design: threads and tests never see hidden settings); one big `os` with path functions inside (Python's `os.path` split reads better as two short modules) | Everything a script needs to log, find files and run tools, with the C surface kept to single calls each backend wraps in one line |
| 173 | `ord` and `chr` are built-in functions | Python's names and meaning: code points, any Unicode character; `ord` panics unless given exactly one character, `chr` outside 0..0x10FFFF or on a surrogate. ASCII `chr` returns a view of a static table | Methods (`ch.code()`); putting them in the `text` module (they're used in the same places `len` is, and Python programmers reach for them unimported); bytes instead of code points (wrong for Hebrew, the language's namesake) | Caesar ciphers, letter counts and hashes had no way to turn a character into a number short of searching an alphabet string |
| 172 | Wrapping operators `+%` `-%` `*%` | Integers only; two's complement in the operator's type, in every build. The plain operators keep their overflow check | `unsafe:` blocks only (already wrap, but also drop bounds checks and allow raw pointers: too much for a hash); `wrapping_mul(a, b)` functions (wordy in the formulas they're for); making `u64` wrap (the type would mean two things) | A tester wrote an LCG and an FNV hash and hit overflow panics. Zig's spelling: one extra character says "I mean modular" exactly where it's meant, and the rest of the program keeps its checks |
| 171 | Text results are written as two whole words | The runtime stores a `txt` result through `put_t` (pointer, then `len`+`back` as one 8-byte store), and the inlined `text` view does the same | Leaving `*out = v` to the C compiler (it writes `len` and `back` as two 4-byte stores, and native code then reads them back as one word: a store-forwarding stall on every text result, 30% of `text.split`'s time) | Native code copies text as two words everywhere; matching the store to the load is one helper in the runtime instead of a change to every copy |
| 170 | Interface methods may take `var` parameters; number parsing in place | `interface System: fn run(var w: World)`: implementations must match the `var` too; both backends already passed `var` arguments through vtables, only the checker refused. `text.parse_int`/`parse_float` read `[spaces][+-]digits[.digits][spaces]` (floats up to 15 significant digits: one exact division) without copying, falling back to `strtoll`/`strtod` otherwise | Keeping the ban (forces `w = s.run(w)`, a full copy of the world per call, found by a tester) | Systems over shared state are the common interface pattern; the parse shortcut gives the same bits (checked against strtod on 4 M strings) |
| 169 | Generic structs: monomorphized per use, in the checker | `struct Heap[T]:` is a pattern; `Heap[int]` makes an instance (a copied declaration with `T` bound) that goes through the checker passes like any struct and replaces the pattern in the program, so neither backend changed beyond a numbered C name. Constructors name the types (`Heap[int]()`), take them from the expected type (`var h: Heap[int] = Heap()`), or infer them from simple arguments (`Box(5)`) | Erased generics with boxing (slower, a runtime representation of every T); generic functions only (the testers wanted a heap/stack type, and wrote free functions over lists instead) | The same model as generic functions (a copy per type combination), so instances are as fast as hand-written structs, print with their own name, and every later pass (ownership, regions, native layouts) works unchanged |
| 168 | The lost-change warning covers any struct copy and a last change nobody reads | A var copied from a part or a whole variable (any struct or counted value) and re-pointed by `x = <part>` is tracked; a change after the variable's last read warns, naming what it copied then. The Python trie walk (`node = node.children[ch]` ... `node.is_word = true`) is the case the testers hit: it builds nothing | Turning `x = place` into a reference (the aliasing value semantics avoid); an error (the code is legal, only useless) | The pitfall is real and silent; the warning text says what to do. No new warnings across the 250 programs in the repo and the testers' folders except the real cases |
| 167 | More Python spellings, as rewrites: element swaps, tuple order, `"-" * n`, `max(xs)`, format letters, hints | `h[p], h[i] = h[i], h[p]` (a tuple first, then each place); `(a, b) < (c, d)` element by element and `pairs.sort()` as stable keyed sorts from the last element; `"-" * 10` = `"-".repeat(10)`; `max(xs)`/`min(xs)` of a list; `{x:.2f}`/`{n:5d}` accepted; `"{"` and `"{}"` are text; hints for `class`, `def`, `f"..."`, `xs[1:3]`, `is None`, `try:`, `extend`, keywords as names | Native tuple comparison and sorting in both backends (two new code paths each); refusing them (each was a tester's first try) | Every one is written in terms of features both backends already have, so they cost nothing at run time and carry no backend risk |
| 166 | Second-round fixes: dict-element methods, row reads, accessors, take with any default | C: a changing method on `d[k]` gets the element's address (`is_mut_place`), not a copy. Native: `t[i][j]` reads the row in place (its counted copy made every `t[i][j] = ...` copy the row). Native: one-line getters/setters become the access they wrap (`hoist.c`), struct defaults with comprehensions and `+=` with calling indexes compile. `d.get(k) ?? <any default>` takes and puts back | Leaving accessors to the native inliner (it doesn't inline methods on other receivers, one site per callee) | All found by the second round of outside testers; the dict-element bug gave wrong output on the default backend |
| 165 | Native text basics inline for ASCII; repeat by doubling | `len(s)` and `s[i]` read the buffer's cached ASCII flag (at +16) and, when it is 1, use byte positions inline (`s[i]`: a one-byte view into the same buffer, +1); comparisons with a one-character literal (`ch >= "0"`) compare the first byte inline in `msr_txt_cmp`'s order; everything else (literals, non-ASCII, negative or bad indexes) calls the runtime. `repeat` fills by `memset` (one character) or doubling copies (log n), in the shared runtime | Inlining full UTF-8 handling (rare, long code); keeping the calls (each was 5-10% of text-heavy programs) | Text scanning code (tokenizers, parsers) calls these per character. The C backend gets them inlined by gcc; now native does the common case itself |
| 164 | Trees: move values out of unwrapped optionals, out of boxes, and into `x = f(x)` | Inside `if node:`, node's last use may be through the unwrapped name: `var n = node` then moves the value out of the optional, which makes `node` a kept parameter. `x = f(..., x, ...)` moves x into the call (it is replaced right after), unless `try`/`except` could leave early. `n.left = insert(n.left, k)` moves the child out of its box (freed if unshared; a shared box gives up a reference and the value gets its own), since the slot is replaced as soon as the call returns. Natively the move and the box copy are inline (no `memcpy` calls into the C library) | Copying and counting as before (each level of a tree update added a reference to both children and dropped it again; with a moved root it even cascaded into copy-on-write of the whole path); a general borrow checker (not Messer's model) | The testers' binary search tree, the common tree shape: native 328 -> 219 ms (469 at the start of the speed round), C backend 172 -> 156 ms. All three are the ownership pass knowing a value's last use, which is what Messer does everywhere else |
| 163 | Native counts of boxes and closures inline; boxed fields read and freed with the type's own code | A boxed field read copies the box's words and retains them through the type's stub instead of calling `msrn_rbox_get`; a box's or closure's count (its first word, -1 for static closures) changes inline, in generated code and in the `SR`/`SX` stubs; the last reference to a boxed field's box releases its value with the type's `SX` stub and frees the box (`msrn_rbox_free`) | Keeping the generic runtime calls (descriptor walks per count change: 60% of the testers' tree program); borrowing boxed fields in place (bigger change to every consumer of a field read) | A tree of `Node?` fields churns boxes; every count change was a call plus a descriptor walk. Inline it costs what a list's count does. The testers' BST went 469 -> 328 ms natively (C 172); the rest is the copy-out/put-back of `n.left = insert(n.left, k)`, a candidate for moving the value out |
| 162 | Native loop clean-up as an AST pass: unroll tiny constant loops, hoist invariant values, share repeated ones | `hoist.c` runs before native code generation: `for d in -1..2:` bodies of plain assignments are copied per value; costly values (`*`, `/`, `//`, `%`, `**`, element reads, `len`) that a loop doesn't change move before it; ones written twice in a body are computed once. A value only moves from where it is evaluated on every round, after statements that call nothing and don't jump, and only out of loops known to run, so no panic or output moves | An optimizer on an IR (the native backend has none; a large project); doing it in the C backend too (gcc already does, and it would perturb the C fast paths); hoisting anything that might panic from conditional places (adds panics) | The testers' grid code (`(r + dr) % h` in 3x3 loops) was 7x slower than gcc natively. Pure AST rewrites reuse every existing path: `p6_loops` 161 -> 56 ms, `p6_nb2` 318 -> 199 ms (C 23 / 113); the standard benchmarks' code is unchanged or identical |
| 161 | Numbers to text with integer arithmetic instead of `snprintf` | Integers two digits at a time from a table; floats by the same rule as before (the first of 15/16/17 significant digits that reads back), but with each try's digits and the read-back check computed exactly in 128-bit integers from the float's bits, for `1e-5 <= |v| < 1e15`; `{x:.N}` by the same exact rounding. Outside that range, `f32` and exact ties: `snprintf` as before | Ryu/Schubfach (shortest digits, large tables and more code; would change some outputs: Messer prints the 15-digit-first form); keeping `snprintf` + `strtod` (up to 3 + 3 C library calls per float) | Same text, bit for bit (checked on 10 M values against the old code), 7-13x faster: 2 M ints 246 -> 33 ms, short floats 680 -> 104 ms, 17-digit floats 2,138 -> 164 ms, `{x:.2}` 430 -> 32 ms |
| 160 | Optionals narrow after an early exit, on fields and in `while`, until the first possible change | `if p == none: return` narrows `p` for the rest of the block; `if self.f != none:` / `if p.f != none:` narrow the field; `while cur != none:` / `while cur:` narrow `cur` in the body. The checker rewrites each into a hidden variable (`__nN = place`, which own.c usually borrows in place) narrowed by the existing `if`, and renames reads of the place up to the first statement that could change what holds it (an assignment into it, a method called on it, a possibly-`var` argument, a method of self when it lives in self, a `defer`); in `cur = cur.next` the right side still sees the value. `p?.x`, `p ?? d`, `p == none` keep meaning the optional | Flow typing over the whole function (needs a real data-flow pass and invalidation rules for every write); requiring `if p:` blocks (the testers' first complaint: guard clauses are how people write); narrowing that forbids later writes (the linked-list walk `cur = cur.next` is the main use) | It covers the shapes people write (guard clauses, field checks, list walks) as a source rewrite, so neither backend changed. Stopping at the first possible change keeps it sound without alias analysis: after that point the name means the optional again, exactly what the program says |
| 159 | Python spellings that cost nothing: `range()`, `[x] * n`, `d.get(k, default)`, `for (a, b) in`, `assert cond`, hint notes | `range(n)`/`range(a, b)`/`range(a, b, step)` become `0..n`/`a..b`/`(a..b).step(step)` when nothing else is named `range`; `[x] * n` becomes `[x for _ in 0..n]` (a fill), allowed only when `x` has no calls other than constructors; `d.get(k, d0)` becomes `d.get(k) ?? d0`; parentheses around loop variables; `assert` without parentheses; `x if c else none` is an `x?`. Errors for `s.split`, `args()`, `int(s)`, `s.strip()`, `open()`... add a note with Messer's spelling (`text.split(s, sep)`, `sys.args()`, `text.parse_int(s)`) | Leaving them out (Messer has `..`, `??` and `text.split`; but every newcomer types the Python form first); `int(s)` that parses (hides a failure that should be handled: `T!`); `[f()] * n` evaluating once and copying (with value semantics that only matches Python when `f` has no effects, so it's refused with the comprehension as the fix) | All are rewrites to forms that already exist and are fast, so they add no runtime or backend cost; where the Python form would mislead (parsing text, repeating a call), the error says what to write |
| 158 | Sorting by key: `sort(key=f, reverse=b)`, `sorted(xs, ...)`, stable | The checker computes the keys once as `xs.map(f)` and passes them to the sort; both backends call one runtime routine (`msr_sort_keyed`): a stable merge sort of positions by key (numbers of any size, bool, txt), then the elements are moved into place as bytes, so no reference counts change. `reverse=true` (written out) sorts largest first and stays stable. `sorted(xs)` is `var __s = xs; __s.sort(...)`, so it copies only if `xs` is used again | A comparison function (`cmp=`; slower and easy to get wrong); calling the key inside the comparisons (n log n calls instead of n); qsort (not stable: equal keys would shuffle) | Python's `key=` is what people know and the fastest shape: keys are computed once and compared as plain numbers or text. Moving elements as bytes keeps the sort free of reference counting |
| 157 | `match` as a value | `x = match c:` / `return match c:` with one value per case (`Circle(r): 3.14 * r * r`); a case may `raise` instead. The match ends the statement's line. The checker makes a hidden variable each case assigns; the backends run the match and use the variable, like `f() except: v`. The type is the expected type, else the first case's (ints mixed with floats give floats); every value must be covered, as for any match | A separate expression syntax (`when`, `switch`); allowing block bodies with a last-expression value (unclear which line is the value); allowing it inside brackets (the lexer drops line breaks there) | The statement form already did the work; the value form only removes the "declare a variable, assign it in every case" boilerplate the testers wrote |
| 156 | Warn when a changed copy is never used | `var n = tree.nodes[i]` followed by `n.seen = true` and no later read of `n` gets a warning (the program still compiles) naming the place and how to write it back (`tree.nodes[i] = n`). Only copies of a part of another variable (field, element, a field of self) of a managed type, changed in place, with no read after the first change (a change in a loop counts from the loop's start). This is Messer's first warning: `diag_warning`, printed even when compiling succeeds; tests use `# expect-warning:` | Reference semantics for `var x = place` (aliasing, the bugs value semantics exist to prevent); an error (blocks experiments and half-written code); no check (the testers hit this exact mistake and got no hint) | Value semantics are the right default, but the one place they surprise people coming from Python is a changed copy that silently goes nowhere. The check is narrow (no false alarms in the 236 programs in the repo and the testers' folders) and the note shows the fix |
| 155 | Dict loops: in place when the change leaves the loop; the loop's reference ends with it; dicts remember their first live entry | `for k in d: d.remove(k); break` (cache eviction) needs no snapshot: own.c marks a loop `borrow_iter` when every change of what it loops over is followed only by leaving the loop, with no read of the element or the body's managed variables in between (`leaves_after_change`). Writes to a different field (`self.evicted` vs `self.data`) don't count, and self in a changing method qualifies. Natively the snapshot is released when the loop ends, not at the end of the enclosing block. Both backends' dicts keep `first` (no live entry before it), so `for k in d` doesn't rescan removed entries at the front | Python's rule (changing a dict while iterating is an error); always snapshotting (one full copy per eviction: 3.6 s C / 14 s native for 1 M evictions); an ordered linked list in every dict (more memory and slower lookups for everyone) | Eviction 1 M times: 3.6 s -> 0.32 s (C), 14 s -> 0.48 s (native); an LRU cache class: 0.6 -> 0.42 s (C), 9.0 -> 0.56 s (native). Iteration still sees the dict as it was whenever it goes on after a change, so semantics don't change |
| 154 | Recursive types: a field that closes a cycle is boxed automatically | A field whose type contains the type being laid out, when the cycle can end there (`T?`, or through an enum's variant), holds a counted pointer to a heap box of its value instead of the value; NULL is none. Boxes are never written through: a read copies the value out, a store makes a new box, and boxes compare and print by value. Writing in place through one (`var` argument, `var` match name, compound assignment) is an error; replacing the whole field is fine | Requiring `list[T]` for recursion (the old rule: a burden and unnatural for trees); refusing `T?` (the stopgap of 2795837); copy-on-write boxes that allow in-place changes (more code in both backends for a rare need); boxing every struct field of struct type (costs every program) | First-time-user testing: trees with `left: Node?` crashed the C compiler or miscompiled natively, and the workaround was a hand-written index arena, exactly the bookkeeping Messer promises to remove. Only cycle-closing fields pay; the benchmarks' generated code is unchanged |
| 153 | A loop loses its per-iteration region when it hands a channel to a call | A call of the program's own code inside a loop whose arguments, receiver or `self` hold a channel spoils the loop's region (the callee can send loop memory away, and it outlives the iteration); a call that might reach one unseen (a function value, an interface method) spoils it only if the program makes a channel type anywhere, decided after checking | Spoiling on every call (loses most regions); following each callee's body (calls through function values and interfaces can't be followed); copying a value out of region memory when it's sent (needs a deep copy per kind in two runtimes) | First-time-user testing found `fn w(xs, out): out.send(xs)` called in a loop handing over freed memory in both backends (garbage in C, a crash in native). Only the loops that need it lose their region: the benchmarks, examples and all but one test keep every region |
| 152 | Native cheaper variable reads: get-then-test fused, lent places passed to inlined bodies, computed indexes in `r8` | `if x:` straight after `x = d.get(k)` rewrites the get's two flag stores to jump from each (the stores stay); an inlined call's text/list/enum argument that is a readable place goes by address straight into the parameter's home when the callee changes nothing and no argument calls anything; `xs[e]` with `e` computed goes into `r8` directly | A text peephole across labels (it can't see that the flag store and the test belong together); copying a found value straight from the dict slot on `return v` (a bigger change to how a borrowed optional is returned) | tiny's variable read paid a store, a load and a compare for the flag, two stack round trips for its arguments and one for `frames[len(frames) - 1]`'s index; 71 fewer lines in tiny, sort changes two lines, the other nine benchmarks are unchanged; tiny 16x ~766 → ~760 ms |
| 151 | Native optional tests: `if x:` is a compare and a jump | In `cond_jump`, `x == none` / `x != none` on an optional compare x's first word (its flag) with 0 and jump; a local is compared in place | Going through `struct_compare` (the old way: a 0 or 1 made in `rax`, then tested, six instructions); threading the flag just stored by `d.get(k)` into the jump (would need a peephole across labels) | tiny's inlined `lookup` tests an optional on every variable read; tiny 16x ~786 → ~776 ms |
| 150 | Native lean dict lookups: text keys looked up with nothing called | `msrn_dict_find` / `contains` / `at` / `at_mut` (unshared) take `nd_find_lean` for a text key on the fast hash: the hash inlined, long keys compared 8 bytes at a time instead of `memcmp`. Other key kinds, the strong hash and empty dicts go to separate functions, by a tail call where possible | One function for every key kind (the old way: the generic comparison and a `memcmp` call inlined in, so every call saved eight registers and made a frame); hand-written assembly for the probe (GCC still saves seven registers for it, but that's not worth a second implementation) | Variable lookups in tiny are text-key `get` calls, 17% of its time; tiny 16x ~798 → ~773 ms |
| 149 | Native results passed through: `return f(...)` writes into the caller's result | `return f(...)` / `return try f(...)` of the same counted kind passes the function's own `out` (the caller's empty temporary) as `f`'s, called or inlined, as `store_call_into` does for a new variable. Safe because only this function fills that temporary, and a call that fails leaves it empty | Calling into a temporary of our own, then copying it to `out` and emptying it (the old way: three loads and six stores per return) | tiny's `eval` ends most nodes with `return try binop/call/lookup`; tiny 16x ~836 → ~801 ms |
| 148 | Native scoped temporary zeroing: temporary slots zeroed by the branch or case that makes them | Each temporary slot is zeroed where the outermost scopes making it begin (decision 146's scopes, as decision 147 does for registers): the function's entry only when the body itself makes it. One zeroing is enough because every use leaves a slot empty again and scopes aren't in loops. At a scope's start the zeroing is a word at a time (`xmm5` may be in use there); at entry, 16 bytes at a time | Zeroing each temporary when it's made (more work: inside a loop it repeats); zeroing the union of every slot at entry (the old way, a fixed cost per call even for a case that makes none) | tiny's `eval` zeroed 13 words on every call, though each case makes only a few; tiny 16x ~859 → ~839 ms |
| 147 | Native scoped register saves: callee-saved registers saved by the branch or case that uses them | Each callee-saved register is saved by the outermost scopes it is used in (decision 146's scopes): the function's entry only when the body itself, a parameter or `self` uses it. An inlined function's locals count where each copy is inlined, since every copy sets them anew. A match case's bound names belong to the case, whose scope begins before they're bound. Every way out of a scope (its end, its return and failure path) puts them back | General shrink-wrapping over the control-flow graph (the native backend has no CFG); allocating registers per case (the allocator already shares registers across cases whose locals don't overlap: the saves were the cost) | `eval` saved nine registers on every call though each case uses two to five. Scopes are already the places a call enters at most once, so a save there costs at most what the entry's did. tiny 16x: ~859 → ~830 ms |
| 146 | Native scoped locals: counted locals emptied and released by their branch or case | A counted local (text, list, enum, struct) of its own whose every mention is inside one `if` branch or `match` case, not in a loop, an arena or an inlined body, is emptied when that block begins and released at its end. A `return` or failure from inside goes through that scope's way out, in the cold section: keep `rax`/`xmm0`, release its locals, jump on to the enclosing scope's, ending in the epilogue past its own keeping. Functions with `defer` keep the old single scope | Liveness-based release (release each local after its last use: needs every path's state); a per-local "was set" flag; splitting each case into a function of its own | A tree-walking `eval` matches on the node kind and each case has its own locals; with one scope, every call emptied all ten and checked all ten on the way out (about 70 instructions, half of them taken branches' tests), whichever case ran. Scopes come from the scan the register allocator already does, and code inside a scope is unchanged. tiny 16x: ~990 → ~870 ms |
| 145 | Native inliner widened: methods on self, failures, counted results, matches | Besides plain functions with number results, the inliner takes a method called on `self` from a method of the same struct (self stays the caller's), functions that can fail (`raise`, and `try` on calls inside, release the body's temporaries and jump to its end with the error set; the call site then checks as after a call), and functions returning text, lists or enums (the return gives the value to the call's own result, made before the arguments, set as the destination only after them since an argument may be inlined too). A match is allowed when it copies nothing: on a number, or on an enum parameter matched where it is. Returned numbers may make temporaries. Bodies up to 12 statements are inlined outside loops too; calls in a `raise`'s message never are | Copying the callee's tree per site; handling `except` and matches that copy their subject (both own something that a jump out of the body would have to release); inlining a raise's message (it runs only on failure but its temporaries widen the caller's frame) | tiny's name lookup (`lookup`, a method that can fail and returns an enum) was the hot call the first inliner couldn't take. Taking it gained ~2.5%; the wider rules on top (truthy, index, kind) measured within noise on tiny, so the total is ~1.5%: the cost left in `eval` is its own entry (seven saved registers and sixteen cleared slots per call), not calls |
| 144 | Native broadcasts in one instruction: `pshufd` | A float in a register spread across both lanes (a pair whose two sides are the same variable, or a vector operand that is a name) is `pshufd d, s, 0x44`, and the second of two new variables made as a pair is taken out with `pshufd d, x, 0xEE` | `movddup` (SSE3; the backend targets SSE2 only); keeping `movapd` + `unpcklpd`/`unpckhpd` | nbody's loop was bound by instructions issued, and these three pairs were the last copies gcc didn't also have. `pshufd` is SSE2, takes a separate source, and moves the same bits. It is an integer-domain shuffle, but on the i7-10700 the bypass cost less than the instruction saved: about 1% on nbody (~1,830 → ~1,815 ms), no other benchmark's code changed |
| 143 | Native floats worked on in place: dying variables lend their registers | The scan records the statement each live range ends with. A new float made by `x = v op y` (v on the left, or either side of `+` and `*`, y not reading v) may share v's register when v dies there, so the operation runs in place. While a plain statement is generated, a float variable in a register that it reads exactly once and that dies with it is worked on in its own register (the dying side of `+` and `*` goes left, which gives the same bits), and a field store or in-place update reads the result from there. Two new variables made together go straight into the first one's register. An inlined call's number arguments and `var` list go straight into its parameters, and a range with a constant end compares with it as an immediate | Hoisting body `i`'s fields out of the inner loop (again); SSE3's `movddup` for the two remaining broadcast copies; hoisting the update loop's broadcast of `dt` | Hand-edited variants, each the mean of four code offsets, put the rest of nbody's gap inside the inner loop after all. gcc's inner loop spliced into Messer's code ran at ~1,790 ms against ~1,880 for Messer's own, both with the per-step setup trimmed. The loop is bound by how many instructions it issues: gcc's is 40 against Messer's 46, and removing four copies made before a last use gave ~1,820. Hoisting the loads alone was ~2.5% slower again. `movddup` would need SSE3 (the backend targets SSE2), and the `dt` broadcast and per-step setup were worth under 1% together. nbody's inner loop went from 46 to 42 instructions. 32M steps: ~1,910 -> ~1,820 ms; 8M steps: 469 -> 453 (hand C ~1,750 / 438) |
| 142 | Native loop entries: inner starts from the outer element, ends compared in place, slow forms out of line | A versioned range loop starting at `x + c` or `x` (`c` a literal >= 0), where `x` is the index of an enclosing loop's fast form over the same list and the outer checks already hold (decision 141), takes its first element's address from the outer element's (`lea r, [outer + c*size]`, no load of the list) and skips the `start < 0` test, as does any loop starting at a literal >= 0 (whose address is then a constant offset). A range ending at an immutable local of the index's type compares with that local's register instead of a copy kept for the loop. An empty versioned loop jumps straight past both forms, and the ordinary form (the one that runs when a check fails) moves to the end of the function with a jump back, so the fast form falls through on its way out instead of jumping over it | Hoisting the outer element's unchanged fields (x, y, z, mass) into registers before the inner loop, as gcc does; evaluating `a*a + b*b + c*c` left to right; keeping the outer element's velocity in registers across the inner loop | Measured at four code offsets each (single builds swung up to 5% with where the code landed): the hoisting alone was 2% slower and left-to-right evaluation and register velocities within noise, so neither shipped. What did count was per-step overhead around the inner loop: splicing gcc's whole `advance` into Messer's binary ran at hand C's speed (gcc's own inner loop is nearly the same 46 instructions), so the gap was the ~220 instructions of loop entries, checks and jumps per step against gcc's ~130. Knowing there are 5 bodies doesn't help gcc here (a runtime count ran as fast). nbody 32M steps: ~2,050 -> ~1,910 ms (hand C ~1,750) |
| 141 | Native field pairs, and inner loops that reuse the outer loop's list checks | In a versioned loop, two statements in a row that set or change neighbouring float fields of one element the same way (`p.vx -= dx * m` then `p.vy -= dy * m`), or that make two float variables from a pair of neighbouring fields (`dx = a.x - b.x`, `dy = a.y - b.y`), are generated as one SSE2 statement: lane 0 is the first statement, lane 1 the second. Operands are pairs too: neighbouring fields (one `movupd`), two variables, one variable or constant in both lanes (constant pairs `VP<n>` beside `VC<n>`), negation, `sqrt`, `+ - * /`. The first variable's register keeps the second in its upper half until its block ends, so a later pair of the two reads it as it is. Not paired when the second statement reads the field the first one sets, and not when one of the pair's 16-byte loads overlaps a field the block stores on its own (or a pair stores at another offset): such a load can't take its value from the store and waits for it, which made particles (`vy -= ...` then `x`, `y` from `vx`, `vy`) 3.5x slower in a first version. Only blocks of plain assignments (no calls but `sqrt`, no control flow) pair. Separately, a range loop nested in the fast form of a loop over the same list with the same end (the same number or immutable variable) skips the list's null, length and sharing checks (the outer loop's still hold: the list isn't replaced, resized or shared in its body) | A general SLP vectorizer over any statements (pairing variables that are only used one at a time costs extra shuffles, which this avoids by making variables only from field loads); pairing three fields (x, y, z) with AVX (not baseline SSE2) | Each lane does exactly its own statement's operations in the same order (a constant or register operand on the left of `+` or `*` swaps sides, which is exact), so the bits are the same as one at a time. nbody 10x: ~595 -> ~515 ms (hand C 438): the inner loop went from 54 to 49 instructions and the outer loop no longer repeats 7 checks per body. While testing, the C backend's fill of `[S(...) for i in a..b]` was found to assume one array for a struct-of-arrays list (it failed to compile); fixed |
| 140 | Native inlining of small functions called in loops | A plain function (not a method, lambda, extern or generic; no `!` result; a number, bool or no result) called inside a loop, whose body is at most 40 statements of plain code (no defer, errors, lambdas, comprehensions, loop regions or stack areas; `for` over ranges only; locals that are numbers or borrowed; returned values that make no temporaries), has its body generated in place of the call. The arguments go through `pass_args` as for a call and are then moved into the callee's homes as its prologue would; the scan walks the body at the call, so its locals get registers in the caller; `return` computes into `rax` / `xmm0`, releases the temporaries made since the body began, and jumps to the end. One call site per callee per caller | Copying the callee's tree for each call site (a deep clone of every statement and expression kind); inlining everywhere (code size; the same homes would be shared by sites that can overlap) | Generating the callee's own tree in place needs no copy: its locals are keys of their own, and one site per caller keeps their homes to one place. nbody 10x: ~610 -> ~595 ms (hand C 438): the call's register saves are gone, but most of the gap is gcc handling x and y in one instruction. Other benchmarks unchanged (tiny's hot functions are methods or return text) |
| 139 | Native loops over list elements two at a time (SSE2) | In a versioned `for i in a..b` loop whose body only stores elements (`xs[i] = e`, `xs[i] op= e`) of float lists (or int lists when overflow isn't checked), and whose expressions read only elements at `i`, constants and variables the body doesn't set, a loop of packed instructions (`addpd`, `mulpd`, `sqrtpd`, `paddq`, shifts for constant int multipliers of one or two bits) runs first while two elements are left; the ordinary fast loop does the odd last one. Constants are 16-byte pairs (`VC<n>`) beside the masks | AVX (not every x86-64 has it; the project builds for baseline SSE2); unrolling further; pairing across fields of one struct (x and y, as gcc does in nbody) | Each element is computed by the same operations in the same order as one at a time, so the bits are the same (only a constant on the left of `+` or `*` swaps sides, which is exact), and every access is at index `i`, so lists that share a buffer still see the same values. arrays 10x: native 938 -> ~670 ms (hand C ~655). nbody was measured and left: its gap (~600 vs 438 ms) is instruction count (gcc inlines `advance` and pairs x/y fields), not checks: removing the inner loop's list checks by hand gained nothing |
| 138 | Native text-key dict stores on a lean runtime path | `d[k] = f(d.get(k) ?? x)` with a text key calls `msrn_dict_upsert_t8`, which handles an unshared dict in a few registers with the entry size a constant (every number or bool value is 8 bytes, so an entry is 32); `msrn_dict_put` with a text key on an unshared dict finds the key itself and only calls out to insert. Inserting is its own function (`nd_insert`, given the hash), so no path hashes a key twice and the found-key paths stay small | Emitting the whole lookup inline in assembly (hashing, probing and comparing text at every site); keeping one generic `nd_put` | Profiling showed 85% of native wordfreq inside `nd_put`, most of it saving eight registers, multiplying by the entry size read from the header, and calling out to hash: work around the lookup, not the lookup. A runtime fast path got the same result as inlining (native now level with the C backend, which inlines) without a large amount of assembly per site. wordfreq 10x: native 672 -> ~550 ms (C backend 531, hand C ~480); building a 400,000-key dict unchanged |
| 137 | Text keys hashed 8 bytes at a time; native dict entries without an alive word | `msr_hash_txt` (both backends) reads text 8 bytes at a time, each step a 64x64 -> 128-bit multiply with the halves folded (wyhash's mixer), up to 16 bytes with two overlapping loads, seeded per run; SipHash stays the fallback under attack. Native: a live entry's hash has its top bit set and a removed one's is 0 (no `alive` word: text-to-number entries are 32 bytes, the header 128), the last-found entry is tried only when its stored hash equals the key's, and `nd_find` is inlined into its callers | FNV-1a (a multiply per byte, the hash was about a quarter of wordfreq's time); dropping the last-found cache (the interpreter's `x in frame` then `frame[x] = v` relies on it); comparing only the text pointer there (cheap, but the interpreter lost its hits) | Probe lengths match ideal linear probing on digits, `w{k}x`, `key_{k}_suffix`, `x,y`, four-letter and long shared-prefix keys under two seeds. wordfreq 10x: native 813 → 672 ms, C backend 641 → 531 (hand C 484); interpreter unchanged. The 32-byte entries alone measured no faster, so the C backend keeps its layout |
| 136 | Native: borrowed managed values in registers, results built in place | A borrowed text, list or struct (a managed parameter, `self`, a `for x in xs` element, a match subject or binding read in place) holds only an address, so it competes for an integer register like an int; `self` and match subjects are weighed by their real uses. `return E.V(a, b)` with call-free fields writes straight into the caller's (empty) result, zeroing the words the variant leaves; `x = f(...)` declaring x passes x's own slot as the result; a match arm binds a field straight into its register; a slot read right after it was written from a register reads the register (peephole); a method call on `self` keeps its last argument in `rax` | Keeping managed values out of registers altogether until an IR exists; building results in place for every assignment | The interpreter's `eval` read `self` and its match subjects from the stack on every use, and built each `Value` in a temporary, copied it out and cleared it. Declarations only, so nothing else can hold the variable's address and the call can't read it; call-free fields only, so nothing fails half-way through. Native interpreter (16× run) 1,047-1,078 → ~985 ms (hand C 563); the other benchmarks within the timer's noise |
| 135 | Native arithmetic computed in its target register | Call-free expressions of operands, `+ - * /` (ints also `& | ^` and constant shifts), unary minus and `sqrt` are computed straight into the register that wants them (the assigned variable's, or a scratch register for a value kept aside), partial results in `xmm2-xmm5` / `r10-r11`; `x = x op y` works in place; locals made inside a loop don't hold their register across its back edge; constant stores in versioned loops are one `mov` | A full IR with a graph-colouring allocator first; keeping `rax`/`xmm0` as the only place results land | The copies out of `xmm0` were most of nbody's extra instructions (inner loop 75 → 54); a targeted generator over the existing tree reuses all of its special cases and falls back to them for anything it doesn't cover. Block scoping makes the back-edge rule safe. Native arrays 1,125 → 922 ms, nbody 688 → ~630, mandelbrot 1,234 → ~1,170, sieve 1,188 → 1,141 (hand C 641 / 438 / 1,047 / 1,109) |
| 134 | Staggered big blocks, filled comprehensions, native live ranges and aligned loops | Heap blocks of 60 KB and more start at one of 64 cache-line offsets in a 4 KB page, taken in turn; `[x for i in a..b]` of unmanaged values reserves `b - a` once (C: writes through a pointer; native: one `msrn_list_fill` when x is a constant); native locals whose live ranges don't meet share a callee-saved register; native loop heads are 16-byte aligned; native binary operations with no calls compute the right side first into a scratch register | Leaving block placement to malloc; pushing one element at a time; one register per local for the whole function; unaligned loops | Measured against the hand-written C versions on 8-10× longer runs: equal-capacity lists sat 0x20020 bytes apart, so `c[i] = a[i] + b[i] * 3` stalled on false store-to-load matches (hand C forced into the same layout slowed from 656 to 781 ms); filling 160 M bools one push at a time was the sieve's whole gap; a function's later loops found the registers taken by locals of earlier ones; loop speed swung ~8% with code alignment. arrays C backend 766 → 672 ms (C 641), sieve C backend 1,297 → 1,063 (C 1,109), native sieve 1,531 → 1,188, mandelbrot native 1,453 → 1,234 (C 1,047) |
| 133 | Native: division by constants, jump tables; both: one lookup for `d[k] = f(d.get(k) ?? x)` | Native `x // c` and `x % c` with a literal c > 0 multiply by a magic number (or shift and mask for powers of two) instead of `idiv`; enum matches over four or more variants jump through a table; the counting idiom `d[k] = (d.get(k) ?? 0) + 1` looks the key up once and changes the value in place, in both backends | `idiv` for every constant division (about 40 cycles: two per word in wordfreq); a compare per arm; a get and then a set (two lookups) | gcc does all three for C, and the benchmarks against C showed where native fell furthest behind: wordfreq native 1,438 → 828 ms on a 10× run (C backend 703 → 641, hand-written C 469). The rules are local and exact (literal divisors; matches with only variant patterns; the get and the set naming the same variables), so anything else compiles as before |
| 132 | Text values are 16 bytes | `txt` is `{ptr, int32 len, uint32 back}`: the counted buffer is at `ptr - back`, and `back` 0 means none (a literal or stack text), so all zero is still the empty text. Texts are limited to 2 GB | `{ptr, len, buffer}` (24 bytes); tagging the buffer pointer (a branch on every read of the text) | Every text, list of texts, dict key and enum holding text gets a third smaller; a count change costs one subtraction more. Measured: the C backend unchanged on the interpreter, native about 3% faster, the benchmarks unchanged; the memory saving is the lasting part |
| 131 | Native: no inliner yet (measured), a jump peephole instead | The native backend gets a last pass over its assembly (`peephole`: a conditional jump over a jump is inverted, jumps to the next line and unreachable jumps go, register round trips go), and short text compares with two overlapping loads instead of a byte loop (both runtimes) | Inlining small functions now | Measured on the interpreter: its small hot functions are about 7% of native time, so inlining would save only their entry and exit (2-3%); jump rewrites tried by hand gave 1.5-2%; the dict lookups' time is waiting on memory, not comparing. Native's gap to the C backend (1.4×) is structural: counted values live in the frame and are copied through memory. Closing it needs register allocation over an IR, a project of its own |
| 130 | C backend: failures through a per-thread flag | A `T!` function called by name returns `T`; a failure sets the thread's error block (`failing`, `err`) and the caller tests the flag after the call. Lambdas, C functions, function values, interface methods and tasks keep the result struct, built by their wrappers | Returning a result struct `{ok, value or error}` from every such call (40 bytes for the interpreter's values, written through memory at every level); exceptions or `setjmp` | The native backend already worked this way. The Windows convention returns anything over 8 bytes through memory, so the extra `ok` word and the repacking at every `try` cost more than a flag test. With threads the block is found from the thread's TEB in two loads, since this compiler's thread-locals cost a call. Interpreter (C backend): ~898 → 766 ms, 1.36× hand-written C |
| 129 | Messer's own free lists for small blocks | Heap blocks up to 512 bytes come in 16-byte size classes; a freed one goes on its class's list (up to 4 MB per class) and the next allocation of that size takes it back. The lists are shared while one thread runs and per thread while several do; a thread empties its own when it finishes | malloc/free for everything (about 16% of the interpreter's time was in the system heap); a general-purpose allocator (mimalloc-style) in the runtime | Most of what Messer frees is small and of a few sizes (text, dicts, list buffers, frames), so a list per size turns malloc and free into a pointer swap. Pooled blocks stay ordinary malloc blocks, so any block can always be given back with `free()`. Tiny: C backend −8%, native −6%; binarytrees: C 266 → 141 ms, native 375 → 266 ms |
| 128 | Channels: `channel[T]`, `send`, `recv`, `close`, `for v in ch` | A counted handle to an unbounded queue of value copies; `recv` waits and gives `T?` (none once closed and empty); `for v in ch` runs until then; a `recv` that could only wait forever (nothing queued, not closed, no other thread running) panics instead of hanging | Locks and shared mutable data; bounded channels with blocking sends; `select` | With value semantics, threads need a way to hand each other values, not shared memory. Unbounded sends can't deadlock a producer; the forever-wait check turns the usual bug (a sender that never closes) into a message. Bounded channels and `select` can come later on the same queue |
| 127 | `except` inside expressions | Inside brackets, call arguments, list items, a lambda body, a `return` value or after `+=`, `value except e: fallback` is an expression (a fallback value, no block); it becomes a comprehension-like node whose block is the statement form `__exN = value except e: fallback` | A new expression kind every pass must learn (one walker that skips it could move a value still in use); hoisting it before the statement (changes the order things run, and runs it when `and` or a condition would skip it) | Comprehensions already carry statements inside an expression through every pass, so the feature reuses checked, tested machinery: order, short-circuiting and `while` conditions behave as written. At the start of a statement the block form keeps its meaning |
| 126 | Native: a borrowed `x = d.get(k)` holds the value's bytes | When own.c borrows `x = d.get(k)` (nothing writes d while x is in use) and the values are counted, x's optional is filled by copying the found value's bytes, with no count, and is never released | Retaining into a temporary, moving it into x and releasing x at the end (two count changes and three copies per lookup) | The C backend already reads such a value without counting it; the native frame needed a kind of slot that holds a value it doesn't own. Native tiny: 1,242 → 1,164 ms |
| 125 | Counts are atomic only while a second thread runs | The runtime counts started threads that haven't finished (`msr_mt`: up before a thread is created, down as its last step, after every count change it made); reference counts change atomically when it isn't 0 and plainly when it is. Native code tests it inline and keeps the locked forms out of line | Atomic counts for the whole life of a program that spawns (about 16% on its single-threaded parts); deciding per value which ones cross threads | A thread that sees 0 is the only one, so nothing can race with it; the count goes up before the new thread exists, so neither it nor its starter can miss it. One predictable branch per count change replaces a locked instruction: single-threaded parts of a program that spawns now cost 2-4% instead of 16% |
| 124 | Native: enum counting tests the tag first | For an enum where only some variants hold counted data, call sites and function exits test the tag against a mask (`bt`) and skip the retain/release call; the stub itself returns before making a frame; a frame slot of such an enum starts with only its tag zeroed when variant 0 holds nothing counted (an optional: skip when empty) | Calling the per-type stub for every copy and every slot at every exit; zeroing every slot whole | In an interpreter most values are numbers: each exit released 8 slots through calls and each entry zeroed 400 bytes. Releasing looks at the tag first, so a zero tag is a complete empty value. Native tiny: 1,797 → 1,297 ms |
| 123 | C: `try` hands its result on | `try f()` takes the call's result off the statement's release list: an error moves out as it is, a value becomes the temporary; `return try f()` with the same result type returns f's result whole; managed enums test the tag inline before calling their retain/release; a dict's `get` is inlined | Unpacking and repacking every result; out-of-line retain/release for every enum copy | Results are 40 bytes in an interpreter and the Windows convention copies them through memory at each step, so each repack cost real time. C tiny: 1,203 → ~970 ms |
| 122 | Read-only wide parameters stay by value (measured) | Text, enum and optional parameters are still passed by value in the C backend | Passing every read-only parameter wider than a register by address (tried: 3% slower) | Through a pointer gcc must reload the value's fields after every store and call; the copy the Windows convention makes is cheaper than what it saves |
| 121 | Native threads through a TLS slot | In a program that spawns, the generated assembly finds the error state through a Windows thread-local slot (`gs:[0x1480 + 8 * slot]`) that each thread points at its own block, counts change with `lock`, and the compiler links a runtime built with `MSR_THREADS` | Refusing `spawn` natively; calling into the runtime for every error check | Error checks follow every failing call, so they must stay a few instructions; the slot costs two loads. Programs without spawn keep the plain globals and the unlocked counts |
| 120 | A C baseline for the real program | `examples/tiny/tiny_ref.c` is the interpreter written by hand in C (same algorithm, same output); Messer is measured against it in CPU time (wall time on this machine varies 2-3x) | Comparing against the earlier Messer versions only | "As close to C as possible" needs a C program to be close to. C 109 ms; Messer's C backend 250 → 188 ms (1.7×); native 438 → 297 ms (2.7×) |
| 119 | One allocation per new dict; results share their value and error | A dict's first index sits in the same block as its entries (a growing dict gets one of its own); `T!` is `{ ok; union { val; err } }` | Two allocations per dict (a quarter of the interpreter's time was malloc/free); 64-byte results | The interpreter makes a dict per call and returns a result from every eval |
| 118 | Programs that spawn get atomic counts and per-thread runtime state | `MSR_THREADS` (defined by the compiler when the program uses `spawn`): reference counts change with atomic operations, a count of 1 still means "only I hold it" (so copy on write and in-place changes are unchanged), memory regions, a C call's last error and the random generator are per thread, the hash seed is made at startup, and a dict's lookup cache is only written while it's unshared | Atomic counts everywhere (every program pays); copying every value that crosses a thread (O(size) per spawn; big read-only data copied per thread) | Values never change while shared, so counts are the only shared mutable state. The ownership work made counting rare, so atomics cost little: about 16% on single-threaded code in a program that spawns (an allocation skips the thread-local region lookup while no thread has a region open), nothing in one that doesn't |
| 117 | Threads: `spawn f(args)` and `t.wait()` | `spawn` runs a named function on a new thread and gives a `task[R]`; `wait()` gives the result (an `R!` function's error arrives there); the arguments are handed to the task; the last release of a task waits for its thread | Thread objects with start/join; channels and locks; detached threads | The program says what runs in parallel and nothing else. With value semantics there is nothing to lock and no data race to make, and a task can't outlive the handles to it. Channels can come later on the same base || 116 | Native retain/release per type, places passed by address | Each struct, tuple, enum and optional gets its own retain and release code (an enum dispatches on its tag; txt and list fields inline) instead of the runtime walking a descriptor; an argument that is a place (`xs[i]`, `p.f`) of a call that changes nothing of the caller's is passed by address, as the C backend does | The descriptor walk (a quarter of the interpreter's native time) | Generated code knows each type's layout; walking it at run time paid for generality on every copy |
| 115 | `for i, x in enumerate(xs)` doesn't build pairs | Over a list variable or field, the loop goes over the list and counts i itself | Building `list[(int, T)]` (an allocation and a retain per element) | It's the idiom Python programmers write; it should cost what the loop it means costs |
| 114 | Match in place, fixed names | A match on a place nothing in its cases changes (or on a parameter or immutable variable) reads it where it is; an operand nothing can change isn't copied around calls (parameters included: callers of methods that change their receiver protect what they pass); `try f()` hands its value on | A copy of the matched value for every match (every field retained), arguments retained around every call to such a method | In the interpreter these were 13 of its 14 million count changes. The rules are local and syntactic like the rest of own.c |
| 113 | `not` works on optionals | `not p` for an optional p means `p == none` | Requiring `p == none` | `if p:` already unwraps; its opposite should read the same way |
| 112 | Bare `return` in `-> !` functions | Means success, like falling off the end | Requiring a value (there is none) | The error said "must return a ! value", which isn't something a programmer can write |
| 111 | `var` names in `match` patterns | `List(var items)` changes the payload where it is (the subject must be a changeable place; the case can't use the subject's variable any other way; only managed payloads) | Copying out, changing, and storing back a new variant (O(n) per change when the value is shared, as it is when it lives in a dict) | The interpreter's `xs.push(v)` took 7.4 s: every push copied a 20,000-element list. Python changes objects in place; Messer's `var` already means "this changes the caller's value", so `var` in a pattern reads as "this changes the matched value" |
| 110 | A real program as a test | `examples/tiny`, an interpreter for a small language (lexer, parser, evaluator; about 700 lines), runs in `mingw32-make test` on both backends against a stored output | Only small tests and benchmarks | Small programs don't show what code written naturally costs; this one found a quadratic copy, 13 M avoidable count changes and native's slow descriptor walk || 109 | `--explain` says why a reference was kept | The ownership pass records, per variable it tried to borrow or put on the stack and couldn't, the reason and the line responsible; `messer explain` prints it at the declaration | Only listing what was optimized | The compiler is meant to understand what the program means; when it can't avoid a copy, saying which line stops it lets the programmer decide whether that line is worth it, without learning any rules |
| 108 | Functions used as values keep their parameters too | A function used as a value can still have kept parameters; calls through the value go through a wrapper that lends (C: `thunk__name` retains each kept argument; native: the static closure points at a thunk that does the same and jumps on) | Excluding such functions (decision 99) | Direct calls, by far the common case, keep the cheap convention; only calls through a value pay one retain, which they paid before anyway || 107 | More values on the stack: concatenation, `txt(x)`, lists of numbers | Text built by `a + b` or `txt(x)`, and non-constant list literals of numbers or bools, that are only read are built in the frame (lists with a count that never reaches 1, like constant lists); reading a number list includes looping, indexing, `sum` and passing to a parameter that only reads it | Stack lists of any element type (their text or lists would have to be released by hand at the end of the frame); escape analysis of whole programs | Numbers need no release, so a list of them in the frame is just bytes: nothing can leak, and the huge count makes every change copy it to the heap first. `for d in [i - 1, i, i + 1]` and `near = [a, b]; total(near)` stop allocating |
| 106 | Arguments that nothing can change aren't copied around calls | An argument, receiver or index is copied before later code in its statement runs (a later argument's call, a `var` argument, a method changing its receiver) only when that code could change it; an immutable local, or a parameter outside a method that changes self, is read in place, and is not moved before its statement ends | Copying every such value (a retain and a release per call: 66 thousand in dict_stress) | Messer has no references: a call can change a caller's variable only through `var` arguments and mutating methods, which name it. Blocking the move within the statement keeps `f(xs, [x for x in xs])` correct, where the comprehension would otherwise take `xs` away |
| 105 | Moves on the last use of each branch | A use that no later use can follow (later uses are in other arms of an if or match around it) moves the value like the last use does; `d[k] = v` may read k in v and then move it | Moving only at the last use in the text | `if key in d: ... else: d[key] = v` is how dict code is written; the key's last use in the text is in another branch, so it was copied into the dict and then released. The arm paths are exact, so nothing that can still run is ever handed an empty variable |
| 104 | Count releases that free separately | The `-DMSR_COUNT_RC` build reports reference count changes (a retain, or a release that leaves the value alive) and frees (a release of a value nobody else held) on separate lines, and releases are written `if (rc > 1) rc--; else free` | One number for both (binarytrees showed 7.4 M "changes" that were all frees) | Freeing what has one owner is what C's `free` and Rust's drop do: it isn't the cost reference counting adds. Keeping the two apart shows what is really shared (binarytrees: none), and the unshared path no longer writes a count it's about to throw away |
| 103 | `text.split` counts its pieces once | The pieces are views of the original made without counting (`msr_txt_view`), then counted all at once (`msr_txt_share(s, n)`); lists of txt retain and release a run of items sharing one buffer with one change (`msr_txt_retain_n` / `msr_txt_release_n`) | Copying each piece (an allocation per piece instead of a count); counting each piece | Views avoid copying the text, and counting a run once makes them nearly free: strbuild 2,000,004 changes → 6. The uncounted window is inside `split` only, between making the views and counting them, with nothing that could release one |
| 102 | Constant list literals are static data | A non-empty list literal of literals of its own element type (`int`, `float`, `bool`, `txt`) is emitted once, with a count of 2^62 so it is never freed and never looks unshared | Building it on every evaluation (an allocation per loop pass); a separate "immortal" flag tested by every retain and release | The huge count needs no new checks anywhere: retain, release and copy on write already do the right thing. Changing a variable holding one copies it first, exactly as for any shared list |
| 101 | Text that is only read is built on the stack | An interpolation whose value is only read (printed, compared, measured, searched, used as a lookup key, or passed to a parameter the function only reads), directly or through an immutable variable used only that way, is built in a stack area of 120 bytes and has no counted buffer; longer text goes to the heap | Asking for annotations (`&txt`, `scope`); escape analysis through every function and container; a per-thread scratch buffer | The program says nothing new: the compiler sees from the text that the value can't outlive the function. The list of reading places is short and closed, so the analysis can't be wrong by accident; anything outside it keeps the old heap text. `key = "{x},{y}"; if key in seen:` allocates nothing |
| 100 | Take a value out of its place and put it back | `var l = P` (P a list or dict element or struct field of a `var` variable, or `d.get(k) ?? <empty>`) followed in the same block by `P = l` at l's last use, with nothing in between mentioning P's variable or leaving early, moves the value out (the place is left empty) instead of sharing it; the put-back moves it in again | Copy on write as before (each change of l copies the whole list, O(n) per update); in-place update syntax (`d[k].append(x)` only) | It is how Python programmers write it and what they mean: the value is updated in place. No one can see the empty place: the variable isn't mentioned, functions can't see it, and no early exit can leave it empty. When the conditions don't hold, the old copy-on-write behavior stays |
| 99 | Kept parameters are passed owned | A parameter whose last use stores or returns it (`return p`, `x = p`, a literal, a constructor, `append`, or another kept parameter, found by repeating until nothing changes) is owned by the callee: every caller passes +1 (moving a temporary or a last use, retaining otherwise) and the callee releases it unless it moves it on. Only for plain functions called by name (not methods, which interfaces call through vtables, lambdas, or functions used as values), so every call site knows the convention | Borrowed parameters everywhere (one retain in the callee, one release in the caller for each temporary); owned parameters everywhere (a retain per borrowed argument in the caller); separate entry points per convention | Owned where the function keeps the value and borrowed where it only reads it gives each call the cheaper of the two, decided from the callee's text. Limiting it to direct calls keeps one convention per function without wrappers |
| 98 | One ownership pass for both backends | The last-use scan, borrowing and snapshot decisions live in `own.c` and only set flags in the tree (`Local.borrowed`, `Local.last_use`..., `for_.borrow_iter`); each backend runs `own_fn` before generating a function and acts on the flags its own way (C: no retain and no entry in the release list; native: `TV.mv`, and homes that hold the place's address) | Each backend keeping its own analysis (the C backend had the only last-use scan, so native never moved); an IR with explicit ownership | One analysis means one set of rules to get right and test, and native gets moves for free. Flags on the existing tree keep the change small; an IR can come with self-hosting |
| 97 | Borrowed variables: read in place while nothing writes the source | `x = place` (immutable x; place = y, y.f, y[i]... of the same type) holds no reference when nothing from x's declaration to its last use writes y (assignments, unpacking, `var` arguments, changing methods, all visible in the text since there are no references) and nothing there may move y; `for x in place` skips its snapshot under the same rule for the loop body. A borrowed x that is stored retains then | Retain and release every copy (the old way); lifetimes and borrow annotations like Rust's; runtime checks | Value semantics make writes syntactic, so the compiler can prove the borrow safe from the text alone — no annotations, no errors, and when it can't prove it the old way still works. Refusing to borrow when y could move there keeps a borrow from turning a free move into a retain (`q = p` at p's last use stays a move) |
| 96 | Native `while` versioning: one recognized shape | `while v < hi:` / `while v <= hi:` whose body ends with `v += step` (`v` an `int` the rest of the body doesn't change; `step` a positive literal or, like `hi`, an `int` variable the body doesn't change) is versioned like `for v in lo..hi` (decision 94): checks once (`v >= 0`, step > 0, `hi` within each list, unshared if written), then pointers that move by `step` elements. `continue` jumps to the increment | Turning such loops into `for` loops in the parser; induction-variable analysis of any loop | The shape covers the classic sieve and most counting loops, needs no new analysis beyond decision 94's, and every case it can't prove falls back to the ordinary loop with the same panics |
| 95 | Native regions per loop iteration: release the iteration's locals, then end the region | A loop the checker marks `region` calls `msrn_region_begin` at the top of each iteration and `msrn_region_end` at its end, after releasing the managed homes the body declares (locals live in the function's frame, not the iteration's). `break`, `continue` and `return` do the same, innermost loop first after its deferred blocks. Calls to functions that allocate nothing (found by the C backend's `block_allocates`, generalized with a predicate) don't make a loop allocate | Regions natively only for `with arena`; giving each iteration its own frame for locals | Releasing homes is needed anyway for correctness when an iteration's memory exceeds the region's budget; with the frees no-ops inside the region, it costs a few compares. Treating allocation-free calls as quiet keeps recursive tree walks (binarytrees' `check`) from opening a region per call |
| 94 | Native loop versioning: checks once, then a pointer per list | For `for i in a..b`, each list the body only indexes (never resizes, replaces, shares or captures) is checked before the loop: not empty, `a >= 0`, `b` within its length, unshared if written. The loop is generated twice; the fast copy keeps `&xs[i]` in a register and adds the element size each iteration, the other is the ordinary loop, taken when a check fails | Hoisting checks without a fallback (wrong panics on bad ranges); a register allocator that understands addresses; bounds-check elimination by range analysis | The body's uses decide it syntactically, so the analysis is a short walk that says no to anything it doesn't understand. Keeping the ordinary loop as the fallback means every failing case (out of range, shared lists, empty lists) still behaves exactly as before, so only the fast copy needs to be right. A moving pointer replaces a multiply per access for struct elements |
| 93 | Native standard library: one wrapper per C function | The library's C functions (`msr_*`) are reached through `msrn_lib_*` wrappers in the native runtime, which take `txt` by address and write a `txt` result to the address passed first, the native convention for Messer functions; the backend knows the list and calls them like Messer functions | Teaching the backend the Windows x64 rules for passing and returning 24-byte structs by value (hidden copies and a hidden result pointer) | The wrappers are one line each and reuse the C backend's functions unchanged, so files, parsing and random numbers behave exactly the same. A `txt` passed by address is already how every native call works; the by-value rules would only matter for these few calls |
| 92 | Native `var` numbers: a word slot, copied in and written back | A number passed to a `var` parameter goes as the address of an 8-byte slot holding it, extended to 64 bits. The callee keeps the number in its own home (a register if it's used often) and writes it back through the address on its way out; the caller then stores the slot into the variable, field or element at that place's width | Passing the place's own address and reading through it at every use, as the C backend does | A list element of a `u8` is one byte and a local is a register, so their addresses can't be read the same way; the slot gives every place one shape. Keeping the number in a home means the callee's loops use registers. The checker forbids passing a variable as `var` while using it elsewhere in the call, and functions can't see top-level variables, so nothing can observe the copy |
| 91 | Native sized numbers: 64-bit registers, fitted after each operation | Every integer type is held sign- or zero-extended to 64 bits and re-extended from its low bits after each operation (a change means overflow); `u64` uses unsigned instructions; `f32` is held as a double and rounded to `f32` after each operation. In lists a sized value keeps its own width; in structs it gets a word | 8-, 16- and 32-bit registers and instructions per type; `f32` in single-precision SSE instructions | One code path for every width: only `fit` and the loads and stores know the width. Rounding a double result to `f32` is exact for `+ - * /`, so the float code only needed a rounding step. Overflow checks cost a compare instead of a flag test |
