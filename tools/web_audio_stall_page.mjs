/* A controlled browser experiment, NOT the game loop. The producer uses the
 * real web-demo mixer and backend with an rAF elapsed-clock feed, while the
 * consumer is the unmodified shipping attachAudio() scheduler. */
import { wasiImport, bindMemory } from '../web/wasi_shim.mjs';
import { attachAudio } from '../web/ame_audio.mjs';
const module = await WebAssembly.compile(await (await fetch('/probe.wasm')).arrayBuffer());
const instance = await WebAssembly.instantiate(module, {wasi_snapshot_preview1: wasiImport});
const ex = instance.exports;
bindMemory(ex.memory);
if (ex._initialize) ex._initialize();
window.runAudioExperiment = async function(kind, fault = '') {
    const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
    if (ex.ame_web_demo_init() !== 0) throw new Error('demo init failed');
    const NativeContext = window.AudioContext;
    const ctx = new NativeContext({sampleRate: 48000, latencyHint: 'interactive'});
    await ctx.audioWorklet.addModule('/tools/web_audio_stall_worklet.js');
    const observer = new AudioWorkletNode(ctx, 'stall-observer', {
        numberOfInputs: 1, numberOfOutputs: 1, outputChannelCount: [2],
        processorOptions: { forceSilence: fault === 'mute-graph' }
    });
    observer.connect(ctx.destination);
    const quanta = [], drains = [], schedules = [], fills = [], pumps = [];
    const ringFill = () => fault === 'zero-fill' ? 0 : ex.stall_probe_fill_frames();
    observer.port.onmessage = e => quanta.push(...e.data);
    const originalSource = ctx.createBufferSource.bind(ctx);
    let lastScheduledEnd = 0;
    ctx.createBufferSource = () => {
        const src = originalSource();
        const connect = src.connect.bind(src), start = src.start.bind(src);
        src.connect = (target, ...rest) => connect(target === ctx.destination ? observer : target, ...rest);
        src.start = (when, ...rest) => {
            const duration = src.buffer.duration;
            schedules.push({clock: ctx.currentTime, when, duration,
                gap: Math.max(0, when - lastScheduledEnd)});
            lastScheduledEnd = when + duration;
            return start(when, ...rest);
        };
        return src;
    };
    const wasm = {
        memory: ex.memory, malloc: ex.malloc, free: ex.free,
        ame_web_audio_drain: (ptr, frames) => {
            const before = ringFill();
            const got = ex.ame_web_audio_drain(ptr, frames);
            drains.push({wall: performance.now(), clock: ctx.currentTime, before, requested: frames, got,
                after: ringFill()});
            return got;
        }
    };
    // A prefilled demo, as web/audio_preview.html, not the real app startup.
    ex.ame_web_demo_pump(3072);
    const capacity = ex.stall_probe_capacity_frames();
    const prefill = ringFill();
    window.AudioContext = class { constructor() { return ctx; } };
    // Instrument only the scheduler's named timer callback, not the producer
    // or this experiment's own waits. Preserve timer semantics and clearTimeout.
    const originalSetTimeout = window.setTimeout;
    window.setTimeout = function(callback, delay, ...args) {
        if (typeof callback !== 'function' || callback.name !== 'pump')
            return originalSetTimeout(callback, delay, ...args);
        return originalSetTimeout(function(...callbackArgs) {
            const start = performance.now(), clock = ctx.currentTime, n = drains.length;
            try { return callback(...callbackArgs); }
            finally { pumps.push({wall: start, clock, drainCalls: drains.length - n}); }
        }, delay, ...args);
    };
    let handle;
    try { handle = attachAudio(wasm, {sampleRate: 48000, channels: ex.ame_web_audio_channels()}); }
    finally { window.AudioContext = NativeContext; }
    await handle.resume();
    if (ctx.state !== 'running' || ctx.sampleRate !== 48000)
        throw new Error(`unexpected audio context state/rate: ${ctx.state}/${ctx.sampleRate}`);
    let feeding = true, running = true, last = performance.now(), raf = 0;
    function feed(now) {
        if (!running) return;
        const due = Math.max(0, Math.floor((now - last) * ctx.sampleRate / 1000));
        if (due) {
            last += due * 1000 / ctx.sampleRate;
            if (feeding) ex.ame_web_demo_pump(Math.min(due, 8192));
        }
        raf = requestAnimationFrame(feed);
    }
    raf = requestAnimationFrame(feed);
    const sampler = setInterval(() => fills.push({clock: ctx.currentTime,
        frames: ringFill(), horizon: Math.max(0, lastScheduledEnd - ctx.currentTime)}), 10);
    await wait(800);
    const begin = ctx.currentTime, wallBegin = performance.now();
    const beforeFill = ringFill();
    const beforeHorizon = Math.max(0, lastScheduledEnd - begin);
    if (kind === 'long-stall' || kind === 'short-stall') {
        // Deliberately block the browser main thread; the audio thread continues.
        const ms = kind === 'long-stall' ? 220 : 20;
        while (performance.now() - wallBegin < ms) { /* intentional stall */ }
    } else if (kind === 'starved') {
        feeding = fault === 'no-starve'; // self-test can disable the control
        await wait(500);
        feeding = true;
    } else if (kind === 'normal') {
        await wait(220); // matched observation window, without a stall
    } else throw new Error('unknown case');
    const end = ctx.currentTime, wallEnd = performance.now();
    await wait(700);
    running = false; cancelAnimationFrame(raf); clearInterval(sampler);
    await wait(100); // receive the observer's already-rendered batches
    await handle.stop();
    window.setTimeout = originalSetTimeout;
    const samples = (lo, hi) => quanta.filter(q => q[0] >= lo && q[0] < hi);
    const summary = xs => ({blocks: xs.length, silentBlocks: xs.filter(q => q[2] < 1e-7).length,
        toneBlocks: xs.filter(q => q[2] > 0.01).length});
    return {kind, sampleRate: ctx.sampleRate, capacityFrames: capacity, prefillFrames: prefill,
        beforeFillFrames: beforeFill, beforeScheduledHorizonMs: beforeHorizon * 1000,
        observedWallMs: wallEnd - wallBegin, observedAudioMs: (end - begin) * 1000,
        warm: summary(samples(begin - 0.35, begin - 0.05)),
        event: summary(samples(begin, end)), recovery: summary(samples(end + 0.15, end + 0.55)),
        eventSilentMs: samples(begin, end).filter(q => q[2] < 1e-7).reduce((s,q) => s + q[1]*1000, 0),
        eventDrainCalls: drains.filter(d => d.wall > wallBegin && d.wall < wallEnd).length,
        eventShortDrains: drains.filter(d => d.wall > wallBegin && d.wall < wallEnd && d.got < d.requested).length,
        shortDrains: drains.filter(d => d.got < d.requested).length,
        drains: drains.length, drainEvents: drains, pumpEvents: pumps,
        scheduleGapMs: schedules.reduce((s,x) => s + x.gap*1000, 0),
        scheduleEvents: schedules, fillSamples: fills, quanta};
};
window.probeReady = true;
