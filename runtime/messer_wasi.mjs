// Runs a WebAssembly program made by messer build --wasm in Node.js (its
// WASI, preview 1):
//   node messer_wasi.mjs program.wasm [args...]
// The program sees the environment, its arguments, and the files under the
// current folder (and, by absolute path, the whole file system). A trap (a
// bad memory access, the stack running out) is reported as a panic, exit
// code 101, as a program built for the system would report it.
//
// The program runs on a worker thread of its own: the WebAssembly code's
// calls also take room on the engine's stack, and the main thread's (about
// 1 MB) is far smaller than the 64 MB other Messer programs get. The main
// thread serves the workers:
//  - threads (spawn): a program built for them (wasi-threads) imports its
//    memory; the main thread makes it, shared, and starts each new thread
//    (wasi.thread-spawn) on a worker of its own;
//  - sockets (net, http): WASI preview 1 can't open connections, so the
//    program asks for them through messer.net (runtime/messer_wasi_net.h).
//    The asking thread waits (Atomics.wait) while the main thread does the
//    work with Node's net and dgram, then writes the answer to the room
//    that thread has for it (a SharedArrayBuffer) and wakes it;
//  - the terminal (messer.sys): a key read in raw mode, the terminal's size;
//  - a window (messer.win, the window library): a page on this machine that
//    the main thread serves and opens in the browser; the pictures go to it
//    over a WebSocket, the keys and the mouse come back;
//  - the end: the program ending (or any thread calling exit, or trapping)
//    ends the process with its exit code, and every thread with it.
// A thread starts other programs (messer.sys: os.run, os.output) itself,
// waiting for them as a program built for the system would.
import { readFile } from 'node:fs/promises';
import fs, { writeSync } from 'node:fs';
import path from 'node:path';
import os from 'node:os';
import { WASI } from 'node:wasi';
import { Worker, isMainThread, workerData, parentPort } from 'node:worker_threads';
import { spawn, spawnSync } from 'node:child_process';
import net from 'node:net';
import dgram from 'node:dgram';
import dns from 'node:dns';
import http from 'node:http';
import crypto from 'node:crypto';
import tls from 'node:tls';
import process from 'node:process';

const STACK_MB = 1024;        // the program's main thread
const THREAD_STACK_MB = 256;  // each thread it spawns
const ROOM = 1 << 20;         // a thread's room for the main thread's answers

// ---- the main thread ----

async function serve() {
    const [file, ...args] = process.argv.slice(2);
    if (!file) {
        process.stderr.write('usage: node messer_wasi.mjs <program.wasm> [args...]\n');
        process.exit(2);
    }
    const bytes = await readFile(file);
    const module = await WebAssembly.compile(bytes);
    const lim = importedMemory(bytes);
    // a shared memory is made here, once, for every thread; one that isn't (only one thread uses it) by the worker
    const memory = lim && lim.shared ? new WebAssembly.Memory({ initial: lim.min, maximum: lim.max ?? 65536, shared: true }) : null;
    const tids = new Int32Array(new SharedArrayBuffer(4));
    // the files: the whole file system by absolute path, and the current
    // folder as the program's own (Windows drives are /c, /d, ...)
    const preopens = { '/': '/' };
    let cwd = process.cwd();
    if (process.platform === 'win32') {
        for (let c = 65; c <= 90; c++) { // every drive there is
            const d = String.fromCharCode(c);
            if (fs.existsSync(d + ':\\')) preopens['/' + d.toLowerCase()] = d + ':\\';
        }
        const m = /^([A-Za-z]):[\\/]?(.*)$/.exec(cwd);
        if (m) {
            const d = m[1].toLowerCase();
            preopens['/' + d] = m[1].toUpperCase() + ':\\';
            cwd = '/' + d + '/' + m[2].replace(/\\/g, '/');
        }
    }
    const system = { win32: 'windows', darwin: 'macos', linux: 'linux' }[process.platform] || 'unix';
    const env = { ...process.env, MESSER_WASI_CWD: cwd, MESSER_WASI_OS: system };
    const common = { file, args, env, preopens, module, memory, lim: lim && !lim.shared ? lim : null, tids };
    const sockets = new Sockets();
    const terminal = new Terminal();
    const screen = new Screens();
    let ended = false;
    const end = (code) => {
        if (ended) return;
        ended = true;
        process.exit(code);
    };
    const start = (kind, tid, arg) => {
        const room = new SharedArrayBuffer(16 + ROOM);
        const w = new Worker(new URL(import.meta.url), {
            workerData: { ...common, kind, tid, arg, room },
            resourceLimits: { stackSizeMb: kind === 'main' ? STACK_MB : THREAD_STACK_MB },
            stdin: false,
        });
        w.on('message', (m) => {
            if (m.exit !== undefined) end(m.exit);
            else if (m.spawn) start('thread', m.spawn.tid, m.spawn.arg);
            else if (m.net) sockets.call(m.net, room);
            else if (m.sys) terminal.call(m.sys, room);
            else if (m.win) screen.call(m.win, room);
        });
        w.on('error', (e) => {
            writeSync(2, `panic: ${e && e.message || e}\n`);
            end(101);
        });
        if (kind === 'main') w.on('exit', () => end(101)); // after its exit message, if it sent one
    };
    start('main', 0, 0);
}

