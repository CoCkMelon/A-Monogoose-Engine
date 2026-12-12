/* ame-next web loader — the ONLY hand-written JS on the site.
 * Each game is one wasm32-wasi REACTOR (zig + SDLop; web/build.sh), booted
 * through web/sdlop.mjs on the card's canvas. This file probes WebGL2,
 * lazy-boots a reactor on Play, feeds its audio sink (web/ame_audio.mjs:
 * attachAudio - the #266 P4 handoff, what makes the Pages builds get
 * sound), and wires the loader-facing buttons (Biscuit's save/watch and
 * the profile exchange) to the reactor's exports.
 *
 * The Emscripten factory world (Module[], _-prefixed cwrap names, the
 * pre-run script) left with S6; everything a card needs is the host
 * object loadSDLop returns plus the export table. */
"use strict";

/* THE CANVAS BINDING. SDLop's first window per runtime binds
 * getElementById("canvas") and keeps the ELEMENT afterwards, not the id.
 * The site's canvases are per-card (game-memory, game-line, ...), so the
 * host has to be told which element is its "canvas".
 *
 * WHY NOT A QUEUE CONSUMED ON LOOKUP (what this replaced, and the bug it
 * caused). The page used to intercept Document.prototype.getElementById
 * and shift a claimed canvas off a queue on the first "canvas" lookup. But
 * the host asks BEFORE it creates the window - sdlop_host_available(),
 * sdlop_host_canvas_width() and _height() each do their own lookup during
 * SDL init - so the queue was already empty by the time
 * sdlop_host_win_create() asked for real. That lookup returned null, the
 * host took its fallback, CREATED A CANVAS OF ITS OWN and appended it to
 * <body>: the game rendered into a fresh element at the BOTTOM OF THE PAGE
 * while the card's own canvas stayed in its rect - still wired for input,
 * because pointer events belong to the card - so clicks landed on an empty
 * canvas and the picture was somewhere else entirely.
 *
 * THE FIX: bind per host, not per lookup. Every canvas lookup the host
 * makes goes through its own doc() seam (it holds no DOM reference of its
 * own), so each boot gets a scoped view of the document that answers
 * "canvas" with THIS card's canvas every time - availability probe, width,
 * height and window creation alike - and delegates everything else to the
 * real document. Nothing is consumed, so any number of probes is fine, and
 * two cards booting at once cannot steal each other's canvas. The runtime
 * itself is vendored from a pinned SDLop SHA (tools/sdlop_pin.sh), so this
 * has to be fixable from the page, not by editing docs/web/sdlop.mjs. */
function ameBindCanvas(app, canvas) {
  const realDoc = typeof document !== "undefined" ? document : null;
  if (!realDoc) return;
  const scoped = new Proxy(realDoc, {
    get(target, prop) {
      if (prop === "getElementById") {
        return (id) => (id === "canvas" ? canvas : target.getElementById(id));
      }
      /* read against the TARGET, not the proxy: Document's properties are
       * mostly accessors on the prototype (body, title, fullscreenElement,
       * …) and running their getters with the proxy as `this` throws
       * "Illegal invocation" in a real browser */
      const value = Reflect.get(target, prop, target);
      return typeof value === "function" ? value.bind(target) : value;
    },
    set(target, prop, value) {
      return Reflect.set(target, prop, value, target);
    },
    has(target, prop) {
      return Reflect.has(target, prop);
    },
  });
  if (typeof app.doc !== "function") {
    /* the seam this depends on: named loudly, because a silent skip puts
     * the game back at the bottom of the page */
    throw new Error("SDLop host has no doc() seam - cannot bind the card's canvas");
  }
  const realDocFn = app.doc.bind(app);
  app.doc = () => scoped;
  /* a boot that dies still has to leave the page as it found it */
  return () => { app.doc = realDocFn; };
}

/* THE BACKEND PICK: WebGPU is the site's PRIMARY (the bundles carry
 * rhi_wgpu + the baked WGSL table); the GL reactor (rhi_gl) is the
 * runtime FALLBACK for a browser with no WebGPU adapter. Probing asks
 * for a real adapter and a real WebGL2 context - a bare "navigator.gpu
 * exists" says nothing about whether a device can be had. */
