// Messer for VS Code. Everything the editor knows about the code comes from
// `messer lsp`, the language server built into the compiler: errors and
// warnings as you type, hover, go to definition, highlights, references,
// rename, the outline, workspace symbols, semantic colors, completion,
// signature help, type hints, quick fixes and formatting. This file is a small
// Language Server Protocol client: plain JavaScript, no dependencies
// (test/test.js tests it under Node with the real compiler).
const vscode = require("vscode");
const cp = require("child_process");
const path = require("path");
const fs = require("fs");
const url = require("url");

let diagnostics;
const semanticChanged = new vscode.EventEmitter();

function compiler() {
    const set = vscode.workspace.getConfiguration("messer").get("compilerPath");
    if (set) return set;
    for (const f of vscode.workspace.workspaceFolders || []) {
        for (const name of ["messer.exe", "messer"]) {
            const p = path.join(f.uri.fsPath, "build", name);
            if (fs.existsSync(p)) return p;
        }
    }
    // Linux/macOS install.sh puts messer in ~/.local/bin, which VS Code started from
    // the Dock or a desktop menu may not have on its PATH
    if (process.platform !== "win32") {
        const local = path.join(require("os").homedir(), ".local", "bin", "messer");
        if (fs.existsSync(local)) return local;
    }
    return "messer";
}

const setting = (k, d) => vscode.workspace.getConfiguration("messer").get(k, d);
const isMesser = doc => doc && doc.languageId === "messer" && doc.uri.scheme === "file";

// ---- the server ----

let server = null;          // the running `messer lsp`, or null
let starting = null;        // a promise while it starts
let stopping = false;
let warnedMissing = false;
const crashes = [];          // when it stopped by itself (restarts stop after 5 in 3 minutes)
const synced = new Map();    // uri -> { doc, version } as last sent to the server
const waiters = new Map();   // uri -> [resolve] for the next problems of that file

class Server {
    constructor(exe, cwd) {
        this.next = 1;
        this.pending = new Map();
        this.buf = Buffer.alloc(0);
        this.child = cp.spawn(exe, ["lsp"], { cwd });
        this.exited = new Promise(resolve => {
            this.child.on("error", e => { this.failed = e; resolve(); });
            this.child.on("exit", resolve);
        });
        this.exited.then(() => {
            for (const p of this.pending.values()) p.reject(new Error("the Messer language server stopped"));
            this.pending.clear();
        });
        this.child.stdout.on("data", d => this.data(d));
        this.child.stderr.on("data", d => { if (setting("traceServer")) console.log("[messer lsp] " + d); });
        this.child.stdin.on("error", () => {});
    }
    data(d) {
        this.buf = this.buf.length ? Buffer.concat([this.buf, d]) : d;
        for (;;) {
            const h = this.buf.indexOf("\r\n\r\n");
            if (h < 0) return;
            const m = /content-length:\s*(\d+)/i.exec(this.buf.subarray(0, h).toString("ascii"));
            const n = m ? +m[1] : 0;
            if (this.buf.length < h + 4 + n) return;
            const body = this.buf.subarray(h + 4, h + 4 + n).toString("utf8");
            this.buf = this.buf.subarray(h + 4 + n);
            let msg;
            try { msg = JSON.parse(body); } catch (e) { continue; }
            this.message(msg);
        }
    }
    message(msg) {
        if (msg.method && msg.id !== undefined) {   // the server asks
            if (msg.method === "workspace/semanticTokens/refresh" || msg.method === "workspace/inlayHint/refresh")
                semanticChanged.fire();
            this.send({ jsonrpc: "2.0", id: msg.id, result: null });
        } else if (msg.method) {
            if (msg.method === "textDocument/publishDiagnostics") published(msg.params);
        } else {
            const p = this.pending.get(msg.id);
            if (!p) return;
            this.pending.delete(msg.id);
            if (msg.error) p.reject(new Error(msg.error.message));
            else p.resolve(msg.result);
        }
    }
    send(msg) {
        const body = Buffer.from(JSON.stringify(msg), "utf8");
        this.child.stdin.write("Content-Length: " + body.length + "\r\n\r\n");
        this.child.stdin.write(body);
    }
    request(method, params) {
        const id = this.next++;
        return new Promise((resolve, reject) => {
            this.pending.set(id, { resolve, reject });
            this.send({ jsonrpc: "2.0", id, method, params });
        });
    }
    notify(method, params) { this.send({ jsonrpc: "2.0", method, params }); }
}

