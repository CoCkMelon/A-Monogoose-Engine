// ame-next — the wasm audio sink's host half (#241 decision 2).
//
// Pulls PCM from the wasm side's exported drain (ame_web_audio_drain, the
// C contract in include/ame/audio_backend.h) and plays it with WebAudio.
// NO Emscripten, NO SharedArrayBuffer, NO threads: the standard
// no-SAB pattern is chunk scheduling - the main thread pulls a chunk from
// the wasm ring, wraps it in an AudioBuffer and schedules it ahead on the
// AudioContext timeline. The sink's SPSC ring absorbs scheduling jitter;
// the lookahead absorbs main-thread hiccups. Underruns arrive as silence
// (the C drain zero-fills) instead of repeats.
//
// Required wasm exports (link with --export=ame_web_audio_drain --export=malloc):
//   memory                   (wasm linear memory)
//   malloc(bytes) -> ptr     (for the drain scratch)
//   ame_web_audio_drain(ptr, frames) -> framesFilled
//
// Rate handshake: the drain carries MIXER-rate PCM, so pass the mixer's
// sample rate as `sampleRate` (the C side does not resample; AudioContext
// is created at exactly that rate). Channels must match audio_init().

const DEFAULTS = {
    sampleRate: 48000,
    channels: 2,
    framesPerChunk: 1024, // the pump's chunk size; ring absorbs the rest
    chunksAhead: 3,       // ~64 ms of scheduled audio at 1024/48k
    pumpMs: 8,            // scheduler cadence; must be < chunk duration
};

export function attachAudio(wasm, opts = {}) {
    const o = { ...DEFAULTS, ...opts };
    const drain = wasm.ame_web_audio_drain;
    if (typeof drain !== "function")
        throw new Error("ame_audio: wasm exports.ame_web_audio_drain is missing");
    if (typeof wasm.malloc !== "function")
        throw new Error("ame_audio: wasm exports.malloc is needed for the scratch");

    const ctx = new AudioContext({
        sampleRate: o.sampleRate,
        latencyHint: "interactive",
    });
    const floats = o.framesPerChunk * o.channels;
    const scratchPtr = wasm.malloc(floats * 4);
    // The scratch is a VIEW over wasm memory, and the web build uses
    // -sALLOW_MEMORY_GROWTH=1: a growth detaches every existing view, so
    // the drain would write the NEW buffer while toPlanar read the old,
    // detached one - undefined lands in the planes as NaN (audible noise,
    // review 7458891949 item 3). The view is re-created in pump() whenever
    // it no longer covers the live buffer.
    let scratch = new Float32Array(wasm.memory.buffer, scratchPtr, floats);
    const chunkSec = o.framesPerChunk / o.sampleRate;

    let nextTime = 0;
    let stopped = false;
    let timer = 0;

    // the drain is INTERLEAVED (the mixer's format); AudioBuffer wants planar
    function toPlanar(interleaved, channels) {
        const out = [];
        for (let c = 0; c < channels; c++) {
            const plane = new Float32Array(o.framesPerChunk);
            for (let i = 0; i < o.framesPerChunk; i++)
                plane[i] = interleaved[i * channels + c];
            out.push(plane);
        }
        return out;
    }

    function pump() {
        if (stopped) return;
        // schedule chunks until the timeline is filled `chunksAhead` deep
        while (nextTime < ctx.currentTime + chunkSec * o.chunksAhead) {
            // memory growth since the last chunk detaches the view
            if (scratch.buffer !== wasm.memory.buffer || scratch.byteLength === 0)
                scratch = new Float32Array(wasm.memory.buffer, scratchPtr, floats);
            drain(scratchPtr, o.framesPerChunk); // framesFilled ignored:
            // a short read is an underrun and the C side already zeroed the
            // tail - the scheduled chunk is silence, which is exactly right
            const buf = ctx.createBuffer(o.channels, o.framesPerChunk,
                                         o.sampleRate);
            const planes = toPlanar(scratch, o.channels);
            for (let c = 0; c < o.channels; c++)
                buf.copyToChannel(planes[c], c);
            const src = ctx.createBufferSource();
            src.buffer = buf;
            src.connect(ctx.destination);
            if (nextTime < ctx.currentTime)
                nextTime = ctx.currentTime; // fell behind: drop, never spiral
            src.start(nextTime);
            nextTime += chunkSec;
        }
        timer = setTimeout(pump, o.pumpMs);
    }

    pump(); // start the scheduler: the loop reschedules itself from here
            // (the first P1 run caught this - pump was defined but never
            // kicked, so nothing was ever scheduled)

    // AudioContexts start suspended until a user gesture on most browsers;
    // resume() is the app's to call from its gesture handler.
    return {
        context: ctx,
        resume: () => ctx.resume(),
        stop: () => {
            stopped = true;
            clearTimeout(timer);
            if (typeof wasm.free === "function")
                wasm.free(scratchPtr);
            return ctx.close();
        },
    };
}
