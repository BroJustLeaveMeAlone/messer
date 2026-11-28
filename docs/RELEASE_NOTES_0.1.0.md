# Messer 0.1.0

**Write like Python. Run like C. Never manage memory unless you want to.**

The first public release of Messer, a compiled language with Python's syntax,
C's speed and memory managed by the compiler (no garbage collector, no `free`).

## Download (Windows x64)

`messer-0.1.0-windows-x64.zip`: unpack it, then follow `INSTALL.txt`. You need
gcc (and NASM for the native backend), both from MSYS2. `install.ps1` puts
Messer on your PATH and installs the VS Code extension.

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

- Tested on Windows x64 only. The native backend emits Windows x64 code; the
  compiler and the C backend have POSIX code paths (Linux, macOS) that haven't
  been built and tested there yet.
- Lambdas copy the variables they use (they can't change them).
- `match` that gives a value can't be written inside brackets yet.
- No package manager yet: modules are files next to your program.