// The memory a module imports (built with threads): its size in pages.
function importedMemory(b) {
    let p = 8;
    const leb = () => {
        let r = 0, s = 0, x;
        do {
            x = b[p++];
            r += (x & 0x7f) * 2 ** s;
            s += 7;
        } while (x & 0x80);
        return r;
    };
    while (p < b.length) {
        const id = b[p++];
        const size = leb();
        const next = p + size;
        if (id === 2) { // imports
            for (let n = leb(); n > 0; n--) {
                const m = leb(); // module
                p += m;
                const nm = leb(); // name
                p += nm;
                const kind = b[p++];
                if (kind === 0) leb();
                else if (kind === 1) {
                    p++;
                    const f = b[p++];
                    leb();
                    if (f & 1) leb();
                } else if (kind === 2) {
                    const f = b[p++];
                    const min = leb();
                    const max = f & 1 ? leb() : undefined;
                    return { min, max, shared: (f & 2) !== 0 };
                } else if (kind === 3) p += 2;
                else if (kind === 4) {
                    p++;
                    leb();
                }
            }
            return null;
        }
        p = next;
    }
    return null;
}

// ---- sockets, for every thread of the program ----
// The operations and error codes are runtime/messer_wasi_net.h's.

const OP = { SOCKET: 1, CONNECT: 2, BIND: 3, LISTEN: 4, ACCEPT: 5, SEND: 6, RECV: 7, SENDTO: 8, RECVFROM: 9,
    CLOSE: 10, SHUTDOWN: 11, SOCKNAME: 12, PEERNAME: 13, RESOLVE: 14, POLL: 15, SOERROR: 16, NODELAY: 17, ROOTS: 18 };
const E = { WOULDBLOCK: 1, INPROGRESS: 2, ADDRINUSE: 3, TIMEDOUT: 4, CONNREFUSED: 5, CONNRESET: 6, ACCES: 7,
    HOSTUNREACH: 8, NETUNREACH: 9, NOTCONN: 10, NOTFOUND: 11, OTHER: 12, ADDRNOTAVAIL: 13, PIPE: 32 };
const POLLIN = 1, POLLOUT = 4, POLLERR = 8;

function errCode(e) {
    switch (e && e.code) {
    case 'EADDRINUSE': return E.ADDRINUSE;
    case 'ETIMEDOUT': return E.TIMEDOUT;
    case 'ECONNREFUSED': return E.CONNREFUSED;
    case 'ECONNRESET': case 'ECONNABORTED': return E.CONNRESET;
    case 'EACCES': case 'EPERM': return E.ACCES;
    case 'EHOSTUNREACH': return E.HOSTUNREACH;
    case 'ENETUNREACH': return E.NETUNREACH;
    case 'ENOTFOUND': case 'EAI_AGAIN': case 'EAI_FAIL': case 'EAI_NONAME': return E.NOTFOUND;
    case 'EADDRNOTAVAIL': return E.ADDRNOTAVAIL;
    case 'EPIPE': return E.PIPE;
    default: return E.OTHER;
    }
}

// answers a thread that waits: ret (and the bytes in out, up to what it has room for)
function answer(room, ret, out, cap) {
    const ctrl = new Int32Array(room, 0, 4);
    let n = 0;
    if (out && out.length) {
        n = Math.min(out.length, cap, ROOM);
        new Uint8Array(room, 16, n).set(out.subarray(0, n));
    }
    ctrl[1] = ret;
    ctrl[2] = n;
    Atomics.store(ctrl, 0, 1);
    Atomics.notify(ctrl, 0);
}

const text = (s) => Buffer.from(s);
function hostPort(data) {
    const t = Buffer.from(data).toString();
    const sp = t.lastIndexOf(' ');
    return { ip: t.slice(0, sp), port: Number(t.slice(sp + 1)) };
}

class Sockets {
    constructor() {
        this.all = new Map();
        this.next = 3;
        this.waiting = new Set(); // polls that wait for something to happen
    }

    answer(room, ret, out, cap) {
        answer(room, ret, out, cap);
    }

    add(s) {
        const id = this.next++;
        this.all.set(id, s);
        return id;
    }

    tcp(fam, conn) {
        const s = { kind: 'tcp', fam, queue: [], eof: false, err: 0, conn: null, connected: false };
        if (conn) this.attach(s, conn, true);
        return s;
    }

    attach(s, conn, connected) {
        s.conn = conn;
        s.connected = connected;
        conn.on('connect', () => { s.connected = true; this.wake(); });
        conn.on('data', (d) => { s.queue.push(d); this.wake(); });
        conn.on('end', () => { s.eof = true; this.wake(); });
        conn.on('error', (e) => { s.err = errCode(e); this.wake(); });
        conn.on('close', () => { s.eof = true; this.wake(); });
    }

    // what socket id is ready for (POLLIN, POLLOUT, POLLERR)
    ready(id, events) {
        const s = this.all.get(id);
        if (!s) return POLLERR;
        let r = 0;
        if (s.kind === 'tcp') {
            if (s.queue.length || s.eof || s.err) r |= POLLIN;
            if (s.connected || s.err) r |= POLLOUT;
        } else if (s.kind === 'listen') {
            if (s.pending.length || s.err) r |= POLLIN;
        } else if (s.kind === 'udp') {
            if (s.queue.length) r |= POLLIN;
            r |= POLLOUT;
        }
        return (r & events) | (s.err ? POLLERR : 0);
    }

    poll(w) {
        const out = new Int32Array(w.fds.length);
        let n = 0;
        w.fds.forEach(([id, ev], i) => {
            out[i] = this.ready(id, ev);
            if (out[i]) n++;
        });
        if (n === 0 && !w.expired) return false;
        this.answer(w.room, n, new Uint8Array(out.buffer), w.cap);
        return true;
    }

    wake() {
        for (const w of this.waiting) {
            if (this.poll(w)) {
                clearTimeout(w.timer);
                this.waiting.delete(w);
            }
        }
    }

