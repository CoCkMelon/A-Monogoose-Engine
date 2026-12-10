#!/bin/sh
# sdlop_platform_check.sh - build and CONSUME the sdlop platform backend.
#
# WHY THIS EXISTS.
#
# AME_WITH_PLATFORM_BACKEND=sdlop (#238) selects a different windowing/input
# library - SDLop, a lean SDL3-compatible implementation - instead of stock
# SDL3. Until this file existed, NOTHING in CI ever built that configuration:
# the option was validated by hand, on one machine, with a prefix that existed
# only in that sandbox. A build switch that no CI job exercises is a switch
# that rots, and the failure it hides is the worst kind - it appears at the
# user's link step, not at ours.
#
# The gap had three parts, and this gate closes all three:
#
#   1. THE BUILD. Does the engine actually compile and LINK against
#      libsdlop.a? SDLop implements windowing and input only, so the engine's
#      audio has to come from somewhere else (miniaudio) - and a configure
#      that accepts the pair but a link that cannot find a symbol is the
#      whole failure mode this job exists to catch.
#
#   2. THE TESTS. Does the SUITE pass with the other windowing library?
#      The platform backend is not a cosmetic choice: it changes which
#      implementation of SDL_CreateWindow / SDL_PollEvent the engine talks
#      to. A suite that only ever ran against stock SDL3 says nothing about
#      SDLop.
#
#   3. THE CONSUMPTION. Does a DOWNSTREAM project still build against the
#      INSTALLED package? This is the part that was easiest to get wrong and
#      the easiest to skip: the export set has to carry the SDLop archive
#      with it, and a build-tree-only check would not notice if it did not.
#      #238 deliberately does NOT use an IMPORTED target for this (an
#      imported target is not exported, so ameTargets.cmake would record a
#      bare "-lame_sdlop" with no -L and a downstream find_package(ame)
#      could not link) - it uses an INTERFACE target with BUILD/INSTALL
#      interfaces, and this gate is what proves that works.
#
# WHAT IT ASSERTS, AND WHY EACH ASSERTION IS THERE:
#
#   - the engine links SDLop and NOT stock SDL3: `ldd` must show no
#     libSDL3.so, and every SDL_* symbol must be DEFINED (resolved from the
#     static archive) rather than UNDEFINED (left to a shared library).
#     A build that silently fell back to stock SDL3 would satisfy "the
#     engine builds" while testing nothing this job claims to test.
#   - the consumer's link line names the INSTALLED libame_sdlop.a, by full
#     path: that is the whole point of the INSTALL_INTERFACE. A link line
#     that resolved the symbol from the build tree would pass while the
#     installed package stayed broken.
#   - the consumer RUNS headlessly and exits 0: a package that configures,
#     compiles and links but cannot start is not a package.
#
# REPRODUCIBILITY. SDLop is pinned by COMMIT SHA, not by branch: it is a live
# upstream that changes under us, and a branch pin would make this gate test
# a different library on every run. The configure output additionally records
# the archive's own sha256 and the version its headers claim (#238), so a run
# says exactly which library it proved something about.
#
# REQUIREMENTS (Linux): a compiler, cmake, ninja, git, and the SDLop build
# dependencies: libwayland-dev, wayland-protocols, libxkbcommon-dev,
# libgbm-dev, libdrm-dev, libegl1-mesa-dev, libx11-dev, libxext-dev.
set -eu

ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
cd "$ROOT"

SDLOP_REPO="https://github.com/SodoMita/SDLop.git"
# The pin is NOT typed here: tools/sdlop_pin.sh is the only copy (see its
# header for why five copies drifted). SDLOP_SHA=... still overrides, for
# pointing a gate at a candidate pin by hand.
SDLOP_SHA="${SDLOP_SHA:-$(sh "$ROOT/tools/sdlop_pin.sh")}"

