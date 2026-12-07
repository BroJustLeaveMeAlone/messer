# Changelog

What each stage of Messer added. Details: [docs/CHEATSHEET.md](docs/CHEATSHEET.md);
reasons: the decision log in [DESIGN.md](DESIGN.md).

## Unreleased

- `window` opens several windows at once (up to 16), each with its own
  picture, keys and mouse (decision 216); with `--wasm` each is a page of
  its own.
- `window` on macOS, through AppKit loaded when the first window opens:
  nothing to install to build, as with X11 on Linux.
- The note "'f()' changes the T" now names the file `f` is in (it named the
  program's file even when `f` was in a library), right after its error.

## 0.5.0 (2026-12-07)

- `messer lsp`: a language server for any editor that speaks the Language
  Server Protocol (Neovim, Helix, Emacs, Sublime Text...): problems as you
  type, hover, go to definition, references and rename across the folder,
  outline, workspace symbols, semantic colors, completion, signature help,
  type hints, quick fixes and formatting. It checks in the same process, so
  an edit to the compiler's own 37,000 lines shows its problems in under a
  second after typing stops (decision 214). Setup for other editors:
  docs/COMPILER.md §7d2.
- VS Code extension 0.7.0 runs on `messer lsp` (no npm packages still), and
  restarts it if it stops; **Messer: Restart the Language Server** does it
  by hand.
- `messer ide` is 16x faster on big files: the compiler's own source takes
  0.5 s instead of 8.4 s (each name's line was found by reading from the top).
- WebAssembly: crypto (`hash`, `secure`, TLS), `sqlite`, threads (`spawn`,
  channels) and the network (`net`, `http`, `websocket`, through Messer's Node
  runner) now work with `--wasm` (decision 213). `make wasm-libs` builds the
  libraries for wasm; threads need the WASI SDK (`WASI_SDK_PATH`). CI runs
  the test suite as WebAssembly too (`make test-wasm`).
- WebAssembly has everything now (decision 215): `window` shows its pictures
  on a page in the browser that the runner serves and opens, with the keys
  and the mouse coming back; `os.run`, `os.output` and `os.run_args` start
  programs; `term.read_key()` reads raw keys and `term.size()` works; a panic
  in a server's request costs only that request (setjmp on WebAssembly's
  exceptions, from the WASI SDK); folders list on Windows too, every drive is
  reachable, and TLS there trusts what Node.js and Windows trust (no
  `SSL_CERT_FILE` needed). No test is skipped as WebAssembly any more.
- `--native` builds programs that `import window` too (the window's system
  side is compiled in as the program is linked): every test program now
  builds with the native backend.
- `tools/selfhost.msr` runs a file that differs once more before reporting
  it, so a busy machine under `make -j` can't fail the check by itself.
## 0.4.0 (2026-12-06)

- VS Code extension 0.6.0: rename (F2) across the folder's files, find
  references in every file, signature help as you type a call, the types
  Messer works out shown after variables, quick fixes (a misspelled name, a
  missing import, Python habits such as `True`, `str`, `def`, `strip()`), and
  Ctrl+T for every declaration in the folder. `messer ide` now also reports
  type names in annotations, names in `from m import ...` and keyword
  arguments (decision 212). `make test-vscode` tests the extension under Node.
- Faster `--native` programs: lists of structs are freed in one pass, a
  struct a function returns is built where the caller wants it, and so are
  structs made by calls in a list literal; float fields are paired more often.
  binarytrees now takes 1.04x the C backend's time (was 1.35x), particles
  1.12x hand-written C's (was 1.33x) (decision 211).
- WebAssembly: `--wasm` (with `build`, `run` and `test`) makes a `.wasm`
  file for WASI runtimes through clang and wasi-libc; `run` uses Node.js
  (`runtime/messer_wasi.mjs`) or `MESSER_WASM_RUN`. Not yet: threads, the
  network, crypto, sqlite and window (decision 210). Test files can say
  `# skip with --wasm: <why>`.
- The compiler is much faster: `messer check` on the compiler's own 34,000
  lines takes 0.24 s instead of 8.5 s, and `emit-c` 0.47 s instead of 8.8 s
  (the same output). Constant folding copied the whole program tree once per
  constant (decision 203). `tools/compile_speed.ps1` times the compiler.
- `match` gives a value inside brackets: `print(match x:` with the cases on
  the lines below, and a match as a case's value (decision 204).
- Operators on your own structs, with Python's method names: `a + b` is
  `a.__add__(b)`, and `__eq__`, `__lt__`, `__getitem__`, `__setitem__`,
  `__contains__`, `__len__`, `__str__` and the rest (decision 205).
  `for x in a` works on a struct with `__iter__` or `__next__`.
- Generators: a function (or method) with `yield` in it returns `iter[T]`,
  and a `for` loop runs it to each `yield` in turn; `fn __iter__() -> iter[T]`
  makes a struct loopable (decision 206).
- `collections.Set[T]` and `set_of(xs)`: Python's set with its operators
  (`|` `&` `-` `^` `<=` `<`), written in Messer on a dict.
- `--debug` (with `run` or `build`): gdb, lldb and VS Code stop on `.msr`
  lines and show Messer's variables (`#line` in the C, `-O0 -g`).
- `messer doc`: a module's (or a folder's) documentation as Markdown, from
  its comments and docstrings.
- `messer bench`: a file's `bench_` functions, optimized, each called in
  rounds and timed. `--profile` (with `run` or `build`): the program
  prints each function's own time, total time and calls as it ends.
- New libraries: `bigint` (whole numbers of any size), `decimal` (exact
  decimal fractions), `template` (`{{ }}`, `{% if %}`, `{% for %}`, HTML
  escaping), `image` (drawing; PNG of every color type in, RGBA out) and
  `window` (a window showing an image, with keys and mouse; Win32 on Windows,
  X11 loaded at run time on Linux). `examples/bounce` uses it.
- `assert (a).b()` is the statement with the whole line as its condition, as
  in Python (it was the call `assert(a)` followed by `.b()`).
- Fixed: after a raw string over several lines, the lexer put the next tokens
  one column too far right, so `messer fmt` refused such files inside brackets.
- `tools/selfhost.msr` gives each command its own scratch files, so
  `make -j test` works.

## Phase 7: the compiler in Messer

- Release 0.3.0: the compiler rewritten in Messer, stage by stage, and the
  first `messer-bootstrap.c` (below). The downloads still hold the compiler
  built from C.
