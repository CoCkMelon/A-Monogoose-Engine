#!/usr/bin/env node
/*
  tools/web_site_smoke_run.mjs - boot the SITE (docs/) in a real browser
  and prove the LOADER works: the flavor pick (WebGPU primary, GL
  fallback), the runtime fetch, the reactor boot, and the engine's own
  provenance line.

  This is the one path no other gate covers: the boot gates run the
  reactors under node/the mock; the parity gate runs its own probe app.
  The SITE's loader (web/loader.js) is what the users actually touch.

  It also owns CANVAS PLACEMENT: the host's window must bind the card's
  own canvas, inside the card's .wrap, with no stray canvas appended to
  <body> - that fallback is how a game ends up painting at the bottom of
  the page while the card's rect keeps the pointer input.

  Known limit (named in tools/web_capture_parity_check.sh's header):
  headless Chromium's software WebGPU drops the device at the first
  canvas texture, so this smoke proves the BOOT, not the presented
  pixels - those are the capture-parity gate's claim.

    node tools/web_site_smoke_run.mjs <docs-dir> <game> [--expect webgpu|gl]
*/
import http from "node:http";
import { createReadStream, existsSync, statSync } from "node:fs";
import { execFileSync } from "node:child_process";
import { extname, join, resolve } from "node:path";
import { createRequire } from "node:module";

const [dir, game, ...rest] = process.argv.slice(2);
if (!dir || !game) {
    console.error("usage: node tools/web_site_smoke_run.mjs <docs-dir> <game> [--expect webgpu|gl]");
    process.exit(2);
}
const expect = rest.includes("--expect") ? rest[rest.indexOf("--expect") + 1] : null;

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

const chrome = findChrome(), puppeteer = findPuppeteer();
if (!chrome || !puppeteer) {
    console.error("smoke: need Chromium (CHROME_PATH) and puppeteer-core (PUPPETEER_CORE)");
    process.exit(2);
}
const url = `http://127.0.0.1:${server.address().port}/index.html?play=AmeLine`;
const browser = await puppeteer.launch({
    executablePath: chrome, headless: true,
    args: ["--no-sandbox", "--disable-dev-shm-usage", "--enable-unsafe-swiftshader",
           "--enable-unsafe-webgpu", "--use-webgpu-adapter=swiftshader"] });
