// Runs a WebAssembly program made by messer build --wasm in Node.js (its
// WASI, preview 1):
//   node messer_wasi.mjs program.wasm [args...]
// The program sees the environment, its arguments, and the files under the
// current folder (and, by absolute path, the whole file system). A trap (a
// bad memory access, the stack running out) is reported as a panic, exit
// code 101, as a program built for the system would report it.
//
// It runs on a thread of its own: the WebAssembly code's calls also take
// room on the engine's stack, and the main thread's (about 1 MB) is far
// smaller than the 64 MB other Messer programs get.
import { readFile } from 'node:fs/promises';
import { writeSync } from 'node:fs';
import { WASI } from 'node:wasi';
import { Worker, isMainThread, workerData, parentPort } from 'node:worker_threads';
import process from 'node:process';

const STACK_MB = 1024;

if (isMainThread) {
    const [file, ...args] = process.argv.slice(2);
    if (!file) {
        process.stderr.write('usage: node messer_wasi.mjs <program.wasm> [args...]\n');
        process.exit(2);
    }
    const worker = new Worker(new URL(import.meta.url), {
        workerData: { file, args, env: { ...process.env } },
        resourceLimits: { stackSizeMb: STACK_MB },
        stdin: false,
    });
    let code = 101;
    worker.on('message', (c) => { code = c; });
    worker.on('error', (e) => {
        writeSync(2, `panic: ${e && e.message || e}\n`);
        code = 101;
    });
    worker.on('exit', () => { process.exitCode = code; });
} else {
    const { file, args, env } = workerData;
    const wasi = new WASI({
        version: 'preview1',
        args: [file, ...args],
        env,
        preopens: { '.': '.', '/': '/' },
        returnOnExit: true,
    });
    let instance;
    let stackTop = null;
    let code;
    try {
        const module = await WebAssembly.compile(await readFile(file));
        instance = await WebAssembly.instantiate(module, wasi.getImportObject());
        const sp = instance.exports.__stack_pointer;
        if (sp instanceof WebAssembly.Global) stackTop = sp.value;
        code = wasi.start(instance);
    } catch (e) {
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
    parentPort.postMessage(code);
}
