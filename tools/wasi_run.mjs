// tools/wasi_run.mjs — run a wasm32-wasi COMMAND module under node's
// WASI (the S6 replacement for the emcc single-file test harnesses:
// zig cc -target wasm32-wasi <test TUs> -o t.wasm; node tools/wasi_run.mjs t.wasm).
// Exit code = the module's; stdout/stderr pass through.
import { readFileSync } from "node:fs";
import { WASI } from "node:wasi";
import process from "node:process";

const path = process.argv[2];
if (!path) {
    console.error("usage: node tools/wasi_run.mjs <module.wasm>");
    process.exit(2);
}
const wasi = new WASI({ version: "preview1", args: ["test"], returnOnExit: true });
const { instance } = await WebAssembly.instantiate(readFileSync(path),
    wasi.getImportObject());
process.exit(wasi.start(instance));