    call(m, room) {
        const { op, a, b, data, cap } = m;
        const s = this.all.get(a);
        const reply = (ret, out) => this.answer(room, ret, out, cap);
        switch (op) {
        case OP.SOCKET:
            return reply(this.add(b === 2 ? { kind: 'udp', fam: a, queue: [], err: 0, udp: null }
                : this.tcp(a, null)));
        case OP.CONNECT: {
            if (!s || s.kind !== 'tcp') return reply(-E.OTHER);
            const { ip, port } = hostPort(data);
            this.attach(s, net.connect({ host: ip, port, allowHalfOpen: true }), false);
            return reply(-E.INPROGRESS);
        }
        case OP.BIND: {
            if (!s) return reply(-E.OTHER);
            const { ip, port } = hostPort(data);
            s.addr = { ip, port };
            if (s.kind !== 'udp') return reply(0);
            const u = dgram.createSocket(s.fam === 6 ? 'udp6' : 'udp4');
            s.udp = u;
            const failed = (e) => reply(-errCode(e));
            u.once('error', failed);
            u.on('message', (msg, from) => { s.queue.push({ msg, from }); this.wake(); });
            u.bind(port, ip, () => {
                u.off('error', failed);
                u.on('error', () => {});
                reply(0);
            });
            return;
        }
        case OP.LISTEN: {
            if (!s || !s.addr) return reply(-E.OTHER);
            const server = net.createServer({ allowHalfOpen: true });
            Object.assign(s, { kind: 'listen', server, pending: [] });
            server.on('connection', (c) => {
                s.pending.push(this.add(this.tcp(s.fam, c)));
                this.wake();
            });
            const failed = (e) => reply(-errCode(e));
            server.once('error', failed);
            server.listen({ host: s.addr.ip, port: s.addr.port, backlog: b > 0 ? b : 128 }, () => {
                server.off('error', failed);
                server.on('error', (e) => { s.err = errCode(e); this.wake(); });
                reply(0);
            });
            return;
        }
        case OP.ACCEPT:
            if (!s || s.kind !== 'listen') return reply(-E.OTHER);
            if (s.pending.length) return reply(s.pending.shift());
            return reply(s.err ? -s.err : -E.WOULDBLOCK);
        case OP.SEND:
            if (!s || s.kind !== 'tcp' || !s.conn) return reply(-E.NOTCONN);
            if (s.err) return reply(-s.err);
            if (s.conn.destroyed || s.conn.writableEnded) return reply(-E.PIPE);
            s.conn.write(Buffer.from(data || []));
            return reply(data ? data.length : 0);
        case OP.RECV: {
            if (!s || s.kind !== 'tcp') return reply(-E.NOTCONN);
            if (s.queue.length) {
                const parts = [];
                let n = 0;
                while (s.queue.length && n < cap) {
                    let d = s.queue[0];
                    if (n + d.length > cap) {
                        s.queue[0] = d.subarray(cap - n);
                        d = d.subarray(0, cap - n);
                    } else s.queue.shift();
                    parts.push(d);
                    n += d.length;
                }
                const all = Buffer.concat(parts);
                return reply(all.length, all);
            }
            if (s.err) return reply(-s.err);
            return reply(s.eof ? 0 : -E.WOULDBLOCK);
        }
        case OP.SENDTO: {
            if (!s || !s.udp) return reply(-E.OTHER);
            const { ip, port } = hostPort(data.subarray(0, b));
            const msg = Buffer.from(data.subarray(b));
            s.udp.send(msg, port, ip);
            return reply(msg.length);
        }
        case OP.RECVFROM: {
            if (!s || s.kind !== 'udp') return reply(-E.OTHER);
            if (!s.queue.length) return reply(-E.WOULDBLOCK);
            const { msg, from } = s.queue.shift();
            const head = Buffer.alloc(64);
            head.write(`${from.address} ${from.port}`);
            const body = msg.subarray(0, Math.max(0, cap - 64));
            return reply(body.length, Buffer.concat([head, body]));
        }
        case OP.CLOSE:
            if (s) {
                this.all.delete(a);
                if (s.conn) {
                    if (s.connected && !s.conn.destroyed) s.conn.end(() => s.conn.destroy());
                    else s.conn.destroy();
                }
                if (s.server) s.server.close();
                if (s.udp) s.udp.close();
                this.wake();
            }
            return reply(0);
        case OP.SHUTDOWN: // a listener: wakes the threads waiting to accept
            if (s && s.server) {
                s.server.close();
                s.err = s.err || E.OTHER;
                this.wake();
            }
            return reply(0);
        case OP.SOCKNAME: {
            if (!s) return reply(-E.OTHER);
            const at = s.server ? s.server.address() : s.udp ? s.udp.address()
                : s.conn ? { address: s.conn.localAddress, port: s.conn.localPort } : null;
            if (!at || at.address === undefined) return reply(-E.NOTCONN);
            const t = text(`${at.address} ${at.port}`);
            return reply(t.length, t);
        }
        case OP.PEERNAME: {
            if (!s || !s.conn || s.conn.remoteAddress === undefined) return reply(-E.NOTCONN);
            const t = text(`${s.conn.remoteAddress} ${s.conn.remotePort}`);
            return reply(t.length, t);
        }
        case OP.RESOLVE: {
            const host = data ? Buffer.from(data).toString() : '';
            if (host === '') return reply(...lines([{ family: 4, address: a ? '0.0.0.0' : '127.0.0.1' }]));
            if (net.isIP(host)) return reply(...lines([{ family: net.isIP(host), address: host }]));
            dns.lookup(host, { all: true, verbatim: true }, (e, list) => {
                if (e || !list.length) reply(-E.NOTFOUND);
                else reply(...lines(list));
            });
            return;
        }
        case OP.POLL: {
            const words = new Int32Array(data.buffer, data.byteOffset, data.length / 4);
            const fds = [];
            for (let i = 0; i < a; i++) fds.push([words[2 * i], words[2 * i + 1]]);
            const w = { fds, room, cap, expired: b === 0 };
            if (this.poll(w)) return;
            if (b > 0) {
                w.timer = setTimeout(() => {
                    this.waiting.delete(w);
                    w.expired = true;
                    this.poll(w);
                }, b);
            }
            this.waiting.add(w);
            return;
        }
        case OP.SOERROR:
            return reply(s ? s.err : E.OTHER);
        case OP.NODELAY:
            if (s && s.conn) s.conn.setNoDelay(true);
            return reply(0);
        case OP.ROOTS: { // the certificate authorities TLS trusts, when the program finds no CA bundle: Node's and the system's
            const all = new Set(tls.rootCertificates);
            try {
                for (const c of tls.getCACertificates('system')) all.add(c);
            } catch {}
            const t = text([...all].join('\n'));
            return reply(t.length, t);
        }
        default:
            return reply(-E.OTHER);
        }
    }
}

