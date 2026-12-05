// Messer for VS Code. As you type (and on open/save) the file goes through
// `messer ide <file> --stdin`, which checks it and reports every name with
// its kind, type, definition and docs. From that come: errors and warnings,
// hover ("(variable) name: txt"), go to definition, highlighting of every
// use of a name, the outline, and semantic colors (functions, parameters,
// fields, types... each their own color). Plain JavaScript, no dependencies.
const vscode = require("vscode");
const cp = require("child_process");
const path = require("path");
const fs = require("fs");

let diagnostics;
const infos = new Map();   // uri -> { symbols: [...], version }
const timers = new Map();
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

// ---- running the compiler ----

const LINE = /^(.*?):(\d+):(\d+): (error|warning|note): (.*)$/;

function parseDiagnostics(output, cwd) {
    const byFile = new Map();
    let last = null;
    for (const raw of output.split(/\r?\n/)) {
        const m = LINE.exec(raw);
        if (!m) continue;
        const file = path.resolve(cwd, m[1]);
        const line = Math.max(0, parseInt(m[2], 10) - 1);
        const col = Math.max(0, parseInt(m[3], 10) - 1);
        const range = new vscode.Range(line, col, line, col + 1);
        const uri = vscode.Uri.file(file);
        if (m[4] === "note" && last) {
            last.relatedInformation = (last.relatedInformation || []).concat(
                new vscode.DiagnosticRelatedInformation(new vscode.Location(uri, range), m[5]));
            continue;
        }
        const d = new vscode.Diagnostic(range, m[5],
            m[4] === "error" ? vscode.DiagnosticSeverity.Error : vscode.DiagnosticSeverity.Warning);
        d.source = "messer";
        d.code = m[4];
        if (!byFile.has(file)) byFile.set(file, []);
        byFile.get(file).push(d);
        last = d;
    }
    return byFile;
}

let warnedMissing = false;

function analyze(doc) {
    if (doc.languageId !== "messer" || doc.uri.scheme !== "file") return;
    if (!vscode.workspace.isTrusted) return; // Restricted Mode: no compiler runs until the folder is trusted
    const file = doc.uri.fsPath;
    const cwd = path.dirname(file);
    const version = doc.version;
    let out = "", err = "";
    let child;
    try {
        child = cp.spawn(compiler(), ["ide", file, "--stdin"], { cwd });
    } catch (e) {
        return;
    }
    child.on("error", e => {
        if (e.code === "ENOENT" && !warnedMissing) {
            warnedMissing = true;
            vscode.window.showWarningMessage(
                "Messer: can't find the compiler. Set 'messer.compilerPath' to the messer program (messer.exe on Windows).", "Open Settings")
                .then(c => { if (c) vscode.commands.executeCommand("workbench.action.openSettings", "messer.compilerPath"); });
        }
    });
    child.stdout.on("data", d => out += d);
    child.stderr.on("data", d => err += d);
    child.on("close", () => {
        if (doc.version !== version) return; // edited meanwhile: a newer run follows
        diagnostics.delete(doc.uri);
        for (const [f, list] of parseDiagnostics(err, cwd)) diagnostics.set(vscode.Uri.file(f), list);
        let report;
        try { report = JSON.parse(out); } catch (e) { return; } // keep the last good names while the file doesn't parse
        if (Array.isArray(report)) report = { symbols: report, types: {}, modules: {} };
        let symbols = report.symbols || [];
        if (symbols.length === 0 && infos.has(doc.uri.toString())) return;
        const seen = new Set();
        symbols = symbols.filter(s => { const k = s.l + ":" + s.c; if (seen.has(k)) return false; seen.add(k); return true; });
        for (const s of symbols) if (s.df) s.df = path.resolve(cwd, s.df);
        infos.set(doc.uri.toString(), { symbols, types: report.types || {}, modules: report.modules || {} });
        semanticChanged.fire();
    });
    child.stdin.end(doc.getText());
}

function schedule(doc, delay) {
    const key = doc.uri.toString();
    clearTimeout(timers.get(key));
    timers.set(key, setTimeout(() => analyze(doc), delay));
}

// ---- looking names up ----

function symbolAt(doc, pos) {
    const info = infos.get(doc.uri.toString());
    if (!info) return null;
    for (const s of info.symbols)
        if (s.l - 1 === pos.line && pos.character >= s.c - 1 && pos.character <= s.c - 1 + s.n) return s;
    return null;
}

