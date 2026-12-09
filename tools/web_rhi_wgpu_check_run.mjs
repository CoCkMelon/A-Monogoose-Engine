#!/usr/bin/env node
/* tools/web_rhi_wgpu_check_run.mjs - drive the rhi_wgpu probe under
 * node with a small navigator.gpu mock (the web_gpu_check mock's
 * shape, extended to the resource, raster and surface layers: render
 * passes, pipelines, bind groups, draws, canvas configure/acquire and
 * submitted surface frames). SDLop's REAL
 * web/sdlop.mjs + web/webgpu.mjs do the host work; only the browser
 * API is faked. The probe prints its own report and its exit code is
 * the verdict - the runner checks the mock's activity and then that code.
 *
 *   node tools/web_rhi_wgpu_check_run.mjs probe.wasm   (cwd = SDLop build) */
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";

let submits = 0, writes = 0, textures = 0;
let draws = 0, passes = 0, pipelines = 0, bindGroups = 0;
let computePipelines = 0, computePasses = 0, dispatches = 0, computeBindGroups = 0;
let surfaceConfigures = 0, surfaceAcquires = 0, surfaceSubmits = 0;
let surfacePasses = 0, surfaceDraws = 0, maskedClearDraws = 0, foldedClears = 0;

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
    createView() { return new MockTextureView(this); }
    destroy() {}
    set label(v) { this._label = v; }
}
class MockTextureView {
    constructor(texture) { this.texture = texture; }
    destroy() {}
    set label(v) { this._label = v; }
}
class MockSampler { destroy() {} set label(v) { this._label = v; } }
/* the shapes the creators hand back: no browser validation, just the
 * destroy() the bridge's release paths call and the label it sets */
class MockObject { destroy() {} set label(v) { this._label = v; } }

/* The bridge's render handlers resolve an id and call the method on
 * whatever object it names (wgpu_render_draw*, wgpu_render_set_vertex_
 * buffer/set_index_buffer all take the id they are handed); a render
 * pass is what the backend hands them, and both the pass and its
 * encoder carry the set so no handler can meet a missing method and
 * have its throw swallowed into a null handle. */
function drawSurface(color) {
    let target;
    let entryPoint;
    const surface = color?.view.texture.surface === true;
    return {
        setPipeline(pipeline) {
            target = pipeline.target;
            entryPoint = pipeline.entryPoint;
            if (surface && target?.format !== color.view.texture.format)
                throw new Error("pipeline does not match the surface format");
        },
        setBindGroup() {},
        setVertexBuffer() {},
        setIndexBuffer() {},
        setViewport() {},
        setScissorRect() {},
        draw(count) {
            draws += 1;
            if (surface) surfaceDraws += 1;
            if (entryPoint === "fs" && target?.writeMask === 5 &&
                count === 3 && color?.loadOp === "load")
                maskedClearDraws += 1;
        },
        drawIndexed() { draws += 1; if (surface) surfaceDraws += 1; },
        end() {},
        set label(v) { this._label = v; },
    };
}

/* A FRESH encoder per createCommandEncoder: the backend creates,
 * finishes and releases encoders across submit_before_write and
 * frame_end, and a singleton would alias the two */
function drawEncoder() {
    const enc = drawSurface();
    let surfaceWork = false;
    enc.copyBufferToBuffer = () => {};
    enc.beginRenderPass = (desc) => {
        passes += 1;
        const color = desc.colorAttachments?.find((attachment) => attachment?.view);
        const depth = desc.depthStencilAttachment;
        if (color?.loadOp === "clear" && color.clearValue.r === 0.5 &&
            depth?.depthLoadOp === "clear" && depth.depthClearValue === 0.75)
            foldedClears += 1;
        if (color?.view.texture.surface === true) {
            surfacePasses += 1;
            surfaceWork = true;
        }
        return drawSurface(color);
    };
    /* A canvas frame is shown by SUBMITTING work that wrote its texture;
     * the pinned bridge keeps wgpuSurfacePresent C-side (it consumes the
     * acquired frame and returns Error without one), so this submit is the
     * host-visible part of presentation. */
    enc.finish = () => ({ surfaceWork });
    enc.release = () => {};
    return enc;
}

