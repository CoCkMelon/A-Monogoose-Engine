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
/* the pin must be ARMED or ABSENT, never malformed: a wrapper that
 * mis-passes it used to parse to null and silently skip the flavour
 * check (the class lint: a recorded constant must be compared by code
 * that runs) */
if (rest.includes("--expect") && (expect === undefined || !["webgpu", "gl"].includes(expect))) {
    console.error("--expect needs webgpu|gl, got: " + expect);
    process.exit(2);
}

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
    /* THE DRAW COUNTER, installed before the page runs: a parked app still
     * receives an empty sdlop_web_frame call, so the host's frameCount
     * advances while nothing renders. GL draws are the honest work signal. */
    await page.evaluateOnNewDocument(() => {
        window.__smokeDraws = 0;
        window.__smokeId = "";
        const patch = (proto) => {
            if (!proto) return;
            for (const k of ["drawArrays", "drawElements",
                             "drawArraysInstanced", "drawElementsInstanced"]) {
                const orig = proto[k];
                if (!orig || orig.__smoke) continue;
                const wrapped = function (...a) {
                    if (window.__smokeId && this.canvas && this.canvas.id === window.__smokeId) {
                        window.__smokeDraws++;
                    }
                    return orig.apply(this, a);
                };
                wrapped.__smoke = true;
                proto[k] = wrapped;
            }
        };
        patch(window.WebGL2RenderingContext && WebGL2RenderingContext.prototype);
        patch(window.WebGLRenderingContext && WebGLRenderingContext.prototype);
        /* THIS SMOKE RUNS THE WEBGPU FLAVOR, so the GL patch above never
         * fires. Count the engine's render submits instead: every rendered
         * frame configures its surface pass and calls draw() at least once,
         * while a parked app submits nothing at all. */
        const gp = window.GPUQueue;
        if (gp && gp.prototype) {
            for (const k of ["submit", "writeBuffer"]) {
                const orig = gp.prototype[k];
                if (!orig || orig.__smoke) continue;
                const wrapped = function (...a) {
                    if (window.__smokeId) window.__smokeDraws++;
                    return orig.apply(this, a);
                };
                wrapped.__smoke = true;
                gp.prototype[k] = wrapped;
            }
        }
    });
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
    /* LIVENESS AND PARKING. Two properties, and they pull in opposite
     * directions, so the old "keeps updating offscreen" assertion is no
     * longer the right one: the loader now PARKS an off-screen game on
     * purpose (ame_set_running(0)), because every started game runs its own
     * rAF loop and four of them share one frame budget - the reason the
     * site felt slow next to the SDL3 build.
     *
     * What must hold instead:
     *   IN VIEW      -> it draws (the "frozen black rect" bug stays dead)
     *   OUT OF VIEW  -> it parks, and SAYS so (the engine logs "web: paused")
     *   BACK IN VIEW -> it RESUMES and draws again (parking must not be a
     *                   one-way trap, which is what the old observer's
     *                   boot-time park effectively was)
     *
     * The signal is DRAWS, not the host's frameCount: a parked app still
     * gets an empty sdlop_web_frame call, so frameCount advances while
     * nothing is rendered. Counting GL draws measures the work. */
    let liveness = "not-run";
    if (booted) {
        const draws = async (ms) => {
            await page.evaluate((g) => {
                window.__smokeId = document.querySelector(`.game[data-game="${g}"] canvas`).id;
                window.__smokeDraws = 0;
            }, game);
            await new Promise((r) => setTimeout(r, ms));
            return page.evaluate(() => window.__smokeDraws);
        };
        const cardSel = `.game[data-game="${game}"]`;
        /* 1. IN VIEW: scroll to it and require real drawing */
        await page.evaluate((sel) => document.querySelector(sel).scrollIntoView({ block: "center" }), cardSel);
        await new Promise((r) => setTimeout(r, 1200));
        const inViewDraws = await draws(2000);
        /* 2. OUT OF VIEW: scroll far away, require it to park (no draws) */
        await page.evaluate(() => window.scrollTo(0, 0));
        await page.evaluate((sel) => {
            const c = document.querySelector(sel).querySelector("canvas");
            c.dataset.smokeBelow = "1";
        }, cardSel);
        await new Promise((r) => setTimeout(r, 1800));
        const awayDraws = await draws(2000);
        /* 3. BACK IN VIEW: require it to resume drawing */
        await page.evaluate((sel) => document.querySelector(sel).scrollIntoView({ block: "center" }), cardSel);
        await new Promise((r) => setTimeout(r, 1500));
        const backDraws = await draws(2000);
        const said = log.join("\n");
        liveness = inViewDraws === 0 ? "no-draws-in-view"
                 : awayDraws > 0 ? "not-parked-offscreen"
                 : backDraws === 0 ? "did-not-resume"
                 : "draws-in-view-parks-offscreen-resumes";
        if (liveness !== "draws-in-view-parks-offscreen-resumes") {
            console.error(`  liveness detail: in-view=${inViewDraws} away=${awayDraws} back=${backDraws}` +
                          ` pauseLines=${(said.match(/web: paused/g) || []).length}` +
                          ` resumeLines=${(said.match(/web: resumed/g) || []).length}`);
        }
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

    /* THE BACKING STORE MUST MATCH THE CSS BOX. The build bakes a design
     * size (1280x720); the card lays the canvas out at whatever width the
     * page gives it (346px on a phone). Rendering the design size into a
     * 346px box means the compositor discards three of every four shaded
     * pixels - the whole performance gap against the Emscripten/SDL3 site,
     * measured by running both: OLD tracked its box exactly (346x194 at a
     * 412px viewport), NEW stayed at 1280x720. Guard the invariant: the
     * buffer is within a hair of the CSS box times the device ratio. */
    const scaling = await page.evaluate((g) => {
        const card = document.querySelector(`.game[data-game="${g}"]`);
        const c = card && card.querySelector("canvas");
        if (!c) return { ok: false, why: "no canvas" };
        const r = c.getBoundingClientRect();
        const ratio = (typeof devicePixelRatio === "number" && devicePixelRatio > 0) ? devicePixelRatio : 1;
        const wantW = Math.round(r.width * ratio), wantH = Math.round(r.height * ratio);
        const offW = Math.abs(c.width - wantW), offH = Math.abs(c.height - wantH);
        return { ok: r.width > 0 && offW <= 2 && offH <= 2,
                 why: `buffer ${c.width}x${c.height} vs CSS ${Math.round(r.width)}x${Math.round(r.height)} @${ratio}x`,
                 waste: +((c.width * c.height) / Math.max(wantW * wantH, 1)).toFixed(2) };
    }, game);

    const status = await page.evaluate(() => {
        const el = document.querySelector(".game .st");
        return el ? el.textContent : "(no card status)";
    });
    if (!booted) {
        console.error("SMOKE FAIL: the engine's provenance line never appeared");
        console.error("card status: " + status);
        console.error(text.split("\n").join("\n"));
    } else if (liveness !== "draws-in-view-parks-offscreen-resumes") {
        console.error(`SMOKE FAIL: liveness/parking is wrong (${liveness})`);
    } else if (!scaling.ok) {
        console.error(`SMOKE FAIL: the backing store does not follow the card's box - ${scaling.why}`
                    + ` (${scaling.waste}x the pixels it needs)`);
    } else if (!placement.ok) {
        console.error(`SMOKE FAIL: the game's canvas is not in its card's rect - ${placement.why}`);
        console.error("placement: " + JSON.stringify(placement));
    } else if (expect && flavor !== expect) {
        console.error(`SMOKE FAIL: expected the ${expect} flavor, got ${flavor}`);
    } else {
        console.log(`SMOKE OK: ${game} booted on ${flavor}, paints into its card's canvas `
                  + `(${placement.box[0]}x${placement.box[1]}), draws in view, parks offscreen, resumes`);
        verdict = 0;
    }
} catch (e) {
    console.error("SMOKE FAIL: " + (e && e.message ? e.message : e));
} finally {
    await browser.close();
    server.close();
}
process.exit(verdict);