const sameThing = (a, b) => a.df && b.df && a.df === b.df && a.dl === b.dl && a.dc === b.dc;

const BUILTIN_DOCS = {
    print: "print(a, b, ...): the values separated by spaces, then a new line.",
    input: "input(prompt): a line typed by the user (txt).",
    len: "len(x): characters of a txt, elements of a list, keys of a dict.",
    abs: "abs(x): the value without its sign.",
    min: "min(a, b) / min(xs): the smaller / the smallest.",
    max: "max(a, b) / max(xs): the larger / the largest.",
    sum: "sum(xs): the total of a list of numbers.",
    enumerate: "enumerate(xs): each element with its position, for i, x in enumerate(xs).",
    zip: "zip(xs, ys): pairs, as long as the shorter list.",
    range: "range(n) / range(a, b) / range(a, b, step): the same as 0..n / a..b.",
    sorted: "sorted(xs, key=..., reverse=...): a sorted copy.",
    ord: "ord(ch): a character's Unicode code point.",
    chr: "chr(n): the character of a code point.",
    assert: "assert cond, msg: stop the program if cond is false.",
    append: "xs.append(x): add x at the end.",
    pop: "xs.pop(): take out the last element.",
    insert: "xs.insert(i, x): put x at position i.",
    sort: "xs.sort(key=..., reverse=...): sort in place.",
    reverse: "xs.reverse(): reverse in place.",
    clear: "clear(): remove every element.",
    contains: "contains(x): is x in it?",
    get: "d.get(k) / d.get(k, default): the value for k, or none / the default.",
    keys: "d.keys(): the keys, in insertion order.",
    values: "d.values(): the values, in insertion order.",
    items: "d.items(): (key, value) pairs.",
    remove: "d.remove(k): take k out.",
    map: "xs.map(fn(x) => ...): a new list of the results.",
    filter: "xs.filter(fn(x) => ...): the elements that pass.",
    upper: "s.upper(): in capitals.",
    lower: "s.lower(): in small letters.",
    trim: "s.trim(): without spaces at both ends.",
    replace: "s.replace(old, new): every old replaced.",
    starts_with: "s.starts_with(p)", ends_with: "s.ends_with(p)",
    repeat: "s.repeat(n): n copies joined.",
};

const KIND_LABEL = { var: "variable", builtin: "built-in" };

function hover(doc, pos) {
    const s = symbolAt(doc, pos);
    if (!s) return null;
    const md = new vscode.MarkdownString();
    let head;
    if (s.sig) head = s.k === "field" ? `(field) ${s.sig}${s.t ? ": " + s.t : ""}` : `(${s.k}) ${s.sig}`;
    else if (s.k === "var") head = `(variable) var ${s.name}${s.t ? ": " + s.t : ""}`;
    else head = `(${KIND_LABEL[s.k] || s.k}) ${s.name}${s.t ? ": " + s.t : ""}`;
    md.appendCodeblock(head, "messer");
    let docText = s.doc;
    if ((s.k === "builtin" || (s.k === "method" && s.doc === "built-in")) && BUILTIN_DOCS[s.name]) docText = BUILTIN_DOCS[s.name];
    if (docText) md.appendMarkdown("\n" + docText.replace(/\n/g, "  \n"));
    if (s.df && s.df !== doc.uri.fsPath) md.appendMarkdown(`\n\n*${path.basename(s.df)}*`);
    return new vscode.Hover(md, new vscode.Range(s.l - 1, s.c - 1, s.l - 1, s.c - 1 + s.n));
}

function definition(doc, pos) {
    const s = symbolAt(doc, pos);
    if (!s || !s.df) return null;
    return new vscode.Location(vscode.Uri.file(s.df), new vscode.Position(s.dl - 1, s.dc - 1));
}

function highlights(doc, pos) {
    const s = symbolAt(doc, pos);
    if (!s) return [];
    const info = infos.get(doc.uri.toString());
    return info.symbols.filter(o => o === s || sameThing(o, s)).map(o => new vscode.DocumentHighlight(
        new vscode.Range(o.l - 1, o.c - 1, o.l - 1, o.c - 1 + o.n),
        o.decl ? vscode.DocumentHighlightKind.Write : vscode.DocumentHighlightKind.Read));
}

function references(doc, pos) {
    const s = symbolAt(doc, pos);
    if (!s) return [];
    const info = infos.get(doc.uri.toString());
    return info.symbols.filter(o => o === s || sameThing(o, s))
        .map(o => new vscode.Location(doc.uri, new vscode.Range(o.l - 1, o.c - 1, o.l - 1, o.c - 1 + o.n)));
}

