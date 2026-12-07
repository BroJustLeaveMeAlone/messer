<img src="images/icon.png" width="64" alt="Messer logo">

# Messer for VS Code

`.msr` files get the Messer icon in the Explorer and on their tabs.

Everything comes from the compiler itself: the extension starts `messer lsp`,
the language server built into the compiler, which checks your code as you type
(the same server works in any editor that speaks the Language Server Protocol,
see docs/COMPILER.md):

- **Hover** any name: `(variable) name: txt`, `(var) var age: int`,
  `(parameter) amount: int`, `(field) Player.hp: int`,
  `(function) fn greet(p: Player) -> txt`, `(method) ...`, `(constant)`,
  `(struct)`, `(module)`, built-ins, with the documentation below it.
- **Errors and warnings** underlined while you type, with the compiler's notes.
- **Completion**: after a dot, a struct's fields and methods, an enum's variants,
  a module's functions (`json.`), and the methods of text, lists and dicts; anywhere
  else, your names, modules, built-ins and keywords.
- **Go to definition** (F12, Ctrl+click), also into library modules;
  **highlight every use** of the name under the cursor; **find references**
  (Shift+F12) in every `.msr` file of the folder.
- **Rename** (F2) a variable, function, struct, field, enum or parameter
  everywhere it is used: other files, `from m import X`, `m.X`, types like
  `list[X]`, and keyword arguments (`f(amount=3)`, `Point(x=1)`). Names from
  the standard library stay as they are.
- **Signature help** while you type a call: the parameters, with the one
  you're at in bold (also for structs, methods and keyword arguments).
- **Type hints**: `total = price * n` shows `total: int` where the type isn't
  written (turn off with `messer.inlayHints.types`).
- **Quick fixes** (Ctrl+.) for errors that say what to write instead: a
  misspelled name (`Change to 'count'`), a module used without importing it,
  Python habits (`True`, `str`, `def`, `class`, `strip()`, `f"..."`,
  `-> None`), `==` where `=` was meant, `()` on a variant that carries no data.
- **Go to symbol in workspace** (Ctrl+T): every function, method, struct,
  enum and constant in the folder.
- **Outline** (and breadcrumbs): constants, structs with their fields and
  methods, functions.
- **Colors by meaning**: functions, methods, parameters, fields, types,
  constants, modules and built-ins each get their theme's color; immutable and
  `var` variables are told apart (`var` ones carry the `mutable` modifier).
- Syntax colors without the compiler too: keywords, strings with
  `{interpolation}` and format specs, raw strings, docstrings, numbers, comments.
- Python-style editing: `#` comments (Ctrl+/), indentation after a line ending
  in `:`, folding by indentation, 4 spaces.
- **Format Document** (Shift+Alt+F, or on save with `editor.formatOnSave`):
  the compiler's formatter, which only changes spacing and leaves strings and comments
  as they are.
- **Messer: Run This File** (Ctrl+F5, or ▷ in the editor title), **Run (native
  backend)**, **Check**, **Explain** (the memory report), and **Restart the
  Language Server** (it also restarts by itself if it stops).
- Snippets: `main`, `fn`, `struct`, `enum`, `for`, `fore`, `while`, `if`,
  `match`, `except`, `fnerr`.

## Documenting code

Comments right above a declaration, a comment at the end of its line, or a
`"""docstring"""` first in a function's or struct's body show up on hover:

```msr
# A player in the game.
struct Player:
    name: txt          # what others see

    fn heal(amount: int):
        """Heal by amount, up to 100."""
        hp = min(hp + amount, 100)
```

## Install

```
powershell -File editors\vscode\package.ps1 -Install
```

builds `messer-<version>.vsix` and installs it. Then tell it where the
compiler is (File > Preferences > Settings, search "messer"):

```json
"messer.compilerPath": "C:\\path\\to\\messer\\build\\messer.exe"
```

or put `build\` on your PATH. If you installed Messer with the installer, there's
nothing to set: it's on your PATH (on Linux and macOS the extension also looks in
`~/.local/bin`).

## Restricted Mode

If the status bar says **Restricted Mode**, VS Code doesn't trust the folder yet.
Colors, indentation and snippets still work, but checking (errors, hover,
go to definition) and running call the Messer compiler, so they wait: click
**Restricted Mode** in the status bar (or run *Manage Workspace Trust*) and
trust the folder. Inside the Messer repository itself the
extension finds `build\messer.exe` on its own.
