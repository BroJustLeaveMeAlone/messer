// Messer for VS Code. As you type (and on open/save) the file goes through
// `messer ide <file> --stdin`, which checks it and reports every name with
// its kind, type, definition and docs. From that come: errors and warnings,
// hover ("(variable) name: txt"), go to definition, highlighting of every
// use of a name, the outline, and semantic colors (functions, parameters,
// fields, types... each their own color); across the folder's files: find
// references, rename and workspace symbols; and signature help, type hints
// and quick fixes. Plain JavaScript, no dependencies (test/test.js tests it
// under Node).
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

// `messer ide <file>` (with the editor's text on stdin when text is given):
// resolves to { out, err } once it exits, or null if it couldn't start
function runIde(file, text) {
    return new Promise(resolve => {
        const cwd = path.dirname(file);
        let out = "", err = "", child;
        try {
            child = cp.spawn(compiler(), text === undefined ? ["ide", file] : ["ide", file, "--stdin"], { cwd });
        } catch (e) {
            resolve(null);
            return;
        }
        child.on("error", e => {
            if (e.code === "ENOENT" && !warnedMissing) {
                warnedMissing = true;
                vscode.window.showWarningMessage(
                    "Messer: can't find the compiler. Set 'messer.compilerPath' to the messer program (messer.exe on Windows).", "Open Settings")
                    .then(c => { if (c) vscode.commands.executeCommand("workbench.action.openSettings", "messer.compilerPath"); });
            }
            resolve(null);
        });
        child.stdout.on("data", d => out += d);
        child.stderr.on("data", d => err += d);
        child.on("close", () => resolve({ out, err }));
        child.stdin.on("error", () => {});
        child.stdin.end(text === undefined ? "" : text);
    });
}

// the report's names, one per place, with their definitions' paths made absolute
function parseReport(out, cwd) {
    let report;
    try { report = JSON.parse(out); } catch (e) { return null; }
    if (Array.isArray(report)) report = { symbols: report, types: {}, modules: {} };
    const seen = new Set();
    const symbols = (report.symbols || []).filter(s => { const k = s.l + ":" + s.c; if (seen.has(k)) return false; seen.add(k); return true; });
    for (const s of symbols) if (s.df) s.df = path.resolve(cwd, s.df);
    return { symbols, types: report.types || {}, modules: report.modules || {} };
}

