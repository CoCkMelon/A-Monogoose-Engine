# ame-next — one C23 core, 2D+3D, many targets (see docs/spec in the repo wiki
# and docs folded into each module header). Build per build.txt.
cmake_minimum_required(VERSION 3.24)

project(ame_next
    VERSION 0.1.0
    DESCRIPTION "ame-next game engine (C23 core, 2D+3D, SDL3+GL)"
    LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# MSVC's CRT marks the C standard library's own functions - getenv, fopen,
# freopen, sscanf, strcpy - as deprecated, and this project builds with -Werror.
# That turns every ordinary use of the standard library into a hard error on
# Windows and nowhere else.
#
# Silenced ONCE here rather than file by file. The alternative is _dupenv_s /
# fopen_s / sscanf_s variants, which do not exist off Windows, so "fixing" them
# per call site would fork parsing and file handling code per platform to
# satisfy a warning that is not describing a defect: the deprecation is about
# optional bounds-checked replacements, and the call sites use fixed,
# locally-sized buffers.
#
# This is deliberately the narrowest form: it affects the Microsoft CRT's
# deprecation of ITS OWN interfaces and nothing else. -Werror stays on, and the
# engine's own warnings are unaffected. Discovered by switching the native
# Windows job's tests on, which compiled ~140 translation units that had never
# been built with this toolchain before.
if(WIN32)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "build type" FORCE)
endif()

option(AME_BUILD_EXAMPLES "Build examples" ON)
option(AME_BUILD_TESTS    "Build tests"    ON)
option(AME_BUILD_BENCHES  "Build microbenchmarks" ON)
option(AME_ENABLE_ASAN    "ASan/UBSan debug build" OFF)
option(AME_BUILD_ASYNCINPUT_GAME "Build the asyncinput-backend game variant" OFF)
# Compile ame_font from the COMMITTED generated arrays and skip the host font
# bakers (which need FreeType). Implied under a cross build, where the host
# bakers cannot run anyway; this makes it available to a native build that has
# no host FreeType and no need for the bakers - the windows clang CI job, whose
# claim is that the engine sources compile natively, not that the host tools
# build. Opt-in only: a normal desktop build still requires FreeType and still
# re-bakes when a font or a baker changes.
option(AME_FONT_FROM_COMMITTED "Build ame_font from committed arrays; skip host font bakers" OFF)

# Optional deps are genuinely optional FOR THE ENGINE, but a CI job that means
# to test them must not be allowed to skip them silently. Without this gate a
# missing libfyaml / opusfile / opus / libcglm drops whole suites - and drops
# dialogue.c out of the engine sources entirely - while every job still prints
# "100% tests passed". That is issue #15: three of 33 suites had never run in
# CI on any commit. message(STATUS) is an announcement, not a gate; it scrolls
# past in a green run. OFF by default so cross and console builds, where these
# host packages do not exist, are unaffected.
option(AME_REQUIRE_OPTIONAL_DEPS "Fail configure when an optional engine/test dependency is missing" OFF)

# optional system deps, found ONCE before any add_subdirectory (tools
# and tests both gate on these): libfyaml (dialogue), opusfile (opus
# decode, engine), opus (encode, test-asset baker).
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND AND NOT CMAKE_CROSSCOMPILING)
    pkg_check_modules(FYAML QUIET libfyaml)
    pkg_check_modules(OPUSFILE QUIET opusfile)
    pkg_check_modules(OPUS QUIET opus)
endif()

# Every optional dep above is found through pkg-config, so a runner without
# pkg-config would report all of them missing no matter which packages are
# installed - the gate has to cover the finder itself, not just the results.
function(ame_require_dep is_found name hint)
    if(AME_REQUIRE_OPTIONAL_DEPS AND NOT CMAKE_CROSSCOMPILING AND NOT is_found)
        message(FATAL_ERROR "ame: AME_REQUIRE_OPTIONAL_DEPS=ON but ${name} was "
                            "not found. ${hint}")
    endif()
endfunction()
ame_require_dep("${PkgConfig_FOUND}" "pkg-config"
    "install pkg-config: without it libfyaml, opusfile, opus and cglm cannot "
    "be found at all, so this gate would pass while testing nothing")

# ---------------------------------------------------------------------------
# FP behaviour is PINNED for determinism (principles.txt): no fast-math,
# no FP contraction, on every target.
# ---------------------------------------------------------------------------
set(AME_FP_FLAGS "-ffp-contract=off")

# The engine's OWN code is warnings-as-errors. external/ and tools/ are
# exempt (build.txt rule 3 / vendored-code exemption).
set(AME_WARN_FLAGS "-Wall;-Wextra;-Werror")

# ---------------------------------------------------------------------------
# Generated content: the font atlas is baked at BUILD TIME (text.txt) by a
# host tool from assets/fonts/Unifont.otf. tools/ comes before
# the engine libs so ame_font exists for them to link.
# ---------------------------------------------------------------------------
add_subdirectory(tools)

# App target shape: executables everywhere except Android, where the
# SDL activity model loads the game as a SHARED library and calls the
# renamed SDL_main (app_sdl.c's main() becomes the exported entry).
function(ame_add_app name)
    # AME_WITH_*_OFF ABSENCE GATE. An app that needs a component this build
    # does not have is SKIPPED at configure, with a reason - not left to fail
    # at link with "cannot find -lame_comp_render_2d", which says nothing about
    # why the library is missing or what to do. Examples and games declare what
    # they require through AME_APP_NEEDS_COMPONENTS before calling this.
    set(AME_ADD_APP_SKIPPED FALSE PARENT_SCOPE)
    foreach(_need ${AME_APP_NEEDS_COMPONENTS})
        if(_need IN_LIST AME_ABSENT_COMPONENTS)
            message(STATUS "ame: skipping '${name}' - it needs '${_need}', "
                           "which this build has switched OFF "
                           "(AME_WITH_${_need} is OFF)")
            # Signals the CALLING file to stop. A CMake function returns only
            # to its caller, so the rest of that example's CMakeLists (its
            # target_link_libraries, compile options, install rules) would
            # otherwise run against a target that does not exist. Callers
            # guard with: if(AME_ADD_APP_SKIPPED) return() endif()
            set(AME_ADD_APP_SKIPPED TRUE PARENT_SCOPE)
            return()
        endif()
    endforeach()
    if(ANDROID)
        add_library(${name} SHARED ${ARGN})
    else()
        add_executable(${name} ${ARGN})
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Dimension is a BUILD option (build.txt rule 6): the engine lib is
# instantiated once per dimension from the SAME sources. AME_DIM selects the
# default; tests/examples/games link ame_2d or ame_3d explicitly.
# ---------------------------------------------------------------------------
set(AME_DIM "3" CACHE STRING "Default engine dimension for the 'ame' alias: 2 or 3")
if(NOT AME_DIM MATCHES "^[23]$")
    message(FATAL_ERROR "AME_DIM must be 2 or 3")
endif()

