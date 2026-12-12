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

/* THE CANVAS CLAIM QUEUE. SDLop's first window per runtime binds
 * getElementById("canvas") - one lookup per host, and the host keeps the
 * ELEMENT afterwards, not the id. The site's canvases are per-card
 * (game-memory, game-line, ...), so each boot queues its canvas and the
 * lookup consumes claims in order: N concurrent boots each get their
 * own, regardless of how their async start-ups interleave. A boot that
 * dies before its window existed pulls its claim back out. */
const ameCanvasClaims = [];
{
  const origGet = Document.prototype.getElementById;
  Document.prototype.getElementById = function (id) {
    if (id === "canvas" && ameCanvasClaims.length) return ameCanvasClaims.shift();
    return origGet.call(this, id);
  };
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
  try {
    const probe = await ameProbe();
    const flavor = probe.gpu ? "webgpu" : probe.gl ? "gl" : null;
    if (!flavor) throw new Error(
      "no WebGPU adapter and no WebGL2 (GPU disabled or blocked)");
    ameCanvasClaims.push(canvas);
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
    /* a boot that died before its window existed must not leave its
     * canvas claim for the next boot to consume */
    const i = ameCanvasClaims.indexOf(canvas);
    if (i >= 0) ameCanvasClaims.splice(i, 1);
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
