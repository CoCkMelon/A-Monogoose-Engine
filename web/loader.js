/* ame-next web loader — the ONLY hand-written JS on the site (~70 lines).
 * Each game is one Emscripten single-file bundle compiled from the SAME C
 * as desktop (web/build.sh); this file just probes WebGL2, lazy-loads a
 * bundle on Play, and boots its factory on the card's canvas. */
"use strict";

function ameProbeGL() {
  try {
    const c = document.createElement("canvas");
    if (!c.getContext("webgl2")) return "WebGL2 unavailable (GPU disabled or blocked)";
    return null;
  } catch (e) { return "WebGL2 probe threw: " + e; }
}

function ameLoadScript(src) {
  return new Promise((res, rej) => {
    const s = document.createElement("script");
    s.src = src;
    s.onload = () => res();
    s.onerror = () => rej(new Error("failed to load " + src));
    document.head.appendChild(s);
  });
}

async function amePlay(card) {
  const status = card.querySelector(".st");
  const canvas = card.querySelector("canvas");
  const btn = card.querySelector("button");
  const file = card.dataset.js, factory = card.dataset.factory;
  btn.disabled = true;
  let moduleOptions = null;
  try {
    const glProblem = ameProbeGL();
    if (glProblem) throw new Error(glProblem);
    status.textContent = "loading " + file + " …";
    if (!window[factory]) await ameLoadScript("games/" + file);
    const create = window[factory];
    if (!create) throw new Error("factory " + factory + " missing after load");
    status.textContent = "starting…";
    const profileStatus = card.querySelector("[data-profile-status]");
    moduleOptions = { canvas, noExitRuntime: true,
      ameBiscuitStatus: (message) => { status.textContent = message; },
      ameBiscuitProfileStatus: (message) => {
        if (!profileStatus) return;
        const earlier = card._profileQueuedSelection && card._profileQueuedSelection !== card._profileSelection;
        profileStatus.textContent = earlier ? "Earlier queued profile: " + message : message;
        card._profileQueuedSelection = 0;
      } };
    const mod = await create(moduleOptions);
    if (mod.ameBiscuitStorageError) throw new Error(mod.ameBiscuitStorageError);
    if (mod.ameBiscuitStartupError) throw new Error(mod.ameBiscuitStartupError);
    card._mod = mod;
    card.querySelectorAll("[data-action]").forEach((control) => { control.disabled = false; });
    if (typeof mod.ameProfileImportBytes === "function" && typeof mod.ameProfileExportBytes === "function" &&
        typeof mod._biscuit_profile_buffer === "function" && typeof mod._biscuit_profile_import === "function" &&
        typeof mod._biscuit_profile_export === "function")
      card.querySelectorAll("[data-profile-import], [data-profile-export]").forEach((control) => { control.disabled = false; });
    if (mod._ame_audio_resume) mod._ame_audio_resume();
    btn.style.display = "none";
    if (factory !== "AmeBiscuit") status.textContent = "";
    canvas.focus();
  } catch (e) {
    if (moduleOptions && typeof moduleOptions.ameBiscuitRelease === "function") {
      moduleOptions.ameBiscuitRelease();
      moduleOptions.ameBiscuitRelease = null;
    }
    status.textContent = "error: " + (e && e.message ? e.message : e);
    btn.disabled = false;
  }
}

/* pause off-screen games so one rAF loop runs at a time */
function ameWatch(card) {
  const setRun = (r) => { if (card._mod && card._mod._ame_set_running) card._mod._ame_set_running(r); };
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
      const file = input.files && input.files[0], module = card._mod;
      const selection = ++profileSelection;
      card._profileSelection = selection;
      input.value = ""; // choosing the same file twice must trigger change
      if (!file || !module) return;
      if (file.size > 1048576) { profileStatus.textContent = "Profile is larger than 1 MiB."; return; }
      profileStatus.textContent = "Reading profile…";
      try {
        const bytes = new Uint8Array(await file.arrayBuffer());
        if (selection !== profileSelection || card._mod !== module) return;
        if (bytes.length > 1048576 || !module.ameProfileImportBytes(bytes)) {
          profileStatus.textContent = "Could not queue profile; wait for the previous import.";
          return;
        }
        card._profileQueuedSelection = selection;
        profileStatus.textContent = "Profile queued; wait for the game to process it.";
      } catch (e) {
        if (selection === profileSelection && card._mod === module)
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
