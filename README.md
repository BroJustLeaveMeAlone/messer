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

**Linux and macOS** (builds from source; needs a C compiler and `make`):

```sh
curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh
```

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
  to a native executable. On 10 benchmarks Messer takes 0.80× the time of
  plain C on average, and it's about 28× faster than Python.
- **Memory without the work.** No garbage collector, no `free`, no lifetimes
  to annotate. The compiler inserts every release, moves values at their last use,
  and borrows when it can. `messer explain` shows what it decided, line by line.
- **Safe by default.** Lists are bounds-checked, integer overflow is caught, and
  there's no `null` (optionals are `T?` and must be checked). Errors are values (`T!`)
  that can't be silently ignored. `unsafe:` blocks are there for raw memory when you
  want it.
- **Batteries included.** `json` (straight into your structs), `csv`, `regex`
  (linear time, no catastrophic patterns), `fs`, `os`, `path`, `args`, `datetime`,
  `random`, `math`, `collections`, `heap`, `log`, `text`, `scan`.
- **A real editor experience.** The VS Code extension shows types on hover, errors as
  you type, completion, go to definition, an outline and colors by meaning, all
  from the compiler itself.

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

More in [examples/](examples), and every feature is on one page in the
**[cheat sheet](docs/CHEATSHEET.md)**.

## Speed

Times in milliseconds (lower is better), the same program in each language
(Windows 10, gcc 15.2, Node 24, CPython 3.12):

| Benchmark | Messer | C | Node | Python |
|---|---:|---:|---:|---:|
| binarytrees (allocation) | **184** | 707 | 418 | 1713 |
| strbuild (text) | **53** | 140 | 495 | 392 |
| particles (structs) | **105** | 141 | 562 | 14337 |
| nbody (float math) | 86 | **82** | 358 | 6201 |
| sort (3M ints) | 413 | **404** | 622 | 2019 |
| fib (recursion) | **41** | 42 | 331 | 1349 |

Memory use is close to C: 2–8× less than Python and 4–8× less than Node.

## Commands

| Command | What it does |
|---|---|
| `messer run app.msr [args]` | compile and run |
| `messer build app.msr [-o out] [--release]` | make an executable (`--release`: fastest, no overflow checks) |
| `messer check app.msr` | report errors without building |
| `messer explain app.msr` | what the compiler decided about memory, line by line |
| `messer audit app.msr` | security report: shell commands built from data, `unsafe:`, secrets |
| `messer test folder` | run test programs (`# expect:` comments) |
| `--native` (with run/build) | Messer's own x86-64 code generator instead of C (Windows) |

## Documentation

- [Getting started](docs/GETTING_STARTED.md): install, your first programs, the editor
- [Cheat sheet](docs/CHEATSHEET.md): the whole language and standard library on one page
- [How the compiler works](docs/COMPILER.md)
- [Design](DESIGN.md): every design decision and why
- [Security](SECURITY.md): what's guaranteed, and how to report a problem
- [Changelog](CHANGELOG.md)

## Building from source

You need gcc (or clang) and GNU make. On Windows also NASM for `--native`; the
easy way to get all three is [MSYS2](https://www.msys2.org):
`pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make mingw-w64-ucrt-x86_64-nasm`.

```sh
make              # Windows: mingw32-make     -> build/messer
make test         # every test program, on both backends where available
sudo make install # Linux/macOS: /usr/local (or PREFIX=~/.local)
```

| Folder | What's inside |
|---|---|
| `src/` | the compiler, in C: lexer, parser, type checker, ownership pass, C and x86-64 code generators |
| `runtime/` | the runtime every program carries (text, lists, dicts, printing, files) |
| `lib/` | the standard library, written in Messer |
| `tests/` | the test programs (each states its expected output) |
| `editors/vscode/` | the VS Code extension |
| `tools/` | packaging, installers and fuzzers |

## Platforms

Windows x64 is the main platform: the download, both backends and the
editor extension. Linux builds from source and passes the full test suite
with the C backend. macOS builds from source the same way. The `--native`
backend generates Windows x64 code only.

## License

[MIT](LICENSE). Programs you write in Messer are yours, under any license you like.