function start() {
    if (server) return Promise.resolve(server);
    if (starting) return starting;
    if (!vscode.workspace.isTrusted) return Promise.resolve(null); // Restricted Mode: no compiler runs
    const folders = vscode.workspace.workspaceFolders || [];
    const cwd = folders.length ? folders[0].uri.fsPath : process.cwd();
    let s;
    try { s = new Server(compiler(), cwd); } catch (e) { return Promise.resolve(null); }
    starting = s.request("initialize", {
        processId: process.pid,
        rootUri: folders.length ? folders[0].uri.toString() : null,
        workspaceFolders: folders.map(f => ({ uri: url.pathToFileURL(f.uri.fsPath).href, name: path.basename(f.uri.fsPath) })),
        capabilities: { workspace: { semanticTokens: { refreshSupport: true }, inlayHint: { refreshSupport: true } } },
        initializationOptions: { checkAsYouType: !!setting("checkOnSave") },
    }).then(() => {
        s.notify("initialized", {});
        server = s;
        starting = null;
        synced.clear();
        for (const d of vscode.workspace.textDocuments) if (isMesser(d)) sync(d);
        return s;
    }, () => { starting = null; return null; });
    s.exited.then(() => {
        const was = server === s;
        if (was) server = null;
        if (s.failed && s.failed.code === "ENOENT") {
            if (!warnedMissing) {
                warnedMissing = true;
                vscode.window.showWarningMessage(
                    "Messer: can't find the compiler. Set 'messer.compilerPath' to the messer program (messer.exe on Windows).", "Open Settings")
                    .then(c => { if (c) vscode.commands.executeCommand("workbench.action.openSettings", "messer.compilerPath"); });
            }
            return;
        }
        if (!was || stopping) return;
        const now = Date.now();
        crashes.push(now);
        while (crashes.length && now - crashes[0] > 180000) crashes.shift();
        if (crashes.length > 5) {
            vscode.window.showErrorMessage("Messer: the language server stopped 5 times in 3 minutes; it stays off until VS Code restarts.");
            return;
        }
        setTimeout(() => start(), 500);
    });
    return starting;
}

function stop() {
    const s = server;
    server = null;
    if (!s) return Promise.resolve();
    stopping = true;
    const done = s.request("shutdown", null).then(() => s.notify("exit", null), () => {});
    const timeout = new Promise(r => setTimeout(r, 2000));
    return Promise.race([done.then(() => s.exited), timeout]).then(() => {
        try { s.child.kill(); } catch (e) {}
        stopping = false;
    });
}

// the server holds the text of every open Messer file
function sync(doc) {
    if (!server || !isMesser(doc)) return;
    const key = doc.uri.toString();
    const was = synced.get(key);
    if (!was) {
        server.notify("textDocument/didOpen", { textDocument: { uri: uriOf(doc), languageId: "messer", version: doc.version, text: doc.getText() } });
    } else if (was.doc !== doc || was.version !== doc.version) {
        server.notify("textDocument/didChange", { textDocument: { uri: uriOf(doc), version: doc.version }, contentChanges: [{ text: doc.getText() }] });
    } else return;
    synced.set(key, { doc, version: doc.version });
}

function closed(doc) {
    const key = doc.uri.toString();
    if (server && synced.has(key)) server.notify("textDocument/didClose", { textDocument: { uri: uriOf(doc) } });
    synced.delete(key);
}

// the server's URI for a file (the same spelling the server sends back)
const uriOf = doc => url.pathToFileURL(doc.uri.fsPath).href;
const fileOf = u => vscode.Uri.file(url.fileURLToPath(u));

// ask the server about a document (after sending it the latest text)
async function ask(doc, method, params) {
    const s = await start();
    if (!s || !isMesser(doc)) return null;
    sync(doc);
    return s.request(method, Object.assign({ textDocument: { uri: uriOf(doc) } }, params));
}

// check a file now: resolves once its problems are in
async function analyze(doc) {
    const s = await start();
    if (!s || !isMesser(doc)) return;
    const u = uriOf(doc);
    const got = new Promise(resolve => {
        if (!waiters.has(u)) waiters.set(u, []);
        waiters.get(u).push(resolve);
        setTimeout(resolve, 60000);
    });
    const fresh = !synced.has(doc.uri.toString());
    sync(doc);
    if (!fresh) s.notify("textDocument/didSave", { textDocument: { uri: u } });
    return got;
}