function lines(list) {
    const t = text(list.map((x) => `${x.family === 6 ? 6 : 4} ${x.address}`).join('\n'));
    return [t.length, t];
}

// ---- the terminal ----
// The operations are runtime/messer_rt.h's (MSR_WS_*).

const SYS = { RUN: 1, TAKE: 2, KEY: 3, TERM: 4 };

class Terminal {
    constructor() {
        this.buf = Buffer.alloc(0); // keys typed and not yet read (a paste: several)
        this.waiting = null;
        this.ended = false;
        this.listening = false;
    }

    call(m, room) {
        if (m.op === SYS.TERM) {
            const o = process.stdout;
            return answer(room, o.isTTY ? (m.a ? o.rows : o.columns) || 0 : 0, null, 0);
        }
        if (m.op === SYS.KEY) {
            if (!process.stdin.isTTY && !this.listening) return answer(room, -2, null, 0); // not a terminal: the program reads it itself
            this.waiting = { room, cap: m.cap };
            return this.feed();
        }
        answer(room, -1, null, 0);
    }

    // one key's bytes for the thread that waits, once there are some
    feed() {
        if (!this.waiting) return;
        const k = this.take();
        if (k || this.ended) {
            const w = this.waiting;
            this.waiting = null;
            this.stop();
            return answer(w.room, k ? k.length : 0, k, w.cap);
        }
        const s = process.stdin;
        if (s.isTTY) s.setRawMode(true);
        if (!this.listening) {
            this.listening = true;
            s.on('data', (d) => {
                this.buf = Buffer.concat([this.buf, d]);
                this.feed();
            });
            s.on('end', () => {
                this.ended = true;
                this.feed();
            });
        }
        s.resume();
    }

    stop() {
        const s = process.stdin;
        if (!this.listening) return;
        s.pause();
        if (s.isTTY) s.setRawMode(false);
    }

    // a character, or an escape sequence (ESC [ ... final), from the front of buf
    take() {
        const b = this.buf;
        if (!b.length) return null;
        let n;
        if (b[0] === 27) {
            n = 1;
            if (b.length > 1 && (b[1] === 0x5b || b[1] === 0x4f)) {
                n = 2;
                while (n < b.length && n < 8) {
                    const c = b[n++];
                    if (c >= 0x40 && c <= 0x7e) break;
                }
            }
        } else n = b[0] >= 0xf0 ? 4 : b[0] >= 0xe0 ? 3 : b[0] >= 0xc0 ? 2 : 1;
        n = Math.min(n, b.length);
        this.buf = b.subarray(n);
        return b.subarray(0, n);
    }
}

// ---- windows: a page in the browser for each ----
// The operations are runtime/messer_window.c's (the window's number in op's
// bits above the first 8). The page draws each picture
// on a canvas (scaled, pixels kept sharp) and sends back the keys (the
// window library's numbers) and the mouse (in picture pixels).

const WIN = { OPEN: 1, POLL: 2, PRESENT: 3, TITLE: 4, CLOSE: 5 };

function wsFrame(op, payload) {
    const n = payload.length;
    let head;
    if (n < 126) head = Buffer.from([0x80 | op, n]);
    else if (n < 65536) {
        head = Buffer.alloc(4);
        head[1] = 126;
        head.writeUInt16BE(n, 2);
    } else {
        head = Buffer.alloc(10);
        head[1] = 127;
        head.writeBigUInt64BE(BigInt(n), 2);
    }
    head[0] = 0x80 | op;
    return [head, payload];
}

function page(w, h, scale, title) {
    const js = (v) => JSON.stringify(v).replace(/</g, '\\u003c');
    return `<!doctype html>
<meta charset="utf-8">
<title></title>
<style>
html, body { margin: 0; height: 100%; background: #111; display: flex; align-items: center; justify-content: center; }
canvas { image-rendering: pixelated; outline: none; }
</style>
<canvas id="c" tabindex="0"></canvas>
<script>
const W = ${w}, H = ${h}, S = ${scale};
document.title = ${js(title)};
const c = document.getElementById('c');
c.width = W;
c.height = H;
c.style.width = W * S + 'px';
c.style.height = H * S + 'px';
c.focus();
const g = c.getContext('2d');
const img = g.createImageData(W, H);
const out = new Uint32Array(img.data.buffer);
const ws = new WebSocket('ws://' + location.host + location.pathname.replace(/(index\.html)?$/, '') + 'ws');
ws.binaryType = 'arraybuffer';
ws.onmessage = (e) => {
    if (typeof e.data === 'string') {
        const m = JSON.parse(e.data);
        if (m.title !== undefined) document.title = m.title;
        return;
    }
    const px = new Uint32Array(e.data);
    if (px.length !== W * H) return;
    for (let i = 0; i < px.length; i++) {
        const v = px[i]; // 0x00RRGGBB
        out[i] = 0xff000000 | ((v & 0xff) << 16) | (v & 0xff00) | ((v >> 16) & 0xff);
    }
    g.putImageData(img, 0, 0);
};
ws.onclose = () => { document.title += ' (ended)'; };
const send = (o) => ws.readyState === 1 && ws.send(JSON.stringify(o));
const NAMES = { ArrowLeft: 256, ArrowRight: 257, ArrowUp: 258, ArrowDown: 259, Escape: 260, Enter: 261, NumpadEnter: 261,
    ShiftLeft: 262, ShiftRight: 262, ControlLeft: 263, ControlRight: 263, Tab: 264, Backspace: 265, Space: 32 };
function key(e) {
    if (/^Key[A-Z]$/.test(e.code)) return e.code.charCodeAt(3);
    if (/^(Digit|Numpad)[0-9]$/.test(e.code)) return e.code.charCodeAt(e.code.length - 1);
    return NAMES[e.code] ?? -1;
}
addEventListener('keydown', (e) => {
    const k = key(e);
    if (k < 0 || e.metaKey) return;
    e.preventDefault();
    if (!e.repeat) send({ k, d: 1 });
});
addEventListener('keyup', (e) => {
    const k = key(e);
    if (k < 0) return;
    e.preventDefault();
    send({ k, d: 0 });
});
addEventListener('blur', () => send({ blur: 1 }));
function mouse(e) {
    const r = c.getBoundingClientRect();
    send({ x: Math.floor((e.clientX - r.left) * W / r.width), y: Math.floor((e.clientY - r.top) * H / r.height), b: e.buttons });
}
for (const t of ['mousemove', 'mousedown', 'mouseup']) addEventListener(t, mouse);
c.addEventListener('contextmenu', (e) => e.preventDefault());
</script>
`;
}