async function ameProbe() {
  const out = { gpu: false, gl: false };
  try {
    if (navigator.gpu && await navigator.gpu.requestAdapter()) out.gpu = true;
  } catch (e) { /* no adapter: the GL fallback is the answer */ }
  try {
    const c = document.createElement("canvas");
    if (c.getContext("webgl2")) out.gl = true;
  } catch (e) { /* same */ }
  return out;
}

/* the reactor's loader-facing surface, in THE PAGE'S NAMES (the
 * data-action contract and the test selectors both spell these with a
 * leading underscore - the emcc module's export names; the cards and
 * tests/web do not move for the loader). */
function ameActions(app) {
  const ex = app.exports;
  const call = (name) => (...a) => { const f = ex[name]; return typeof f === "function" ? f(...a) : undefined; };
  return {
    _ame_set_running: call("ame_set_running"),
    _ame_audio_resume: call("ame_audio_resume"),
    _biscuit_request_save: call("biscuit_request_save"),
    _biscuit_request_watch_toggle: call("biscuit_request_watch_toggle"),
    _biscuit_request_watch_save: call("biscuit_request_watch_save"),
    _biscuit_request_sync_retry: call("biscuit_request_sync_retry"),
    /* PROFILE BYTE EXCHANGE stays inside the wasm: no filesystem or
     * persistence operation occurs. The C side limits the buffer and
     * serializes imports on its fixed step. Never retain a memory view
     * across growth - take a fresh one per call. */
    ameProfileImportBytes: (bytes) => {
      if (!(bytes instanceof Uint8Array) || bytes.length > 1048576) return false;
      const p = ex.biscuit_profile_buffer && ex.biscuit_profile_buffer();
      if (!p || typeof ex.biscuit_profile_import !== "function") return false;
      new Uint8Array(ex.memory.buffer, p, bytes.length).set(bytes);
      return ex.biscuit_profile_import(bytes.length) === 1;
    },
    ameProfileExportBytes: () => {
      if (typeof ex.biscuit_profile_export !== "function" ||
          typeof ex.biscuit_profile_buffer !== "function") return null;
      const n = ex.biscuit_profile_export();
      const p = ex.biscuit_profile_buffer();
      if (n < 0 || n > 1048576 || !p) return null;
      return new Uint8Array(ex.memory.buffer, p, n).slice();
    },
  };
}

async function amePlay(card) {
  const status = card.querySelector(".st");
  const canvas = card.querySelector("canvas");
  const btn = card.querySelector("button");
  btn.disabled = true;
  let audio = null;
  let releaseCanvas = null;
  try {
    const probe = await ameProbe();
    const flavor = probe.gpu ? "webgpu" : probe.gl ? "gl" : null;
    if (!flavor) throw new Error(
      "no WebGPU adapter and no WebGL2 (GPU disabled or blocked)");
    const wasm = "games/" + card.dataset.game + (flavor === "gl" ? "-gl" : "") + ".wasm";
    status.textContent = "loading " + wasm + " (" + flavor + ") …";
    const [{ loadSDLop }, { attachAudio }] = await Promise.all([
      import("../web/sdlop.mjs"), import("../web/ame_audio.mjs") ]);
    status.textContent = "starting…";
    const app = await loadSDLop({
      wasm,
      /* the app's own log (stdout AND stderr land here): the boot
       * provenance line, named refusals, the works. Sparse - a dozen
       * lines per boot - and the only channel a page user can report */
      onLog: (line) => console.log(line),
    });
    /* this boot's window binds THIS card's canvas - see ameBindCanvas:
     * every lookup the host makes (availability, width, height, window
     * creation) answers with it, so no probe can starve the real one */
    releaseCanvas = ameBindCanvas(app, canvas);
    app.installWindowListeners();
    const mod = ameActions(app);
    card._mod = mod;
    /* the live host (frameCount is the loop's heartbeat; the smoke
     * reads it, and a page debugger can too) */
    card._app = app;
    /* THE AUDIO: the wasm sink's host half pulls the mixer's interleaved
     * PCM through ame_web_audio_drain and schedules it on the
     * AudioContext. resume() belongs to a GESTURE: the Play click is one,
     * and every later pointerdown on the canvas is another (autoplay
     * policy releases the context from any of them). */
    try {
      audio = attachAudio(app.exports, {});
      /* BOTH resumes on one gesture: the AudioContext's (the autoplay
       * policy) and the engine's (ame_audio_resume - the device attach;
       * a no-op until the mixer exists, so the eager call below is
       * safe on the deferred WebGPU boot too) */
      const resume = () => { audio.resume(); mod._ame_audio_resume(); };
      btn.addEventListener("click", resume);
      canvas.addEventListener("pointerdown", resume);
    } catch (e) {
      status.textContent = "audio unavailable: " + (e && e.message ? e.message : e);
    }
    if (typeof mod._ame_audio_resume === "function") mod._ame_audio_resume();
    card.querySelectorAll("[data-action]").forEach((control) => { control.disabled = false; });
    if (typeof mod.ameProfileImportBytes === "function" && typeof mod.ameProfileExportBytes === "function")
      card.querySelectorAll("[data-profile-import], [data-profile-export]").forEach((control) => { control.disabled = false; });
    btn.style.display = "none";
    if (card.dataset.factory !== "AmeBiscuit") status.textContent = "";
    canvas.focus();
    app.start().then((code) => {
      if (code) status.textContent = "exited with code " + code;
    });
  } catch (e) {
    /* a boot that died before its window existed leaves no claim behind
     * (the binding is per host, and the host is gone) - but undo it in
     * case the host outlived the failure */
    if (releaseCanvas) releaseCanvas();
    status.textContent = "error: " + (e && e.message ? e.message : e);
    btn.disabled = false;
    btn.style.display = "";
  }
}

