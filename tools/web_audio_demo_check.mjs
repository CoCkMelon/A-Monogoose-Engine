// tools/web_audio_demo_check.mjs — P3's automated acceptance check (#266):
// the demo module produces a TONE. Instantiates the wasi reactor, calls
// ame_web_demo_init(), drains chunks and asserts the PCM carries energy
// (and bounded amplitude) - "the page plays a tone", proven headlessly.
//
//   node tools/web_audio_demo_check.mjs /tmp/web_audio_demo.wasm
import { readFileSync } from "node:fs";
import { WASI } from "node:wasi";
import process from "node:process";

const path = process.argv[2];
const bytes = readFileSync(path);
const module = await WebAssembly.compile(bytes);
const exports = WebAssembly.Module.exports(module).map((e) => e.name);
let failed = false;
for (const need of ["ame_web_demo_init", "ame_web_demo_pump",
                    "ame_web_audio_drain", "ame_web_audio_channels",
                    "malloc", "memory"]) {
    if (!exports.includes(need)) {
        console.error(`FAIL wasm export missing: ${need}`);
        failed = true;
    }
}
if (failed) { console.error(`   exports: ${exports.join(", ")}`); process.exit(1); }
console.log(`ok  demo exports present (${exports.length} total)`);

// SHIM COVERAGE: the page instantiates this module against
// web/wasi_shim.mjs, not node's WASI. WebAssembly validates every import
// up front, so one uncovered import and the page cannot even start -
// assert the module's imports are a subset of what the shim provides.
const { wasiImport } = await import(new URL("../web/wasi_shim.mjs", import.meta.url));
const uncovered = WebAssembly.Module.imports(module).filter((i) =>
    i.module !== "wasi_snapshot_preview1" || !(i.name in wasiImport));
if (uncovered.length) {
    for (const i of uncovered)
        console.error(`FAIL shim does not provide ${i.module}.${i.name}`);
    process.exit(1);
}
console.log(`ok  wasi_shim covers all ${WebAssembly.Module.imports(module).length} imports`);

const wasi = new WASI({ version: "preview1", args: [], env: {} });
const instance = await WebAssembly.instantiate(module, {
    wasi_snapshot_preview1: wasi.wasiImport,
});
// reactor module: initialize instead of start (no main, no exit)
if (exports.includes("_initialize")) wasi.initialize(instance);
else wasi.start(instance);
const ex = instance.exports;

if (ex.ame_web_demo_init() !== 0) {
    console.error("FAIL ame_web_demo_init()");
    process.exit(1);
}
console.log("ok  demo init (mixer up, looping tone armed)");

const channels = ex.ame_web_audio_channels();
const frames = 4800; // 100 ms at 48 kHz
const ptr = ex.malloc(frames * channels * 4);
const view = new Float32Array(ex.memory.buffer, ptr, frames * channels);
let energy = 0, peak = 0, silence = 0;
for (let chunk = 0; chunk < 4; chunk++) {
    // the push model: the host feeds the mixer into the sink, then drains
    // (in a real app the feed is app_runtime's frame body)
    ex.ame_web_demo_pump(frames);
    const got = ex.ame_web_audio_drain(ptr, frames);
    if (got !== frames) { console.error(`FAIL drain returned ${got}/${frames}`); process.exit(1); }
    for (let i = 0; i < frames * channels; i++) {
        const v = view[i];
        energy += v * v;
        if (Math.abs(v) > peak) peak = Math.abs(v);
        if (v === 0) silence++;
    }
}
const rms = Math.sqrt(energy / (frames * channels * 4));
if (!(rms > 0.01)) { console.error(`FAIL no tone: rms=${rms}`); process.exit(1); }
if (!(peak <= 0.95)) { console.error(`FAIL amplitude escaped the limiter: ${peak}`); process.exit(1); }
if (silence > frames * channels) {
    console.error(`FAIL too much silence in the drain: ${silence} zeros`);
    process.exit(1);
}
console.log(`ok  tone: rms=${rms.toFixed(4)} peak=${peak.toFixed(3)} ` +
            `(${frames * channels * 4} samples, ${silence} zeros)`);
console.log("PASS web_audio_demo");
