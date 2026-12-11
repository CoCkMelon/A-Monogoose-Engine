#!/bin/sh
# web_reactor_build.sh - build the engine + a game + app_web.c as a
# wasm32-wasi reactor against a prepared SDLop work dir.
#
# THE TU ASSEMBLY IS THIS SCRIPT'S ALONE: tools/web_boot_check.sh and
# tools/web_capture_parity_check.sh both call here, so a gate can never
# drift from the boot gate's build shape silently. It mirrors
# web/build.sh's glob (its exclusions and generated files); the audio
# TUs are the wasm pair (web + dummy) since SDLop has no audio by
# design. EXACTLY ONE rhi backend is linked per flavor (W3c.1): the GL
# build compiles rhi_gl.c and excludes rhi_wgpu.c (the default); gpu
# turns that around and links the WGSL column of the module table (same
# symbols as the GLSL column - one table flavor per binary).
#
# USAGE: web_reactor_build.sh ROOT WORK GL|GPU APP_C OUT_WASM TITLE
#   ROOT     the repository root
#   WORK     the SDLop work dir (sdlop/ + build-web/libsdlop.a must exist)
#   GL|GPU   which rhi backend to link
#   APP_C    the game TU (e.g. examples/line_draw/line_app.c)
#   OUT_WASM the reactor to write
#   TITLE    the window title (AME_WEB_TITLE)
set -eu

ROOT="$1"; WORK="$2"; FLAVOR="$3"; APP_C="$4"; OUT="$5"; TITLE="$6"
SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"

[ -f "$BUILD/libsdlop.a" ] || { printf 'web_reactor_build: no %s\n' "$BUILD/libsdlop.a" >&2; exit 2; }

# zig via the pip module, same shim rule as the other web gates
if ! command -v zig >/dev/null 2>&1; then
    if python3 -c "import ziglang" 2>/dev/null; then
        mkdir -p "$WORK/bin"
        printf '#!/bin/sh\nexec python3 -m ziglang "$@"\n' > "$WORK/bin/zig"
        chmod +x "$WORK/bin/zig"
        PATH="$WORK/bin:$PATH"; export PATH
    else
        printf 'web_reactor_build: no zig (pip install ziglang)\n' >&2
        exit 2
    fi
fi

cd "$ROOT"
if [ "$FLAVOR" = "gpu" ]; then
    RHI_EXCLUDE=rhi_gl.c
    RHI_DEFS="-DSDLOP_WEB=1 -DAME_RHI_WGPU=1"
    SHADER_TABLE="generated/shaders_wgsl_gen.c"
else
    RHI_EXCLUDE=rhi_wgpu.c
    RHI_DEFS=""
    SHADER_TABLE="generated/shaders_gen.c"
fi
ENGINE=""
for _f in src/*.c; do
    _b=${_f#src/}
    case "$_b" in
        app_sdl.c|app_web.c|app_sdlpull.c|app_runtime.c|input_asyncinput.c|\
        dialogue.c|dialogue_yaml.c|audio_backend_sdl3.c|\
        audio_backend_miniaudio.c|\
        "$RHI_EXCLUDE") continue;;
    esac
    ENGINE="$ENGINE $_f"
done
ENGINE="$ENGINE src/internal/toml_private.c"
ENGINE="$ENGINE generated/font_atlas.c generated/font_atlas_dsdf.c \
    generated/font_atlas_hires.c $SHADER_TABLE"

# shellcheck disable=SC2086
zig cc -target wasm32-wasi -mexec-model=reactor -std=gnu2x -O2 \
    -ffp-contract=off -Wall -Wextra -Werror \
    -DAME_2D=1 -DAME_INPUT_SDL=1 $RHI_DEFS \
    "-DAME_WEB_TITLE=\"$TITLE\"" -DAME_WEB_W=800 -DAME_WEB_H=600 \
    -Iinclude -Igenerated -Iexternal/stb -Iexternal/khronos \
    -I"$SDLOP_SRC/include" \
    -Wl,--export=ame_set_running -Wl,--export=ame_audio_resume \
    -Wl,--export=ame_web_audio_drain -Wl,--export=ame_web_audio_channels \
    -Wl,--export=malloc -Wl,--export=free \
    -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    $ENGINE src/app_web.c "$APP_C" \
    "$BUILD/libsdlop.a" -lm -o "$OUT"
echo "built: $OUT"
