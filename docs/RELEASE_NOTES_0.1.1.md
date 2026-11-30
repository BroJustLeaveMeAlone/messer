# Messer 0.1.1

Security and reliability fixes from a review of the whole project, and much
faster builds. If you have 0.1.0, please update: run the installer again (it
replaces the old version).

## Install or update

**Windows** (PowerShell, no administrator rights):

    irm https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.ps1 | iex

or download `messer-0.1.1-windows-x64.zip`, unpack it and run `install.ps1`.

**Linux / macOS:**

    curl -fsSL https://github.com/BroJustLeaveMeAlone/messer/releases/latest/download/install.sh | sh

`messer version` should print 0.1.1.

## Security

- `http.serve` refuses requests a proxy and the server could read two ways
  (request smuggling): `Transfer-Encoding` with `Content-Length`, encodings
  other than `chunked`, bad header names, folded headers, junk after a chunk
  size, control bytes in the path. Headers must all arrive within
  `read_timeout` (slow clients get 408).
- A panic in a request handler answers that request with 500 and the server
  keeps running.
- HTTPS servers run each TLS handshake on the connection's own thread, so a
  client that connects and says nothing no longer holds up the others.
- `random` gives each thread its own generator (threads got the same number
  forever). New: `random.token()`, `random.secure_bytes(n)` and
  `random.secure_between(lo, hi)` for passwords, keys and tokens.
- File functions and `os.run_args` refuse NUL bytes (`"evil.bat\0.txt"` opened
  `evil.bat`); on Windows `run_args` won't pass a `.bat` / `.cmd` file
  arguments that cmd.exe would run as commands.
- New `path.safe_join(folder, p)` keeps a request's path inside a folder.
- The http client drops credentials on a redirect from https to http and
  limits bodies without a length. WebSocket servers take `origins=[...]` and
  `idle_timeout`.
- `messer audit` reports more: reads at paths built from data, programs to run
  that come from data, guessable random numbers used for secrets, WebSocket
  servers without `origins`.

## Memory and correctness

- Sending memory on an outside channel inside `with arena` is a compile error.
- Long linked lists are freed in a loop (500,000 nodes overflowed the stack).
- `--native`: a method that changes its receiver sees its arguments as they
  were at the call.
- Text that isn't valid UTF-8: `len`, `for`, `[i]`, slices and `ord` agree.
  New: `text.byte_len(s)`.
- `xs += xs` and very long `+` chains compile; lists nested over 32 deep get
  a clear error.
- A wrong `extern` is reported as such, not as a bug in Messer.
- macOS on Apple silicon: programs that use threads (and so the network
  libraries) compile again.

## Faster builds

- A build cache: an unchanged program builds in about 50 ms
  (`MESSER_CACHE=off` turns it off).
- `--native` on big programs: 1,000 functions in 0.4 s instead of 3 minutes.
- Checking: 8,000 functions in 0.07 s instead of 3.4 s.

Programs run as fast as before. Full list: [CHANGELOG.md](../CHANGELOG.md).
