#!/usr/bin/env node
/* tools/web_rhi_wgpu_check_run.mjs - drive the W3b.1 rhi_wgpu probe
 * under node with a small navigator.gpu mock (the web_gpu_check
 * mock's shape, extended to the resource layer). SDLop's REAL
 * web/sdlop.mjs + web/webgpu.mjs do the host work; only the browser
 * API is faked. The probe prints its own report and its exit code is
 * the verdict - the runner asserts it and echoes the report.
 *
 *   node tools/web_rhi_wgpu_check_run.mjs probe.wasm   (cwd = SDLop build) */
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";

let submits = 0, writes = 0, textures = 0;

class MockBuffer {
    constructor(desc) {
        this.size = Number(desc.size);
        this.usage = desc.usage >>> 0;
        this.label = desc.label ?? "";
    }
    destroy() {}
    mapAsync() { return Promise.resolve(); }
    getMappedRange() { return new ArrayBuffer(this.size); }
    unmap() {}
}

class MockTexture {
    constructor(desc) {
        this.width = desc.size.width;
        this.height = desc.size.height;
        this.format = desc.format;
        this.usage = desc.usage >>> 0;
        textures += 1;
    }
    createView() { return new MockTextureView(); }
    destroy() {}
    set label(v) { this._label = v; }
}
class MockTextureView { destroy() {} set label(v) { this._label = v; } }
class MockSampler { destroy() {} set label(v) { this._label = v; } }

const encoder = {
    copyBufferToBuffer() {},
    beginRenderPass() { return { setPipeline() {}, draw() {}, end() {} }; },
    finish() { return {}; },
    release() {},
    set label(v) { this._label = v; },
};
const queue = {
    submit() { submits += 1; },
    writeBuffer() { writes += 1; },
    writeTexture() { writes += 1; },
    onSubmittedWorkDone() { return Promise.resolve(); },
    set label(v) { this._label = v; },
};
const device = {
    queue,
    features: [],
    limits: {},
    createBuffer(desc) { return new MockBuffer(desc); },
    createTexture(desc) { return new MockTexture(desc); },
    createSampler() { return new MockSampler(); },
    createCommandEncoder() { return encoder; },
    createShaderModule() { return {}; },
    createRenderPipeline() { return {}; },
    destroy() {},
    set label(v) { this._label = v; },
    set onuncapturederror(v) { this._onuncapturederror = v; },
};
const adapter = {
    features: [],
    limits: { maxTextureDimension2D: 8192 },
    async requestDevice() { return device; },
};
const gpu = {
    async requestAdapter() { return adapter; },
    getPreferredCanvasFormat() { return "bgra8unorm"; },
    wgslLanguageFeatures: { has: () => false },
};
/* the limits the C side reads through wgpuDeviceGetLimits */
device.limits = { maxTextureDimension2D: 8192, defaultLimits: { maxTextureDimension2D: 8192 } };

const context = {
    configure() {},
    unconfigure() {},
    getCurrentTexture() { return new MockTexture({ size: { width: 64, height: 64 }, format: "bgra8unorm", usage: 16 }); },
    present() {},
};
const canvas = {
    id: "canvas", width: 64, height: 64,
    getContext(kind) { return kind === "webgpu" ? context : null; },
    addEventListener() {}, removeEventListener() {},
    getBoundingClientRect() { return { left: 0, top: 0, width: 64, height: 64 }; },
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
    value: { ...(globalThis.navigator || {}), gpu, userAgent: "ame-rhi-wgpu-check" },
});

async function main() {
    const wasmPath = process.argv[2];
    if (!wasmPath) { console.error("usage: web_rhi_wgpu_check_run.mjs probe.wasm"); return 2; }
    const bytes = await readFile(resolve(process.cwd(), wasmPath));
    const runtime = await import(resolve(process.cwd(), "web/sdlop.mjs"));
    const app = await runtime.loadSDLop({ wasm: bytes, allowEval: true });
    const code = await app.start();
    if (app.error) { console.error(app.error); return 2; }
    console.log(`mock totals: submits=${submits} writes=${writes} textures=${textures}`);
    if (submits < 1) {
        console.error("FAIL no queue submissions went through the mock");
        return 1;
    }
    if (code !== 0) {
        console.error(`FAIL the probe reported failures (exit ${code})`);
        return 1;
    }
    console.log("PASS web_rhi_wgpu_check: the backend's resource layer works end to end");
    return 0;
}

main().then((code) => { process.exitCode = code; })
      .catch((e) => { console.error(e); process.exitCode = 2; });
