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
//  - the end: the program ending (or any thread calling exit, or trapping)
//    ends the process with its exit code, and every thread with it.
import { readFile } from 'node:fs/promises';
import { writeSync } from 'node:fs';
import { WASI } from 'node:wasi';
import { Worker, isMainThread, workerData, parentPort } from 'node:worker_threads';
import net from 'node:net';
import dgram from 'node:dgram';
import dns from 'node:dns';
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
        const m = /^([A-Za-z]):[\\/]?(.*)$/.exec(cwd);
        if (m) {
            const d = m[1].toLowerCase();
            preopens['/' + d] = m[1].toUpperCase() + ':\\';
            cwd = '/' + d + '/' + m[2].replace(/\\/g, '/');
        }
    }
    const env = { ...process.env, MESSER_WASI_CWD: cwd };
    const common = { file, args, env, preopens, module, memory, lim: lim && !lim.shared ? lim : null, tids };
    const sockets = new Sockets();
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
    CLOSE: 10, SHUTDOWN: 11, SOCKNAME: 12, PEERNAME: 13, RESOLVE: 14, POLL: 15, SOERROR: 16, NODELAY: 17 };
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

    // answers a thread: ret (and the bytes in out, up to what it has room for)
    answer(room, ret, out, cap) {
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
        default:
            return reply(-E.OTHER);
        }
    }
}

function lines(list) {
    const t = text(list.map((x) => `${x.family === 6 ? 6 : 4} ${x.address}`).join('\n'));
    return [t.length, t];
}

// ---- a worker: the program's main thread, or one it spawned ----

async function run() {
    const { file, args, env, preopens, module, lim, tids, kind, tid, arg, room } = workerData;
    const memory = workerData.memory || (lim ? new WebAssembly.Memory({ initial: lim.min, maximum: lim.max }) : null);
    const ctrl = new Int32Array(room, 0, 4);
    const answer = new Uint8Array(room, 16);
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
    imports.wasi = {
        'thread-spawn'(startArg) {
            const t = Atomics.add(tids, 0, 1) + 1;
            parentPort.postMessage({ spawn: { tid: t, arg: startArg } });
            return t;
        },
    };
    imports.messer = {
        net(op, a, b, c, inPtr, inLen, outPtr, outCap) {
            const data = inLen > 0 ? new Uint8Array(mem().buffer).slice(inPtr, inPtr + inLen) : null;
            Atomics.store(ctrl, 0, 0);
            parentPort.postMessage({ net: { op, a, b, c, data, cap: Math.min(outCap, ROOM) } });
            Atomics.wait(ctrl, 0, 0);
            const n = ctrl[2];
            if (n > 0) new Uint8Array(mem().buffer).set(answer.subarray(0, n), outPtr);
            return ctrl[1];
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
