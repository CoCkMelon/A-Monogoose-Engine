#!/bin/sh
# web_capture_parity_check.sh - W3c.2c's gate (the e81b62d review's
# demand: "no capture parity claim without real pixels"). The WebGPU
# pivot's whole bet is that rhi_wgpu draws what rhi_gl drew. This gate
# builds the SAME probe scene twice - rhi_gl and rhi_wgpu - boots both
# in a REAL browser on a REAL device, captures frame 0 through the
# ENGINE's own shot flow (the W3c.2b deferred capture on WebGPU: the
# request answers AME_ERR_ASYNC_PENDING, the map lands between rAF
# frames, the poll writes the same bytes the GL one-shot wrote), and
# compares the bytes.
#
# The probe (tools/web_capture_parity/parity_app.c) renders into an
# OFFSCREEN target on purpose: headless Chromium's software WebGPU
# drops the device at the first canvas texture (its header documents
# the measurements and the upstream reports), and offscreen work on the
# same device is what both backends can honestly deliver here. The
# canvas-present path is covered by the boot gates instead.
#
# WHAT A PASS PROVES: the two backends produce byte-identical frames on
# real device pixels, at the pinned frame, through the real shot path.
# A FAIL prints both hashes and the differing pixels - a parity claim
# lives or dies on those numbers.
#
# REQUIRES tools/web_rhi_wgpu_check.sh to have run once (--gpu shares
# its SDLop checkout and pin, exactly like web_boot_check.sh --gpu) and
# tools/web_sdlop_check.sh for the GL tree. Also node, npm, Chromium
# (CHROME_PATH or a usual name on PATH), and network for one
# `npm install puppeteer-core` into the work dir.
#
# USAGE
#   tools/web_capture_parity_check.sh                compare
#   GOLDEN_RECORD=1 tools/web_capture_parity_check.sh   print the numbers
#                                                       (no verdict)
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
GPU_WORK="${AME_SDLOP_GPU_WORK:-/tmp/ame-sdlop-gpu-check}"
GL_WORK="${AME_SDLOP_WORK:-/tmp/ame-sdlop-web-check}"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

command -v node >/dev/null 2>&1 || fail "node is required"
command -v npm >/dev/null 2>&1 || fail "npm is required"
[ -f "$GPU_WORK/build-web/libsdlop.a" ] || \
    fail "no SDLop WebGPU build in $GPU_WORK - run tools/web_rhi_wgpu_check.sh first"
[ -f "$GL_WORK/build-web/libsdlop.a" ] || \
    fail "no SDLop GL build in $GL_WORK - run tools/web_sdlop_check.sh first"

say "build the probe reactor, GL flavor"
sh "$ROOT/tools/web_reactor_build.sh" "$ROOT" "$GL_WORK" gl \
    "$GL_WORK/ame_parity.wasm" "Capture Parity - ame-next" 800 600 2D \
    -- tools/web_capture_parity/parity_app.c
say "build the probe reactor, --gpu flavor"
sh "$ROOT/tools/web_reactor_build.sh" "$ROOT" "$GPU_WORK" gpu \
    "$GPU_WORK/ame_parity.wasm" "Capture Parity - ame-next" 800 600 2D \
    -- tools/web_capture_parity/parity_app.c

# puppeteer-core once, into the work dir (the lockfile-free install is
# SDLop's own practice in tests/web; kept out of the repo tree on purpose)
NODE_MODULES="${GPU_WORK}/parity-node/node_modules"
if [ ! -d "$NODE_MODULES/puppeteer-core" ]; then
    say "npm install puppeteer-core (one-time, into ${GPU_WORK}/parity-node)"
    mkdir -p "${GPU_WORK}/parity-node"
    ( cd "${GPU_WORK}/parity-node" && npm install --silent --no-audit --no-fund puppeteer-core )
fi
PUPPETEER_CORE="$NODE_MODULES/puppeteer-core"
export PUPPETEER_CORE

# stage one serve dir per flavor: host.html + the runtime + the reactor.
# THE RUNTIME COMES FROM THE PINNED BUILD'S OWN web/ copies (sdlop.mjs,
# webgpu.mjs) - the same files the node gates boot - so what runs in the
# browser is what the pin says, not a second checkout that could drift.
stage() { # $1=work dir $2=serve dir
    _build="$1/build-web"
    _serve="$2"
    rm -rf "$_serve"
    mkdir -p "$_serve/web"
    cp "$ROOT/tools/web_capture_parity/host.html" "$_serve/"
    # the WHOLE runtime dir: sdlop.mjs pulls sibling modules
    # (gl_handles.mjs, webgl_glue.mjs, webgpu.mjs, ...) - cherry-picking
    # two names 404s at the first sub-import
    cp "$_build/web/"*.mjs "$_serve/web/"
    cp "$1/ame_parity.wasm" "$_serve/app.wasm"
}

capture() { # $1=work dir $2=serve dir $3=out ppm $4=extra flag
    stage "$1" "$2"
    ( cd "$2" && node "$ROOT/tools/web_capture_parity/run_capture.mjs" \
        --dir "$2" --wasm app.wasm --out "$3" $4 )
}

say "capture the GL flavor (real WebGL 2)"
capture "$GL_WORK" "$GL_WORK/parity-serve" "$GL_WORK/parity_gl.ppm" ""
say "capture the --gpu flavor (real navigator.gpu)"
capture "$GPU_WORK" "$GPU_WORK/parity-serve" "$GPU_WORK/parity_wgpu.ppm" "--gpu"

GL_PPM="$GL_WORK/parity_gl.ppm"
GPU_PPM="$GPU_WORK/parity_wgpu.ppm"

say "compare"
python3 - "$GL_PPM" "$GPU_PPM" "${GOLDEN_RECORD:-0}" <<'PY'
import hashlib, sys

def load(path):
    data = open(path, "rb").read()
    # P6\n<w> <h>\n255\n - the engine's own writer (capture_shot.c), no comments
    assert data[:2] == b"P6", f"{path}: not a P6 PPM"
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]

gl_path, gpu_path, record = sys.argv[1], sys.argv[2], sys.argv[3] == "1"
gw, gh, g = load(gl_path)
uw, uh, u = load(gpu_path)
print(f"  gl:   {gw}x{gh}  {len(g)} bytes  md5 {hashlib.md5(g).hexdigest()}")
print(f"  wgpu: {uw}x{uh}  {len(u)} bytes  md5 {hashlib.md5(u).hexdigest()}")
if (gw, gh) != (uw, uh):
    print(f"::error::size mismatch: {gw}x{gh} vs {uw}x{uh}")
    sys.exit(1)
if record:
    sys.exit(0)
if g == u:
    print(f"capture parity: OK (byte-identical frames, {gw}x{gh})")
    sys.exit(0)
diffs = [(i // 3, i % 3, g[i], u[i]) for i in range(min(len(g), len(u))) if g[i] != u[i]]
maxdelta = max(abs(a - b) for _, _, a, b in diffs)
pixels = sorted({i for i, _, _, _ in diffs})
print(f"  differing bytes: {len(diffs)} of {len(g)}  differing pixels: {len(pixels)} of {gw*gh}")
print(f"  max channel delta: {maxdelta}")
for i, ch, a, b in diffs[:12]:
    print(f"    px({i % gw},{i // gw}) ch{ch}: gl={a} wgpu={b}")
print(f"::error::capture parity FAILED: the backends disagree on {len(pixels)} pixel(s)")
sys.exit(1)
PY

printf '\nweb capture parity check: OK (GL and WebGPU, real device pixels, byte-identical)\n'
