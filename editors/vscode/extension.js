// Messer for VS Code: errors on save (messer check), and run / check /
// explain commands. Plain JavaScript, no dependencies: copy this folder into
// the VS Code extensions folder and it works.
const vscode = require("vscode");
const cp = require("child_process");
const path = require("path");
const fs = require("fs");

let diagnostics;

function compiler() {
    const set = vscode.workspace.getConfiguration("messer").get("compilerPath");
    if (set) return set;
    // a Messer checkout open in the editor: its own build
    for (const f of vscode.workspace.workspaceFolders || []) {
        for (const name of ["messer.exe", "messer"]) {
            const p = path.join(f.uri.fsPath, "build", name);
            if (fs.existsSync(p)) return p;
        }
    }
    return "messer";
}

// "file:12:5: error: message" (Windows paths have a drive colon, hence the lazy match)
const LINE = /^(.*?):(\d+):(\d+): (error|warning|note): (.*)$/;

function parse(output, cwd) {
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
        if (m[4] === "note" && last) { // a note belongs to the error before it
            last.relatedInformation = (last.relatedInformation || []).concat(
                new vscode.DiagnosticRelatedInformation(new vscode.Location(uri, range), m[5]));
            continue;
        }
        const d = new vscode.Diagnostic(range, m[5],
            m[4] === "error" ? vscode.DiagnosticSeverity.Error : vscode.DiagnosticSeverity.Warning);
        d.source = "messer";
        if (!byFile.has(file)) byFile.set(file, []);
        byFile.get(file).push(d);
        last = d;
    }
    return byFile;
}

function check(doc) {
    if (doc.languageId !== "messer" || doc.uri.scheme !== "file") return;
    const file = doc.uri.fsPath;
    const cwd = path.dirname(file);
    cp.execFile(compiler(), ["check", file], { cwd, timeout: 30000 }, (err, stdout, stderr) => {
        if (err && err.code === "ENOENT") {
            vscode.window.showWarningMessage(
                "Messer: can't find the compiler. Set 'messer.compilerPath' to your messer.exe.", "Open Settings")
                .then(c => { if (c) vscode.commands.executeCommand("workbench.action.openSettings", "messer.compilerPath"); });
            return;
        }
        diagnostics.delete(doc.uri);
        for (const [f, list] of parse(stderr + "\n" + stdout, cwd)) diagnostics.set(vscode.Uri.file(f), list);
    });
}

function runTask(name, args) {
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
    context.subscriptions.push(diagnostics);
    const onSave = () => vscode.workspace.getConfiguration("messer").get("checkOnSave");
    context.subscriptions.push(
        vscode.workspace.onDidSaveTextDocument(d => { if (onSave()) check(d); }),
        vscode.workspace.onDidOpenTextDocument(d => { if (onSave()) check(d); }),
        vscode.workspace.onDidCloseTextDocument(d => diagnostics.delete(d.uri)),
        vscode.commands.registerCommand("messer.run", () => runTask("run", f => ["run", f])),
        vscode.commands.registerCommand("messer.runNative", () => runTask("run --native", f => ["run", f, "--native"])),
        vscode.commands.registerCommand("messer.check", () => {
            const ed = vscode.window.activeTextEditor;
            if (ed) ed.document.save().then(() => check(ed.document));
        }),
        vscode.commands.registerCommand("messer.explain", () => runTask("explain", f => ["explain", f]))
    );
    for (const d of vscode.workspace.textDocuments) if (onSave()) check(d);
}

function deactivate() {}

module.exports = { activate, deactivate };
