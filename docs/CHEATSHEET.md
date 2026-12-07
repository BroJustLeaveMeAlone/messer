# Messer Cheat Sheet

Everything you can write and run today, on one page. Kept in sync with the
compiler: when a feature lands, it lands here too.

> Version 0.6 (phases 1–4 complete).

---

## 1. The `messer` command

| Command | What it does |
|---|---|
| `messer run file.msr [args...]` | Compile and run. Overflow checks on. |
| `messer run file.msr --release` | Compile optimized (no overflow checks) and run. |
| `messer build file.msr` | Build an executable next to the source (`file.exe` / `file`). |
| `messer build file.msr -o out` | Choose the output path. |
| `messer build file.msr --release` | Optimize (`-O3`) and turn off integer-overflow checks. |
| `messer new name` / `messer init` | Make a project (below, *Projects and packages*); `messer run` / `build` / `test` with no file then use it. |
| `messer fmt [files or folders]` | One layout for the code: 4-space blocks, spaces around operators and after commas, `f(x=1)`, no trailing spaces. Only spacing changes (never which line code is on), strings and comments stay exactly as written, and a file whose tokens would change is left alone. No files: the whole project. `--check` only reports (exit 1 if a file would change); `--stdout` prints the result. |
| `messer add <git url>` / `remove` / `update` / `install` | Packages (section 16). |
| `messer build file.msr --emit-c` | Also keep the generated C (`file.c`), to read or debug. |
| `messer build file.msr --native` | Generate x86-64 machine code directly (no C compiler step; phase 6, see §20c). |
| `messer build file.msr --native --emit-asm` | Also keep the generated assembly (`file.asm`). |
| `messer build file.msr --wasm` | WebAssembly: `file.wasm`, for any WASI runtime (Node.js, wasmtime, browsers with a WASI shim). `messer run file.msr --wasm` builds and runs it. See §20d. |
| `messer build file.msr --explain` | Build, and print what the compiler decided about memory and speed (see §20b). |
| `messer doc file.msr` | The module's documentation as Markdown on stdout: each public name (not starting with `_`) as declared, with the `#` comment lines right above it, a comment at the end of its line, or its `"""docstring"""`. The comment at the top of the file is the introduction (lines indented two or more spaces are code). `-o out.md` writes a file; `messer doc folder -o out` writes one `.md` per module and an `index.md`. It only parses, so it works on code that doesn't build yet. |
| `messer bench file.msr [filter]` | Times each `fn bench_name():` in the file: built optimized (as `--release`), called in rounds until a round takes 50 ms, then the best of 5 rounds is printed per call (ns, us, ms). Use the result (`assert`, or check it) so the optimizer can't drop the work. |
| `messer run file.msr --profile` | As the program ends, stderr shows each function's own time (without the functions it called), its total and how many times it ran, highest first. Also `messer build --profile`. Add `--release` to profile the optimized code; not with `--native`. |
| `messer build file.msr --debug` | Build for a debugger: gdb, lldb and VS Code step through the `.msr` lines (see §18a). Also `messer run file.msr --debug`. |
| `messer explain file.msr` | Only the `--explain` report (no C compiler needed). |
| `messer audit file.msr [--all]` | Security report: shell commands and programs to run built from data, files read or changed at paths from data, `random` used for secrets, `unsafe:`, `extern`, secrets in the source, certificate checks off, servers (exit code 1 if any high or medium; see SECURITY.md). |
| `messer lsp` | The language server (Language Server Protocol on stdin/stdout): what the VS Code extension uses, and any other editor can (setup: docs/COMPILER.md §7d2). |
| `messer ide file.msr [--stdin]` | Every name in the file with its kind, type, definition and docs, as JSON (`--stdin` reads unsaved text). |
| `messer check file.msr` | Report errors only; don't compile. Fast. |
| `messer test dir [filter]` | Run every `.msr` in `dir` against its `# expect` comments (see §19). |
| `messer test dir --native` | The same with the native backend; programs it can't compile yet are skipped. |
| `messer test dir --wasm` | The same as WebAssembly, run with Node.js; a test file marked `# skip with --wasm` is skipped. |
| `messer lex file.msr` | Show the tokens (debugging the lexer). |
| `messer parse file.msr` | Show the syntax tree (debugging the parser). |
| `messer version` / `messer help` | Version / usage. |

**Environment variables**

| Variable | Effect |
|---|---|
| `MESSER_CC` | C compiler to use (default `gcc`; e.g. `clang`). |
| `MESSER_CACHE` | Where built executables are kept, so a program that hasn't changed builds in milliseconds (default: `%LOCALAPPDATA%\messer\cache` on Windows, `~/.cache/messer` elsewhere; the newest 64). `off` turns it off. |
| `MESSER_CHECK_LEAKS` | If set, a program that ends with live text/list/dict memory exits with code 102. `messer test` sets it. |
| `MESSER_NO_SOA` / `MESSER_SOA_ALL` | If set when compiling, lists of structs keep the ordinary layout / use struct-of-arrays whenever possible (for comparing; output never changes). |
| `MESSER_HASH_SEED` | Fixes the secret seed of dict hashing (a number), for reproducible debugging. Normally it's random per run. `messer test` sets it to 0. Output never depends on it. |

**Stack traces.** A panic shows where it happened and how the program got
there (in `--release` builds only the line):

```
panic: index 7 is out of range (length 3)
  at helper.msr:2 in helper.pick
  called from main.msr:5 in middle
  called from main.msr:9 in main
```

A recursive call repeated in place is shown once, with `... the same call N
more times`. Programs get 64 MB of stack, so recursion can go hundreds of
thousands of calls deep.

**Exit codes of a compiled program**

| Code | Meaning |
|---|---|
| `0` | Finished normally (or the value returned by `fn main() -> int`). |
| `1` | An error (`T!`) reached the top of the program unhandled. Prints `error: ...`. |
| `101` | A panic: a bug like an out-of-range index or overflow. Prints `panic: ...`, where it happened and the calls that led there (below). |
| `102` | Leak check failed (only with `MESSER_CHECK_LEAKS`). |

---

## 2. Files and program structure

- A program is a `.msr` file. Code at the top level runs from top to bottom
  (like a Python script), **or** write `fn main():` (not both).
- `fn main() -> int:` returns the exit code; `fn main() -> !:` may fail.
- Indentation makes blocks (spaces or tabs, not mixed). A `:` ends the line
  that opens a block. A one-line block is allowed: `if x > 0: print(x)`.
- Lines inside `()`, `[]`, `{}` can continue freely; elsewhere end a line with `\`.
- `#` starts a comment.
- Docs: comments right above a declaration (or at the end of its line), or a
  `"""docstring"""` first in a function's or struct's body (or at the top of
  a file). Editors show them on hover; a string on its own line does nothing.
- Editing in VS Code: `powershell -File editors\vscode\package.ps1 -Install`
  (hover types and docs, errors as you type, go to definition, colors by
  meaning, Run button; see editors/vscode/README.md).

```msr
# hello.msr
name = "Amos"
print("hello {name}")
```

---

## 3. Variables and constants

| Write | Meaning |
|---|---|
| `x = 5` | New **immutable** variable (type inferred). |
| `var x = 5` | New **mutable** variable. |
| `x: u8 = 200` | Immutable with an explicit type. |
| `var xs: list[int] = []` | Mutable, explicit type (needed for empty collections). |
| `x = 6` | Reassign — only if `x` was declared with `var`. |
| `const MAX = 100` | Constant, **computed at compile time** (see below). |

- Variables live until the end of their **block** (not the whole function).
  Use `x = a if cond else b` to choose a value.
- A local may shadow a built-in function name (`sum`, `max`, `input`...).
- The type goes after the name, never before: `txt name = ...` (C, Java) is an
  error that shows the Messer spelling.

**Constants run at compile time.** A `const` can call your functions, loop and
build lists; the compiler runs it and puts only the result in the program, so
lookup tables cost nothing at run time.

```msr
fn is_prime(n: int) -> bool:
    ...
const PRIMES = [n for n in 2..100 if is_prime(n)]   # a finished list in the program
const LIMIT = 2 ** 20
const NAME = "build " + txt(LIMIT)
```

- A constant holds a number, bool, txt, or a list of those.
- At compile time you can use: arithmetic and comparisons, `if`/`while`/`for`,
  your own functions (plain parameters; no methods, `var` parameters, `match`,
  optionals or errors yet), list literals and comprehensions, `append`, `len`,
  `abs`, `min`, `max`, `sum`, `contains`, `repeat`, conversions, and
  interpolation of ints, bools and txt.
- If it can't be computed, it's a compile error that says why: overflow,
  division by zero, an index out of range, more than 50 million steps, or
  something not supported at compile time (`print`, files, float-to-text...).

---

## 4. Types

| Type | Meaning | Literal examples |
|---|---|---|
| `int` | 64-bit signed integer (same as `i64`) | `42`, `-7`, `1_000_000`, `0xFF`, `0b1010`, `0o17` |
| `float` | 64-bit float (same as `f64`) | `3.14`, `1e10`, `2.5e-3` |
| `bool` | `true` / `false` | `true` |
| `txt` | UTF-8 text, immutable | `"hi"`, `"""multi-line"""` |
| `i8 i16 i32 i64` | Signed integers | |
| `u8 u16 u32 u64` | Unsigned integers | |
| `f32 f64` | Floats | |
| `list[T]` | Growable list | `[1, 2, 3]` |
| `dict[K, V]` | Ordered hash map (K: integer, txt or bool) | `{"a": 1}` |
| `T?` | Optional: a `T` or `none` | `none` |
| `(T1, T2, ...)` | Tuple: a fixed group of values | `(3, "three")` |
| `fn(T1, T2) -> R` | A function value (`fn(int)` returns nothing) | `fn(x) => x * 2` |
| `T!` | Result of a function that can fail (return types only) | |
| `Error` | An error value with a `.message` | `Error("bad input")` |
| `ptr[T]` | Raw pointer to `T` values, only inside `unsafe:` (§20a) | `alloc[u8](64)` |
| struct / enum / interface names | Your own types (§11–§14) | |

**Conversions**
- Automatic only when nothing can be lost: `i32 → int`, `u8 → u16`, `int → float`,
  `f32 → f64`, `T → T?`, a struct → an interface it satisfies.
- Explicit otherwise: `int(3.9)` → `3`, `float(n)`, `u8(n)`, `i32(x)`, `txt(x)`.
  Explicit integer conversions **panic** if the value doesn't fit.
- Number literals take the type the context needs: `x: u8 = 255`, `y: float = 1`.
  A literal that doesn't fit is a compile error (`u8 = 256`).
- No truthiness: conditions must be `bool` (`if n != 0`, `if s != ""`).
- There is no `&T`: every parameter is already passed without copying and is
  read-only; write `var x: T` for a parameter the function may change.

---

## 5. Operators (highest precedence first)

| Precedence | Operators | Notes |
|---|---|---|
| 1 | `x(...)` `x.f` `x[i]` `x?.f` | call, field, index/slice, optional field |
| 2 | `**` | power, right-associative: `2 ** 3 ** 2 == 512`; `-2 ** 2 == -4` |
| 3 | `-x` `+x` `~x` | negate, plus, bitwise not |
| 4 | `*` `/` `//` `%` `*%` | `/` always gives a float; `//` and `%` round toward −∞ |
| 5 | `+` `-` `+%` `-%` | `+` also joins txt and lists |
| 6 | `<<` `>>` | shifts (panic if the amount is negative or too big) |
| 7 | `&` | bitwise and |
| 8 | `^` | bitwise xor |
| 9 | `\|` | bitwise or |
| 10 | `??` | default for an optional: `p ?? 0` |
| 11 | `..` `..=` | ranges (in `for` and slices) |
| 12 | `==` `!=` `<` `<=` `>` `>=` `in` `not in` | no chaining (`a < b < c` is an error) |
| 13 | `not` | |
| 14 | `and` | short-circuit |
| 15 | `or` | short-circuit |
| 16 | `a if cond else b` | conditional expression |

**Math like Python:** `7 / 2 == 3.5`, `7 // 2 == 3`, `-7 // 2 == -4`, `-7 % 3 == 2`.