// ---- converting the protocol's shapes ----

const pos = p => new vscode.Position(p.line, p.character);
const range = r => new vscode.Range(pos(r.start), pos(r.end));
const lspPos = p => ({ line: p.line, character: p.character });
const lspRange = r => ({ start: lspPos(r.start), end: lspPos(r.end) });
const location = l => new vscode.Location(fileOf(l.uri), range(l.range));

const SYMBOL_KINDS = ["File", "Module", "Namespace", "Package", "Class", "Method", "Property", "Field", "Constructor", "Enum",
    "Interface", "Function", "Variable", "Constant", "String", "Number", "Boolean", "Array", "Object", "Key", "Null",
    "EnumMember", "Struct", "Event", "Operator", "TypeParameter"];
const COMPLETION_KINDS = ["Text", "Method", "Function", "Constructor", "Field", "Variable", "Class", "Interface", "Module",
    "Property", "Unit", "Value", "Enum", "Keyword", "Snippet", "Color", "File", "Reference", "Folder", "EnumMember",
    "Constant", "Struct", "Event", "Operator", "TypeParameter"];
const symbolKind = k => vscode.SymbolKind[SYMBOL_KINDS[k - 1] || "Variable"];

function published(params) {
    const uri = fileOf(params.uri);
    const list = params.diagnostics.map(p => {
        const d = new vscode.Diagnostic(range(p.range), p.message,
            p.severity === 1 ? vscode.DiagnosticSeverity.Error : vscode.DiagnosticSeverity.Warning);
        d.source = p.source || "messer";
        d.code = p.code;
        if (p.relatedInformation)
            d.relatedInformation = p.relatedInformation.map(r => new vscode.DiagnosticRelatedInformation(location(r.location), r.message));
        d.lsp = p;
        return d;
    });
    if (list.length) diagnostics.set(uri, list);
    else diagnostics.delete(uri);
    const w = waiters.get(params.uri);
    if (w) { waiters.delete(params.uri); for (const f of w) f(); }
}

function workspaceEdit(e) {
    const out = new vscode.WorkspaceEdit();
    for (const [u, edits] of Object.entries((e && e.changes) || {}))
        for (const t of edits) out.replace(fileOf(u), range(t.range), t.newText);
    return out;
}

function documentSymbol(s) {
    const d = new vscode.DocumentSymbol(s.name, s.detail || "", symbolKind(s.kind), range(s.range), range(s.selectionRange || s.range));
    d.children = (s.children || []).map(documentSymbol);
    return d;
}

function completionItem(c) {
    const it = new vscode.CompletionItem(c.label, vscode.CompletionItemKind[COMPLETION_KINDS[(c.kind || 1) - 1]]);
    if (c.detail) it.detail = c.detail;
    if (c.documentation) it.documentation = new vscode.MarkdownString(c.documentation.value || c.documentation);
    if (c.insertText) it.insertText = c.insertTextFormat === 2 ? new vscode.SnippetString(c.insertText) : c.insertText;
    if (c.sortText) it.sortText = c.sortText;
    if (c.filterText) it.filterText = c.filterText;
    return it;
}

// ---- the editor's questions ----

async function hover(doc, p) {
    const h = await ask(doc, "textDocument/hover", { position: lspPos(p) });
    if (!h) return null;
    const value = typeof h.contents === "string" ? h.contents : h.contents.value;
    return new vscode.Hover(new vscode.MarkdownString(value), h.range ? range(h.range) : undefined);
}

async function definition(doc, p) {
    const r = await ask(doc, "textDocument/definition", { position: lspPos(p) });
    if (!r) return null;
    return (Array.isArray(r) ? r : [r]).map(location);
}

async function highlights(doc, p) {
    const r = await ask(doc, "textDocument/documentHighlight", { position: lspPos(p) });
    return (r || []).map(h => new vscode.DocumentHighlight(range(h.range),
        h.kind === 3 ? vscode.DocumentHighlightKind.Write : vscode.DocumentHighlightKind.Read));
}

async function references(doc, p, context) {
    const r = await ask(doc, "textDocument/references", { position: lspPos(p), context: { includeDeclaration: context ? !!context.includeDeclaration : true } });
    return (r || []).map(location);
}

async function prepareRename(doc, p) {
    const r = await ask(doc, "textDocument/prepareRename", { position: lspPos(p) });
    if (!r) throw new Error("This can't be renamed.");
    return r.range ? { range: range(r.range), placeholder: r.placeholder } : range(r);
}

