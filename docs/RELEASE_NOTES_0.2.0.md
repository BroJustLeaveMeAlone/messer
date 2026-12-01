# Messer 0.2.0

**Write like Python. Run like C. Build real things.**

0.2.0 is about everything around the language: projects with packages,
tests, a formatter, stack traces, and eleven new libraries.

## Install or update

**Windows** (PowerShell, no administrator rights):

    irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex

**Linux / macOS:**

    curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh

`messer version` should print 0.2.0. The VS Code extension is 0.5.0.

## Projects and packages

    messer new game          # messer.toml, main.msr, a module, a test
    cd game
    messer run               # runs the project's main file
    messer add https://github.com/someone/vec2 --tag v1.0

- A package is a git repository; `messer add` fetches it with its own
  dependencies into `.messer/packages/` and pins every commit in
  `messer.lock`, so every build gets the same code until `messer update`.
  `messer remove`, `messer install`, `messer init` for an existing folder.
- Imports from folders: `import game.physics` is `game/physics.msr`, found
  next to the importer, at the project's root, in packages, or in the
  standard library.

## Tests, formatting, stack traces

- `messer test` runs `fn test_...()` functions, each in a process of its own
  (a panic fails only that test), and finds `test_*.msr` / `*_test.msr` files
  by itself. A failed `assert a == b` shows the condition and both values.
- `messer fmt` gives code one layout. It only changes spacing, keeps strings
  and comments byte for byte, and checks the result has the same tokens
  before writing. `--check` for CI; VS Code's Format Document uses it.
- A panic shows where it happened and every call that led there, with file
  and function names; recursion is folded into one line. Programs get 64 MB
  of stack.

## New libraries

| | |
|---|---|
| `hash` | SHA-2, SHA-3, HMAC, MD5 / SHA-1 for checksums, CRC-32 |
| `crypto` | password hashing (PBKDF2, 600,000 rounds), AES-256-GCM encryption, constant-time comparison |
| `sqlite` | SQLite 3.54 built in: `?` values, rows by column name, `query_as[T]` into structs, transactions |
| `gzip`, `zip` | compression and archives (Messer's own DEFLATE, read and written like zlib), with limits against zip bombs and zip slip |
| `toml` | TOML 1.0 into `json.Json` or straight into a struct |
| `uuid`, `bytes`, `term` | random UUIDs; binary formats; colors, terminal size and single keys |

`messer audit` also reports SQL built from data (SQL injection).

Full list: [CHANGELOG.md](https://github.com/BroJustLeaveMeAlone/messer/blob/v0.2.0/CHANGELOG.md).
