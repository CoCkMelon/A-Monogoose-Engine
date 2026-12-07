// web/wasi_shim.mjs — the minimal wasi_snapshot_preview1 import object
// for running the demo reactor in a BROWSER (#266 P3).
//
// No Emscripten means no JS runtime: a wasm32-wasi module imports a
// handful of preview1 functions and the PAGE supplies them. This shim
// covers what the audio slice actually calls, and the check asserts the
// module's imports are a subset of what it provides - so the page
// cannot silently fail to instantiate.
//
// Deliberately minimal: the demo path does no file or console I/O.
// Functions the runtime might poke but the demo does not need are
// honest stubs that return "not supported" rather than pretending.

let memory = null;

// the module's memory is created on the wasm side; the page binds it
// once the instance exists
export function bindMemory(mem) { memory = mem; }

const view = () => new DataView(memory.buffer);
const notSupported = (name) => () => {
    throw new Error(`wasi shim: ${name} is not supported in the browser demo`);
};

export const wasiImport = {
    clock_time_get: (id, _precision, out) => {
        if (id !== 0 && id !== 1) return 28; /* EINVAL: REALTIME/MONOTONIC */
        const ns = BigInt(Math.round(performance.now() * 1e6));
        view().setBigUint64(out, ns, true);
        return 0;
    },
    random_get: (ptr, len) => {
        crypto.getRandomValues(new Uint8Array(memory.buffer, ptr, len));
        return 0;
    },
    proc_exit: (code) => { throw new Error(`wasi: proc_exit(${code})`); },
    sched_yield: () => 0,
    environ_sizes_get: (countPtr, sizePtr) => {
        view().setUint32(countPtr, 0, true);
        view().setUint32(sizePtr, 0, true);
        return 0;
    },
    environ_get: () => 0,
    fd_write: () => 29, /* the demo writes nothing */
    fd_close: () => 0,
    fd_fdstat_get: () => 28,
    fd_fdstat_set_flags: () => 0,
    fd_read: notSupported("fd_read"),
    fd_seek: notSupported("fd_seek"),
    poll_oneoff: notSupported("poll_oneoff"),
};
