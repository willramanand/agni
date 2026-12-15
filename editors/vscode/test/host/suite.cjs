// Runs inside the VS Code extension host (see run.mjs). Throws on failure.
const path = require("node:path");
const vscode = require("vscode");

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function run() {
    const scenario = process.env.CRUX_HOST_SCENARIO;
    const workspace = process.env.CRUX_HOST_WORKSPACE;
    const document = await vscode.workspace.openTextDocument(path.join(workspace, "main.agni"));
    await vscode.window.showTextDocument(document);
    if (document.languageId !== "crux") {
        throw new Error(`main.agni opened as '${document.languageId}', expected 'crux'`);
    }
    const extension = vscode.extensions.getExtension("crux.crux");
    if (!extension) throw new Error("extension crux.crux not installed in the host");
    const api = await extension.activate();
    if (!extension.isActive) throw new Error("extension did not activate");

    // Give a crashing server time to be restarted, if the client were going to.
    await sleep(scenario === "exits" ? 8000 : 1000);
    const notes = api.notifications;
    console.log(`[${scenario}] notifications: ${JSON.stringify(notes)}`);
    if (notes.length !== 1) {
        throw new Error(`expected exactly one warning, got ${notes.length}`);
    }
    const expected = scenario === "missing" ? /not found/ : /stopped|Could not start/;
    if (!expected.test(notes[0])) {
        throw new Error(`unexpected warning for ${scenario}: ${notes[0]}`);
    }
}

module.exports = { run };
