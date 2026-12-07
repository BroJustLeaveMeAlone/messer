<p align="center">
  <img src="assets/logo/messer.svg" width="128" alt="Messer logo">
</p>

<h1 align="center">Messer</h1>

<p align="center">
  <b>Write like Python. Run like C. Never manage memory unless you want to.</b>
</p>

<p align="center">
  <a href="https://github.com/BroJustLeaveMeAlone/messer/releases/latest"><img src="https://img.shields.io/github/v/release/BroJustLeaveMeAlone/messer?label=download" alt="Latest release"></a>
  <a href="https://github.com/BroJustLeaveMeAlone/messer/actions/workflows/ci.yml"><img src="https://github.com/BroJustLeaveMeAlone/messer/actions/workflows/ci.yml/badge.svg" alt="Tests"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue" alt="MIT license"></a>
</p>

Messer (Hebrew מֶסֶר, *message*; say **MEH-ser**) is a compiled programming
language. You write it like Python, it compiles to a native executable that
runs about as fast as C, and the compiler handles memory for you, with no
garbage collector and no `free`.

```msr
struct Player:
    name: txt
    hp: int = 100

    fn heal(amount: int):
        hp += amount

var team = [Player("Dana"), Player("Noa", hp=80)]
for i in 0..len(team):
    team[i].heal(20)

team.sort(key=fn(p) => p.hp, reverse=true)
print("{team[0].name} leads with {team[0].hp} hp")   # Dana leads with 120 hp
```

## Install

**Windows** (PowerShell, no administrator rights needed):

```powershell
irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex
```

