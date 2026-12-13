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

/* THE BACKING STORE FOLLOWS THE CSS BOX.
 *
 * The engine is told a window size at build time (1280x720 for memory_game,
 * 800x600 for line_draw) and SDLop sizes the canvas backing store from it.
 * Nothing ever re-syncs that store to the box the page actually lays the
 * canvas out in: the runtime's resize path only fires for FULLSCREEN
 * (sdlop.mjs fitFullscreen), and the CSS here is `canvas { width: 100% }`,
 * so a card that is 346 CSS px wide still renders 1280 device pixels and
 * the compositor throws away three of every four.
 *
 * THAT is the performance gap against the Emscripten/SDL3 site, measured by running
 * both builds side by side:
 *
 *            viewport   old buffer    new buffer (before this)
 *            412px      346x194       1280x720
 *            800px      734x412       1280x720
 *           1200px      866x487       1280x720
 *
 * The old build's store tracked its CSS box exactly, because the Emscripten
 * SDL3 port drove the same SDL_SetWindowSize/resize loop it uses on desktop.
 * Here the store stayed at the build-time size forever, which is why a scene
 * of twenty flat quads cost ~190ms of fragment work on a phone.
 *
 * So: once per boot, and again whenever the layout changes, match the
 * backing store to the CSS box times the device pixel ratio - exactly what
 * SDL3's emscripten backend does. The engine hears about it through
 * sdlop_web_on_resize (the runtime's own syncSize does that), so the app
 * re-lays-out at the real resolution instead of rendering into a mismatch.
 * A card narrower than the design size therefore renders FEWER pixels and
 * looks the same, because it is displayed smaller too. */
function ameFitCanvas(canvas, app) {
  const resize = () => {
    const ratio = (typeof devicePixelRatio === "number" && devicePixelRatio > 0) ? devicePixelRatio : 1;
    const rect = canvas.getBoundingClientRect();
    const w = Math.max(1, Math.round(rect.width * ratio));
    const h = Math.max(1, Math.round(rect.height * ratio));
    if (canvas.width === w && canvas.height === h) return;
    canvas.width = w;
    canvas.height = h;
    /* the runtime reports the changed store to SDL through its own
     * ResizeObserver/syncSize path; nothing else to tell it here */
  };
  resize();
  if (typeof ResizeObserver === "function") {
    const ro = new ResizeObserver(resize);
    ro.observe(canvas);
    return ro;
  }
  return null;
}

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
    const a = navigator.gpu ? await navigator.gpu.requestAdapter() : null;
    if (a) {
      /* a DEVICE, not just an adapter: requestDevice() is where an
       * unknown feature is refused (docs/web/webgpu.mjs - "requestDevice()
       * is where an unknown feature is refused") and the engine refuses
       * init on that failure. Adapter present + device refused must read
       * gpu:false so the GL reactor is chosen - the exact shape of GPU
       * blocklist states, which the old adapter-only probe sent into a
       * webgpu boot with no fallback. */
      try {
        const d = await a.requestDevice();
        if (d) { d.destroy(); out.gpu = true; }
      } catch (e) { /* device refused: the GL fallback is the answer */ }
    }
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
    /* the backing store follows the card's CSS box - see ameFitCanvas */
    card._fit = ameFitCanvas(canvas, app);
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
      ameAudioHandles.push(audio);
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
    /* THE RUNNING FLAVOR STAYS VISIBLE: "playing (webgpu)" answers the
     * visitor's first question (which backend am I on?) and makes every
     * headless screenshot self-proving. */
    status.textContent = "playing (" + flavor + ")";
    canvas.focus();
    app.start().then((code) => {
      if (code) status.textContent = "exited with code " + code;
    }).catch((e) => {
      /* a REJECTING start() is not an exit code: without this the card
       * stays stuck at "starting\u2026", the button is already hidden,
       * and nothing reports the failure (the exit-code branch only sees
       * resolved exits) */
      status.textContent = "error: " + (e && e.message ? e.message : e);
    });
    /* parked while off-screen once it has drawn (see ameWatch) */
    if (typeof card._watchStart === "function") card._watchStart();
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