WORK="${AME_SDLOP_WORK:-${TMPDIR:-/tmp}/ame-sdlop-check}"
SDLOP_SRC="$WORK/sdlop"
SDLOP_BUILD="$WORK/sdlop-build"
PREFIX="$WORK/sdlop-prefix"
AME_BUILD="$WORK/ame-build"
STAGE="$WORK/ame-stage"
CONSUMER="$WORK/consumer"

say() { printf '\n=== %s ===\n' "$1"; }
fail() { printf '\n::error::%s\n' "$1" >&2; exit 1; }

# clang-19 is the compiler every other job in ci.yml uses, and this project's
# warning set is clang-oriented (C23, -Werror). Use it when it is there, so
# this gate proves the same thing CI proves; fall back to the default
# compiler so the gate still runs on a machine without it.
CC_BIN=""
if command -v clang-19 >/dev/null 2>&1; then
    CC_BIN="-DCMAKE_C_COMPILER=clang-19"
fi

# ---------------------------------------------------------------------------
say "SDLop from source ($SDLOP_SHA)"
# ---------------------------------------------------------------------------
# SDLop has no release tags, so the commit SHA is the pin. Fetching the SHA
# directly (rather than cloning a branch) is what makes the pin real: a
# branch would move under us and this gate would silently start testing a
# different library.
if [ ! -d "$SDLOP_SRC/.git" ]; then
    rm -rf "$SDLOP_SRC"
    mkdir -p "$SDLOP_SRC"
    git init -q "$SDLOP_SRC"
    git -C "$SDLOP_SRC" remote add origin "$SDLOP_REPO"
    git -C "$SDLOP_SRC" fetch -q --depth 1 origin "$SDLOP_SHA"
    git -C "$SDLOP_SRC" checkout -q FETCH_HEAD
fi
got="$(git -C "$SDLOP_SRC" rev-parse HEAD)"
[ "$got" = "$SDLOP_SHA" ] || fail "SDLop checkout is $got, expected $SDLOP_SHA"

rm -rf "$SDLOP_BUILD" "$PREFIX"

# SDLop ships no install() rules, so the prefix is assembled here. The layout
# is the one AME_SDLOP_ROOT documents: lib/libsdlop.a and include/SDL3/.
# The headers are SDLop's own copies of the SDL 3.4.20 public headers, which
# is what makes unmodified SDL3 source compile against it.
if [ -n "${AME_SDLOP_DIST:-}" ]; then
    # SDLop's own CI built this commit (tools/sdlop_dist.sh verified the
    # BUILD_INFO commit against the pin before this ran). Same prefix layout,
    # no compile: the library and headers are the dev package upstream ships.
    built="$(sed -n 's/^commit: *//p' "$AME_SDLOP_DIST/BUILD_INFO.txt" | head -1)"
    echo "prefix: SDLop's own CI build of $built (no compile here)"
    mkdir -p "$PREFIX/lib" "$PREFIX/include"
    cp "$AME_SDLOP_DIST/lib/libsdlop.a" "$PREFIX/lib/libsdlop.a"
    cp -r "$AME_SDLOP_DIST/include/." "$PREFIX/include/"
else
    cmake -S "$SDLOP_SRC" -B "$SDLOP_BUILD" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        $CC_BIN \
        -DSDLop_BUILD_TESTS=OFF \
        -DSDLop_BUILD_EXAMPLES=OFF \
        -DSDLop_BUILD_BENCHMARKS=OFF \
        -DSDLop_BUILD_TOOLS=OFF
    cmake --build "$SDLOP_BUILD"
    mkdir -p "$PREFIX/lib" "$PREFIX/include"
    cp "$SDLOP_BUILD/libsdlop.a" "$PREFIX/lib/libsdlop.a"
    cp -r "$SDLOP_SRC/include/SDL3" "$PREFIX/include/"
