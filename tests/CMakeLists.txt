# --- ABSENCE GATE (see the AME_WITH_* block in the top-level CMakeLists) ---
# A suite whose module this build switched off - directly or because a module
# it draws through is gone - is not built and not registered. A test that
# cannot link is worse than no test: ctest reports it as a failure of something
# else entirely. AME_ABSENT_COMPONENTS is computed once, before this directory.
# STACK SIZE, MSVC ONLY. Windows gives a thread 1 MB of stack by default and
# Linux gives 8 MB, so portable test code that holds two of something large is
# fine on one and a stack overflow on the other. test_particles legitimately
# holds two ame_particles (82 KB each, inline SoA arrays by design - the caps
# ruling says the pool size belongs to the caller) and died with
# 0xC00000FD STATUS_STACK_OVERFLOW at -O0 where Linux is comfortable.
# Matching the platform norm rather than shrinking the test keeps the suite
# testing the inline-array path, which is the shipped default.
#
# Gated on WIN32 AND NOT MINGW, not on MSVC: the native Windows job compiles
# with clang.exe (clang-style flags, -std=c23), so CMake's MSVC variable is
# FALSE there and an MSVC gate does nothing - the first attempt at this fix
# silently skipped the option and the suite still overflowed. WIN32 && !MINGW
# is the same condition the job's own SDL3/khronos branches use. MinGW is
# excluded because its gcc drivers do not take a /STACK the same way and the
# cross job does not run tests.
# -Xlinker, not the bare flag: clang.exe consumes /STACK:8388608 as an INPUT
# FILE and fails with "no such file or directory: '/STACK:8388608'" (observed
# on the runner). The rest of this job's link line already spells linker
# options that way (/MANIFEST:EMBED, /subsystem:console are all -Xlinker).
if(WIN32 AND NOT MINGW)
    add_link_options(-Xlinker /STACK:8388608)
endif()

function(ame_test_needs out)
    foreach(dep ${ARGN})
        if(dep IN_LIST AME_ABSENT_COMPONENTS)
            set(${out} FALSE PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out} TRUE PARENT_SCOPE)
endfunction()

# tests — each suite is a small standalone binary; logic tests run headless
# on every CI job; render/GL tests run under headless GL where available.
# Tests build in BOTH dimensions where dimension matters (build.txt).