// the page, in the browser: MESSER_WINDOW_BROWSER names the command ("none": only the address is printed)
function openBrowser(url) {
    const cmd = process.env.MESSER_WINDOW_BROWSER;
    if (cmd === 'none' || cmd === '0') return;
    const [exe, args, opts] = cmd ? [cmd, [url], {}]
        : process.platform === 'win32' ? ['cmd.exe', ['/d', '/s', '/c', `start "" "${url}"`], { windowsVerbatimArguments: true }]
        : process.platform === 'darwin' ? ['open', [url], {}]
        : ['xdg-open', [url], {}];
    try {
        const p = spawn(exe, args, { ...opts, detached: true, stdio: 'ignore', windowsHide: true });
        p.on('error', () => {});
        p.unref();
    } catch {}
}

// One page server for every window, on this machine; window n's page is
// /n/ and its socket /n/ws (n counts the windows the program opened, so a
// page left open from a closed window never reaches a newer one).
class Screens {
    constructor() {
        this.server = null; // a promise of the listening server
        this.wins = new Map(); // the program's window number -> its Screen
        this.count = 0;
    }

    call(m, room) {
        const reply = (ret, out) => answer(room, ret, out, m.cap);
        const id = m.op >> 8, op = m.op & 255;
        if (op === WIN.OPEN) return this.open(id, m, reply);
        const s = this.wins.get(id);
        if (op === WIN.CLOSE) {
            if (s) {
                s.stop();
                this.wins.delete(id);
                if (!this.wins.size && this.server) {
                    this.server.then((v) => v.close(), () => {});
                    this.server = null;
                }
            }
            return reply(0);
        }
        if (!s) return op === WIN.POLL ? reply(0, new Uint8Array(20)) : undefined;
        return s.call(op, m, reply);
    }

    listen() {
        if (this.server) return this.server;
        const server = http.createServer((req, res) => {
            const s = this.find(req.url, '/');
            if (!s) {
                res.writeHead(404).end();
                return;
            }
            res.writeHead(200, { 'content-type': 'text/html; charset=utf-8', 'cache-control': 'no-store' });
            res.end(page(s.w, s.h, s.scale, s.title));
        });
        server.on('upgrade', (req, sock) => {
            const s = this.find(req.url, '/ws');
            if (s) s.connect(req, sock);
            else sock.destroy();
        });
        this.server = new Promise((ok, fail) => {
            server.once('error', fail);
            server.listen(Number(process.env.MESSER_WINDOW_PORT) || 0, '127.0.0.1', () => {
                server.off('error', fail);
                server.on('error', () => {});
                ok(server);
            });
        });
        this.server.catch(() => { this.server = null; });
        return this.server;
    }

    // the window whose page (or socket) url is: /n then end
    find(url, end) {
        const m = /^\/(\d+)(\/.*)$/.exec(url || '');
        if (!m || (m[2] !== end && !(end === '/' && m[2] === '/index.html'))) return null;
        for (const s of this.wins.values()) if (s.serial === Number(m[1])) return s;
        return null;
    }

    open(id, m, reply) {
        const s = new Screen(++this.count, m.a, m.b, m.c, m.data ? Buffer.from(m.data).toString() : '');
        this.listen().then((server) => {
            this.wins.set(id, s);
            const url = `http://127.0.0.1:${server.address().port}/${s.serial}/`;
            writeSync(2, `window: "${s.title}" is at ${url}\n`);
            openBrowser(url);
            reply(1);
        }, (e) => {
            const t = text(`can't serve the window's page: ${e.message}`);
            reply(-t.length, t);
        });
    }
}

// one window: its page's socket, what the page sent, and the last picture
class Screen {
    constructor(serial, w, h, scale, title) {
        Object.assign(this, { serial, w, h, scale, title });
        this.client = null;
        this.open = true;
        this.mx = this.my = this.mb = 0;
        this.events = [];
        this.frame = null; // the last picture, for a page that (re)connects
        this.sent = true;
        this.lost = null;
    }