file(GLOB AME_ENGINE_SRC CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
# the SDL bootstrap is THIN PER-TARGET glue (input backend is a target
# choice, build.txt rule 7): games compile it themselves via AME_BOOTSTRAP_SRC
list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/app_sdl\.c$")
# the pull bootstrap is the OTHER thin glue (#134 P2): per-target mains
# are never umbrella sources
list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/app_sdlpull\.c$")
# the Emscripten bootstrap is web-only (needs <emscripten/*>, built by
# web/build.sh, never by desktop CMake): keep it out of the glob too
list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/app_web\.c$")
# the WebGPU backend (W3b) needs SDLop's headers (<SDL3/SDLop_webgpu.h>),
# which no desktop or Emscripten build has: it joins ONLY the wasm
# builds that carry SDLop - tools/web_rhi_wgpu_check.sh (the backend
# probe) and tools/web_boot_check.sh --gpu (the app boot) are its gates.
list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/rhi_wgpu\.c$")
# The bootstrap a game compiles (build.txt rule 7) follows the app
# backend choice - selected BELOW, after AME_WITH_APP_BACKEND is parsed
# (a condition on a variable set later in the file is always false: that
# cost one capture-parity hunt). Both bootstraps share app_runtime.c -
# one frame body, so captures match across bootstraps (#134 P2).
set(AME_BOOTSTRAP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/app_sdl.c"
                     "${CMAKE_CURRENT_SOURCE_DIR}/src/app_runtime.c")

# ---------------------------------------------------------------------------
# AME_WITH_*: DECLARING A FACILITY ABSENT ON PURPOSE.
#
# The dialogue rule below was already the right shape and had been for a while:
# an absent system dependency FILTERS the source out of the build, so no target
# is created, nobody can link it, and a program that calls the API still
# COMPILES (the public headers are plain declarations) and then fails at LINK
# with "undefined reference". Nothing is #ifdef'd in the header, nothing is
# stubbed, and the failure names the call the app actually made. principles.txt
# rules out #ifdef soup at call sites; this has none.
#
# That mechanism is now generalised so an app can say "this target has no such
# facility" even when the dependency is present:
#
#     -DAME_WITH_RENDER=OFF   -DAME_WITH_AUDIO=OFF   -DAME_WITH_DIALOGUE=OFF
#
# Each is checked here, once, against AME_COMPONENT_SRC. Absent components get
# their source filtered out like a missing libfyaml, so the whole build - the
# components, the umbrella's interface list, install, and every example - sees
# one consistent truth. This is for PLATFORM ABSENCE (a target with no GL, no
# audio device, no YAML parser), NOT for saving bytes: --gc-sections and the
# link split already answer the bytes question, measured in components.txt.
#
# Deliberately NOT #ifdef guards inside the .c files: a module that is off must
# be ABSENT, not a compiled stub returning a lie. The link error is the point.
set(AME_ABSENT_COMPONENTS "" CACHE STRING
    "components absent from this build (AME_WITH_*=OFF, or a dependency is off)")
set(AME_WITH_COMPONENTS render audio dialogue audio_ray text mesh input prefab
                        app_platform
                        particles tilemap obj debug_watch events time camera settings save)
foreach(_c ${AME_WITH_COMPONENTS})
    string(TOUPPER "${_c}" _C)
    set(_opt "AME_WITH_${_C}")
    if(DEFINED ${_opt} AND NOT ${_opt})
        list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/${_c}\\.c$")
        message(STATUS "ame: ${_opt}=OFF - '${_c}' is ABSENT from this build "
                       "(no target; linking it fails loudly)")
        # a component that is gone cannot be an example's dependency either
        list(APPEND AME_ABSENT_COMPONENTS "${_c}")
        # #134's audio backend TUs are NOT src/audio.c, so the filter above left
        # them in the glob: AME_WITH_AUDIO=OFF still tried to compile
        # audio_backend_miniaudio.c, against a vendor include path that only
        # exists when the miniaudio backend is selected. A module that is off
        # must be ABSENT - all of it, not its main file.
        if(_c STREQUAL "audio")
            list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/audio_backend(_sdl3|_dummy|_miniaudio)?\\.c$")
        endif()
    endif()
endforeach()

# ---------------------------------------------------------------------------
# WHICH COMPONENTS ARE ABSENT, DERIVED ONCE.
#
# AME_WITH_<X>=OFF removes X. It must also remove anything that DRAWS THROUGH
# X, or the build ends up with a component that cannot link. That closure is
# computed HERE, at top level, before any target exists and before tests/ and
# examples/ run - one place, one answer, visible to every directory.
#
# The reason this cannot be left to target_link_libraries: an unknown name in a
# link line is NOT an error in CMake. It silently becomes "-lname", so a
# module whose dependency is gone still "builds" and fails much later, in every
# app that pulls it in, with "cannot find -lame_comp_render_2d" - a message
# about a missing file rather than a switched-off module.
set(AME_COMPONENT_LAYERS
    particles:render
    tilemap:render
    debug_watch:render,text
    text:render
    kinematic:geometry
    follow:geometry,camera
    level:geometry)

set(AME_ABSENT_CHANGED TRUE)
while(AME_ABSENT_CHANGED)
    set(AME_ABSENT_CHANGED FALSE)
    foreach(_rule ${AME_COMPONENT_LAYERS})
        string(REPLACE ":" ";" _rule "${_rule}")
        list(GET _rule 0 _layer)
        list(GET _rule 1 _deps)
        string(REPLACE "," ";" _deps "${_deps}")
        if("${_layer}" IN_LIST AME_ABSENT_COMPONENTS)
            continue()
        endif()
        foreach(_d ${_deps})
            if("${_d}" IN_LIST AME_ABSENT_COMPONENTS)
                message(STATUS "ame: '${_layer}' is absent too - it is a LAYER "
                               "on '${_d}', which is switched off")
                list(APPEND AME_ABSENT_COMPONENTS "${_layer}")
                set(AME_ABSENT_CHANGED TRUE)
                break()
            endif()
        endforeach()
    endforeach()
endwhile()
message(STATUS "ame: components ABSENT from this build: "
               "[${AME_ABSENT_COMPONENTS}]")

# ---------------------------------------------------------------------------
# AME_WITH_AUDIO_BACKEND: WHICH DEVICE PATH THE AUDIO COMPONENT SHIPS (#134).
#
#   -DAME_WITH_AUDIO_BACKEND=sdl3      (default) the legacy SDL3 device path;
#                                      miniaudio + dummy compile too, so the
#                                      test can drive every backend
#   -DAME_WITH_AUDIO_BACKEND=miniaudio miniaudio + dummy; the audio component
#                                      includes NO SDL3 header
#   -DAME_WITH_AUDIO_BACKEND=dummy     silent backend only (headless CI)
#
# The dummy backend is in EVERY build: it is the CI fallback and must never be
# absent. A backend TU that is not selected is not compiled at all - the
# dispatcher reports AME_ERR_UNSUPPORTED for its kind (absence, not a stub).
set(AME_WITH_AUDIO_BACKEND "sdl3" CACHE STRING
    "audio device backend: sdl3 (default) | miniaudio | dummy")
set_property(CACHE AME_WITH_AUDIO_BACKEND PROPERTY STRINGS sdl3 miniaudio dummy)
string(TOLOWER "${AME_WITH_AUDIO_BACKEND}" AME_AUDIO_BACKEND_CHOICE)
if(NOT AME_AUDIO_BACKEND_CHOICE MATCHES "^(sdl3|miniaudio|dummy)$")
    message(FATAL_ERROR "ame: AME_WITH_AUDIO_BACKEND=${AME_WITH_AUDIO_BACKEND} "
                        "- expected sdl3, miniaudio or dummy")
endif()
set(AME_AUDIO_BACKEND_SDL3 FALSE)
set(AME_AUDIO_BACKEND_MINIAUDIO FALSE)
if(AME_AUDIO_BACKEND_CHOICE STREQUAL "sdl3")
    set(AME_AUDIO_BACKEND_SDL3 TRUE)
    set(AME_AUDIO_BACKEND_MINIAUDIO TRUE)
elseif(AME_AUDIO_BACKEND_CHOICE STREQUAL "miniaudio")
    set(AME_AUDIO_BACKEND_MINIAUDIO TRUE)
endif()
message(STATUS "ame: audio backend '${AME_AUDIO_BACKEND_CHOICE}' "
               "(sdl3=${AME_AUDIO_BACKEND_SDL3} "
               "miniaudio=${AME_AUDIO_BACKEND_MINIAUDIO} dummy=always)")

# Which windowing/input provider the tree links. The TARGET wiring happens next
# to find_package(SDL3) below; the NAME and its validation live here so the
# audio cross-check can see it (the audio block runs first).
set(AME_WITH_PLATFORM_BACKEND "sdl3" CACHE STRING
    "windowing/input provider: sdl3 (default) | sdlop")
set_property(CACHE AME_WITH_PLATFORM_BACKEND PROPERTY STRINGS sdl3 sdlop)
string(TOLOWER "${AME_WITH_PLATFORM_BACKEND}" AME_PLATFORM_BACKEND_CHOICE)
if(NOT AME_PLATFORM_BACKEND_CHOICE MATCHES "^(sdl3|sdlop)$")
    message(FATAL_ERROR "ame: AME_WITH_PLATFORM_BACKEND=${AME_WITH_PLATFORM_BACKEND}"
                        " - expected sdl3 or sdlop")
endif()

# TWO NAMES, ONE QUESTION - refuse a contradiction rather than pick silently.
# `feature/app-platform-seam` (#134 Phase 2) carries AME_WITH_APP_BACKEND
# (sdl3 | sdlpull | dummy) for which app-platform TU ships; this option chooses
# which windowing/input library is LINKED. They are different axes - the seam
# branch has src/app_sdlpull.c but no way to locate a SDLop prefix, which is what
# AME_SDLOP_ROOT supplies here - so both are legitimate and they will coexist.
#
# But two switches that can disagree is a trap: `-DAME_WITH_APP_BACKEND=sdlpull
# -DAME_WITH_PLATFORM_BACKEND=sdl3` compiles the SDLop pull bootstrap against
# stock SDL3, and it BUILDS. Nothing downstream would say why the window
# behaves unlike either.
#
# This block is inert until that branch lands (the variable simply is not
# defined here), so it cannot break this PR or trunk. When Phase 2 merges, the
# guard is already in place instead of being remembered. Deliberately NOT
# folding the two options into one: renaming an option another branch is
# actively using is its author's call, not a merge-conflict resolution.
if(DEFINED AME_WITH_APP_BACKEND)
    string(TOLOWER "${AME_WITH_APP_BACKEND}" AME_APP_BACKEND_CHOICE_XCHECK)
    # The two switches name the same axis differently on purpose: the app
    # kind is sdlpull (the PULL bootstrap), the platform library is sdlop
    # (the SodoMita/SDLop project). One mapping here - not a string
    # comparison across vocabularies (#251 review).
    set(_expected_platform "${AME_APP_BACKEND_CHOICE_XCHECK}")
    if(AME_APP_BACKEND_CHOICE_XCHECK STREQUAL "sdlpull")
        set(_expected_platform "sdlop")
    endif()
    # 'dummy' ships a headless app TU only and makes no claim about the
    # windowing library, so it cannot contradict this option.
    if(NOT AME_APP_BACKEND_CHOICE_XCHECK STREQUAL "dummy"
       AND NOT _expected_platform STREQUAL AME_PLATFORM_BACKEND_CHOICE)
        message(FATAL_ERROR
            "ame: AME_WITH_APP_BACKEND=${AME_WITH_APP_BACKEND} contradicts "
            "AME_WITH_PLATFORM_BACKEND=${AME_WITH_PLATFORM_BACKEND}.\n"
            "  The app backend selects which platform TU ships; the platform "
            "backend selects which library it links.\n"
            "  They must agree (app sdlpull pairs with platform sdlop; "
            "or use app backend 'dummy').")
    endif()
    message(STATUS "ame: app backend '${AME_APP_BACKEND_CHOICE_XCHECK}' agrees "
                   "with platform backend '${AME_PLATFORM_BACKEND_CHOICE}'")
endif()

# SDLop implements no audio (README: out of scope by design), so the pairing is
# wrong by construction - refuse it here instead of failing at link time with
# undefined audio symbols.
if(AME_PLATFORM_BACKEND_CHOICE STREQUAL "sdlop" AND AME_AUDIO_BACKEND_SDL3)
    message(FATAL_ERROR "ame: AME_WITH_PLATFORM_BACKEND=sdlop cannot use the sdl3 "
                        "audio backend (SDLop has no audio). Pass "
                        "-DAME_WITH_AUDIO_BACKEND=miniaudio (or dummy).")
endif()

# miniaudio vendor lib (external/miniaudio, see AME-VENDOR.txt): ONE static
# library with stock flags - vendored code is not held to the engine's
# warning set - shared by both dimension builds (it is dimension-agnostic C,
# so the per-dimension component rule costs nothing here).
set(AME_MINIAUDIO_TARGET "")
if(AME_AUDIO_BACKEND_MINIAUDIO)
    add_library(ame_miniaudio STATIC external/miniaudio/miniaudio.c)
    # BUILD/INSTALL split: the exported ameTargets must carry an install
    # location for the vendored header, never this checkout's absolute path
    target_include_directories(ame_miniaudio PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/external/miniaudio>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/ame/miniaudio>)
    set_target_properties(ame_miniaudio PROPERTIES EXPORT_NAME miniaudio)
    set(AME_MINIAUDIO_TARGET ame_miniaudio)
    if(APPLE)
        target_link_libraries(ame_miniaudio PUBLIC
            "-framework CoreAudio" "-framework AudioToolbox")
    elseif(UNIX)
        find_package(Threads REQUIRED)
        target_link_libraries(ame_miniaudio PUBLIC
            Threads::Threads ${CMAKE_DL_LIBS})
    endif()
    if(AME_ENABLE_ASAN)
        target_compile_options(ame_miniaudio PUBLIC
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ame_miniaudio PUBLIC -fsanitize=address,undefined)
    endif()
endif()

# dialogue needs libfyaml (dialogue.txt; system package OK) for the YAML
# LOADER only. Without it the engine still builds - the loader
# (dialogue_yaml.c) drops out and the loader test skips; the zero-dep
# walker (dialogue.c) stays in every configuration.

if(FYAML_FOUND)
    message(STATUS "ame: libfyaml ${FYAML_VERSION} - dialogue loader enabled")
else()
    message(STATUS "ame: libfyaml NOT found - dialogue YAML LOADER disabled "
                   "(install libfyaml-dev); walker + dlg2c-baked scenes still build")
    # walker/loader split: only the libfyaml LOADER drops out. The
    # zero-dep walker (dialogue.c) stays, so dlg2c-baked scenes still
    # link and run where libfyaml does not (armeabi-v7a, wasm).
    list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/dialogue_yaml\\.c$")
endif()
ame_require_dep("${FYAML_FOUND}" "libfyaml"
    "apt install libfyaml-dev: enables the dialogue YAML LOADER "
    "(dialogue_yaml.c; the walker dialogue.c always builds) and test_dialogue")

# ---------------------------------------------------------------------------
# COMPONENTS (Allegro model): a game links only what it uses.
#
# The engine used to be ONE archive per dimension built from a glob of every
# src/*.c, which makes every subsystem non-optional: a tool that wants geometry
# and nothing else still drags in the renderer, SDL's audio device path and the
# text atlas. Optionality here is a LINK property, not a compile switch -
# #ifdef soup in every caller is what principles.txt rules out - so each
# subsystem becomes its own archive and ame_2d/ame_3d remain the umbrella that
# links all of them.
#
# PER DIMENSION, even for the dimension-agnostic modules (audio, events, text):
# ame.h REQUIRES exactly one of AME_2D/AME_3D in every translation unit, so a
# component must be compiled inside a dimension like everything else. This costs
# nothing - the engine already compiles each source once per dimension - and it
# means a component that later grows dim-dependent code keeps working.
#
# A component is created only when its source is in AME_ENGINE_SRC, so the
# libfyaml-absent case (dialogue.c filtered out) keeps working: no source, no
# target, and asking for a missing one fails loudly instead of linking an empty
# archive.
#
# components.txt records the dependency rules; a component declares its own
# links below rather than inheriting the umbrella's.
# ---------------------------------------------------------------------------
# AME_CORE_SRC: the substrate every component sits on - the diagnostic slot and
# the file reader. Not a "feature" a game opts into, so it is always built and
# every component links it. Carved out FIRST because the audio slice proved
# both are needed the moment audio leaves the umbrella (undefined ame_set_errorf
# / ame_fs_fopen in a game that linked audio alone).
set(AME_CORE_SRC error fs)
# ---------------------------------------------------------------------------
# AME_WITH_APP_BACKEND: which PLATFORM path the app layer ships (#134 P2).
# The audio option's twin: sdl3 (default) | sdlpull | dummy. The dummy TU is
# in every build (headless fallback), sdl3/sdlpull TUs follow the choice, and
# a kind this build lacks fails create() with AME_ERR_UNSUPPORTED naming
# the option - absence, not stubs.
set(AME_WITH_APP_BACKEND "sdl3" CACHE STRING
    "app platform backend: sdl3 (default) | sdlpull | dummy")
set_property(CACHE AME_WITH_APP_BACKEND PROPERTY STRINGS sdl3 sdlpull dummy)
string(TOLOWER "${AME_WITH_APP_BACKEND}" AME_APP_BACKEND_CHOICE)
if(NOT AME_APP_BACKEND_CHOICE MATCHES "^(sdl3|sdlpull|dummy)$")
    message(FATAL_ERROR "ame: AME_WITH_APP_BACKEND=${AME_WITH_APP_BACKEND} "
                        "- expected sdl3, sdlpull or dummy")
endif()
set(AME_APP_BACKEND_SDL3 FALSE)
set(AME_APP_BACKEND_SDLPULL FALSE)
if(AME_APP_BACKEND_CHOICE STREQUAL "sdl3")
    set(AME_APP_BACKEND_SDL3 TRUE)
elseif(AME_APP_BACKEND_CHOICE STREQUAL "sdlpull")
    set(AME_APP_BACKEND_SDLPULL TRUE)
endif()
message(STATUS "ame: app backend '${AME_APP_BACKEND_CHOICE}' "
               "(sdl3=${AME_APP_BACKEND_SDL3} "
               "sdlpull=${AME_APP_BACKEND_SDLPULL} dummy=always)")

# The bootstrap swap lives HERE, after the parse - a condition on a
# variable defined later is always false (the review caught it; the
# capture-parity hunt before was the same bug's cost).
if(AME_APP_BACKEND_SDLPULL)
    set(AME_BOOTSTRAP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/app_sdlpull.c"
                         "${CMAKE_CURRENT_SOURCE_DIR}/src/app_runtime.c")
endif()

# The bootstrap selection needs the parsed choice (see the AME_BOOTSTRAP_SRC
# note above): sdlpull builds compile the PULL bootstrap, everything else the
# SDL main-callback one.
if(AME_APP_BACKEND_CHOICE STREQUAL "sdlpull")
    set(AME_BOOTSTRAP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/app_sdlpull.c"
                         "${CMAKE_CURRENT_SOURCE_DIR}/src/app_runtime.c")
endif()

set(AME_COMPONENT_SRC audio audio_ray geometry kinematic camera follow level render text
                      app_platform
                       time events prefab input input_asyncinput input_sdl
                       app_ime mesh
                       particles tilemap debug_watch dialogue obj settings save
                       net vshadow)

function(ame_component name dim)
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/src/${name}.c")
    list(FIND AME_ENGINE_SRC "${src}" idx)
    if(idx LESS 0)
        return()  # not in this build (optional dep missing, or filtered)
    endif()
    set(tgt ame_comp_${name}_${dim}d)
    add_library(${tgt} STATIC ${src})
    target_include_directories(${tgt} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_options(${tgt} PRIVATE ${AME_WARN_FLAGS} ${AME_FP_FLAGS})
    target_compile_definitions(${tgt} PUBLIC AME_${dim}D=1)
    # SDL3 is the app shell's dependency, not a component's (#134): the audio
    # component keeps it only when the sdl3 backend is in the build. A
    # miniaudio/dummy build then compiles NO SDL3 header from audio at all.
    if(NOT (("${name}" STREQUAL "audio" AND NOT AME_AUDIO_BACKEND_SDL3)
            OR ("${name}" STREQUAL "app_platform" AND NOT AME_APP_BACKEND_SDL3)))
        target_link_libraries(${tgt} PUBLIC ${AME_SDL3_LINK})
    endif()
    if(UNIX AND NOT APPLE)
        target_link_libraries(${tgt} PUBLIC m)
    endif()
    if(AME_ENABLE_ASAN)
        target_compile_options(${tgt} PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${tgt} PUBLIC -fsanitize=address,undefined)
    endif()
    add_library(ame::${name}_${dim}d ALIAS ${tgt})
    set_target_properties(${tgt} PROPERTIES EXPORT_NAME ${name}_${dim}d)
endfunction()

# ame_component_available(<name> <dim> <out>)
#
# TRUE when <name> will be built in this configuration. The answer comes from
# the closure computed at the top of this file (AME_ABSENT_COMPONENTS), which
# already accounts for AME_WITH_<name>=OFF and for any dependency it draws
# through. Callers check this BEFORE ame_component(), so an impossible
# component is never created at all.
function(ame_component_available name dim out)
    if("${name}" IN_LIST AME_ABSENT_COMPONENTS)
        set(${out} FALSE PARENT_SCOPE)
        return()
    endif()
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/src/${name}.c")
    list(FIND AME_ENGINE_SRC "${src}" idx)
    if(idx LESS 0)
        set(${out} FALSE PARENT_SCOPE)
        return()
    endif()
    set(${out} TRUE PARENT_SCOPE)
endfunction()

function(ame_core_lib dim)
    set(srcs "")
    foreach(c ${AME_CORE_SRC})
        set(f "${CMAKE_CURRENT_SOURCE_DIR}/src/${c}.c")
        list(FIND AME_ENGINE_SRC "${f}" idx)
        if(idx GREATER -1)
            list(APPEND srcs "${f}")
        endif()
    endforeach()
    if(NOT srcs)
        return()
    endif()
    set(tgt ame_core_${dim}d)
    add_library(${tgt} STATIC ${srcs})
    target_include_directories(${tgt} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_options(${tgt} PRIVATE ${AME_WARN_FLAGS} ${AME_FP_FLAGS})
    target_compile_definitions(${tgt} PUBLIC AME_${dim}D=1)
    target_link_libraries(${tgt} PUBLIC ${AME_SDL3_LINK})
    if(UNIX AND NOT APPLE)
        target_link_libraries(${tgt} PUBLIC m)
    endif()
    if(AME_ENABLE_ASAN)
        target_compile_options(${tgt} PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${tgt} PUBLIC -fsanitize=address,undefined)
    endif()
    add_library(ame::core_${dim}d ALIAS ${tgt})
    set_target_properties(${tgt} PROPERTIES EXPORT_NAME core_${dim}d)
endfunction()

function(ame_components_for dim)
    # Settings embeds its private parser in the component archive so installed
    # and component-only consumers do not need a separate parser target.
    ame_component(settings ${dim})
    if(TARGET ame_comp_settings_${dim}d)
        target_sources(ame_comp_settings_${dim}d PRIVATE src/internal/toml_private.c)
        target_link_libraries(ame_comp_settings_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    ame_component(save ${dim})
    if(TARGET ame_comp_save_${dim}d)
        target_sources(ame_comp_save_${dim}d PRIVATE src/internal/toml_private.c)
        target_link_libraries(ame_comp_save_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # audio: the device + command ring + decode. Self-contained except fs.
    ame_component(audio ${dim})
    if(TARGET ame_comp_audio_${dim}d)
        target_link_libraries(ame_comp_audio_${dim}d PUBLIC ame_core_${dim}d)
        # audio backends (#134): the dispatcher and the dummy (CI fallback)
        # are in EVERY build; the sdl3/miniaudio TUs follow
        # AME_WITH_AUDIO_BACKEND. A TU that is not selected is not compiled:
        # create() reports AME_ERR_UNSUPPORTED for its kind, never a stub.
        target_sources(ame_comp_audio_${dim}d PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/audio_backend.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/audio_backend_dummy.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/audio_backend_web.c)
        if(AME_AUDIO_BACKEND_SDL3)
            target_sources(ame_comp_audio_${dim}d PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src/audio_backend_sdl3.c)
            target_compile_definitions(ame_comp_audio_${dim}d PRIVATE
                AME_AUDIO_HAVE_SDL3=1)
        endif()
        if(AME_AUDIO_BACKEND_MINIAUDIO)
            target_sources(ame_comp_audio_${dim}d PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src/audio_backend_miniaudio.c)
            target_compile_definitions(ame_comp_audio_${dim}d PRIVATE
                AME_AUDIO_HAVE_MINIAUDIO=1)
            target_link_libraries(ame_comp_audio_${dim}d PRIVATE ame_miniaudio)
        endif()
    endif()
    if(TARGET ame_comp_audio_${dim}d AND OPUSFILE_FOUND)
        target_compile_definitions(ame_comp_audio_${dim}d PRIVATE AME_HAVE_OPUSFILE=1)
        target_include_directories(ame_comp_audio_${dim}d PRIVATE ${OPUSFILE_INCLUDE_DIRS})
        target_link_libraries(ame_comp_audio_${dim}d PRIVATE ${OPUSFILE_LIBRARIES})
    endif()
    # app_platform: the bootstrap seam (#134 Phase 2). Dispatcher + dummy
    # in every build; the sdl3/sdlpull TUs follow AME_WITH_APP_BACKEND, same
    # absence rule as the audio backends above.
    ame_component(app_platform ${dim})
    if(TARGET ame_comp_app_platform_${dim}d)
        target_link_libraries(ame_comp_app_platform_${dim}d PUBLIC
            ame_core_${dim}d)
        # its sdl3/sdlpull TU calls app_event/app_resize: the hook defaults
        # resolve those when the game omits them (src/app_hook_defaults/)
        target_link_libraries(ame_comp_app_platform_${dim}d PRIVATE
            ame_hook_defaults)
        target_sources(ame_comp_app_platform_${dim}d PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/app_platform.c
            ${CMAKE_CURRENT_SOURCE_DIR}/src/app_platform_dummy.c)
        # one TU serves both SDL-window kinds: sdlpull = the same window/GL
        # with a PULL event pump (#134 P2)
        if(AME_APP_BACKEND_SDL3 OR AME_APP_BACKEND_SDLPULL)
            target_sources(ame_comp_app_platform_${dim}d PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src/app_platform_sdl3.c)
        endif()
        if(AME_APP_BACKEND_SDL3)
            target_compile_definitions(ame_comp_app_platform_${dim}d PRIVATE
                AME_APP_HAVE_SDL3=1)
        endif()
        if(AME_APP_BACKEND_SDLPULL)
            target_compile_definitions(ame_comp_app_platform_${dim}d PRIVATE
                AME_APP_HAVE_SDLPULL=1)
        endif()
    endif()
    # geometry: shapes, broadphase, queries. Needs core (its refusals set a
    # diagnostic) and NOTHING else - it does not touch fs, render or input.
    ame_component(geometry ${dim})
    if(TARGET ame_comp_geometry_${dim}d)
        target_link_libraries(ame_comp_geometry_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # kinematic: the S17 character controller. Assembly on geometry's queries
    # (plan-3d-puzzle decision 2), so the edge is geometry and nothing else.
    ame_component_available(kinematic ${dim} _kn_ok)
    if(_kn_ok)
        ame_component(kinematic ${dim})
        target_link_libraries(ame_comp_kinematic_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_geometry_${dim}d)
    endif()
    # camera: validation + the four kind-blind queries. Needs only core.
    ame_component(camera ${dim})
    if(TARGET ame_comp_camera_${dim}d)
        target_link_libraries(ame_comp_camera_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # follow: the S18 third-person spring-arm camera. Assembly on geometry
    # (the SOLID-only occlusion cast) and camera_make (the guarded projection).
    ame_component_available(follow ${dim} _fo_ok)
    if(_fo_ok)
        ame_component(follow ${dim})
        target_link_libraries(ame_comp_follow_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_geometry_${dim}d
                              ame_comp_camera_${dim}d)
    endif()
    # level: the OBJ tier -> world bake (WP6). Core owns obj/prefab.
    ame_component_available(level ${dim} _lv_ok)
    if(_lv_ok)
        ame_component(level ${dim})
        target_link_libraries(ame_comp_level_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_geometry_${dim}d)
    endif()
    # render: 3338 lines, and dependencies only on core + the GL platform.
    # NOTE the ordering this proves: text.c calls rp_* , render.c never calls
    # ame_text_*, so RENDER HAD TO BE CARVED BEFORE TEXT. The plan said the
    # reverse; the include graph said otherwise.
    ame_component(render ${dim})
    if(TARGET ame_comp_render_${dim}d)
        # the GL backend of the renderer's GPU interface (W3a, #241):
        # rhi_gl.c implements rhi.h over GL, and render.c is moving onto
        # it group by group (queries, shaders, uniforms, layouts/buffers/
        # draws done; ~240 GL call sites remain in the core until the
        # texture/target/state/compute groups land - the interface
        # exists, the flip is in progress). target_sources, NOT its own
        # component - rhi_gl is render's BACKEND, so AME_WITH_RENDER=OFF
        # takes it along and nothing may link it apart from the core it
        # serves.
        target_sources(ame_comp_render_${dim}d
            PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/rhi_gl.c)
        # render DOES call camera (camera_world_top_left_y_up, for the
        # y-up/y-down screen-origin path). A grep for "camera_" in render.c
        # missed it; the LINK found it. Recorded so the edge is visible.
        #
        # D12 LIVES HERE NOW, not only on the umbrella: native Windows with
        # LLVM/MSVC ships no Khronos GL headers, so render.c includes the
        # vendored ones, whose "KHR/khrplatform.h" is an ANGLE-bracket include
        # resolved only from -I paths. Leaving this on ame_${dim}d made the
        # windows clang job fail with 'KHR/khrplatform.h' file not found: the
        # carve moved the source out from under the include path that worked.
        if(WIN32 AND NOT MINGW)
            target_include_directories(ame_comp_render_${dim}d PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/external/khronos)
        endif()
        target_link_libraries(ame_comp_render_${dim}d
                              PUBLIC ame_core_${dim}d ame_comp_camera_${dim}d)
        target_link_libraries(ame_comp_render_${dim}d PRIVATE ame_font)
        if(ANDROID)
            target_link_libraries(ame_comp_render_${dim}d PUBLIC GLESv3)
        elseif(APPLE)
            # Same shape as the Android line above, and missing until now.
            # On Apple, render.c takes the AME_GL_DIRECT path and includes
            # <OpenGL/gl3.h>, whose entry points LINK rather than resolve
            # through the runtime loader table (see the __APPLE__ block at the
            # top of render.c, which says in as many words that they "LINK
            # directly against -framework OpenGL" - but nothing was ever
            # adding that framework). Invisible while the macOS job was
            # compile-only, since no link was attempted:
            #   Undefined symbols for architecture arm64:
            #     "_glActiveTexture", referenced from: _rp_init in render.c.o
            # Any app or test that pulled in the renderer on macOS could not
            # link. Found by switching that job's tests on, not by a macOS user.
            find_library(AME_OPENGL_FRAMEWORK OpenGL REQUIRED)
            target_link_libraries(ame_comp_render_${dim}d PUBLIC ${AME_OPENGL_FRAMEWORK})
        endif()
    endif()
    # text: layout + the atlas. Needs core AND render (rp_load_texture,
    # rp_push_quad, rp_set_dsdf_atlas), which is why it is carved AFTER render.
    ame_component(text ${dim})
    if(TARGET ame_comp_text_${dim}d AND NOT TARGET ame_comp_render_${dim}d)
        # text is built ON render (rp_load_texture / rp_push_quad). Letting it
        # into the build would create an archive whose symbols cannot resolve -
        # a link error in somebody else's target. Refuse here and name the
        # pair: "text without render" is not a smaller build, it is a broken
        # one, and the message should say which switch to turn off.
        message(FATAL_ERROR
            "ame: AME_WITH_TEXT is ON but render is ABSENT "
            "(AME_WITH_RENDER=OFF). text is a LAYER on the renderer, not an "
            "alternative to it; add -DAME_WITH_TEXT=OFF as well.")
    endif()
    if(TARGET ame_comp_text_${dim}d)
        target_link_libraries(ame_comp_text_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_render_${dim}d)
        target_link_libraries(ame_comp_text_${dim}d PRIVATE ame_font)
    endif()
    # audio_ray: occlusion. Needs geometry's broadphase - now a REAL component,
    # so it links that instead of the whole umbrella. The umbrella back-link
    # this used to need is gone; if audio_ray grows another dependency the
    # link will say so.
    ame_component(audio_ray ${dim})
    if(TARGET ame_comp_audio_ray_${dim}d)
        target_link_libraries(ame_comp_audio_ray_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_geometry_${dim}d)
    endif()
    # ---- leaf modules: nothing but core (or a single named edge) -----------
    # Every one of these was verified by reading its call sites, and every one
    # is now verified by the LINKER on each build: a missing edge shows up as an
    # undefined reference instead of resolving quietly out of the archive.
    #
    # time: fixed-step accumulator, frame dt. Pure arithmetic, no state deps.
    ame_component(time ${dim})
    if(TARGET ame_comp_time_${dim}d)
        target_link_libraries(ame_comp_time_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # events: the queue. Needs core only. NOTE it does NOT depend on time -
    # timestamps are carried in the event struct, not read from the clock, so
    # an event-only tool does not drag the frame loop in.
    ame_component(events ${dim})
    if(TARGET ame_comp_events_${dim}d)
        target_link_libraries(ame_comp_events_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # net: 1D replicated motion (ranges, playout cursor, measured latency
    # budget). Pure functions over integers and floats - no socket, no clock,
    # no allocation - so it links on its own and is testable without a
    # transport (issue #243). Needs nothing but libm.
    ame_component(net ${dim})
    if(TARGET ame_comp_net_${dim}d)
        target_link_libraries(ame_comp_net_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # prefab: entity assembly + spawn. Needs core only (it reads no files: the
    # caller parses, prefab builds the entities).
    ame_component(prefab ${dim})
    if(TARGET ame_comp_prefab_${dim}d)
        target_link_libraries(ame_comp_prefab_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # app_ime: the IME / text-input adapter (#3). A LEAF: it needs core only
    # (it converts producer units and publishes through one atomic word, and
    # it touches no renderer, no audio and no filesystem). It is a separate
    # component from input because input.c is the DEVICE model - keys,
    # buttons, axes, taps - and the IME is a different surface with a
    # different producer table; keeping them apart also lets a headless
    # tool link the IME without dragging the device registry in.
    ame_component(app_ime ${dim})
    if(TARGET ame_comp_app_ime_${dim}d)
        target_link_libraries(ame_comp_app_ime_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # input: the device model, bindings, edges and axes. The in_on_* entry
    # points live here, which is what lets the SDL bootstrap call input
    # without input calling SDL. It also links app_ime: in_reset() resets
    # the IME too, because a context loss drops the composition and any
    # pending committed text with it.
    ame_component(input ${dim})
    if(TARGET ame_comp_input_${dim}d)
        target_link_libraries(ame_comp_input_${dim}d PUBLIC ame_core_${dim}d)
        # input -> app_ime: in_reset() resets the IME too. The edge is
        # guarded because an unknown name in a link line is NOT an error in
        # CMake - it silently becomes "-l<name>" - so an absent component
        # would fail later with a confusing message instead of here.
        if(TARGET ame_comp_app_ime_${dim}d)
            target_link_libraries(ame_comp_input_${dim}d PUBLIC ame_comp_app_ime_${dim}d)
        endif()
    endif()
    # input_asyncinput: the optional Linux evdev backend. Needs input
    # (in_on_key / in_on_mouse_*), which is a REAL edge now that input is a
    # component. On non-Linux targets the TU compiles empty and asyncinput is
    # not linked so macOS/Windows/Android builds never pull evdev/platform code.
    ame_component(input_asyncinput ${dim})
    # input_sdl (#134 P2): the SDL input adapter, extracted from app_sdl.c
    # so pull-mode backends drive the same translation. Needs core + input.
    ame_component(input_sdl ${dim})
    if(TARGET ame_comp_input_sdl_${dim}d)
        target_link_libraries(ame_comp_input_sdl_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_input_${dim}d)
        target_link_libraries(ame_comp_input_sdl_${dim}d PUBLIC ${AME_SDL3_LINK})
    endif()
    if(TARGET ame_comp_input_asyncinput_${dim}d)
        target_link_libraries(ame_comp_input_asyncinput_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_input_${dim}d)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_compile_definitions(ame_comp_input_asyncinput_${dim}d PRIVATE
                                       AME_INPUT_ASYNCINPUT=1)
            target_include_directories(ame_comp_input_asyncinput_${dim}d PRIVATE
                $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/external/asyncinput/include>)
            if(TARGET asyncinput_static)
                target_link_libraries(ame_comp_input_asyncinput_${dim}d PUBLIC
                                      asyncinput_static)
            endif()
        endif()
    endif()
    # mesh: vertex/index buffers, CPU only - no GL here, the renderer uploads.
    ame_component(mesh ${dim})
    if(TARGET ame_comp_mesh_${dim}d)
        target_link_libraries(ame_comp_mesh_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # vshadow: vertex-projected shadows (the cheap half of the shadow trade,
    # docs/vshadow.txt). CPU only - fills an ame_mesh and a coverage grid, no
    # renderer dependency - so it is a leaf on core like mesh.
    ame_component(vshadow ${dim})
    if(TARGET ame_comp_vshadow_${dim}d)
        target_link_libraries(ame_comp_vshadow_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # obj: the OBJ loader. Needs fs to read the file (the one leaf that does).
    ame_component(obj ${dim})
    if(TARGET ame_comp_obj_${dim}d)
        target_link_libraries(ame_comp_obj_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # particles / tilemap / debug_watch all DRAW, so they need render. Use the
    # dependency helper rather than naming render directly: a bare
    # `target_link_libraries(... ame_comp_render_${dim}d)` on a target that does
    # not exist is NOT an error in CMake - it silently becomes a plain
    # "-lame_comp_render_2d", which then fails at LINK in whatever app uses it,
    # naming neither the module nor the switch. With AME_WITH_RENDER=OFF that
    # was a 28-target failure whose message was "cannot find
    # -lame_comp_render_2d".
    # input_asyncinput depends on input the same way (it is the backend for it)
    # - see the closure at the top: listed there, so the check below is enough.
    ame_component_available(particles ${dim} _pt_ok)
    if(_pt_ok)
        ame_component(particles ${dim})
        target_link_libraries(ame_comp_particles_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_render_${dim}d)
    endif()
    # tilemap: layers, chunking, rp_push_sprite to draw. Needs fs (map load)
    # and render.
    ame_component_available(tilemap ${dim} _tm_ok)
    if(_tm_ok)
        ame_component(tilemap ${dim})
        target_link_libraries(ame_comp_tilemap_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_render_${dim}d)
    endif()
    # debug_watch: the on-screen overlay. Needs render AND text (it draws its
    # own labels through ame_text_draw).
    ame_component_available(debug_watch ${dim} _dw_ok)
    if(_dw_ok)
        ame_component(debug_watch ${dim})
        target_link_libraries(ame_comp_debug_watch_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_render_${dim}d
                              ame_comp_text_${dim}d)
    endif()
    # dialogue: YAML scripts via libfyaml. The ONLY component with a system
    # dependency, and it is PRIVATE - so linking dialogue does not impose
    # -lfyaml on anyone, and a game that does not link it never sees the lib.
    # (Absent libfyaml, ame_component() returns early and there is no target.)
    ame_component(dialogue ${dim})
    if(TARGET ame_comp_dialogue_${dim}d)
        target_link_libraries(ame_comp_dialogue_${dim}d PUBLIC ame_core_${dim}d)
        if(FYAML_FOUND)
            target_include_directories(ame_comp_dialogue_${dim}d PRIVATE
                ${FYAML_INCLUDE_DIRS})
            target_link_libraries(ame_comp_dialogue_${dim}d PRIVATE
                ${FYAML_LIBRARIES})
        endif()
    endif()
endfunction()

function(ame_dim_lib dim)
    # The umbrella no longer carries the component sources: they are compiled
    # once, in their own archives, and linked here. Same total work, but now a
    # game can take one component instead of the lot.
    set(AME_UMBRELLA_SRC ${AME_ENGINE_SRC})
    foreach(c ${AME_COMPONENT_SRC} ${AME_CORE_SRC})
        list(REMOVE_ITEM AME_UMBRELLA_SRC
             "${CMAKE_CURRENT_SOURCE_DIR}/src/${c}.c")
    endforeach()
    # audio_backend*.c (#134) are AUDIO-COMPONENT TUs, not umbrella sources:
    # they need AME_AUDIO_HAVE_* and the miniaudio vendor include, which live
    # on the component - anything else would compile a second, define-less
    # copy and break the EMPTY-umbrella goal state below.
    list(FILTER AME_UMBRELLA_SRC EXCLUDE REGEX
         ".*/audio_backend(_[a-z0-9]+)?\\.c$")
    # same reason, same shape for the app platform seam (#134 Phase 2).
    list(FILTER AME_UMBRELLA_SRC EXCLUDE REGEX
         ".*/app_platform(_[a-z0-9]+)?\\.c$")
    # app_runtime.c is the shared BOOTSTRAP runtime (#134 P2): it belongs
    # to the bootstrap libs and the app fixtures, never the umbrella.
    list(FILTER AME_UMBRELLA_SRC EXCLUDE REGEX ".*/app_runtime\\.c$")
    # app_ime.c is a COMPONENT TU, not an umbrella source, for the same
    # reason: the umbrella's goal state is EMPTY.
    list(FILTER AME_UMBRELLA_SRC EXCLUDE REGEX ".*/app_ime\\.c$")

    # AME_UMBRELLA_SRC is EMPTY at this point, and that is the goal state of
    # the link split, not a mistake: every src/*.c is either a component or
    # core, so the umbrella has nothing of its own left to compile. It is now
    # purely a LAZY LINK AGGREGATE - "ame::2d means everything" - implemented
    # as INTERFACE because a static library with no sources is an error.
    #
    # Consequence worth knowing: the umbrella can no longer carry per-target
    # build machinery of its own (an include path, a compile define). Anything
    # a source needs must live on the component that compiles it - which is the
    # D12 lesson from #69, now enforced by the structure instead of remembered.
    if(NOT AME_UMBRELLA_SRC)
        add_library(ame_${dim}d INTERFACE)
        target_include_directories(ame_${dim}d INTERFACE
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>)
        target_link_libraries(ame_${dim}d INTERFACE ${AME_SDL3_LINK})
        if(ANDROID)
            target_link_libraries(ame_${dim}d INTERFACE GLESv3)
        endif()
        if(UNIX AND NOT APPLE)
            target_link_libraries(ame_${dim}d INTERFACE m)
        endif()
        if(AME_ENABLE_ASAN)
            target_compile_options(ame_${dim}d INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(ame_${dim}d INTERFACE -fsanitize=address,undefined)
        endif()
        add_library(ame::${dim}d ALIAS ame_${dim}d)
        set_target_properties(ame_${dim}d PROPERTIES EXPORT_NAME ${dim}d)
        return()
    endif()

    add_library(ame_${dim}d STATIC ${AME_UMBRELLA_SRC})
    target_include_directories(ame_${dim}d PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    if(WIN32 AND NOT MINGW)
        # D12: native Windows with LLVM/MSVC ships no Khronos GL headers, so
        # render.c includes the ones vendored under external/khronos. That
        # header does "#include <KHR/khrplatform.h>" with ANGLE brackets, which
        # searches the -I paths only; on Linux it resolves from /usr/include, on
        # this runner there is no system KHR directory at all. Add the vendored
        # root to the search path so it resolves from the repo. Guarded to
        # WIN32 AND NOT MINGW so no other target's header resolution changes:
        # Linux, macOS, Android and web keep compiling against the exact
        # headers their own toolchain ships, and MinGW's cross sysroot already
        # has GL/ (that job was always green).
        target_include_directories(ame_${dim}d PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/external/khronos)
    endif()
    target_compile_options(ame_${dim}d PRIVATE ${AME_WARN_FLAGS} ${AME_FP_FLAGS})
    target_compile_definitions(ame_${dim}d PUBLIC AME_${dim}D=1)
    target_link_libraries(ame_${dim}d PUBLIC ${AME_SDL3_LINK})
    target_link_libraries(ame_${dim}d PRIVATE ame_font)
    if(ANDROID)
        # AME_GL_DIRECT path: GLES3 entry points resolve at LINK time
        # from bionic libGLESv3 (no loader table, no desktop GL here)
        target_link_libraries(ame_${dim}d PUBLIC GLESv3)
    endif()
    if(UNIX AND NOT APPLE)
        target_link_libraries(ame_${dim}d PUBLIC m)
    endif()
    if(AME_ENABLE_ASAN)
        target_compile_options(ame_${dim}d PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ame_${dim}d PUBLIC -fsanitize=address,undefined)
    endif()
    add_library(ame::${dim}d ALIAS ame_${dim}d)
    set_target_properties(ame_${dim}d PROPERTIES EXPORT_NAME ${dim}d)
endfunction()

# ---------------------------------------------------------------------------
# AME_WITH_PLATFORM_BACKEND: WHICH LIBRARY PROVIDES THE WINDOWING/INPUT SPINE.
#
#   -DAME_WITH_PLATFORM_BACKEND=sdl3   (default) system SDL3 via find_package;
#                                      the engine has always built against it
#   -DAME_WITH_PLATFORM_BACKEND=sdlop  a prebuilt SDLop tree, located with
#                                      AME_SDLOP_ROOT=<prefix> containing
#                                      lib/libsdlop.a and include/SDL3/
#
# SDLop is API/ABI-compatible with SDL3 3.4.x for windowing and input, so the
# whole tree compiles unchanged against it: it presents a SDL3::SDL3 target
# here and no C source has an SDLop branch.
#
# AUDIO IS NOT PART OF THIS SWITCH. SDLop does not implement audio by design,
# so an sdlop build must also be given a non-SDL3 audio backend; that is
# enforced below rather than discovered at link time.
if(AME_PLATFORM_BACKEND_CHOICE STREQUAL "sdlop")
    if(NOT AME_SDLOP_ROOT)
        message(FATAL_ERROR "ame: AME_WITH_PLATFORM_BACKEND=sdlop needs "
                            "-DAME_SDLOP_ROOT=<prefix> (lib/libsdlop.a, include/SDL3)")
    endif()
    if(NOT EXISTS "${AME_SDLOP_ROOT}/lib/libsdlop.a")
        message(FATAL_ERROR "ame: ${AME_SDLOP_ROOT}/lib/libsdlop.a not found")
    endif()
    # NOT add_library(... IMPORTED): an imported target is not exported, and
    # ameTargets.cmake would then record a bare "-lame_sdlop" with no -L, so a
    # downstream find_package(ame) could not link. An INTERFACE target with
    # BUILD/INSTALL interfaces is exported properly: the build tree links the
    # archive from AME_SDLOP_ROOT, the install tree links the copy installed
    # beside our own libraries, both by full path.
    add_library(ame_sdlop INTERFACE)
    target_include_directories(ame_sdlop INTERFACE
        "$<BUILD_INTERFACE:${AME_SDLOP_ROOT}/include>")
    target_link_libraries(ame_sdlop INTERFACE
        "$<BUILD_INTERFACE:${AME_SDLOP_ROOT}/lib/libsdlop.a>"
        "$<INSTALL_INTERFACE:$<INSTALL_PREFIX>/${CMAKE_INSTALL_LIBDIR}/libame_sdlop.a>")
    add_library(SDL3::SDL3 ALIAS ame_sdlop)
    # the INTERFACE provider must JOIN the export set: an exported target cannot
    # require a target that is not exported (CMake refuses to generate)
    set(AME_SDLPULL_EXPORT_TARGET ame_sdlop)
    # Versioned SDL3 is NOT installed: no public ame/ header includes SDL3, so a
    # consumer never needs the headers.
    install(FILES "${AME_SDLOP_ROOT}/lib/libsdlop.a"
            DESTINATION "${CMAKE_INSTALL_LIBDIR}" RENAME "libame_sdlop.a")
    if(EXISTS "${AME_SDLOP_ROOT}/LICENSE")
        install(FILES "${AME_SDLOP_ROOT}/LICENSE"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/ame/licenses" RENAME "sdlpull-LICENSE")
    endif()
    # WHICH SDLPULL WAS THIS? Nothing else in this tree pins one: the archive is
    # taken from a prefix the caller built, and SDLop is a live upstream another
    # agent may be changing concurrently (issue #3). So the same source tree
    # against two different SDLop commits produces two different binaries and no
    # log says why - and "green CI" against an unrecorded library is not
    # evidence of anything.
    #
    # Record the archive's identity in the configure output instead of pinning a
    # revision we do not vendor. The size + a hash of the bytes is enough to tell
    # two builds apart and to say which one a crash came from.
    file(SIZE "${AME_SDLOP_ROOT}/lib/libsdlop.a" AME_SDLPULL_BYTES)
    file(SHA256 "${AME_SDLOP_ROOT}/lib/libsdlop.a" AME_SDLPULL_SHA)
    string(SUBSTRING "${AME_SDLPULL_SHA}" 0 16 AME_SDLPULL_SHA16)
    # ...and the version the archive CLAIMS, read from the headers it shipped
    # with. A mismatch between the two is not this build's problem to fix, but it
    # is worth seeing, because a prefix assembled from two different checkouts
    # links and then misbehaves in ways no test here would attribute correctly.
    set(AME_SDLPULL_VERSION "unknown")
    if(EXISTS "${AME_SDLOP_ROOT}/include/SDL3/SDL_version.h")
        file(STRINGS "${AME_SDLOP_ROOT}/include/SDL3/SDL_version.h" _ver
             REGEX "#define SDL_(MAJOR|MINOR|MICRO)_VERSION[ \t]+[0-9]+")
        foreach(_v MAJOR MINOR MICRO)
            if(_ver MATCHES "#define SDL_${_v}_VERSION[ \t]+([0-9]+)")
                set(_${_v} "${CMAKE_MATCH_1}")
            endif()
        endforeach()
        if(DEFINED _MAJOR AND DEFINED _MINOR AND DEFINED _MICRO)
            set(AME_SDLPULL_VERSION "${_MAJOR}.${_MINOR}.${_MICRO}")
        endif()
    endif()
    set(AME_SDLPULL_IDENTITY "libsdlop.a sha256:${AME_SDLPULL_SHA16} ${AME_SDLPULL_BYTES}B, headers claim SDL ${AME_SDLPULL_VERSION}")
    message(STATUS "ame: platform backend 'sdlop' (${AME_SDLOP_ROOT})")
    message(STATUS "ame:   ${AME_SDLPULL_IDENTITY}")
else()
    find_package(SDL3 REQUIRED)
    message(STATUS "ame: platform backend 'sdl3' (${SDL3_VERSION})")
endif()

# deploy.txt LIBRARY LINKING: release links SDL3 STATICALLY wherever
# available (the "works on my machine, missing .so on a clean one" bug
# class). Non-release builds keep the shared lib (dev ergonomics). If a
# static SDL3 is unavailable in Release, tools/pack.sh falls back to
# bundling the dynamic libs beside the game (found via $ORIGIN rpath,
# set in examples/memory_game/CMakeLists.txt).
if(NOT DEFINED AME_SDL3_STATIC)
    if(CMAKE_BUILD_TYPE STREQUAL "Release" AND TARGET SDL3::SDL3-static)
        set(AME_SDL3_STATIC ON)
    else()
        set(AME_SDL3_STATIC OFF)
    endif()
endif()
if(AME_SDL3_STATIC AND TARGET SDL3::SDL3-static)
    message(STATUS "ame: linking SDL3 STATICALLY (deploy.txt release rule)")
    set(AME_SDL3_LINK SDL3::SDL3-static)
else()
    set(AME_SDL3_LINK SDL3::SDL3)
endif()

# asyncinput: bundled dep of AME_INPUT_ASYNCINPUT builds (input.txt/build.txt).
# Plain clones must fail LOUDLY with the fix, not with a CMake error later.
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/asyncinput/CMakeLists.txt")
    message(FATAL_ERROR
        "external/asyncinput is empty: the git submodule is not initialized.\n"
        "Fix: git submodule update --init")
endif()
set(ASYNCINPUT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ASYNCINPUT_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(AME_SAVE_BUILD_TESTING ${BUILD_TESTING})
set(BUILD_TESTING OFF) # asyncinput's own smoke test stays out of our ctest
add_subdirectory(external/asyncinput EXCLUDE_FROM_ALL)
set(BUILD_TESTING ${AME_SAVE_BUILD_TESTING})
# external/asyncinput's own repo builds with default glibc feature
# macros; our strict C23 hides clock_gettime/O_CLOEXEC/usleep from its
# posix backend. Give the vendored target the macros (external review
# finding: the asyncinput game variant did not build).
if(TARGET asyncinput_static)
    target_compile_definitions(asyncinput_static PRIVATE _DEFAULT_SOURCE)
    if(AME_ENABLE_ASAN)
        target_compile_options(asyncinput_static PRIVATE
                               -fsanitize=address,undefined -fno-omit-frame-pointer)
    endif()
endif()

ame_dim_lib(2)
ame_dim_lib(3)
# The OPTIONAL game hooks' defaults: one hook per archive member, pulled
# only for a hook the game does not define (src/app_hook_defaults/README.txt
# - the __attribute__((weak)) fallbacks this replaces did not link on
# x86_64 MinGW at all, which is every example but one).
add_library(ame_hook_defaults STATIC
    src/app_hook_defaults/event.c src/app_hook_defaults/fixed.c
    src/app_hook_defaults/step.c src/app_hook_defaults/quit.c
    src/app_hook_defaults/resize.c)
target_include_directories(ame_hook_defaults PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_compile_options(ame_hook_defaults PRIVATE ${AME_WARN_FLAGS} ${AME_FP_FLAGS})
# ame.h demands a dim; the hooks are dim-neutral C, and PRIVATE keeps the
# choice from leaking into consumers (a 2d game links this same archive)
target_compile_definitions(ame_hook_defaults PRIVATE AME_3D=1)
set_target_properties(ame_hook_defaults PROPERTIES
    POSITION_INDEPENDENT_CODE ON EXPORT_NAME hook_defaults)

add_library(ame ALIAS ame_${AME_DIM}d)

# Components are created AFTER the umbrella targets exist, then linked back
# INTO it, so ame::2d / ame::3d keep meaning "everything" for existing games.
#
# LINK KW: the umbrella is INTERFACE now (it compiles nothing), and an
# INTERFACE library accepts only INTERFACE link entries. Selecting the keyword
# once here keeps the accumulation below identical for both shapes - rather
# than a PUBLIC umbrella branch that silently drifts from the INTERFACE one.
set(AME_UMBRELLA_LINKKW INTERFACE)
foreach(dim 2 3)
    ame_core_lib(${dim})
    if(TARGET ame_core_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_core_${dim}d)
    endif()
    ame_components_for(${dim})
    # the component modules, same rule: umbrella links them, they never link it
    foreach(c ${AME_COMPONENT_SRC})
        if(TARGET ame_comp_${c}_${dim}d)
            target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_${c}_${dim}d)
        endif()
    endforeach()
    # the hook defaults come LAST in the list on purpose: an archive member
    # is pulled only for a hook still undefined after the game's objects and
    # the component archives (src/app_hook_defaults/README.txt)
    target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_hook_defaults)
endforeach()

# Optional compiled desktop bootstrap for installed/out-of-tree games.  The
# in-tree examples still compile the thin source directly so their existing
# build shape remains unchanged.
function(ame_bootstrap_lib dim)
    add_library(ame_bootstrap_sdl_${dim}d STATIC ${AME_BOOTSTRAP_SRC})
    target_include_directories(ame_bootstrap_sdl_${dim}d PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_definitions(ame_bootstrap_sdl_${dim}d PUBLIC AME_${dim}D=1)
    target_compile_options(ame_bootstrap_sdl_${dim}d PRIVATE ${AME_WARN_FLAGS} ${AME_FP_FLAGS})
    target_link_libraries(ame_bootstrap_sdl_${dim}d PUBLIC
        ame_${dim}d ${AME_SDL3_LINK})
    if(AME_ENABLE_ASAN)
        target_compile_options(ame_bootstrap_sdl_${dim}d PUBLIC
                               -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ame_bootstrap_sdl_${dim}d PUBLIC -fsanitize=address,undefined)
    endif()
    set_target_properties(ame_bootstrap_sdl_${dim}d PROPERTIES EXPORT_NAME bootstrap${dim}d)
endfunction()

ame_bootstrap_lib(2)
ame_bootstrap_lib(3)

# Ogg Opus decode (audio.txt "decoded samples (opus/wav), one C API"):
# optional system dep, exactly like cglm in tests - the engine never
# requires it. When present, audio.c gains audio_load_opus[_mem].
if(OPUSFILE_FOUND)
    message(STATUS "ame: opusfile ${OPUSFILE_VERSION} - opus decode enabled")
    # the definition/include/lib are applied to ame_comp_audio_<dim>d in
    # ame_components_for(); audio.c no longer lives in the umbrella
else()
    message(STATUS "ame: opusfile not found - opus decode stubbed (apt libopusfile-dev)")
endif()
ame_require_dep("${OPUSFILE_FOUND}" "opusfile"
    "apt install libopusfile-dev: engine opus decode (audio_load_opus) and "
    "test_audio_opus")
ame_require_dep("${OPUS_FOUND}" "opus"
    "apt install libopus-dev: tools/mkopus_sine bakes the opus asset that "
    "test_audio_opus decodes, so the test needs the ENCODER too")

# ---------------------------------------------------------------------------
# Helper: declare an engine-consuming target with dimension + input backend.
#   ame_add_target(<name> DIM 2|3 INPUT sdl|asyncinput [HEADLESS] ...)
# ---------------------------------------------------------------------------
function(ame_add_target name)
    set(options HEADLESS)
    set(oneValue DIM INPUT)
    set(multiValue SOURCES)
    cmake_parse_arguments(AMET "${options}" "${oneValue}" "${multiValue}" ${ARGN})

    add_executable(${name} ${AMET_SOURCES})
    target_link_libraries(${name} PRIVATE ame::${AMET_DIM}d)

    if(AMET_DIM STREQUAL "2")
        target_compile_definitions(${name} PRIVATE AME_2D=1)
    elseif(AMET_DIM STREQUAL "3")
        target_compile_definitions(${name} PRIVATE AME_3D=1)
    else()
        message(FATAL_ERROR "ame_add_target(${name}): DIM must be 2 or 3")
    endif()

    if(AMET_INPUT STREQUAL "sdl")
        target_compile_definitions(${name} PRIVATE AME_INPUT_SDL=1)
    elseif(AMET_INPUT STREQUAL "asyncinput")
        target_compile_definitions(${name} PRIVATE AME_INPUT_ASYNCINPUT=1)
        if(TARGET ame::input_asyncinput_${AMET_DIM}d)
            target_link_libraries(${name} PRIVATE ame::input_asyncinput_${AMET_DIM}d)
        endif()
    elseif(NOT AMET_INPUT STREQUAL "")
        message(FATAL_ERROR "ame_add_target(${name}): INPUT must be sdl or asyncinput")
    endif()

    if(AMET_HEADLESS)
        target_compile_definitions(${name} PRIVATE AME_HEADLESS=1)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Tests (build.txt: every job builds tests in BOTH dimensions and RUNS them).
# ---------------------------------------------------------------------------
# test_mem_net plays a REAL server process. When examples are disabled
# (AME_BUILD_EXAMPLES=OFF) the tiny pure-POSIX server is built here so
# the test suite never depends on the examples toggle (external review
# finding: tests-enabled + examples-disabled used to fail at configure).
# NOT WIN32: mem_server is a host-side POSIX daemon (poll/getsockopt socklen_t
# idiom throughout), and the examples/ CMakeLists already keeps it out of
# Windows builds. Building it here regardless broke the native Windows job the
# moment tests were switched on there - mem_net.c is portable enough to LINK on
# Windows, but a windows server is explicitly later work, so the right answer is
# to not build one rather than to make this daemon pretend to be portable.
# tests/CMakeLists.txt turns this absence into a registered skip.
if(AME_BUILD_TESTS AND NOT AME_BUILD_EXAMPLES AND NOT WIN32)
    add_executable(mem_server
        examples/memory_game/mem_server.c
        examples/memory_game/mem_sim.c
        examples/memory_game/mem_net.c)
    target_include_directories(mem_server PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/examples/memory_game)
    target_compile_definitions(mem_server PRIVATE AME_3D=1)
    target_compile_options(mem_server PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
    set(AME_MEM_SERVER_INTERNAL ON CACHE INTERNAL "mem_server built here")
endif()

# Separate parser target for dependency tests and the parser benchmark.
# Production settings/save components embed the same private implementation.
if(AME_BUILD_TESTS OR AME_BUILD_BENCHES)
    add_library(ame_toml_private STATIC src/internal/toml_private.c)
    if(AME_ENABLE_ASAN)
        target_compile_options(ame_toml_private PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(ame_toml_private PUBLIC -fsanitize=address,undefined)
    endif()
endif()

if(AME_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(AME_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(AME_BUILD_BENCHES)
    add_subdirectory(benches)
endif()


# ---------------------------------------------------------------------------
# Out-of-tree consumption.  The low-level bootstrap source remains public
# for now; the engine libraries, generated shader/font data, headers, and
# CMake targets are installable as one package.  Export names intentionally
# match the public spelling ame::2d / ame::3d.
# ---------------------------------------------------------------------------
set(AME_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/ame")

# Components install into the SAME export set: ame_2d/ame_3d link them PUBLICly,
# so an installed game cannot consume the umbrella without them.
set(AME_COMPONENT_TARGETS "")
foreach(dim 2 3)
    foreach(c ${AME_COMPONENT_SRC})
        if(TARGET ame_comp_${c}_${dim}d)
            list(APPEND AME_COMPONENT_TARGETS ame_comp_${c}_${dim}d)
        endif()
    endforeach()
    if(TARGET ame_core_${dim}d)
        list(APPEND AME_COMPONENT_TARGETS ame_core_${dim}d)
    endif()
endforeach()
if(TARGET asyncinput_static AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(TARGET ame_comp_input_asyncinput_2d OR TARGET ame_comp_input_asyncinput_3d)
        list(APPEND AME_COMPONENT_TARGETS asyncinput_static)
    endif()
endif()

install(TARGETS ame_2d ame_3d ame_font ame_hook_defaults
        ame_bootstrap_sdl_2d ame_bootstrap_sdl_3d
        ${AME_COMPONENT_TARGETS} ${AME_MINIAUDIO_TARGET} ${AME_SDLPULL_EXPORT_TARGET}
    EXPORT ameTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/ame"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/generated/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ame/generated"
        FILES_MATCHING PATTERN "*.h")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/templates/game"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/ame/templates")
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/ame")
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/external/tomlc17/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/ame/licenses" RENAME "tomlc17-LICENSE")
if(AME_MINIAUDIO_TARGET)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/external/miniaudio/miniaudio.h"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/ame/miniaudio")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/external/miniaudio/LICENSE"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/ame/licenses" RENAME "miniaudio-LICENSE")
endif()
install(EXPORT ameTargets
    FILE ameTargets.cmake
    NAMESPACE ame::
    DESTINATION "${AME_CMAKE_INSTALL_DIR}")

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ameConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/ameConfig.cmake"
    INSTALL_DESTINATION "${AME_CMAKE_INSTALL_DIR}")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/ameConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/ameConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/ameConfigVersion.cmake"
    DESTINATION "${AME_CMAKE_INSTALL_DIR}")

