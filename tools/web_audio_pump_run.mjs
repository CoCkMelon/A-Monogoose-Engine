#!/usr/bin/env node
/*
  tools/web_audio_pump_run.mjs - THE AUDIO PUMP GATE: boot Biscuit on
  the SITE (docs/) in a real browser, drive it with TRUSTED input, and
  tap the wasm's own audio sink (ame_web_audio_drain) from the page.

  The invariant this pins is audio.h's audio_pump_device() contract:
  the web sink is a PUSH ring the page drains (web/ame_audio.mjs), and
  nothing on wasm pulls the mixer (SDLop has no audio callback by
  design), so the frame's wall clock is the mixer's only clock. Missing
  pump -> the ring is always empty -> the page zero-fills -> every
  Pages build is SILENT, and no other gate noticed (measured: the
  PulseAudio monitor captured 0 frames of game audio while the same rig
  recorded a browser oscillator at full level).

  Two assertions, both measured on the wasm side (browser-independent -
  headless Chromium's own PA output writes zeros in some sandboxes and
  that is NOT this gate's subject):
    ring-moving: the drain returns frames across taps (the pump feeds)
    mixer-sound: some tap catches non-zero PCM (cues play, the mixer
                 mixes them) - Biscuit's switch/jump cues on E/Space

    node tools/web_audio_pump_run.mjs <docs-dir> [--factory AmeBiscuit]
*/
import http from "node:http";
import { createReadStream, existsSync, statSync } from "node:fs";
import { execFileSync } from "node:child_process";
import { extname, join, resolve } from "node:path";
import { createRequire } from "node:module";

const [dir, ...rest] = process.argv.slice(2);
if (!dir) {
    console.error("usage: node tools/web_audio_pump_run.mjs <docs-dir> [--factory AmeBiscuit]");
    process.exit(2);
}
const factory = rest.includes("--factory") ? rest[rest.indexOf("--factory") + 1] : "AmeBiscuit";
const ff = rest.includes("--firefox");

function findChrome() {
    for (const name of [process.env.CHROME_PATH, process.env.CHROMIUM_PATH]) {
        if (name && existsSync(name)) return name;
    }
    for (const name of ["chromium", "chromium-browser", "google-chrome"]) {
        try { return execFileSync("which", [name], { encoding: "utf8" }).trim(); }
        catch { /* next */ }
    }
    return null;
}
function findPuppeteer() {
    const require = createRequire(import.meta.url);
    for (const d of [join(resolve("."), "node_modules"), process.env.PUPPETEER_CORE].filter(Boolean)) {
        try { return require(require.resolve("puppeteer-core", { paths: [d] })); }
        catch { /* next */ }
    }
    return null;
}

const MIME = { ".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript",
               ".wasm": "application/wasm", ".css": "text/css" };
const server = http.createServer((req, res) => {
    const p = join(resolve(dir), decodeURIComponent(req.url.split("?")[0]));
    if (!existsSync(p) || !statSync(p).isFile()) return res.writeHead(404).end("no");
    res.writeHead(200, { "content-type": MIME[extname(p)] || "application/octet-stream" });
    createReadStream(p).pipe(res);
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));

const chrome = ff ? (process.env.FIREFOX_PATH || null) : findChrome(), puppeteer = findPuppeteer();
if (!chrome || !puppeteer) {
    console.error(ff
        ? "audio-pump: need Firefox (FIREFOX_PATH) and puppeteer-core (PUPPETEER_CORE)"
        : "audio-pump: need Chromium (CHROME_PATH) and puppeteer-core (PUPPETEER_CORE)");
    process.exit(2);
}
const url = `http://127.0.0.1:${server.address().port}/index.html?play=${factory}`;
const browser = ff
    ? await puppeteer.launch({
        browser: "firefox",
        executablePath: process.env.FIREFOX_PATH || chrome,
        headless: true,
        extraPrefsFirefox: { "media.autoplay.default": 0, "media.autoplay.blocking_policy": 0,
                             "dom.webgpu.enabled": true, "gfx.webgpu.ignore-blocklist": true } })
    : await puppeteer.launch({
        executablePath: chrome, headless: true,
        args: ["--no-sandbox", "--disable-dev-shm-usage", "--enable-unsafe-swiftshader",
               "--enable-unsafe-webgpu", "--use-webgpu-adapter=swiftshader",
               "--autoplay-policy=no-user-gesture-required"] });