async function rename(doc, p, newName) {
    return workspaceEdit(await ask(doc, "textDocument/rename", { position: lspPos(p), newName }));
}

async function outline(doc) {
    return ((await ask(doc, "textDocument/documentSymbol", {})) || []).map(documentSymbol);
}

async function workspaceSymbols(query) {
    const s = await start();
    if (!s) return [];
    for (const d of vscode.workspace.textDocuments) sync(d);
    const r = await s.request("workspace/symbol", { query });
    return (r || []).map(x => new vscode.SymbolInformation(x.name, symbolKind(x.kind), x.containerName || "", location(x.location)));
}

const TOKEN_TYPES = ["namespace", "type", "struct", "enum", "interface", "enumMember", "parameter", "variable",
    "property", "function", "method"];
const TOKEN_MODS = ["declaration", "readonly", "defaultLibrary", "mutable"];
const legend = new vscode.SemanticTokensLegend(TOKEN_TYPES, TOKEN_MODS);

const semantic = {
    onDidChangeSemanticTokens: semanticChanged.event,
    async provideDocumentSemanticTokens(doc) {
        const r = await ask(doc, "textDocument/semanticTokens/full", {});
        return new vscode.SemanticTokens(new Uint32Array((r && r.data) || []));
    },
};

async function complete(doc, p) {
    const r = await ask(doc, "textDocument/completion", { position: lspPos(p) });
    return (Array.isArray(r) ? r : (r && r.items) || []).map(completionItem);
}

async function signatureHelp(doc, p) {
    const r = await ask(doc, "textDocument/signatureHelp", { position: lspPos(p) });
    if (!r || !r.signatures || !r.signatures.length) return undefined;
    const h = new vscode.SignatureHelp();
    h.signatures = r.signatures.map(s => {
        const doc_ = s.documentation ? new vscode.MarkdownString(s.documentation.value || s.documentation) : undefined;
        const si = new vscode.SignatureInformation(s.label, doc_);
        si.parameters = (s.parameters || []).map(x => new vscode.ParameterInformation(x.label));
        return si;
    });
    h.activeSignature = r.activeSignature || 0;
    h.activeParameter = r.activeParameter || 0;
    return h;
}

async function inlayHints(doc, r) {
    if (!setting("inlayHints.types", true)) return [];
    const hs = await ask(doc, "textDocument/inlayHint", { range: lspRange(r) });
    return (hs || []).map(h => {
        const x = new vscode.InlayHint(pos(h.position), typeof h.label === "string" ? h.label : h.label.map(l => l.value).join(""),
            h.kind === 2 ? vscode.InlayHintKind.Parameter : vscode.InlayHintKind.Type);
        if (h.paddingLeft) x.paddingLeft = true;
        return x;
    });
}

async function codeActions(doc, r, context) {
    const diags = (context && context.diagnostics) || [];
    const at = r || (diags.length ? diags[0].range : new vscode.Range(0, 0, 0, 0));
    const acts = await ask(doc, "textDocument/codeAction", {
        range: lspRange(at),
        context: { diagnostics: diags.map(d => d.lsp || { range: lspRange(d.range), message: d.message, severity: d.severity === vscode.DiagnosticSeverity.Error ? 1 : 2, source: "messer" }) },
    });
    return (acts || []).map(a => {
        const c = new vscode.CodeAction(a.title, vscode.CodeActionKind.QuickFix);
        c.edit = workspaceEdit(a.edit);
        c.isPreferred = !!a.isPreferred;
        c.diagnostics = diags;
        return c;
    });
}

async function formatDocument(doc, options) {
    const r = await ask(doc, "textDocument/formatting", { options: { tabSize: (options && options.tabSize) || 4, insertSpaces: true } });
    return (r || []).map(t => vscode.TextEdit.replace(range(t.range), t.newText));
}

// ---- commands ----

function askTrust() {
    vscode.window.showWarningMessage(
        "Messer: this folder is in Restricted Mode, so its code can't be checked or run. Trust the folder to turn it on.",
        "Manage Workspace Trust").then(c => { if (c) vscode.commands.executeCommand("workbench.trust.manage"); });
}