fi
[ -f "$SDLOP_SRC/LICENSE" ] && cp "$SDLOP_SRC/LICENSE" "$PREFIX/LICENSE"
[ -f "$PREFIX/lib/libsdlop.a" ] || fail "SDLop produced no libsdlop.a"
[ -f "$PREFIX/include/SDL3/SDL.h" ] || fail "SDLop prefix has no include/SDL3/SDL.h"
say "SDLop prefix"
ls -l "$PREFIX/lib/libsdlop.a"
sha256sum "$PREFIX/lib/libsdlop.a" | cut -c1-24

# ---------------------------------------------------------------------------
say "the prefix's headers are the SDL version this repo expects"
# ---------------------------------------------------------------------------
# SDLop VENDORS its own copy of the SDL3 public headers, and the engine compiles
# against whatever that copy says, so a pin move can change the engine's compile
# environment without changing a line of the engine. Nothing else in this tree
# notices: the gates check that it builds, which it does. So the number is
# asserted here against the pin file, where a bump has to be written down.
VER_H="$PREFIX/include/SDL3/SDL_version.h"
[ -f "$VER_H" ] || fail "the prefix has no include/SDL3/SDL_version.h"
hdr_ver="$(awk '/^#define SDL_(MAJOR|MINOR|MICRO)_VERSION[ \t]/ {print $3}' "$VER_H" \
           | paste -sd. -)"
want_ver="$(sh "$ROOT/tools/sdlop_pin.sh" --sdlver)"
[ "$hdr_ver" = "$want_ver" ] \
    || fail "SDLop's headers claim SDL $hdr_ver, tools/sdlop_pin.sh expects $want_ver - if the pin really moved past a header bump, say so there"
echo "headers claim SDL $hdr_ver (asserted, not just printed)"

# ---------------------------------------------------------------------------
say "engine configured against the sdlop platform backend"
# ---------------------------------------------------------------------------
# AME_WITH_AUDIO_BACKEND=miniaudio is REQUIRED, not optional: SDLop
# implements no audio by design (its README says so), and #238 refuses the
# sdlop+sdl3 pairing at configure time precisely so the contradiction is
# named here instead of surfacing as undefined audio symbols at link time.
rm -rf "$AME_BUILD"
cmake -S "$ROOT" -B "$AME_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    $CC_BIN \
    -DAME_WITH_PLATFORM_BACKEND=sdlop \
    -DAME_SDLOP_ROOT="$PREFIX" \
    -DAME_WITH_AUDIO_BACKEND=miniaudio
cmake --build "$AME_BUILD"

