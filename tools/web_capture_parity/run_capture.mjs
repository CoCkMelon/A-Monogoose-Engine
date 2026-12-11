#!/usr/bin/env node
/*
  tools/web_capture_parity/run_capture.mjs - drive ONE capture (W3c.2c).

  Serves a runtime directory over HTTP, opens host.html in headless
  Chromium, lets the reactor run its shot flow (AME_SHOT_PPM ->
  AME_SHOT_FRAMES), and pulls the PPM out of the harness's in-memory fs.

    node run_capture.mjs --dir <serve> --wasm <file.wasm> --out shot.ppm \
         [--gpu] [--frames 1] [--timeout 90] [--verbose]

  --gpu arms the REAL WebGPU path (the page talks to navigator.gpu through
  web/webgpu.mjs): headless Chromium needs the WebGPU opt-in and a
  software adapter, so the launch carries --enable-unsafe-webgpu and
  --use-webgpu-adapter=swiftshader. The GL flavor needs neither: WebGL
  under headless Chromium uses SwiftShader behind --enable-unsafe-swiftshader
  (pulled in for both flavors; the GL tier is what the capture compares).

  Exit: 0 the shot landed and was written to --out, non-zero otherwise
  (with the page log printed - a capture that silently vanishes is the
  audit's worst case, so every failure path says what the app logged).

  The browser comes from CHROME_PATH/CHROMIUM_PATH or the usual names on
  PATH; puppeteer-core from tests/web/node_modules, the working tree, or
  PUPPETEER_CORE (a path to the package directory).
*/