function analyze(doc) {
    if (doc.languageId !== "messer" || doc.uri.scheme !== "file") return;
    if (!vscode.workspace.isTrusted) return; // Restricted Mode: no compiler runs until the folder is trusted
    const file = doc.uri.fsPath;
    const cwd = path.dirname(file);
    const version = doc.version;
    return runIde(file, doc.getText()).then(r => {
        if (!r || doc.version !== version) return; // edited meanwhile: a newer run follows
        diagnostics.delete(doc.uri);
        for (const [f, list] of parseDiagnostics(r.err, cwd)) diagnostics.set(vscode.Uri.file(f), list);
        const info = parseReport(r.out, cwd);
        if (!info) return; // keep the last good names while the file doesn't parse
        if (info.symbols.length === 0 && infos.has(doc.uri.toString())) return;
        infos.set(doc.uri.toString(), info);
        fileInfos.delete(samePath(file));
        semanticChanged.fire();
    });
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

// paths compared as the file system does (Windows ignores case)
const samePath = p => process.platform === "win32" ? path.resolve(p).toLowerCase() : path.resolve(p);
const sameThing = (a, b) => a.df && b.df && samePath(a.df) === samePath(b.df) && a.dl === b.dl && a.dc === b.dc;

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

// ---- the whole workspace: references, rename, symbols ----

const SKIP_DIRS = "{**/build/**,**/.messer/**,**/node_modules/**,**/.git/**,**/dist/**}";
const fileInfos = new Map();   // samePath(file) -> { mtime, info } for files not open in an editor

function workspaceFiles() {
    return Promise.resolve(vscode.workspace.findFiles("**/*.msr", SKIP_DIRS)).then(uris => uris.map(u => u.fsPath));
}

function inWorkspace(file) {
    const f = samePath(file);
    return (vscode.workspace.workspaceFolders || []).some(w => {
        const root = samePath(w.uri.fsPath);
        return f === root || f.startsWith(root + path.sep);
    });
}

function openDoc(file) {
    return vscode.workspace.textDocuments.find(d => d.uri.scheme === "file" && samePath(d.uri.fsPath) === samePath(file));
}

// the names in a file: an open editor's latest analysis, else `messer ide` on the file as saved
function infoOf(file) {
    const d = openDoc(file);
    if (d && infos.has(d.uri.toString())) return Promise.resolve(infos.get(d.uri.toString()));
    let mtime = 0;
    try { mtime = fs.statSync(file).mtimeMs; } catch (e) { return Promise.resolve(null); }
    const key = samePath(file);
    const kept = fileInfos.get(key);
    if (kept && kept.mtime === mtime) return Promise.resolve(kept.info);
    return runIde(file, d ? d.getText() : undefined).then(r => {
        const info = r ? parseReport(r.out, path.dirname(file)) : null;
        if (info) fileInfos.set(key, { mtime, info });
        return info;
    });
}

function textOf(file) {
    const d = openDoc(file);
    if (d) return d.getText();
    try { return fs.readFileSync(file, "utf8"); } catch (e) { return ""; }
}

// a few at a time, so a large folder doesn't start hundreds of compilers at once
function eachLimited(items, n, fn) {
    let i = 0;
    const next = () => i < items.length ? Promise.resolve(fn(items[i++])).then(next) : Promise.resolve();
    const runners = [];
    for (let k = 0; k < Math.min(n, items.length); k++) runners.push(next());
    return Promise.all(runners);
}

// a local variable is only seen in its own file; everything else may be used from other files
const isLocal = s => s.k === "variable" || s.k === "var" || s.k === "self";

// every place that names the same thing as s (seen in file `from`): [{ file, sym }]
function placesOf(s, from) {
    const here = [];
    const fromInfo = infos.get(vscode.Uri.file(from).toString());
    if (!s.df || isLocal(s)) {
        for (const o of (fromInfo ? fromInfo.symbols : [])) if (o === s || sameThing(o, s)) here.push({ file: from, sym: o });
        return Promise.resolve(here);
    }
    const word = new RegExp("\\b" + s.name + "\\b");
    return workspaceFiles().then(files => {
        const want = new Set([samePath(from), samePath(s.df)]);
        const todo = files.filter(f => want.has(samePath(f)) || word.test(textOf(f)));
        if (!todo.some(f => samePath(f) === samePath(from))) todo.push(from);
        const found = [];
        return eachLimited(todo, 4, f => infoOf(f).then(info => {
            if (!info) return;
            for (const o of info.symbols) if (sameThing(o, s)) found.push({ file: f, sym: o });
        })).then(() => found);
    });
}

const rangeOf = o => new vscode.Range(o.l - 1, o.c - 1, o.l - 1, o.c - 1 + o.n);

function references(doc, pos) {
    const s = symbolAt(doc, pos);
    if (!s) return [];
    return placesOf(s, doc.uri.fsPath).then(ps => ps.map(p => new vscode.Location(vscode.Uri.file(p.file), rangeOf(p.sym))));
}

const KEYWORD_SET = new Set();   // filled from KEYWORDS below

function renameable(s) {
    if (!s || !s.df) return "Only names defined in your own code can be renamed.";
    if (["builtin", "type", "module", "self"].includes(s.k)) return `Can't rename ${s.k === "builtin" ? "a built-in" : "this"}.`;
    if (!inWorkspace(s.df)) return `'${s.name}' is defined in ${path.basename(s.df)}, outside this folder (the standard library?): it can't be renamed from here.`;
    return null;
}

function prepareRename(doc, pos) {
    const s = symbolAt(doc, pos);
    const why = renameable(s);
    if (why) throw new Error(why);
    return { range: rangeOf(s), placeholder: s.name };
}

function rename(doc, pos, newName) {
    const s = symbolAt(doc, pos);
    const why = renameable(s);
    if (why) throw new Error(why);
    if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(newName)) throw new Error(`'${newName}' isn't a name: letters, digits and _, not starting with a digit.`);
    if (KEYWORD_SET.has(newName)) throw new Error(`'${newName}' is a keyword.`);
    return placesOf(s, doc.uri.fsPath).then(ps => {
        const edit = new vscode.WorkspaceEdit();
        const lines = new Map();
        for (const p of ps) {
            if (!lines.has(p.file)) lines.set(p.file, textOf(p.file).split(/\r?\n/));
            const text = lines.get(p.file)[p.sym.l - 1] || "";
            // only where the file still says the old name (an analysis can be a moment behind the text)
            if (text.substr(p.sym.c - 1, p.sym.n) !== s.name) continue;
            edit.replace(vscode.Uri.file(p.file), rangeOf(p.sym), newName);
        }
        return edit;
    });
}

