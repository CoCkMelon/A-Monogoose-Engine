// tools/web_audio_check_run.mjs — run the P2 wasm under node's WASI and
// verify the host contract's exports exist (#266). Plain node:
//   node tools/web_audio_check_run.mjs /tmp/web_audio_check.wasm
import { readFileSync } from "node:fs";
import { WASI } from "node:wasi";
import process from "node:process";

const path = process.argv[2];
if (!path) {
    console.error("usage: node tools/web_audio_check_run.mjs <check.wasm>");
    process.exit(2);
}

const bytes = readFileSync(path);
const module = await WebAssembly.compile(bytes);

// the glue's contract: these three must be exported (ame_audio.mjs needs
// them; the C check calls the first two, so this also asserts the link
// flags survive)
const exports = WebAssembly.Module.exports(module).map((e) => e.name);
for (const need of ["ame_web_audio_drain", "ame_web_audio_channels",
                    "malloc", "memory"])
    if (!exports.includes(need)) {
        console.error(`FAIL wasm export missing: ${need}`);
        console.error(`   exports: ${exports.join(", ")}`);
        process.exit(1);
    }
console.log(`ok  wasm exports present (${exports.length} total)`);

const wasi = new WASI({ version: "preview1", args: [], env: {} });
const instance = await WebAssembly.instantiate(module, {
    wasi_snapshot_preview1: wasi.wasiImport,
});
let code = 0;
try {
    code = wasi.start(instance);
} catch (e) {
    if (e && typeof e.code === "number") code = e.code;
    else throw e;
}
process.exit(code);