import http from "node:http";
import { createReadStream, existsSync, statSync } from "node:fs";
import { readFile, writeFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { execFileSync } from "node:child_process";
import { extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const here = resolve(fileURLToPath(import.meta.url), "..");

const MIME = {
    ".html": "text/html; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".wasm": "application/wasm",
    ".json": "application/json",
    ".png": "image/png",
    ".css": "text/css",
};

function parseArgs(argv) {
    const o = { dir: "build-web", wasm: null, out: "shot.ppm", gpu: false,
                frames: "1", timeout: 90, verbose: false };
    for (let i = 2; i < argv.length; i++) {
        const a = argv[i];
        if (a === "--dir") o.dir = argv[++i];
        else if (a === "--wasm") o.wasm = argv[++i];
        else if (a === "--out") o.out = argv[++i];
        else if (a === "--gpu") o.gpu = true;
        else if (a === "--frames") o.frames = argv[++i];
        else if (a === "--timeout") o.timeout = Number(argv[++i]);
        else if (a === "--verbose") o.verbose = true;
        else { console.error(`run_capture.mjs: unknown argument ${a}`); process.exit(2); }
    }
    if (!o.wasm) { console.error("usage: run_capture.mjs --wasm <file.wasm> [--dir d] [--out f.ppm] [--gpu]"); process.exit(2); }
    return o;
}

function findChrome() {
    for (const name of [process.env.CHROME_PATH, process.env.CHROMIUM_PATH]) {
        if (name && existsSync(name)) return name;
    }
    for (const name of ["chromium", "chromium-browser", "google-chrome", "google-chrome-stable"]) {
        try { return execFileSync("which", [name], { encoding: "utf8" }).trim(); }
        catch { /* next */ }
    }
    return null;
}

function findPuppeteer() {
    const require = createRequire(import.meta.url);
    const candidates = [
        join(here, "..", "..", "tests", "web", "node_modules"),
        resolve(process.cwd(), "node_modules"),
        process.env.PUPPETEER_CORE,
    ].filter(Boolean);
    for (const dir of candidates) {
        try { return require(require.resolve("puppeteer-core", { paths: [dir] })); }
        catch { /* next */ }
    }
    return null;
}

function serve(dir) {
    return new Promise((done) => {
        const server = http.createServer((req, res) => {
            const path = join(dir, decodeURIComponent(req.url.split("?")[0]));
            if (!existsSync(path) || !statSync(path).isFile()) {
                res.writeHead(404).end("not found");
                return;
            }
            res.writeHead(200, { "content-type": MIME[extname(path)] || "application/octet-stream" });
            createReadStream(path).pipe(res);
        });
        server.listen(0, "127.0.0.1", () => done(server));
    });
}

async function main() {
    const o = parseArgs(process.argv);
    const dir = resolve(o.dir);
    const chrome = findChrome();
    if (!chrome) { console.error("FAIL run_capture: no Chromium (set CHROME_PATH)"); return 2; }
    const puppeteer = findPuppeteer();
    if (!puppeteer) { console.error("FAIL run_capture: no puppeteer-core (PUPPETEER_CORE or tests/web/node_modules)"); return 2; }

    const server = await serve(dir);
    /* the orchestrator drops host.html + web/{sdlop,webgpu}.mjs + the
     * reactor into the serve dir (one flat root, no repo paths) */
    const url = `http://127.0.0.1:${server.address().port}/host.html?wasm=${encodeURIComponent(o.wasm)}`;
    const args = ["--no-sandbox", "--disable-dev-shm-usage", "--enable-unsafe-swiftshader"];
    if (o.gpu) {
        /* Headless software WebGPU: the adapter is fine (SwiftShader),
         * and OFFSCREEN work survives - but the device dies at the
         * first CANVAS texture (getCurrentTexture alone poisons the
         * queue: "Instance dropped in popErrorScope"). That is a known
         * headless-Chromium failure across 149/156/160 (measured here;
         * beni #2267, geordi #184), which is why the probe scene
         * renders into an offscreen target and never touches a canvas
         * texture (parity_app.c's header). */
        args.push("--enable-unsafe-webgpu", "--use-webgpu-adapter=swiftshader");
    }

    const browser = await puppeteer.launch({ executablePath: chrome, headless: true, args });
    let verdict = 1;
    let log = [];
    try {
        const page = await browser.newPage();
        page.on("console", (m) => { log.push(m.text()); });
        await page.evaluateOnNewDocument((env) => {
            globalThis.SDLOP_TEST_ENV = env;
        }, { AME_SHOT_PPM: "/shot.ppm", AME_SHOT_FRAMES: o.frames,
             /* the pinned golden recipe (tools/golden_gate.sh): the
              * readback rows are already top-down at the write */
             AME_SHOT_NOFLIP: "1" });
        await page.goto(url, { waitUntil: "load", timeout: o.timeout * 1000 });
        try {
            await page.waitForFunction("window.sdlopTest && window.sdlopTest.done",
                                      { timeout: o.timeout * 1000 });
        } catch (error) {
            /* a run that hangs must still say what it DID: frame count,
             * exit state and whatever the app managed to log */
            const diag = await page.evaluate(() => ({
                frames: globalThis.__sdlop ? globalThis.__sdlop.frameCount : null,
                exitCode: globalThis.__sdlop ? globalThis.__sdlop.exitCode : null,
                files: Object.keys(globalThis.SDLOP_TEST_FS || {}),
                log: (window.sdlopTest && window.sdlopTest.log) || [],
            })).catch(() => null);
            if (diag) {
                console.error(`diagnostics: frames=${diag.frames} hostExit=${diag.exitCode} files=[${diag.files.join(", ")}]`);
                for (const line of diag.log.slice(-30)) console.error(line);
            }
            throw error;
        }
        const result = await page.evaluate(() => {
            /* chunked: one String.fromCharCode spread of a 1.4 MB PPM
             * exceeds the call-stack argument limit */
            const toB64 = (u8) => {
                let s = "";
                for (let i = 0; i < u8.length; i += 0x8000)
                    s += String.fromCharCode.apply(null, u8.subarray(i, i + 0x8000));
                return btoa(s);
            };
            return {
                exitCode: window.sdlopTest.exitCode,
                error: window.sdlopTest.error,
                log: window.sdlopTest.log,
                files: Object.fromEntries(
                    Object.entries(globalThis.SDLOP_TEST_FS || {})
                        .map(([p, u8]) => [p, toB64(u8)])),
            };
        });
        /* the console listener already carries every onLog line (host.html
         * mirrors the log to console) PLUS the WebGL diagnostics that
         * never reach onLog - result.log would only duplicate them */
        if (result.error) throw new Error(`page error: ${result.error}`);
        const b64 = result.files["shot.ppm"] || result.files["/shot.ppm"];
        if (!b64) throw new Error(`the app never wrote shot.ppm (exit ${result.exitCode})`);
        if (result.exitCode !== 0) throw new Error(`the app exited ${result.exitCode}`);
        await writeFile(o.out, Buffer.from(b64, "base64"));
        const head = Buffer.from(b64, "base64").subarray(0, 2).toString("latin1");
        if (head !== "P6") throw new Error(`shot.ppm does not start with P6 (got ${JSON.stringify(head)})`);
        console.log(`PASS run_capture${o.gpu ? " (webgpu)" : " (gl)"}: ${o.out} written (${Buffer.byteLength(Buffer.from(b64, "base64"))} bytes)`);
        verdict = 0;
    } catch (error) {
        console.error(`FAIL run_capture${o.gpu ? " (webgpu)" : " (gl)"}: ${error.message}`);
    } finally {
        if (verdict !== 0 || o.verbose) {
            console.error("--- page log ---");
            for (const line of log) console.error(line);
            console.error("--- end log ---");
        }
        await browser.close();
        server.close();
    }
    return verdict;
}

process.exit(await main());