// Ctrl+T: declarations in every .msr file of the workspace, read from the text (no compiler needed)
const DECL = /^(\s*)(fn|struct|enum|interface|const)\s+([A-Za-z_]\w*)/;
const DECL_KIND = { fn: vscode.SymbolKind.Function, struct: vscode.SymbolKind.Struct, enum: vscode.SymbolKind.Enum,
    interface: vscode.SymbolKind.Interface, const: vscode.SymbolKind.Constant };

function workspaceSymbols(query) {
    const q = (query || "").toLowerCase();
    return workspaceFiles().then(files => {
        const out = [];
        for (const f of files) {
            let owner = "";
            textOf(f).split(/\r?\n/).forEach((line, i) => {
                const m = DECL.exec(line);
                if (!m) return;
                const indented = m[1].length > 0;
                if (!indented) owner = m[2] === "struct" || m[2] === "interface" ? m[3] : "";
                if (m[2] === "fn" && indented && !owner) return; // a function inside a function
                if (q && !m[3].toLowerCase().includes(q)) return;
                const kind = m[2] === "fn" && indented ? vscode.SymbolKind.Method : DECL_KIND[m[2]];
                const at = line.indexOf(m[3], m[1].length + m[2].length);
                out.push(new vscode.SymbolInformation(m[3], kind, indented ? owner : path.basename(f),
                    new vscode.Location(vscode.Uri.file(f), new vscode.Range(i, at, i, at + m[3].length))));
            });
            if (out.length > 2000) break;
        }
        return out;
    });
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
for (const k of KEYWORDS) KEYWORD_SET.add(k);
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

// ---- signature help: the parameters of the call being typed ----

const BUILTIN_SIGS = {
    print: "print(values...)", input: "input(prompt: txt) -> txt", len: "len(x) -> int", abs: "abs(x)",
    min: "min(a, b)", max: "max(a, b)", sum: "sum(xs)", enumerate: "enumerate(xs)", zip: "zip(xs, ys)",
    range: "range(start, stop, step)", sorted: "sorted(xs, key, reverse)", ord: "ord(ch: txt) -> int",
    chr: "chr(n: int) -> txt", assert: "assert(cond: bool, msg: txt)",
};

// the parameters inside a signature's brackets, as [start, end] offsets into it
function paramSpans(sig) {
    const open = sig.indexOf("(");
    if (open < 0) return [];
    const spans = [];
    let depth = 0, start = open + 1;
    for (let i = open + 1; i < sig.length; i++) {
        const ch = sig[i];
        if (ch === "(" || ch === "[" || ch === "{") depth++;
        else if ((ch === ")" || ch === "]" || ch === "}") && depth > 0) depth--;
        else if ((ch === "," || ch === ")") && depth === 0) {
            let a = start, b = i;
            while (a < b && sig[a] === " ") a++;
            while (b > a && sig[b - 1] === " ") b--;
            if (b > a) spans.push([a, b]);
            start = i + 1;
            if (ch === ")") break;
        }
    }
    return spans;
}

// the innermost unclosed "(" before the cursor (strings and comments skipped):
// { at: its offset in text, commas: how many arguments came before, current: the argument's text so far }
function openCall(text) {
    const stack = [];
    let quote = null;
    for (let i = 0; i < text.length; i++) {
        const ch = text[i];
        if (quote) {
            if (ch === "\\") i++;
            else if (ch === quote) quote = null;
            else if (ch === "\n") quote = null;
            continue;
        }
        if (ch === '"' || ch === "'") quote = ch;
        else if (ch === "#") { const nl = text.indexOf("\n", i); if (nl < 0) break; i = nl; }
        else if (ch === "(" || ch === "[" || ch === "{") stack.push({ ch, at: i, commas: 0, last: i + 1 });
        else if (ch === ")" || ch === "]" || ch === "}") stack.pop();
        else if (ch === "," && stack.length) { stack[stack.length - 1].commas++; stack[stack.length - 1].last = i + 1; }
    }
    for (let k = stack.length - 1; k >= 0; k--) {
        if (stack[k].ch !== "(") continue;
        const top = stack[k];
        return { at: top.at, commas: top.commas, current: text.slice(top.last) };
    }
    return null;
}

function signatureOf(info, doc, namePos, name, qualifier) {
    const s = symbolAt(doc, namePos);
    if (s && s.name === name) {
        if (s.sig && s.sig.includes("(")) return { label: s.sig, doc: s.doc };
        if (s.k === "struct") return structSignature(info, s.t || s.name, s.doc);
        if (s.k === "builtin" && BUILTIN_SIGS[name]) return { label: BUILTIN_SIGS[name], doc: BUILTIN_DOCS[name] };
    }
    // the analysis is a moment behind the typing: look the name up instead
    if (qualifier && info.modules[qualifier]) {
        const m = info.modules[qualifier].find(x => x.name === name);
        if (m && m.sig) return { label: m.sig, doc: m.doc };
        if (m && m.k === "struct") return structSignature(info, name, m.doc);
    }
    if (info.types[name] && info.types[name].fields) return structSignature(info, name, "");
    const any = info.symbols.find(o => o.name === name && o.sig && o.sig.includes("("));
    if (any) return { label: any.sig, doc: any.doc };
    for (const t of Object.values(info.types)) {
        const m = (t.methods || []).find(x => x.name === name);
        if (m) return { label: m.sig, doc: m.doc };
    }
    if (!qualifier && BUILTIN_SIGS[name]) return { label: BUILTIN_SIGS[name], doc: BUILTIN_DOCS[name] };
    return null;
}

function structSignature(info, t, doc) {
    const ty = info.types[t];
    if (!ty || !ty.fields) return null;
    return { label: `${t}(${ty.fields.map(f => f.t ? `${f.name}: ${f.t}` : f.name).join(", ")})`, doc };
}

function signatureHelp(doc, pos) {
    const info = infos.get(doc.uri.toString());
    if (!info) return null;
    const first = Math.max(0, pos.line - 30);
    const base = doc.offsetAt(new vscode.Position(first, 0));
    const text = doc.getText(new vscode.Range(new vscode.Position(first, 0), pos));
    const call = openCall(text);
    if (!call) return null;
    const m = /(?:([A-Za-z_]\w*)\.)?([A-Za-z_]\w*)\s*$/.exec(text.slice(0, call.at));
    if (!m) return null;
    const name = m[2];
    const namePos = doc.positionAt(base + call.at - (text.slice(0, call.at).length - text.slice(0, call.at).trimEnd().length) - name.length);
    const sig = signatureOf(info, doc, namePos, name, m[1]);
    if (!sig) return null;
    const spans = paramSpans(sig.label);
    const si = new vscode.SignatureInformation(sig.label, sig.doc ? new vscode.MarkdownString(sig.doc) : undefined);
    si.parameters = spans.map(sp => new vscode.ParameterInformation(sp));
    let active = call.commas;
    const kw = /^\s*([A-Za-z_]\w*)\s*=(?!=)/.exec(call.current);
    if (kw) {
        const k = spans.findIndex(sp => sig.label.slice(sp[0], sp[1]).replace(/^var /, "").split(/[:= ]/)[0] === kw[1]);
        if (k >= 0) active = k;
    }
    const variadic = spans.length && sig.label.slice(spans[spans.length - 1][0], spans[spans.length - 1][1]).endsWith("...");
    if (active >= spans.length && variadic) active = spans.length - 1;
    const help = new vscode.SignatureHelp();
    help.signatures = [si];
    help.activeSignature = 0;
    help.activeParameter = active;
    return help;
}

// ---- inlay hints: the types Messer worked out for you ----

function inlayHints(doc, range) {
    if (!vscode.workspace.getConfiguration("messer").get("inlayHints.types", true)) return [];
    const info = infos.get(doc.uri.toString());
    if (!info || !vscode.InlayHint) return [];
    const out = [];
    for (const s of info.symbols) {
        if (!s.decl || !(s.k === "variable" || s.k === "var") || !s.t) continue;
        if (s.l - 1 < range.start.line || s.l - 1 > range.end.line) continue;
        const line = doc.lineAt(s.l - 1).text;
        if (line.substr(s.c - 1, s.n) !== s.name) continue;   // the text moved since the analysis
        const after = line.slice(s.c - 1 + s.n);
        if (/^\s*:/.test(after)) continue;                     // its type is written already
        if (!/^\s*(=|,|\bin\b|\))/.test(after) && !/^\s*$/.test(after)) continue;
        const h = new vscode.InlayHint(new vscode.Position(s.l - 1, s.c - 1 + s.n), ": " + s.t, vscode.InlayHintKind.Type);
        out.push(h);
    }
    return out;
}