let verdict = 1;
try {
    const page = await browser.newPage();
    const log = [];
    page.on("console", (m) => log.push(m.text()));
    await page.goto(url, { waitUntil: "load", timeout: 30000 });
    /* the deep link auto-clicks Play; give the boot a few seconds, then
     * the log decides (the provenance line is the app's own) */
    await new Promise((r) => setTimeout(r, 8000));
    const text = log.join("\n");
    const booted = /line_draw: sort=/.test(text);
    const flavor = /renderer=SDLop webgpu bridge/.test(text) ? "webgpu"
                 : /renderer=/.test(text) ? "gl" : null;
    /* THE OFFSCREEN FREEZE (the live-site report: "it updates only
     * when that black rect is in view"): scroll the card out of sight
     * and assert the game KEEPS PAINTING - the canvas samples must
     * differ over a second. The old loader's IntersectionObserver
     * parked the game at boot or on scroll-away; this fails on it. */
    let updates = "not-run";
    if (booted) {
        /* line_draw is a MIDDLE card: at scroll-top it sits fully below
         * the fold - the exact "started it, scrolled away" position.
         * The freeze's fingerprint is the ENGINE's pause line (the
         * loader's visibility observer called ame_set_running(0)): a
         * started game that goes quiet must have SAID so. No line +
         * the host's frame counter advancing = the loop ran freely. */
        await page.evaluate(() => window.scrollTo(0, 0));
        await new Promise((r) => setTimeout(r, 1500));
        const paused = /web: paused/.test(log.join("\n"));
        const frames = () => page.evaluate((g) => {
            const card = document.querySelector(`.game[data-game="${g}"]`);
            const app = card && card._app;
            return app ? (app.frameCount || app.frames || 0) : -1;
        }, game);
        const a = await frames();
        await new Promise((r) => setTimeout(r, 1200));
        const b = await frames();
        updates = paused ? "frozen-offscreen"
                 : (a >= 0 && b > a) ? "updates-offscreen" : "no-host";
    }
    /* WHERE THE PICTURE LANDS (the reported regression: "game canvases
     * appear at the bottom of the page instead of their dedicated rect,
     * while still receiving input on that rect"). The loader binds each
     * boot to its card's canvas; if that binding misses, SDLop's
     * win_create falls back to fabricating a canvas and appending it to
     * <body> - so the game paints into a stray element at the end of the
     * page while the card's own canvas keeps the input handlers. Assert
     * the host's canvas IS the card's, that it lives in the card's
     * .wrap, and that the page grew no stray canvas. */
    const placement = await page.evaluate((g) => {
        const card = document.querySelector(`.game[data-game="${g}"]`);
        if (!card) return { ok: false, why: "no card for " + g };
        const cardCanvas = card.querySelector("canvas");
        const app = card._app;
        const hostCanvases = app && app.canvases ? [...app.canvases.values()] : [];
        if (!cardCanvas) return { ok: false, why: "the card has no canvas" };
        if (!hostCanvases.length) return { ok: false, why: "the host bound no canvas" };
        const bound = hostCanvases.map((c) => c.canvas);
        const foreign = bound.filter((c) => c !== cardCanvas);
        if (foreign.length) {
            return { ok: false, why: "the host paints into a canvas that is not the card's",
                     boundIds: bound.map((c) => c.id),
                     parents: bound.map((c) => (c.parentNode && c.parentNode.className) || "(none)") };
        }
        /* in the card's rect, not merely present somewhere */
        const wrap = card.querySelector(".wrap");
        if (wrap && !wrap.contains(cardCanvas)) {
            return { ok: false, why: "the canvas left the card's .wrap" };
        }
        /* the fabricated-fallback fingerprint: a canvas parented to body */
        const strays = [...document.querySelectorAll("body > canvas")].map((c) => c.id || "(no id)");
        if (strays.length) {
            return { ok: false, why: "stray canvas(y) appended to <body>", strays };
        }
        const box = cardCanvas.getBoundingClientRect();
        if (box.width < 100 || box.height < 100) {
            return { ok: false, why: "the card's canvas has no real layout box",
                     box: [Math.round(box.width), Math.round(box.height)] };
        }
        return { ok: true, box: [Math.round(box.width), Math.round(box.height)] };
    }, game);

    const status = await page.evaluate(() => {
        const el = document.querySelector(".game .st");
        return el ? el.textContent : "(no card status)";
    });
    if (!booted) {
        console.error("SMOKE FAIL: the engine's provenance line never appeared");
        console.error("card status: " + status);
        console.error(text.split("\n").join("\n"));
    } else if (updates !== "updates-offscreen") {
        console.error(`SMOKE FAIL: the started game froze offscreen (${updates})`);
    } else if (!placement.ok) {
        console.error(`SMOKE FAIL: the game's canvas is not in its card's rect - ${placement.why}`);
        console.error("placement: " + JSON.stringify(placement));
    } else if (expect && flavor !== expect) {
        console.error(`SMOKE FAIL: expected the ${expect} flavor, got ${flavor}`);
    } else {
        console.log(`SMOKE OK: ${game} booted on ${flavor}, keeps updating offscreen, `
                  + `and paints into its card's canvas (${placement.box[0]}x${placement.box[1]})`);
        verdict = 0;
    }
} catch (e) {
    console.error("SMOKE FAIL: " + (e && e.message ? e.message : e));
} finally {
    await browser.close();
    server.close();
}
process.exit(verdict);