**Wrapping math:** `+` `-` `*` stop the program when a result doesn't fit its type.
For hashes, random number generators and checksums, `+%` `-%` `*%` wrap around
instead (two's complement, like C): `h = (h ^ b) *% 1099511628211`,
`x = x *% 1103515245 +% 12345`, `u8(250) +% 10 == 4`. Integers only.

**Assignment operators:** `=` `+=` `-=` `*=` `/=` `//=` `%=` `&=` `|=` `^=` `<<=` `>>=`.
The result must keep the variable's type (`n /= 2` on an `int` is an error: use `//=`).

**Comparisons work on:** numbers, bools (`==`, `!=`), txt (all, by Unicode order),
lists, dicts, structs, enums, optionals, tuples and `Error` (`==`, `!=`, when their contents
can be compared). Ordering (`<` `<=` `>` `>=`) is for numbers and txt only; compare a
tuple's parts one at a time.

---

## 6. Text (`txt`)

```msr
name = "Dana"
s = "hi {name}, {2 + 3} new"        # interpolation: any expression in {}
t = "literal {{braces}}"            # {{ and }} for braces ("{" and "{}" alone are text too)
m = """several
lines"""
p = r"C:\new\table.txt"             # raw: exactly as written, no escapes, no {interpolation}
doc = r"""{"name": "Dana", "tags": ["a", "b"]}"""   # raw and multi-line: JSON, patterns
```

**Escapes:** `\n` `\t` `\r` `\0` `\\` `\"` `\'` `\u{1F600}`, and `\` at a line end continues it.

**Format specs** `{value:spec}` with spec = `[align][0][width][.precision]`:

| Example | Result |
|---|---|
| `"{3.14159:.2}"` | `3.14` |
| `"[{7:>4}]"` | `[   7]` (numbers align right by default) |
| `"[{name:<6}]"` | `[Dana  ]` (text aligns left by default) |
| `"[{name:^8}]"` | `[  Dana  ]` |
| `"[{42:05}]"` / `"[{-42:06}]"` | `[00042]` / `[-00042]` |

**Operations**

| Write | Result |
|---|---|
| `a + b` | joined text |
| `len(s)` | number of **characters** (`len("שלום") == 4`) |
| `s[0]`, `s[-1]` | one character (as txt) |
| `s[1..4]` | characters 1 to 3 (slices clamp like Python) |
| `s[2..]`, `s[..3]`, `s[-2..]` | from 2 to the end, the first 3, the last 2 (lists too) |
| `"ell" in s` / `not in` | contains |
| `for ch in s:` | each character |
| `s == t`, `s < t` | compare |

**Methods**

| Method | Returns |
|---|---|
| `s.upper()` / `s.lower()` | txt (every letter with a case: `"école".upper() == "ÉCOLE"`) |
| `s.trim()` | txt without surrounding whitespace (shares memory, no copy) |
| `s.contains(x)` | bool |
| `s.starts_with(x)` / `s.ends_with(x)` | bool |
| `s.replace(old, new)` | txt with every `old` replaced |
| `s.repeat(n)` | txt repeated `n` times |

A text is at most 2 GB (longer panics); a txt value itself is 16 bytes.

A txt holds any bytes (a file or network data may not be valid UTF-8). Broken
text still follows one rule everywhere, so `len`, `for`, `s[i]`, slices and
`ord` always agree: each stray byte is a character of its own, and `ord` of
one gives 65533 (U+FFFD, the replacement character). `text.byte_len(s)` counts
bytes.

---

## 7. Control flow

```msr
if x > 10:
    print("big")
elif x > 0:
    print("small")
else:
    print("not positive")

while running:
    ...

for i in 0..10:           # 0 to 9
for i in 1..=10:          # 1 to 10
for i in (10..0).step(-2):  # 10, 8, 6, 4, 2
for i in range(10):       # Python's spelling works too: range(n), range(a, b), range(a, b, step)
for x in [1, 2, 3]:       # list elements
for ch in "שלום":         # characters
for k in ages:            # dict keys, in insertion order

break       continue       pass       ...     # pass and ... do nothing: a placeholder
label = "big" if x > 3 else "small"
```

- Loop variables are read-only.
- `for x in xs` loops over a snapshot: changing `xs` inside the loop doesn't affect it.
  A loop that leaves right after the change (`for k in d: d.remove(k); break`,
  the oldest-entry eviction of a cache) needs no snapshot, so it costs nothing.

**`defer`** runs code when the current block is left — at its end, or by
`return`, `break`, `continue` or an error passed up with `try`:

```msr
fn work():
    print("start")
    defer print("cleanup")        # one line
    defer:                        # or a block
        print("runs before cleanup")
    ...                           # any return from here still runs both
```

- Deferred code runs newest first, before the block's variables are freed,
  and sees variables' values at the moment it runs.
- Inside a loop it runs at the end of every iteration.
- It can't `return`, `raise`, `try`, `break` or `continue` out of itself.

---

## 8. Functions

```msr
fn area(w: float, h: float) -> float:
    return w * h

fn greet(name: txt):              # no return type: returns nothing
    print("hi {name}")

fn reset(var p: Player):          # var parameter: changes the caller's variable
    p.hp = 100

var hero = Player("Amos")
reset(hero)                       # the caller must pass a var variable
```

- Parameters are read-only unless marked `var`.
- A function that returns nothing has no `->` (not `-> none`, `-> None` or
  `-> void`). One that may have no result returns an optional, `-> txt?`, and
  says `return none` (§13).
- `...` stands for a body you'll write later, even in a function that must
  return a value: `fn score(p: Player) -> int: ...` compiles, and calling it
  stops the program with `score isn't written yet`. (`pass` does nothing, so a
  function that must return a value can't have `pass` as its whole body.)
- Top-level variables of the script aren't visible inside functions; share a
  value with `const` or pass it as a parameter.

**Default values and keyword arguments:**

```msr
fn greet(name: txt, greeting: txt = "hello", times: int = 1) -> txt:
    return "{greeting}, {name}".repeat(times)

greet("dana")                        # "hello, dana"
greet("dana", times = 2)             # skip a default by naming the next one
greet(greeting = "yo", name = "amos")
```

- Parameters with defaults come last; `var` parameters can't have one.
- A default is evaluated **at each call** that leaves it out, so
  `fn add(x: int, into: list[int] = [])` gets a fresh list every time (no
  Python-style shared mutable default).
- Positional arguments come before keyword arguments. Works for functions,
  methods and constructors (generic functions: positional only, no defaults yet).

**Generic functions:** leave a parameter's type out and the function works for
any type that fits its body. Each combination of argument types gets its own
compiled copy, as fast as a hand-written one.

```msr
fn add(a, b):            # no types: generic
    return a + b         # return type inferred from the returns

add(1, 2)                # 3        (int)
add(1.5, 2)              # 3.5      (float)
add("a", "b")            # "ab"     (txt)

fn largest(xs):
    var best = xs[0]
    for x in xs:
        if x > best:
            best = x
    return best

fn fact(n) -> int:       # recursive generics need a return type
    ...
```

- A function with untyped parameters infers its return type from its `return`
  statements (no `return value` → returns nothing). Mixing typed and untyped
  parameters is fine: `fn describe(v, label: txt)`.
- A generic function's body is checked for each use; errors point at the body and
  add `while using add(int, txt) here` at the call.
- Methods and interface methods still need parameter types.
- **Type parameters:** when the type can't come from the arguments (it is only in
  the result, or you want to say it), write it: `fn empty[T]() -> list[T]`, called
  `empty[int]()`; several: `fn pair[A, B](a: A, b: B) -> (A, B)`, `pair[int, txt](1, "x")`.
  Every parameter of such a function needs a type, and each set of types gets its
  own copy. `json.decode[Player](j)` is one.
- A `var` argument can't appear twice in the same call (`f(x, x)` is an error).
- A function with a return type must return on every path.

---

## 8b. Lambdas and function values

```msr
double = fn(x: int) => x * 2               # a lambda: fn(params) => expression
print(double(21))                          # 42

fn apply(f: fn(int) -> int, x: int) -> int:
    return f(x)

apply(fn(x) => x + 1, 5)                   # the type of x comes from apply
apply(square, 5)                           # a named function works too

fn make_adder(n: int) -> fn(int) -> int:
    return fn(x) => x + n                  # captures n

nums.map(fn(x) => x * x)                   # list methods taking functions
nums.filter(fn(x) => x % 2 == 0)
nums.any(fn(x) => x > 5)    nums.all(fn(x) => x > 0)
```

- A lambda's body is one expression. Its parameter types come from where it's
  used, or write them: `fn(x: int) => ...`. The result type comes from the body.
- A lambda can fail: `fn(x: int) => try parse(x)` is a `fn(int) -> R!` when
  `parse` returns `R!`. A lambda passed where an `R!` function is wanted is
  one, `try` or not: `http.serve(8080, fn(req) => http.text("hi"))`.
- A lambda **copies** the outside variables it uses when it's made (later changes
  don't affect it) and can't change them.
- Function values can be stored in variables, fields, lists and dicts, passed and
  returned. They print as `<fn>` and can't be compared.
- Generic functions can't be used as values directly; wrap them: `fn(x: int) => add(x, 1)`.
- Inside a method, a lambda can't use `self`'s fields yet: copy them into a variable first.

---

## 9. Lists — `list[T]`

```msr
var xs = [3, 1, 2]
xs.append(5)
print(xs[0], xs[-1], xs[1..3], len(xs))
ys = xs            # a copy (cheap: shared until one side changes)
```

| Operation | Result |
|---|---|
| `xs[i]` / `xs[i] = v` | element (negative counts from the end; panics if out of range) |
| `xs[a..b]` | new list with elements a..b-1 (clamps, never panics) |
| `xs + ys` | joined list |
| `x in xs` / `not in` | membership |
| `xs == ys` | element-by-element equality |
| `len(xs)` / `sum(xs)` | length / total (numbers) |

| Method | Does |
|---|---|
| `xs.append(v)` | add at the end |
| `xs.insert(i, v)` | add at position `i` (clamped) |
| `xs.pop()` / `xs.pop(i)` | remove and return the last / i-th element (panics if empty) |
| `xs.clear()` | remove everything |
| `xs.reverse()` | reverse in place |
| `xs.sort()` | sort in place (numbers or txt) |
| `xs.sort(key=f)` | sort by `f(x)` (numbers or txt); equal keys keep their order |
| `xs.sort(reverse=true)` | largest first (also with `key=`) |
| `sorted(xs)` | a sorted copy (takes `key=` and `reverse=` too); `xs` is unchanged |
| `xs.contains(v)` | bool |
| `xs.map(f)` | new list with `f(x)` for each element |
| `xs.filter(f)` | new list with the elements where `f(x)` is true |
| `xs.any(f)` / `xs.all(f)` | is `f(x)` true for some / every element |

**Comprehensions** build a list from a loop:

```msr
squares = [x * x for x in 0..10]
evens   = [x for x in xs if x % 2 == 0]
pairs   = ["{a}{b}" for a in "xy" for b in 1..=2]    # several for / if clauses
grid    = [[r * 3 + c for c in 0..3] for r in 0..2]
names   = [p.name for p in people if p.age >= 18]
```

The loop variable belongs to the comprehension (it may reuse an outer name).
The element type comes from the elements, or from the expected type
(`xs: list[float] = [n for n in ints]`). `try` works inside.

**Repeating one value:** `[0] * n` (or `n * [0]`) is `[0 for _ in 0..n]`.
Every element is its own copy, so `grid = [[0] * w] * h` gives `h`
independent rows. The value can't contain calls other than constructors
(`[Point(0, 0)] * n` is fine); for anything else write the comprehension.

```msr
people.sort(key=fn(p) => p.age)                       # youngest first
top = sorted(scores, key=fn(s) => s.points, reverse=true)
```

Changing methods need a `var` list. Lists can nest (`list[list[int]]`) and a
struct may hold a list of itself (trees).

---

## 10. Dicts — `dict[K, V]`

- Dicts keep insertion order, and they're safe against keys chosen to
  collide (a classic way to slow servers down): hashing uses a secret random
  seed per run, and a dict that still sees heavy collisions switches itself to
  SipHash. Nothing a program prints depends on the seed.

```msr
var ages = {"amos": 30, "dana": 28}
ages["noa"] = 5            # insert or replace
ages["amos"] += 1          # update (key must exist)
print(ages.get("bob") ?? -1)
for name in ages:
    print("{name}: {ages[name]}")
```

| Operation | Result |
|---|---|
| `d[k]` | value (panics with the key if missing) |
| `d[k] = v` | insert or replace |
| `k in d` / `not in` | key present? |
| `len(d)`, `d == e` | size, equality |
| `for k in d:` | keys in insertion order |

| Method | Returns |
|---|---|
| `d.get(k)` | `V?` (`none` if missing) |
| `d.get(k, default)` | `V`: same as `d.get(k) ?? default` |
| `d.keys()` / `d.values()` | `list[K]` / `list[V]`, insertion order |
| `d.items()` | `list[(K, V)]`, insertion order |
| `d.remove(k)` | `bool`: was it there |
| `d.clear()` | — |
| `d.contains(k)` | bool |

Keys: integer types, txt or bool. Order: insertion order (like Python 3.7+).

**Dict comprehensions:** `{w: len(w) for w in words if len(w) > 3}`.

---

## 10b. Tuples — `(T1, T2, ...)`

```msr
fn divmod(a: int, b: int) -> (int, int):
    return a // b, a % b              # parentheses optional when returning

q, r = divmod(17, 5)                  # unpack into new variables
a, b = b, a                           # swap: the right side is evaluated first
xs[i], xs[j] = xs[j], xs[i]           # also elements and fields
(x, y) = (1, 2)                       # parentheses allowed
for i, name in enumerate(names):      # unpack in loops (and comprehensions)
for (k, v) in ages.items():           # parentheses allowed here too
for x, y in zip(xs, ys):
_, age = pair                         # _ skips an element
```

| Operation | Result |
|---|---|
| `t[0]`, `t[1]` | element (the position must be a literal number) |
| `t == u` | element-by-element equality |
| `t < u` (and `<=`, `>`, `>=`) | the first element that differs decides; `pairs.sort()` sorts that way |
| `print(t)` | `(3, "three")` |

- Tuples can't be changed after they're made (build a new one).
- `a, b = ...` declares new immutable variables, or assigns existing `var`s;
  `var a, b = ...` declares mutable ones.

---

## 11. Structs

```msr
struct Player:
    name: txt
    hp: int = 100                 # default value

    fn heal(amount: int):         # self is implicit
        hp += amount              # changes self -> heal() is "mutating"

    fn is_alive() -> bool:
        return hp > 0

    fn rename(name: txt):
        self.name = name          # self.x when a parameter has the same name

var p = Player("Amos")            # positional
q = Player(name="Dana", hp=50)    # keyword
p.heal(20)                        # needs a var: heal changes the Player
print(p)                          # Player(name="Amos", hp=120)
```

- Structs are values: `b = a` copies; changing `b` never changes `a`. So
  `var n = tree.nodes[i]; n.seen = true` changes only the copy; write it back
  (`tree.nodes[i] = n`) or change it in place (`tree.nodes[i].seen = true`).
  When a changed copy is never used again, the compiler warns: `warning: this
  changes 'n', a copy of tree.nodes[i], and nothing uses 'n' afterwards`.
  The same goes for walking down a tree Python-style (`node =
  node.children[ch]` ... `node.is_word = true`): `node` is a copy, so the
  last change is lost; write a recursive function with a `var` parameter
  (`fn insert(var node: TrieNode, word: txt, i: int)`) instead.
- A changing method called on an element changes it in place:
  `d[k].add(x)`, `xs[i].bump()`, `self.groups[g].push(v)`.
- The compiler works out which methods change the struct; those can only be
  called on `var` values.
- `==` / `!=` compare field by field.
- Recursive types just work: a struct can hold an optional of itself
  (`left: Node?`), and an enum's variant can hold the enum itself
  (`Add(a: Expr, b: Expr)`). The compiler keeps each such field in a
  counted box of its own and frees it. Such a field is replaced whole
  (`n.left = Node(...)`); it can't be changed in place through a `var`
  parameter or a `var` match name. A struct holding itself with no way to
  stop (`next: Node`, not optional) is an error: it would be infinitely large.

```msr
struct Node:
    key: int
    left: Node? = none
    right: Node? = none

fn insert(n: Node?, k: int) -> Node:
    if n:
        if k < n.key:
            return Node(n.key, insert(n.left, k), n.right)
        return Node(n.key, n.left, insert(n.right, k))
    return Node(k)
```

**Generic structs:** type parameters in brackets after the name.

```msr
struct Heap[T]:
    items: list[T] = []

    fn push(x: T):
        items.append(x)
        ...

    fn pop() -> T:
        ...

var h = Heap[int]()                  # say what it holds,
var q: Heap[(int, txt)] = Heap()     # or let the expected type say it,
var b = Box(5)                       # or the arguments (a Box[int])
p = Pair[txt, float]("x", 2.5)       # several: struct Pair[A, B]
```

- Each use with types (`Heap[int]`) is a struct of its own, as fast as one
  written by hand; it prints as `Heap(items=[...])`.
- Inside its own methods, `Heap` alone means the same `Heap[T]`.
- Works across modules: `stack.Stack[int]()`, `from stack import Stack`.

---

## 12. Enums and `match`

```msr
enum Shape:
    Circle(r: float)
    Rect(w: float, h: float)
    Empty

s = Shape.Circle(2.0)             # or Shape.Rect(w=1.0, h=2.0)
e = Shape.Empty

fn area(s: Shape) -> float:
    match s:
        Circle(r): return 3.14 * r * r
        Rect(w, h): return w * h
        Empty: return 0.0
```

**Patterns**

| Pattern | Matches |
|---|---|
| `Circle(r)` / `Shape.Circle(r)` | that variant, naming its data (`_` to skip a value) |
| `Rect:` | that variant, ignoring its data |
| `42`, `-1`, `"quit"`, `true` | that literal (ints, txt, bool — not floats) |
| `1 \| 2 \| 3` | any of them (no names bound) |
| `_` | anything |

**Changing the data inside a variant:** write `var` before a name to change
that value where it is, through the match:

```msr
var vars: dict[txt, Value] = {"xs": Value.List([])}
match vars["xs"]:
    List(var items): items.append(Value.Num(1.0))   # vars["xs"] changes, no copy
    _: pass
```

- The thing matched must be a place you may change (a `var` variable, a
  field or element of one, a field of `self` in a method).
