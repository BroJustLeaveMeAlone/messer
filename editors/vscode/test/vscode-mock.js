// Just enough of the `vscode` module to run extension.js under plain Node:
// the providers it registers are kept in `registered` for test.js to call.
const fs = require("fs");
const path = require("path");

class Position {
    constructor(line, character) { this.line = line; this.character = character; }
}
class Range {
    constructor(a, b, c, d) {
        if (a instanceof Position) { this.start = a; this.end = b; }
        else { this.start = new Position(a, b); this.end = new Position(c, d); }
    }
}
class Uri {
    constructor(p) { this.fsPath = path.resolve(p); this.scheme = "file"; }
    static file(p) { return new Uri(p); }
    toString() { return "file://" + this.fsPath.replace(/\\/g, "/"); }
}
class Location { constructor(uri, r) { this.uri = uri; this.range = r instanceof Position ? new Range(r, r) : r; } }
class MarkdownString {
    constructor(v) { this.value = v || ""; }
    appendCodeblock(code) { this.value += "```\n" + code + "\n```\n"; return this; }
    appendMarkdown(t) { this.value += t; return this; }
}
class EventEmitter { constructor() { this.event = () => ({ dispose() {} }); } fire() {} }
class WorkspaceEdit {
    constructor() { this.edits = []; }
    replace(uri, range, text) { this.edits.push({ file: uri.fsPath, range, text }); }
}
const plain = name => class { constructor(...a) { this.args = a; this.kindName = name; } };

class TextDocument {
    constructor(file, text) {
        this.uri = Uri.file(file);
        this.fileName = this.uri.fsPath;
        this.languageId = "messer";
        this.version = 1;
        this.text = text;
    }
    lines() { return this.text.split("\n"); }
    getText(r) {
        if (!r) return this.text;
        return this.text.slice(this.offsetAt(r.start), this.offsetAt(r.end));
    }
    lineAt(i) { return { text: this.lines()[i].replace(/\r$/, "") }; }
    offsetAt(p) {
        const ls = this.lines();
        let o = 0;
        for (let i = 0; i < p.line && i < ls.length; i++) o += ls[i].length + 1;
        return o + p.character;
    }
    positionAt(o) {
        const ls = this.lines();
        let line = 0;
        while (line < ls.length - 1 && o > ls[line].length) { o -= ls[line].length + 1; line++; }
        return new Position(line, o);
    }
    getWordRangeAtPosition(p, re) {
        const text = this.lineAt(p.line).text;
        const g = new RegExp(re ? re.source : "\\w+", "g");
        let m;
        while ((m = g.exec(text))) if (m.index <= p.character && p.character <= m.index + m[0].length)
            return new Range(p.line, m.index, p.line, m.index + m[0].length);
        return undefined;
    }
    save() { fs.writeFileSync(this.fileName, this.text); return Promise.resolve(true); }
}

const registered = {};
const reg = name => (sel, provider, ...rest) => { registered[name] = Object.assign({}, provider, { options: rest }); return { dispose() {} }; };
const diagnosticsSet = new Map();
const settings = { compilerPath: process.env.MESSER_EXE || "", checkOnSave: false, "inlayHints.types": true };

const vscode = {
    Position, Range, Uri, Location, MarkdownString, EventEmitter, WorkspaceEdit, TextDocument,
    Hover: plain("Hover"), DocumentHighlight: plain("DocumentHighlight"), DocumentSymbol: class {
        constructor(name, detail, kind, range) { this.name = name; this.detail = detail; this.kind = kind; this.range = range; this.children = []; }
    },
    SymbolInformation: class { constructor(name, kind, container, location) { Object.assign(this, { name, kind, containerName: container, location }); } },
    Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
    DiagnosticRelatedInformation: class { constructor(location, message) { this.location = location; this.message = message; } },
    DiagnosticSeverity: { Error: 0, Warning: 1 },
    DocumentHighlightKind: { Read: 1, Write: 2 },
    SymbolKind: new Proxy({}, { get: (_, k) => k }),
    CompletionItemKind: new Proxy({}, { get: (_, k) => k }),
    CompletionItem: class { constructor(label, kind) { this.label = label; this.kind = kind; } },
    SnippetString: class { constructor(v) { this.value = v; } },
    SemanticTokensLegend: plain("Legend"),
    SemanticTokensBuilder: class { push() {} build() { return {}; } },
    SemanticTokens: class { constructor(data) { this.data = data; } },
    TextEdit: { replace: (range, newText) => ({ range, newText }) },
    SignatureHelp: class { constructor() { this.signatures = []; } },
    SignatureInformation: class { constructor(label, doc) { this.label = label; this.documentation = doc; this.parameters = []; } },
    ParameterInformation: class { constructor(label) { this.label = label; } },
    InlayHint: class { constructor(position, label, kind) { Object.assign(this, { position, label, kind }); } },
    InlayHintKind: { Type: 1, Parameter: 2 },
    CodeAction: class { constructor(title, kind) { this.title = title; this.kind = kind; } },
    CodeActionKind: { QuickFix: "quickfix" },
    TaskScope: { Workspace: 1 }, TaskRevealKind: { Always: 1 },
    workspace: {
        isTrusted: true,
        workspaceFolders: [],
        textDocuments: [],
        getConfiguration: () => ({ get: (k, d) => (k in settings ? settings[k] : d) }),
        findFiles: () => {
            const out = [];
            const walk = dir => {
                for (const e of fs.readdirSync(dir, { withFileTypes: true })) {
                    const p = path.join(dir, e.name);
                    if (e.isDirectory()) { if (!["build", ".messer", "node_modules", ".git"].includes(e.name)) walk(p); }
                    else if (p.endsWith(".msr")) out.push(Uri.file(p));
                }
            };
            for (const w of vscode.workspace.workspaceFolders) walk(w.uri.fsPath);
            return Promise.resolve(out);
        },
        onDidChangeTextDocument: () => ({ dispose() {} }), onDidSaveTextDocument: () => ({ dispose() {} }),
        onDidOpenTextDocument: () => ({ dispose() {} }), onDidCloseTextDocument: () => ({ dispose() {} }),
        onDidGrantWorkspaceTrust: () => ({ dispose() {} }),
    },
    languages: {
        createDiagnosticCollection: () => ({
            set: (uri, list) => diagnosticsSet.set(uri.fsPath, list), delete: uri => diagnosticsSet.delete(uri.fsPath),
            get: uri => diagnosticsSet.get(uri.fsPath), dispose() {},
        }),
        registerHoverProvider: reg("hover"), registerDefinitionProvider: reg("definition"),
        registerDocumentHighlightProvider: reg("highlight"), registerReferenceProvider: reg("references"),
        registerDocumentSymbolProvider: reg("outline"), registerDocumentSemanticTokensProvider: reg("semantic"),
        registerCompletionItemProvider: reg("completion"), registerDocumentFormattingEditProvider: reg("format"),
        registerRenameProvider: reg("rename"), registerWorkspaceSymbolProvider: sel => reg("workspaceSymbols")(null, sel),
        registerSignatureHelpProvider: reg("signature"), registerCodeActionsProvider: reg("codeActions"),
        registerInlayHintsProvider: reg("inlay"),
    },
    window: { showWarningMessage: () => Promise.resolve(), showInformationMessage: () => Promise.resolve() },
    commands: { registerCommand: () => ({ dispose() {} }), executeCommand: () => {} },
    tasks: { executeTask: () => {} },
    registered, diagnosticsSet, settings,
};
module.exports = vscode;