/* NO VISIBILITY PAUSE (the live-site report: "it updates only when
 * that black rect is in view"). The old IntersectionObserver parked a
 * started game whenever its canvas left the viewport - and parked it at
 * BOOT when the card was below the fold, so the deep link and the
 * click-then-scroll case froze on a black rect until the page was
 * scrolled to it. A game the visitor explicitly started keeps running;
 * the tab-hidden throttle the browser already applies is the only
 * pause. ame_set_running stays the engine's export for a future
 * in-card pause control. */
function ameWatch() {}

document.querySelectorAll(".game").forEach((card) => {
  card.querySelector("button").addEventListener("click", () => amePlay(card));
  card.querySelectorAll("[data-action]").forEach((control) => {
    control.addEventListener("click", () => {
      const action = card._mod && card._mod[control.dataset.action];
      if (typeof action === "function") action();
      card.querySelector("canvas").focus();
    });
  });
  const importButton = card.querySelector("[data-profile-import]");
  const exportButton = card.querySelector("[data-profile-export]");
  const input = card.querySelector("[data-profile-file]");
  const profileStatus = card.querySelector("[data-profile-status]");
  let profileSelection = 0;
  if (importButton && exportButton && input && profileStatus) {
    importButton.addEventListener("click", () => input.click());
    input.addEventListener("change", async () => {
      const selection = ++profileSelection;
      const file = input.files && input.files[0];
      input.value = "";
      if (!file) return;
      try {
        const bytes = new Uint8Array(await file.arrayBuffer());
        if (bytes.length > 1048576 || !card._mod || !card._mod.ameProfileImportBytes(bytes)) {
          profileStatus.textContent = "Could not queue profile; wait for the previous import.";
          return;
        }
        card._profileQueuedSelection = selection;
        profileStatus.textContent = "Profile queued; wait for the game to process it.";
      } catch (e) {
        if (selection === profileSelection)
          profileStatus.textContent = "Could not read profile.";
      }
    });
    exportButton.addEventListener("click", () => {
      let url = null;
      try {
        const bytes = card._mod && card._mod.ameProfileExportBytes();
        if (!bytes) { profileStatus.textContent = "Could not export profile; wait for any pending import."; return; }
        url = URL.createObjectURL(new Blob([bytes], {type: "application/toml"}));
        const link = document.createElement("a");
        link.href = url; link.download = "biscuit-settings-profile.toml";
        document.body.appendChild(link);
        try { link.click(); } finally { link.remove(); }
        setTimeout(() => URL.revokeObjectURL(url), 60000);
        profileStatus.textContent = "Profile download requested. It contains applied settings only.";
      } catch (e) {
        if (url) URL.revokeObjectURL(url);
        profileStatus.textContent = "Could not start profile download.";
      }
    });
  }
  ameWatch(card);
});

/* deep link (also the headless-test hook): ?play=AmeMemory|AmeRm|AmeLine|AmeBiscuit */
(function () {
  const want = new URLSearchParams(location.search).get("play");
  if (!want) return;
  const card = [...document.querySelectorAll(".game")]
    .find((c) => c.dataset.factory.toLowerCase() === want.toLowerCase());
  if (card) card.querySelector("button").click();
})();
