# Messer 0.5.0

**Write like Python. Run like C. Now in every editor, and in WebAssembly with
nothing left out.**

Programs written for 0.4.0 need no changes.

## Install or update

**Windows** (PowerShell, no administrator rights):

    irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex

**Linux / macOS:**

    curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh

`messer version` should print 0.5.0. The VS Code extension is 0.7.0.

## A language server for every editor

`messer lsp` speaks the Language Server Protocol, so Neovim, Helix, Emacs,
Sublime Text and any other editor that does get what VS Code has: problems
as you type, hover, go to definition, references and rename across the
folder, the outline, workspace symbols, semantic colors, completion,
signature help, type hints, quick fixes and formatting. It checks in the
same process, so an edit to the compiler's own 37,000 lines shows its
problems less than a second after you stop typing. Setup for each editor:
[docs/COMPILER.md §7d2](https://github.com/BroJustLeaveMeAlone/messer/blob/v0.5.0/docs/COMPILER.md).

The VS Code extension (0.7.0) now runs on it, still with no npm packages,
and restarts the server if it ever stops (**Messer: Restart the Language
Server** does it by hand). `messer ide` is 16x faster on big files.

## WebAssembly, complete

`--wasm` builds now do everything the other builds do. Run them with
`messer run --wasm` (Node.js 24 or newer):

- **crypto** (`hash`, `secure`, TLS), **`sqlite`**, **threads** (`spawn`,
  channels) and **the network** (`net`, `http`, `websocket`);
- **`window`**: the pictures show on a page in your browser that the runner
  serves on your computer, and the keys and the mouse come back from it;
- **other programs**: `os.run`, `os.output`, `os.run_args`, `os.output_args`;
- **the terminal**: `term.read_key()` in raw mode, `term.size()`;
- **a panic in a server's request** costs only that request, as natively.

On Windows, folders list, every drive is reachable (`/c`, `/d`, ...), and
HTTPS trusts what Windows trusts. A program that uses none of the runner's
extras is a plain WASI program that runs in wasmtime too. Every test program
runs as WebAssembly in CI.

## `--native` builds windows

`import window` works with the native backend now, so every program in the
test suite builds with both backends.

Full list: [CHANGELOG.md](https://github.com/BroJustLeaveMeAlone/messer/blob/v0.5.0/CHANGELOG.md).