    call(op, m, reply) {
        switch (op) {
        case WIN.POLL: {
            const ev = this.events.splice(0, m.a);
            const out = new Int32Array(5 + 2 * ev.length);
            out.set([this.open ? 1 : 0, this.mx, this.my, this.mb, ev.length]);
            ev.forEach(([k, d], i) => {
                out[5 + 2 * i] = k;
                out[6 + 2 * i] = d;
            });
            return reply(0, new Uint8Array(out.buffer));
        }
        case WIN.PRESENT:
            if (!m.data) return;
            this.frame = Buffer.from(m.data.buffer, m.data.byteOffset, m.data.length);
            this.sent = false;
            return this.push();
        case WIN.TITLE:
            this.title = m.data ? Buffer.from(m.data).toString() : '';
            if (this.client) this.client.write(Buffer.concat(wsFrame(1, text(JSON.stringify({ title: this.title })))));
            return;
        }
    }

    // a page connects: the WebSocket handshake (RFC 6455), then its messages
    connect(req, sock) {
        const key = req.headers['sec-websocket-key'];
        if (!key) {
            sock.destroy();
            return;
        }
        const accept = crypto.createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
        sock.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`);
        sock.setNoDelay(true);
        if (this.client) this.client.destroy(); // the newest page is the window
        this.client = sock;
        clearTimeout(this.lost);
        let buf = Buffer.alloc(0);
        sock.on('data', (d) => {
            buf = Buffer.concat([buf, d]);
            for (;;) {
                if (buf.length < 2) return;
                const op = buf[0] & 15;
                let n = buf[1] & 127, p = 2;
                if (n === 126) {
                    if (buf.length < 4) return;
                    n = buf.readUInt16BE(2);
                    p = 4;
                } else if (n === 127) {
                    if (buf.length < 10) return;
                    n = Number(buf.readBigUInt64BE(2));
                    p = 10;
                }
                const masked = (buf[1] & 128) !== 0;
                if (buf.length < p + (masked ? 4 : 0) + n) return;
                const mask = masked ? buf.subarray(p, p + 4) : null;
                if (masked) p += 4;
                const body = Buffer.from(buf.subarray(p, p + n));
                if (mask) for (let i = 0; i < n; i++) body[i] ^= mask[i & 3];
                buf = buf.subarray(p + n);
                if (op === 1) this.message(body.toString());
                else if (op === 8) sock.end(Buffer.concat(wsFrame(8, Buffer.alloc(0))));
                else if (op === 9) sock.write(Buffer.concat(wsFrame(10, body)));
            }
        });
        sock.on('drain', () => this.push());
        sock.on('error', () => {});
        sock.on('close', () => {
            if (this.client !== sock) return;
            this.client = null;
            // the page closed: the window did (a reload has a moment to come back)
            this.lost = setTimeout(() => {
                if (!this.client) this.open = false;
            }, 1500);
        });
        if (this.frame) {
            this.sent = false;
            this.push();
        }
    }

    message(t) {
        let m;
        try {
            m = JSON.parse(t);
        } catch {
            return;
        }
        if (m.k !== undefined) this.events.push([m.k | 0, m.d ? 1 : 0]);
        else if (m.blur) this.events.push([-1, 0]);
        else if (m.x !== undefined) {
            this.mx = m.x | 0;
            this.my = m.y | 0;
            this.mb = m.b & 7;
        }
        if (this.events.length > 4096) this.events.splice(0, this.events.length - 4096);
    }

    // the newest picture to the page, unless it hasn't taken the last one yet (then once it has)
    push() {
        const c = this.client;
        if (!c || this.sent || !this.frame || c.writableNeedDrain) return;
        this.sent = true;
        const [head, body] = wsFrame(2, this.frame);
        c.cork();
        c.write(head);
        c.write(body);
        c.uncork();
    }

    stop() {
        clearTimeout(this.lost);
        this.open = false;
        if (this.client) this.client.end(Buffer.concat(wsFrame(8, Buffer.alloc(0))));
        this.client = null;
    }
}

// ---- starting programs (on the thread that asks) ----

// a path the program sees (WASI's: Windows drives are /c, /d, ...) as the system's
function hostPath(p) {
    if (process.platform !== 'win32') return p;
    const m = /^\/([A-Za-z])(\/.*)?$/.exec(p);
    return m ? m[1].toUpperCase() + ':' + (m[2] || '/').replace(/\//g, '\\') : p;
}

// a program named without a folder: on PATH (never the current folder, as os.run_args promises)
function findProgram(name, cwd, env) {
    const win = process.platform === 'win32';
    const exts = win ? ['', ...(env.PATHEXT || '.COM;.EXE;.BAT;.CMD').split(';').filter(Boolean)] : [''];
    const isFile = (f) => {
        try {
            return fs.statSync(f).isFile();
        } catch {
            return false;
        }
    };
    const within = (dir, base) => {
        for (const e of exts) {
            if (win && !e && !path.extname(base)) continue; // Windows runs only what has an extension
            const f = path.join(dir, base + e);
            if (isFile(f)) return f;
        }
        return null;
    };
    if (/[\\/]/.test(name)) {
        const f = path.resolve(cwd, name);
        return within(path.dirname(f), path.basename(f));
    }
    const dirs = (env.PATH || env.Path || '').split(path.delimiter).filter(Boolean);
    for (const d of dirs) {
        const f = within(d, name);
        if (f) return f;
    }
    return null;
}

// an argument on a Windows command line, quoted only when it must be (as msr_quote_warg)
function quoteArg(a) {
    if (a !== '' && !/[ \t\n\v"]/.test(a)) return a;
    return '"' + a.replace(/(\\*)"/g, '$1$1\\"').replace(/(\\+)$/, '$1$1') + '"';
}

// what the C sends: the current folder, the output and error files ("": ours),
// the environment (each ends in NUL, then an empty one), then the command
function runProgram(mode, data) {
    const b = Buffer.from(data);
    let at = 0;
    const field = () => {
        const z = b.indexOf(0, at);
        const s = b.toString('utf8', at, z < 0 ? b.length : z);
        at = z < 0 ? b.length : z + 1;
        return s;
    };
    const cwdIn = field();
    const to = [field(), field()];
    const env = {};
    for (let e = field(); e !== ''; e = field()) {
        const eq = e.indexOf('=');
        if (eq > 0) env[e.slice(0, eq)] = e.slice(eq + 1);
    }
    const body = b.subarray(at);
    const cwd = cwdIn ? hostPath(cwdIn) : process.cwd();
    delete env.MESSER_WASI_CWD;
    delete env.MESSER_WASI_OS;
    const io = ['inherit', 'inherit', 'inherit'];
    const opened = [];
    try {
        for (let s = 0; s < 2; s++) {
            if (!to[s]) continue;
            if (s === 1 && to[1] === to[0]) io[2] = io[1];
            else {
                io[s + 1] = fs.openSync(path.resolve(cwd, hostPath(to[s])), 'w', 0o600);
                opened.push(io[s + 1]);
            }
        }
    } catch {
        opened.forEach((f) => fs.closeSync(f));
        return { code: -1 };
    }
    if (mode & 1) io[1] = 'pipe';
    const opts = { cwd, env, stdio: io, maxBuffer: 1 << 30, windowsHide: true };
    let r;
    try {
        if (mode & 2) { // a program and its arguments, no shell
            const args = body.toString().split('\0');
            const exe = findProgram(args[0], cwd, env);
            if (!exe) r = { error: true };
            else if (process.platform === 'win32' && /\.(bat|cmd)$/i.test(exe)) {
                // cmd.exe reads a batch file's arguments again: only ones it can't take as commands (as msr_run_argv_to)
                for (const a of args.slice(1)) {
                    const m = /[&|<>^%!"()\r\n]/.exec(a);
                    if (m) { // refused: why, for the program to tell (the files close below)
                        return { code: -3, out: text(`can't pass '${a.slice(0, 60)}' to the batch file '${args[0]}': cmd.exe would read the ${m[0]} in it as part of a command`) };
                    }
                }
                r = spawnSync(env.ComSpec || 'cmd.exe', ['/d', '/s', '/c', `"${[exe, ...args.slice(1)].map(quoteArg).join(' ')}"`], { ...opts, windowsVerbatimArguments: true });
            } else r = spawnSync(exe, args.slice(1), { ...opts, argv0: args[0] });
        } else r = spawnSync(body.toString(), { ...opts, shell: true });
    } finally {
        opened.forEach((f) => fs.closeSync(f));
    }
    let code = r.error ? -1 : r.status ?? (r.signal ? 128 + (os.constants.signals[r.signal] || 0) : -1);
    if (mode & 2 && code === 127 && process.platform !== 'win32') code = -1;
    return { code, out: mode & 1 && !r.error ? r.stdout : null };
}

