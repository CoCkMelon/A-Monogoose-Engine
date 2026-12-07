// tests/web/test_ame_audio.mjs — P1 of the web-audio plan (#266).
//
// Executes web/ame_audio.mjs against a MOCK wasm + MOCK AudioContext:
// the glue is pure JS over two boundaries (the drain export and the
// WebAudio scheduler), so both can be mocked and the scheduling rules
// asserted deterministically in plain node - no browser, no zig build.
//
//   node tests/web/test_ame_audio.mjs     (exit 0 = green)

import { attachAudio } from "../../web/ame_audio.mjs";

let failures = 0;
function check(cond, msg) {
    if (cond) { console.log("ok  " + msg); }
    else { console.error("FAIL " + msg); failures++; }
}

// ---- mock wasm: the drain writes a known interleaved ramp -------------
// A REAL growable WebAssembly.Memory, not a plain ArrayBuffer: only real
// growth detaches existing views (reads become undefined -> NaN in the
// planes), which is the defect case (e) below pins (review 7458891949 #3).
const mem = new WebAssembly.Memory({ initial: 16, maximum: 256 });
const scratchState = { lastPtr: 0, calls: [], underrun: false };
const mockWasm = {
    memory: mem,
    malloc(bytes) { const p = scratchState.lastPtr; scratchState.lastPtr += bytes; return p; },
    free() {},
    ame_web_audio_drain(ptr, frames) {
        const ch = mockWasm.channels;
        const view = new Float32Array(mem.buffer, ptr, frames * ch);
        const got = scratchState.underrun ? Math.floor(frames / 2) : frames;
        for (let i = 0; i < got * ch; i++)
            view[i] = i; // known ramp: value == index
        for (let i = got * ch; i < frames * ch; i++)
            view[i] = 0; // the C contract: zero-fill the underrun tail
        scratchState.calls.push({ ptr, frames, got });
        return got;
    },
    channels: 2,
};

// ---- mock AudioContext: records what got scheduled --------------------
const scheduled = [];
let mockNow = 10.0;
class MockBuffer {
    constructor(ch, frames) { this.ch = ch; this.frames = frames; this.planes = []; }
    copyToChannel(plane, c) { this.planes[c] = Float32Array.from(plane); }
}
class MockSource {
    constructor() { this.buffer = null; this.startedAt = -1; }
    connect() {}
    start(t) { this.startedAt = t; scheduled.push(this); }
}
globalThis.AudioContext = class {
    constructor() { this.destination = {}; this.closed = false; }
    // a getter: the pump reads currentTime on every tick, and the test
    // advances mockNow to simulate time passing (a value captured at
    // construction would freeze the timeline and starve the lookahead)
    get currentTime() { return mockNow; }
    createBuffer(ch, frames, rate) { return new MockBuffer(ch, frames); }
    createBufferSource() { return new MockSource(); }
    resume() { return Promise.resolve(); }
    close() { this.closed = true; return Promise.resolve(); }
};

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// ---- the run ---------------------------------------------------------
const o = { sampleRate: 48000, channels: 2, framesPerChunk: 8,
            chunksAhead: 2, pumpMs: 2 };
const handle = attachAudio(mockWasm, o);
await sleep(30); // a few pump ticks
handle.stop();
await sleep(5);

// (b) the lookahead keeps 2..3 chunks scheduled
check(scheduled.length >= 2, `chunks got scheduled (${scheduled.length})`);
check(scheduled.length <= o.chunksAhead + 2,
      `lookahead is bounded (${scheduled.length} <= ${o.chunksAhead + 2})`);

// (a) the interleave->planar split is exact (ramp value == index)
const first = scheduled[0];
const planes = first.buffer.planes;
check(planes.length === 2, "two planes (stereo)");
check(planes[0] && planes[0][1] === 2 && planes[0][7] === 14,
      "left plane = even interleave indices (ramp 0,2,..14)");
check(planes[1] && planes[1][0] === 1 && planes[1][7] === 15,
      "right plane = odd interleave indices (ramp 1,3,..15)");

// start times are ordered and spaced one chunk apart (when not behind)
let ordered = true;
for (let i = 1; i < scheduled.length; i++)
    if (scheduled[i].startedAt < scheduled[i - 1].startedAt) ordered = false;
check(ordered, "chunk start times are monotonic");

// (d) drop-never-spiral: a big currentTime jump must not back-date starts
mockNow = 1000.0;
const before = scheduled.length;
await sleep(10);
handle.stop(); // idempotent-safe: the pump may have one tick in flight
const late = scheduled.slice(before);
check(late.every((s) => s.startedAt >= 1000.0),
      "after a stall, starts reschedule at currentTime (no spiral)");

// (c) underrun: a short drain produces a zero-tailed chunk, no repeats
scratchState.underrun = true;
const handle2 = attachAudio(mockWasm, { ...o, chunksAhead: 1, pumpMs: 2 });
await sleep(15);
handle2.stop();
await sleep(5);
const last = scheduled[scheduled.length - 1];
const lp = last.buffer.planes[0];
check(lp[o.framesPerChunk - 1] === 0,
      "underrun tail is silence (zero-filled), not stale samples");

// (e) memory growth: chunks must stay SILENCE-AND-RAMP, never NaN
// (review 7458891949 item 3: a grown wasm memory detaches the scratch
// view; the old code kept reading it and produced NaN chunks)
scratchState.underrun = false;
const handle3 = attachAudio(mockWasm, { ...o, chunksAhead: 2, pumpMs: 2 });
mockNow += 0.01; await sleep(8); // pre-growth: chunks flow normally
mem.grow(1); // the old scratch view is detached from here on
const afterGrowth = scheduled.length;
mockNow += 0.01; // time passes after the growth: the pump must refill
await sleep(15);
handle3.stop();
await sleep(5);
const grown = scheduled.slice(afterGrowth);
check(grown.length > 0,
      `chunks keep scheduling after memory growth (${grown.length})`);
const anyNaN = grown.some((s) =>
    s.buffer.planes.some((p) => Array.from(p).some((v) => Number.isNaN(v))));
check(!anyNaN, "no NaN in chunks scheduled after the growth");
const gr = grown.length ? grown[0].buffer.planes[0] : null;
check(gr && gr[1] === 2,
      "post-growth chunk carries the fresh ramp (the view was re-created)");

console.log(failures === 0 ? "PASS test_ame_audio" : `FAIL test_ame_audio (${failures})`);
process.exit(failures === 0 ? 0 : 1);
