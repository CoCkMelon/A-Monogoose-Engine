# benches — microbenchmarks for the ame-next C core (this branch).
#
# bench_core: single headless binary, no GL/SDL window needed. Times the
# hot subsystems (math, pool, events, geometry, input, snapshot, audio
# mixer, text layout, mem sim). Prints ns/op + ops/sec as a plain table
# so results paste straight into BENCH_REPORT.md.
#
# bench_render_sort: compares render-batch sort kernels (old linked-list
# counting sort vs new prefix-sum counting sort) on synthetic keys —
# no GL context needed, same key distribution as rp_end_frame.
#
# Both are Release-optimised (-O3) even in Debug configures so numbers
# are comparable; FP flags stay pinned (-ffp-contract=off).

# bench_core times the text layout too, so it needs text (and therefore
# render). Same ABSENCE rule as the tests: skip, do not build something that
# cannot link.
if("text" IN_LIST AME_ABSENT_COMPONENTS OR "audio" IN_LIST AME_ABSENT_COMPONENTS)
    message(STATUS "benches: skipping 'bench_core' - it benches the audio "
                   "synth path and text, and AME_WITH_TEXT/AUDIO is OFF")
else()
add_executable(bench_core bench_core.c
    ${CMAKE_SOURCE_DIR}/examples/memory_game/mem_sim.c)
target_include_directories(bench_core PRIVATE
    ${CMAKE_SOURCE_DIR}/examples/memory_game)
target_link_libraries(bench_core PRIVATE ame::3d ame_font)
target_compile_definitions(bench_core PRIVATE AME_3D=1)
target_compile_options(bench_core PRIVATE -O3 -ffp-contract=off -Wall -Wextra -Werror)
endif()

add_executable(bench_render_sort bench_render_sort.c)
target_compile_options(bench_render_sort PRIVATE -O3 -ffp-contract=off -Wall -Wextra -Werror)

# #134: the audio-backend pipeline (submit paths, SPSC ring, mixer grains).
# Skips backends this build does not compile - same absence rule as
# test_audio_backend. Fast by design; see the source header.
if(NOT "audio" IN_LIST AME_ABSENT_COMPONENTS)
    add_executable(bench_audio_backend bench_audio_backend.c)
    target_link_libraries(bench_audio_backend PRIVATE ame::3d)
    target_compile_definitions(bench_audio_backend PRIVATE AME_3D=1)
    target_compile_options(bench_audio_backend PRIVATE
        -O3 -ffp-contract=off -Wall -Wextra -Werror)
    add_test(NAME bench_audio_backend COMMAND bench_audio_backend)
    # RESOURCE_LOCK audio_device: the other device opener in the tree is
    # tests/test_audio_backend.c, which takes the same lock. Only matters for
    # a run that includes benches (`ctest -LE bench` excludes this one) and
    # has another device user beside it, which is exactly what `--parallel`
    # creates.
    set_tests_properties(bench_audio_backend PROPERTIES
        LABELS "bench" RESOURCE_LOCK audio_device)
endif()

# `ctest -R bench` runs them (they always "pass"; output is the table).
if(NOT "text" IN_LIST AME_ABSENT_COMPONENTS AND NOT "audio" IN_LIST AME_ABSENT_COMPONENTS)
    add_test(NAME bench_core COMMAND bench_core)
endif()
add_test(NAME bench_render_sort COMMAND bench_render_sort)
set(_bench_tests bench_render_sort)
if(NOT "text" IN_LIST AME_ABSENT_COMPONENTS AND NOT "audio" IN_LIST AME_ABSENT_COMPONENTS)
    list(APPEND _bench_tests bench_core)
endif()
set_tests_properties(${_bench_tests} PROPERTIES LABELS "bench")