// ---- folders, on Windows: Node's WASI there can't list them ----
// The runner keeps where each folder opened (O_DIRECTORY) is, and lists it
// itself (fd_readdir) when Node can't; a folder Node won't open at all gets
// a number of the runner's own.

function folders(W, preopens, mem) {
    const orig = { ...W };
    const base = new Map(Object.values(preopens).map((real, i) => [3 + i, path.resolve(real)]));
    const dirs = new Map();
    let next = 0x7ff00000;
    const dv = () => new DataView(mem().buffer);
    W.path_open = (fd, dirflags, p, plen, oflags, ...rest) => {
        const r = orig.path_open(fd, dirflags, p, plen, oflags, ...rest);
        if (!(oflags & 2)) return r;
        const from = base.get(fd) ?? dirs.get(fd)?.host;
        if (from === undefined) return r;
        const host = path.resolve(from, Buffer.from(new Uint8Array(mem().buffer, p, plen)).toString());
        const out = rest[rest.length - 1];
        if (r === 0) { // Node's own: kept, for listing it if Node can't
            dirs.set(dv().getUint32(out, true), { host, list: null, own: false });
            return 0;
        }
        try {
            if (!fs.statSync(host).isDirectory()) return r;
        } catch {
            return r;
        }
        const id = next++;
        dirs.set(id, { host, list: null, own: true });
        dv().setUint32(out, id, true);
        return 0;
    };
    W.fd_readdir = (fd, buf, len, cookie, usedp) => {
        const d = dirs.get(fd);
        if (!d || !d.own) {
            const r = orig.fd_readdir(fd, buf, len, cookie, usedp);
            if (r !== 52 || !d) return r; // 52: ENOSYS
        }
        if (!d.list) {
            try {
                d.list = fs.readdirSync(d.host, { withFileTypes: true });
            } catch {
                return 44; // ENOENT
            }
        }
        const m = new Uint8Array(mem().buffer);
        let at = buf;
        const end = buf + len;
        for (let i = Number(cookie); i < d.list.length && at < end; i++) {
            const e = d.list[i];
            const name = Buffer.from(e.name);
            const rec = Buffer.alloc(24 + name.length); // d_next, d_ino, d_namlen, d_type, then the name
            rec.writeBigUInt64LE(BigInt(i + 1), 0);
            rec.writeBigUInt64LE(BigInt(i + 1), 8);
            rec.writeUInt32LE(name.length, 16);
            rec[20] = e.isDirectory() ? 3 : e.isFile() ? 4 : e.isSymbolicLink() ? 7 : 0;
            name.copy(rec, 24);
            const n = Math.min(rec.length, end - at);
            m.set(rec.subarray(0, n), at);
            at += n;
        }
        dv().setUint32(usedp, at - buf, true);
        return 0;
    };
    W.fd_close = (fd) => {
        const d = dirs.get(fd);
        dirs.delete(fd);
        return d && d.own ? 0 : orig.fd_close(fd);
    };
    W.fd_fdstat_get = (fd, p) => {
        if (!dirs.get(fd)?.own) return orig.fd_fdstat_get(fd, p);
        const v = dv();
        v.setUint8(p, 3); // a directory
        v.setUint16(p + 2, 0, true);
        v.setBigUint64(p + 8, 0x1fffffffn, true);
        v.setBigUint64(p + 16, 0x1fffffffn, true);
        return 0;
    };
    W.fd_filestat_get = (fd, p) => {
        const d = dirs.get(fd);
        if (!d || !d.own) return orig.fd_filestat_get(fd, p);
        let st;
        try {
            st = fs.statSync(d.host, { bigint: true });
        } catch {
            return 44;
        }
        const v = dv();
        v.setBigUint64(p, st.dev, true);
        v.setBigUint64(p + 8, st.ino, true);
        v.setUint8(p + 16, 3);
        v.setBigUint64(p + 24, st.nlink, true);
        v.setBigUint64(p + 32, st.size, true);
        v.setBigUint64(p + 40, st.atimeNs, true);
        v.setBigUint64(p + 48, st.mtimeNs, true);
        v.setBigUint64(p + 56, st.ctimeNs, true);
        return 0;
    };
}