const OUTLINE_KIND = {
    function: vscode.SymbolKind.Function, method: vscode.SymbolKind.Method, struct: vscode.SymbolKind.Struct,
    field: vscode.SymbolKind.Field, constant: vscode.SymbolKind.Constant, enum: vscode.SymbolKind.Enum,
    variant: vscode.SymbolKind.EnumMember, interface: vscode.SymbolKind.Interface,
};

function outline(doc) {
    const info = infos.get(doc.uri.toString());
    if (!info) return [];
    const out = [];
    let owner = null;
    for (const s of info.symbols) {
        if (!s.decl || !(s.k in OUTLINE_KIND)) continue;
        const r = new vscode.Range(s.l - 1, s.c - 1, s.l - 1, s.c - 1 + s.n);
        const d = new vscode.DocumentSymbol(s.name, s.sig || s.t || "", OUTLINE_KIND[s.k], r, r);
        if ((s.k === "method") && owner) owner.children.push(d);
        else out.push(d);
        if (s.k === "struct" || s.k === "enum" || s.k === "interface") owner = d;
        else if (s.k === "function" || s.k === "constant") owner = null;
    }
    // fields (where they are declared) go first under their struct, in order
    const fieldsOf = new Map();
    for (const s of info.symbols) {
        if (s.k !== "field" || !s.df || s.dl !== s.l || s.dc !== s.c) continue;
        const r = new vscode.Range(s.l - 1, s.c - 1, s.l - 1, s.c - 1 + s.n);
        const parent = out.find(o => o.kind === vscode.SymbolKind.Struct && o.range.start.line < r.start.line &&
            !out.some(p => p.kind === vscode.SymbolKind.Struct && p.range.start.line > o.range.start.line && p.range.start.line < r.start.line));
        const f = new vscode.DocumentSymbol(s.name, s.t || "", vscode.SymbolKind.Field, r, r);
        if (!parent) { out.push(f); continue; }
        if (!fieldsOf.has(parent)) fieldsOf.set(parent, []);
        fieldsOf.get(parent).push(f);
    }
    for (const [p, fs] of fieldsOf) p.children = fs.concat(p.children);
    return out;
}

// ---- semantic colors ----

const TOKEN_TYPES = ["namespace", "type", "struct", "enum", "interface", "enumMember", "parameter", "variable",
    "property", "function", "method"];
const TOKEN_MODS = ["declaration", "readonly", "defaultLibrary", "mutable"];
const legend = new vscode.SemanticTokensLegend(TOKEN_TYPES, TOKEN_MODS);

function tokenOf(s) {
    const mods = [];
    if (s.decl) mods.push("declaration");
    switch (s.k) {
        case "module": return ["namespace", mods];
        case "type": return ["type", mods.concat("defaultLibrary")];
        case "struct": return ["struct", mods];
        case "enum": return ["enum", mods];
        case "interface": return ["interface", mods];
        case "variant": return ["enumMember", mods];
        case "parameter": return ["parameter", mods];
        case "var": return ["variable", mods.concat("mutable")];
        case "variable": return ["variable", mods];
        case "self": return ["variable", mods.concat("defaultLibrary")];
        case "constant": return ["variable", mods.concat("readonly")];
        case "field": return ["property", mods];
        case "function": return ["function", mods];
        case "method": return ["method", s.doc === "built-in" ? mods.concat("defaultLibrary") : mods];
        case "builtin": return ["function", mods.concat("defaultLibrary")];
        default: return null;
    }
}

const semantic = {
    onDidChangeSemanticTokens: semanticChanged.event,
    provideDocumentSemanticTokens(doc) {
        const info = infos.get(doc.uri.toString());
        const b = new vscode.SemanticTokensBuilder(legend);
        if (!info) return b.build();
        const sorted = info.symbols.slice().sort((a, c) => a.l - c.l || a.c - c.c);
        for (const s of sorted) {
            const t = tokenOf(s);
            if (!t) continue;
            b.push(new vscode.Range(s.l - 1, s.c - 1, s.l - 1, s.c - 1 + s.n), t[0], t[1]);
        }
        return b.build();
    },
};

// ---- completion ----

