# Messer 0.1.0

**Write like Python. Run like C. Never manage memory unless you want to.**

The first public release of Messer, a compiled language with Python's syntax,
C's speed and memory managed by the compiler (no garbage collector, no `free`).

## Install

**Windows** (PowerShell, no administrator rights):

    irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex

or download `messer-0.1.0-windows-x64.zip`, unpack it and run `install.ps1`.
Everything is included (the C compiler and NASM Messer uses are inside), and the
VS Code extension is set up if you have VS Code. Uninstall: Settings > Apps > Messer.

**Linux / macOS** (ready-made for Linux x64 and arm64, and for macOS on Apple
silicon and Intel; you need a C compiler: `sudo apt install build-essential`,
or `xcode-select --install` on a Mac):

    curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh

## What's in it

- **The language:** Python-style blocks, inferred types, structs with methods,
  enums with `match`, optionals (`T?`) and errors as values (`T!`), interfaces,
  generics (functions and structs, `fn f[T]`), lambdas, comprehensions,
  tuples, modules, threads with channels, `defer`, `with arena`, compile-time
  constants, `unsafe:` for raw memory.
- **Two backends:** C (through gcc, the default) and a native x86-64 backend
  (`--native`) that writes the machine code itself.
- **Speed:** 0.80× the time of C on average over 10 benchmarks (C backend),
  0.96× (native); about 28× faster than Python; memory close to C's.
- **Memory:** the compiler inserts every release, moves values at their last
  use, borrows where it can, and gives loops their own memory regions.
  `messer explain` shows what it decided.
- **Standard library:** `math`, `text`, `fs`, `os`, `path`, `sys`, `time`,
  `datetime`, `random`, `json` (with your structs: `json.decode[Player](text)`),
  `csv`, `regex` (linear time: no pattern can hang a program), `args`,
  `collections`, `heap`, `log`, `scan`.
- **Editor:** a VS Code extension with hover types and docs, errors as you
  type, completion, go to definition, an outline and colors by meaning.
- **Security:** memory-safe by default, hardened executables, `messer audit`
  for the risks the language can't rule out, shell-free `os.run_args`, a
  fuzzed compiler (see SECURITY.md).

## Known limits

- Windows x64 has everything. Linux and macOS have the C backend, tested on every
  push; the `--native` backend emits Windows x64 code only.
- Lambdas copy the variables they use (they can't change them).
- `match` that gives a value can't be written inside brackets yet.
- No package manager yet: modules are files next to your program.