// ---- a worker: the program's main thread, or one it spawned ----

async function run() {
    const { file, args, env, preopens, module, lim, tids, kind, tid, arg, room } = workerData;
    const memory = workerData.memory || (lim ? new WebAssembly.Memory({ initial: lim.min, maximum: lim.max }) : null);
    const ctrl = new Int32Array(room, 0, 4);
    const back = new Uint8Array(room, 16);
    const wasi = new WASI({
        version: 'preview1',
        args: [file, ...args],
        env,
        preopens,
        returnOnExit: true,
    });
    class Exit {
        constructor(code) { this.code = code; }
    }
    let instance;
    const mem = () => memory || instance.exports.memory;
    const imports = wasi.getImportObject();
    // exit: thrown up to here (whichever thread calls it), not left to Node
    imports.wasi_snapshot_preview1 = { ...imports.wasi_snapshot_preview1, proc_exit(code) { throw new Exit(code); } };
    if (process.platform === 'win32') folders(imports.wasi_snapshot_preview1, preopens, mem);
    imports.wasi = {
        'thread-spawn'(startArg) {
            const t = Atomics.add(tids, 0, 1) + 1;
            parentPort.postMessage({ spawn: { tid: t, arg: startArg } });
            return t;
        },
    };
    const bytes = (p, n) => (n > 0 ? new Uint8Array(mem().buffer).slice(p, p + n) : null);
    // the main thread does it; this thread waits for the answer
    const ask = (kind, m, outPtr) => {
        Atomics.store(ctrl, 0, 0);
        parentPort.postMessage({ [kind]: m });
        Atomics.wait(ctrl, 0, 0);
        const n = ctrl[2];
        if (n > 0) new Uint8Array(mem().buffer).set(back.subarray(0, n), outPtr);
        return ctrl[1];
    };
    let printed = null; // what the last program started printed, until it's taken
    imports.messer = {
        net(op, a, b, c, inPtr, inLen, outPtr, outCap) {
            return ask('net', { op, a, b, c, data: bytes(inPtr, inLen), cap: Math.min(outCap, ROOM) }, outPtr);
        },
        sys(op, a, inPtr, inLen, outPtr, outCap) {
            if (op === SYS.RUN) {
                const r = runProgram(a, bytes(inPtr, inLen) || new Uint8Array(0));
                printed = r.out;
                return r.code;
            }
            if (op === SYS.TAKE) {
                const n = printed ? printed.length : 0;
                if (n && outCap >= n) {
                    new Uint8Array(mem().buffer).set(printed, outPtr);
                    printed = null;
                }
                return n;
            }
            return ask('sys', { op, a, cap: Math.min(outCap, ROOM) }, outPtr);
        },
        win(op, a, b, c, inPtr, inLen, outPtr, outCap) {
            const m = { op, a, b, c, data: bytes(inPtr, inLen), cap: Math.min(outCap, ROOM) };
            if ((op & 255) === WIN.PRESENT || (op & 255) === WIN.TITLE) { // nothing to wait for
                parentPort.postMessage({ win: m }, m.data ? [m.data.buffer] : []);
                return 0;
            }
            return ask('win', m, outPtr);
        },
    };
    if (memory) imports.env = { memory };
    let stackTop = null;
    let code = 0;
    let ended = kind === 'main'; // a spawned thread that returns ends quietly
    try {
        instance = await WebAssembly.instantiate(module, imports);
        const sp = instance.exports.__stack_pointer;
        if (sp instanceof WebAssembly.Global) stackTop = sp.value;
        if (kind === 'main') {
            code = wasi.start(instance) ?? 0;
        } else {
            wasi.finalizeBindings(instance, { memory: mem() });
            instance.exports.wasi_thread_start(tid, arg);
        }
    } catch (e) {
        ended = true;
        if (e instanceof Exit) {
            code = e.code;
        } else {
            const msg = String(e && e.message || e);
            // what the program printed before the trap, still in its buffers
            // (from the top of the stack again: after an overflow it is used up)
            try {
                if (stackTop !== null) instance.exports.__stack_pointer.value = stackTop;
                if (instance && instance.exports.msr_flush) instance.exports.msr_flush();
            } catch {}
            // the stack sits below the data, so running out of it is an access out of bounds too
            const what = e instanceof RangeError || /stack|out of bounds/i.test(msg)
                ? 'stack overflow (the recursion is too deep) or invalid memory access (a bad pointer in unsafe code)'
                : e instanceof WebAssembly.RuntimeError ? `the program crashed (${msg})` : msg;
            writeSync(2, `panic: ${what}\n`);
            code = 101;
        }
    }
    if (ended) parentPort.postMessage({ exit: code });
}

if (isMainThread) await serve();
else await run();
