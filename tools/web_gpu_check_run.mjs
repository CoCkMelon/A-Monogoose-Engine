#!/usr/bin/env node
/* tools/web_gpu_check_run.mjs - drive tools/web_gpu_check_main.c under
 * node against a deliberately small navigator.gpu mock (W1 of the
 * WebGPU pivot, #241). The mock shape is SDLop's
 * tests/web/run_webgpu_mock_test.mjs (zlib, SodoMita/SDLop) trimmed to
 * the call set the probe makes; the runtime is SDLop's own web/sdlop.mjs
 * (+ web/webgpu.mjs) from the build directory - the exact host stack
 * the web bundles will ride.
 *
 *   node tools/web_gpu_check_run.mjs probe.wasm       (cwd = SDLop build dir)
 *
 * Asserts the probe's own exports: the adapter/device chain RESOLVED,
 * the probe drew 25 frames and submitted each, and nothing failed or
 * trapped. */
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";

let submits = 0, draws = 0;

class MockTexture {
    constructor(width = 320, height = 240) {
        this.width = width; this.height = height; this.format = "bgra8unorm";
        this.usage = 0x10; this.mipLevelCount = 1; this.sampleCount = 1;
        this.depthOrArrayLayers = 1; this.dimension = "2d";
    }
    createView() { return {}; }
    destroy() {}
    set label(v) { this._label = v; }
}
class MockTextureView { destroy() {} set label(v) { this._label = v; } }

const renderPass = {
    setPipeline() {},
    draw(...a) { draws += a[0]; },
    end() {},
    release() {},
    set label(v) { this._label = v; },
};
const commandEncoder = {
    beginRenderPass() { return renderPass; },
    finish() { return {}; },
    release() {},
    destroy() {},
    set label(v) { this._label = v; },
};
const queue = {
    submit() { submits += 1; },
    onSubmittedWorkDone() {},
    set label(v) { this._label = v; },
};
const device = {
    queue,
    features: [],
    limits: {},
    createShaderModule() { return {}; },
    createRenderPipeline() { return {}; },
    createCommandEncoder() { return commandEncoder; },
    createTexture() { return new MockTexture(); },
    createBuffer() { throw new Error("probe should not create buffers"); },
    destroy() {},
    set label(v) { this._label = v; },
    set onuncapturederror(v) { this._onuncapturederror = v; },
};
const adapter = {
    features: [],
    limits: {},
    async requestDevice() { return device; },
    set label(v) { this._label = v; },
};
const gpu = {
    async requestAdapter() { return adapter; },
    getPreferredCanvasFormat() { return "bgra8unorm"; },
    wgslLanguageFeatures: { has: () => false },
};
const context = {
    configure() {},
    unconfigure() {},
    getCurrentTexture() { return new MockTexture(); },
    present() {},
};
const canvas = {
    id: "canvas", width: 320, height: 240,
    getContext(kind) { return kind === "webgpu" ? context : null; },
    addEventListener() {}, removeEventListener() {},
    getBoundingClientRect() { return { left: 0, top: 0, width: 320, height: 240 }; },
    style: {},
};
const doc = {
    body: { appendChild() {} }, documentElement: { appendChild() {} },
    getElementById(id) { return id === "canvas" ? canvas : null; },
    querySelector(sel) { return sel === "#canvas" ? canvas : null; },
    createElement() { return canvas; },
    addEventListener() {}, removeEventListener() {},
    hidden: false,
    get visibilityState() { return "visible"; },
};
Object.defineProperty(globalThis, "document", { configurable: true, value: doc });
Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: { ...(globalThis.navigator || {}), gpu, userAgent: "ame-web-gpu-check" },
});

async function main() {
    const wasmPath = process.argv[2];
    if (!wasmPath) { console.error("usage: web_gpu_check_run.mjs probe.wasm"); return 2; }
    const bytes = await readFile(resolve(process.cwd(), wasmPath));
    // the runtime resolves web/sdlop.mjs against the CWD (the SDLop
    // build dir), exactly like SDLop's own node runners
    const runtime = await import(resolve(process.cwd(), "web/sdlop.mjs"));
    const app = await runtime.loadSDLop({ wasm: bytes, allowEval: true });
    const code = await app.start();
    if (app.error) { console.error(app.error); return 2; }

    const ex = app.instance.exports;
    const ready = ex.ame_gpu_ready();
    const failed = ex.ame_gpu_failed();
    const frames = ex.ame_gpu_frames();
    console.log(`probe: exit=${code} ready=${ready} failed=${failed} ` +
                `frames=${frames} submits=${submits} draws=${draws}`);
    if (code !== 0) { console.error("FAIL the probe did not exit cleanly"); return 1; }
    if (failed) { console.error("FAIL the probe reports a failed callback path"); return 1; }
    if (!ready) { console.error("FAIL the adapter/device/surface/pipeline chain did not resolve"); return 1; }
    if (frames < 25 || submits < 25 || draws < 25 * 3) {
        console.error(`FAIL frame accounting: frames=${frames} submits=${submits} draws=${draws}`);
        return 1;
    }
    console.log("PASS web_gpu_check: our link walks SDLop's WebGPU bridge end to end");
    /* (the bridge is SDLop main since PR #28 merged) */
    return 0;
}

main().then((code) => { process.exitCode = code; })
      .catch((e) => { console.error(e); process.exitCode = 2; });
