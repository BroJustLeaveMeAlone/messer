# Networking in Messer: the design

How `url`, `net`, `http` and `websocket` are built, and why. All five steps
below are done; each shipped with its tests and docs.

## Shape

```
websocket.msr ─┐
http.msr ──────┼─► net.msr ─► C runtime: sockets, DNS, timeouts ─► the OS
url.msr ◄──────┘        └───► mbedTLS (only in programs that use TLS)
```

- **C does only what needs the OS or cryptography:** sockets, name lookup,
  timeouts, and TLS through a bundled mbedTLS. Each C function is small and
  only moves bytes.
- **The protocols are written in Messer:** URL parsing, HTTP/1.1 and WebSocket
  framing, like `json`, `csv` and `regex`. Hostile or malformed input then
  becomes an error, never memory corruption, and both backends get the code
  for free (the native backend through one `msrn_lib_` wrapper per C function).
- **Binary data is `txt`**, which already holds any bytes (as `fs.read` does).
- **A thread per connection** (`spawn`), with plain blocking code and
  timeouts. The accept loop keeps the connections' tasks in a list and lets
  the finished ones go (`t.done()`), so it never waits on one connection
  before taking the next; `max_clients` (1000) caps how many run at once.
  No event loop or async/await in the language.

Rejected: everything in C (thousands of lines parsing untrusted input in an
unsafe language); calling `curl` (no server or WebSockets, depends on what's
installed); each system's own TLS (three code paths, OpenSSL missing or
different across Linux distributions); OpenSSL everywhere (several MB, has to
be shipped on Windows).

## Modules

**`url`:** `url.parse(text) -> Url!` (scheme, host, port, path, query as
`dict[txt, txt]`, fragment); `url.quote` / `url.unquote`;
`url.encode(dict)` for query strings.

**`net`:**
- TCP: `net.connect(host, port, tls=false, timeout=30.0) -> Conn!`;
  `conn.write(data)`, `conn.read()` (up to 64 KB, `""` at the end),
  `conn.read_line()`, `conn.read_exactly(n)`, `conn.close()`.
- Servers: `net.listen(port, host="0.0.0.0") -> Listener!`,
  `listener.accept() -> Conn!`.
- UDP: `net.udp(port) -> Udp!`, `send_to(data, host, port)`,
  `receive() -> Packet!` (data, host, port).
- `net.lookup(host) -> list[txt]!`.
- A socket closes itself when the last copy of its struct goes away. Each
  `Conn`, `Listener` and `Udp` holds a small counted keeper from the runtime
  next to its handle (a `channel[int]` whose drop closes the handle), so
  copies share one socket and the last to go closes it, through the
  reference counting every value already has. `close()` closes at once; the
  handle's generation makes any later close a no-op. Messer has no
  destructors, and this needs none.

**`http`:**
- Client: `http.get(url)`, `http.post(url, body=, json=)`,
  `http.request(method, url, body=, headers=, timeout=)` give a
  `Response!`: status, headers (names in lower case), body, `.json()`.
  Redirects are followed (up to 10); `Content-Length` and chunked bodies are
  read. A 404 or a 500 is a response, not an error.
- Server: `http.serve(port, handler)`, where the handler is
  `fn(req: Request) -> Response!`. `Request` has the method, path, query,
  headers, body and the connection it came on; the helpers are `http.text`, `http.html`,
  `http.json_response`, `http.not_found` and `http.redirect`. A handler that
  raises gets a 500 for that request and the server goes on. So does one
  that panics: the connection's thread arms a guard first
  (`Conn.panic_closes`, the runtime's `msr_net_panic_guard`), so a panic on
  it prints as usual, answers 500, closes the connection and jumps back to
  the start of the thread, which ends. What the thread held stays allocated:
  a panic is still a bug, but one bad request no longer stops everyone.

**`websocket`:** `websocket.connect(url) -> WebSocket!` (`ws://` and
`wss://`); `send(text)`, `send_binary(data)`, `receive() -> Message!`
(`data`, `is_binary`), `close()`. Pings are answered automatically. Server
side: in an `http.serve` handler, `return websocket.upgrade(req, on_socket)`
answers the handshake over `req.conn` and runs `on_socket(ws, req)` on that
connection's thread; the 101 it returns tells the server the connection was
taken over. `websocket.serve(port, on_socket)` is `http.serve_on` with
`upgrade` as the handler. `origins=[...]` turns away pages not listed (403):
a browser lets any page open a WebSocket to any server, with the visitor's
cookies. `idle_timeout` closes sockets that go quiet.

Also `base64` (both alphabets), which the WebSocket handshake needs.

## Errors and limits

- Every failure is a `T!` error with a message that says what happened and
  where: the host not found, the connection refused, a timeout (with how long
  and while doing what), an untrusted or expired certificate, a response that
  isn't valid HTTP.
- Timeouts default to 30 seconds for connecting and for each read.
- Certificates are always checked, host name included; `verify=false` turns
  that off and `messer audit` reports it. Only TLS 1.2 and 1.3.
- Trusted roots come from the system: the Windows certificate store, the usual
  CA bundle files on Linux, `/etc/ssl/cert.pem` on macOS. `SSL_CERT_FILE`
  overrides them, and `ca_file=` names a file for one connection.
- HTTP server limits: headers up to 64 KB, bodies up to 10 MB (changeable), a
  timeout for slow clients, up to `max_clients` connections at once (1000).
  The headers must all arrive within `read_timeout` however slowly they come
  (`Conn.deadline`; slowloris), and a body gets `read_timeout` and a second
  per 64 KB. Paths with `..` are refused before a handler sees them. Between
  requests a connection waits a second at a time, so a server that stops
  lets idle clients go within a second.
- HTTP parsing is strict, so a proxy in front and the server can't read one
  request two ways (request smuggling): `Transfer-Encoding` together with
  `Content-Length`, an encoding other than `chunked`, header names outside
  RFC 9110's characters (a space before the colon), folded header lines and
  junk after a chunk size are all 400.
- A TLS server sets each connection up when it accepts it and runs the
  handshake on the connection's first read or write, so on the connection's
  own thread: a client that connects and says nothing holds up nobody. The
  server's settings are counted, so connections outlive a closed listener.
- The client drops `Authorization` and `Cookie` on a redirect to another host
  or from https to http, and stops reading a body without a length once it
  passes `max_body`.
- `messer audit` lists where a program listens on the network.

## mbedTLS

- **Source:** vendored in `runtime/vendor/mbedtls` with its Apache-2.0 license.
- **Build:** `make` compiles it once into a library next to the compiler, as it
  does for `native_rt.o`.
- **Linking:** only programs that use TLS link it, so every other program builds
  as fast as before.
- **Downloads:** they carry the prebuilt library, so users install nothing new.

## Testing

- **No internet needed:** tests start a server on 127.0.0.1 in a thread and talk
  to it. That covers TCP, UDP, both sides of HTTP and both sides of WebSockets.
- **TLS:** a local TLS server with a test certificate kept in `tests/`. Trusting
  it through `ca_file=` must work; not trusting it must fail with the
  certificate error.
- **Parsers:** the URL, HTTP and WebSocket parsers get edge-case tests and a fuzz
  run.
- **Coverage:** everything runs on both backends and on Windows, Linux and macOS.
- **Online check:** one test fetches a real HTTPS site, only when
  `MESSER_ONLINE_TESTS=1`.

## Order

1. `url` and `net` (TCP, UDP, DNS, timeouts), without TLS.
2. mbedTLS: `tls=true` connections and certificate checks.
3. The `http` client.
4. The `http` server.
5. `websocket`.
