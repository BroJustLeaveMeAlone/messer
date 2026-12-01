# Security

## Programs written in Messer

What the language rules out, in every build:

- **Memory errors.** No pointers outside `unsafe:` blocks, every list and text
  index is bounds-checked, memory is freed by the compiler (no use after free,
  no double free), optionals can't be used without checking for `none`.
- **Integer overflow** stops the program instead of wrapping silently
  (`--release` turns this one check off; `+%` `-%` `*%` wrap on purpose).
- **Regular-expression denial of service.** `regex` never backtracks: every
  search is linear in the text, whatever the pattern or the input.
- **Compile-time code can't touch the outside world.** Constants are computed
  in the compiler without access to files, the network or programs, with
  limits on steps (50 million) and values (20 million).

What every executable gets from the compiler:

- stack canaries (`-fstack-protector-strong`) and checked C library calls
  (`-D_FORTIFY_SOURCE=2`) for the C parts: the runtime, `extern` functions and
  `unsafe:` code;
- address-space randomization and non-executable data (Windows: `/DYNAMICBASE`,
  `/HIGHENTROPYVA`, `/NXCOMPAT`; Linux: PIE, full RELRO, non-executable stack).

What is still up to you, and what `messer audit` points out:

```
messer audit app.msr          # high and medium findings; exit code 1 if any
messer audit app.msr --all    # also the informational ones
```

| Level | Finding | What to do |
|---|---|---|
| high | `os.run` / `os.output` with a command built from data | `os.run_args(["prog", arg, ...])` / `os.output_args([...])`: no shell, every argument passed as it is |
| high | `random.between` and friends for something named like a secret (`token`, `password`, `key`...) | `random.token()`, `random.secure_bytes(n)`, `random.secure_between(lo, hi)`: the system's secure generator |
| high | `verify=false` on a TLS connection | trust a specific certificate with `ca_file=` |
| high | SQL text built from data in `db.exec` / `run` / `query` / `one` / `sqlite.query_as` (SQL injection) | `?` in the SQL and the values in the list: `db.run("... WHERE name = ?", [sqlite.text(name)])` |
| medium | `os.run_args` whose program (the first item) comes from data | name the program in the source |
| medium | `unsafe:` blocks | raw memory without checks: keep them small |
| medium | your own `extern` functions | C code: its memory safety is up to it |
| medium | secrets in the source (API keys, private keys, `password = "..."`) | read them from the environment (`sys.env`) or a file outside version control |
| info | files read, written or removed at paths built from data; `path.join(folder, x)` with `x` from data | `path.safe_join(folder, x)` refuses `..`, absolute paths and drives |
| info | regex patterns built from data | an invalid pattern stops the program: `regex.check(p)` first |
| info | servers (`net.listen`, `http.serve`, `websocket.serve`); WebSocket servers without `origins=` | `host="127.0.0.1"` keeps a server to this computer; list the pages that may open your WebSockets |

The libraries also guard the usual mistakes themselves: `http.serve` refuses
ambiguous requests (request smuggling), gives slow clients a deadline and
answers 500 when a handler panics; file functions refuse paths with a NUL
byte; `os.run_args` refuses arguments a `.bat` file would run as commands;
`zip.extract` refuses names that would land outside its folder ("zip slip"),
and `gzip` / `zip` stop at a size limit (1 GB unless given) instead of
unpacking a "zip bomb".

## The compiler

- It never runs a shell: gcc, NASM and programs are started with their
  arguments passed separately, so file names can't inject commands.
- Tools named without a folder (`gcc`, `nasm`) are looked up on `PATH` only,
  never in the current folder (a `gcc.exe` planted in a project folder isn't
  run). `os.run_args` does the same for your programs. The Windows download's
  own gcc and NASM (`toolchain\` in the install folder, which only you can
  write to) come first, then `PATH`.
- Temporary files: on Windows in your own temp folder; on Linux and macOS in a
  fresh folder only you can open (`mkdtemp`), not under predictable names in
  `/tmp`.
- The parser has no backtracking that could blow up on crafted input.
- Fuzzed: `tools/fuzz/fuzz_compiler.py` feeds thousands of mutated programs
  to `messer check` and `messer ide` (crashes and hangs are bugs);
  `tools/fuzz/fuzz_runtime.py` checks `regex` against Python's `re` and feeds
  random input to `json`, `csv` and number parsing, with both backends.
- The test suite also passes with the compiler built under
  `-fsanitize=undefined` (undefined behavior stops it).

## The VS Code extension

In Restricted Mode (a folder you haven't trusted) it only colors and indents:
checking and running code wait until you trust the folder.

## Reporting a problem

Please report security problems privately to the maintainer rather than in a
public issue, with a program or input that shows it.
