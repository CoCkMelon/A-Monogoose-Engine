// tools/wasi_run.mjs — run a wasm32-wasi COMMAND module under node's
// WASI (the S6 replacement for the emcc single-file test harnesses:
// zig cc -target wasm32-wasi <test TUs> -o t.wasm; node tools/wasi_run.mjs t.wasm).
// Exit code = the module's; stdout/stderr pass through.
import { readFileSync, mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { WASI } from "node:wasi";
import process from "node:process";

const path = process.argv[2];
if (!path) {
    console.error("usage: node tools/wasi_run.mjs <module.wasm>");
    process.exit(2);
}
/* PREOPEN "/" ON A SCRATCH DIR: the tests write and read their fixture
 * files by relative name (the emcc harness had a runtime fs; plain
 * wasi has none without a preopen). Each run gets its own scratch. */
const root = mkdtempSync(join(tmpdir(), "ame-wasi-"));
const wasi = new WASI({ version: "preview1", args: ["test"],
                        preopens: { "/": root }, returnOnExit: true });
const { instance } = await WebAssembly.instantiate(readFileSync(path),
    wasi.getImportObject());
process.exit(wasi.start(instance));