# The engine must be linked against SDLop, NOT against stock SDL3. If the
# switch had silently fallen back to find_package(SDL3), every assertion
# below would pass while testing nothing this job claims to test.
say "the engine links SDLop, not stock SDL3"
for exe in "$AME_BUILD"/examples/*/*; do
    [ -x "$exe" ] && [ -f "$exe" ] || continue
    if ldd "$exe" 2>/dev/null | grep -q 'libSDL3\.so'; then
        fail "$exe links stock libSDL3.so - the sdlop backend did not take effect"
    fi
done
undef="$(nm "$AME_BUILD"/examples/render_targets/render_targets 2>/dev/null \
          | grep -c ' U SDL_' || true)"
[ "${undef:-0}" -eq 0 ] \
    || fail "the engine has $undef undefined SDL_* symbols - SDLop did not supply them"
echo "no stock SDL3 dependency; every SDL_* symbol is resolved from libsdlop.a"

# ---------------------------------------------------------------------------
say "ctest with the sdlop platform backend"
# ---------------------------------------------------------------------------
LIBGL_ALWAYS_SOFTWARE=1 SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
    ctest --test-dir "$AME_BUILD" --output-on-failure

# ---------------------------------------------------------------------------
say "install, then consume the installed package"
# ---------------------------------------------------------------------------
# This is the half that a build-tree-only check cannot do. The installed
# package must carry the SDLop archive with it, and a downstream project
# must be able to find_package(ame) and link against it.
rm -rf "$STAGE"
cmake --install "$AME_BUILD" --prefix "$STAGE"
[ -f "$STAGE/lib/libame_sdlop.a" ] \
    || fail "the install tree has no libame_sdlop.a - the SDLop archive was not installed"
grep -q "ame_sdlop" "$STAGE/lib/cmake/ame/ameTargets.cmake" \
    || fail "ameTargets.cmake does not export the ame_sdlop target"

# The consumer is the template THIS BUILD ships, not a hand-written one:
# it is the same project a user starts from, so it exercises the package
# exactly as the package intends to be used.
rm -rf "$CONSUMER"
cp -r "$STAGE/share/ame/templates/game" "$CONSUMER"
cmake -S "$CONSUMER" -B "$CONSUMER/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$STAGE" \
    || fail "the consumer could not even CONFIGURE against the installed package"
# A link failure here is the defect this half of the gate exists to catch:
# the installed export set points at an archive that is not there, or does not
# carry it at all. Name it, rather than leaving the reader with a raw ninja
# error about a path they have never heard of.
cmake --build "$CONSUMER/build" \
    || fail "the consumer did not LINK against the installed sdlop package - the export set is wrong"

say "the consumer linked the INSTALLED SDLop archive"
grep -q "$STAGE/lib/libame_sdlop.a" "$CONSUMER/build/build.ninja" \
    || fail "the consumer did not link the installed libame_sdlop.a - the export set is wrong"
if grep -q 'libSDL3' "$CONSUMER/build/build.ninja"; then
    fail "the consumer links stock SDL3 - the installed package is not self-contained"
fi
undef="$(nm "$CONSUMER/build/my_ame_game" 2>/dev/null | grep -c ' U SDL_' || true)"
[ "${undef:-0}" -eq 0 ] \
    || fail "the consumer has $undef undefined SDL_* symbols"
echo "the consumer links $STAGE/lib/libame_sdlop.a and no stock SDL3"

say "the consumer RUNS headlessly"
# The consumer is a GAME: its frame loop does not end on its own, so "exits 0"
# is the wrong assertion - it would only ever be true if the app died
# immediately. The house idiom (the linux job's memory_game smoke) is the
# engine-level capture: AME_SHOT_PPM makes the loop step a fixed number of
# frames and then exit, and the capture's existence proves the app BOOTED,
# STEPPED and RENDERED through SDLop - not merely that it linked.
rm -f "$CONSUMER/build/consumer_shot.ppm"
( cd "$CONSUMER/build" && \
  SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
  LIBGL_ALWAYS_SOFTWARE=1 \
  AME_FIXED_FRAME_DT=0.0166667 AME_SEED=1 \
  AME_WINDOW_W=320 AME_WINDOW_H=180 \
  AME_SHOT_PPM=consumer_shot.ppm AME_SHOT_FRAMES=8 AME_SHOT_NOFLIP=1 \
  timeout -s KILL 60 ./my_ame_game ) \
  || fail "the consumer did not run cleanly against the installed sdlop package"
[ -s "$CONSUMER/build/consumer_shot.ppm" ] \
    || fail "the consumer produced no capture - it did not boot and render through SDLop"
# The header, compared as BYTES: the multi-line PPM form is
# "P6\n320 180\n255\n" - 15 bytes here - and a grep over it can never match,
# because grep is line-oriented and those tokens sit on three separate lines.
# (That exact mistake shipped once in this repo's CI and was caught by CI.)
[ "$(head -c 15 "$CONSUMER/build/consumer_shot.ppm")" = "$(printf 'P6\n320 180\n255\n')" ] \
    || fail "the consumer's capture has a malformed PPM header"
echo "the consumer booted, rendered $(
    stat -c%s "$CONSUMER/build/consumer_shot.ppm") bytes through SDLop and exited 0"

printf '\nsdlop platform check: OK (build + %s tests + installed-package consumption)\n' \
    "$(ctest --test-dir "$AME_BUILD" -N 2>/dev/null | sed -n 's/.*Total Tests: //p')"
