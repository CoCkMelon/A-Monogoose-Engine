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

function ameProbeGL() {
  try {
    const c = document.createElement("canvas");
    if (!c.getContext("webgl2")) return "WebGL2 unavailable (GPU disabled or blocked)";
    return null;
  } catch (e) { return "WebGL2 probe threw: " + e; }
}

/* the reactor's loader-facing surface, in the names the cards use */
function ameActions(app) {
  const ex = app.exports;
  const call = (name) => (...a) => { const f = ex[name]; return typeof f === "function" ? f(...a) : undefined; };
  return {
    ame_set_running: call("ame_set_running"),
    ame_audio_resume: call("ame_audio_resume"),
    biscuit_request_save: call("biscuit_request_save"),
    biscuit_request_watch_toggle: call("biscuit_request_watch_toggle"),
    biscuit_request_watch_save: call("biscuit_request_watch_save"),
    biscuit_request_sync_retry: call("biscuit_request_sync_retry"),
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
    const glProblem = ameProbeGL();
    if (glProblem) throw new Error(glProblem);
    status.textContent = "loading " + card.dataset.wasm + " …";
    const [{ loadSDLop }, { attachAudio }] = await Promise.all([
      import("../web/sdlop.mjs"), import("../web/ame_audio.mjs") ]);
    status.textContent = "starting…";
    const app = await loadSDLop({
      wasm: "games/" + card.dataset.wasm,
      onLog: (line) => { if (card.dataset.verbose === "1") console.log(line); },
    });
    app.installWindowListeners();
    const mod = ameActions(app);
    card._mod = mod;
    /* THE AUDIO: the wasm sink's host half pulls the mixer's interleaved
     * PCM through ame_web_audio_drain and schedules it on the
     * AudioContext. resume() belongs to a GESTURE: the Play click is one,
     * and every later pointerdown on the canvas is another (autoplay
     * policy releases the context from any of them). */
    try {
      audio = attachAudio(app.exports, {});
      const resume = () => audio.resume();
      btn.addEventListener("click", resume);
      canvas.addEventListener("pointerdown", resume);
    } catch (e) {
      status.textContent = "audio unavailable: " + (e && e.message ? e.message : e);
    }
    if (typeof mod.ame_audio_resume === "function") mod.ame_audio_resume();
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
    status.textContent = "error: " + (e && e.message ? e.message : e);
    btn.disabled = false;
    btn.style.display = "";
  }
}

/* pause off-screen games so one rAF loop runs at a time */
function ameWatch(card) {
  const setRun = (r) => { if (card._mod && card._mod.ame_set_running) card._mod.ame_set_running(r); };
  new IntersectionObserver((es) => es.forEach((e) => setRun(e.isIntersecting ? 1 : 0)))
    .observe(card.querySelector("canvas"));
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