function runTask(name, args) {
    if (!vscode.workspace.isTrusted) { askTrust(); return; }
    const ed = vscode.window.activeTextEditor;
    if (!ed || ed.document.languageId !== "messer") {
        vscode.window.showInformationMessage("Messer: open a .msr file first.");
        return;
    }
    const doc = ed.document;
    doc.save().then(() => {
        const file = doc.uri.fsPath;
        const exec = new vscode.ProcessExecution(compiler(), args(file), { cwd: path.dirname(file) });
        const task = new vscode.Task({ type: "messer" }, vscode.TaskScope.Workspace,
            `${name} ${path.basename(file)}`, "messer", exec);
        task.presentationOptions = { reveal: vscode.TaskRevealKind.Always, clear: true, focus: true };
        vscode.tasks.executeTask(task);
    });
}

function activate(context) {
    diagnostics = vscode.languages.createDiagnosticCollection("messer");
    const sel = { language: "messer" };
    context.subscriptions.push(
        diagnostics,
        { dispose: () => { stop(); } },
        vscode.workspace.onDidOpenTextDocument(d => { if (isMesser(d)) start().then(() => sync(d)); }),
        vscode.workspace.onDidChangeTextDocument(e => sync(e.document)),
        vscode.workspace.onDidSaveTextDocument(d => {
            if (server && isMesser(d)) { sync(d); server.notify("textDocument/didSave", { textDocument: { uri: uriOf(d) } }); }
        }),
        vscode.workspace.onDidCloseTextDocument(closed),
        vscode.languages.registerHoverProvider(sel, { provideHover: hover }),
        vscode.languages.registerDefinitionProvider(sel, { provideDefinition: definition }),
        vscode.languages.registerDocumentHighlightProvider(sel, { provideDocumentHighlights: highlights }),
        vscode.languages.registerReferenceProvider(sel, { provideReferences: references }),
        vscode.languages.registerRenameProvider(sel, { provideRenameEdits: rename, prepareRename }),
        vscode.languages.registerWorkspaceSymbolProvider({ provideWorkspaceSymbols: workspaceSymbols }),
        vscode.languages.registerSignatureHelpProvider(sel, { provideSignatureHelp: signatureHelp },
            { triggerCharacters: ["(", ","], retriggerCharacters: [")"] }),
        vscode.languages.registerCodeActionsProvider(sel, { provideCodeActions: codeActions },
            { providedCodeActionKinds: [vscode.CodeActionKind.QuickFix] }),
        vscode.languages.registerDocumentSymbolProvider(sel, { provideDocumentSymbols: outline }),
        vscode.languages.registerDocumentSemanticTokensProvider(sel, semantic, legend),
        vscode.languages.registerCompletionItemProvider(sel, { provideCompletionItems: complete }, "."),
        vscode.languages.registerDocumentFormattingEditProvider(sel, { provideDocumentFormattingEdits: formatDocument }),
        vscode.commands.registerCommand("messer.run", () => runTask("run", f => ["run", f])),
        vscode.commands.registerCommand("messer.runNative", () => runTask("run --native", f => ["run", f, "--native"])),
        vscode.commands.registerCommand("messer.check", () => {
            if (!vscode.workspace.isTrusted) { askTrust(); return; }
            const ed = vscode.window.activeTextEditor;
            if (ed) analyze(ed.document);
        }),
        vscode.commands.registerCommand("messer.restartServer", () => stop().then(() => { crashes.length = 0; return start(); })),
        vscode.commands.registerCommand("messer.explain", () => runTask("explain", f => ["explain", f]))
    );
    if (vscode.languages.registerInlayHintsProvider)
        context.subscriptions.push(vscode.languages.registerInlayHintsProvider(sel,
            { provideInlayHints: inlayHints, onDidChangeInlayHints: semanticChanged.event }));
    if (vscode.workspace.onDidChangeConfiguration)
        context.subscriptions.push(vscode.workspace.onDidChangeConfiguration(e => {
            if (e.affectsConfiguration("messer.compilerPath") || e.affectsConfiguration("messer.checkOnSave"))
                stop().then(start);
            else if (e.affectsConfiguration("messer.inlayHints")) semanticChanged.fire();
        }));
    if (vscode.workspace.onDidGrantWorkspaceTrust)
        context.subscriptions.push(vscode.workspace.onDidGrantWorkspaceTrust(() => start()));
    if (!vscode.workspace.isTrusted && vscode.workspace.textDocuments.some(d => d.languageId === "messer")) askTrust();
    if (vscode.workspace.textDocuments.some(isMesser)) start();
}

function deactivate() { return stop(); }

module.exports = { activate, deactivate, _test: { analyze, stop, server: () => server } };