// ---- quick fixes for errors that say what to write instead ----

function editDistance(a, b) {
    const d = [];
    for (let i = 0; i <= a.length; i++) d.push([i]);
    for (let j = 1; j <= b.length; j++) d[0][j] = j;
    for (let i = 1; i <= a.length; i++)
        for (let j = 1; j <= b.length; j++) {
            d[i][j] = Math.min(d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + (a[i - 1] === b[j - 1] ? 0 : 1));
            if (i > 1 && j > 1 && a[i - 1] === b[j - 2] && a[i - 2] === b[j - 1]) d[i][j] = Math.min(d[i][j], d[i - 2][j - 2] + 1); // two letters swapped
        }
    return d[a.length][b.length];
}

function fix(title, doc, diag, edits, preferred) {
    const a = new vscode.CodeAction(title, vscode.CodeActionKind.QuickFix);
    a.diagnostics = [diag];
    a.edit = new vscode.WorkspaceEdit();
    for (const [range, text] of edits) a.edit.replace(doc.uri, range, text);
    if (preferred) a.isPreferred = true;
    return a;
}

function wordAt(doc, pos) {
    return doc.getWordRangeAtPosition(pos, /[A-Za-z_][A-Za-z0-9_]*/);
}

const SWAPS = [
    [/true and false in lowercase/, { True: "true", False: "false", None: "none" }],
    [/text type is 'txt'/, { str: "txt", string: "txt" }],
    [/has struct, not class/, { class: "struct" }],
    [/functions start with fn/, { def: "fn" }],
];