# dimension-agnostic suites
add_executable(test_math   test_math.c)
target_link_libraries(test_math PRIVATE ame)
# snapshot seqlock: real threads (TSan target). Threads are SDL's, not raw
# pthreads: the native Windows job has no pthread.h, and SDL3 is already a
# PUBLIC dependency of every ame_*d target, so SDL_CreateThread is the portable
# spelling of "run this on another thread". find_package(Threads) STAYS because
# test_events and test_biscuit_sim still link it for the TSan job's sake.
find_package(Threads REQUIRED)
add_executable(test_snap   test_snap.c)
target_link_libraries(test_snap PRIVATE ame)
ame_test_needs(_ok_settings settings)
if(_ok_settings)
    add_executable(test_settings test_settings.c)
    target_link_libraries(test_settings PRIVATE ame::settings_3d)
    target_compile_options(test_settings PRIVATE -Wall -Wextra -Werror)
    add_test(NAME settings COMMAND test_settings)
    add_executable(test_settings_2d test_settings.c)
    target_link_libraries(test_settings_2d PRIVATE ame::settings_2d)
    target_compile_options(test_settings_2d PRIVATE -Wall -Wextra -Werror)
    add_test(NAME settings_2d COMMAND test_settings_2d)
    # WORKING_DIRECTORY, because `ctest --parallel` runs suites concurrently and
    # these two are the SAME SOURCE built twice (ame::settings_3d and _2d):
    # both write "settings-combined-main.toml" and "settings-combined-copy.toml"
    # into their working directory, so one working directory made them race.
    # That is how it actually failed - 137a5da, the first commit with
    # --parallel 2: settings_2d red on the TSan and Windows jobs, settings red
    # on the miniaudio job, i.e. whichever pair ctest happened to start
    # together. A directory per suite, not a lock: the two need not be alone on
    # the machine, only out of each other's files, and the repo already does
    # this for settings_crash, save_crash and biscuit_settings.
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/settings_3d_work"
                        "${CMAKE_CURRENT_BINARY_DIR}/settings_2d_work")
    set_tests_properties(settings PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/settings_3d_work")
    set_tests_properties(settings_2d PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/settings_2d_work")
    foreach(dim 2 3)
        add_executable(test_settings_export_${dim}d test_settings_export.c)
        target_link_libraries(test_settings_export_${dim}d PRIVATE ame::settings_${dim}d)
        target_compile_options(test_settings_export_${dim}d PRIVATE -Wall -Wextra -Werror)
        add_test(NAME settings_export_${dim}d COMMAND test_settings_export_${dim}d)
    endforeach()
    # Compile a private copy with only settings allocations fault-injected.
    add_executable(test_settings_oom test_settings_oom.c)
    target_link_libraries(test_settings_oom PRIVATE ame_toml_private ame::core_3d)
    target_compile_options(test_settings_oom PRIVATE -Wall -Wextra -Werror)
    add_test(NAME settings_oom COMMAND test_settings_oom)
    if(UNIX AND NOT EMSCRIPTEN)
        add_executable(test_settings_crash test_settings_crash.c)
        target_link_libraries(test_settings_crash PRIVATE ame_toml_private ame::core_3d)
        target_compile_options(test_settings_crash PRIVATE -Wall -Wextra -Werror)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/settings_crash_work")
        add_test(NAME settings_crash COMMAND test_settings_crash)
        set_tests_properties(settings_crash PROPERTIES
            WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/settings_crash_work" TIMEOUT 15)
    endif()
    add_executable(test_settings_io test_settings_io.c)
    target_link_libraries(test_settings_io PRIVATE ame::settings_3d)
    target_compile_options(test_settings_io PRIVATE -Wall -Wextra -Werror)
    add_test(NAME settings_io COMMAND test_settings_io)
    add_executable(test_biscuit_settings test_biscuit_settings.c
        ${CMAKE_SOURCE_DIR}/examples/biscuit/watch_settings.c)
    target_include_directories(test_biscuit_settings PRIVATE ${CMAKE_SOURCE_DIR}/examples/biscuit)
    # forward slashes: the path lands in a C string, and a Windows
    # CMAKE_SOURCE_DIR would turn backslashes into escape sequences
    file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/examples/biscuit/settings_catalog.toml"
         BF_CATALOG_PATH)
    target_compile_definitions(test_biscuit_settings PRIVATE
        BF_CATALOG_PATH="${BF_CATALOG_PATH}")
    target_link_libraries(test_biscuit_settings PRIVATE ame::settings_2d)
    target_compile_options(test_biscuit_settings PRIVATE -Wall -Wextra -Werror)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/biscuit_settings_work")
    add_test(NAME biscuit_settings COMMAND test_biscuit_settings)
    set_tests_properties(biscuit_settings PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/biscuit_settings_work")
endif()

ame_test_needs(_ok_save save)
if(_ok_save)
    foreach(dim 2 3)
        add_executable(test_save_${dim}d test_save.c)
        target_link_libraries(test_save_${dim}d PRIVATE ame::save_${dim}d)
        target_compile_options(test_save_${dim}d PRIVATE -Wall -Wextra -Werror)
        add_test(NAME save_${dim}d COMMAND test_save_${dim}d)
    endforeach()
    add_executable(test_save_fault test_save_fault.c)
    target_link_libraries(test_save_fault PRIVATE ame_toml_private ame::core_3d)
    target_compile_options(test_save_fault PRIVATE -Wall -Wextra -Werror)
    add_test(NAME save_fault COMMAND test_save_fault)
    if(UNIX AND NOT EMSCRIPTEN)
        add_executable(test_save_crash test_save_crash.c)
        target_link_libraries(test_save_crash PRIVATE ame_toml_private ame::core_3d)
        target_compile_options(test_save_crash PRIVATE -Wall -Wextra -Werror)
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/save_crash_work")
        add_test(NAME save_crash COMMAND test_save_crash)
        set_tests_properties(save_crash PROPERTIES
            WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/save_crash_work" TIMEOUT 15)
    endif()
endif()

add_executable(test_toml test_toml.c)
target_link_libraries(test_toml PRIVATE ame_toml_private)
target_compile_options(test_toml PRIVATE -Wall -Wextra -Werror)
add_test(NAME toml COMMAND test_toml)

add_executable(test_fs     test_fs.c)
target_link_libraries(test_fs   PRIVATE ame)
add_executable(test_pool   test_pool.c)
target_link_libraries(test_pool PRIVATE ame)
# These call the audio API directly, so they must be ABSENT with the component -
# unlike their neighbours below, they never used the gate, and -DAME_WITH_AUDIO=OFF
# built them against a component that does not exist.
ame_test_needs(_ok_audio_ray audio audio_ray)
if(_ok_audio_ray)
    add_executable(test_audio_ray test_audio_ray.c)
    target_link_libraries(test_audio_ray PRIVATE ame::2d)
    target_compile_definitions(test_audio_ray PRIVATE AME_2D=1)
    add_executable(test_audio_ray_3d test_audio_ray.c)
    target_link_libraries(test_audio_ray_3d PRIVATE ame::3d)
    target_compile_definitions(test_audio_ray_3d PRIVATE AME_3D=1)
endif()
ame_test_needs(_ok_particles particles)
if(_ok_particles)
    add_executable(test_particles test_particles.c)
    target_link_libraries(test_particles PRIVATE ame)
endif()

add_executable(test_camera test_camera.c)
target_link_libraries(test_camera PRIVATE ame::3d)
target_compile_definitions(test_camera PRIVATE SDL_MAIN_HANDLED=1)
add_test(NAME camera COMMAND test_camera)

# dimension-specific suites: built once per dimension
foreach(dim 2 3)
    add_executable(test_geometry_${dim}d test_geometry.c)
    target_link_libraries(test_geometry_${dim}d PRIVATE ame::${dim}d)
    target_compile_definitions(test_geometry_${dim}d PRIVATE AME_${dim}D=1)
endforeach()
# Compile a private copy with only the memoised query-scratch realloc
# fault-injected (#264): both OOM branches stay reachable and return their
# documented failure (0 / false + AME_ERR_OUT_OF_MEMORY), and a warm query
# must not allocate at all.
add_executable(test_geometry_oom test_geometry_oom.c)
target_link_libraries(test_geometry_oom PRIVATE ame::core_3d)
target_compile_definitions(test_geometry_oom PRIVATE AME_3D=1)
target_compile_options(test_geometry_oom PRIVATE -Wall -Wextra -Werror)
add_test(NAME geometry_oom COMMAND test_geometry_oom)

foreach(dim 2 3)
    add_executable(test_kinematic_${dim}d test_kinematic.c)
    target_link_libraries(test_kinematic_${dim}d PRIVATE ame::${dim}d)
    target_compile_definitions(test_kinematic_${dim}d PRIVATE AME_${dim}D=1)
endforeach()
foreach(dim 2 3)
    add_executable(test_follow_${dim}d test_follow.c)
    target_link_libraries(test_follow_${dim}d PRIVATE ame::${dim}d)
    target_compile_definitions(test_follow_${dim}d PRIVATE AME_${dim}D=1)
endforeach()
foreach(dim 2 3)
    add_executable(test_level_${dim}d test_level.c)
    target_link_libraries(test_level_${dim}d PRIVATE ame::${dim}d)
    target_compile_definitions(test_level_${dim}d PRIVATE AME_${dim}D=1)
endforeach()

add_test(NAME math   COMMAND test_math)
add_test(NAME snap   COMMAND test_snap)
add_test(NAME pool   COMMAND test_pool)
add_test(NAME fs     COMMAND test_fs)
if(_ok_particles)
    add_test(NAME particles COMMAND test_particles)
endif()
if(_ok_audio_ray)
    add_test(NAME audio_ray COMMAND test_audio_ray)
    add_test(NAME audio_ray_3d COMMAND test_audio_ray_3d)
endif()
add_test(NAME geo2d  COMMAND test_geometry_2d)
add_test(NAME geo3d  COMMAND test_geometry_3d)
add_test(NAME kin2d  COMMAND test_kinematic_2d)
add_test(NAME kin3d  COMMAND test_kinematic_3d)
add_test(NAME follow2d COMMAND test_follow_2d)
add_test(NAME follow3d COMMAND test_follow_3d)
add_test(NAME level2d  COMMAND test_level_2d)
add_test(NAME level3d  COMMAND test_level_3d)

add_executable(test_input test_input.c)
target_link_libraries(test_input PRIVATE ame::3d)

# #208 section 4: a dropped file's position must reach the game in
# WINDOW PIXELS, like every other position the engine hands over. The
# test includes the REAL bootstrap (src/app_sdl.c) so it drives the real
# handler with a real SDL event; the game's event hook is captured from a
# second translation unit, because the bootstrap's own app_event default
# is weak and a strong definition in the same TU would collide.
# Desktop-only: the bootstrap is the SDL3 desktop shell.
if(NOT EMSCRIPTEN)
    add_executable(test_drop_scale test_drop_scale.c drop_event_hook.c
        ${CMAKE_SOURCE_DIR}/src/app_runtime.c)
    target_link_libraries(test_drop_scale PRIVATE ame::2d)
    target_compile_definitions(test_drop_scale PRIVATE
        AME_2D=1 AME_INPUT_SDL=1)
    target_compile_options(test_drop_scale PRIVATE
        -Wall -Wextra -Werror -ffp-contract=off)
    add_test(NAME drop_scale COMMAND test_drop_scale)
endif()

# The asyncinput backend's relative-motion accumulator. It compiles
# src/input_asyncinput.c DIRECTLY rather than linking the component, so the
# test can drive the accumulator through its named hook points - those are
# compiled in only under AME_ASYNCINPUT_TEST, a define the shipping
# component must not carry. Same pattern as test_ime.
#
# Linux-only: the backend is the evdev path, and it is the only backend
# that publishes a mouse position on those builds (the SDL input path is
# compiled out there), so this is where the accumulator is exercised.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET asyncinput_static)
    add_executable(test_input_asyncinput test_input_asyncinput.c
                   ${CMAKE_SOURCE_DIR}/src/input_asyncinput.c)
    target_link_libraries(test_input_asyncinput PRIVATE
                          ame_comp_input_3d asyncinput_static)
    target_compile_definitions(test_input_asyncinput PRIVATE
                               AME_3D=1 AME_INPUT_ASYNCINPUT=1 AME_ASYNCINPUT_TEST=1)
    target_include_directories(test_input_asyncinput PRIVATE
        $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/external/asyncinput/include>)
    target_compile_options(test_input_asyncinput PRIVATE -Wall -Wextra -Werror)
    add_test(NAME input_asyncinput COMMAND test_input_asyncinput)
endif()
# The IME suite is HEADLESS by construction: the module under test touches
# no SDL, no window and no IME, so every producer's unit convention is
# checked on one machine. It compiles src/app_ime.c DIRECTLY rather than
# linking the component, because the deterministic interleaving tests need
# the module's named hook points, and those are compiled in only under
# AME_IME_TEST - a define the shipping component must not carry.
add_executable(test_ime test_ime.c ${CMAKE_SOURCE_DIR}/src/app_ime.c)
target_link_libraries(test_ime PRIVATE ame::core_3d)
target_compile_definitions(test_ime PRIVATE AME_3D=1 AME_IME_TEST=1)
target_compile_options(test_ime PRIVATE -Wall -Wextra -Werror)
add_test(NAME ime COMMAND test_ime)
add_executable(test_error test_error.c)
target_link_libraries(test_error PRIVATE ame::3d)
ame_test_needs(_ok_audio audio)
if(_ok_audio)
    add_executable(test_audio test_audio.c)
    target_link_libraries(test_audio PRIVATE ame::3d)
endif()
ame_test_needs(_ok_audio_backend audio)
if(_ok_audio_backend)
    add_executable(test_audio_backend test_audio_backend.c)
    target_link_libraries(test_audio_backend PRIVATE ame::3d)
endif()
add_test(NAME input COMMAND test_input)
add_test(NAME error COMMAND test_error)
if(_ok_audio)
    add_test(NAME audio COMMAND test_audio)
endif()
if(_ok_audio_backend)
    add_test(NAME audio_backend COMMAND test_audio_backend)
# contract item 1 (#134 review): pin miniaudio's null device so the ring
# path runs deterministically on every runner instead of depending on what
# the audio stack does - and so libasound probing stays out of the logs
#
# RESOURCE_LOCK, because `ctest --parallel` runs suites concurrently and this
# is one of exactly two binaries in the tree that opens an audio device (the
# other is benches/bench_audio_backend.c, which takes the same lock). A named
# lock, not RUN_SERIAL: it must be alone among device users, not alone on the
# machine. What makes the lock mandatory rather than polite is the strict
# proof below it - it waits up to 2 s for a callback to reach its gate and
# SKIPS ITSELF when it does not, so CPU starvation from a neighbour would not
# turn this red, it would turn it green having tested nothing.
set_tests_properties(audio_backend PROPERTIES
    ENVIRONMENT "AME_AUDIO_MINIAUDIO_NULL=1"
    RESOURCE_LOCK audio_device)
endif()
# the app platform seam: its OWN gate (it was riding the audio backend's,
# which said nothing about why it was absent)
ame_test_needs(_ok_app_platform app_platform)
if(_ok_app_platform)
    add_executable(test_app_platform test_app_platform.c
        ${CMAKE_CURRENT_SOURCE_DIR}/app_services_stub.c)
    target_compile_definitions(test_app_platform PRIVATE AME_INPUT_SDL=1)
    target_link_libraries(test_app_platform PRIVATE ame::3d)
    add_test(NAME app_platform COMMAND test_app_platform)
    # LSan off for THIS test, exactly as test_app_hooks does for its probe
    # children: SDL3 3.4.16's video bootstrap leaves a one-time ~2.7 KB
    # allocation (libSDL3 only, zero engine frames; A/B measured - identical
    # bytes with and without every teardown path we have, SDL_Quit included).
    # It cannot be suppressed precisely: the vendor library is stripped and
    # tools/lsan_suppressions.txt deliberately keeps SDL-attributed leaks
    # visible (an engine-owned missing window would show those frames).
    # ASan/UBSan stay active; the leak check is the only thing off.
    set_tests_properties(app_platform PROPERTIES
        ENVIRONMENT "LSAN_OPTIONS=detect_leaks=0")
endif()

# memory game sim (deterministic golden replay)
add_executable(test_mem_sim test_mem_sim.c
    ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_sim.c)
target_link_libraries(test_mem_sim PRIVATE ame::3d)
target_include_directories(test_mem_sim PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/memory_game)
add_test(NAME mem_sim COMMAND test_mem_sim)

# memory game render snapshot: every published byte must be determined
# (issue #208 section 6 - the uninitialised `mem_snap s;`). The app's own
# source is compiled INTO the test, the way test_obj_fault.c compiles
# src/obj.c, so the REAL publisher is what is under test.
add_executable(test_mem_snapshot test_mem_snapshot.c
    ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_sim.c
    ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_net.c
    ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_config.c)
target_include_directories(test_mem_snapshot PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/memory_game
    ${CMAKE_SOURCE_DIR}/external/stb)
target_link_libraries(test_mem_snapshot PRIVATE
    ame::3d ame_comp_audio_3d ame_comp_geometry_3d ame_font)
target_compile_options(test_mem_snapshot PRIVATE
    -Wall -Wextra -Werror -ffp-contract=off)
if(WIN32)
    target_link_libraries(test_mem_snapshot PRIVATE ws2_32) # winsock2 shim
endif()
add_test(NAME mem_snapshot COMMAND test_mem_snapshot)

# memory game launch config (pure env parsing, no SDL/GL)
add_executable(test_mem_config test_mem_config.c
    ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_config.c)
target_include_directories(test_mem_config PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/memory_game)
target_compile_options(test_mem_config PRIVATE -Wall -Wextra -Werror)
add_test(NAME mem_config COMMAND test_mem_config)

# Stage 1 exit: authoritative online Memory over loopback — two client
# sessions play a REAL server process ($<TARGET_FILE:mem_server>) to a
# verified winner, one client drops mid-game, a rejoining client gets a
# mid-game STATE snapshot and the game resumes to completion.
# NOT WIN32: this suite FORKS mem_server, signals it with SIGTERM and reaps it
# with waitpid - POSIX process control the Win32 API does not offer in the same
# shape. mem_server is POSIX-only for the same reason (a windows server is later
# work), so on Windows there is neither a server to play nor a way to script
# one. The engine's netcode still COMPILES there - mem_net.c is portable by
# design and that is what the Windows job checks - only this harness does not.
if(NOT WIN32)
    add_executable(test_mem_net test_mem_net.c
        ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_sim.c
        ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_net.c)
    target_include_directories(test_mem_net PRIVATE
        ${CMAKE_SOURCE_DIR}/examples/memory_game)
    target_link_libraries(test_mem_net PRIVATE ame::3d)
    target_compile_options(test_mem_net PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
endif()

# mem_server comes from the memory_game example, which is SKIPPED when render
# is absent. Registering the test anyway fails at GENERATE time with "No target
# mem_server" - a message that names neither the switch nor the module.
# mem_server is built by the top level ONLY when examples are off; otherwise it
# comes from the memory_game example. Either way, if render is absent the
# example is skipped and there is no server to play.
if(WIN32)
    # Registered rather than omitted, with the reason printed at configure
    # time: a suite that silently disappears from the count is how netcode
    # coverage vanishes without anyone noticing.
    message(STATUS "tests: 'mem_net' SKIPPED on Windows - it forks mem_server "
                   "and signals it (POSIX process control); the netcode itself "
                   "still compiles and is built here")
    add_test(NAME mem_net COMMAND ${CMAKE_COMMAND} -E echo
        "mem_net skipped: forks a POSIX server process")
    set_tests_properties(mem_net PROPERTIES DISABLED TRUE)
elseif(("render" IN_LIST AME_ABSENT_COMPONENTS OR "audio" IN_LIST AME_ABSENT_COMPONENTS)
       AND NOT AME_MEM_SERVER_INTERNAL)
    message(STATUS "tests: skipping 'mem_net' - it plays the memory_game "
                   "server, which is absent because a component it needs "
                   "(render/audio) is OFF")
else()
    add_test(NAME mem_net COMMAND test_mem_net $<TARGET_FILE:mem_server>)
    set_tests_properties(mem_net PROPERTIES TIMEOUT 180)
endif()

# text layout (pure CPU; glyph metrics from the baked atlas)
ame_test_needs(_ok_text text)
if(_ok_text)
add_executable(test_text test_text.c)
target_link_libraries(test_text PRIVATE ame::3d ame_font)
add_test(NAME text COMMAND test_text)
endif()

# runtime OBJ reader (levels.txt dev path): CPU-only; asserts the
# dual-path contract by memcmp against the assimp2c-baked cube
add_executable(test_obj test_obj.c)
target_link_libraries(test_obj PRIVATE ame::3d)
add_test(NAME obj COMMAND test_obj)

# the OBJ loader's READ verdict: a short read and a failed read must both
# be errors, not a truncated mesh reported as a successful load. The fault
# is injected into the loader's own source (the test_save_fault.c pattern),
# because a short read cannot be produced by reading a real file.
#
# The device-error case needs a POSIX descriptor, so it is skipped on
# Windows (the case prints "skipped"); the short-read case runs everywhere.
if(TARGET ame_comp_mesh_3d AND NOT EMSCRIPTEN)
    add_executable(test_obj_fault test_obj_fault.c)
    target_link_libraries(test_obj_fault PRIVATE ame::mesh_3d)
    target_compile_options(test_obj_fault PRIVATE -Wall -Wextra -Werror)
    add_test(NAME obj_fault COMMAND test_obj_fault)
endif()

# prefab registry: marker name / kind prefix -> spawn callback
add_executable(test_prefab test_prefab.c)
target_link_libraries(test_prefab PRIVATE ame::3d)
# the marker-name fixture (#221): the .obj is the load-time reality, the
# .expected sidecar is the verdict table the grammar is asserted against
target_compile_definitions(test_prefab PRIVATE
    AME_MARKER_OBJ="${CMAKE_SOURCE_DIR}/tests/assets/marker_names.obj"
    AME_MARKER_EXPECT="${CMAKE_SOURCE_DIR}/tests/assets/marker_names.expected")
add_test(NAME prefab COMMAND test_prefab)

# #219 SHIP STRIP: AME_PREFAB_DEBUG=0 must compile the name surface out
# ENTIRELY. Two configure-time probes are the enforcement: the stripped
# form must build (probe A: header + src/prefab.c under the flag), and
# any TU that TOUCHES the name API under the flag must NOT (probe B).
# A leak fails configuration, not some later review.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/prefab_strip_ok.c"
    "#include <ame/prefab.h>\n#if AME_PREFAB_DEBUG\n#error flag not applied\n#endif\nint main(void){return 0;}\n")
try_compile(AME_PREFAB_STRIP_BUILDS
    "${CMAKE_CURRENT_BINARY_DIR}/prefab_strip_ok_build"
    SOURCES "${CMAKE_CURRENT_BINARY_DIR}/prefab_strip_ok.c"
            "${CMAKE_SOURCE_DIR}/src/prefab.c"
    CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${CMAKE_SOURCE_DIR}/include"
    COMPILE_DEFINITIONS -DAME_3D=1 -DAME_PREFAB_DEBUG=0
    OUTPUT_VARIABLE AME_PREFAB_STRIP_A_OUT)
if(NOT AME_PREFAB_STRIP_BUILDS)
    message(FATAL_ERROR
        "AME_PREFAB_DEBUG=0 does not build (prefab.h #219):\n${AME_PREFAB_STRIP_A_OUT}")
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/prefab_strip_leak.c"
    "#include <ame/prefab.h>\nint main(void){ (void)&ame_prefab_spawn; (void)&ame_prefab_match; (void)&ame_prefab_validate_name; return 0; }\n")
try_compile(AME_PREFAB_STRIP_LEAKS
    "${CMAKE_CURRENT_BINARY_DIR}/prefab_strip_leak_build"
    SOURCES "${CMAKE_CURRENT_BINARY_DIR}/prefab_strip_leak.c"
    CMAKE_FLAGS "-DINCLUDE_DIRECTORIES=${CMAKE_SOURCE_DIR}/include"
    COMPILE_DEFINITIONS -DAME_3D=1 -DAME_PREFAB_DEBUG=0
    OUTPUT_VARIABLE AME_PREFAB_STRIP_B_OUT)
if(AME_PREFAB_STRIP_LEAKS)
    message(FATAL_ERROR
        "AME_PREFAB_DEBUG=0 still exposes the name surface (prefab.h #219):"
        "the ship strip leaked\n${AME_PREFAB_STRIP_B_OUT}")
endif()

# the stripped configuration, compiled and run (its source makes NO
# reference to the name API - doing so is the probe-B compile error)
add_executable(test_prefab_ship test_prefab_ship.c "${CMAKE_SOURCE_DIR}/src/prefab.c")
target_link_libraries(test_prefab_ship PRIVATE ame::3d)
target_compile_definitions(test_prefab_ship PRIVATE AME_PREFAB_DEBUG=0)
add_test(NAME prefab_ship COMMAND test_prefab_ship)

# step policy + sim clock (time.h): due steps, the overload gate, pause,
# scale, variable mode, long-run drift. Pure arithmetic - drives the loop
# contract headless with synthetic wall-clock deltas.
add_executable(test_time test_time.c)
target_link_libraries(test_time PRIVATE ame::2d)
target_compile_definitions(test_time PRIVATE AME_2D=1)
add_test(NAME time COMMAND test_time)

# coordinate-space contract (coords.h): sign + round-trip of every conversion
add_executable(test_coords test_coords.c)
target_link_libraries(test_coords PRIVATE ame::2d)
target_compile_definitions(test_coords PRIVATE AME_2D=1)
add_test(NAME coords COMMAND test_coords)

# module coverage that was MISSING until now (measured 2026-11-17: both
# src/tilemap.c and src/events.c shipped with zero tests). Both are pure
# CPU/logic-thread suites: the tilemap DRAW half stays in test_render_2d.
ame_test_needs(_ok_tilemap tilemap)
if(_ok_tilemap)
add_executable(test_tilemap test_tilemap.c)
target_link_libraries(test_tilemap PRIVATE ame::2d)
target_compile_definitions(test_tilemap PRIVATE AME_2D=1)
add_test(NAME tilemap COMMAND test_tilemap)
endif()

# 1D replicated motion: pure functions, no transport, no GL. The vectors come
# from the JS implementation this was ported from (issue #243), so this suite
# is what makes "the port behaves like the original" checkable.
add_executable(test_net_1d test_net_1d.c)
target_link_libraries(test_net_1d PRIVATE ame::net_2d)
target_compile_definitions(test_net_1d PRIVATE AME_2D=1)
add_test(NAME net_1d COMMAND test_net_1d)

# vshadow: vertex-projected shadows. Pure CPU (projection math, silhouette
# cancellation, the soft coverage field) - no GL, no rp, so the suite runs
# headless like net_1d and pins the ported disk_alpha profile exactly.
add_executable(test_vshadow test_vshadow.c)
target_link_libraries(test_vshadow PRIVATE ame::vshadow_2d)
target_compile_definitions(test_vshadow PRIVATE AME_2D=1)
add_test(NAME vshadow COMMAND test_vshadow)

# vshadow vs a RAY-TRACED reference: per-texel stratified light-disk
# sampling with two-sided triangle hits is the ground truth for "how soft
# should this be". Pins the field approximation to it on the cursor-cone
# scene: hard contact at the near-touching tip, travel-scaled widening
# toward the floating rim, solid core (no interior-chord suppression).
# --dump DIR writes reference-quality PPMs for visual review.
add_executable(test_vshadow_rt test_vshadow_rt.c)
target_link_libraries(test_vshadow_rt PRIVATE ame::vshadow_2d)
target_compile_definitions(test_vshadow_rt PRIVATE AME_2D=1)
add_test(NAME vshadow_rt COMMAND test_vshadow_rt)

add_executable(test_events test_events.c)
target_link_libraries(test_events PRIVATE ame::2d Threads::Threads)
target_compile_definitions(test_events PRIVATE AME_2D=1)
add_test(NAME events COMMAND test_events)

# v1 debug overlay registry (watch list -> trunk text at draw time)
ame_test_needs(_ok_debug_watch debug_watch)
if(_ok_debug_watch)
add_executable(test_debug_watch test_debug_watch.c)
target_link_libraries(test_debug_watch PRIVATE ame::3d)
add_test(NAME debug_watch COMMAND test_debug_watch)
endif()

# Biscuit Fuel sim on trunk (GL-free): level via OBJ marker names ->
# prefab, drive, burn fuel, win. The render half is the headless
# screenshot smoke; this is the playable-loop bar in ctest.
set(BF ${CMAKE_SOURCE_DIR}/examples/biscuit)
# these compile Biscuit's bf_audio.c, so they need the audio component too -
# `ame::2d` alone stopped carrying it the moment AME_WITH_AUDIO=OFF was real.
ame_test_needs(_ok_biscuit_sim audio)
if(_ok_biscuit_sim)
add_executable(test_biscuit_sim test_biscuit_sim.c
    ${BF}/abilities.c
    ${BF}/bf_audio.c
    ${BF}/dialogue_manager.c
    ${BF}/gameplay.c
    ${BF}/level_gen.c
    ${BF}/phys_geo.c
    ${BF}/physics.c
    ${BF}/triggers.c
    ${BF}/entities/car.c
    ${BF}/entities/human.c)
target_include_directories(test_biscuit_sim PRIVATE ${BF} ${BF}/render)
target_link_libraries(test_biscuit_sim PRIVATE ame::2d Threads::Threads)
target_compile_definitions(test_biscuit_sim PRIVATE
    BF_LEVEL_OBJ="${CMAKE_SOURCE_DIR}/assets/level/biscuit.obj")
target_compile_options(test_biscuit_sim PRIVATE
    -Wall -Wextra -Werror -ffp-contract=off)
add_test(NAME biscuit_sim COMMAND test_biscuit_sim)
endif()  # _ok_biscuit_sim
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME biscuit_marker_ids COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_level_marker_ids.py)
endif()

if(_ok_save AND _ok_biscuit_sim)
    add_executable(test_biscuit_save test_biscuit_save.c
        ${BF}/save_game.c ${BF}/abilities.c ${BF}/bf_audio.c ${BF}/dialogue_manager.c
        ${BF}/gameplay.c ${BF}/level_gen.c ${BF}/phys_geo.c ${BF}/physics.c
        ${BF}/triggers.c ${BF}/entities/car.c ${BF}/entities/human.c)
    target_include_directories(test_biscuit_save PRIVATE ${BF} ${BF}/render)
    target_link_libraries(test_biscuit_save PRIVATE ame::2d Threads::Threads)
    target_compile_definitions(test_biscuit_save PRIVATE
        BF_LEVEL_OBJ="${CMAKE_SOURCE_DIR}/assets/level/biscuit.obj")
    target_compile_options(test_biscuit_save PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/biscuit_save_work")
    add_test(NAME biscuit_save COMMAND test_biscuit_save)
    set_tests_properties(biscuit_save PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/biscuit_save_work")
endif()


# golden render: headless EGL surfaceless + llvmpipe (Linux CI job).
# Keep this capability-gated: a developer machine without EGL development
# headers/library should still be able to build and run every CPU test.
if(UNIX AND NOT APPLE)
    find_path(AME_EGL_INCLUDE_DIR EGL/egl.h)
    find_library(AME_EGL_LIBRARY NAMES EGL)
    ame_test_needs(_ok_render render)
    if(AME_EGL_INCLUDE_DIR AND AME_EGL_LIBRARY AND _ok_render)
        add_executable(test_render test_render.c)
        target_link_libraries(test_render PRIVATE ame::3d ame_font
            ${AME_EGL_LIBRARY})
        target_include_directories(test_render PRIVATE
            ${AME_EGL_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/external/stb)
        target_compile_definitions(test_render PRIVATE SDL_MAIN_HANDLED=1)
        target_compile_options(test_render PRIVATE -Wno-error=implicit-function-declaration)

        add_executable(test_render_2d test_render_2d.c)
        target_link_libraries(test_render_2d PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_render_2d PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_render_2d PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_render_2d PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME render_2d COMMAND test_render_2d)

        # levels.txt CHECK made executable (#222): the dev OBJ path and the
        # assimp2c bake path deliver equivalent meshes through ONE
        # rp_push_mesh entry. The bakes are committed (builds without
        # Assimp - tools/CMakeLists.txt rule); the fixture paths are
        # compile definitions, same pattern as BF_LEVEL_OBJ.
        add_executable(test_mesh_equiv test_mesh_equiv.c)
        target_link_libraries(test_mesh_equiv PRIVATE ame::3d ${AME_EGL_LIBRARY})
        target_include_directories(test_mesh_equiv PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_mesh_equiv PRIVATE
            AME_EQUIV_NRM="${CMAKE_SOURCE_DIR}/tests/assets/equiv_nrm.obj"
            AME_EQUIV_NONRM="${CMAKE_SOURCE_DIR}/tests/assets/equiv_nonrm.obj"
            SDL_MAIN_HANDLED=1)
        target_compile_options(test_mesh_equiv PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME mesh_equiv COMMAND test_mesh_equiv)

        # tilemap drawing through the renderer: the bulk-run seam and the
        # culled draw, pinned byte-equal against the historical per-tile loop.
        add_executable(test_tilemap_render test_tilemap_render.c)
        target_link_libraries(test_tilemap_render PRIVATE ame::2d
            ${AME_EGL_LIBRARY})
        target_include_directories(test_tilemap_render PRIVATE
            ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_tilemap_render PRIVATE AME_2D=1
            SDL_MAIN_HANDLED=1)
        target_compile_options(test_tilemap_render PRIVATE
            -Wno-error=implicit-function-declaration)
        add_test(NAME tilemap_render COMMAND test_tilemap_render)

        # #208 section 3: the forward-lighting equation must not produce
        # NaN when the point light sits AT the fragment. The regression runs
        # the REAL baked lighting module in a compute kernel and reads the
        # result back - a shader defect cannot be pinned by a C mirror.
        add_executable(test_light_nan test_light_nan.c)
        target_link_libraries(test_light_nan PRIVATE ame::2d ame_font
            ${AME_EGL_LIBRARY})
        target_include_directories(test_light_nan PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_light_nan PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_light_nan PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME light_nan COMMAND test_light_nan)

        # docs/color.txt: the naive sRGB pipeline's conversion points -
        # the default-off pin (byte-identical), the linear blend, the
        # round trips, and the linear multiply (disjoint bands from the
        # old sRGB-space product).
        add_executable(test_srgb test_srgb.c)
        target_link_libraries(test_srgb PRIVATE ame::2d ame_font
            ${AME_EGL_LIBRARY})
        target_include_directories(test_srgb PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_srgb PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_srgb PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME srgb COMMAND test_srgb)

        # #208 section 10: the shadow term must scale with the surface's
        # albedo. The LIT shader subtracted the direct diffuse WITHOUT the
        # texture, so a shadowed TEXTURED surface was crushed to black; the
        # existing shadow case used rp_white_texture(), where the omission
        # cancels. This renders a real textured surface and measures the
        # shadowed pixel.
        add_executable(test_shadow_albedo test_shadow_albedo.c)
        target_link_libraries(test_shadow_albedo PRIVATE ame::3d ame_font
            ${AME_EGL_LIBRARY})
        target_include_directories(test_shadow_albedo PRIVATE
            ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_shadow_albedo PRIVATE SDL_MAIN_HANDLED=1)
        target_compile_options(test_shadow_albedo PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME shadow_albedo COMMAND test_shadow_albedo)

        # docs/compute.txt: the capability half of compute, on every
        # platform. Asserted both ways - a machine with compute proves the
        # fields are self-consistent and the ordinary render path is
        # unchanged; a machine without it proves rp_init still succeeds and
        # reports the absence instead of failing or pretending.
        add_executable(test_compute_caps test_compute_caps.c)
        target_link_libraries(test_compute_caps PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_compute_caps PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_compute_caps PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_compute_caps PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME compute_caps COMMAND test_compute_caps)

        # docs/compute.txt, the working half: a compute pass mutates object
        # state in INTEGER fixed point, and the result is compared against a C
        # reference byte for byte. Integers because shader floats are not
        # reproducible in general (a driver may fuse or reorder legally).
        add_executable(test_compute_transform test_compute_transform.c)
        target_link_libraries(test_compute_transform PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_compute_transform PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_compute_transform PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_compute_transform PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME compute_transform COMMAND test_compute_transform)

        # docs/compute_geometry.txt: a compute pass expands quads into
        # vertices, compared against the C expansion byte for byte.
        add_executable(test_compute_geometry test_compute_geometry.c)
        target_link_libraries(test_compute_geometry PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_compute_geometry PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_compute_geometry PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_compute_geometry PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME compute_geometry COMMAND test_compute_geometry)

        # docs/compute.txt: a MULTI-STEP GPU simulation compared against a C
        # reference, step by step, with an input script. This is the prerequisite
        # that document listed as missing before GPU-resident gameplay logic can
        # be trusted.
        add_executable(test_compute_sim test_compute_sim.c)
        target_link_libraries(test_compute_sim PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_compute_sim PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_compute_sim PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_compute_sim PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME compute_sim COMMAND test_compute_sim)

        add_executable(test_sort_pipeline test_sort_pipeline.c)
        target_link_libraries(test_sort_pipeline PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_sort_pipeline PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_sort_pipeline PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_sort_pipeline PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME sort_pipeline COMMAND test_sort_pipeline)

        add_executable(test_sort_switch test_sort_switch.c)
        target_link_libraries(test_sort_switch PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_sort_switch PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_sort_switch PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_sort_switch PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME sort_switch COMMAND test_sort_switch)

        add_executable(test_sort_scan test_sort_scan.c)
        target_link_libraries(test_sort_scan PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_sort_scan PRIVATE ${AME_EGL_INCLUDE_DIR})
        add_test(NAME sort_scan COMMAND test_sort_scan)

        add_executable(test_vbo_storage test_vbo_storage.c)
        target_link_libraries(test_vbo_storage PRIVATE ame::2d ${AME_EGL_LIBRARY})
        target_include_directories(test_vbo_storage PRIVATE ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_vbo_storage PRIVATE AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_vbo_storage PRIVATE -Wno-error=implicit-function-declaration)
        add_test(NAME vbo_storage COMMAND test_vbo_storage)















        add_test(NAME render COMMAND test_render)
        # WORKING_DIRECTORY is load-bearing, not tidiness: test_render.c writes
        # render_golden.png to its cwd, and ci.yml uploads build/render_golden.png.
        # With the default cwd (build/tests) the file was written somewhere the
        # upload step never looks, so upload-artifact's if-no-files-found: warn
        # swallowed it and the artifact shipped without the one render it claims
        # to capture. Verified absent from run 46296331621's screenshots artifact.
        set_tests_properties(render PROPERTIES
            WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
            ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")

        # S1: optional weak app_event/app_quit/app_resize + loud missing-resize
        # diagnostic when a camera is installed.
        # app_sdl.c brings up the audio backend (#134), so these need audio:
        # with AME_WITH_AUDIO=OFF they failed at link on audio_init rather than
        # being skipped, which is what the absence gate is for.
        ame_test_needs(_ok_app_probe audio)
        if(_ok_app_probe)
        add_executable(app_probe_optional app_probe_optional.c
            ${CMAKE_SOURCE_DIR}/src/app_sdl.c
            ${CMAKE_SOURCE_DIR}/src/app_runtime.c)
        target_link_libraries(app_probe_optional PRIVATE ame::2d)
        target_compile_definitions(app_probe_optional PRIVATE
            AME_2D=1 AME_INPUT_SDL=1)
        target_compile_options(app_probe_optional PRIVATE
            -Wall -Wextra -Werror -ffp-contract=off)

        add_executable(app_probe_missing_resize app_probe_missing_resize.c
            ${CMAKE_SOURCE_DIR}/src/app_sdl.c
            ${CMAKE_SOURCE_DIR}/src/app_runtime.c)
        target_link_libraries(app_probe_missing_resize PRIVATE ame::2d)
        target_compile_definitions(app_probe_missing_resize PRIVATE
            AME_2D=1 AME_INPUT_SDL=1)
        target_compile_options(app_probe_missing_resize PRIVATE
            -Wall -Wextra -Werror -ffp-contract=off)
        endif()  # _ok_app_probe

        # app_hooks drives both probes, so it only exists when they do.
        if(_ok_app_probe)
        add_executable(test_app_hooks test_app_hooks.c)
        target_compile_options(test_app_hooks PRIVATE
            -Wall -Wextra -Werror -ffp-contract=off)
        add_test(NAME app_hooks COMMAND test_app_hooks
            $<TARGET_FILE:app_probe_optional>
            $<TARGET_FILE:app_probe_missing_resize>)
        set_tests_properties(app_hooks PROPERTIES TIMEOUT 30)
        endif()  # _ok_app_probe
        # 8x8 MICRO GOLDEN. The same engine-to-GL path as `render` - vertex
        # transform, tint, blend, layer order, readback - at 1/640 the pixels.
        # It exists for runs where the RASTERISER is the cost rather than the
        # engine: under valgrind the only driver is llvmpipe, and a 256x160
        # golden spends its minutes inside Mesa. At 8x8 every quadrant is an
        # exact 4x4 block of whole pixels, so coverage is integer and the
        # expected colour of each pixel is computed in C from the same
        # constants the scene is built from - no baked blob, so a failure
        # names the stage instead of saying "the image changed".
        #
        # NOT labelled "gl": this is the suite a run should keep when it drops
        # the class, and it is cheap enough to run everywhere.
        add_executable(test_render_micro test_render_micro.c)
        target_link_libraries(test_render_micro PRIVATE ame::2d ame_font
            ${AME_EGL_LIBRARY})
        target_include_directories(test_render_micro PRIVATE
            ${AME_EGL_INCLUDE_DIR})
        target_compile_definitions(test_render_micro PRIVATE
            AME_2D=1 SDL_MAIN_HANDLED=1)
        target_compile_options(test_render_micro PRIVATE
            -Wno-error=implicit-function-declaration)
        add_test(NAME render_micro COMMAND test_render_micro)
        set_tests_properties(render_micro PROPERTIES LABELS "micro")

        # LABELS "gl": every suite between here and the gate above creates a
        # surfaceless EGL context and drives a real GL pipeline through
        # llvmpipe. That makes their cost a property of the SOFTWARE RASTERISER
        # rather than of engine code, which is the distinction a run needs to
        # be able to act on: `ctest -LE gl` for a run that wants the engine
        # without Mesa, `ctest -L gl` for the reverse.
        #
        # FIFTEEN, and the count is the point: the first version of this list
        # said thirteen and left tilemap_render out, so the valgrind sweep kept
        # paying 14.5 s for it - the fourth most expensive suite in the sweep,
        # at 64x64, i.e. llvmpipe's startup and not its pixels. The second said
        # fourteen and left mesh_equiv out (it landed in #279 after the list
        # was written, and the links_egl check below named it on every valgrind
        # run until this line - which is the check earning its keep). The list
        # is still names, so the doc sentence that used to be here ("named as a
        # class, not as names kept in step by hand") was describing an intention
        # rather than the file. The sweep now checks it mechanically: any suite
        # whose binary links libEGL and is neither labelled gl nor render_micro
        # is reported by name in the valgrind job.
        #
        # app_hooks is deliberately NOT here: it drives the app probes, and its
        # GL use is incidental to what it asserts.
        set_tests_properties(render render_2d mesh_equiv light_nan srgb
            shadow_albedo compute_caps compute_transform compute_geometry
            compute_sim sort_pipeline sort_switch sort_scan vbo_storage
            tilemap_render
            PROPERTIES LABELS "gl")

    else()
        message(STATUS "tests: EGL render tests skipped (need EGL headers and library)")
    endif()
endif()

# opus decode test: needs opusfile (engine feature) + the asset baked
# by tools/mkopus_sine (needs the opus ENCODER). Same optional-dep
# pattern as the cglm oracle below.
if(OPUSFILE_FOUND AND OPUS_FOUND)
    add_executable(test_audio_opus test_audio_opus.c)
    target_link_libraries(test_audio_opus PRIVATE ame::3d)
    target_include_directories(test_audio_opus PRIVATE
        ${CMAKE_SOURCE_DIR}/tests/assets)
    add_test(NAME audio_opus COMMAND test_audio_opus)
    add_dependencies(test_audio_opus bake_opus_asset)
else()
    message(STATUS "tests: opus test skipped (needs libopusfile-dev + libopus-dev)")
endif()

# math parity vs cglm (oracle + perf table; cglm is a TEST-ONLY dep)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(CGLM QUIET cglm)
endif()
if(CGLM_FOUND)
    add_executable(test_math_cglm test_math_cglm.c)
    target_link_libraries(test_math_cglm PRIVATE ame::3d ${CGLM_LIBRARIES})
    target_include_directories(test_math_cglm PRIVATE ${CGLM_INCLUDE_DIRS})
    # THE PARITY PIN, ARMED (issue #3, 7676583593 + PR #331): contraction
    # off AND FMA disarmed where the toolchain has it. Measured on CI
    # (Ubuntu gcc 15.2): __FMA__ is already defined at the DEFAULT baseline,
    # so "not enabling FMA" is no longer enough - a parity TU must turn it
    # OFF. tools/fp_pin_check.sh's Part A proves the guards and this pin
    # agree. -mno-fma is probe-gated: unknown on non-x86 toolchains.
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-mno-fma AME_HAVE_MNO_FMA)
    target_compile_options(test_math_cglm PRIVATE -ffp-contract=off)
    if(AME_HAVE_MNO_FMA)
        target_compile_options(test_math_cglm PRIVATE -mno-fma)
    endif()
    add_test(NAME math_cglm COMMAND test_math_cglm)
else()
    message(STATUS "ame: cglm not found - math parity oracle test skipped")
endif()
ame_require_dep("${CGLM_FOUND}" "cglm"
    "apt install libcglm-dev: test_math_cglm is the parity oracle that checks "
    "the engine math against an independent implementation")

# dialogue (needs libfyaml - conditional like the engine module)
ame_test_needs(_ok_dialogue dialogue)
if(_ok_dialogue AND FYAML_FOUND)
    add_executable(test_dialogue test_dialogue.c)
    target_link_libraries(test_dialogue PRIVATE ame::3d ${FYAML_LIBRARIES})
    target_include_directories(test_dialogue PRIVATE ${FYAML_INCLUDE_DIRS})
    target_compile_definitions(test_dialogue PRIVATE
        SDL_MAIN_HANDLED=1 CMAKE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME dialogue COMMAND test_dialogue)
endif()

# dialogue RUNTIME walker on a dlg2c-baked scene, NO libfyaml, NO parser -
# the walker/loader split's regression pin (#8 S21). Builds wherever the
# WALKER does (everything except AME_WITH_DIALOGUE=OFF), including builds
# where dialogue_yaml.c is filtered out (armeabi-v7a, wasm), which is
# exactly the configuration it exists to prove.
if(_ok_dialogue)
    add_executable(test_dialogue_rt test_dialogue_rt.c)
    target_link_libraries(test_dialogue_rt PRIVATE ame::3d)
    target_compile_definitions(test_dialogue_rt PRIVATE SDL_MAIN_HANDLED=1)
    target_compile_options(test_dialogue_rt PRIVATE -Wall -Wextra -Werror)
    add_test(NAME dialogue_rt COMMAND test_dialogue_rt)
endif()

# editor caret contract - compiled from the REAL app source (not a
# replica): two-ways law (drawn caret == pen where a new symbol
# lands; caret left of new ink), determinism, midpoint hit-tests.
# it is compiled from the editor's own source, so it needs whatever the editor
# needs (text, and text needs render)
ame_test_needs(_ok_editor text render)
if(_ok_editor)
    add_executable(test_editor_geom
        ${CMAKE_SOURCE_DIR}/examples/text_editor/ed_app.c
        app_services_stub.c)
    target_compile_definitions(test_editor_geom PRIVATE
        AME_2D=1 AME_INPUT_SDL=1 AME_ED_SELFTEST=1)
    target_link_libraries(test_editor_geom PRIVATE ame::2d ame_font)
    target_compile_options(test_editor_geom PRIVATE
        -Wall -Wextra -Werror -ffp-contract=off)
    add_test(NAME editor_geom COMMAND test_editor_geom)
endif()