let verdict = 1;
try {
    const page = await browser.newPage();
    const log = [];
    page.on("console", (m) => log.push(m.text()));
    await page.goto(url, { waitUntil: "load", timeout: 30000 });

    /* wait for the card's own status line ("playing (...)" or an error) */
    const sel = `.game[data-factory="${factory}"] .st`;
    let status = "";
    for (let i = 0; i < 80; i++) {
        status = await page.evaluate((s) => (document.querySelector(s) || {}).textContent || "", sel);
        if (/playing|error|exited/.test(status)) break;
        await new Promise((r) => setTimeout(r, 500));
    }
    if (!/^playing/.test(status)) {
        console.error(`AUDIO-PUMP FAIL: the game did not start (${JSON.stringify(status)})`);
        console.error(log.slice(-12).join("\n"));
    } else {
        /* THE GESTURE: a real pointerdown on the canvas - the loader's
         * gesture registry resumes the AudioContext + ame_audio_resume */
        const box = await page.evaluate(() => {
            const c = document.querySelector("canvas");
            if (!c) return null;
            c.scrollIntoView({ block: "center" });
            try { c.focus(); } catch { /* focus is best-effort */ }
            const r = c.getBoundingClientRect();
            return { x: r.x + r.width / 2, y: r.y + r.height / 2 };
        });
        if (box) await page.mouse.click(box.x, box.y);
        await new Promise((r) => setTimeout(r, 500));

        /* HOLD, DON'T TAP: the engine latches presses on its 1ms fixed
         * step (in_pressed sees exactly one step per press), and a
         * synthetic press() can put keydown+keyup inside the same step -
         * measured as cues firing in Firefox but never in Chromium.
         * A real keypress is held for tens of ms; hold 40 ms here. */
        const tap = async (key) => {
            await page.keyboard.down(key);
            await new Promise((r) => setTimeout(r, 40));
            await page.keyboard.up(key);
        };
        /* TRUSTED input -> Biscuit's cues. FIRST clear the intro
         * dialogue (Space/Return = advance; while it is active the
         * game gates jump AND switch on it), then fire the cues
         * (E = switch, Space = jump) with a drain tap per cycle
         * measuring the wasm mixer's own PCM. */
        for (let i = 0; i < 13; i++) {
            await tap("Enter");
            await new Promise((r) => setTimeout(r, 120));
            await tap("Space");
            await new Promise((r) => setTimeout(r, 120));
        }
        let ringMoving = 0, taps = 0, heard = 0, peak = 0;
        /* CUES ARE 70-330 ms BLIPS (synth envelopes): a tap scheduled
         * AFTER a key press misses them. Run the cue keys and the drain
         * taps CONCURRENTLY so the taps sweep through the blips - the
         * measurement that caught the first real recording. */
        const drive = (async () => {
            for (let i = 0; i < 30; i++) {
                /* BOTH cues every cycle: E = switch (ungated in car
                 * mode), Space = jump (after the intro dialogue) */
                await tap("KeyE");
                await new Promise((r) => setTimeout(r, 120));
                await tap("Space");
                await new Promise((r) => setTimeout(r, 120));
                await page.keyboard.down("KeyW");
                await new Promise((r) => setTimeout(r, 100));
                await page.keyboard.up("KeyW");
                await new Promise((r) => setTimeout(r, 120));
            }
        })();
        const tapLoop = (async () => {
            for (let i = 0; i < 60; i++) {
                await new Promise((r) => setTimeout(r, 250));
                const m = await page.evaluate(() => {
                    const card = [...document.querySelectorAll(".game")]
                        .find((c) => c._app && c._app.exports);
                    if (!card) return null;
                    const ex = card._app.exports;
                    const ch = ex.ame_web_audio_channels ? ex.ame_web_audio_channels() : 2;
                    const frames = 512;
                    const ptr = ex.malloc(frames * ch * 4);
                    const got = ex.ame_web_audio_drain(ptr, frames);
                    const view = new Float32Array(ex.memory.buffer, ptr, Math.max(0, got) * ch);
                    let p = 0;
                    for (let j = 0; j < view.length; j++) {
                        const v = Math.abs(view[j]);
                        if (v > p) p = v;
                    }
                    return { got, peak: p };
                });
                if (m) {
                    taps++;
                    if (m.got > 0) ringMoving++;
                    if (m.peak > peak) peak = m.peak;
                    if (m.peak > 0) heard++;
                }
            }
        })();
        await Promise.all([drive, tapLoop]);
        const detail = `taps=${taps} ring-moving=${ringMoving} heard=${heard} peak=${peak.toFixed(4)}`;
        if (ringMoving < 2) {
            console.error(`AUDIO-PUMP FAIL: the web sink's ring is not being fed (${detail})`);
        } else if (heard < 1) {
            console.error(`AUDIO-PUMP FAIL: the mixer produced no sound for live cues (${detail})`);
            console.error("engine log: " + JSON.stringify(log.filter((l) =>
                /paused|resumed|audio|biscuit|loop:/.test(l)).slice(-10)));
        } else {
            console.log(`AUDIO-PUMP OK: ${factory} on ${status.replace(/^playing\s*/, "")}`
                      + ` - the pump feeds the ring and the mixer sounds (${detail})`);
            verdict = 0;
        }
    }
} catch (e) {
    console.error("AUDIO-PUMP FAIL: " + (e && e.message ? e.message : e));
} finally {
    await browser.close();
    server.close();
}
process.exit(verdict);
