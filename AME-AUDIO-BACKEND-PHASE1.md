# #134 Phase 1 - audio backend abstraction: verification record

Review anchor for PR `feature/audio-backend-134`. The implementation
commits were pushed to ame-next-trunk directly (1f9dbb8, 2af26c4, 5d82882,
bb5aabc, 7b6dd06, d40c094, 671047c; toolchain bootstrap d6bcb21). This
file records what was ruled, and what proves it.

## What shipped

    include/ame/audio_backend.h          the whole public surface
    src/internal/audio_backend_impl.h    backend ops contract (private)
    src/audio_backend.c                  dispatcher (one place: which TUs exist)
    src/audio_backend_sdl3.c             legacy device path, moved verbatim
    src/audio_backend_miniaudio.c        submit() -> SPSC ring -> device callback
    src/audio_backend_dummy.c            accept + discard; compiled in EVERY build
    external/miniaudio/                  vendored 0.11.26 + AME-VENDOR.txt
    src/audio.c                          SDL3-OUT: attach/detach are thin wrappers
    src/app_sdl.c                        AME_AUDIO_BACKEND selection + frame pump
    tests/test_audio_backend.c           create/submit/SPSC-stress per backend
    CMakeLists.txt                       AME_WITH_AUDIO_BACKEND=sdl3|miniaudio|dummy
    .github/workflows/ci.yml             audio-backends matrix (criteria 4-7)
    web/build.sh                         web stays on the SDL3 Emscripten port
    docs/audio.txt, docs/env.txt         selection mechanism + AME_AUDIO_BACKEND

## Design rulings (the ones worth reviewing)

1. THE DEVICE IS A SINK. audio_render() is untouched and backend-agnostic;
   the interface moves PCM, never mixing policy. Cost audit: zero abstraction
   in the sample loop - one indirect call per <=1024-frame chunk, and the
   sdl3 path pays one never-taken branch per frame in the pump.
2. sdl3 keeps CALLBACK-PULL, byte-identically. Commands apply at the top of
   each audio_render call, so the callback's chunking is part of the output
   BYTES (test_audio's golden hash pins it). Moved, not rewritten.
3. miniaudio is PUSH: submit() fills a fixed-length SPSC ring, the device
   callback drains it lock-free. The audio.h command-ring ruling applies
   verbatim (length fixed for life; storage freed only after the device
   stops). Underrun = zero-fill (silence), overflow = drop-NEWEST whole
   chunk (submit returns false). A device that will not open falls back to
   miniaudio's null device so the ring still RUNS under CI sanitizers, then
   to a silent handle (CI has no hardware).
4. ABSENCE, NOT STUBS. A backend TU that is not selected is not compiled;
   create() reports AME_ERR_UNSUPPORTED naming AME_WITH_AUDIO_BACKEND.
   dummy compiles always (the CI fallback must never be missing).

## Acceptance criteria - evidence

    1. sdl3 byte-identical          ctest 'audio' golden hash, green on CI
    2. miniaudio plays              test_audio_backend + example smoke, green
    3. dummy discards, mixer runs   same suites, green
    4. ctest with all 3 backends    CI audio-backends matrix (miniaudio,
                                    dummy) + the linux job (sdl3): full
                                    ctest in each
    5. ASan/UBSan clean             ASan build + CI asan job; the SPSC
                                    stress runs a producer thread against
                                    the device callback
    6. no SDL3 headers (miniaudio/dummy builds)
                                    automated gate: the audio TUs' compiler
                                    dep-files must show ZERO SDL3 refs
    7. SPSC ring lock-free          design (atomics only) + TSan job + the
                                    producer-thread stress

Local matrix (clang-19, -Wall -Wextra -Werror): sdl3 full build + ctest
59/60 (mem_net is parallel-load flaky, passes standalone); miniaudio and
dummy variants full build + ctest green; dep-file gate 0 refs in both.

CI run 47325764721 (d40c094): all 16 jobs green, including
  linux (audio backends miniaudio, #134 criteria 4-7)
  linux (audio backends dummy, #134 criteria 4-7)
plus the headless example smoke per backend (memory_game, raymarch_arcade
boot, step and capture with AME_AUDIO_BACKEND=<matrix>).

## Defects CI caught in this work (fixed in-tree)

- drift gate: AME_AUDIO_BACKEND read in src/ but missing from docs/env.txt.
- web build: web/build.sh derives sources from src/*.c and compiled the
  miniaudio TU without the vendor include -> excluded; web audio stays on
  the SDL3 Emscripten port (phase 3/4 concern).
- ci.yml: a plain scalar containing ': ' is invalid YAML - the whole
  workflow failed to load. Names are quoted and parser-validated now.

## What Phase 1 does NOT do (per the issue)

- SDLop / windowing / input decoupling (Phase 2)
- miniaudio on the web target (Phase 3/4)
- Any change to mixing, gain, pan or ray acoustics
