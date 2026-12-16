#!/usr/bin/env node
/* Browser runner for the controlled demo/real scheduler experiment. */
import http from 'node:http';
import {createReadStream, existsSync, statSync, writeFileSync} from 'node:fs';
import {resolve, join, extname} from 'node:path';
import {createRequire} from 'node:module';
import {execFileSync} from 'node:child_process';
const root = resolve(process.argv[2] || '.');
const wasm = process.argv[3];
if (!wasm || !existsSync(wasm)) { console.error('usage: node tools/web_audio_stall_run.mjs ROOT PROBE.wasm [results.json]'); process.exit(2); }
const require = createRequire(import.meta.url);
let puppeteer;
try { puppeteer = require(require.resolve('puppeteer-core', {paths: [process.env.PUPPETEER_CORE || join(root,'node_modules')]})); }
catch { console.error('need puppeteer-core; set PUPPETEER_CORE to its node_modules directory'); process.exit(2); }
let chrome = process.env.CHROME_PATH || process.env.CHROMIUM_PATH;
if (!chrome || !existsSync(chrome)) {
    try { chrome = execFileSync('which', ['chromium'], {encoding:'utf8'}).trim(); }
    catch { console.error('need chromium; set CHROME_PATH'); process.exit(2); }
}
const types = {'.mjs':'text/javascript','.js':'text/javascript','.wasm':'application/wasm'};
const server = http.createServer((req,res) => {
    const path = new URL(req.url, 'http://localhost').pathname;
    if (path === '/') { res.writeHead(200, {'content-type':'text/html'}); return res.end('<!doctype html><script type="module" src="/tools/web_audio_stall_page.mjs"></script>'); }
    const file = path === '/probe.wasm' ? resolve(wasm) : resolve(root, '.' + path);
    if ((path !== '/probe.wasm' && !file.startsWith(root + '/')) || !existsSync(file) || !statSync(file).isFile()) return res.writeHead(404).end();
    res.writeHead(200, {'content-type': types[extname(file)] || 'application/octet-stream'});
    createReadStream(file).pipe(res);
});
await new Promise(r => server.listen(0, '127.0.0.1', r));
const browser = await puppeteer.launch({executablePath: chrome, headless: true,
    args: ['--no-sandbox','--disable-dev-shm-usage','--autoplay-policy=no-user-gesture-required']});
const fault = process.env.AUDIO_STALL_INJECT_FAULT || '';
if (!['', 'no-starve', 'mute-graph', 'zero-fill'].includes(fault)) throw new Error('unknown AUDIO_STALL_INJECT_FAULT');
const results = [];
try {
    console.log(`browser=${await browser.version()} node=${process.version} wasm=${wasm} fault=${fault || 'none'}`);
    for (const kind of ['normal','short-stall','long-stall','starved']) {
        const page = await browser.newPage();
        page.on('pageerror', e => console.error('page error:', e));
        await page.goto(`http://127.0.0.1:${server.address().port}/`, {waitUntil:'load'});
        await page.waitForFunction(() => window.probeReady === true, {timeout: 15000});
        const r = await page.evaluate(([k,f]) => window.runAudioExperiment(k,f), [kind,fault]);
        results.push(r);
        console.log(JSON.stringify({case:r.kind, capacityFrames:r.capacityFrames, prefillFrames:r.prefillFrames,
          preEventFillFrames:r.beforeFillFrames, preEventScheduledHorizonMs:r.beforeScheduledHorizonMs,
          eventWallMs:r.observedWallMs, eventAudioMs:r.observedAudioMs, warm:r.warm, event:r.event,
          recovery:r.recovery, eventSilentMs:r.eventSilentMs, eventDrainCalls:r.eventDrainCalls, eventShortDrains:r.eventShortDrains, drains:r.drains, shortDrains:r.shortDrains,
          plannedScheduleGapMs:r.scheduleGapMs, pumpCallbacks:r.pumpEvents.length,
          pumpsByDrainCount:r.pumpEvents.reduce((a,p) => { a[p.drainCalls] = (a[p.drainCalls] || 0) + 1; return a; }, {})}));
        await page.close();
    }
    for (const r of results) {
        if (!(r.capacityFrames > 0 && r.prefillFrames > 0 && r.prefillFrames <= r.capacityFrames) ||
            !Number.isFinite(r.beforeScheduledHorizonMs) || r.fillSamples.length < 1 ||
            r.fillSamples.some(f => f.frames < 0 || f.frames > r.capacityFrames) ||
            r.drainEvents.some(d => d.before < 0 || d.before > r.capacityFrames ||
              d.after < 0 || d.after > r.capacityFrames || d.got < 0 || d.got > d.requested ||
              d.after !== d.before - d.got))
            throw new Error(`${r.kind}: invalid ring occupancy probe`);
        if (r.pumpEvents.length < 10) throw new Error(`${r.kind}: pump instrumentation did not observe callbacks`);
        if (r.warm.toneBlocks < 10 || r.recovery.toneBlocks < 10)
            throw new Error(`${r.kind}: no observed positive tone/control or recovery`);
    }
    const blocked = results.find(r => r.kind === 'long-stall');
    if (blocked.observedWallMs < 200 || blocked.eventDrainCalls !== 0)
        throw new Error('long-stall control was not blocked as intended');
    const starved = results.find(r => r.kind === 'starved');
    if (starved.eventDrainCalls < 1) throw new Error('starvation control did not exercise the drain');
    if (starved.event.silentBlocks < 10 || starved.eventShortDrains < 1)
        throw new Error('starvation control failed to detect silent output and short drain');
    if (process.argv[4]) { writeFileSync(process.argv[4], JSON.stringify(results,null,2)); console.log(`raw trace=${process.argv[4]}`); }
    console.log('PASS: graph-tone positive control, starved-output/short-drain negative control, and recovery observed.');
    console.log('Scope: headless browser graph output, demo feeder + real web sink/scheduler; not speakers, full game, or input-to-sound latency.');
} catch (e) { console.error('FAIL:', e.stack || e); process.exitCode = 1; }
finally { await browser.close(); server.close(); }