- Inside such a case, use the `var` names, not the variable they come from.
- `var` names need text, a list, a dict, or a struct/enum holding one; for a
  plain number, build a new variant instead (`Count(n + 1)`).

**`match` as a value:** give each case a value on its line.

```msr
fn area(s: Shape) -> float:
    return match s:
        Circle(r): 3.14 * r * r
        Rect(w, h): w * h
        Empty: 0

size = match n:
    0: "none"
    1 | 2: "few"
    _: raise "too many"           # a case can raise instead
```

- It works anywhere a value goes. After `=`, `var x =` and `return` it ends
  the line. Inside brackets the cases sit on the lines below, and the
  brackets go on after them, on a line of their own or on the last case's:

```msr
print(match k:
    1: "one"
    _: "many"
)
label = "k is " + f(match k:
    1: "one"
    _: "many")
```

- The value's type comes from the expected type, else from the first case
  (ints and floats mixed give floats).

- A `match` must handle every variant (or have `_`); duplicates and unreachable
  cases are errors. A match on numbers or txt needs `_`.
- `break` / `continue` / `return` inside a case work as expected.
- Enums print as `Shape.Circle(r=2.0)` and compare with `==`.

---

## 13. Optionals — `T?`

```msr
fn find(name: txt) -> Player?:
    ...
    return none

p = find("Dana")
if p:                      # or: if p != none:
    print(p.hp)            # p is a Player here (and can't be reassigned here)
hp = p?.hp ?? 0            # field if present, else a default
```

| Write | Meaning |
|---|---|
| `x: int? = none` | no value |
| `x = 5` (for an `int?`) | a value (wrapped automatically) |
| `if x:` / `if x != none:` | unwrap inside the block (works on variables) |
| `x == none` / `x != none` | check |
| `x?.field` | the field as an optional |
| `x ?? default` | the value, or the default (evaluated only if needed) |
| `if not x:` | x has no value (the other side of `if x:`) |
| `v if c else none` | a `T?` (either side may be `none`) |

**Narrowing goes further than `if x:`.** The compiler also knows an optional
has a value:

```msr
fn first_name(p: Person?) -> txt:
    if p == none:                  # (or: if not p:) leaves the function...
        return "?"
    return p.name                  # ...so from here on p is a Person

if self.cache != none:             # fields, of self or of a variable
    print(self.cache.size)

var cur = head                     # Node?
while cur != none:                 # (or: while cur:)
    total += cur.value
    cur = cur.next                 # reads cur's value, then changes cur
```

- It lasts until the first statement that could change the optional
  (assigning it, calling a method on what holds it, passing it to a `var`
  parameter); after that, it is an optional again. In `x = x.next` the right
  side still sees the value.
- `p?.x`, `p ?? d` and `p == none` keep meaning the optional.

---

## 14. Errors — `T!`, `raise`, `try`, `except`

```msr
fn parse_digit(s: txt) -> int!:           # can fail
    if len(s) != 1:
        raise "expected one character"   # or: raise Error("...")
    ...
    return 7                              # success

fn total(s: txt) -> int!:
    d = try parse_digit(s)                # on failure: return it to my caller
    return d * 2

n = parse_digit("x") except e:            # handle here
    print("failed: {e}")                  # e.message is the text
    0                                     # the fallback value (last line)

save() except e: print("couldn't save: {e}")   # value not needed

fn check(age: int) -> !:                  # can fail, returns nothing
    if age < 0:
        raise "negative age"

fn register(age: int) -> !:
    try check(age)                        # on its own line: pass the error up
```

- A call that can fail **must** be handled: `try` or `except`. Ignoring it is a compile error.
- Errors compare by their message: `e == Error("negative age")`.
- `x = f() except ...` stores into any place: `xs[i]`, `p.x`, and `d[k]` (a new key is inserted).
- `try` works in functions declared to fail (`-> T!`, `-> !`) and in top-level code /
  `main`, where an unhandled error prints `error: ...` and exits with code 1.
- An `except` block ends with a fallback value, or leaves (`return`, `raise`, `break`, `continue`).
- Inside an expression, `except` takes a fallback value instead of a block:
  in brackets, call arguments, list items, a lambda body, a `return` value
  or after `+=` and friends:
  `print(parse(s) except: 0)`, `total += parse(s) except: 0`,
  `n = (parse(a) except: 0) + (parse(b) except: 0)`,
  `return load(p) except e: "failed: {e}"`. It runs where it stands, in
  order, and only when reached (`ok and (f() except: false)`).
  At the start of a statement (`x = f() except e:`) it still takes a block.
- In a `-> !` function a bare `return` means success.
- `T!` is only allowed as a return type.

---

## 15. Interfaces

```msr
interface Shape:
    fn area() -> float
    fn name() -> txt

struct Circle:
    r: float
    fn area() -> float:
        return 3.14 * r * r
    fn name() -> txt:
        return "circle"

shapes: list[Shape] = [Circle(1.0), Circle(2.0)]   # converted automatically
for s in shapes:
    print(s.name(), s.area())
c = Shape(Circle(3.0))                              # or explicitly
```

- A struct fits when it has every method with the same parameter and return types.
- Methods that change the struct can't be used through an interface, but a
  method may change what it's given: `fn run(var w: World)` in the interface
  and in each struct (`s.run(world)` changes `world`, no copy).
- An interface value holds its own copy of the struct.
- Interfaces have methods only (no fields); they print like the struct inside.

---

## 15a. Operators on your own types

A struct method with Python's name gives an operator its meaning:

```msr
struct Vec:
    x: float
    y: float
    fn __add__(o: Vec) -> Vec:
        return Vec(x + o.x, y + o.y)
    fn __mul__(k: float) -> Vec:
        return Vec(x * k, y * k)
    fn __rmul__(k: float) -> Vec:      # 2.0 * v (the struct on the right)
        return Vec(x * k, y * k)
    fn __str__() -> txt:
        return "<{x}, {y}>"

a = Vec(1.0, 2.0)
print(a + a * 2.0, 3.0 * a)           # <3.0, 6.0> <3.0, 6.0>
var v = a
v += a                                  # v = v + a
```

| Write | Calls |
|---|---|
| `a + b` `a - b` `a * b` `a / b` `a // b` `a % b` `a ** b` | `__add__` `__sub__` `__mul__` `__truediv__` `__floordiv__` `__mod__` `__pow__` |
| `a & b` `a \| b` `a ^ b` `a << b` `a >> b` | `__and__` `__or__` `__xor__` `__lshift__` `__rshift__` |
| `x * a` (a struct only on the right) | `a.__rmul__(x)` (likewise `__radd__`, `__rsub__`...) |
| `-a` `+a` `~a` | `__neg__` `__pos__` `__invert__` |
| `a == b` / `a != b` | `__eq__` / `__ne__`, else `not __eq__`; without either, the fields are compared |
| `a < b` `a <= b` `a > b` `a >= b` | `__lt__` `__le__` `__gt__` `__ge__`; any of them missing comes from `__lt__` |
| `a += b` (any operator) | `a = a + b` |
| `x in a` / `x not in a` | `__contains__` |
| `a[i]` / `a[i] = v` | `__getitem__` / `__setitem__` (a method that changes `a`: `a` must be `var`) |
| `len(a)` | `__len__` |
| `print(a)`, `"{a}"`, `txt(a)` | `__str__` (it must give `txt`) |
| `for x in a:` | `a.__iter__()` if it has one, then `__next__()` (giving `T?`) until `none` |

- The methods are ordinary methods: any parameter and return types, and
  generic functions use them too (`fn add(p, q): return p + q`).
- Inside a list, dict or another struct a value prints with its fields, as
  in Python (where containers show `__repr__`, not `__str__`).
- When a comparison comes from `__lt__` by swapping the sides (`a > b` is
  `b < a`), both sides having side effects is an error rather than a change
  of order: define the method, or compute a side first.

### Generators — `yield`

A function with `yield` in it is a generator: calling it runs nothing yet,
it gives an iterator, and each round of a `for` loop runs the function on
to its next `yield`.

```msr
fn count_up(n: int) -> iter[int]:
    var i = 0
    while i < n:
        yield i
        i += 1

fn evens(xs: list[int]) -> iter[int]:
    for x in xs:
        if x % 2 == 0:
            yield x

for i in count_up(3):
    print(i)                            # 0, then 1, then 2
print([x for x in evens([1, 2, 3, 4])]) # [2, 4]

var g = count_up(2)
print(g.__next__(), g.__next__(), g.__next__())   # 0 1 none
```

- The return type says what it yields: `-> iter[T]`. `return` (with no
  value) ends it early.
- A method can yield too, `fn __iter__() -> iter[T]:`, so `for x in thing`
  works on your own collections. It works on a copy of `self` taken at the
  call.
- `yield` can be in `if`, `while` and `for` (over ranges, lists, dicts, txt
  and other iterators), and an infinite generator is fine: `while true:
  yield ...`.
- Each generator is its own type, so `iter[T]` is written only as a
  generator's return type. To take any iterator, leave the parameter's type
  out (`fn total(it):`).
- Not yet: `yield` inside `match`, `try`/`except`, `defer`, `with arena` or
  `unsafe`; generators with type parameters; `var` parameters.
- It is fast: the variables live in a small struct and the loop calls
  `__next__()` directly (no thread, no heap allocation per value).

---

## 15b. Threads — `spawn` and `wait()`

```msr
fn count_primes(lo: int, hi: int) -> int:
    ...

var parts: list[task[int]] = []
for k in 0..4:
    parts.append(spawn count_primes(k * 5000, (k + 1) * 5000))   # 4 threads
var total = 0
for t in parts:
    total += t.wait()                     # waits for that thread, gives its result
```

