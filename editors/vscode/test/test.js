// Tests for the extension's providers, run by plain Node with a stand-in for
// the vscode module and the real compiler's language server (messer lsp):
//   node editors/vscode/test/test.js [path/to/messer]
const Module = require("module");
const fs = require("fs");
const os = require("os");
const path = require("path");
const cp = require("child_process");

const root = path.resolve(__dirname, "..", "..", "..");
const messer = path.resolve(process.argv[2] || path.join(root, "build", process.platform === "win32" ? "messer.exe" : "messer"));
process.env.MESSER_EXE = messer;
const vscode = require("./vscode-mock");
const load = Module._load;
Module._load = function (req, ...rest) { return req === "vscode" ? vscode : load.call(this, req, ...rest); };
const ext = require("../extension.js");
ext.activate({ subscriptions: [] });
const R = vscode.registered;

// a fresh workspace folder with the test files
const ws = fs.mkdtempSync(path.join(os.tmpdir(), "messer-vscode-"));
vscode.workspace.workspaceFolders = [{ uri: vscode.Uri.file(ws) }];
const files = {
    "shapes.msr": `# A point.
struct Point:
    x: int
    y: int

    fn moved(dx: int, dy: int) -> Point:
        return Point(x + dx, y + dy)

fn dist2(p: Point, q: Point) -> int:
    dx = p.x - q.x
    return dx * dx
`,
    "main.msr": `import shapes

fn main():
    p = shapes.Point(1, 2)
    q = p.moved(3, 4)
    total = shapes.dist2(p, q)
    var count: int = 0
    for i in 0..3:
        count += i
    print(total, count)
`,
    "types.msr": `import shapes
from shapes import Point as Pt
from shapes import dist2

enum Color:
    red
    blue

struct Box:
    at: shapes.Point
    tint: Color
    all: list[Pt]

fn make(c: Color?) -> Box:
    b: Box = Box(Pt(1, 2), Color.red, [])
    return b

fn main():
    print(make(none).at.x, dist2(Pt(0, 0), Pt(1, 1)))
`,
    "kw.msr": `struct P:
    x: int
    y: int = 2

fn f(a: int, b: int = 1) -> int:
    return a + b

fn main():
    p = P(x=1, y=3)
    print(f(a=2, b=3), p.x)
`,
};
for (const [n, t] of Object.entries(files)) fs.writeFileSync(path.join(ws, n), t);

let failed = 0, passed = 0;
function check(name, ok, detail) {
    if (ok) passed++;
    else { failed++; console.log(`FAIL ${name}${detail !== undefined ? ": " + JSON.stringify(detail) : ""}`); }
}

function open(name, text) {
    const file = path.join(ws, name);
    if (text !== undefined) fs.writeFileSync(file, text);
    const doc = new vscode.TextDocument(file, fs.readFileSync(file, "utf8"));
    vscode.workspace.textDocuments = vscode.workspace.textDocuments.filter(d => d.fileName !== doc.fileName).concat(doc);
    return ext._test.analyze(doc).then(() => doc);
}

// the position of the k-th (0-based) `word` in the document
function at(doc, word, k = 0) {
    const re = new RegExp("\\b" + word + "\\b", "g");
    let m, i = 0;
    while ((m = re.exec(doc.text))) if (i++ === k) return doc.positionAt(m.index);
    throw new Error(`no ${word} #${k}`);
}

function applyEdits(edit) {
    const byFile = new Map();
    for (const e of edit.edits) { if (!byFile.has(e.file)) byFile.set(e.file, []); byFile.get(e.file).push(e); }
    for (const [file, es] of byFile) {
        const doc = new vscode.TextDocument(file, fs.readFileSync(file, "utf8"));
        es.sort((a, b) => doc.offsetAt(b.range.start) - doc.offsetAt(a.range.start));
        let text = doc.text;
        for (const e of es) text = text.slice(0, doc.offsetAt(e.range.start)) + e.text + text.slice(doc.offsetAt(e.range.end));
        fs.writeFileSync(file, text);
    }
    return byFile;
}

function compiles(name) {
    const r = cp.spawnSync(messer, ["check", name], { cwd: ws, encoding: "utf8" });
    return r.status === 0 ? true : r.stdout + r.stderr;
}