That's everything. The download includes the C compiler Messer uses, so there's
nothing else to install. It also sets up the VS Code extension if you have VS Code.
Prefer to do it by hand? Download `messer-<version>-windows-x64.zip` from the
[latest release](https://github.com/BroJustLeaveMeAlone/messer/releases/latest),
unpack it, and run `install.ps1` inside it. To uninstall, go to Settings → Apps → Messer.

**Linux and macOS** (no sudo needed):

```sh
curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh
```

This downloads the ready-made Messer for your computer (Linux x64 or arm64, or
macOS on Apple silicon or Intel) into `~/.local`, and sets up the VS Code
extension if you have VS Code. Messer compiles your programs through C, so you
also need a C compiler, which most systems have or get with one command:

- **macOS:** `xcode-select --install` (Apple's Command Line Tools)
- **Ubuntu/Debian:** `sudo apt install build-essential`
- **Fedora:** `sudo dnf install gcc`

On other systems the installer builds Messer from source instead (it needs
`make` too). To uninstall: `rm -rf ~/.local/share/messer ~/.local/bin/messer`.

Then open a new terminal and run your first program:

```sh
messer run hello.msr
```

New to Messer? Start with **[Getting started](docs/GETTING_STARTED.md)**.

## Why Messer

- **Python's syntax.** Indentation, `for x in xs`, comprehensions, f-string style
  `"{name}"`, `x if c else y`, `range`, `enumerate`, `zip`, `sorted(key=...)`.
  If you know Python, you can read Messer today. Python spellings that don't
  exist here (`def`, `class`, `str`) get an error that names the Messer one.
- **C's speed.** Types are inferred and checked at compile time, and code compiles
  to a native executable. On [10 benchmarks](bench) Messer takes 0.80× the time of
  plain C on average, and it's about 28× faster than Python.
- **Memory without the work.** No garbage collector, no `free`, no lifetimes
  to annotate. The compiler inserts every release, moves values at their last use,
  and borrows when it can. `messer explain` shows what it decided, line by line.
- **Safe by default.** Lists are bounds-checked, integer overflow is caught, and
  there's no `null` (optionals are `T?` and must be checked). Errors are values (`T!`)
  that can't be silently ignored. `unsafe:` blocks are there for raw memory when you
  want it.
- **Threads without locks.** `spawn f(x)` runs a function on another thread, and
  `wait()` gives its result. Threads share nothing they could change under each
  other (a value a thread changes is its own copy), so there's nothing to lock.
  `channel[T]` passes values between them.
- **Batteries included.** `json` (straight into your structs), `csv`, `regex`
  (linear time, no catastrophic patterns), `fs`, `os`, `path`, `args`, `datetime`,
  `random`, `math`, `collections`, `heap`, `log`, `text`, `scan`, `net` (TCP, UDP,
  TLS), `http` (client and server, HTTPS), `websocket`, `url`, `base64`, `hash`
  (SHA-2/3, HMAC), `crypto` (password hashing, AES-GCM encryption), `uuid`,
  `bytes`, `term` (colors, keys), `toml`, `sqlite`, `gzip`, `zip`, `bigint`,
  `decimal` (exact money math), `template` (Jinja-style), `image` (PNG) and `window` (a window to draw in,
  with keys and mouse).
- **Projects and packages.** `messer new`, `messer add <git url>` (pinned in
  `messer.lock`), `messer test` (test functions, each in its own process),
  `messer fmt`, and stack traces on every panic.
- **A real editor experience.** The VS Code extension shows types on hover, errors as
  you type, completion, go to definition, rename, an outline and colors by meaning,
  all from the compiler itself, whose language server (`messer lsp`) works in any
  editor that speaks LSP: Neovim, Helix, Emacs, Sublime Text.

## A taste

```msr
import json

struct Point:
    x: float
    y: float

enum Shape:
    Circle(r: float)
    Rect(w: float, h: float)

fn area(s: Shape) -> float:
    return match s:
        Shape.Circle(r): 3.14159 * r * r
        Shape.Rect(w, h): w * h

fn parse(text: txt) -> Point!:          # ! means: this can fail
    return try json.decode_text[Point](text)

shapes = [Shape.Circle(1.0), Shape.Rect(2.0, 3.0)]
print(sum([area(s) for s in shapes]))   # 9.14159

p = parse(r"""{"x": 1.5, "y": 2}""") except: Point(0.0, 0.0)
print(p)                                # Point(x=1.5, y=2.0)

ages = {"dana": 31, "noa": 27}
age = ages.get("dana")                  # int?: none if missing
if age:                                 # inside, age is an int
    print("dana is {age}")
```

Threads: four of them count primes, each on its own range.

```msr
fn count_primes(lo: int, hi: int) -> int:
    var n = 0
    for k in max(lo, 2)..hi:
        var d = 2
        while d * d <= k and k % d != 0:
            d += 1
        if d * d > k:
            n += 1
    return n

var parts: list[task[int]] = []
for k in 0..4:
    parts.append(spawn count_primes(k * 25000, (k + 1) * 25000))   # 4 threads
var total = 0
for t in parts:
    total += t.wait()          # waits for that thread and gives its result
print(total)                   # 9592
```

A web server that also calls another one over HTTPS:

```msr
import http

fn handle(req: http.Request) -> http.Response!:
    if req.path == "/hello":
        return http.text("hello, {req.query.get("name") ?? "world"}\n")
    if req.path == "/github":
        r = try http.get("https://api.github.com/repos/BroJustLeaveMeAlone/messer")
        return http.text("GitHub answered {r.status}\n")
    return http.not_found()

fn main() -> !:
    try http.serve(8080, handle)       # open http://localhost:8080/hello?name=Ada
```

More in [examples/](examples), and every feature is on one page in the
**[cheat sheet](docs/CHEATSHEET.md)**.

## Memory, without a garbage collector

There's no garbage collector and nothing to free. Numbers and small structs
live on the stack. Text, lists and dicts are reference counted, but you never
see it: the compiler inserts every count change itself, and it avoids most of
them. A value is moved at its last use, borrowed when code only reads it, and
a loop whose passes keep nothing gets a memory region it throws away in one
step. `messer explain` shows what it decided:

```msr
struct Player:
    name: txt
    score: int

fn best(players: list[Player]) -> txt:
    var top = players[0]
    for p in players:
        if p.score > top.score:
            top = p
    return top.name

var team: list[Player] = []
for i in 0..3:
    name = "player{i}"
    team.append(Player(name, i * 10))
print(best(team))
```

```
$ messer explain best.msr
best.msr:7: loop reads its list in place (the body doesn't change it): no snapshot, no reference count
best.msr:9: 'p' shared (+1 reference; it is part of another value (a list being looped over, a matched value or an unwrapped optional), which keeps it too); a write to either side copies first
best.msr:14: 'name' is built on the heap, not the stack: line 15 keeps it (stores, returns or passes it on)
best.msr:15: 'name' moved (its last use): no copy, no reference count change

summary: 1 moved, 1 borrowed, 1 shared, 0 on the stack, 0 boxed, 0 closures, 0 vtable calls, 0 loops with regions; integer overflow checks on (use --release to turn them off)
```

Values behave like Python's to read, but each variable has its own: changing a
copy of a list never changes the original (the copy is only made if one of
them changes). When you do want manual control, `unsafe:` blocks give you raw
pointers, and `with arena:` frees everything made in a block at once.

## Speed

The same program in each language, written the same way (same algorithm, same
output), in milliseconds including process start, best of 3. Windows 10,
gcc 15.2 (C at `-O2`, Messer `--release`), Node 24, CPython 3.12:

| Benchmark | Messer | C | Node | Python |
|---|---:|---:|---:|---:|
| arrays (float and int math over lists) | 110 | **106** | 496 | 11118 |
| binarytrees (allocating small objects) | **184** | 707 | 418 | 1713 |
| fib (recursion) | **41** | 42 | 331 | 1349 |
| mandelbrot (float loops) | 128 | **121** | 341 | 8030 |
| nbody (structs, float math) | 86 | **82** | 358 | 6201 |
| particles (a list of structs) | **105** | 141 | 562 | 14337 |
| sieve (indexing a 20M-element list) | 114 | **97** | 694 | 3662 |
| sort (3M integers) | 413 | **404** | 622 | 2019 |
| strbuild (building and splitting text) | **53** | 140 | 495 | 392 |
| wordfreq (a dict with text keys) | 80 | **76** | 398 | 1071 |

Memory use is close to C: 2–8× less than Python and 4–8× less than Node. The
programs, the script that runs them, the `--native` numbers and why Messer wins
or loses each one are in **[bench/](bench)**.

## How it works

```
app.msr ─► lexer ─► parser ─► type checker ─► ownership pass ─┬─► C code ─► gcc / clang ─► executable
                                                              └─► x86-64 assembly ─► NASM ─► executable   (--native)
```

The compiler is about 36,000 lines of Messer (it compiles itself) with no
dependencies. The type
checker infers types (and makes generic functions per use), the ownership pass
decides every move, borrow and release, and then one of two backends writes the
program out:

- **C backend (default):** one C file, the runtime plus your program, compiled
  by gcc or clang. It runs everywhere a C compiler does.
- **Native backend (`--native`):** Messer's own x86-64 code generator, with its
  own optimizer (inlining, loop versioning, register allocation). No C compiler
  involved; Windows only for now.

Either way, the result is a single executable that depends only on the C
standard library. The details are in [How the compiler works](docs/COMPILER.md).

## Status

Messer is young: this is version 0.5.0. The whole language described in the
[cheat sheet](docs/CHEATSHEET.md) works on both backends and as WebAssembly. Every push runs the
test suite (237 programs) on Windows, Linux and macOS, with both backends on
Windows, x86-64 Linux and Intel Macs, as WebAssembly, plus a compiler fuzzer, a check of the runtime's regex, JSON and CSV against
Python's, and the VS Code extension's tests. What's not there yet:

- the native backend on ARM processors (Apple silicon, ARM Linux), which use the C backend;
- a central package registry (packages are git repositories for now);
- `window` on macOS is new and has only been built and type-checked so far, not yet tried on a Mac's screen;

Found a bug or something confusing? [Open an issue](https://github.com/BroJustLeaveMeAlone/messer/issues).

## Commands

| Command | What it does |
|---|---|
| `messer run app.msr [args]` | compile and run |
| `messer build app.msr [-o out] [--release]` | make an executable (`--release`: fastest, no overflow checks) |
| `messer check app.msr` | report errors without building |
| `messer explain app.msr` | what the compiler decided about memory, line by line |
| `messer audit app.msr` | security report: shell commands and paths built from data, guessable random secrets, `unsafe:`, secrets in the source |
| `messer test folder` | run test programs (`# expect:` comments) |
| `messer doc lib -o docs/api` | documentation as Markdown, from the comments and docstrings (one file: to stdout) |
| `--native` (with run/build) | Messer's own x86-64 code generator instead of C (Windows, Linux, Intel Macs) |
| `--wasm` (with run/build/test) | WebAssembly (WASI) through clang and wasi-libc; `run` uses Node.js 24+, whose runner adds the network, other programs, raw keys and `window` (in the browser) |
| `messer bench bench.msr` | time the `bench_` functions, optimized |
| `--profile` (with run/build) | when the program ends: the time spent in each function |
| `--debug` (with run/build) | for gdb, lldb or VS Code: breakpoints and stepping on `.msr` lines |

## Documentation

- [Getting started](docs/GETTING_STARTED.md): install, your first programs, the editor
- [Cheat sheet](docs/CHEATSHEET.md): the whole language and standard library on one page
- [How the compiler works](docs/COMPILER.md)
- [Design](DESIGN.md): every design decision and why
- [Security](SECURITY.md): what's guaranteed, and how to report a problem
- [Changelog](CHANGELOG.md)

## Building from source

You need gcc (or clang) and GNU make, and NASM for `--native` (`sudo apt install
nasm`, `brew install nasm`). On Windows the easy way to get all three is [MSYS2](https://www.msys2.org):
`pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make mingw-w64-ucrt-x86_64-nasm`.

```sh
make              # Windows: mingw32-make     -> build/messer
make test         # every test program, on both backends where available
sudo make install # Linux/macOS: /usr/local (or PREFIX=~/.local)
```

Messer is written in Messer, so the first `make` fetches the last release's
compiler as one C file (`messer-bootstrap.c`, checked against its SHA-256),
builds it with gcc, and has it compile `compiler/`. To build offline, put a
`messer-bootstrap.c` from a release at `build/stage0.c` first.

| Folder | What's inside |
|---|---|
| `compiler/` | the compiler, in Messer: lexer, parser, type checker, ownership pass, C and x86-64 code generators, the `messer` command |
| `runtime/` | the runtime every program carries (text, lists, dicts, printing, files) |
| `lib/` | the standard library, written in Messer |
| `tests/` | the test programs (each states its expected output) |
| `editors/vscode/` | the VS Code extension |
| `bench/` | the benchmarks, in Messer, C, JavaScript and Python |
| `tools/` | packaging, installers and fuzzers |

## Platforms

| | Windows x64 | Linux (x64, arm64) | macOS (Apple silicon, Intel) |
|---|---|---|---|
| Download | one zip, nothing else to install | ready-made, plus a C compiler | ready-made, plus Apple's Command Line Tools |
| C backend (default) | ✓ | ✓ | ✓ |
| `--native` backend | ✓ | ✓ x64, with NASM | ✓ Intel, with NASM |
| VS Code extension | ✓ | ✓ | ✓ |
| Tested on every push | ✓ | ✓ | ✓ |

`--native` writes x86-64 machine code, so on ARM processors (Apple silicon, ARM
Linux) programs use the C backend, the one measured in the speed table above.
On Linux and macOS it needs NASM (`sudo apt install nasm`, `brew install nasm`);
the Windows download brings its own.

## License

[MIT](LICENSE). Programs you write in Messer are yours, under any license you like.

Programs that use the network include [Mbed TLS](https://github.com/Mbed-TLS/mbedtls)
for encryption (Apache-2.0: [runtime/vendor/mbedtls/LICENSE](runtime/vendor/mbedtls/LICENSE),
shipped in the downloads as `licenses/mbedtls.txt`).
