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
 *   node tools/web_rhi_wgpu_check_run.mjs probe.wasm   (cwd = SDLop build)
 *
 * --boot app.wasm is the SAME mock for a REAL app (W3c.1's boot gate,
 * tools/web_boot_check.sh --gpu): it runs the app for a bounded number of
 * frames, stops it, and asserts the mock actually saw the bring-up and a
 * rendered frame - navigator.gpu WAS asked for an adapter and a device
 * (so rhi_start ran), and passes/draws/submits/surface submits happened
 * (so the engine init and the frame loop reached the WebGPU backend). The
 * bring-up ORDER (not-ready before ready before rp_init) is asserted from
 * the app's log by the shell gate; this file owns the mock-activity half. */
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";

let submits = 0, writes = 0, textures = 0;
let draws = 0, passes = 0, pipelines = 0, bindGroups = 0;
let shaderSourceErrors = 0;
let readbackCopies = 0;
let readbackOriginY = -1;
const shaders = [];
let computePipelines = 0, computePasses = 0, dispatches = 0, computeBindGroups = 0;
let surfaceConfigures = 0, surfaceAcquires = 0, surfaceSubmits = 0;
let surfacePasses = 0, surfaceDraws = 0, maskedClearDraws = 0, foldedClears = 0;
/* the bring-up chain: a run that never asked could never be ready */
let adapterRequests = 0, deviceRequests = 0;
/* the mapped values the backend hands the browser: SetViewport arguments
 * (with the attachment height they were mapped against) and the row
 * payloads of every writeTexture. Asserted at the end of main(). */
const viewports = [], textureWrites = [];

