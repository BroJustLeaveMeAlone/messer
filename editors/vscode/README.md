# Messer for VS Code

- Syntax colors for `.msr` files: keywords, types, strings with `{interpolation}`
  and format specs, raw strings, numbers, comments.
- Python-style editing: `#` comments (Ctrl+/), indentation after a line ending in
  `:`, folding by indentation, 4 spaces.
- Errors and warnings underlined when you open or save a file (from
  `messer check`), with the compiler's notes attached.
- **Messer: Run This File** (Ctrl+F5, or the ▷ button in the editor title),
  **Run (native backend)**, **Check**, **Explain** (the memory report).
- Snippets: `main`, `fn`, `struct`, `enum`, `for`, `fore`, `while`, `if`,
  `match`, `except`, `fnerr`.

## Install

```
powershell -File editors\vscode\package.ps1 -Install
```

builds `messer-0.1.0.vsix` and installs it. Then set where the compiler is
(File > Preferences > Settings, search "messer"):

```json
"messer.compilerPath": "C:\\path\\to\\messer\\build\\messer.exe"
```

Or put `build\` on your PATH. Inside the Messer repository itself the
extension finds `build\messer.exe` on its own.