const BUILTIN_MEMBERS = {
    txt: ["upper()", "lower()", "trim()", "contains(sub)", "starts_with(prefix)", "ends_with(suffix)", "replace(old, new)", "repeat(n)"],
    list: ["append(x)", "pop()", "insert(i, x)", "clear()", "reverse()", "sort(key=..., reverse=...)", "contains(x)",
        "map(fn(x) => ...)", "filter(fn(x) => ...)", "any(fn(x) => ...)", "all(fn(x) => ...)"],
    dict: ["get(key)", "keys()", "values()", "items()", "remove(key)", "clear()", "contains(key)"],
    channel: ["send(value)", "recv()", "close()"],
    task: ["wait()"],
};
const KEYWORDS = ["and", "as", "break", "const", "continue", "defer", "elif", "else", "enum", "except", "extern", "false", "fn",
    "for", "from", "if", "import", "in", "interface", "match", "none", "not", "or", "pass", "raise", "return", "spawn",
    "struct", "true", "try", "unsafe", "var", "while", "with", "yield"];
const BUILTINS = ["print", "input", "len", "abs", "min", "max", "sum", "enumerate", "zip", "range", "sorted", "ord", "chr",
    "assert", "txt", "int", "float", "bool"];
const ITEM_KIND = {
    function: vscode.CompletionItemKind.Function, method: vscode.CompletionItemKind.Method,
    field: vscode.CompletionItemKind.Field, struct: vscode.CompletionItemKind.Struct,
    enum: vscode.CompletionItemKind.Enum, variant: vscode.CompletionItemKind.EnumMember,
    constant: vscode.CompletionItemKind.Constant, variable: vscode.CompletionItemKind.Variable,
    var: vscode.CompletionItemKind.Variable, parameter: vscode.CompletionItemKind.Variable,
    module: vscode.CompletionItemKind.Module, interface: vscode.CompletionItemKind.Interface,
};

function item(label, kind, detail, doc, insert) {
    const it = new vscode.CompletionItem(label, kind);
    if (detail) it.detail = detail;
    if (doc) it.documentation = new vscode.MarkdownString(doc);
    if (insert) it.insertText = insert;
    return it;
}

// the type of the name written at this line (its nearest declaration above, else any use)
function typeOfName(info, name, line) {
    let best = null;
    for (const s of info.symbols) {
        if (s.name !== name || !s.t) continue;
        if (s.l - 1 <= line && (!best || s.l >= best.l)) best = s;
    }
    if (!best) best = info.symbols.find(s => s.name === name && s.t);
    return best ? best.t : null;
}

function membersOf(info, t) {
    if (!t) return [];
    t = t.replace(/\?$/, "");
    const out = [];
    const ty = info.types[t];
    if (ty && ty.fields) {
        for (const f of ty.fields) out.push(item(f.name, vscode.CompletionItemKind.Field, f.t, f.doc));
        for (const m of ty.methods) out.push(item(m.name, vscode.CompletionItemKind.Method, m.sig, m.doc, m.name + "($0)"));
    }
    if (ty && ty.variants) for (const v of ty.variants) out.push(item(v, vscode.CompletionItemKind.EnumMember, t));
    const kind = t === "txt" ? "txt" : t.startsWith("list[") ? "list" : t.startsWith("dict[") ? "dict" :
        t.startsWith("channel[") ? "channel" : t.startsWith("task[") ? "task" : null;
    if (kind) for (const m of BUILTIN_MEMBERS[kind]) {
        const name = m.slice(0, m.indexOf("("));
        out.push(item(name, vscode.CompletionItemKind.Method, m, BUILTIN_DOCS[name], new vscode.SnippetString(name + (m.endsWith("()") ? "()" : "($0)"))));
    }
    return out;
}