const queue = {
    submit(commands) {
        submits += 1;
        for (const command of commands) {
            if (command?.surfaceWork) surfaceSubmits += 1;
        }
    },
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
    createShaderModule() { return new MockObject(); },
    createBindGroupLayout() { return new MockObject(); },
    createPipelineLayout() { return new MockObject(); },
    createBindGroup(desc) {
        bindGroups += 1;
        /* the probe's kernel group: a STORAGE buffer bound whole (the
         * bridge hands buffers over as { buffer, offset[, size] }) next to
         * a view of a storage-capable texture */
        const entries = desc.entries ?? [];
        if (entries.some((e) => e.resource?.buffer instanceof MockBuffer &&
                                (e.resource.buffer.usage & 0x80) &&
                                e.resource.size === undefined) &&
            entries.some((e) => e.resource instanceof MockTextureView &&
                                (e.resource.texture.usage & 0x08)))
            computeBindGroups += 1;
        return new MockObject();
    },
    createRenderPipeline(desc) {
        pipelines += 1;
        return Object.assign(new MockObject(), { target: desc.fragment?.targets?.[0],
                                                 entryPoint: desc.fragment?.entryPoint });
    },
    createComputePipeline() {
        computePipelines += 1;
        return new MockObject();
    },
    createCommandEncoder() {
        const enc = drawEncoder();
        enc.beginComputePass = () => {
            computePasses += 1;
            return {
                setPipeline() {},
                setBindGroup() {},
                dispatchWorkgroups(x, y, z) {
                    dispatches += 1;
                    if (x !== 2 || y !== 3 || z !== 1)
                        throw new Error(`wrong compute dispatch ${x},${y},${z}`);
                },
                end() {},
                set label(v) { this._label = v; },
            };
        };
        return enc;
    },
    /* the mock validates nothing, so every scope pops clean - the
     * bridge awaits the result, hence the promise */
    pushErrorScope() {},
    popErrorScope() { return Promise.resolve(null); },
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
    configure(desc) {
        /* The bridge catches configure errors; count only valid calls so a
         * swallowed exception cannot satisfy the runner's assertion. */
        if (desc.device !== device || desc.format !== "bgra8unorm" || desc.usage !== 16)
            throw new Error("surface configuration has the wrong device, format or usage");
        surfaceConfigures += 1;
    },
    unconfigure() {},
    getCurrentTexture() {
        surfaceAcquires += 1;
        const texture = new MockTexture({ size: { width: canvas.width, height: canvas.height },
                                         format: "bgra8unorm", usage: 16 });
        texture.surface = true;
        return texture;
    },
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
    console.log(`mock totals: draws=${draws} passes=${passes} pipelines=${pipelines} ` +
                `bindGroups=${bindGroups} submits=${submits} writes=${writes} ` +
                `textures=${textures} surfaceConfigures=${surfaceConfigures} ` +
                `surfaceAcquires=${surfaceAcquires} surfacePasses=${surfacePasses} ` +
                `surfaceDraws=${surfaceDraws} surfaceSubmits=${surfaceSubmits} ` +
                `maskedClearDraws=${maskedClearDraws} foldedClears=${foldedClears} ` +
                `computePipelines=${computePipelines} computePasses=${computePasses} ` +
                `dispatches=${dispatches} computeBindGroups=${computeBindGroups}`);
    let short = false;
    for (const [name, got, want] of [["draws", draws, 4], ["passes", passes, 3],
                                     ["pipelines", pipelines, 2],
                                     ["bindGroups", bindGroups, 1],
                                     ["submits", submits, 1]]) {
        if (got < want) {
            console.error(`FAIL ${name}: ${got} < ${want} - the raster layer ` +
                          `did not reach the mock`);
            short = true;
        }
    }
    for (const [name, got, want] of [["computePipelines", computePipelines, 1],
                                     ["computePasses", computePasses, 1],
                                     ["dispatches", dispatches, 1],
                                     ["computeBindGroups", computeBindGroups, 1],
                                     ["surfaceConfigures", surfaceConfigures, 1],
                                     ["surfaceAcquires", surfaceAcquires, 2],
                                     ["surfacePasses", surfacePasses, 2],
                                     ["surfaceDraws", surfaceDraws, 2],
                                     ["surfaceSubmits", surfaceSubmits, 2],
                                     ["maskedClearDraws", maskedClearDraws, 1],
                                     ["foldedClears", foldedClears, 1]]) {
        if (got !== want) {
            console.error(`FAIL ${name}: expected ${want}, got ${got}`);
            short = true;
        }
    }
    if (short) {
        return 1;
    }
    if (code !== 0) {
        console.error(`FAIL the probe reported failures (exit ${code})`);
        return 1;
    }
    console.log("PASS web_rhi_wgpu_check: raster, compute and target-0 surface work end to end");
    return 0;
}

main().then((code) => { process.exitCode = code; })
      .catch((e) => { console.error(e); process.exitCode = 2; });