/* PARKING OFF-SCREEN GAMES: the frame budget is shared, not additive.
 *
 * Every started game runs its own requestAnimationFrame loop and, on every
 * tick, a full engine step: input, sim, submit, present. Four cards open
 * means four of those per screen refresh, which is why four running games
 * in this browser each settle at roughly a quarter of the frame rate.
 *
 * The engine has always supported being parked: src/app_web.c returns
 * SDL_APP_CONTINUE from sdlop_web_frame when g_paused is set, BEFORE any
 * input, simulation or rendering, and ame_set_running() is the exported
 * control (its own comment: "the loader pauses off-screen games 'so one
 * rAF loop runs at a time'"). The SDL3-era loader wired exactly that to an
 * IntersectionObserver; the WebGPU rewrite dropped it and nothing replaced
 * it, so every started game now renders forever whether or not anyone can
 * see it.
 *
 * WHY THIS DOES NOT REINTRODUCE THE OLD BUG. That observer was reported as
 * "it only updates when the black rect is in view" because it parked a game
 * the instant it went off-screen - including at boot, when every card but
 * the first starts below the fold, so a deep-linked or just-started game
 * sat frozen and black until scrolled to. Two rules prevent that here:
 *
 *   1. NEVER PARK A COLD BOOT. Parking only arms after the app has produced
 *      frames, so a card below the fold still draws; it is parked warm.
 *   2. PARK, DON'T FREEZE. ame_set_running(1) resumes the same loop, and the
 *      engine's ame_time_plan clamps the delta, so returning to a card
 *      continues its clock instead of fast-forwarding it.
 *
 * rootMargin keeps a 200px band around the viewport so a card being scrolled
 * past does not thrash pause/resume on every wheel tick. One shared rAF
 * ticker drives every watcher: the thing being conserved is frame budget, so
 * watching must not cost a loop per card. */
/* THE GESTURE REGISTRY: Firefox's autoplay policy wants the resume INSIDE
 * a user gesture, and a boot's own click is spent by the time the async
 * imports resolve - so the resume listener is installed at PAGE LOAD and
 * resumes every live audio handle on any later gesture (the boot click
 * included, once it reaches the listener). */
const ameAudioHandles = [];
document.addEventListener("pointerdown", () => {
  for (const h of ameAudioHandles) { try { h.resume(); } catch (e) { /* keep going */ } }
}, { capture: true, passive: true });

const ameWatchers = [];
(function ameWatchTicker() {
  if (typeof requestAnimationFrame !== "function") return;
  const tick = () => {
    for (const watch of ameWatchers) {
      try { watch.poll(); } catch (e) { /* a watcher must never break the page */ }
    }
    requestAnimationFrame(tick);
  };
  requestAnimationFrame(tick);
})();

function ameWatch(card, app, mod) {
  if (typeof IntersectionObserver !== "function") return;
  const canvas = card.querySelector("canvas");
  if (!canvas || typeof mod._ame_set_running !== "function") return;
  /* the app's own frame counter: it advances only while the engine is
   * actually running, so it is the honest "is this warm yet" signal */
  const rendered = () => (app.frameCount || 0) > 0;
  let parked = false;
  let seen = false;      /* has the observer reported at all */
  const setParked = (on) => {
    if (on === parked) return;
    parked = on;
    mod._ame_set_running(on ? 0 : 1);
  };
  const offscreen = () => {
    const r = canvas.getBoundingClientRect();
    const vh = typeof innerHeight === "number" ? innerHeight : 0;
    return r.bottom < -200 || r.top > vh + 200;
  };
  const apply = (visible) => {
    if (!rendered()) return;            /* rule 1: never park a cold boot */
    setParked(!visible);
  };
  const io = new IntersectionObserver((entries) => {
    seen = true;
    for (const e of entries) apply(e.isIntersecting);
  }, { rootMargin: "200px" });
  io.observe(canvas);
  /* The observer fires on threshold crossings only. A card that starts
   * below the fold and is never scrolled into view needs this poll to be
   * parked once its frames exist; once parked it costs two DOM reads a
   * second, which is nothing next to a parked game's zero. */
  let ticks = 0;
  ameWatchers.push({
    poll() {
      if (++ticks % 30 !== 0) return;
      apply(!offscreen());
    },
  });
}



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
  /* parked while off-screen once it has drawn - see ameWatch */
  card._watchStart = () => ameWatch(card, card._app, card._mod);
});

/* deep link (also the headless-test hook): ?play=AmeMemory|AmeRm|AmeLine|AmeBiscuit */
(function () {
  const want = new URLSearchParams(location.search).get("play");
  if (!want) return;
  const card = [...document.querySelectorAll(".game")]
    .find((c) => c.dataset.factory.toLowerCase() === want.toLowerCase());
  if (card) {
    /* a ?play= link must SHOW the game: scroll it into view before the
     * click so the visitor (and the headless smoke's screenshot) lands
     * on the card that is about to run */
    card.scrollIntoView({ block: "start" });
    card.querySelector("button").click();
  }
})();
