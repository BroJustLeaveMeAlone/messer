# Messer 0.4.0

**Write like Python. Run like C. Now with generators, operators on your own
types, WebAssembly, and an editor that renames for you.**

This is the first release whose `messer` was built by the compiler in Messer
itself. Programs written for 0.3.0 need no changes.

## Install or update

**Windows** (PowerShell, no administrator rights):

    irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex

**Linux / macOS:**

    curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh

`messer version` should print 0.4.0. The VS Code extension is 0.6.0.

## The language

- **Generators.** A function with `yield` in it returns `iter[T]`, and a `for`
  loop runs it one `yield` at a time. `fn __iter__() -> iter[T]` makes your
  own struct loopable.

  ```msr
  fn countdown(n: int) -> iter[int]:
      var i = n
      while i > 0:
          yield i
          i -= 1

  for x in countdown(3):
      print(x)
  ```

- **Operators on your own structs**, with Python's method names: `a + b`
  calls `a.__add__(b)`, and `__eq__`, `__lt__`, `__getitem__`, `__setitem__`,
  `__contains__`, `__len__`, `__str__` and the rest work the same way.
- **`match` as a value inside brackets**: `print(match x:` with the cases on
  the lines below.
- `assert (a).b()` checks the whole line, as in Python.

## New libraries

`bigint` (whole numbers of any size), `decimal` (exact decimal fractions),
`template` (`{{ }}`, `{% if %}`, `{% for %}`, HTML escaping), `image`
(drawing; reads PNGs of every color type), `window` (a window showing an
image, with keys and mouse; see `examples/bounce`), and `collections.Set[T]`
with Python's set operators.

## WebAssembly

`messer build file.msr --wasm` makes a `.wasm` file for any WASI runtime
(through clang and wasi-libc), and `messer run --wasm` / `messer test --wasm`
run it with Node.js. Threads, the network, crypto, sqlite and window aren't
there yet.

## Tools

- **`messer doc`**: a module's or a folder's documentation as Markdown, from
  its comments and docstrings.
- **`messer bench`** times a file's `bench_` functions; **`--profile`** makes a
  program print each function's time and calls as it ends.
- **`--debug`**: gdb, lldb and VS Code stop on `.msr` lines and show Messer's
  variables.
- **A much faster compiler**: `messer check` on the compiler's own 34,000
  lines takes 0.24 s instead of 8.5 s.

## The editor (VS Code extension 0.6.0)

- **Rename** (F2) everywhere a name is used, across the folder's files:
  imports, `module.Name`, types such as `list[Point]`, and keyword arguments.
- **Find references** in every file, and **Ctrl+T** for every declaration in
  the folder.
- **Signature help** as you type a call.
- **Type hints**: `total = price * n` shows `total: int` where you didn't write
  the type.
- **Quick fixes** (Ctrl+.): a misspelled name, a module used without
  importing it, and Python habits (`True`, `str`, `def`, `strip()`,
  `f"..."`, `-> None`).

## Faster `--native` programs

Lists of structs are freed in one pass, a returned struct is built where the
caller wants it, and float fields are paired more often. binarytrees now
takes 1.04x the C backend's time (was 1.35x), and particles 1.12x that of
hand-written C (was 1.33x).

## Fixed

- After a raw string over several lines, the next tokens were placed one
  column too far right, so `messer fmt` refused such files inside brackets.

Full list: [CHANGELOG.md](https://github.com/BroJustLeaveMeAlone/messer/blob/v0.4.0/CHANGELOG.md).