function fixesFor(doc, d) {
    // the error and its notes (Messer's hints often come as a note)
    const msg = [d.message].concat((d.relatedInformation || []).map(r => r.message)).join("\n");
    const pos = d.range.start;
    const line = doc.lineAt(pos.line).text;
    const out = [];
    const w = wordAt(doc, pos);
    const word = w ? doc.getText(w) : "";
    for (const [re, map] of SWAPS)
        if (re.test(msg) && w && map[word]) out.push(fix(`Change to '${map[word]}'`, doc, d, [[w, map[word]]], true));
    let m;
    if ((m = /Messer calls it (\w+)\(\)/.exec(msg)) && w) out.push(fix(`Change to '${m[1]}'`, doc, d, [[w, m[1]]], true));
    if (/every Messer string is an f-string already/.test(msg)) {
        const i = line.slice(0, pos.character + 2).search(/[fF](?=["'])/);
        if (i >= 0) out.push(fix("Remove the 'f'", doc, d, [[new vscode.Range(pos.line, i, pos.line, i + 1), ""]], true));
    }
    if (/did you mean '=' to assign/.test(msg)) {
        const i = line.indexOf("==", Math.max(0, pos.character - 1));
        if (i >= 0) out.push(fix("Change '==' to '='", doc, d, [[new vscode.Range(pos.line, i, pos.line, i + 2), "="]], true));
    }
    if ((m = /carries no data; write (?:\w+\.)?(\w+) without \(\)/.exec(msg)) || (m = /carries no data; write just (\w+)/.exec(msg))) {
        const i = line.indexOf(m[1] + "()", Math.max(0, pos.character - 1));
        if (i >= 0) out.push(fix("Remove the ()", doc, d, [[new vscode.Range(pos.line, i + m[1].length, pos.line, i + m[1].length + 2), ""]], true));
    }
    if (/returns nothing has no '->'/.test(msg)) {
        const r = /\s*->\s*[^:#]*?(?=\s*:\s*(#.*)?$)/.exec(line);
        if (r) out.push(fix("Remove the '->' part", doc, d, [[new vscode.Range(pos.line, r.index, pos.line, r.index + r[0].length), ""]], true));
    }
    if ((m = /unknown module '(\w+)'/.exec(msg))) {
        const lines = doc.getText().split(/\r?\n/);
        let at = 0;
        for (let i = 0; i < lines.length; i++) if (/^(import|from)\s/.test(lines[i])) at = i + 1;
        out.push(fix(`Add 'import ${m[1]}'`, doc, d, [[new vscode.Range(at, 0, at, 0), `import ${m[1]}\n`]], true));
    }
    if ((m = /undefined name '(\w+)'/.exec(msg)) && w && line.slice(w.end.character).startsWith(".")) {
        // a module used without importing it
        const lines = doc.getText().split(/\r?\n/);
        let at = 0;
        for (let i = 0; i < lines.length; i++) if (/^(import|from)\s/.test(lines[i])) at = i + 1;
        out.push(fix(`Add 'import ${m[1]}'`, doc, d, [[new vscode.Range(at, 0, at, 0), `import ${m[1]}\n`]], false));
    }
    if ((m = /undefined name '(\w+)'/.exec(msg)) && w) {
        const info = infos.get(doc.uri.toString());
        // the names around: the last analysis (a file with errors has none) and the file's own words
        const names = new Set(BUILTINS);
        for (const x of doc.getText().match(/[A-Za-z_]\w*/g) || []) if (!KEYWORD_SET.has(x)) names.add(x);
        if (info) {
            for (const s of info.symbols) if (s.decl || s.k === "function" || s.k === "struct" || s.k === "constant") names.add(s.name);
            for (const k of Object.keys(info.modules)) names.add(k);
        }
        const near = [...names].filter(n => n !== m[1])
            .map(n => [n, editDistance(n.toLowerCase(), m[1].toLowerCase())])
            .filter(([n, dist]) => dist <= Math.max(1, Math.min(2, Math.floor(m[1].length / 3))))
            .sort((a, b) => a[1] - b[1]).slice(0, 3);
        near.forEach(([n], i) => out.push(fix(`Change to '${n}'`, doc, d, [[w, n]], i === 0)));
    }
    return out;
}

function codeActions(doc, range, context) {
    const out = [];
    for (const d of context.diagnostics) if (d.source === "messer") out.push(...fixesFor(doc, d));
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
            const ed = vscode.window.activeTextEditor;
            if (ed) analyze(ed.document);
        }),
        vscode.commands.registerCommand("messer.explain", () => runTask("explain", f => ["explain", f]))
    );
    if (vscode.languages.registerInlayHintsProvider)
        context.subscriptions.push(vscode.languages.registerInlayHintsProvider(sel,
            { provideInlayHints: inlayHints, onDidChangeInlayHints: semanticChanged.event }));
    if (vscode.workspace.onDidGrantWorkspaceTrust)
        context.subscriptions.push(vscode.workspace.onDidGrantWorkspaceTrust(() => {
            for (const d of vscode.workspace.textDocuments) schedule(d, 0);
        }));
    if (!vscode.workspace.isTrusted && vscode.workspace.textDocuments.some(d => d.languageId === "messer")) askTrust();
    for (const d of vscode.workspace.textDocuments) if (live()) schedule(d, 0);
}

function deactivate() {}

module.exports = { activate, deactivate, _test: { analyze } };