- Fixed: `--native` numbered a stack trace's strings in an order that
  depended on the C compiler Messer was built with (clang and gcc evaluate a
  call's arguments in different orders); the assembly is now the same.
- Started the compiler written in Messer, in `compiler/` (`messerc`). It is
  a port of the C compiler, built one stage at a time, and every stage must
  print exactly what the C compiler prints (decision 194).
- Stage 1, the lexer (`compiler/token.msr`, `lexer.msr`, `diag.msr`):
  `messerc lex file.msr` gives the same tokens, positions and errors as
  `messer lex` on every `.msr` file in the repository, on 48 broken inputs
  in `tests/selfhost/`, and on 2,000 randomly damaged programs, with both
  backends and on Linux. Errors print exactly as the C compiler prints them.
- `make test` runs `test-selfhost`: it builds `build/messerc` and compares
  the two compilers with `tools/selfhost.msr`.
- Stage 2, the parser and the loader (`compiler/ast.msr`, `parser.msr`,
  `loader.msr`): `messerc parse file.msr` prints the same tree as
  `messer parse`, imports included, with the same errors, on every `.msr`
  file in the repository, 68 broken inputs in `tests/selfhost/` that reach
  every parser error, and 3,000 programs damaged token by token; with both
  backends and on Linux. The tree is kept in flat lists linked by index.
- The runtime has `msr_c_strtod`, `msr_c_fmt_g`, `msr_os_abs` and
  `msr_os_exe` for the compiler in Messer (decision 195).
- Stage 3, the checker (`compiler/types.msr`, `check.msr`, `consteval.msr`):
  name resolution, types, the rewrites (comprehensions, `sorted`, narrowing
  optionals, `[x] * n`...), generic functions and structs, mutability and
  region analysis, lost-change warnings and constant folding.
  `messerc check file.msr --dump` prints the same checked tree and the same
  errors and warnings as `messer check --dump` on every `.msr` file in the
  repository and on 3,000 programs mutated to break their types, with both
  backends and on Linux.
- `messer check file.msr --dump` prints the checked tree: each expression
  with its type, each constant with its computed value.
- Stage 4, the ownership pass and the C backend (`compiler/own.msr`,
  `codegen.msr`): `messerc emit-c file.msr` writes the same C as
  `messer emit-c`, byte for byte, with and without `--release` and with
  either list layout forced (`MESSER_SOA_ALL`, `MESSER_NO_SOA`), on every
  `.msr` file in the repository (the compiler's own 4.5 MB of C included)
  and on 7,600 mutated programs; with both backends and on Linux. It reads
  the runtime from `runtime/` (decision 196).
- `messer emit-c file.msr [--release]` prints the generated C without
  running a C compiler.
- Fixed: passing a variable as a `var` argument counts as reading it, so
  `var t = x.tree`, `check(t)`, `generate(t)` no longer warns that the
  first call's change is lost.
- Stage 5, the driver (`compiler/driver.msr`): `messerc build`, `run`,
  `test` and `explain` work as `messer`'s do, through the C backend, with
  the build cache, the hardening flags, the TLS and SQLite libraries, and the
  messages for `extern` declarations that don't match C. `messerc test
  tests/programs` prints exactly what `messer test` prints, and
  `messerc explain` prints the same report as `messer explain` on every
  `.msr` file, on Windows and Linux. The code generator now writes the
  `--explain` notes too.
- `messerc` builds itself: the result differs from the `messerc` the C
  compiler built only in the link time stamp, the checksum and the
  temporary C file's name, and makes the same C on every file.
  `make test-selfhost` runs the test programs through `messerc` and checks
  the self-built one.
- The runtime has `msr_os_run_to`, `msr_os_setenv`, `msr_os_temp_path` and
  `msr_os_make_exe` for the driver (decision 197).
- Stage 6, the native backend (`compiler/native.msr`, `hoist.msr`):
  `messerc build`, `run` and `test` take `--native` and make x86-64 code
  through NASM, as `messer` does. `messer emit-c --native` prints the
  assembly; `messerc` prints the same, byte for byte, on every `.msr` file,
  for Windows, Linux and macOS, with and without `--release`.
  `messerc test tests/programs --native` passes 223/223 with the same output
  as `messer`, on Windows and Linux, and a `messerc` built with `--native`
  makes the same C and assembly. `make test` checks this
  (`test-selfhost-native`).
- `--native` gives the same assembly on every system: locals of equal
  weight keep the order they were found in instead of the C library's sort
  order. The runtime has `msr_os_arch` (decision 198).
- Stage 7, `messer fmt` (`compiler/fmt.msr`): `messerc fmt` formats as
  `messer fmt` does, with `--check`, `--stdout`, `--stdin`, folders and the
  project. It gives the same text on every `.msr` file and on thousands of
  randomly re-spaced copies of them, on Windows and Linux.
- `messer fmt` fixes (decision 199): formatting twice now changes nothing
  when a comment line hangs under a line that opens a block, and a file
  that starts with a byte order mark and a string is formatted instead of
  being read past its end. The runtime has `msr_io_read_stdin` and
  `msr_io_write_raw`.
- Stage 8, the rest of the commands (`compiler/audit.msr`, `ide.msr`,
  `pkg.msr`): `messerc audit`, `ide` (with `--stdin`), `new`, `init`,
  `add`, `install`, `update` and `remove` work as `messer`'s do, and
  `messerc run` / `build` / `test` fetch a project's packages first and run
  its main file when no file is given. Every command of the C compiler now has
  its port; `make test-selfhost` compares `audit` and `ide` on every file
  (decision 200).
- The bootstrap (decision 201): `make bootstrap` writes the compiler's own C,
  `build/messer-bootstrap.c` (7.3 MB, the same on every system), from which a
  C compiler alone builds `messer`. Each release carries it, with its
  SHA-256. `make test-bootstrap` builds a compiler from it with gcc and checks
  that it writes the same C again. `messerc` prints `messer`'s help and
  messages, and `emit-c` takes `-o <file>`. The downloads and `make install`
  carry `runtime/messer_rt.h`, which the compiler in Messer reads.
- The C sources are retired (decision 202): `messer` is now the compiler in
  `compiler/`. `make` fetches the last release's `messer-bootstrap.c` (once,
  checked against its SHA-256; offline, put one at `build/stage0.c`), builds
  it with gcc, and has it compile `compiler/` into `build/messer`.
  `make test` checks that this `messer` and the compiler it builds from
  itself do the same on every command and file.

## Phase 6 (in progress)

- Release 0.2.0: everything below down to (and including) the stack traces:
  projects and packages, `messer test` and `messer fmt`, and eleven new
  libraries.
- New libraries:
  - `hash`: SHA-2 (224 to 512), SHA-3, HMAC, MD5 and SHA-1 (for checksums),
    CRC-32, hex.
  - `crypto`: `hash_password` / `check_password` (PBKDF2-HMAC-SHA-256,
    600,000 rounds), `encrypt` / `decrypt` (AES-256-GCM, any change
    detected), keys, constant-time `equal`. Both use the mbedTLS already in
    Messer, linked only into programs that use them.
  - `uuid`: random UUIDs (`v4`) from the secure generator.
  - `bytes`: numbers to and from bytes (8 to 64 bits, both byte orders,
    floats) and a `Reader` for binary formats.
  - `term`: colors and styles that turn themselves off when the output isn't
    a terminal (or `NO_COLOR` is set), the terminal's size, `read_key()` for
    single keys (arrows, Enter, Ctrl+letter), cursor control.
  - `toml`: TOML 1.0 into `json.Json`, or straight into a struct with
    `toml.decode[T]`.
  - `sqlite`: SQLite 3.54 (vendored, public domain, linked only when used):
    `?` values of every kind, rows by column name, `query_as[T]` into
    structs, transactions. `messer audit` reports SQL built from data.
  - `gzip` and `zip`: Messer's own DEFLATE (inflate of any stream; deflate
    with hash chains and per-block Huffman codes, within 1% of zlib on a test
    set), gzip / zlib / raw formats, zip archives in memory or as files, a
    size limit against zip bombs, and `zip.extract` that refuses names
    leaving its folder.
- `messer fmt`: one layout for Messer code (4-space blocks, spaces around
  operators and after commas and colons, `f(x=1)`, comments lined up as
  they were, no trailing spaces, at most two blank lines). It changes only
  spacing, keeps strings and comments byte for byte, and checks that the
  result lexes to the same tokens before writing anything. `--check` for
  CI, `--stdout` for editors. The repo's own library, examples and tests
  are formatted with it.
- Projects and packages: `messer new name` makes a project (`messer.toml`,
  `main.msr`, a module, a test), `messer init` turns a folder into one, and
  `messer run` / `build` / `test` with no file use it. `messer add <git url>`
  (`--tag`, `--branch`, `--rev`) fetches a package and its own dependencies
  into `.messer/packages/` and pins every commit in `messer.lock`;
  `messer update`, `remove` and `install` maintain them, and a build fetches
  missing packages itself. git runs without a shell, and URLs that look like
  options or name git's command-running transports are refused.
- Imports from folders: `import game.physics` is `game/physics.msr`, used as
  `physics`. Modules are found next to the importer, at the project's root,
  in packages, then in the standard library. Two modules with the same name
  in different folders no longer clash.
- `messer test` runs test functions: `fn test_...()` (or `-> !`) in a file,
  each in a process of its own so a panic fails only that test, with what it
  printed, the panic and its stack trace shown for a failure. With no folder
  it finds `test_*.msr` and `*_test.msr` files under the current one; a
  filter picks tests by name. Files with `# expect:` comments work as before.
- `assert a == b` (and `!= < <= > >=`) without a message says the condition
  as written and the value of each side that isn't a literal.
- Stack traces: a panic shows where it happened and each call that led
  there, with files and function names (`at helper.msr:2 in helper.pick`,
  `called from main.msr:5 in middle`); recursion is folded into one line
  with a count. Both backends; off in `--release`. A panic inside an
  imported module used to name the main file. Programs get 64 MB of stack
  (8 MB before) on Windows, Linux and macOS.
- Release 0.1.1: the hardening and faster builds below, and macOS on Apple
  silicon compiling programs with threads again.
- Hardening, from a review of the whole project:
  - `http.serve` refuses requests two programs could read differently
    (request smuggling): `Transfer-Encoding` with `Content-Length`, encodings
    other than `chunked`, header names with spaces or other bytes outside
    RFC 9110's set, folded headers, junk after a chunk size, control bytes in
    the request target. All the headers must arrive within `read_timeout`
    however slowly they come (408), and a body gets `read_timeout` plus a
    second per 64 KB.
  - A panic in an `http` handler costs that request a 500, not the server:
    the connection's thread ends and the server goes on (a WebSocket after
    its handshake is just closed). New: `Conn.panic_closes()`.
  - HTTPS servers: the TLS handshake runs on the connection's own thread, so
    a client that connects and says nothing no longer holds up the others.
  - `random` gives each thread its own generator (threads used to get the
    same number every time). New: `random.token()`, `secure_bytes(n)` and
    `secure_between(lo, hi)`, from the system's secure generator.
  - `path.safe_join(folder, p)`: `p` (a request's path, an uploaded name)
    kept inside `folder`; `..`, drives and NUL bytes refused.
  - A NUL byte in a path is refused by every file function (it cut the path
    short: `"evil.bat\0.txt"` opened `evil.bat`); in an `os.run_args`
    argument too. On Windows, `run_args` refuses to pass a `.bat` / `.cmd`
    file an argument with `& | < > ^ % ! " ( )`, which cmd.exe would run.
  - The http client: credentials are dropped on a redirect from https to
    http; a body without a length stops being read past `max_body`.
  - `websocket.upgrade` / `serve` take `origins=[...]` (other pages get 403)
    and `idle_timeout`.
  - `net.Conn.deadline`: a time by which reads must finish.
  - `messer audit` also reports: files read at paths built from data,
    `path.join` with data, `run_args` whose program comes from data,
    `random` used for something named like a secret (high), WebSocket
    servers without `origins`, and `websocket.serve` as a listener.
- Memory and correctness:
  - Inside `with arena`, sending a value that holds memory on a channel from
    outside the block (or passing such a channel to a call) is a compile
    error: the channel kept freed memory (C backend).
  - Freeing a long linked list (or any chain of boxed fields) is a loop, not
    a recursion: half a million nodes overflowed the stack before.
  - Native: a method that changes its receiver now sees its arguments as
    they were at the call (`b.reset(b.nums)` saw its own changes).
  - Text that isn't valid UTF-8 (a txt holds any bytes): `len`, `for`,
    `[i]`, slices and `ord` follow one rule and agree; `ord` of a broken
    character is 0xFFFD. New: `text.byte_len(s)`.
  - C backend: `xs += xs` on a list compiles; a chain of thousands of `+`
    compiles (the C is split into variables); lists nested more than 32 deep
    are an error instead of megabytes of C.
  - A wrong `extern` (a C function that doesn't exist, or other types than
    C's own declaration) is reported as that, not as a bug in Messer.
- Faster builds:
  - A build cache: an unchanged program reuses its executable (about 50 ms
    instead of about 700 ms on Windows; `MESSER_CACHE=off` turns it off).
  - `--native` assembles with NASM's `-O1`: a 1,000-function program took 3
    minutes, now 0.4 seconds.
  - The checker looks names up in a hash table: 8,000 functions checked in
    0.07 s instead of 3.4 s. The C compiler gets `-pipe`.
- A program that can't be found says why: the folder it looked in, a file
  saved as `name.msr.txt` (Notepad adds `.txt` and Windows hides it, with the
  command to rename it), a name given without `.msr`, or a folder given
  instead of a file.
- Servers: a thread per connection (`http.serve` / `serve_on` and
  `websocket.serve`, up to `max_clients=1000` at once; `threads=` is gone). A
  server that stops lets idle keep-alive clients go within a second, instead
  of waiting out their `read_timeout`.
- `websocket.upgrade(req, on_socket)` inside an `http.serve` handler, so pages
  and WebSockets share one server; `Request.conn` is the connection a request
  came on.
- Sockets close themselves: a `net.Conn`, `Listener` or `Udp` closes when the
  last copy of it goes away (`close()` still closes at once). New:
  `Listener.is_open()`.
- `t.done()`: whether a spawned thread has finished, without waiting.
- Lambdas can fail: `fn(x) => try f(x)` is a `fn(...) -> R!`, and a lambda
  passed where an `R!` function is wanted is one.
- Fixed (native backend): copying a struct whose one counted field is a
  channel or a task retained it as text (heap corruption).
- Networking, steps 3 to 5: `http` and `websocket`, both written in Messer.
  `http` client: `get` / `head` / `delete` / `post` / `put` / `post_json` /
  `post_form` / `request`, HTTPS, redirects (POST after 301/302/303 becomes GET,
  credentials stay with their host), `Content-Length`, chunked and
  until-close bodies, `100 Continue`, header injection refused, `r.json()`.
  `http` server: `serve` / `serve_on` on a pool of threads with keep-alive,
  `Request` (path %-decoded, query, headers, body, `json()`, `form()`) and
  helpers (`text`, `html`, `json_response`, `redirect`, `not_found`); a
  handler that raises answers 500; `..` paths, oversized bodies and headers,
  bad request lines and silent clients are turned away first. `websocket`:
  `connect` (ws:// and wss://), `send`, `send_binary`, `ping`, `receive`
  (fragments joined, pings answered, protocol errors closed with the right
  code), `close`, and `serve` / `serve_on`. Also `base64` (both alphabets).
  Tested against loopback servers on both backends, and against GitHub's API
  and a public WebSocket echo server.
- Fixed: a generic function returning `T!` was refused ("only for return
  types"), and a keyword argument inside a generic function's body crashed the
  compiler (the argument list was grown in arena memory).
- Networking, step 2 of 5: TLS. `net.connect(..., tls=true)` encrypts a
  connection with Mbed TLS 3.6.8 (vendored in `runtime/vendor/mbedtls`, TLS 1.2
  and 1.3), checking the certificate and the host name against the system's
  trusted roots (the Windows certificate store, the Linux CA bundle, macOS's
  `/etc/ssl/cert.pem`; `SSL_CERT_FILE`, or `ca_file=` per connection).
  `net.listen(..., cert_file=, key_file=)` is a TLS server. Errors say why a
  certificate isn't trusted (expired, another name, unknown signer). mbedTLS is
  built once (`build/libmesser_mbedtls.a` and the glue `messer_tls.o`, in the
  downloads) and linked only into programs that use the network.
  `messer audit` reports `verify=false` (high) and servers (info). Tests use
  certificates in `tests/certs`, whose CA key was destroyed.
- Networking, step 1 of 5 ([docs/NETWORKING.md](docs/NETWORKING.md)): `url`
  (parse, quote, query strings; refuses spaces and control characters, so a URL
  can't carry extra HTTP headers) and `net` (TCP clients and servers, UDP, name
  lookup, a timeout on every wait, clear errors). Sockets are handles into a
  table, so a closed one is an error, not someone else's socket. On Windows
  `ws2_32.dll` loads on the first network call; the C backend leaves the socket
  code out of programs that don't use it. Next: HTTPS (mbedTLS), `http`,
  `websocket`.

- `--native` on Linux (x86-64) and Intel Macs, not just Windows: the same
  generated code, assembled as ELF or Mach-O, with the runtime taking the Windows
  x64 calling convention (`ms_abi`) and C functions called through small wrappers.
  Threads, `extern fn`, every test program and the examples work, with the same
  output as the C backend. It needs NASM (`sudo apt install nasm`, `brew install
  nasm`); on ARM (Apple silicon, ARM Linux) `--native` says it makes x86-64 code.
  The Linux and macOS downloads carry the native runtime, `make install` puts it
  in `<prefix>/share/messer`, and CI runs both backends on Linux and an Intel Mac.

- Release 0.1.0 packaging: the Windows download carries its own gcc and NASM
  (`toolchain\`, found next to `bin\` before PATH), so nothing else needs installing;
  one-line installers (`install.ps1` for Windows with a Settings > Apps uninstaller,
  `install.sh` for Linux/macOS); `make install` / `uninstall` with `PREFIX`.
- Windows executables are linked statically (`-static`): a program that uses threads
  no longer needs `libwinpthread-1.dll`, so what you build runs on any Windows PC.
- Linux: builds and passes the whole test suite (C backend). Fixed on the way: a
  missing `-lm` and `<limits.h>`/`<stddef.h>`, the POSIX branch of `os.run_args`,
  finding `lib/` when run from PATH (`/proc/self/exe`; macOS `_NSGetExecutablePath`;
  `<prefix>/share/messer/lib`), and regex `\w`/`\s` beyond ASCII (UTF-8 character
  tables). The compiler calls `cc` there; macOS skips the ELF-only linker flags.
  CI tests Windows, Linux and macOS.
- `from module import name as other`: rename any imported name; `from module import *`
  for every public name.
- `upper()` / `lower()` change every letter with a case (`é` → `É`, Greek, Cyrillic),
  as Python does; ASCII text keeps its fast path.
- `...` is a placeholder, like `pass` (as in Python): `fn todo(): ...`, an empty
  `struct`, a `match` case that does nothing. A function whose whole body is `...`
  is a stub even when it must return a value: it compiles, and calling it stops
  the program with "f isn't written yet". `assert false` ends a path like
  `return`, and `assert` works in compile-time constants.
- Errors that name the Messer spelling for two more habits: `-> none` / `-> None`
  / `-> void` ("a function that returns nothing has no '->'") and a type written
  before the name, `txt line = ...` or `list[int] xs = []` ("write line = ..."
  or "xs: list[int] = ...").
- `input()` drops the byte order mark Windows PowerShell puts before piped input
  (`"41" | messer run x.msr` read `"﻿41"`, which isn't a number).
- Ready-made Linux (x64, arm64; linked statically) and macOS (one download for
  Apple silicon and Intel) downloads, built by `.github/workflows/release.yml`;
  install.sh uses them and builds from source only where there is none. The
  benchmarks (`bench/`) are published with the README's numbers.
- Installers find the latest release without the GitHub API (no rate limit), and
  install.ps1 no longer stops when VS Code prints a warning while installing the extension.
- Security (see SECURITY.md): `messer audit` (shell commands built from data, `unsafe:`,
  `extern`, secrets in the source, paths and patterns from data); `os.run_args` /
  `os.output_args` run programs without a shell; every executable hardened (stack
  canaries, fortify, ASLR, DEP/NX); the compiler finds tools on PATH only (no binary
  planting), keeps temp files private on POSIX, caps compile-time memory; the parser's
  exponential `{{{...}}}` case fixed; fuzzers in `tools/fuzz` (compiler; regex checked
  against Python, json, csv, numbers); fixes they found: `json` with huge numbers,
  regex empty matches next to empty matches and `\B` on empty text (now as Python).
- VS Code 0.4.0: completion (fields, methods, enum variants and module members after a
  dot; your names, built-ins and keywords elsewhere); `messer ide` also reports types
  and modules.
- Standard library: `args` (flags, options with defaults, required options,
  positionals, `rest`, `--`, `--help`, clear errors).
- `enumerate("text")` gives its characters with their positions, as in Python.
- The leak check no longer counts a library error message nobody read.
- Functions with type parameters: `fn empty[T]() -> list[T]`, called `empty[int]()`.
- `json.encode(v)` / `json.to_text(v)` and `json.decode[T](j)` / `decode_text[T](s)` /
  `read_as[T](path)`: your structs (nested, recursive, with lists, dicts, optionals and
  defaults) to and from JSON, with errors that say where (`at items[1]: missing the
  field 'name'`).
- Standard library: `regex`, on a linear-time engine (a Pike VM in the runtime):
  search, full/starts, find_all, matches, replace with `\1`/`\g<name>`, replace_fn,
  split, named groups, flags; no pattern can make a search hang (no backreferences
  or lookaround in exchange). Panics from library code no longer show `at file:0`.
- `json` upgraded: parsing reads the text in place (305 → 125 ms on 1.4 MB, half the
  memory; now 1.8× faster than Python's C `json`), writing escapes in the runtime (2×
  faster than `json.dumps`); new `read`/`write` for files, `v.path("a.b.0")`,
  `is_txt()`/`is_array()`/..., `pretty_with(v, indent)`, `object_of(dict)`.
- The Messer logo: the Hebrew mem (מ, for מסר, *message*) with a code prompt,
  teal and amber (`assets/logo`). It is `messer.exe`'s icon, the VS Code extension's
  icon and the icon of `.msr` files in VS Code.
- Editor support: `messer ide` reports every name with its kind, type,
  definition and docs; the VS Code extension uses it for hover types, errors as
  you type, go to definition, highlights, the outline and colors by meaning.
- Docstrings: `#` comments above a declaration and `"""text"""` first in a
  function, struct or file document it (a string statement does nothing).
- Standard library: `scan` (a `Scanner` cursor with line/column, readers for
  names, numbers and strings, and `tokenize` with operators, keywords and
  comments): what Flex is used for, without generated code.
- Standard library: `csv` (RFC 4180 reading and writing, records by header).
- Standard library: `datetime` (`now`, `parse` ISO dates and times, strftime-style
  `format`, `add_days`/`add_months`, differences, local time zones).
- Standard library: `collections` (`Deque[T]`, `count`/`most_common`, `chunks`,
  `windows`, `flatten`, `unique`, `group_by`, `index_of`).
- List literals type an empty `[]` or `{}` element from its neighbors:
  `[[1, 2], [], [3]]`.
- Raw strings: `r"C:\new\file.txt"` and `r"""..."""` keep the text exactly as written (no
  escapes, no `{interpolation}`), for Windows paths and JSON in the source.
- Standard library: `json` (`parse`, `dump`, `pretty`, and a `Json` value
  whose `get`/`at` give null for missing parts, so lookups chain).
- Standard library: `os` (list, walk, make and remove folders, sizes and
  times, run programs and read their output) and `path` (join, name,
  parent, ext, normalize).
- Standard library: `log` (`log.info(...)`, levels from `LOG_LEVEL`, and
  `Logger` with a name, level and file).
- `if not v: return` keeps an immutable optional narrowed through method
  calls on it (`v.lower()`), since nothing can change it.
- Native: long sums of list reads (`up[c - 1] + up[c] + ... + dn[c + 1]`)
  keep their running total in a register.
- Standard library: `heap` (Python's `heapq` on a plain list: `push`, `pop`,
  `peek`, `push_pop`, `make`) for priority queues.
- `ord(ch)` and `chr(n)`, as in Python: code points of any Unicode
  character (`ord("€") == 8364`); ASCII `chr` allocates nothing.
- Wrapping operators `+%` `-%` `*%` for hashes, random number generators and
  checksums: `h = (h ^ b) *% 1099511628211`. Integers only; `+ - *` keep
  stopping the program on overflow.
- Native: a repeated value inside a bigger repeated value is now shared in
  every copy (it was only in the first two), so unrolled neighbor sums like
  `g[((r + dr) % w) * w + (c + dc) % w]` compute 6 modulos instead of 15:
  a 400x400 grid sum 139 -> 96 ms (nested lists 167 -> 110 ms, on par
  with C).
- Native `text.split` is 1.25x faster (2x slower than C -> 1.56x): the
  library's arguments are lent in place, its byte-length and view helpers
  are inlined, one-byte separators are searched without a compare call
  (both backends), and the runtime writes text results in a way the
  processor can read straight back (this helps concat, slicing, `s[i]` and
  `for ch in s` everywhere).
- Interface methods can take `var` parameters (`fn run(var w: World)`): a
  system changes the world it is given, with no copy.
- `text.parse_int` / `text.parse_float` read common numbers in place (no
  copy, no C library call; same results, checked on 4 M strings): 28 ms ->
  under 1 ms for 200 k numbers.

- Generic structs (decision 169): `struct Heap[T]:` with `Heap[int]()`,
  `var h: Heap[int] = Heap()` or `Box(5)`; instances are ordinary structs
  (methods, defaults, recursion through `Node[T]?`, modules).
- `out = out + x` is `out += x` (it copied the text every time); `text.reverse`
  is linear.

- Second round of testing (decisions 166-168):
  - Fixed (C backend): a changing method called on a dict element
    (`d[k].bump()`, `self.d[k].bump()`, `dl[1][0].bump()`) changed a copy.
  - Fixed (native): `t[i][j] = t[i][j - 1] + 1` copied the row on every
    write (the read held a reference to it): 45x slower than C, now on par.
  - Native: small getters and setters (`m.get(r, c)`, `m.set(r, c, v)`)
    become the field access they wrap (10x faster in a matrix solver);
    struct field defaults built by comprehensions (`xs: list[int] = [0] * 4`)
    and `+=` on an element whose index calls (`heat[int(y)][int(x)] += 1.0`)
    compile.
  - `var st = d.get(k) ?? Stats()` takes the value out and puts it back for
    any default (it copied the struct's list every time: quadratic).
  - The lost-change warning covers plain structs, copies of whole
    variables, and a last change nothing reads after re-pointing a variable
    (the Python trie habit `node = node.children[ch]` ... `node.is_word = true`).
  - Python habits: `h[p], h[i] = h[i], h[p]`; tuples compare and sort
    element by element (`(d1, n1) < (d2, n2)`, `pairs.sort()`); `"-" * 10`;
    `max(xs)` / `min(xs)`; `{x:.2f}` and `{n:5d}`; `"{"` and `"{}"` in text.
  - Hints for `class`, `def`, `f"..."`, `xs[::-1]` / `xs[1:3]`, `x is None`,
    `try:` / `except` blocks, `xs.extend`, a keyword used as a method name,
    a `{` that opens an interpolation, and untyped lambda parameters.
  - `int(x)` of an out-of-range float prints the number as `print` does.

- Native text and dicts closer to C (decision 165): `s.repeat(n)` fills by
  doubling (it called `memcpy` once per repetition: 1 M cache operations
  250 -> 156 ms natively); `len(s)`, `s[i]` and comparisons with a
  one-character literal (`ch >= "0"`) are inline for ASCII text (a tester's
  calculator 422 -> 281 ms, C 219); `d.remove(k)` searches once.
- Native dicts with int keys hash and compare inline in `d[k] = v` and
  `remove`, entries are copied without C library calls, and a list of
  structs is released field by field without a descriptor walk per
  element: a tester's cache eviction loop 547 -> 375 ms (C 328), the LRU
  156 -> 125 ms, binarytrees 250 -> 234 ms.

- Trees (decision 164): `n.left = insert(n.left, k)` moves the child out of
  its box, `var n = node` inside `if node:` moves the value out at node's
  last use, and `root = insert(root, k)` moves root in. The testers'
  binary search tree: native 328 -> 219 ms, C backend 172 -> 156 ms.
  Natively, a boxed field passed to a function that only reads it
  (`inorder(node.left, out)`) is lent from inside its box, as C does.
- Speed gaps found by testing (decisions 161-163):
  - Numbers become text without the C library: same output, 7-13x faster
    (2 M ints 246 -> 33 ms, full-length floats 2,138 -> 164 ms, `{x:.2}`
    430 -> 32 ms).
  - Native loop clean-up (`hoist.c`): tiny constant loops unrolled, values a
    loop doesn't change computed before it, repeated values computed once.
    The testers' grid loops: 161 -> 56 ms and 318 -> 199 ms.
  - Native box and closure counts inline, boxed fields read and freed by
    the type's own code: the testers' binary search tree 469 -> 328 ms.
- Syntax gaps found by testing (decisions 157-160):
  - `match` gives a value: `return match s:` / `x = match c:` with one
    value per case (a case may `raise`).
  - `xs.sort(key=f, reverse=true)` and `sorted(xs, key=f, reverse=true)`:
    keys computed once, stable, elements moved without count changes.
  - Optionals narrow after `if p == none: return`, on fields
    (`if self.cache != none:`, `if p.next != none:`) and in
    `while cur != none:` / `while cur:`, until the first statement that
    could change them (`cur = cur.next` still reads the value).
  - Python spellings: `range(n)` / `range(a, b, step)`, `[0] * n`,
    `d.get(k, default)`, `for (a, b) in`, `assert cond, msg` without
    parentheses, `x if c else none` as an `x?`.
  - Errors for Python names point at Messer's: `s.split` -> `text.split`,
    `args()` -> `sys.args()`, `int(s)` -> `text.parse_int` (the old message
    still said "phase 2"), `s.strip()` -> `s.trim()`, `open()` -> `fs`...
  - Fixed (C backend): passing a `T` to a kept `T?` parameter (one the
    function stores or returns) didn't add a reference, so each call
    released the caller's value once too often.
- Memory gaps found by testing (decisions 155-156):
  - `for k in d: d.remove(k); break` (evicting a cache's oldest entry) no
    longer copies the dict: a loop that leaves right after changing what it
    loops over reads it in place. Dicts remember their first live entry, so
    looping from the front doesn't rescan removed ones, and natively a
    loop's own reference ends with the loop (a `remove` just after it used
    to copy). 1 M evictions: 3.6 s -> 0.32 s (C), 14 s -> 0.48 s (native);
    an LRU cache class: 9.0 s -> 0.56 s natively.
  - The compiler's first warning: changing a copy that is never used again
    (`var n = tree.nodes[i]; n.seen = true`) says the change is lost and
    shows how to write it back. Tests can check warnings with
    `# expect-warning:`. New tests `dict_loop_change.msr`,
    `warn_lost_change.msr`.
- Recursive types (decision 154): a struct can hold an optional of itself
  (`left: Node?`), and an enum's variant can hold the enum (`Add(a: Expr,
  b: Expr)`). The compiler stores such a field in a counted box of its own
  and frees it, so binary trees, linked lists and expression trees need no
  `list[...]` workaround. Values keep value semantics: a box is replaced
  whole, never changed in place. Both backends; no leaks in a churn test.
  Also, printing `p?.f` of a struct field compiles in the C backend (it
  took the address of a temporary). New tests `recursive_types.msr`,
  `error_boxed_fields.msr`.
- Fixes from first-time-user testing (12 programs written from the
  cheatsheet alone):
  - A function called in a loop that sends its argument to a channel no
    longer hands over freed memory (decision 153). It gave garbage in C and
    crashed natively.
  - Native: a variable read only by a `spawn`'s arguments is kept alive. It
    could share a register with another, so `spawn w(xs[k * n // 4..])`
    got empty slices.
  - Native: `float(f() except: 0)` converts the int (it printed `0.0`).
  - A struct holding an optional or a tuple of itself (`left: Node?`) is
    reported as infinitely large, like a struct holding itself. It used to
    crash the C compiler or miscompile natively.
  - `<` on tuples, enums and other non-numbers is a clear error instead of
    broken generated C.
  - A recursive type is reported once, not once per field.
  - New tests `spawn_send_args.msr`, `error_recursive_optional.msr`.
- Native cheaper variable reads (decision 152): `if x:` right after
  `x = d.get(k)` jumps from the get's two ways instead of storing the flag
  and testing it again; text, list or enum arguments that are places go to
  an inlined body by address, straight into the parameter's register; a
  computed list index goes straight into `r8`. tiny 16x: ~766 → ~760 ms.
  New test `native_read_paths.msr`.
- Native optional tests (decision 151): `if x:`, `x == none` and
  `x != none` on an optional compare its flag word with 0 and jump, two
  instructions instead of six. A new profile of tiny: `eval` 24%,
  `msrn_dict_find` 15%, `exec` 12%. tiny 16x: ~786 → ~776 ms.
- Native lean dict lookups (decision 150): `d.get(k)`, `k in d` and `d[k]`
  with a text key take a path in the runtime that calls nothing (no generic
  key comparison, no `memcmp`); other keys and the strong hash go through a
  separate function. tiny 16x: ~798 → ~773 ms (runtime alone, same
  program). New test `native_dict_lean.msr`.
- Native results passed through (decision 149): `return f(...)` and
  `return try f(...)` returning text, a list or an enum hand `f` the
  caller's result slot, so the value isn't copied and then emptied. tiny's
  `eval` returns `binop`, `call` and `lookup` this way. tiny 16x: ~836 →
  ~801 ms; the other benchmarks' code is unchanged. New test
  `native_return_into.msr`.
- Native scoped temporary zeroing (decision 148): a temporary slot made
  only inside `if` branches or `match` cases is zeroed when those begin, not
  on every call. tiny's `eval` no longer zeroes 13 words on entry; the other
  benchmarks' code is unchanged. tiny 16x: ~859 → ~839 ms.
  `native_scoped_locals.msr` gains calls that fail inside a case while its
  temporaries are held.
- Native scoped register saves (decision 147): a callee-saved register
  used only inside `if` branches or `match` cases is saved and restored by
  those, not on every call; inlined helpers count where each copy is. tiny's
  `eval` now saves 2 registers on entry instead of 9, and each case saves
  the few it uses. tiny 16x: ~859 → ~830 ms.
- Native scoped locals (decision 146): a text, list, enum or struct
  variable used only inside one `if` branch or `match` case (outside loops)
  is emptied when that block begins and released when it's left, by its end,
  a `return` or a failure, instead of on every call of the function. tiny's
  `eval` no longer empties and checks ten locals per node. tiny 16x: ~990 →
  ~870 ms. New test `native_scoped_locals.msr`.
- Native inliner widened (decision 145): methods called on `self` from the
  same struct, functions that can fail (`raise` and `try` inside), and
  functions returning text, lists or enums are inlined too; so are matches
  on numbers or enum parameters, returned numbers that make temporaries, and
  bodies of up to 12 statements outside loops. Calls in a `raise` message
  stay calls. tiny 16x: ~1,010 → ~995 ms (inlining its name lookup). New
  test `native_inline_wide.msr`.
- Native broadcasts in one instruction (decision 144): a float in a register
  spread across both lanes of a pair, or a pair's second half taken out into
  its own register, is one `pshufd` instead of a copy and an unpack (SSE2 has
  no `movddup`). nbody's inner loop went from 42 to 39 instructions; nbody 32M
  steps: ~1,830 → ~1,815 ms (hand C ~1,750). Only nbody's code changed among
  the benchmarks.
- Native floats worked on in place (decision 143): a float variable read
  for the last time lends its register to the variable made from it
  (`mj = m * mag`) or has the arithmetic done in it (`p.vz -= dz * mj`,
  stored from there); two new variables made together go straight into the
  first one's register; an inlined call's number arguments and `var` list go
  straight into its parameters; a loop with a constant end compares with it
  in place. nbody's inner loop went from 46 to 42 instructions. nbody 32M
  steps: ~1,910 → ~1,820 ms; 8M steps: 469 → 453 ms (hand C 1,750 / 438).
  New test `native_in_place.msr`.
- Native loop entries (decision 142): an inner loop over the same list as
  its outer loop, starting at `i + c`, takes its first element's address
  from the outer element's; loops ending at an unchanging local compare with
  it in place; an empty loop skips straight past, and each loop's
  rarely-run ordinary form moves to the end of the function. nbody 32M
  steps: ~2,050 → ~1,910 ms (hand C ~1,750).
- Native field pairs (decision 141): in a versioned loop, two statements in
  a row that change neighbouring float fields the same way (`p.vx -= ...`,
  `p.vy -= ...`), or make two float variables from neighbouring fields, run
  as one SSE2 statement with the same results bit for bit. A loop nested in
  another over the same list with the same end reuses the outer loop's list
  checks. nbody 10× run: ~595 → ~515 ms (hand C 438). Fixed: the C backend
  failed to compile `[S(...) for i in a..b]` when the list is stored as
  struct-of-arrays. New test `native_field_pairs.msr`.

- Native inlining (decision 140): a small plain function called inside a
  loop (number, bool or no result; plain statements; numbers or borrowed
  locals) has its body generated in place of the call, its locals in the
  caller's registers. nbody 10× run: ~610 → ~595 ms (hand C 438). New test
  `native_inline.msr`.

- Native loops over list elements two at a time (decision 139): a
  `for i in a..b` loop that only sets float elements (or int elements in
  `--release`) from elements at `i`, constants and unchanged variables
  computes two elements per SSE2 instruction, with the same results bit for
  bit. arrays 10× run: native 938 → ~670 ms (hand C ~655). New test
  `native_pairs.msr`.

- Native text-key dict stores on a lean path (decision 138): counting
  updates (`d[k] = (d.get(k) ?? 0) + 1`) and `d[k] = v` with text keys run a
  short runtime path for the usual case (an unshared dict), and inserting a
  key no longer hashes it twice. wordfreq 10× run: native 672 → ~550 ms, now
  level with the C backend (531; hand C ~480). New test `dict_txt_fast.msr`.

- Faster text keys (decision 137): text is hashed 8 bytes at a time instead
  of one byte at a time (both backends), and native dicts drop a word from
  every entry and skip the "same key as last time" text comparison unless
  the hashes already match. wordfreq 10× run: native 813 → 672 ms, C
  backend 641 → 531 (hand C 484).

- Native: managed values out of the stack where they can be (decision
  136). A borrowed text, list or struct (a parameter, `self`, a
  `for x in xs` element, a matched value) keeps its address in a register;
  `return Shape.Circle(r)` writes straight into the caller's result, and
  `x = f(...)` has `f` write straight into `x`; match arms bind fields
  straight into registers; a value stored and immediately reloaded is read
  from its register. Native interpreter (16× run) 1,047-1,078 → ~985 ms
  (hand C 563). New test `native_ptr_regs.msr`.

- Native arithmetic in registers (decision 135): expressions are computed
  straight into the variable's register (or a free scratch register)
  instead of always in `rax` / `xmm0` and copied, `x = x * k + c` works in
  place, inner loops' locals stop holding registers across the outer loop,
  and constant stores to list elements are one instruction. Native, 8-10×
  runs (hand-written C in brackets): arrays 1,125 → 922 ms (641), nbody
  688 → ~630 (438), mandelbrot 1,234 → ~1,170 (1,047), sieve 1,188 → 1,141
  (1,109). New test `native_regs.msr`.
- Speed against C, second round (decision 134). Big heap blocks (60 KB
  and up) start at staggered places within a 4 KB page, so loops over
  several equal-sized lists no longer stall on false store-to-load matches.
  `[x for i in a..b]` makes its room once (a constant x is written in one
  call natively). Native: locals of loops that follow one another share
  registers, loop heads are 16-byte aligned, and `a*a - b*b` needs one move
  instead of three. 8-10× runs, CPU time (hand-written C in brackets):
  arrays C backend 766 → 672 ms (641), sieve C backend 1,297 → 1,063
  (1,109) and native 1,531 → 1,188, mandelbrot native 1,453 → 1,234
  (1,047). New test `list_fill.msr`.
- Speed against C, benchmark by benchmark: native divides by constants
  with a multiply (or a shift) instead of a divide instruction and matches
  enums through a jump table; both backends do `d[k] = (d.get(k) ?? 0) + 1`
  with one lookup. wordfreq (10× run): native 1,438 → 828 ms, C backend
  703 → 641 ms (hand-written C 469). New tests `const_div.msr`,
  `dict_update.msr`.
- Text values are 16 bytes instead of 24 (a text is at most 2 GB): lists
  of text, dict keys and enums holding text take a third less memory;
  native about 3% faster on the interpreter, the rest unchanged.
- Native: a peephole pass over the generated assembly (jumps over jumps,
  jumps to the next line, register round trips): about 1.5%. Short text
  equality uses two overlapping word loads (both runtimes). An inliner was
  measured first and set aside: the interpreter's small hot functions are
  only ~7% of native time (decision 131).
- C backend: functions that can fail return their value and report a
  failure through a per-thread flag (as native does) instead of a result
  struct. Interpreter (16× workload): ~898 → 766 ms, 1.36× hand-written C;
  threaded build run single-threaded 922 → 813 ms.
- Messer's own free lists for small heap blocks (16-byte size classes up
  to 512 bytes; per thread while threads run). Interpreter (16× workload):
  C backend ~977 → ~900 ms (1.6× hand-written C), native 1,172 → ~1,100
  (1.95×); binarytrees C 266 → 141 ms, native 375 → 266 ms; four
  interpreters at once 380 → 365 ms (C), 490 → 430 ms (native).
- `except` inside expressions: `print(parse(s) except: 0)`,
  `total += parse(s) except: 0`, `return load(p) except e: "failed: {e}"`
  (in brackets, arguments, list items, lambda bodies, return values, after
  `+=`). It runs in order and only when reached. New test `except_expr.msr`.
- Channels: `ch = channel[T]()`, `ch.send(v)`, `ch.recv()` (`T?`),
  `ch.close()`, `for v in ch:`; a recv that could only wait forever panics
  with a message instead of hanging. Both backends; new test `channels.msr`.
- Speed round against the hand-written C interpreter (16× workload, CPU
  time; C 563 ms): C backend 1,203 → ~960 ms (2.1× → 1.7×), native
  1,797 → 1,250 ms (3.2× → 2.2×). `try f()` hands its result on without
  repacking it, `return try f()` returns the result whole, enum counting
  tests the tag before calling out (both backends; native also zeroes only
  the tag of such slots on entry), dict `get` is inlined, and native looks
  up `frames[i].get(k)` in place. Counts in a program that spawns are atomic
  only while another thread runs: its single-threaded parts cost 2-4% more
  instead of 16%. Tried and dropped: passing wide read-only parameters by
  address (3% slower). Then native: a borrowed `x = d.get(k)` copies the
  value without counting it (1,242 → 1,164 ms, 2.1× C); new test
  `borrowed_get.msr`.
- Threads: `t = spawn f(args)` runs f on a thread of its own and `t.wait()`
  gives its result (an error arrives there too). Values are copies, so
  threads can't race on anything; big data is shared between threads, not
  copied. Programs that spawn count references atomically (about 15% on
  their single-threaded parts); others pay nothing. Both backends (native:
  locked counts and a per-thread error slot).
  New test `threads.msr`; `examples/tiny/tiny_par.msr` runs several tiny
  programs at once (4 at once: 336 ms, against 595 ms for the hand-written
  C version run 4 times).
- A hand-written C version of the tiny interpreter (`tiny_ref.c`) as the
  baseline. Messer's C backend went from 2.3× to 1.7× its CPU time and
  native from 4.0× to 2.7×: one allocation per new dict, results that
  share the space of their value and error, borrowed dict lookups, native
  arguments by address and packed temporaries, and the interpreter passing
  arguments straight into the new scope. `MESSER_PROFILE=1` works for both
  backends.
- A real program: `examples/tiny`, an interpreter for a small scripting
  language (lexer, parser, evaluator), part of `mingw32-make test` on both
  backends. Writing it found and fixed:
  - `var` names in `match` patterns: `List(var items): items.append(v)`
    changes the value where it is. The interpreter's list pushes went from
    copying the whole list each time to in place (7.4 s → 262 ms).
  - a bare `return` in a `-> !` function, and `not p` for an optional p.
  - matches read their value in place when nothing in them changes it, and
    values that can't change aren't copied around calls; `try f()` hands its
    value on; `for i, x in enumerate(xs)` no longer builds a list of pairs.
    The interpreter's reference count changes went from 14.1 M to 1.25 M,
    its time to 105 ms (C backend).
  - native: `xs.pop()` on its own for lists of text, lists or dicts;
    retain and release per type instead of a runtime walk; places passed by
    address; short text literals compared inline; `MESSER_PROFILE=1`
    samples where a native program spends its time.
  - `messer explain` says when a match had to copy its value, and why a
    value stored from a match or loop is shared.
- `messer explain` says why a variable kept a reference of its own: which
  variable changes (or may move) at which line while it's in use, or which
  line keeps text that could otherwise be on the stack. Functions used as
  values now hand over kept parameters too (calls through the value go
  through a wrapper that lends).

- More values on the stack: text made by `a + b` or `txt(x)` and lists of
  numbers like `[i - 1, i, i + 1]` that are only read (looped over, indexed,
  summed, compared, passed to a function that only reads them) no longer
  use the heap. Native code gives each its own area in the frame. A loop
  building such a list and text 3 M times: 1,096 → 199 ms (C), 911 → 420 ms
  (native). Fixed natively: text built on the stack inside a loop with a
  memory region could be overwritten after the region ended.

- Fewer reference counts again, found by recording where each remaining one
  comes from (`-DMSR_COUNT_RC_SITES`). A variable's last use on its branch now
  moves it (`if key in d: ... else: d[key] = v` hands the key to the dict, and
  `d[key] = (d.get(key) ?? 0) + 1` may read `key` first), and arguments that
  nothing in a call can change are no longer copied around it. The test
  programs went from 173 thousand count changes to 30 thousand, dict_stress
  from 156 thousand to 18 thousand.
- Reference counting only where values are really shared. Text that is only
  read (printed, compared, measured, looked up with `d[k]`, `d.get(k)` or
  `k in d`, or passed to a function that only reads it) is built on the stack:
  no allocation, no counting; `key = "{x},{y}"; if key in seen:` allocates
  nothing. Constant list literals (`[1, 2, 3]`, `["n", "s"]`) are built once,
  as static data. Methods hand over the parameters they keep, like functions
  (except methods an interface declares). `text.split` counts its pieces at
  once and a list of them is released with one change per run, so strbuild
  went from 2,000,004 reference count changes to 6. The counting build
  (`-DMSR_COUNT_RC`) now reports frees of unshared values apart from count
  changes: binarytrees makes no count changes at all (7.4 M frees, as C).
  `messer explain` lists text built on the stack and constant lists.
  3 M text lookups in a loop: native 2,101 → 574 ms; a constant list in a hot
  loop: 102 → 26 ms (C), 374 → 74 ms (native). New sections in
  `ownership.msr`.
- Fewer reference counts, in both backends: a new ownership pass (`own.c`).
  A variable that reads part of another one (`w = words[i]`, `n = p.name`)
  borrows it in place while nothing changes that other variable; `for x in xs`
  reads `xs` in place when the loop body doesn't change it; `d[k] = v` copies
  the key only when it is new; a function that keeps a parameter (stores or
  returns it) gets it handed over, so a caller's temporary or last use moves
  in; `var l = d.get(k) ?? []; l.append(x); d[k] = l` (and the same with list
  elements and fields) changes the list in place instead of copying it; and
  the native backend now moves variables at their last use like the C backend. binarytrees makes 7.4 M reference count
  changes instead of 22.3 M, wordfreq 6 thousand instead of 12 M (native
  binarytrees 520 → 477 ms). `messer explain` reports what was borrowed.
  Programs compiled with `-DMSR_COUNT_RC` print how many changes they made.
  New test `ownership.msr`

- Native backend, sixteenth slice: the slow cases. Loops get a memory region
  per iteration natively too (binarytrees 1029 → 520 ms, now faster than
  plain C), `for x in xs` borrows its elements, list literals are allocated
  at their exact size, retain and release of text and lists are inline,
  `while` loops of the shape `while v < hi: ...; v += step` are versioned
  like range loops (sieve 1.8× → 1.3× plain C), and dicts compare text and
  int keys inline (wordfreq 3× → 1.7×). Fixed a leak natively: `break` and
  `continue` skipped the release of a condition's temporary text. New test
  `native_slow_paths.msr`

- Native backend, fifteenth slice: the first optimizations. Range loops over
  lists check them once before the loop and then index with one
  instruction (falling back to the ordinary loop when a check fails),
  float registers are copied without false dependencies, appends are inline
  when the list has room, and a call's last argument goes straight into its
  register. arrays 459 → 160 ms, nbody 328 → 103, particles 610 → 171,
  mandelbrot 330 → 144, sieve 202 → 150, fib 73 → 58 (now 1.1× to 2×
  plain C, wordfreq 3×). New test `native_fast_loops.msr`

- Native backend, fourteenth slice: the standard library. The functions
  written in C behind `fs`, `text`, `random`, `sys` and `time` (files,
  searching and parsing text, seeded random numbers, arguments, environment,
  time, `sys.exit`) now compile natively, through small wrappers in the
  native runtime. New test `native_library.msr`; `slices_and_text.msr`,
  `stdlib.msr` and `regions.msr` now run natively

- Native backend, thirteenth slice: `var` number parameters and raw
  pointers. Numbers, floats and bools can be passed as `var` from
  variables, struct fields, and list, dict and pointer elements (written
  back at the element's own width, and kept when the function fails).
  `unsafe:` blocks compile `alloc[T](n)`, `free(p)` and `p[i]` for every
  number width, bools and structs of them, and pass pointers to C functions.
  Fixed `s += x` on a `var txt` parameter, which wrote to the wrong address.
  New tests `native_var_params.msr` and `native_pointers.msr`;
  `functions.msr` now runs natively

- Native backend, twelfth slice: the sized numbers `i8`-`u64` and `f32`.
  Arithmetic is checked against each type's range with the same messages as
  the C backend (and wraps in `--release` and `unsafe:`), `u64` divides,
  compares and prints unsigned, `<<` and `~` wrap, conversions check their
  range, and sized values work in lists (stored at their own width), struct
  fields, dicts, optionals, tuples, enums, parameters, results and closures.
  New tests `native_sized.msr`, `panic_u64_underflow.msr`,
  `panic_shift_u8.msr` and `panic_f32_to_i8.msr`; seven more existing tests
  now run natively

- Native backend, eleventh slice: interfaces. Structs boxed as interface
  values (implicitly or with `Shape(c)`), method calls through them with
  any result and argument kind (also methods that can fail), and interface
  values in lists, dicts, struct fields, optionals, tuples, closures and
  deferred blocks. A call costs one indirect call through a vtable of the
  struct's own methods. New test `native_interfaces.msr`; `interfaces.msr`,
  `modules.msr` and `edge_memory.msr` now also run natively

- Native backend, tenth slice: `defer`. Deferred blocks run when their
  block is left by falling off its end, `break`, `continue`, `return` (after
  the result is computed) or an error passing through (also at the top
  level, before the program exits), newest first; calls with `except`
  inside a deferred block work while an error is on its way out. New tests
  `native_defer.msr` and `native_defer_exit.msr`; `defer.msr` and
  `arena.msr` now also run natively

- Native backend, ninth slice: lambdas and function values. Closures that
  copy the variables they use (of every supported type, other closures
  included), curried and nested lambdas, named functions as values (also
  ones that can fail, with `except`), functions in struct fields, lists,
  dicts and tuples, passed, returned and swapped through `var` parameters,
  and `map`/`filter`/`any`/`all`. A function value is one pointer to a
  counted closure. New test `native_lambdas.msr`; `lambdas.msr` now also
  runs natively
- Fixed (C backend): a function type that takes or returns a list, an
  optional, a `T!` or a dict (`fn(int) -> list[int]`) produced C that didn't
  compile

- Native backend, eighth slice: tuples of every supported type. `(a, b)`,
  `t[0]`, `return a, b`, unpacking into new or existing variables (`_`
  skips), swaps and rotations of text and lists (`a, b = b, a`), `==`/`!=`,
  printing, tuples in lists, dicts, struct fields and optionals, tuple
  parameters and results (also `T!`), `for i, x in enumerate(xs)`,
  `zip(xs, ys)`, `d.items()`, and `for a, b in` loops and comprehensions.
  Tuples reuse the struct layout and descriptors. New test
  `native_tuples.msr`; `tuples.msr` and `dict_collisions.msr` now also run
  natively

- Native backend, seventh slice: errors. `T!` and `!` functions and methods,
  `raise` (text, `Error(...)`, a caught error raised again), `try` anywhere
  in an expression (also in conditions and arguments), `except` with or
  without a name, with a fallback or leaving with `return`/`break`/
  `continue`/`raise`, storing into locals, elements, fields and dict
  entries, `e.message`, `list[Error]`, and `fn main() -> !`. A failing call
  costs the caller one compare after the call; the error waits in a runtime
  slot and leaves each function the way `return` does, freeing what it
  held. New tests `native_errors.msr` and `native_error_main.msr`; the
  `errors.msr` and `uncaught_error.msr` tests now also run natively
- Fixed (both backends): `try f()` on its own line, for a function that
  returns `!`, was rejected as "does nothing", so such errors couldn't be
  passed up; `return none` in a `-> T?!` function didn't compile;
  `d[k] = f() except ...` panicked on a new key instead of inserting it;
  comparing two `Error` values produced invalid C

- Native backend, sixth slice: enums and optionals. Enums with or without
  data (constructors, `Color.Red`, `==`, printing, in lists, dicts and
  fields, enums holding lists of themselves), `match` on enums, ints, bools
  and text (bindings, `_`, `A | B`, literals; the matched value is a copy,
  so an arm may reassign the variable), and optionals of every supported
  type: `none`, `if p:` unwrapping, `?.`, `??` (also chained), `== none`,
  comparisons with plain values, optional parameters, fields, elements and
  results, `d.get(k)` as a value. Both reuse the struct layout and runtime
  descriptors with a tag word in front. New test `native_enums.msr`; the
  `enums.msr` and `optionals.msr` tests now also run natively
- Native backend, fifth slice: dicts with `int`, `bool` or `txt` keys and
  any supported value (numbers, text, lists, structs, dicts). Literals and
  comprehensions, `d[k]`, `d[k] = v`, compound updates, nested places
  (`d[k][i] = v`, `d[k].x += 1`, `rows[i][k] = v`), `in`, `==`, `len`,
  `keys`/`values`/`remove`/`clear`/`contains`, `for k in d`, and
  `d.get(k) ?? default` (the first optional the backend compiles). One
  runtime dict serves every key and value kind, with the C backend's layout:
  insertion order, an open-addressing index, copy on write, SipHash when
  keys collide on purpose. Evaluation order matches C (`d[k] = v`: value,
  key, dict; `d[k] += f()`: `f` before the lookup that may panic, for list
  elements and fields too). wordfreq compiles natively (284 ms vs 190 ms).
  New test `native_dicts.msr`
- Native backend, fourth slice: structs. Constructors (positional, keyword,
  defaults; fields evaluated in declaration order), field reads and
  assignments at any depth (`bag.items[0].qty += 1`, `self.pos.x = 0.0`,
  fields named alone inside methods), methods that change the struct or
  not (the receiver passes as a hidden `self` address), `==`/`!=`, printing
  and f-strings, lists of structs, structs holding lists of themselves,
  struct parameters, `var` struct parameters and results. Each struct gets a
  descriptor the runtime uses to retain, release, compare and print it;
  structs of plain numbers need no reference counting at all. The nbody,
  particles and binarytrees benchmarks compile natively (3.8 to 6.5 times
  the C backend's time until an optimizer pass exists). New test
  `native_structs.msr`

- Native backend, third slice: lists of numbers, bools, text and lists.
  Literals, comprehensions, `xs[i]` and `xs[i] = v` (nested too, compound
  assignment), slices, `+`, `==`, `in`, `append`/`insert`/`pop`/`clear`/
  `reverse`/`sort`/`sum`, `for x in xs`, list parameters and results, `var`
  list and text parameters. One runtime serves every list type; element
  access is inline with a bounds check. Copy on write, loop snapshots and
  evaluation order match the C backend. The sieve, arrays and sort
  benchmarks compile natively (sort: 431 ms vs 410 ms with C). New test
  `native_lists.msr`

- Native backend, second slice: text. `txt` locals, parameters and results,
  `+`, `+=`, comparisons, `in`, `len`, indexing and slicing (by character),
  `upper`/`lower`/`trim`/`replace`/`repeat`/`contains`/`starts_with`/
  `ends_with`, f-strings and `txt(x)` as values, `for c in s`, computed
  `assert` messages, `input`. The generated assembly does its own reference
  counting; every test run checks that it balances. `s += "{...}"` and
  `s += txt(x)` format straight into `s` (1M appends: 117 ms, C backend
  110 ms). New test `native_text.msr`

- Native backend, first slice: `messer build/run --native` generates x86-64
  assembly (NASM, Windows x64) instead of C and links it with the runtime,
  prebuilt by `make` (`build/native_rt.o`, `build/native_rt_release.o`).
  Covers `int`/`float`/`bool`, functions, `if`/`while`/range `for`,
  `break`/`continue`, constants, `unsafe:`, `print` with format specs,
  `abs`/`min`/`max`/`assert`, conversions and the `math` functions. Output,
  panic messages, lines and exit codes are identical to the C backend.
  Programs using anything else are refused with the feature and the line.
  `--emit-asm` keeps the assembly. `messer test dir --native` (and
  `make test-native`, part of `make test`) runs what it can and skips the
  rest. New test `native_scalars.msr`. fib(35): 148 ms native vs 106 ms with
  C at `-O3`

## Phase 5

- Struct-of-arrays chosen by the compiler: a `list[S]` of number/bool structs
  used field by field is stored as one array per field; whole elements are
  gathered/scattered, methods on `ps[i]` run on a copy that is stored back.
  Particles benchmark: 132 → 91 ms (C array-of-structs: 108). New benchmark
  `bench/particles` (4 languages), tests `soa_lists.msr` and
  `panic_soa_index.msr`. Chosen only when field uses are mostly in loops
  that stream through the list: pairwise loops (nbody) keep the ordinary
  layout, which is faster there. `MESSER_NO_SOA=1` / `MESSER_SOA_ALL=1` force
  a layout; the test programs give identical output either way

- Fixed: in a loop whose bounds are checked once, `xs[i].method()` (a method
  that changes the element) or `f(var xs[i])` could change a list that was still
  shared with another variable; they now count as writes like `xs[i] = v`

- Loops checked once: `for i in a..b` over lists indexed by `i`, `i + k`,
  `i - k` test all bounds before the loop and run without per-element checks
  (or as the ordinary loop when the test fails); the C compiler can vectorize
  them. Array math: 164 → 112 ms (C: 95)
- `--release` builds use `-O3` and plain wrapping arithmetic
- Loops whose bodies only `break`/`continue` no longer get a memory region
- Field reordering: struct fields packed by alignment (e.g. 32 → 16 bytes),
  invisible to programs; `ptr[T]` structs keep their layout; `--explain`
  reports it; test `struct_layout.msr`
- New benchmark `bench/arrays` (Messer, C, Node, Python); tests
  `fast_loops.msr` and `fast_loops_panic.msr`

## Dicts resist collision attacks

- Dict hashing uses a secret random seed per run (CPU RDRAND, else the OS),
  created with the first dict, so programs without dicts pay nothing
- A dict that sees a very long probe switches itself to SipHash-1-3 with a
  random key: 40,000 crafted integer keys took 1.9 s before, 27 ms now
- `MESSER_HASH_SEED` fixes the seed (tests use 0); output never depends on it
- New test `dict_collisions.msr` with real colliding keys
- Fixed a wrong `except` example in the cheat sheet

## Dict redesign

- Index slots hold a tag from the key's hash; entries store their hash;
  lookups are inlined; lighter hash for text keys
- wordfreq 146 → 101 ms, missing-key lookups 59% faster, integer keys 16%
- `dict_stress.msr`: 200,000 random operations, identical to Python's dict
- Overall: ~1.08× → ~0.98× C

## Speed round

- A list that a loop only reads and writes as `x[i]` is checked for sharing
  once before the loop instead of on every write (nbody 102 → 77 ms)
- `s += "{...}"` and `s += txt(x)` write straight into `s` (text building now
  matches C)
- Short text comparisons avoid a C library call
- New test `opt_semantics.msr`: the tricky cases for these shortcuts give the
  same results as before; all tests also compared between debug and release
  builds
- Overall: ~1.13× → ~1.08× C

## Testing round (after phase 4)

- Benchmark suite in `bench/` (Messer, C, Node, Python): about 1.13× C on
  average, faster than C on allocation-heavy code, ~15× faster than Python
- Default parameter values (evaluated at each call) and keyword arguments for
  functions and methods
- Open-ended slices: `s[2..]`, `s[..3]`, `xs[..]`
- Stack overflow and bad pointers panic with a message instead of a silent
  crash, and keep what was already printed; 8 MB stack on Windows
- Text: ASCII buffers get O(1) `len`/index/slice; `text.split`/`count` are
  linear on any text (were quadratic)
- Faster lists (one lookup for `xs[i].f += v`, inlined helpers) and dicts
  (repeated lookup of the same key is free)
- Clearer errors: top-level variables used in functions, nested functions,
  methods on enums, `int(nan)`
- 10 new test programs from edge-case probes (81 in total)

## Phase 4

- `--explain` and `messer explain`: a line-by-line report of memory and speed
  decisions (moves, shares and why, boxing, vtable calls, closures, arenas,
  generic copies, constants); `# expect-explain:` in tests
- Constants are computed at compile time and may call functions, loop, build
  lists and use comprehensions; lists of numbers/bools/txt can be constants
- Moves on last use: no reference counting when a variable's last use stores it
- `s += x` on text grows in place (building text in a loop is linear)
- The compiler runs with a 64 MB stack on Windows (deep compile-time recursion)
- `unsafe:` blocks: `ptr[T]`, `alloc[T](n)`, `free(p)`, raw `p[i]`, pointers
  for `extern fn`, no bounds or overflow checks inside; pointers can't leave
- `&T` is gone from the plan: parameters are already borrowed (error explains)
- `return` inside `unsafe` / `with arena` counts for "returns on every path"
- Inferred regions: loops whose iterations keep nothing they allocate get a
  region per iteration automatically (~30% faster text-heavy loops)
- Region chunks are pooled; regions can have a budget
- Fixed: a method that changes `self`, called on `self` inside `with arena`,
  wasn't rejected

## Phase 3

- Generic functions: `fn add(a, b)` (one compiled copy per type combination;
  return type inferred from the returns)
- List and dict comprehensions
- Tuples, `return a, b`, unpacking and swaps, `enumerate`, `zip`, `d.items()`
- `extern fn` for C functions
- Standard library in `lib/`: `math`, `text`, `fs`, `time`, `random`, `sys`
- `defer`
- Lambdas `fn(x) => ...`, function types, closures, `map`/`filter`/`any`/`all`
- `with arena`: region memory freed in one go, escapes checked at compile time
- Docs: cheat sheet and compiler guide

## Phase 2

- Lists and dicts with copy-on-write value semantics
- Enums with data and exhaustive `match`
- Optionals `T?` (`none`, `if p:` unwrapping, `?.`, `??`)
- Errors as values `T!` (`raise`, `try`, `except`)
- Implicit interfaces
- Modules (`import`, `import as`, `from ... import`, `_private`)
- Locals may shadow built-in functions

## Phase 1

- Lexer, parser, type checker, C code generator; `messer run/build/check/test`
- `int`/`float`/`bool`/`txt` and sized numbers; literals that adapt to context
- Functions, `var` parameters, structs with methods, inferred mutating methods
- Interpolated text with format specs; Python-style `//` and `%`
- Compiler-managed memory (reference counting with every retain/release
  inserted by the compiler), overflow checks, panics with source lines