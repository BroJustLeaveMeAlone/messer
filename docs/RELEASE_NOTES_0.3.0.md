# Messer 0.3.0

**Write like Python. Run like C. Now written in itself.**

The Messer compiler has been rewritten in Messer: about 36,000 lines in
[`compiler/`](https://github.com/BroJustLeaveMeAlone/messer/tree/v0.3.0/compiler),
and it compiles itself. The language and the standard library are the same as
in 0.2.0, so your programs need no changes.

## Install or update

**Windows** (PowerShell, no administrator rights):

    irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex

**Linux / macOS:**

    curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh

`messer version` should print 0.3.0. The VS Code extension is still 0.5.0.

## The compiler in Messer

- Everything is ported: the lexer, the parser, the type checker, the
  ownership pass, the C and x86-64 backends, and every command (`build`,
  `run`, `test`, `fmt`, `audit`, `ide`, the package commands).
- Each part was finished only when it gave exactly what the C compiler gives,
  on every `.msr` file in the repository: the same errors, the same C, the
  same assembly.
- The downloads in this release still hold the `messer` built from the C
  sources. This is the last release made that way.

## `messer-bootstrap.c`

The compiler's own C, in one file, the same for every system. A C compiler
alone builds the compiler in Messer from it, and that compiler writes the same
file again:

    gcc -std=gnu11 -O2 -w -o messer messer-bootstrap.c -lm

(On Windows add `-Wl,--stack,67108864`; on macOS
`-Wl,-stack_size,0x4000000`.) Put it in a `build/` folder inside a checkout of
this repository, where it finds `lib/` and `runtime/`. You only need this
file to build Messer from source without an older Messer; to use Messer, take
the ordinary download.

## Also new

- `messer check file.msr --dump` prints the checked tree, with each
  expression's type and each constant's value.
- `messer emit-c file.msr [--release] [--native]` prints the generated C or
  assembly.

## Fixed

- Passing a variable as a `var` argument counts as reading it, so a later use
  no longer brings a warning that the change is lost.
- `messer fmt`: formatting twice changes nothing when a comment hangs under a
  line that opens a block, and files that start with a byte order mark and a
  string are formatted correctly.
- `--native` writes the same assembly whatever system or C compiler Messer was
  built with.

Full list: [CHANGELOG.md](https://github.com/BroJustLeaveMeAlone/messer/blob/v0.3.0/CHANGELOG.md).