const throws = async f => { try { await f(); return false; } catch (e) { return e.message; } };
const count = (edit, file) => edit.edits.filter(e => path.basename(e.file) === file).length;

async function main() {
    let main_ = await open("main.msr");
    await open("shapes.msr");
    await open("types.msr");

    // hover and definition still work
    const h = await R.hover.provideHover(main_, at(main_, "dist2"));
    check("hover dist2", h && h.args[0].value.includes("fn dist2(p: Point, q: Point) -> int"), h && h.args[0].value);

    // references across files
    const refs = await R.references.provideReferences(main_, at(main_, "dist2"));
    const where = refs.map(r => path.basename(r.uri.fsPath) + ":" + (r.range.start.line + 1)).sort();
    check("references dist2", JSON.stringify(where) === JSON.stringify(["main.msr:6", "shapes.msr:9", "types.msr:19", "types.msr:3"]), where);

    // rename a local: only its own file
    const loc = await R.rename.provideRenameEdits(main_, at(main_, "total"), "sum_")
    check("rename local", loc.edits.length === 2 && count(loc, "main.msr") === 2, loc.edits.length);

    // what can't be renamed
    check("rename built-in refused", await throws(() => R.rename.prepareRename(main_, at(main_, "print"))));
    check("rename to keyword refused", await throws(() => R.rename.provideRenameEdits(main_, at(main_, "total"), "while")));
    check("rename to non-name refused", await throws(() => R.rename.provideRenameEdits(main_, at(main_, "total"), "2x")));
    const prep = await R.rename.prepareRename(main_, at(main_, "Point"));
    check("prepareRename", prep.placeholder === "Point", prep);

    // rename a struct used in three files, also in types, imports and qualified names; Pt (an alias) stays
    const st = await R.rename.provideRenameEdits(main_, at(main_, "Point"), "Spot");
    check("rename struct: shapes.msr", count(st, "shapes.msr") === 5, count(st, "shapes.msr"));
    check("rename struct: main.msr", count(st, "main.msr") === 1, count(st, "main.msr"));
    check("rename struct: types.msr", count(st, "types.msr") === 2, st.edits.filter(e => e.file.endsWith("types.msr")).map(e => e.range.start.line + 1));
    applyEdits(st);
    for (const f of ["main.msr", "types.msr"]) check(`compiles after struct rename (${f})`, compiles(f) === true, compiles(f));

    // rename a function and a field used from other files
    main_ = await open("main.msr");
    await open("types.msr");
    await open("shapes.msr");
    const fnr = await R.rename.provideRenameEdits(main_, at(main_, "dist2"), "distance2");
    check("rename function", fnr.edits.length === 4, fnr.edits.map(e => path.basename(e.file) + ":" + (e.range.start.line + 1)));
    applyEdits(fnr);
    for (const f of ["main.msr", "types.msr"]) check(`compiles after function rename (${f})`, compiles(f) === true, compiles(f));
    const types = await open("types.msr");
    await open("shapes.msr");
    const fld = await R.rename.provideRenameEdits(types, at(types, "x"), "px");
    applyEdits(fld);
    for (const f of ["main.msr", "types.msr"]) check(`compiles after field rename (${f})`, compiles(f) === true, compiles(f));

    // keyword arguments follow their parameter and field
    let kw = await open("kw.msr");
    const pr = await R.rename.provideRenameEdits(kw, at(kw, "a"), "first");
    check("rename parameter with keyword use", pr.edits.length === 3, pr.edits.map(e => (e.range.start.line + 1) + ":" + (e.range.start.character + 1)));
    applyEdits(pr);
    kw = await open("kw.msr");
    const fr = await R.rename.provideRenameEdits(kw, at(kw, "y"), "height");
    check("rename field with keyword use", fr.edits.length === 2, fr.edits.length);
    applyEdits(fr);
    check("compiles after keyword renames", compiles("kw.msr") === true, compiles("kw.msr"));

    // signature help, from the text being typed
    main_ = await open("main.msr");
    // as in the editor: the last analysis is of the file as it was, then the call is typed
    const sigAt = async (src, line) => {
        const d = await open("sig.msr", src.split("\n").slice(0, line).join("\n") + "\n    pass\n");
        d.text = src;
        d.version++;
        const text = d.lineAt(line).text;
        return R.signature.provideSignatureHelp(d, new vscode.Position(line, text.length));
    };
    const base = "import shapes\nimport kw\n\nfn main():\n    p = shapes.Spot(1, 2)\n";
    let sh = await sigAt(base + "    print(shapes.distance2(p, ", 5);
    check("signature: module function", sh && sh.signatures[0].label === "fn distance2(p: Spot, q: Spot) -> int" && sh.activeParameter === 1, sh && [sh.signatures[0].label, sh.activeParameter]);
    sh = await sigAt(base + "    q = shapes.Spot(3, ", 5);
    check("signature: struct", sh && sh.signatures[0].label === "Spot(px: int, y: int)" && sh.activeParameter === 1, sh && [sh.signatures[0].label, sh.activeParameter]);
    sh = await sigAt(base + "    r = p.moved(", 5);
    check("signature: method", sh && sh.signatures[0].label.startsWith("fn Spot.moved(dx: int") && sh.activeParameter === 0, sh && sh.signatures[0].label);
    sh = await sigAt(base + "    print(kw.f(b=", 5);
    check("signature: keyword argument", sh && sh.activeParameter === 1, sh && [sh.signatures[0].label, sh.activeParameter]);
    sh = await sigAt(base + "    print(\"(\", len(", 5);
    check("signature: strings skipped, built-in", sh && sh.signatures[0].label.startsWith("len("), sh && sh.signatures[0].label);
    sh = await sigAt(base + "    print(1)", 5);
    check("signature: closed call", !sh, sh && sh.signatures[0].label);

    // inferred types as hints; written ones get none
    main_ = await open("main.msr");
    const hints = await R.inlay.provideInlayHints(main_, new vscode.Range(0, 0, 100, 0));
    const shown = hints.map(x => `${x.position.line + 1}${x.label}`).sort();
    check("inlay hints", JSON.stringify(shown) === JSON.stringify(["4: Spot", "5: Spot", "6: int", "8: int"]), shown);

    // quick fixes
    const fixes = async (src, title) => {
        const d = await open("fix.msr", src);
        const diags = vscode.diagnosticsSet.get(d.fileName) || [];
        const acts = await R.codeActions.provideCodeActions(d, null, { diagnostics: diags });
        const a = acts.find(x => x.title === title);
        if (!a) return { titles: acts.map(x => x.title), errors: diags.map(x => x.message) };
        applyEdits(a.edit);
        return fs.readFileSync(d.fileName, "utf8");
    };
    let r = await fixes("fn main():\n    print(True)\n", "Change to 'true'");
    check("fix True", r === "fn main():\n    print(true)\n", r);
    r = await fixes("fn main():\n    s: str = \"x\"\n    print(s)\n", "Change to 'txt'");
    check("fix str", r === "fn main():\n    s: txt = \"x\"\n    print(s)\n", r);
    r = await fixes("def main():\n    print(1)\n", "Change to 'fn'");
    check("fix def", r === "fn main():\n    print(1)\n", r);
    r = await fixes("fn main():\n    count = 3\n    print(cuont)\n", "Change to 'count'");
    check("fix misspelled name", r === "fn main():\n    count = 3\n    print(count)\n", r);
    r = await fixes("fn main():\n    print(math.sqrt(2.0))\n", "Add 'import math'");
    check("fix missing import", r === "import math\nfn main():\n    print(math.sqrt(2.0))\n", r);
    r = await fixes("fn main():\n    s = \" a \"\n    print(s.strip())\n", "Change to 'trim'");
    check("fix strip", r === "fn main():\n    s = \" a \"\n    print(s.trim())\n", r);
    r = await fixes("fn beep() -> None:\n    print(1)\n\nfn main():\n    beep()\n", "Remove the '->' part");
    check("fix -> None", r === "fn beep():\n    print(1)\n\nfn main():\n    beep()\n", r);
    r = await fixes("fn main():\n    x = 1\n    if x == 1:\n        x == 2\n    print(x)\n", "Change '==' to '='");
    check("fix == statement", r === "fn main():\n    x = 1\n    if x == 1:\n        x = 2\n    print(x)\n", r);
    r = await fixes("fn main():\n    name = \"a\"\n    print(f\"hi {name}\")\n", "Remove the 'f'");
    check("fix f-string", r === "fn main():\n    name = \"a\"\n    print(\"hi {name}\")\n", r);
    r = await fixes("enum E:\n    a\n    b\n\nfn main():\n    x = E.a()\n    print(x == E.b)\n", "Remove the ()");
    check("fix variant ()", r === "enum E:\n    a\n    b\n\nfn main():\n    x = E.a\n    print(x == E.b)\n", r);
    fs.unlinkSync(path.join(ws, "fix.msr"));
    fs.unlinkSync(path.join(ws, "sig.msr"));

    // problems, colors, outline, completion and formatting
    const bad = await open("bad.msr", "fn main():\n    total = 1\n    print(totl)\n");
    const probs = vscode.diagnosticsSet.get(bad.fileName) || [];
    check("diagnostics", probs.length === 1 && probs[0].range.start.line === 2 && /totl/.test(probs[0].message), probs.map(d => d.message));
    await open("bad.msr", "fn main():\n    total = 1\n    print(total)\n");
    check("diagnostics cleared", !(vscode.diagnosticsSet.get(bad.fileName) || []).length, vscode.diagnosticsSet.get(bad.fileName));
    main_ = await open("main.msr");
    const toks = await R.semantic.provideDocumentSemanticTokens(main_);
    check("semantic tokens", toks.data.length > 0 && toks.data.length % 5 === 0, toks.data.length);
    const shapes = await open("shapes.msr");
    const out = await R.outline.provideDocumentSymbols(shapes);
    check("outline", out.map(s => s.name).join(",") === "Spot,distance2" && out[0].children.some(c => c.name === "moved"), out.map(s => [s.name, s.children.map(c => c.name)]));
    const comp = async (src, line, col) => {
        const d = await open("comp.msr", src);
        return (await R.completion.provideCompletionItems(d, new vscode.Position(line, col))).map(i => i.label);
    };
    let labels = await comp("import shapes\n\nfn main():\n    count = 1\n    print(count)\n", 4, 4);
    check("completion: locals and keywords", labels.includes("count") && labels.includes("while") && labels.includes("print"), labels.slice(0, 10));
    labels = await comp("import shapes\n\nfn main():\n    shapes.\n", 3, 11);
    check("completion: module members", labels.includes("distance2") && labels.includes("Spot"), labels);
    const ugly = await open("comp.msr", "fn main():\n    x=1+2\n    print( x )\n");
    const fe = await R.format.provideDocumentFormattingEdits(ugly, { tabSize: 4 });
    check("formatting", fe.length === 1 && fe[0].newText === "fn main():\n    x = 1 + 2\n    print(x)\n", fe.map(e => e.newText));
    fs.unlinkSync(path.join(ws, "bad.msr"));
    fs.unlinkSync(path.join(ws, "comp.msr"));

    // the server comes back if it stops
    const before = ext._test.server();
    before.child.kill();
    await before.exited;
    await new Promise(r => setTimeout(r, 1500));
    const again = await R.hover.provideHover(main_, at(main_, "distance2"));
    check("server restarts", ext._test.server() && ext._test.server() !== before && again && /distance2/.test(again.args[0].value), again && again.args[0].value);

    // Ctrl+T
    const syms = await R.workspaceSymbols.provideWorkspaceSymbols("dist");
    check("workspace symbols", syms.length === 1 && syms[0].name === "distance2" && syms[0].location.range.start.character === 3, syms.map(s => s.name));
    const meth = await R.workspaceSymbols.provideWorkspaceSymbols("moved");
    check("workspace symbols: methods", meth.length === 1 && meth[0].containerName === "Spot", meth.map(s => [s.name, s.containerName]));

    await ext._test.stop();
    fs.rmSync(ws, { recursive: true, force: true });
    console.log(`${passed}/${passed + failed} editor checks passed`);
    process.exit(failed ? 1 : 0);
}
main().catch(e => { console.log("FAIL", e.stack || e); process.exit(1); });
