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
# the Emscripten bootstrap is web-only (needs <emscripten/*>, built by
# web/build.sh, never by desktop CMake): keep it out of the glob too
list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/app_web\.c$")
set(AME_BOOTSTRAP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/app_sdl.c")

# dialogue needs libfyaml (dialogue.txt; system package OK). Without it
# the engine still builds - dialogue.c drops out and the test skips.

if(FYAML_FOUND)
    message(STATUS "ame: libfyaml ${FYAML_VERSION} - dialogue enabled")
else()
    message(STATUS "ame: libfyaml NOT found - dialogue module disabled "
                   "(install libfyaml-dev)")
    list(FILTER AME_ENGINE_SRC EXCLUDE REGEX ".*/dialogue\.c$")
endif()
ame_require_dep("${FYAML_FOUND}" "libfyaml"
    "apt install libfyaml-dev: enables the dialogue module (dialogue.c is "
    "filtered OUT of the engine sources without it) and test_dialogue")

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
set(AME_COMPONENT_SRC audio audio_ray geometry camera render text
                       time events prefab input input_asyncinput mesh
                       particles tilemap debug_watch dialogue obj)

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
    target_link_libraries(${tgt} PUBLIC ${AME_SDL3_LINK})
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
    # audio: the device + command ring + decode. Self-contained except fs.
    ame_component(audio ${dim})
    if(TARGET ame_comp_audio_${dim}d)
        target_link_libraries(ame_comp_audio_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    if(TARGET ame_comp_audio_${dim}d AND OPUSFILE_FOUND)
        target_compile_definitions(ame_comp_audio_${dim}d PRIVATE AME_HAVE_OPUSFILE=1)
        target_include_directories(ame_comp_audio_${dim}d PRIVATE ${OPUSFILE_INCLUDE_DIRS})
        target_link_libraries(ame_comp_audio_${dim}d PRIVATE ${OPUSFILE_LIBRARIES})
    endif()
    # geometry: shapes, broadphase, queries. Needs core (its refusals set a
    # diagnostic) and NOTHING else - it does not touch fs, render or input.
    ame_component(geometry ${dim})
    if(TARGET ame_comp_geometry_${dim}d)
        target_link_libraries(ame_comp_geometry_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # camera: validation + the four kind-blind queries. Needs only core.
    ame_component(camera ${dim})
    if(TARGET ame_comp_camera_${dim}d)
        target_link_libraries(ame_comp_camera_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # render: 3338 lines, and dependencies only on core + the GL platform.
    # NOTE the ordering this proves: text.c calls rp_* , render.c never calls
    # ame_text_*, so RENDER HAD TO BE CARVED BEFORE TEXT. The plan said the
    # reverse; the include graph said otherwise.
    ame_component(render ${dim})
    if(TARGET ame_comp_render_${dim}d)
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
        endif()
    endif()
    # text: layout + the atlas. Needs core AND render (rp_load_texture,
    # rp_push_quad, rp_set_dsdf_atlas), which is why it is carved AFTER render.
    ame_component(text ${dim})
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
    # prefab: entity assembly + spawn. Needs core only (it reads no files: the
    # caller parses, prefab builds the entities).
    ame_component(prefab ${dim})
    if(TARGET ame_comp_prefab_${dim}d)
        target_link_libraries(ame_comp_prefab_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # input: the device model, bindings, edges and axes. Self-contained - the
    # in_on_* entry points live here, which is what lets the SDL bootstrap call
    # input without input calling SDL.
    ame_component(input ${dim})
    if(TARGET ame_comp_input_${dim}d)
        target_link_libraries(ame_comp_input_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # input_asyncinput: the optional backend. Needs input (in_on_key /
    # in_on_mouse_*), which is a REAL edge now that input is a component.
    ame_component(input_asyncinput ${dim})
    if(TARGET ame_comp_input_asyncinput_${dim}d)
        target_link_libraries(ame_comp_input_asyncinput_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_input_${dim}d)
    endif()
    # mesh: vertex/index buffers, CPU only - no GL here, the renderer uploads.
    ame_component(mesh ${dim})
    if(TARGET ame_comp_mesh_${dim}d)
        target_link_libraries(ame_comp_mesh_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # obj: the OBJ loader. Needs fs to read the file (the one leaf that does).
    ame_component(obj ${dim})
    if(TARGET ame_comp_obj_${dim}d)
        target_link_libraries(ame_comp_obj_${dim}d PUBLIC ame_core_${dim}d)
    endif()
    # particles: simulation + rp_push_quad to draw. Needs render.
    ame_component(particles ${dim})
    if(TARGET ame_comp_particles_${dim}d)
        target_link_libraries(ame_comp_particles_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_render_${dim}d)
    endif()
    # tilemap: layers, chunking, rp_push_sprite to draw. Needs fs (map load)
    # and render.
    ame_component(tilemap ${dim})
    if(TARGET ame_comp_tilemap_${dim}d)
        target_link_libraries(ame_comp_tilemap_${dim}d PUBLIC
                              ame_core_${dim}d ame_comp_render_${dim}d)
    endif()
    # debug_watch: the on-screen overlay. Needs render AND text (it draws its
    # own labels through ame_text_draw).
    ame_component(debug_watch ${dim})
    if(TARGET ame_comp_debug_watch_${dim}d)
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

find_package(SDL3 REQUIRED)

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
endif()

ame_dim_lib(2)
ame_dim_lib(3)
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
    if(TARGET ame_comp_audio_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_audio_${dim}d)
    endif()
    if(TARGET ame_comp_audio_ray_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_audio_ray_${dim}d)
    endif()
    if(TARGET ame_comp_geometry_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_geometry_${dim}d)
    endif()
    if(TARGET ame_comp_camera_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_camera_${dim}d)
    endif()
    if(TARGET ame_comp_render_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_render_${dim}d)
    endif()
    if(TARGET ame_comp_text_${dim}d)
        target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_text_${dim}d)
    endif()
    # the leaf modules, same rule: umbrella links them, they never link it
    foreach(c ${AME_COMPONENT_SRC})
        if(TARGET ame_comp_${c}_${dim}d)
            target_link_libraries(ame_${dim}d ${AME_UMBRELLA_LINKKW} ame_comp_${c}_${dim}d)
        endif()
    endforeach()
endforeach()

# Optional compiled desktop bootstrap for installed/out-of-tree games.  The
# in-tree examples still compile the thin source directly so their existing
# build shape remains unchanged.
function(ame_bootstrap_lib dim)
    add_library(ame_bootstrap_sdl_${dim}d STATIC src/app_sdl.c)
    target_include_directories(ame_bootstrap_sdl_${dim}d PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_definitions(ame_bootstrap_sdl_${dim}d PUBLIC AME_${dim}D=1)
    target_compile_options(ame_bootstrap_sdl_${dim}d PRIVATE ${AME_WARN_FLAGS} ${AME_FP_FLAGS})
    target_link_libraries(ame_bootstrap_sdl_${dim}d PUBLIC
        ame_${dim}d ${AME_SDL3_LINK})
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
if(AME_BUILD_TESTS AND NOT AME_BUILD_EXAMPLES)
    add_executable(mem_server
        examples/memory_game/mem_server.c
        examples/memory_game/mem_sim.c
        examples/memory_game/mem_net.c)
    target_include_directories(mem_server PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/examples/memory_game)
    target_compile_definitions(mem_server PRIVATE AME_3D=1)
    target_compile_options(mem_server PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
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

install(TARGETS ame_2d ame_3d ame_font
        ame_bootstrap_sdl_2d ame_bootstrap_sdl_3d
        ${AME_COMPONENT_TARGETS}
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