- `spawn f(args)` runs a function of yours on a new thread and gives a
  `task[R]` right away (R is f's return type). `t.wait()` waits for it and
  gives the result; waiting again gives the same result.
- If `f` can fail (`-> R!`), the error arrives with `wait()`: handle it
  with `try t.wait()` or `t.wait() except e: ...`.
- `t.done()` says whether the thread has finished, without waiting (a
  server keeps its threads in a list and lets the finished ones go).
- **No data races, nothing to lock:** values are copies, so a thread can't
  change anything another thread sees. Passing a big list to several
  threads doesn't copy it; they all read the same one, and a thread that
  changes its copy gets its own first.
- A task is waited for, at the latest, when the last variable holding it
  goes away, so no thread is left running behind your back. A `spawn` on
  its own line is an error (keep the task and wait for it).
- `spawn` takes a call of a named function (not a method, a function value
  or a C function), without `var` arguments, and can't be used in `with
  arena` or a `defer`.
- A program that spawns keeps the runtime's memory regions per thread and
  makes its reference counts atomic while another thread is running; its
  parts where only one thread runs are about 2-4% slower. Programs without
  `spawn` pay nothing.

### Channels — `channel[T]`

```msr
fn square_all(jobs: channel[int], results: channel[int]):
    for n in jobs:                 # until jobs is closed and empty
        results.send(n * n)

jobs = channel[int]()
results = channel[int]()
workers = [spawn square_all(jobs, results) for _ in 0..3]
for n in 1..11:
    jobs.send(n)
jobs.close()                       # no more jobs: the workers' loops end
for w in workers:
    w.wait()
results.close()
for r in results:
    print(r)
```

| | |
|---|---|
| `channel[T]()` | a new, empty channel of T values |
| `ch.send(v)` | adds a copy of v (never waits; there's no size limit) |
| `ch.recv()` | waits for a value: `T?`, `none` once closed and empty |
| `ch.close()` | no more values; `send` after it panics |
| `for v in ch:` | each value until the channel is closed and empty |

- A channel is shared, not copied: pass it to the threads that use it.
  The values in it are copies, as always.
- A `recv` (or `for v in ch`) that could only wait forever panics instead
  of hanging: nothing queued, not closed, and no other thread running.
  That catches the usual mistake, a sender that finished without
  `close()`.
- `for v in ch` needs a channel variable (or field): `ch = make(); for v in ch:`.

## 16. Modules

```msr
# geometry.msr
const PI = 3.14159
struct Circle:
    r: float
fn area(c: Circle) -> float:
    return PI * c.r * c.r
fn _helper():                 # _name: private to this module
    pass
```

```msr
# main.msr (same folder)
import geometry
import geometry as geo
from geometry import Circle, area
from geometry import area as surface    # rename one name as you import it

c = Circle(2.0)
print(area(c), surface(c), geometry.PI, geo.area(c))
x: geometry.Circle = c
```

- `import name` loads `name.msr` from the importing file's folder.
- `import game.physics` loads `game/physics.msr` and is used as `physics`
  (`import game.physics as phys` to name it). A module is looked for next to
  the file that imports it, then at its project's root (the folder with
  `messer.toml`, so `tests/` can import the project's modules), then in the
  project's packages, then in the standard library.
- `from name import a, b as c` picks names (functions, structs, enums,
  constants, interfaces), renaming any of them with `as`.
- `from name import *` brings in every public name (not the `_private` ones);
  a name defined in your own file wins over an imported one.
- Imported modules may only declare things (no top-level code).
- Each module has its own names: two modules can both define `area`.
- Import cycles and missing modules are reported clearly.

### Projects and packages

```
messer new game          # game/: messer.toml, main.msr, game.msr, tests/game_test.msr
cd game
messer run               # runs the project's main file (messer.toml: main = "main.msr")
messer test              # runs tests/*_test.msr
messer add https://github.com/someone/vec2 --tag v1.0
messer init              # an existing folder becomes a project
```

`messer.toml`:

```toml
[package]
name = "game"
version = "0.1.0"
main = "main.msr"

[dependencies]
vec2 = { git = "https://github.com/someone/vec2", tag = "v1.0" }
mathx = { git = "https://github.com/someone/mathx", branch = "main" }
```

- A package is a git repository that is itself a project: `import vec2` is
  its `vec2.msr`, `import vec2.extra` its `extra.msr`.
- `messer add <git url> [name] [--tag T | --branch B | --rev R]` adds it
  (the name is the URL's last part unless given) and fetches it with its own
  dependencies into `.messer/packages/` (git needs to be installed; add
  `.messer/` to `.gitignore`, which `messer new` and `messer init` do).
- `messer.lock` records the exact commit of every package: keep it in version
  control and every build gets the same code. `messer update [name]` moves
  packages to the newest commit of their tag, branch or default branch;
  `messer remove name` drops one; `messer install` fetches what the lock
  names (`run`, `build` and `test` also fetch missing packages themselves).

---

## 16b. Calling C: `extern fn`

```msr
extern fn sqrt(x: float) -> float                 # a C function with the same name
extern "isnan" fn is_nan(x: float) -> bool        # a different C name
```

- Parameters and results may be numbers, bool or txt (txt arrives as the
  runtime's `msr_txt`); no `var` parameters. The function must be in the C
  library or the runtime. This is how the standard library is built.

---

## 17. Built-in functions

| Function | Does | Example |
|---|---|---|
| `print(a, b, ...)` | print values separated by spaces, then a newline | `print("x =", x)` |
| `input()` / `input(prompt)` | read a line from the keyboard (txt) | `name = input("name? ")` |
| `len(x)` | length of txt (characters), list or dict | `len("abc") == 3` |
| `abs(x)` | absolute value | `abs(-3) == 3` |
| `min(a, b)` / `max(a, b)` | smaller / larger of two numbers | `max(1.5, 2) == 2.0` |
| `min(xs)` / `max(xs)` | smallest / largest element of a list (panics if empty) | `max(["pear", "apple"]) == "pear"` |
| `sum(xs)` | total of a list of numbers | `sum([1, 2]) == 3` |
| `enumerate(xs)` | `list[(int, T)]`: each element (or character of a txt) with its position | `for i, x in enumerate(xs):` |
| `zip(xs, ys)` | `list[(A, B)]`: pairs, as long as the shorter list | `for a, b in zip(xs, ys):` |
| `assert cond` / `assert cond, msg` | panic if `cond` is false (parentheses optional) | `assert n > 0, "n must be positive"` |
| `range(n)` / `range(a, b)` / `range(a, b, step)` | the same as `0..n` / `a..b` / `(a..b).step(step)` | `for i in range(len(xs)):` |
| `sorted(xs)` | a sorted copy (`key=`, `reverse=` as for `sort`) | `sorted(words, key=fn(w) => len(w))` |
| `txt(x)` | any printable value as text | `txt(3.5) == "3.5"` |
| `ord(ch)` / `chr(n)` | a character's Unicode code point / the character of one (panic on more than one character, or an invalid code point) | `ord("a") == 97`, `chr(8364) == "€"` |
| `int(x)` `float(x)` `i8(x)`...`u64(x)` `f32(x)` `f64(x)` | numeric conversion (integers panic if out of range); for text use `text.parse_int(s)` / `text.parse_float(s)` | `int(-3.9) == -3` |
| `Error(msg)` | an error value | `raise Error("bad")` |

Errors point Python habits at the Messer spelling: `s.split(",")` suggests
`text.split(s, ",")`, `args()` suggests `sys.args()`, `int("12")` suggests
`text.parse_int`, `s.strip()` suggests `s.trim()`, `class` suggests `struct`,
`f"..."` says every string already interpolates, `xs[1:3]` suggests `xs[1..3]`,
`x is None` suggests `x == none`, and so on. Text repeats with `*` too:
`"-" * 10` is `"-".repeat(10)`. Format specs accept Python's letters: `{x:.2f}`, `{n:5d}`.

**How values print:** floats print the shortest form that reads back exactly
(`0.1`, `3.0`, `1e+20`); structs print as `Player(name="Amos", hp=100)`; lists as
`[1, 2]`; dicts as `{"a": 1}`; enums as `Shape.Empty`; optionals as the value or
`none`; errors as their message.

---

## 17b. Standard library

`import name` finds `name.msr` next to your file first, then in the standard
library (`lib/` next to the compiler, or the folder `MESSER_LIB` names). The library is written
in Messer itself; read `lib/*.msr` to see exactly what a function does.

### `math`

| Name | Meaning |
|---|---|
| `PI`, `TAU`, `E` | constants |
| `INF`, `NAN` | infinity, not-a-number |
| `sqrt(x)`, `cbrt(x)`, `pow(x, y)`, `exp(x)`, `hypot(x, y)` | powers |
| `log(x)` (natural), `log2(x)`, `log10(x)` | logarithms |
| `floor(x)`, `ceil(x)`, `round(x)`, `trunc(x)` | rounding (return floats; halves round away from zero) |
| `sin cos tan asin acos atan(x)`, `atan2(y, x)` | trigonometry (radians) |
| `radians(deg)`, `degrees(rad)` | conversion |
| `is_nan(x)`, `is_inf(x)` | checks |
| `clamp(x, lo, hi)` | keep x in range (any numbers) |
| `gcd(a, b)`, `lcm(a, b)` | integers |
| `is_close(a, b)` | floats equal up to rounding |

### `text`

| Name | Result |
|---|---|
| `find(s, sub)` | `int?`: first position (characters) |
| `find_from(s, sub, start)` | `int`: position at or after `start`, `-1` if absent |
| `count(s, sub)` | non-overlapping occurrences |
| `split(s, sep)` | `list[txt]` (`sep == ""` splits into characters) |
| `words(s)` | split on whitespace, no empty pieces |
| `lines(s)` | lines without `\n` / `\r\n` |
| `join(parts, sep)` | one txt |
| `reverse(s)` | characters reversed |
| `parse_int(s)` | `int!` (surrounding spaces allowed) |
| `parse_float(s)` | `float!` |
| `is_digit(ch)`, `is_letter(ch)`, `is_space(ch)` | ASCII character tests |
| `byte_len(s)` | bytes in `s` (`len` counts characters): for binary data |

### `fs` (files)

| Name | Result |
|---|---|
| `read(path)` | `txt!`: the whole file |
| `read_lines(path)` | `list[txt]!` |
| `write(path, data)` | `!`: replace (creates the file) |
| `append(path, data)` | `!`: add to the end (creates the file) |
| `remove(path)` | `!` |
| `exists(path)` | `bool` |

Errors read like `can't read 'x.txt': No such file or directory`. A path with a
NUL byte is refused by every file and folder function (the system would cut it
short at the NUL: `"evil.bat\0.txt"` would open `evil.bat`).

### `time`

| Name | Result |
|---|---|
| `now()` | seconds since 1970 (float, sub-second) |
| `since(start)` | seconds since an earlier `now()` |
| `sleep(seconds)` | pause |

### `random`

Each thread has its own generator. `between` and the rest are fast and
repeatable, but someone who sees a few results can work out the rest: for
passwords, keys and session tokens use `token`, `secure_bytes` or
`secure_between`, which come from the system's secure generator (`messer
audit` reports `random.between` for something named like a secret).

| Name | Result |
|---|---|
| `token(n=32)` | `n` secure random bytes as `2n` hex digits: `"9f04c1..."` (sessions, password resets, API keys) |
| `secure_bytes(n)` | `n` secure random bytes |
| `secure_between(lo, hi)` | a whole number from the secure generator, both ends included |
| `seed(n)` | same seed → same sequence (otherwise seeded from the clock) |
| `between(lo, hi)` | whole number, both ends included |
| `float01()` | `0.0 <= x < 1.0` |
| `uniform(lo, hi)` | float in `[lo, hi)` |
| `chance(p)` | `true` with probability `p` |
| `choice(xs)` | random element |
| `shuffle(var xs)` | shuffle a list in place |

### `scan` (reading text piece by piece: parsers, interpreters, config formats)

`scan.new(text)` gives a `Scanner` (keep it in a `var`; pass it on as `var s: Scanner`).
It counts `line` and `col` (both from 1) as it goes.

| Method | Does |
|---|---|
| `done()`, `peek()`, `peek_at(k)`, `next()` | the end? / the next character (`""` at the end) / k ahead / take one |
| `looking_at(t)`, `take(t)`, `expect(t)` | does `t` come next? / take it if so (`bool`) / take it or fail (`!`) |
| `skip_space()`, `skip_blanks()`, `skip_line()` | spaces, tabs and line breaks / without line breaks / to the line's end |
| `read_name()`, `read_digits()`, `read_int()`, `read_number()`, `read_number_text()` | `""` / `none` when there isn't one here |
| `read_string()` | `txt!`: `"..."` or `'...'`, escapes undone |
| `read_while(keep)`, `read_until(t)`, `read_line()`, `rest()` | runs of text |
| `error(msg)` | `"line 3, column 7: msg"` at the current place, to `raise` |
| `save()`, `restore(at)` | come back to a place (to try something) |

`scan.tokenize(text, scan.Rules(ops=[...], comment="#", newlines=false, keywords=[...]))`
gives `list[Token]!`, each with `kind` (`"name"`, `"keyword"`, `"int"`, `"float"`,
`"str"`, `"op"`, `"newline"`, `"end"`), `text`, `line` and `col`. Operators match
longest first (`==` before `=`); anything else fails with its position.

```msr
import scan
from scan import Scanner

fn number_list(var s: Scanner) -> list[int]!:      # "[1, 2, 3]"
    var out: list[int] = []
    try s.expect("[")
    while true:
        s.skip_space()
        n = s.read_int()
        if n == none:
            raise s.error("expected a number")
        out.append(n)
        s.skip_space()
        if s.take("]"):
            return out
        try s.expect(",")
```

### `csv`

| Name | Result |
|---|---|
| `parse(text)`, `parse_with(text, sep)` | `list[list[txt]]!`: rows of fields (quotes, `""`, line breaks inside quotes, `\r\n` all handled) |
| `read(path)`, `write(path, rows)` | from / to a file |
| `records(rows)` | `list[dict[txt, txt]]` keyed by the first row |
| `format(rows)`, `format_row(row)`, `format_row_with(row, sep)`, `quote(field, sep)` | CSV text, quoting only where needed |

```msr
import csv
rows = csv.read("scores.csv") except e:
    print(e)
    return
for r in csv.records(rows):
    print(r["name"], r["score"])
```

### `datetime`

`DateTime(year, month=1, day=1, hour=0, minute=0, second=0, micro=0, offset=0)`:
a clock reading plus how many seconds that clock is ahead of UTC.

| Name | Result |
|---|---|
| `now()`, `utc_now()` | the local / UTC time now |
| `date(y, m, d)` | midnight that day |
| `parse(s)` | `DateTime!` from `"2026-11-27"`, `"2026-11-27 14:05"`, `"2026-11-27T14:05:03.25+02:00"`, `...Z` |
| `from_timestamp(t)`, `from_timestamp_at(t, offset)` | a `time.now()` value on the local clock / a given offset |
| `d.iso()`, `d.date_txt()`, `d.time_txt()` | `"2026-11-27 14:05:03"`, `"2026-11-27"`, `"14:05:03"` |
| `d.format(p)` | strftime codes: `%Y %m %d %H %M %S %y %I %p %b %B %a %A %j %f %z %%` |
| `d.add_seconds(x)`, `add_minutes(n)`, `add_hours(n)` | a moment later (negative: earlier) |
| `d.add_days(n)`, `add_months(n)`, `add_years(n)` | calendar steps (Jan 31 + 1 month = Feb 28/29) |
| `d.weekday()`, `d.day_of_year()` | 0 = Monday; 1 = January 1st |
| `d.timestamp()`, `d.to_local()`, `d.to_utc()`, `d.start_of_day()` | conversions |
| `seconds_between(a, b)`, `days_between(a, b)`, `compare(a, b)` | differences; `compare` gives -1, 0 or 1 |
| `is_leap(y)`, `days_in_month(y, m)`, `days_from_civil(y, m, d)`, `civil_from_days(n)` | the calendar |

```msr
import datetime
now = datetime.now()
print(now.format("%a %d %b %Y, %H:%M"))      # Fri 27 Nov 2026, 14:05
xmas = datetime.parse("2026-12-25") except: now
print("{datetime.days_between(now, xmas)} days to go")
```

### `collections`

| Name | Result |
|---|---|
| `set_of(xs)` / `Set[T]()` | a set (Python's `set`): `add(x)`, `remove(x)` (panics if missing), `discard(x)`, `update(xs)`, `clear()`, `is_empty()`, `to_list()`; `x in s`, `len(s)`, `for x in s` (first-added order), `print(s)`; `a | b`, `a & b`, `a - b`, `a ^ b`, `==`, `a <= b` (subset), `a < b` |
| `Deque[T]()` | a queue for both ends: `push_back(x)`, `push_front(x)`, `pop_front()`, `pop_back()` (panic when empty), `first()`, `last()`, `size()`, `is_empty()`, `clear()`, `to_list()` |
| `count(xs)` | `dict[T, int]`: how often each element appears (Python's `Counter`) |
| `most_common(counts, n)` | `list[(T, int)]`: the n highest, highest first |
| `chunks(xs, n)` | `[[1, 2], [3, 4], [5]]` |
| `windows(xs, n)` | `[[1, 2, 3], [2, 3, 4]]`: every run of n neighbors |
| `flatten(xss)` | one list from a list of lists |
| `unique(xs)` | without repeats, first appearance and order kept |
| `group_by(xs, key)` | `dict[K, list[T]]` by `key(x)` (give the lambda's type: `fn(w: txt) => len(w)`) |
| `index_of(xs, x)` | `int?` |

```msr
import collections
from collections import Deque, set_of
var seen = set_of([start])
if n not in seen:
    seen.add(n)
var q = Deque[int]()
q.push_back(start)
while not q.is_empty():
    u = q.pop_front()
    ...
top = collections.most_common(collections.count(words), 3)
```

### `args` (command-line options, like Python's `argparse`)

| Name | Does |
|---|---|
| `Parser(prog, about="")` | what the program accepts (keep it in a `var`) |
| `p.flag(name, short="", help="")` | an on/off switch: `--verbose`, `-v` (several at once: `-vq`) |
| `p.option(name, short="", help="", default="")` | a value: `--out x`, `--out=x`, `-o x`, `-ox` |
| `p.required(name, short="", help="")` | an option that must be given |
| `p.positional(name, help="")` | a value by position (required, in the order added) |
| `p.rest(name, help="")` | every positional value left over, in `a.rest` |
| `p.parse(sys.args())` | `Args!`; errors say what's wrong (`resize: --mode is required (see --help)`); `--help` / `-h` print `p.help_text()` and end the program |
| `a.get(name)`, `a.flag(name)`, `a.get_int(name)`, `a.get_float(name)`, `a.rest` | the results (`get_int`/`get_float` fail on bad numbers) |

`--` ends the options: what follows is positional even if it starts with `-`.

```msr
import args
import sys

fn main():
    var p = args.Parser("resize", "Resizes images.")
    p.flag("verbose", "v", "say what happens")
    p.option("width", "w", "the new width", "800")
    p.positional("input", "the image to read")
    a = p.parse(sys.args()) except e:
        print(e)
        sys.exit(2)
        return
    width = a.get_int("width") except e:
        print(e)
        return
```
### `regex` (regular expressions; never slow, whatever the input)

| Name | Result |
|---|---|
| `search(p, s)` | `Match?`: the first match anywhere |
| `starts(p, s)`, `full(p, s)` | `Match?`: a match at the start (Python's `re.match`) / covering all of `s` (`re.fullmatch`) |
| `test(p, s)` | `bool`: does it match anywhere |
| `find_all(p, s)`, `matches(p, s)`, `count(p, s)` | every match's text / every `Match` / how many |
| `replace(p, s, repl)` | `\1`..`\99`, `\g<1>`, `\g<name>` in `repl` stand for groups |
| `replace_fn(p, s, f)` | each match replaced by `f(m)` |
| `split(p, s)` | the pieces between matches |
| `escape(s)`, `check(p)` | `s` matched literally / `txt?`: why `p` isn't valid (for patterns users type) |
| `m.group(i)`, `m.get(i)`, `m.named(name)`, `m.groups()`, `m.start(i)`, `m.end(i)` | a match's parts (`get`/`named`: `none` for a group that took no part; positions in characters) |

Syntax: `.`, `[a-z]`, `[^...]`, `\d \w \s` and `\D \W \S` (`\w` includes letters of
every alphabet), `\b \B`, `^ $ \A \Z`, `(...)`, `(?:...)`, `(?P<name>...)` or `(?<name>...)`,
`|`, `* + ? {m} {m,} {m,n}` and their shortest forms `*? +? ?? {m,n}?`, flags `(?i)`
(ignore case), `(?m)` (`^`/`$` at every line), `(?s)` (`.` matches a new line), escapes
`\n \t \xHH \uHHHH \u{...}`. Write patterns as raw strings: `r"(\d+)-(\d+)"`.

```msr
import regex
m = regex.search(r"(?P<y>\d{4})-(?P<mo>\d\d)", "due 2026-11")
if m:
    print(m.named("y"), m.named("mo"))                   # 2026 11
print(regex.replace(r"(\w+)@(\w+)", "ann@home", r"\2:\1"))   # home:ann
```

The engine never backtracks: every search takes time proportional to the
pattern times the text, so no pattern or input can make a program hang
(`(a+)+$` on 20 000 characters: 2 ms; Python's `re` needs a second for 24).
The price is no backreferences (`\1` inside a pattern) and no lookahead or
lookbehind. A bad pattern stops the program with the reason; check patterns
that come from users with `regex.check(p)` first. Compiled patterns are cached
(the last 16 per thread).
### `json`

| Name | Result |
|---|---|
| `parse(s)` | `Json!` (errors say what and where: `json: expected ':' after the key (line 3, column 9)`) |
| `read(path)`, `write(path, v)` | `Json!` from a file / `!` write it indented |
| `dump(v)`, `pretty(v)`, `pretty_with(v, indent)` | compact text / indented two spaces / `indent` spaces |
| `v.get(key)`, `v.at(i)` | the value under a key / at a position; **null when missing**, so chains never fail: `cfg.get("server").get("port")` |
| `v.txt_or(d)`, `v.int_or(d)`, `v.num_or(d)`, `v.bool_or(d)` | the value if it is that kind, else `d` |
| `v.path("server.ports.0")` | `get`/`at` along a dotted path (digits index arrays); null when anything is missing |
| `v.has(key)`, `v.keys()`, `v.size()` | objects keep their key order |
| `v.is_null()`, `is_bool()`, `is_num()`, `is_txt()`, `is_array()`, `is_object()` | what kind of value it is |
| `v.items`, `v.fields` | the elements of an array (`list[Json]`) / an object (`dict[txt, Json]`), to loop over |
| `v.kind` | `json.NULL`, `BOOL`, `NUM`, `STR`, `ARR`, `OBJ` |
| `null()`, `of_bool(b)`, `of_num(x)`, `of_int(n)`, `of_txt(s)`, `array(items)`, `object()`, `object_of(dict)`, `of_txts(xs)`, `of_ints(xs)`, `of_nums(xs)` | making values |
| `v.set(key, x)`, `v.append(x)`, `v.remove(key)` | changing a `var` value |
| `quote(s)` | `s` as a JSON string, quotes and escapes included |
| `encode(v)`, `to_text(v)` | any value as `Json` / as JSON text: numbers, bool, txt, lists, dicts (txt or int keys), optionals (`none`: null) and **your structs** (objects, field by field) |
| `decode[T](j)`, `decode_text[T](s)`, `read_as[T](path)` | `T!` made from JSON: `decode_text[Player](s)`. Fields with a default may be missing; errors say where: `json: at items[1]: missing the field 'name'` |

```msr
import fs
import json
cfg = json.parse(fs.read("config.json") except: "{}") except: json.null()
port = cfg.get("server").get("port").int_or(8080)
for user in cfg.get("users").items:
    print(user.get("name").txt_or("?"))

var out = json.object()
out.set("name", json.of_txt("Dana"))
out.set("scores", json.of_ints([3, 5]))
fs.write("out.json", json.pretty(out)) except e: print(e)
```

```msr
struct Player:
    name: txt
    hp: int = 100
    items: list[txt] = []

text = json.to_text(Player("Dana", items=["sword"]))   # {"name":"Dana","hp":100,"items":["sword"]}
p = json.decode_text[Player](text) except e:
    print(e)
    return
```n
Numbers are floats (as in JavaScript): whole ones print without `.0`, and
`int_or` is exact up to 2^53. Parsing reads the text in place (strings without
escapes share it), so it is faster than Python's `json` (written in C) and uses
about the same memory; writing is about 2× faster than `json.dumps`.

### `os` (folders, file information, other programs)

| Name | Result |
|---|---|
| `list_dir(dir)` | `list[txt]!`: the names in a folder, sorted |
| `walk(dir)` | `list[txt]!`: every file under a folder (paths), sorted |
| `exists(p)`, `is_file(p)`, `is_dir(p)` | `bool` |
| `size(p)` | `int!`: bytes |
| `modified(p)` | `float!`: last change, seconds since 1970 (like `time.now()`) |
| `make_dir(p)`, `make_dirs(p)` | `!`: one folder / with the missing ones above it (fine if it exists) |
| `remove_dir(p)`, `remove_tree(p)` | `!`: an empty folder / a folder and everything in it |
| `rename(src, dst)` | `!`: move or rename (replaces a file at `dst`) |
| `cwd()`, `change_dir(p)` | the current folder / `!` change it |
| `run_args(argv)` | run a program without a shell: `["git", "commit", "-m", msg]`; each argument passed as it is, so text from users can't add commands; its exit code (-1: couldn't start). Refused (-1): an argument with a NUL byte; on Windows, for a `.bat` / `.cmd` file (cmd.exe runs those), an argument with `& \| < > ^ % ! " ( )` |
| `output_args(argv)` | `txt!`: the same, what it printed |
| `run(command)` | run in the shell; its exit code. **Never with text from users** (use `run_args`) |
| `output(command)` | `txt!`: run in the shell, what it printed (same warning) |
| `name()` | `"windows"`, `"linux"`, `"macos"` or `"unix"` |

### `path` (paths as text, no disk access)

| Name | Result |
|---|---|
| `join(a, b)`, `join_all(parts)` | `"data/log.txt"` (an absolute part starts over) |
| `safe_join(folder, p)` | `txt!`: `p` inside `folder`, for a path from outside (a request's path, an upload's name): `safe_join("public", req.path)`; `..`, a drive or stream (`:`) or a NUL byte is an error, and a leading `/` counts as `folder` |
| `name(p)`, `parent(p)` | `"c.txt"` / `"a/b"` for `"a/b/c.txt"` |
| `ext(p)`, `stem(p)` | `".txt"` / `"c"` |
| `with_ext(p, e)` | `with_ext("a/b.txt", ".md") == "a/b.md"` |
| `parts(p)` | `["a", "b", "c.txt"]` |
| `is_absolute(p)` | `/x`, `C:\x`, `C:/x` |
| `normalize(p)` | `"a/./b/../c"` → `"a/c"` |

`\` and `/` both separate parts when reading; `join` writes `/` (Windows accepts it).

### `log` (messages with a level and the time, on stderr)

| Name | Result |
|---|---|
| `debug(msg)`, `info(msg)`, `warn(msg)`, `error(msg)` | `14:05:03 INFO  msg` on stderr; INFO and up, unless the environment variable `LOG_LEVEL` says `debug`, `info`, `warn`, `error` or `off` |
| `Logger(name="", level=INFO, file="", times=true)` | a logger with its own settings and the same four methods; `file` appends to a file instead of stderr; `name` shows as `[name]` |
| `DEBUG`, `INFO`, `WARN`, `ERROR`, `OFF` | the levels (numbers: 10, 20, 30, 40, 100) |
| `level_named(s)` | `int?`: the level for `"debug"`... (or none) |
| `clock(t)` | `"HH:MM:SS"` of a `time.now()` value, local time |

```msr
import log
log.info("listening on port {port}")
db = log.Logger("db", level=log.DEBUG, file="db.log")
db.debug("query took {ms} ms")        # 14:05:03 DEBUG [db] query took 3 ms
```

Modules have no variables of their own (so a program's behavior never depends
on hidden state), which is why the level of the free functions comes from
`LOG_LEVEL` and a `Logger` carries its own.

### `heap` (priority queues on a plain list, like Python's `heapq`)

| Name | Result |
|---|---|
| `push(var h, x)` | add `x` |
| `pop(var h)` | take out the smallest (panics if empty) |
| `peek(h)` | the smallest, left in place |
| `push_pop(var h, x)` | push then pop, in one step |
| `make(var h)` | put any list in heap order (linear time) |

Elements are compared with `<`: numbers, text, and tuples of them (field by
field), so `heap.push(q, (dist, node))` orders by distance first. For the
largest first, push negated keys.

```msr
import heap
var q: list[(int, txt)] = []
heap.push(q, (3, "c"))
heap.push(q, (1, "a"))
cost, name = heap.pop(q)      # 1, "a"
```

### `sys`

| Name | Result |
|---|---|
| `args()` | `list[txt]`: command-line arguments (`messer run file.msr a b` → `["a", "b"]`) |
| `program()` | the program's own path |
| `env(name)` | `txt?` |
| `exit(code)` | stop now with an exit code |

### `url` (taking URLs apart, query strings)

```msr
import url
u = try url.parse("https://example.com:8443/a/b?q=hello%20world#top")
print(u.scheme, u.host, u.port, u.path, u.query["q"])   # https example.com 8443 /a/b hello world
print(u.target(), u.host_port(), u.text())              # /a/b?q=hello%20world  example.com:8443  (the whole URL)
print(url.encode({"q": "a b", "n": "1"}))               # q=a%20b&n=1
```

| Name | Result |
|---|---|
| `parse(s)` | `Url!`: `scheme`, `host` (lower case, IPv6 without brackets), `port` (the scheme's when not given: http 80, https 443), `path` (`"/"` when empty, still %-encoded), `raw_query`, `query` (`dict[txt, txt]`, decoded), `fragment`, `user`. Spaces and control characters are refused |
| `u.target()` / `u.host_port()` / `u.text()` | `"/a/b?q=1"` / `"host:port"` (no port when it's the scheme's) / the whole URL |
| `quote(s, safe="/")` / `unquote(s)` / `unquote_plus(s)` | %-encoding of every byte but letters, digits and `-_.~`; back (`+` is a space with `_plus`) |
| `encode(d)` / `parse_query(q)` | `dict[txt, txt]` ↔ `"a=1&b=2"` |
| `default_port(scheme)` | 80, 443, ... (0 when unknown) |

### `net` (TCP and UDP)

```msr
import net
var c = try net.connect("example.com", 80, timeout=10.0)      # tls=true and port 443: HTTPS
try c.write("GET / HTTP/1.0\r\nHost: example.com\r\n\r\n")
page = try c.read_all()

var s = try net.listen(8080)          # a server; spawn a thread per client
var client = try s.accept()
line = try client.read_line()         # txt?: none once the other side closed
```

| Name | Result |
|---|---|
| `connect(host, port, timeout=30.0, tls=false, verify=true, ca_file="")` | `Conn!` (a name or an address, IPv4 or IPv6). `tls=true` encrypts it: the certificate must be valid for host and signed by a root the system trusts, or by one in `ca_file` (PEM). `verify=false` skips the check (`messer audit` reports it) |
| `c.read()` / `c.read_line()` / `c.read_exactly(n)` / `c.read_all()` | what has arrived (up to 64 KB; `""` once closed) / one line without `\r\n` (`txt?`) / exactly n bytes / everything until the other side closes. Each waits at most `c.timeout` seconds |
| `c.write(data)` / `c.peer()` / `c.close()` | all of data / `"ip:port"` of the other side / close now |
| `c.deadline = time.now() + 10.0` | reads must be done by then, however slowly data comes (0: none, the default) |
| `c.panic_closes(http_500=false)` | on a server's thread for this connection: a panic from then on ends only the thread and closes the connection (after an HTTP 500 when `http_500`) |
| `listen(port, host="", backlog=128, cert_file="", key_file="")` | `Listener!`: port 0 lets the system pick (`s.port()`); host `"127.0.0.1"` listens only to this computer. With a certificate and its key (PEM files) it's a TLS server |
| `s.accept(timeout=0.0, read_timeout=30.0)` | `Conn!`: the next client (timeout 0: wait as long as it takes); a TLS server's handshake gets `read_timeout` |
| `s.port()` / `s.is_open()` / `s.close()` | the port it listens on / false once closed (here or by another thread) / stop listening |
| `udp(port=0, host="")` | `Udp!`: `send_to(data, host, port)`, `receive(timeout=0.0)` → `Packet` (`data`, `host`, `port`), `port()`, `close()` |
| `lookup(host)` | `list[txt]!`: its addresses |

Data is `txt`, any bytes. Every failure is an error saying what happened:
`couldn't find the host 'x'`, `connection refused by 127.0.0.1:9000 (is a
server listening there?)`, `timed out after 10 seconds waiting to read`,
`the connection is closed`, `the certificate for x.com isn't trusted: it has
expired`. TLS is [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 3.6 (TLS 1.2
and 1.3), linked only into programs that use `net`; the trusted roots come from
the Windows certificate store, the system's CA bundle on Linux, or
`/etc/ssl/cert.pem` on macOS (`SSL_CERT_FILE` names another file). A
connection, server or UDP socket closes itself when the last copy of it goes
away (copies share it); `close()` closes it at once, and closing twice is
fine. On Windows the first call loads the system's
network library, so other programs never do. The design:
[docs/NETWORKING.md](NETWORKING.md).

### `http` (requests, and a small server)

```msr
import http
r = try http.get("https://api.github.com/repos/BroJustLeaveMeAlone/messer")
print(r.status, r.header("content-type") ?? "")
info = try r.json()                                  # a json.Json (or json.decode_text[T](r.body))
p = try http.post_json("https://httpbin.org/post", {"name": "Messer"})
q = try http.request("PUT", address, body=data, headers={"Authorization": "Bearer ..."}, timeout=10.0)

fn handle(req: http.Request) -> http.Response!:
    if req.path == "/hello":
        return http.text("hi {req.query.get("name") ?? "you"}")
    return http.not_found()

try http.serve(8080, handle)                         # until the program is stopped
```

| Client | Result |
|---|---|
| `get(url, headers={}, timeout=30.0, verify=true, ca_file="")` / `head` / `delete` | `Response!` |
| `post(url, body, content_type=...)` / `put` / `post_json(url, value)` / `post_form(url, fields)` | `Response!` |
| `request(method, url, body="", headers={}, timeout=30.0, follow=true, verify=true, ca_file="", max_body=100 MB)` | `Response!`: any method |
| `r.status` / `r.reason` / `r.headers` / `r.body` / `r.url` | 200, "OK", names in lower case (repeats joined by `, `), the body, where it ended up |
| `r.ok()` / `r.header(name)` / `r.json()` | 200-299 / `txt?` (any case) / `json.Json!` |

A 404 or a 500 is a response, not an error; errors are for not reaching the
server (the host, the connection, a timeout, a certificate, an answer that
isn't HTTP). Redirects are followed (up to 10; 303, and POST after 301/302,
turn into GET; credentials aren't sent to another host). Bodies may come with
`Content-Length`, chunked or until the connection closes; compressed bodies
aren't asked for. Header names and values with a line break are refused, so
data can't add headers.

| Server | Result |
|---|---|
| `serve(port, handler, host="", max_clients=1000, read_timeout=30.0, max_body=10 MB, cert_file="", key_file="", requests=0, log=false)` | serves until stopped (`requests > 0`: that many, for tests); with a certificate, HTTPS |
| `serve_on(listener, handler, ...)` | the same on a `net.listen(...)` of yours (its port known first); closing the listener stops it |
| `req.method` / `.path` / `.query` / `.raw_query` / `.headers` / `.body` / `.peer` / `.conn` | the request (`path` %-decoded) and the connection it came on |
| `req.header(name)` / `req.json()` / `req.form()` | `txt?` / `json.Json!` / `dict[txt, txt]` |
| `text(body, status=200)` / `html(body)` / `json_response(value)` / `respond(status, body, content_type)` | a `Response` |
| `not_found()` / `redirect(to, status=302)` | a `Response` |

Each connection gets a thread of its own, up to `max_clients` at once (more
wait to be accepted), and stays open between requests. A handler that raises
answers 500 and the server goes on; so does one that panics (an index out of
range...): the panic is printed, that request gets a 500 and its connection
is closed, and what its thread held is not freed. Before a handler sees a
request: paths with a `..` segment, a backslash or a NUL get 400, bodies over
`max_body` get 413, headers over 64 KB get 431, and a client that sends
nothing for `read_timeout` seconds is let go; so is one whose headers take
longer than that in all, however slowly they come (408). Requests that two
programs could read differently are refused with 400 (request smuggling):
`Transfer-Encoding` with `Content-Length`, an encoding other than `chunked`,
a header name with a space or a byte outside letters, digits and
``!#$%&'*+-.^_`|~``, a line that continues the previous header, junk after a
chunk's size. On an HTTPS server each client's TLS handshake runs on its own
thread. A server that stops doesn't wait for idle clients: they're let go
within a second. To serve files from a folder, build the path with
`path.safe_join(folder, req.path)`.

### `websocket` (messages both ways, `ws://` and `wss://`)

```msr
import websocket
var ws = try websocket.connect("wss://echo.websocket.org/")
defer ws.close()
try ws.send("hello")                       # text; send_binary(data) for bytes
m = try ws.receive()                       # Message?: none once the other side closed
if m:
    print(m.data, m.is_binary)

fn chat(socket: websocket.WebSocket, req: http.Request) -> !:
    var ws = socket                        # receive and send change it: a var
    while true:
        m = try ws.receive()
        if m == none:
            return
        try ws.send("you said: " + (m ?? websocket.Message("")).data)

try websocket.serve(8080, chat)            # each client on a thread of its own

fn handle(req: http.Request) -> http.Response!:   # or next to pages, on one http server
    if req.path == "/chat":
        return websocket.upgrade(req, chat)
    return http.html("<p>hello</p>")
```

| Name | Result |
|---|---|
| `connect(url, headers={}, timeout=30.0, verify=true, ca_file="", max_message=16 MB)` | `WebSocket!` |
| `ws.send(text)` / `ws.send_binary(data)` / `ws.ping(data="")` | `!` |
| `ws.receive()` | `Message?!`: `data`, `is_binary`; none once closed. Pings are answered meanwhile |
| `ws.set_timeout(seconds)` / `ws.close(code=1000, reason="")` | how long `receive` waits (0: no limit, the default) / say goodbye and close |
| `upgrade(req, on_socket, max_message=16 MB, origins=[], idle_timeout=0.0)` | in an `http.serve` handler: answers the handshake, runs `on_socket(ws, req)` on that connection's thread, closes the socket; return what it gives. A request that isn't a handshake gets 426; with `origins`, one from a page not listed gets 403. `idle_timeout > 0`: `receive` waits at most that long |
| `serve(port, on_socket, host="", max_clients=1000, handshake_timeout=30.0, max_message=16 MB, cert_file="", key_file="", connections=0, origins=[], idle_timeout=0.0)` | a server of WebSockets only: `upgrade` for every request |
| `serve_on(listener, on_socket, ...)` / `accept_key(key)` | on a `net.listen(...)` of yours / the handshake's answer |

Frames that break the protocol (unmasked from a client, masked from a server,
reserved bits, a control frame over 125 bytes, a message over `max_message`)
close the connection with the matching code and raise. A browser lets any web
page open a WebSocket to any server, with the visitor's cookies: a server
behind a login should give `origins=["https://your.site"]`.

### `base64`

| Name | Result |
|---|---|
| `encode(data)` / `encode_url(data)` | `"aGVsbG8="` / the URL-safe alphabet (`-` `_`), no padding |
| `decode(s)` | `txt!`: either alphabet, padding optional, line breaks and spaces ignored |

### `hash` (fingerprints of data)

| Name | Result |
|---|---|
| `sha256(data)` | 64 hex digits: `hash.sha256("abc")` → `"ba7816bf..."` |
| `sha224` `sha384` `sha512` `sha3_256` `sha3_512` | the other SHA-2 and SHA-3 sizes, as hex |
| `sha256_bytes(data)` / `sha512_bytes(data)` | the raw bytes (32 / 64) |
| `hmac_sha256(key, data)` / `hmac_sha512` | a keyed fingerprint: proves data came from someone with the key (webhooks, signed tokens); `hmac_sha256_bytes` for the raw bytes |
| `md5(data)` / `sha1(data)` | for checksums other systems ask for only: both are broken for security |
| `crc32(data)` | the CRC-32 zip and PNG use, as an int |
| `hex(bytes)` | bytes as lowercase hex digits |

For passwords use `crypto.hash_password` (slow on purpose), not these.

### `crypto` (passwords and encryption)

```msr
stored = crypto.hash_password(pw)             # keep this, never the password
if crypto.check_password(attempt, stored): ...

key = crypto.new_key()                        # 32 random bytes as base64: keep it secret
secret = try crypto.encrypt(key, "message")   # base64 text, safe to store or send
back = try crypto.decrypt(key, secret)        # fails if the key is wrong or secret was changed
```

| Name | Result |
|---|---|
| `hash_password(pw)` | `"pbkdf2-sha256$600000$salt$hash"`: PBKDF2-HMAC-SHA-256, a random salt, 600,000 rounds |
| `check_password(pw, stored)` | `bool`, comparing in constant time |
| `new_key()` | a random 256-bit key as base64 text |
| `key_from_password(pw, salt)` | a key made from a password (store the salt) |
| `encrypt(key, data)` / `decrypt(key, secret)` | `txt!`: AES-256-GCM with a fresh nonce each time; any change to `secret` is detected |
| `equal(a, b)` | the same bytes? in a time that doesn't show where they differ (tokens, signatures) |

### `uuid`

| Name | Result |
|---|---|
| `v4()` | a random UUID: `"3f2b8c1e-9a4d-4f6b-8e2a-1c5d7b9e0f13"` |
| `is_valid(s)` | written as 8-4-4-4-12 hex digits? |

### `bytes` (numbers in binary formats)

```msr
data = bytes.byte(1) + bytes.u32_le(n) + bytes.u16_be(port) + bytes.f64_le(x)
var r = bytes.Reader(data)
kind = try r.byte()
n = try r.u32_le()
rest = try r.take(r.left())
```

| Name | Result |
|---|---|
| `byte(n)`, `u16_le/be(n)`, `u32_le/be(n)`, `u64_le/be(n)` | `n` as 1, 2, 4, 8 bytes (`_le`: least significant first; `_be`: network order) |
| `f32_le/be(x)`, `f64_le/be(x)` | a float as 4 or 8 bytes |
| `Reader(data)` | reads in order: `byte()`, `signed_byte()`, `u16_le()`, `i16_be()`, `u32_le()`, `i32_be()`, `i64_le()`, `f32_le()`, `f64_be()`... (each `!`: fails past the end), `take(n)`, `left()`, `at_end()`, `pos` |

### `term` (the terminal)

| Name | Result |
|---|---|
| `red(s)` `green` `yellow` `blue` `magenta` `cyan` `gray` `bold` `dim` `italic` `underline` | `s` in that style, only when the output is a terminal and `NO_COLOR` isn't set (a file or pipe gets plain text) |
| `rgb(s, r, g, b)` / `style(s, code)` | any color / any ANSI code |
| `size()` | `(columns, rows)`; `(0, 0)` when not a terminal |
| `read_key()` | one key as it's pressed (no Enter, no echo): the character, or `"up"` `"down"` `"left"` `"right"` `"home"` `"end"` `"delete"` `"page_up"` `"page_down"` `"enter"` `"esc"` `"backspace"` `"tab"` `"ctrl+c"`... |
| `write(s)` | `s` with no newline, shown at once |
| `clear()`, `move_to(col, row)`, `hide_cursor()`, `show_cursor()` | screen control |
| `is_terminal()`, `input_is_terminal()`, `colors()` | what the program is connected to |

### `sqlite` (a database in one file)

```msr
db = try sqlite.open("app.db")                     # ":memory:" for one in memory
try db.exec("CREATE TABLE IF NOT EXISTS people (id INTEGER PRIMARY KEY, name TEXT, age INTEGER)")
try db.run("INSERT INTO people (name, age) VALUES (?, ?)", [sqlite.text("Ann"), sqlite.integer(31)])
for row in try db.query("SELECT name, age FROM people WHERE age > ?", [sqlite.integer(30)]):
    print(row.text("name"), row.integer("age"))
people = try sqlite.query_as[Person](db, "SELECT name, age FROM people", [])
db.close()
```

| Name | Result |
|---|---|
| `open(path)` | `Db!`; the file is made if missing |
| `db.exec(sql)` | `!`: SQL without values, one statement or several |
| `db.run(sql, values)` | `int!`: one statement with its `?` values; the rows it changed |
| `db.query(sql, values)` / `db.one(sql, values)` | `list[Row]!` / `Row?!` |
| `sqlite.query_as[T](db, sql, values)` | `list[T]!`: each column fills the field of its name |
| `db.last_id()`, `db.begin()`, `db.commit()`, `db.rollback()`, `db.close()` | |
| `sqlite.integer(n)` `real(x)` `text(s)` `blob(bytes)` `null()` | the values for `?` (a `sqlite.Value`) |
| `row.integer(col)` `real` `text` `blob` `is_null` `get` | a column of a row, by name |

Values always go in through `?`, never pasted into the SQL text: that's what
keeps SQL injection out, and `messer audit` reports SQL built from data.
SQLite 3.54 is built into Messer and linked only into programs that use it.

### `gzip` (compression)

| Name | Result |
|---|---|
| `compress(data, level=6)` | the bytes of a `.gz` file (level 1 fast ... 9 smallest) |
| `decompress(data, max_size=1 GB)` | `txt!`; fails past `max_size`, so a "zip bomb" can't fill memory |
| `deflate` / `inflate`, `zlib_compress` / `zlib_decompress` | raw DEFLATE and the zlib format |
| `adler32(data)` | the zlib checksum (`hash.crc32` is gzip's) |

### `zip` (archives)

```msr
try zip.write("notes.zip", [zip.File("a.txt", "hello"), zip.File("docs/b.md", "# b")])
for f in try zip.read("notes.zip"):
    print(f.name, text.byte_len(f.data))
try zip.extract("notes.zip", "out")
```

| Name | Result |
|---|---|
| `pack(files, level=6)` / `unpack(data)` | archive bytes from `list[zip.File]` and back (each file stored or compressed, whichever is smaller) |
| `read(path)` / `write(path, files)` / `names(data)` | the same with files |
| `extract(path, folder)` | every file written under `folder`; a name that would land outside it (`../`, an absolute path) fails before anything is written |

The compression is Messer's own DEFLATE, read and written the same way as
zlib and every zip tool (tested both ways against Python's `zlib`, `gzip` and
`zipfile`). Archives over 4 GB (ZIP64) and encrypted entries aren't supported.

### `toml` (config files)

```msr
cfg = try toml.read("config.toml")                 # a json.Json
port = cfg.get("server").get("port").int_or(8080)
s = try toml.decode[Settings](text)                # straight into a struct
```

TOML 1.0: tables, `[[arrays of tables]]`, dotted keys, inline tables, all four
kinds of strings, numbers with `_`, `0x` / `0o` / `0b`, `inf` and `nan`.
Values become `json.Json` (so everything in `json` works on them); dates and
times are kept as text. Errors say the line. `read_as[T](path)` reads a file
straight into a struct.

---

### `bigint` (whole numbers of any size)

```python
import bigint
from bigint import BigInt, of
a = try bigint.parse("123456789012345678901234567890")
b = of(2) ** of(100)                 # or of(2).pow(100)
print(a * b, a // of(7), a % of(7))  # // and % round down, as in Python
q, r = a.divmod(of(7))
n = try (a // b).to_int()            # an error if it doesn't fit in an int
print(bigint.factorial(30), bigint.gcd(a, b))
```

| Name | Result |
|---|---|
| `of(n)`, `parse(s)` | a `BigInt` from an int / `BigInt!` from text (sign and `_` allowed) |
| `+ - * // % **`, `-x`, `== < <= > >=` | Python's meaning; `//` and `%` floor |
| `x.divmod(y)`, `x.pow(n)` | `(q, r)` / `x` to an int power |
| `x.to_int()` | `int!` |
| `x.sign()`, `x.abs()`, `x.is_zero()`, `x.is_even()`, `x.digits()` | `-1/0/1`, ..., decimal digits |
| `factorial(n)`, `gcd(a, b)` | |

### `decimal` (exact decimal fractions, for money)

```python
import decimal
from decimal import Decimal, of
price = try decimal.parse("19.99")
total = price * of(3) + try decimal.parse("0.10")   # 60.07 exactly
print(total.round(1), of(1) / of(3))                 # 60.1 0.3333333333333333333333333333
share = total.div(of(7), 2)                          # 8.58
```

| Name | Result |
|---|---|
| `of(n)`, `parse(s)` | a `Decimal` / `Decimal!` from `"12"`, `"-3.50"`, `"1_000.25"` |
| `+ - *`, `-x`, comparisons | exact; the scale is kept (`1.50` prints as `1.50`; `1.50 == 1.5`) |
| `a / b` | 28 significant digits, no trailing zeros |
| `a.div(b, places, half_up=false)` | rounded to `places` digits after the point |
| `x.round(places, half_up=false)` | half to even (banker's) unless `half_up` |
| `x.normalized()`, `x.trunc()`, `x.to_float()`, `x.abs()`, `x.sign()` | `1.500 → 1.5`, the whole part (`BigInt`), ... |
| `total(xs)` | the sum of a list |

### `template` (text with values filled in)

```python
import template
import json
page = try template.compile(r"""<h1>{{ title }}</h1>
{% for item in items %}
<li>{{ loop.index }}. {{ item.name | upper }}{% if item.sold %} (sold){% end %}</li>
{% end %}""")
html = try page.render(json.encode(shop))        # any struct, list or dict, through json
```

| Syntax | Meaning |
|---|---|
| `{{ a.b.c }}`, `{{ xs.0 }}` | a value (missing: empty); `compile` escapes it for HTML, `compile_text` doesn't |
| `{{ x \| upper }}` | filters: `upper lower trim length raw escape default("text") join(", ")` |
| `{% if x %}` `{% elif y %}` `{% else %}` `{% end %}` | false: null, false, 0, `""`, empty; also `not x`, `x == "text"`, `x != 3` |
| `{% for x in xs %}` ... `{% else %}` ... `{% end %}` | `loop.index` (from 1), `index0`, `first`, `last`, `length`; `else` when empty |
| `{# comment #}` | nothing; a line holding only a `{% %}` or `{# #}` tag leaves no blank line |
| `render(src, data)`, `render_html(src, data)` | compile and render in one step |

Write templates as raw strings (`r"..."`): in a normal string `{` starts an interpolation.

### `image` (pictures, PNG)

```python
import image
var img = image.new(320, 200, image.rgb(255, 255, 255))
img.fill_rect(10, 10, 100, 50, image.rgb(200, 30, 30))
img.line(0, 199, 319, 0, image.rgba(0, 0, 255, 128))   # blended: half see-through
img.circle(160, 100, 40, image.rgb(0, 160, 0))
try img.save_png("out.png")
pic = try image.load_png("photo.png")
print(pic.width, image.red(pic.get(0, 0)))
```

| Name | Result |
|---|---|
| `new(w, h, color)`, `Image.px` | a picture; its pixels, row by row (`px[y * width + x]`) |
| `rgb(r, g, b)`, `rgba(r, g, b, a)`, `red green blue alpha(c)` | a color is one int, `0xRRGGBBAA` |
| `get(x, y)`, `set(x, y, c)`, `fill(c)`, `fill_rect`, `line`, `circle`, `draw(src, x, y)` | drawing; `set` blends by alpha |
| `crop(x, y, w, h)`, `scaled(w, h)` | new pictures |
| `to_png()`, `save_png(path)`, `decode_png(bytes)`, `load_png(path)` | PNG: every color type and depth loads (not interlaced); saving writes 8-bit RGBA |
### `window` (a window that shows pictures, with keys and mouse)

```python
import window
import image
var win = try window.open("Bounce", 320, 200, scale=2)   # each pixel 2 x 2 on screen
var img = image.new(320, 200)
while win.is_open():               # reads the keys and mouse: once a frame
    if win.pressed("escape"):
        break
    if win.key("right"): ...
    mx, my = win.mouse()
    img.fill(image.rgb(20, 20, 40))
    win.show(img)
    win.wait_frame(60)             # at most 60 frames a second
win.close()
```

| Name | Result |
|---|---|
| `open(title, w, h, scale=1)` | `Window!`; up to 16 open at once, each with its own keys and mouse |
| `win.is_open()` | false once closed; also takes in what happened since the last frame |
| `win.show(img)` | shows a `w x h` `image.Image` |
| `win.key(name)`, `win.pressed(name)` | held now / pressed since the last frame: `"a".."z" "0".."9" space left right up down escape enter shift ctrl tab backspace` |
| `win.mouse()`, `win.mouse_down(button=1)` | `(x, y)` in picture pixels; 1 left, 2 right, 3 middle |
| `win.wait_frame(fps)`, `win.set_title(t)`, `win.close()` | |

Windows (Win32), Linux (X11) and macOS (AppKit); X11 and AppKit are loaded
when the first window opens, so building needs nothing installed. Both
backends, and `--wasm` (a page in the browser). See `examples/bounce`.
## 18. Panics (bugs that stop the program, exit code 101)

| Message | Cause |
|---|---|
| `integer overflow in +` (`-`, `*`, `//`) | result doesn't fit the type (only without `--release`); use `+%` `-%` `*%` where wrapping around is what you want |
| `division by zero` / `modulo by zero` | integer `/`, `//` or `%` by 0 |
| `index N is out of range (length L)` | list or txt index |
| `key not found: "k"` | `d[k]` with a missing key |
| `pop() from an empty list` | |
| `N doesn't fit in u8` (etc.) | explicit conversion out of range |
| `negative exponent in ** on integers; use floats` | |
| `shift amount out of range` | |
| `range step can't be 0` | `(a..b).step(0)` |
| `random range is empty` | `random.between(lo, hi)` with `hi < lo` |
| `assertion failed: msg` | `assert` (`assert false, msg` always stops, and ends a path like `return`) |
| `assertion failed: f isn't written yet (its body is ...)` | calling a stub, `fn f() -> T: ...` |
| `nan (not a number) can't be converted to i64` | `int(x)` where `x` is NaN |
| `stack overflow: the recursion is too deep (or never ends)` | runaway recursion (programs get a 64 MB stack) |
| `invalid memory access` | a bad pointer inside `unsafe` |

Every panic also prints where it happened and the calls that led there
(`at program.msr:12 in parse`, `called from program.msr:30 in main`; only the
line with `--release`). Whatever the program printed before a panic is always
kept.

`assert a == b` (also `!=`, `<`, `<=`, `>`, `>=`) without a message says
the condition and the values of its sides when it fails:

```
panic: assertion failed: add(2, 2) == 5
  left:  4
  at calc_test.msr:9 in test_add
```

(a side that's a literal isn't repeated; a side that calls something is
evaluated once, as usual).

**Float division by zero doesn't panic:** `1.0 / 0.0` is `inf`, as in IEEE
754 (integer division by zero does panic).

## 18a. Debugging with gdb, lldb or VS Code (`--debug`)

`messer build app.msr --debug` makes an executable a debugger understands:
every line of the generated C says which `.msr` line it came from, and it is
built with `-g` and no optimization. Breakpoints, stepping and backtraces
then use your `.msr` file and its line numbers.

``
messer build app.msr --debug
gdb ./app
(gdb) break app.msr:12          # stop at line 12
(gdb) run
(gdb) bt                        # the calls that led here, with .msr lines
(gdb) next                      # the next line; step goes into calls
(gdb) print v_total             # a variable: its name with v_ in front
(gdb) info locals
``

- A variable `total` is `v_total`, a function `area` is `fn_area`, a
  method `Circle.area` is `S_Circle__area`.
- An unwrapped optional (`if p:`) is `v_p__N`; `info locals` lists them.
- In VS Code, the C/C++ extension's debugger (`cppdbg`) works the same way:
  point `program` at the executable and set breakpoints in the `.msr` file.
- `--debug` works through C, not with `--native`. It doesn't keep the
  build cache (each build is fresh).

---
## 19. Testing your programs (`messer test`)

**Test functions.** Write functions named `test_...` that take nothing (and
return nothing, or `-> !`), and use `assert` in them:

```python
# calc_test.msr
from calc import add, safe_div

fn test_add():
    assert add(2, 2) == 4

fn test_div_by_zero() -> !:
    x = safe_div(1, 0) except: -1
    assert x == -1
```

```
messer test                    # every test_*.msr / *_test.msr under this folder
messer test calc_test.msr      # one file
messer test tests div          # a folder, only tests whose name has "div"
messer test --native           # with the native backend
```

Each test runs in a process of its own, so a panic or crash fails that test
and the others still run. A failing test shows what it printed, the panic or
error, and the stack trace; an error (`T!`) that gets out of a `-> !` test
fails it too. `main` and top-level code don't run. The exit code is 1 if any
test failed.

With a bug in `add`:

```
FAIL  calc_test.msr: test_add
    panic:
      | panic: assertion failed: add(2, 2) == 4
      |   left:  5
      |   at calc_test.msr:5 in test_add
ok    calc_test.msr: test_div_by_zero

1/2 tests passed
```

**Programs with expected output.** A file without test functions is run as a
program and checked against comments in it; `messer test dir` checks every
`.msr` file in `dir`:

| Comment | Meaning |
|---|---|
| `# expect: text` | next line of expected output (in order) |
| `# expect-error: text` | compiling must fail with an error containing `text` |
| `# expect-warning: text` | compiling must warn with `text` (and still succeed) |
| `# expect-panic: text` | must panic (exit 101) with `text` on stderr |
| `# expect-exit: N` | must exit with code `N` |
| `# expect-stderr: text` | stderr must contain `text` |
| `# expect-explain: text` | the `--explain` report must contain `text` |

A test also fails if the program leaks memory.

---

## 20. Memory (what the compiler does for you)

- Numbers, bools, optionals and structs of them live on the stack.
- txt, lists and dicts are reference counted; **the compiler** inserts every
  retain/release. Temporaries are freed at the end of their statement, variables
  at the end of their block, and `return` / `break` / `continue` / `try` free
  everything they leave.
- Copies are cheap: lists and dicts share memory until one side changes
  (copy on write), so values never change behind your back.
- You never write `free`, and there is no garbage collector.
- **Moves:** when a variable's value is stored somewhere (another variable, a
  list, a struct, a `return`) at its **last use**, or right before the variable
  gets a new value, the value is moved: no copy, no reference counting. So
  `return out`, `Person(name, tags)` and `parts.append(cur)` followed by
  `cur = ""` cost nothing extra. A use that is the last one on its branch
  counts too: in `if key in d: d[key] += 1` / `else: d[key] = 1`, the new key
  is handed to the dict, and `d[key] = (d.get(key) ?? 0) + 1` may read `key`
  before handing it over.
- **Borrowing:** a variable that reads part of another one (`w = words[i]`,
  `n = p.name`, `first = people[0]`) reads it in place, with no reference
  count at all, as long as nothing changes that other variable while the new
  one is still used. The same goes for `for x in xs` when the loop body never
  changes `xs`, or leaves the loop right after changing it (no snapshot of
  the list or dict; changing `self.log` doesn't count as changing
  `self.items`), and for `d[k] = v` (the dict keeps
  its own copy of `k` only when `k` is a new key). `messer explain` lists
  what was borrowed. Together with moves, a loop like
  `w = vocab[i]; counts[w] = (counts.get(w) ?? 0) + 1` changes no reference
  counts at all.
- **Functions that keep a parameter** (store it in a struct or list, or
  return it) get it handed over: a temporary or a variable at its last use
  moves straight in (`make(name, tags)` then `Person(name, tags)` inside costs
  nothing), and the function frees it if it doesn't keep it after all. Methods
  too (`bag.add(item)`), except the ones an interface names, which are called
  one fixed way. A function you use as a value (`f = make`) keeps this too:
  calls through the value go through a small wrapper that lends instead. Other parameters are borrowed, as before. `messer explain`
  lists kept parameters.
- **`messer explain` says why** when it couldn't avoid a reference: `'n' has
  its own reference instead of borrowing: 'p' changes at line 12 while 'n' is
  in use`, or `'key' is built on the heap, not the stack: line 20 keeps it`.
  Change that line (or read the value later) and the copy goes away.
- **`for i, x in enumerate(xs)`** over a list variable or field loops over the
  list itself and counts `i` (no list of pairs, no copies of the elements).
- **`match` reads in place:** matching a parameter, an immutable variable, or
  a place no case changes doesn't copy the value; its names borrow from it.
  `messer explain` says when a match had to copy, and why.
- **Text and number lists that are only read live on the stack:** an
  f-string, `a + b` of text, `txt(x)`, or a list of numbers like
  `[i - 1, i, i + 1]` that you only look at (loop over it, index it, `sum` it,
  compare it, pass it to a function that only reads it) gets no heap memory
  at all. More on text:
- An f-string you only look at
  (print it, compare it, check `len`/`contains`/`starts_with`, look it up with
  `d[k]`, `d.get(k)` or `k in d`, or pass it to a function that only does those
  things with it) is built in a buffer on the stack: no allocation, no
  counting. `key = "{x},{y}"` then `if key in seen:` costs nothing on the heap.
  Text longer than 120 bytes, or text that's stored, returned, captured or used
  in a `defer`, is built on the heap as before.
- **Constant lists are built once:** `[1, 2, 3]` or `["n", "e", "s", "w"]` made
  only of literals is static data in the program, so a loop that uses one
  doesn't build it again on every pass. Changing a variable that holds it
  copies it first, like any shared list.
- **`text.split` pieces** share the original text's memory (no copying); all
  the pieces are counted at once, and freeing the list of pieces releases the
  original once, not once per piece.
- **Take, change, put back:** `var l = d.get(k) ?? []` (any default, e.g. `?? Stats()`), then changes to `l`,
  then `d[k] = l` (also with `d[k]`, `xs[i]` or `p.field`) changes the list in
  place instead of copying it, when nothing between reads `d` or leaves early
  (`return`, `raise`, `break`...): `l` takes the value out and puts it back.
  Otherwise it is copied on the first change, as before.
- **Trees update without copying:** in `n.left = insert(n.left, k)` the
  child moves out of `n.left` (it is replaced right after); `var n = node`
  inside `if node:` moves the value out when `node` isn't used again; and
  `root = insert(root, k)` hands `root` over, even in a loop. A tree that is
  also held elsewhere is copied where it changes, as always.
- **Text positions are characters, at byte speed for ASCII:** every text
  buffer remembers whether it's all ASCII, so `len`, `s[i]` and slices are
  O(1) for ASCII text; for other text they walk from the start. The `text`
  library's `split`, `count` and `lines` work in bytes and stay linear on any
  text.
- **Lists of small structs are stored by field:** a `list[S]` whose struct has
  only numbers and bools, and whose elements you use field by field
  (`ps[i].x += ps[i].vx`), is stored as one array per field
  ("struct-of-arrays") when most of those uses are in loops that go through
  the list one index at a time. Loops then read only the fields they use and
  can use SIMD; everything else (printing, `==`, methods, slices, `pop`...)
  works as usual. Lists used in pairs (`bs[i].x - bs[j].x`) keep the
  ordinary layout, which is faster there. `--explain` says which and why.
- **Struct fields are packed:** the compiler orders fields in memory to avoid
  padding (`{bool, int, bool, i32, u8}`: 32 → 16 bytes). Printing,
  constructors and `==` still follow your declaration. Structs used through
  `ptr[T]` in `unsafe` code keep the declared order (for C).
- **Loops over lists check bounds once:** in `for i in a..b`, every `xs[i]`,
  `xs[i + 1]`, `xs[i - 1]` is checked by one test before the loop when the
  lists can't change length inside it; then the loop runs without
  per-element checks, and the C compiler can use SIMD on it. If the test
  fails, the ordinary loop runs and stops with the usual panic at the same
  step. `messer explain` lists these loops.
- **`s += x` on text** grows the text in place when nothing else shares it, so
  building a long text in a loop is linear (2 million appends: ~30 ms).
- **Regions for loops, automatically:** when nothing a loop iteration
  allocates outlives the iteration (it only changes numbers outside the loop,
  or nothing), each iteration gets its own region: allocations are pointer
  bumps and are freed together at the end of the iteration. A loop that
  stores text, lists or dicts into variables from outside it (appending to an
  outside list, assigning an outside text, a `var` argument, a method that
  changes `self`), returns them, or uses `raise`/`try` keeps normal memory
  management. Each iteration takes at most 256 KB from its region; anything
  beyond that is managed normally, so a long iteration can't pile up memory.
  Typical text-processing loops run about 30% faster. `messer explain` lists
  the loops that got one.

**`with arena`** (opt in): everything allocated inside the block, including by
the functions it calls, comes from one memory region that's freed in one go
when the block ends. Allocation is a pointer bump and freeing is nearly free,
which helps loops that build and throw away lots of text or lists.

```
for path in files:
    with arena:
        content = fs.read(path) except: ""
        words = text.words(content)
        total += len(words)          # an int can leave the block
```

The compiler stops anything from outliving the block:

- You can't store a managed value (txt, list, dict...) in a variable from
  outside the block, append it to an outside list, or `return` it from inside.
- `raise` and `try` aren't allowed inside (the error would be freed); use `except`.
- A channel from outside the block can't be sent a value that holds memory,
  or be passed to a function (which could send one): the channel would keep
  it after the block freed it. Channels of numbers are fine, and so is a
  channel made inside the block.
- Numbers, bools and plain structs of them can leave freely, and outside values
  can be read. Arenas can be nested; `break`, `continue`, `return` and `defer`
  work as usual.

---

## 20a. `unsafe`: raw memory and no safety checks

Inside an `unsafe:` block you take over from the compiler:

```msr
extern "memset" fn c_memset(p: ptr[u8], value: i32, n: u64) -> ptr[u8]

unsafe:
    buf = alloc[u8](4096)        # zeroed raw memory: a ptr[u8]
    defer free(buf)              # nobody frees it for you
    c_memset(buf, 7, 4096)       # pass buffers to C
    buf[0] = 255                 # read and write with p[i], no bounds check
    pts = alloc[Point](10)       # structs of numbers work too
    pts[3].x = 5
    free(pts)
```

| Inside `unsafe:` | |
|---|---|
| `alloc[T](n)` | `n` zeroed values of `T` (numbers, bools, structs of them) → `ptr[T]` |
| `free(p)` | Give the memory back. Freeing twice or using it after is your bug. |
| `p[i]`, `p[i] = v`, `p[i].field` | Raw access: no bounds check. |
| `xs[i]` on lists | No bounds check (negative indexes still count from the end). |
| `+ - *` on integers, unary `-` | No overflow check: wraps around (`i8`: `100 * 2 == -56`). |

The rules that keep it contained:

- `ptr[T]` values exist only inside `unsafe:` blocks: they can't be returned,
  stored in struct fields, lists, dicts, tuples or optionals, passed to Messer
  functions, or captured by lambdas. Only `extern fn` can take or return them.
- `unsafe` covers only the code written inside the block: functions it calls
  and lambdas it makes are checked as usual.
- Lists are still copied on write; text and lists are still freed for you.
- Speed: removing overflow checks matters in normal builds (an indexing loop:
  1.78 s → 1.39 s); in `--release` builds overflow checks are already off, and
  gcc makes bounds checks nearly free (1.10 s either way). Use `unsafe` for raw
  memory and C interop first, speed second.

---

## 20b. `--explain`: what did the compiler decide?

`messer explain file.msr` (or `messer build file.msr --explain`) lists the
decisions that affect speed and memory, line by line, then a summary
(from `examples/explain_demo.msr`, shortened):

```
explain_demo.msr:14: 'out' moved (its last use): no copy, no reference count change
explain_demo.msr:16: const TABLE computed at compile time: a list of 256 items, filled in before main
explain_demo.msr:20: loop reads its list in place (the body doesn't change it): no snapshot, no reference count
explain_demo.msr:21: txt += in a loop: appends in place while the text isn't shared (no copy per step)
explain_demo.msr:22: 's' moved (its last use): no copy, no reference count change
explain_demo.msr:24: Circle boxed as Shape: one heap copy; its methods are called through a vtable
explain_demo.msr:25: loop reads its list in place (the body doesn't change it): no snapshot, no reference count
explain_demo.msr:25: loop: each iteration gets its own memory region (allocations are pointer bumps, freed together)
explain_demo.msr:26: Shape.area(): dynamic call through a vtable (can't be inlined)
explain_demo.msr:28: 'names' shared (+1 reference; used again later); a write to either side copies first
explain_demo.msr:30: closure: copies 'rate' into a heap environment (one allocation)

summary: 2 moved, 2 borrowed, 1 shared, 1 boxed, 1 closures, 1 vtable calls, 1 loops with regions; integer overflow checks on (use --release to turn them off)
```

It reports moves and shares (with the reason a value couldn't be moved),
interface boxing and vtable calls, closures, `with arena` blocks, loops that
got a region, specialized
copies of generic functions, and constants computed at compile time. The
standard library is left out.

## 20c. `--native`: the native backend (phase 6, in progress)

```bash
messer run fib.msr --native              # assemble with NASM instead of compiling C
messer build fib.msr --native --release  # no overflow checks
messer build fib.msr --native --emit-asm # keep fib.asm to read
```

Messer turns the program into x86-64 assembly itself, assembles it with NASM
and links it with the prebuilt runtime. Programs behave exactly as with the C
backend: same output, same panic messages and lines, same overflow checks.
It runs on x86-64 processors: Windows (the download brings NASM), Linux and
Intel Macs (`sudo apt install nasm`, `brew install nasm`). On ARM (Apple
silicon, ARM Linux) `--native` says so, and the usual build makes ARM code.

**What it compiles:** the whole language: every test program, example and library module builds with `--native` and prints the same output as the C backend. In detail: `int`, `float`, `bool`, the sized numbers `i8`-`u64` and `f32` (checked the same way, wrapping in `--release` and `unsafe:`), and `txt` (concatenation,
`+=`, comparisons, `in`, `len`, `s[i]`, `s[a..b]`, the text methods, f-strings,
`txt(x)`, `for c in s`); lists of numbers, bools, text or lists (literals,
comprehensions, `xs[i]`, `xs[i] = v`, `xs[a..b]`, `+`, `==`, `in`,
`append`/`insert`/`pop`/`clear`/`reverse`/`sort`/`sum`, `sort(key=, reverse=)`, `sorted()`, `[0] * n`, `for x in xs`,
`var` list parameters); `var` parameters of every type, numbers included; `unsafe:` raw memory (`alloc[T](n)`, `free(p)`, `p[i]` for numbers, bools and structs of them, pointers passed to C functions); structs whose fields are any of these or other
structs (constructors with defaults and keyword arguments, fields read and
assigned at any depth like `bag.items[0].qty += 1`, methods that change the
struct or not, `==`/`!=`, printing, lists of structs, structs holding lists
of themselves, struct parameters, `var` struct parameters and results); dicts with `int`,
`bool` or `txt` keys and any of these as values (literals, comprehensions,
`d[k]`, `d[k] = v`, `d[k] += v`, nested like `d[k][i] = v`, `in`, `==`,
`len`, `keys`/`values`/`remove`/`clear`/`contains`, `for k in d`, and
`d.get(k)`); enums with or without data (`Shape.Circle(2.0)`, `Color.Red`,
`==`, printing, enums in lists, dicts and fields, enums holding lists of
themselves) and `match` on enums, ints, bools and text (bindings, `_`,
`A | B`, literal patterns, `match` as a value); optionals of any of these (`none`, `if p:`
unwrapping and the wider narrowing, `?.`, `??`, `== none`, `T?` parameters, fields and results);
errors (`T!` and `!` functions and methods, `raise` with text or `Error(...)`,
`try` anywhere in an expression, `except` with or without a name, with a
fallback value or leaving with `return`/`break`/`continue`/`raise`,
`e.message`, `list[Error]`, `fn main() -> !`); tuples of any of these (`(a, b)`,
`t[0]`, `return a, b`, unpacking and swaps like `a, b = b, a`, `==`,
printing, tuples in lists, dicts, fields and optionals, `for i, x in
enumerate(xs)`, `zip(xs, ys)`, `d.items()`); lambdas and function values
(closures that copy the variables they use, named functions as values,
functions in fields, lists, dicts and tuples, functions returning
functions, `map`/`filter`/`any`/`all`); `defer` (run when the block is left by
falling off its end, `break`, `continue`, `return` or an error); interfaces (structs boxed as interface values,
method calls through them, interface values in lists, dicts, fields,
optionals and tuples); functions (recursion, text and list parameters and results,
default and keyword arguments, `fn main() -> int`); `if`/`elif`/`else`,
`while`, `for` over ranges (with `..=` and `.step()`), `break`, `continue`;
every operator on those types; `const`; `unsafe:` blocks; `print` with
interpolation and format specs (`"{x:>8.2}"`); `abs`, `min`, `max`,
`assert`, `int()`/`float()`, and the whole standard library (`math`, `text`, `fs`, `random`, `sys`, `time`, `heap`, `log`, `os`, `path`, `json`, `collections`, `datetime`, `csv`, `scan`, `regex`, `args`, `window`).

**Not yet:** passing a `ptr[S]` to C when `S` has fields narrower than 8 bytes
(C would lay them out differently), and `txt` parameters or results of your own
`extern` C functions (the standard library's work). Using one
stops the build with a clear message (`the native backend can't compile values
of type dict[txt, int] yet (app.msr:3)`).
Build without `--native` for those programs.

**Speed:** about 0.96× the time of plain C on average over the 10 benchmarks
(measured 2026-11-28); making and freeing many small lists
(binarytrees) and building text are faster than plain C, recursion-heavy fib
(1.8×) and field-by-field particles (1.3×, no struct-of-arrays layout natively)
are slower. Locals live in registers, chosen by how often they are
used inside loops, and locals whose lifetimes don't overlap (the variables of
loops that follow one another) take turns in the same register. Arithmetic
is computed straight into the variable's register. Text, lists and structs
stay in memory, but a borrowed one (a parameter, `self`, the `x` of
`for x in xs`, a matched value) keeps its address in a register, and
`return Shape.Circle(r)` writes the result straight into the caller's.
A `for i in a..b` loop, or a `while i < n:` loop that ends
with `i += step`, whose lists are only indexed in its body (not resized,
replaced or shared there) checks them once before the loop and then reads
`xs[i]` and `ps[i].x` with a single instruction (a loop that only sets
float elements, or int elements with `--release`, from elements at `i`,
constants and unchanged variables does two elements per instruction); if a check fails, the
ordinary loop runs, with its checks and the same panics. Loops get a memory
region per iteration exactly as with the C backend (§20). The dict is one
generic table for every key type (text and int keys are compared inline);
storing with a text key (`d[k] = v`, `d[w] = (d.get(w) ?? 0) + 1`) takes a
short path for the usual case, about as fast as the C backend.
A small function called inside a loop (or a very small one called
anywhere) has its body put in place of the call. That includes methods
called on `self` from the same struct, functions that can fail (`raise`
and `try` inside work as usual), and ones that return text, lists or enums;
not ones with `defer`, `except`, lambdas or locals that own text or lists.
Calls inside a `raise` message stay calls. A text, list or enum variable
used only inside one `if` branch or `match` case (not in a loop) is set up
and released there, so a call that takes another case doesn't pay for it.
The same goes for the registers a branch or case uses: a function saves and
restores only the ones the path it takes needs, and clears only the
scratch space that path uses. `return f(...)` (or `return try f(...)`)
of text, a list or an enum hands `f` the place the caller wants the result,
so nothing is copied on the way back. Looking up a text key in a dict
(`d.get(k)`, `k in d`, `d[k]`) takes a short path that calls nothing else.
`if x:` on an optional is one compare and a jump, and right after
`x = d.get(k)` not even that.
In a loop, two lines in a row that change neighbouring float
fields the same way (`p.vx -= dx * m` then `p.vy -= dy * m`) run as one
instruction, with the same results; a loop nested in another over the same
list, with the same end, doesn't check the list again, and if it starts at
the outer index (`for j in (i + 1)..n`) it finds its first element from the
outer one. Writing the end as an unchanging variable (`n = len(xs)`, then
`for i in 0..n`) lets the loop compare with it directly.
A float variable read for the last time lends its register: `mj = m * mag`
reuses `mag`'s, and `p.vz -= dz * mj` multiplies in `mj`'s, so short-lived
temporaries like these cost no copies. The results are the same bits.
Spreading one float across both halves of a pair (`dx * mj, dy * mj`) or
taking the second half of a pair out is one instruction, not two.
Loops are tidied before code is made: a tiny loop with constant bounds
(`for dr in -1..2:`) whose body only assigns becomes one copy per value; a
value the loop doesn't change (`(r + dr) % h`, a row `g[r]`, `len(xs)`) is
computed once before it; a value written twice in a body is computed once.
Nothing moves that could panic sooner or out of order (see `MESSER_NO_HOIST=1`
to compare). Boxed fields (`left: Node?`) are read and counted inline.
The C backend stays the default.

## 20d. `--wasm`: WebAssembly

```bash
messer build app.msr --wasm            # app.wasm
messer run app.msr --wasm -- a b       # build it and run it with Node.js
messer test tests --wasm               # the tests, as WebAssembly
node runtime/messer_wasi.mjs app.wasm  # run one yourself (Node.js 24 or newer: 22's WASI can crash)
wasmtime --dir=. app.wasm              # or with wasmtime
```

The program goes through C, as usual, to clang targeting WASI (preview 1):
one `.wasm` file that runs the same on every system and in any WASI runtime.
It reads its arguments, the environment, stdin and files (those the runtime
lets it see: `messer run` gives it the current folder and, by absolute path,
the whole disk), prints, and exits with its exit code. Panics, overflow checks
and the leak check work as in other builds; a trap (the 64 MB stack running
out, a bad pointer in `unsafe:`) prints `panic:` and exits with 101.

**What you need:** clang with the wasm32 target, `wasm-ld`, and wasi-libc.
On Debian and Ubuntu: `sudo apt install clang lld wasi-libc libclang-rt-dev-wasm32`
(Messer finds them by itself). Elsewhere, and for programs that `spawn`: the
WASI SDK (github.com/WebAssembly/wasi-sdk), with `WASI_SDK_PATH` set to where
it is (its C library has a build for threads). `MESSER_WASM_CC` names another
compiler; `MESSER_WASM_RUN` another runner for `messer run --wasm` and
`messer test --wasm` (it gets the `.wasm` file and the arguments), e.g.
`wasmtime`. Programs that use `crypto`, `hash`, `sqlite` or `net` link
Messer's libraries built as WebAssembly (`make wasm-libs`; the downloads have
them).

**Threads:** `spawn`, channels and the rest work, on memory the threads share
(wasi-threads), which `node runtime/messer_wasi.mjs` provides. Built with the
WASI SDK, a panic in a server's request costs only that request (a 500, and
the server goes on), as in other builds; with a C library that has no
`setjmp`, it ends the whole program.

**What WASI lacks, Messer's runner gives.** WASI preview 1 can't open
connections, start programs, put the terminal in raw mode or show a window, so
`node runtime/messer_wasi.mjs` (what `messer run --wasm` uses) does those for
the program. A program that uses them runs under that runner only (in
wasmtime it stops before it starts, with the missing import named):

- **The network:** sockets (TCP, UDP, TLS, host names; `http`, `websocket` and
  the rest on top). TLS trusts the system's CA bundle file, or where there is
  none (Windows) the certificate authorities Node.js and the system trust.
- **Other programs:** `os.run`, `os.output`, `os.run_args`, `os.output_args`
  start them on the computer the runner runs on, in the program's current
  folder and with its environment; `os.name()` is that computer's system.
- **The terminal:** `term.read_key()` reads keys in raw mode (arrows, ctrl+c,
  ...), and `term.size()` is the terminal's.
- **A window:** `window` shows each window's pictures on a page in the
  browser: the runner serves the pages on this computer (`127.0.0.1`, window
  n at `/n/`), opens each, and prints its address. The keys and the mouse
  come back from each page; closing a tab closes its window. `MESSER_WINDOW_BROWSER` names the browser command
  (`none`: only print the address), `MESSER_WINDOW_PORT` fixes the port.

Folders work on every system, Windows' other drives too (`/d/...`).
A test file that can't run as WebAssembly says so, and `messer test --wasm`
skips it: `# skip with --wasm: <why>` (or `# skip with --wasm on windows: <why>`).

---

## 21. Keywords

`and as break const continue defer elif else enum except extern false fn for from if
import in interface match none not or pass raise return spawn struct true try unsafe
var while with yield`

(`with` is used by `with arena`; `unsafe:` opens an unsafe block, §20a.)

---

## 22. Not yet (planned)

| Feature | When |
|---|---|
| Struct-of-arrays lists in the native backend (the C backend has them) | phase 6 |
| Native backend for ARM (Apple silicon, ARM Linux): it writes x86-64 code | later |
| Compressed HTTP bodies (gzip) | later |
| The compiler written in Messer | done: `messer` is the compiler in `compiler/`, built from the last release's `messer-bootstrap.c` (phase 7) |
| Lambdas changing the variables they capture (by design: they copy them) | not planned |