class MockBuffer {
    constructor(desc) {
        this.size = Number(desc.size);
        this.usage = desc.usage >>> 0;
        this.label = desc.label ?? "";
        this.data = new Uint8Array(this.size);
    }
    destroy() {}
    mapAsync() { return Promise.resolve(); }
    getMappedRange() { return this.data.buffer; }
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
        setViewport(x, y, w, h) {
            viewports.push({ x, y, w, h,
                             height: color?.view?.texture?.height ?? 0 });
        },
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
    enc.copyTextureToBuffer = (src, dst, size) => {
        // standard WebGPU shape: (source, destination {offset,bytesPerRow,
        // rowsPerImage,buffer}, copySize). Paint the staging buffer with a
        // row pattern (row r = byte r+1) so the probe can assert the
        // BOTTOM-UP contract: the first output row must carry the source's
        // LAST row's pattern
        readbackCopies += 1;
        /* the rect's GL y must reach the copy's ORIGIN unflipped (the
         * 8c928c0 audit's formula debate): pinned below as the pair's
         * one observable half */
        readbackOriginY = (src && src.origin && src.origin.y) || 0;
        const pitch = Number(dst.bytesPerRow) || 256;
        const h = Number(size.height), w = Number(size.width);
        const data = dst.buffer && dst.buffer.data;
        if (!data) return;
        for (let r = 0; r < h; r++)
            data.fill(r + 1, pitch * r, pitch * r + w * 4);
    };
    enc.beginRenderPass = (desc) => {
        passes += 1;
        const color = desc.colorAttachments?.find((attachment) => attachment?.view);
        const depth = desc.depthStencilAttachment;
        /* the descriptor carries the clear value AS THE BACKEND RECEIVES
         * IT (render.c decodes authored sRGB to linear before the call;
         * the attachment's own conversion is the device's job) */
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
    writeTexture(destination, data, dataLayout, size) {
        writes += 1;
        /* copy the row bytes NOW: `data` is a view into wasm memory that
         * later uploads reuse. */
        const bpr = dataLayout?.bytesPerRow ?? size.width * 4;
        const off = dataLayout?.offset ?? 0;
        const rows = [];
        for (let r = 0; r < size.height; r++)
            rows.push(data[off + r * bpr]);
        textureWrites.push({
            x: destination?.origin?.x ?? 0,
            y: destination?.origin?.y ?? 0,
            w: size.width, h: size.height, bytesPerRow: bpr, rows,
        });
    },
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
    createShaderModule(desc) {
        // The gate's teeth for the WGSL wiring: a module whose code is
        // not WGSL means the GLSL column reached the WebGPU backend
        // (the e81b62d review's finding 4 - the mock used to accept
        // anything, so nothing caught it). Stage markers must match the
        // request and a GLSL preamble must never appear.
        const code = (desc && desc.code) || '';
        shaders.push(code);
        if (code.includes('#version') || code.includes('gl_Position')) {
            shaderSourceErrors += 1;
            console.error('mock: GLSL reached createShaderModule!');
        }
        if (!/@(vertex|fragment|compute)\b/.test(code)) {
            shaderSourceErrors += 1;
            console.error('mock: shader module code has no WGSL stage entry');
        }
        return new MockObject();
    },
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
    async requestDevice() { deviceRequests += 1; return device; },
};
const gpu = {
    async requestAdapter() { adapterRequests += 1; return adapter; },
    getPreferredCanvasFormat() { return "bgra8unorm"; },
    wgslLanguageFeatures: { has: () => false },
};
/* the limits the C side reads through wgpuDeviceGetLimits */
device.limits = { maxTextureDimension2D: 8192, defaultLimits: { maxTextureDimension2D: 8192 } };

const context = {
    configure(desc) {
        /* The bridge catches configure errors; count only valid calls so a
         * swallowed exception cannot satisfy the runner's assertion. */
        /* usage pin: RENDER_ATTACHMENT (0x10) plus CopySrc (0x01) - the
         * readback contract (rhi.h reads target 0 = the surface) */
        if (desc.device !== device || desc.format !== "bgra8unorm" ||
            desc.usage !== (0x10 | 0x01))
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

/* --boot: a real app, bounded. The app's callback loop runs forever by
 * design, so the runner stops it through SDLop's own host object once
 * enough frames have rendered - a fixed count, not a race: the gate's
 * log-order assertions only need the loop to have run past rp_init. */
async function bootMain(wasmPath) {
    const BOOT_FRAMES = 10;
    const DEADLINE_MS = 30000;
    const bytes = await readFile(resolve(process.cwd(), wasmPath));
    const runtime = await import(resolve(process.cwd(), "web/sdlop.mjs"));
    const app = await runtime.loadSDLop({ wasm: bytes, allowEval: true });
    const started = app.start();
    const deadline = Date.now() + DEADLINE_MS;
    const timer = setInterval(() => {
        const host = globalThis.__sdlop;
        if (!host || host.exitCode !== null) return;
        if ((host.frameCount || 0) >= BOOT_FRAMES) {
            host.finish(0);
            return;
        }
        if (Date.now() > deadline) {
            /* a loop that never gets a frame is a hang, not a pass */
            console.error(`FAIL boot: no ${BOOT_FRAMES} frames within ${DEADLINE_MS} ms`);
            host.finish(3);
        }
    }, 5);
    const code = await started;
    clearInterval(timer);
    if (app.error) { console.error(app.error); return 2; }
    console.log(`mock totals: draws=${draws} passes=${passes} pipelines=${pipelines} ` +
                `bindGroups=${bindGroups} submits=${submits} writes=${writes} ` +
                `textures=${textures} surfaceConfigures=${surfaceConfigures} ` +
                `surfaceAcquires=${surfaceAcquires} surfacePasses=${surfacePasses} ` +
                `surfaceDraws=${surfaceDraws} surfaceSubmits=${surfaceSubmits} ` +
                `adapterRequests=${adapterRequests} deviceRequests=${deviceRequests}`);
    let bad = code !== 0;
    if (bad)
        console.error(`FAIL boot: the app exited ${code}`);
    /* rhi_start's chain reached the browser API */
    if (adapterRequests < 1 || deviceRequests < 1) {
        console.error(`FAIL bring-up: adapterRequests=${adapterRequests} ` +
                      `deviceRequests=${deviceRequests} - rhi_start never reached navigator.gpu`);
        bad = true;
    }
    /* the engine init and the frame loop reached the backend */
    for (const [name, got, want] of [["passes", passes, 1], ["draws", draws, 1],
                                     ["submits", submits, 1],
                                     ["surfaceAcquires", surfaceAcquires, 1],
                                     ["surfaceSubmits", surfaceSubmits, 1]]) {
        if (got < want) {
            console.error(`FAIL ${name}: ${got} < ${want} - the frame loop never reached the WebGPU backend`);
            bad = true;
        }
    }
    if (bad)
        return 1;
    console.log("PASS web_boot_gpu: the app booted on rhi_wgpu and rendered");
    return 0;
}

async function main() {
    if (process.argv[2] === "--boot") {
        const bootPath = process.argv[3];
        if (!bootPath) { console.error("usage: web_rhi_wgpu_check_run.mjs --boot app.wasm"); return 2; }
        return bootMain(bootPath);
    }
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
    if (readbackCopies < 1) {
        console.error('FAIL readback: no copyTextureToBuffer reached the mock');
        short = true;
    }
    /* the probe's rect is (0, 2, 8, 4): the GL y reaches the copy's
     * ORIGIN unflipped - the (direct origin, straight rows) pair keeps
     * a sub-rect consistent with the full capture (the 8c928c0 audit's
     * flip proposal would mirror sub-rects against it) */
    if (readbackCopies > 0 && readbackOriginY !== 2) {
        console.error('FAIL readback origin: rect y=2 reached the copy as '
            + `origin.y=${readbackOriginY} (expected 2: the one-flip-point rule `
            + 'pairs the readback with a DIRECT origin and straight rows)');
        short = true;
    }
    if (shaderSourceErrors > 0) {
        console.error(`FAIL shader sources: ${shaderSourceErrors} non-WGSL ` +
                      'module(s) reached createShaderModule');
        short = true;
    }
    if (short) {
        return 1;
    }
    /* FLIP 1: rhi_viewport(1, 2, 4, 3) on the 8x8 target is GL convention
     * (y from the bottom); SetViewport is top-origin, so y = 8 - 2 - 3. */
    const vp = viewports.find((v) => v.x === 1 && v.y === 3 &&
                                    v.w === 4 && v.h === 3 && v.height === 8);
    if (!vp) {
        console.error("FAIL viewport: no SetViewport(1, 3, 4, 3) on an 8x8 " +
                      `target; 8x8 records: ${JSON.stringify(
                          viewports.filter((v) => v.height === 8))}`);
        return 1;
    }
    /* FLIP 2: the sub-rect upload's source rows 0x11,0x22,0x33,0x44 must
     * reach the texture last-row-first (row 0 of the data is GL's v=0
     * edge, WebGPU row 0 is the image top), at the same (1, 2) origin. */
    const up = textureWrites.find((t) => t.x === 1 && t.y === 2 &&
                                         t.w === 1 && t.h === 4);
    if (!up || up.rows.join(",") !== "68,51,34,17") {
        console.error("FAIL upload rows: expected 0x44,0x33,0x22,0x11 " +
                      `(reversed) at (1, 2), got ${JSON.stringify(up)}`);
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