# Dependency cost only; no fs, settings validation, application or I/O work.
# Configure Release to optimize the linked parser as well as the bench.
add_executable(bench_toml bench_toml.c)
target_link_libraries(bench_toml PRIVATE ame_toml_private)
target_compile_options(bench_toml PRIVATE -O3 -Wall -Wextra -Werror)
add_test(NAME bench_toml COMMAND bench_toml)
set_tests_properties(bench_toml PROPERTIES LABELS "bench")

# #8 S21: authored-data load - runtime parse vs bake (dialogue libfyaml vs
# dlg2c, levels ame_obj_parse vs level_to_c.py, settings create+validate+
# bind vs a static generated ame_setting_info table). Fixtures are shipped
# shape (benches/fixtures/ + assets/level/biscuit.obj + the biscuit
# settings catalog). Needs the obj/settings/mesh components; the dialogue
# LOADER is optional - without libfyaml the bench reports the loader rows
# as n/a and measures the dlg2c-baked runtime path instead (the walker/
# loader split). Always run from the repo root (fixture paths are
# relative); ctest does that via WORKING_DIRECTORY.
set(_bench_data_available TRUE)
foreach(_dep obj settings mesh dialogue)
    if(_dep IN_LIST AME_ABSENT_COMPONENTS)
        set(_bench_data_available FALSE)
    endif()
endforeach()
if(_bench_data_available)
    add_executable(bench_data bench_data.c
        fixtures/dialogue_small_baked.c
        fixtures/dialogue_medium_baked.c
        fixtures/dialogue_large_baked.c)
    target_link_libraries(bench_data PRIVATE ame::3d)
    if(FYAML_FOUND)
        target_compile_definitions(bench_data PRIVATE AME_BENCH_HAVE_FYAML=1)
    endif()
    target_compile_options(bench_data PRIVATE
        -O3 -ffp-contract=off -Wall -Wextra -Werror)
    add_test(NAME bench_data COMMAND bench_data)
    set_tests_properties(bench_data PROPERTIES LABELS "bench"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
else()
    message(STATUS "benches: skipping 'bench_data' - needs obj, settings,"
                   " mesh and dialogue components")
endif()

# App-owned persistence paths; skip if any used engine component is absent.
# Release is needed for the linked engine and Biscuit sources, too.
set(_bench_biscuit_available TRUE)
foreach(_dep settings save audio mesh obj prefab)
    if(_dep IN_LIST AME_ABSENT_COMPONENTS)
        set(_bench_biscuit_available FALSE)
    endif()
endforeach()
if(_bench_biscuit_available AND NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    set(_bf ${CMAKE_SOURCE_DIR}/examples/biscuit)
    add_executable(bench_biscuit_persistence bench_biscuit_persistence.c
        ${_bf}/save_game.c ${_bf}/watch_settings.c ${_bf}/abilities.c ${_bf}/bf_audio.c
        ${_bf}/dialogue_manager.c ${_bf}/gameplay.c ${_bf}/level_gen.c ${_bf}/phys_geo.c
        ${_bf}/physics.c ${_bf}/triggers.c ${_bf}/entities/car.c ${_bf}/entities/human.c)
    target_include_directories(bench_biscuit_persistence PRIVATE ${_bf} ${_bf}/render)
    target_link_libraries(bench_biscuit_persistence PRIVATE ame::2d Threads::Threads)
    target_compile_definitions(bench_biscuit_persistence PRIVATE AME_2D=1
        BF_LEVEL_OBJ="${CMAKE_SOURCE_DIR}/assets/level/biscuit.obj")
    target_compile_options(bench_biscuit_persistence PRIVATE -O3 -ffp-contract=off -Wall -Wextra -Werror)
    if(Python3_Interpreter_FOUND)
        add_test(NAME bench_biscuit_persistence COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_biscuit_persistence.py $<TARGET_FILE:bench_biscuit_persistence>)
        set_tests_properties(bench_biscuit_persistence PROPERTIES LABELS "bench")
    endif()
endif()