function complete(doc, pos) {
    const info = infos.get(doc.uri.toString());
    if (!info) return [];
    const before = doc.lineAt(pos.line).text.slice(0, pos.character);
    const dotted = /([A-Za-z_]\w*(?:\.[A-Za-z_]\w*)*)\.(\w*)$/.exec(before);
    if (dotted) {
        const parts = dotted[1].split(".");
        if (parts.length === 1 && info.modules[parts[0]]) {
            return info.modules[parts[0]].map(m => item(m.name, ITEM_KIND[m.k] || vscode.CompletionItemKind.Value, m.sig || m.t, m.doc,
                m.k === "function" ? new vscode.SnippetString(m.name + "($0)") : undefined));
        }
        if (parts.length === 1 && info.types[parts[0]] && info.types[parts[0]].variants) return membersOf(info, parts[0]);
        let t = typeOfName(info, parts[0], pos.line);
        for (let i = 1; i < parts.length && t; i++) {
            const ty = info.types[t.replace(/\?$/, "")];
            const f = ty && ty.fields ? ty.fields.find(x => x.name === parts[i]) : null;
            t = f ? f.t : null;
        }
        return membersOf(info, t);
    }
    const out = [];
    const seen = new Set();
    for (const s of info.symbols) {
        if (!s.decl || seen.has(s.name) || s.k === "field" || s.k === "method") continue;
        seen.add(s.name);
        out.push(item(s.name, ITEM_KIND[s.k] || vscode.CompletionItemKind.Variable, s.sig || s.t, s.doc));
    }
    for (const m of Object.keys(info.modules)) if (!seen.has(m)) out.push(item(m, vscode.CompletionItemKind.Module, "module"));
    for (const b of BUILTINS) out.push(item(b, vscode.CompletionItemKind.Function, "built-in", BUILTIN_DOCS[b]));
    for (const k of KEYWORDS) out.push(item(k, vscode.CompletionItemKind.Keyword));
    return out;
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

// Format Document: `messer fmt --stdin` (only spacing changes; nothing if the code has errors)
function formatDocument(doc) {
    if (!vscode.workspace.isTrusted) return [];
    return new Promise(resolve => {
        let out = "", child;
        try {
            child = cp.spawn(compiler(), ["fmt", "--stdin"], { cwd: path.dirname(doc.uri.fsPath) });
        } catch (e) {
            resolve([]);
            return;
        }
        child.on("error", () => resolve([]));
        child.stdout.on("data", d => out += d);
        child.on("close", code => {
            const text = doc.getText();
            if (code !== 0 || out === "" || out === text) { resolve([]); return; }
            const all = new vscode.Range(doc.positionAt(0), doc.positionAt(text.length));
            resolve([vscode.TextEdit.replace(all, out)]);
        });
        child.stdin.end(doc.getText());
    });
}

function activate(context) {
    diagnostics = vscode.languages.createDiagnosticCollection("messer");
    const sel = { language: "messer" };
    const live = () => vscode.workspace.getConfiguration("messer").get("checkOnSave");
    context.subscriptions.push(
        diagnostics,
        vscode.workspace.onDidChangeTextDocument(e => { if (live()) schedule(e.document, 400); }),
        vscode.workspace.onDidSaveTextDocument(d => { if (live()) schedule(d, 0); }),
        vscode.workspace.onDidOpenTextDocument(d => { if (live()) schedule(d, 0); }),
        vscode.workspace.onDidCloseTextDocument(d => { diagnostics.delete(d.uri); infos.delete(d.uri.toString()); }),
        vscode.languages.registerHoverProvider(sel, { provideHover: hover }),
        vscode.languages.registerDefinitionProvider(sel, { provideDefinition: definition }),
        vscode.languages.registerDocumentHighlightProvider(sel, { provideDocumentHighlights: highlights }),
        vscode.languages.registerReferenceProvider(sel, { provideReferences: references }),
        vscode.languages.registerDocumentSymbolProvider(sel, { provideDocumentSymbols: outline }),
        vscode.languages.registerDocumentSemanticTokensProvider(sel, semantic, legend),
        vscode.languages.registerCompletionItemProvider(sel, { provideCompletionItems: complete }, "."),
        vscode.languages.registerDocumentFormattingEditProvider(sel, { provideDocumentFormattingEdits: formatDocument }),
        vscode.commands.registerCommand("messer.run", () => runTask("run", f => ["run", f])),
        vscode.commands.registerCommand("messer.runNative", () => runTask("run --native", f => ["run", f, "--native"])),
        vscode.commands.registerCommand("messer.check", () => {
            const ed = vscode.window.activeTextEditor;
            if (ed) analyze(ed.document);
        }),
        vscode.commands.registerCommand("messer.explain", () => runTask("explain", f => ["explain", f]))
    );
    if (vscode.workspace.onDidGrantWorkspaceTrust)
        context.subscriptions.push(vscode.workspace.onDidGrantWorkspaceTrust(() => {
            for (const d of vscode.workspace.textDocuments) schedule(d, 0);
        }));
    if (!vscode.workspace.isTrusted && vscode.workspace.textDocuments.some(d => d.languageId === "messer")) askTrust();
    for (const d of vscode.workspace.textDocuments) if (live()) schedule(d, 0);
}

function deactivate() {}

module.exports = { activate, deactivate };
