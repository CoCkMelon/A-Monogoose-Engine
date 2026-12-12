#!/bin/sh
# web_reactor_build.sh - build the engine + a game + app_web.c as a
# wasm32-wasi reactor against a prepared SDLop work dir.
#
# THE TU ASSEMBLY IS THIS SCRIPT'S ALONE: tools/web_boot_check.sh,
# tools/web_capture_parity_check.sh and web/build.sh (the S6 bundles)
# all call here, so a gate or a bundle can never drift from the others'
# build shape silently. It mirrors web/build.sh's historical glob (its
# exclusions and generated files); the audio TUs are the wasm pair (web
# + dummy) since SDLop has no audio by design. EXACTLY ONE rhi backend
# is linked per flavor (W3c.1): the GL build compiles rhi_gl.c and
# excludes rhi_wgpu.c (the default); gpu turns that around and links
# the WGSL column of the module table (same symbols as the GLSL column
# - one table flavor per binary).
#
# USAGE: web_reactor_build.sh ROOT WORK GL|GPU OUT_WASM TITLE W H 2D|3D
#                            -- SOURCES...
#   ROOT     the repository root
#   WORK     the SDLop work dir (sdlop/ + build-web/libsdlop.a must exist)
#   GL|GPU   which rhi backend to link
#   OUT_WASM the reactor to write
#   TITLE    the window title (AME_WEB_TITLE)
#   W H      the window size (AME_WEB_W/H)
#   2D|3D    the engine dimension (AME_2D / AME_3D)
#   -- SOURCES...  the game TUs (the app + any of its own modules)
#
# REACTOR_EXTRA_EXPORTS (env, optional): extra --export= names for a
# game whose loader UI calls into its wasm. The linker refuses a name
# the module does not define, so they stay per-game on purpose.
set -eu
: "${REACTOR_EXTRA_EXPORTS:=}"

ROOT="$1"; WORK="$2"; FLAVOR="$3"; OUT="$4"; TITLE="$5"
WW="$6"; WH="$7"; DIM="$8"; shift 8
[ "${1:-}" = "--" ] && shift
SOURCES="$*"

SDLOP_SRC="$WORK/sdlop"
BUILD="$WORK/build-web"
# TWO WORK LAYOUTS (sdlop_dist.sh's transports): a built tree has
# build-web/libsdlop.a + sdlop/include; the release-asset unpack has
# lib/libsdlop.a + include/ at its root. The link gets whichever exists.
if [ -f "$BUILD/libsdlop.a" ]; then
    SDLOP_INC="$SDLOP_SRC/include"
    SDLOP_LIB="$BUILD/libsdlop.a"
elif [ -f "$WORK/lib/libsdlop.a" ]; then
    SDLOP_INC="$WORK/include"
    SDLOP_LIB="$WORK/lib/libsdlop.a"
else
    printf 'web_reactor_build: no libsdlop.a under %s\n' "$WORK" >&2
    exit 2
fi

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
    -DAME_"$DIM"=1 -DAME_INPUT_SDL=1 $RHI_DEFS \
    "-DAME_WEB_TITLE=\"$TITLE\"" -DAME_WEB_W="$WW" -DAME_WEB_H="$WH" \
    -Iinclude -Igenerated -Iexternal/stb -Iexternal/khronos \
    -I"$SDLOP_INC" \
    -Wl,--export=ame_set_running -Wl,--export=ame_audio_resume \
    -Wl,--export=ame_web_audio_drain -Wl,--export=ame_web_audio_channels \
    -Wl,--export=malloc -Wl,--export=free \
    $REACTOR_EXTRA_EXPORTS \
    -Wl,-z,stack-size=1048576 -Wl,--strip-debug \
    $ENGINE src/app_web.c $SOURCES \
    "$SDLOP_LIB" -lm -o "$OUT"
echo "built: $OUT"
