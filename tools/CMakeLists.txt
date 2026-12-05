# tools — BUILD-TIME host tools (never linked into the engine).
# The font bakers rasterize through FreeType (host dependency; system
# package, same precedent as libfyaml in build.txt). They are our own code
# with no vendored includes left, so they compile warnings-as-errors.
# Under a CROSS build (e.g. MinGW-w64 CI job) the host bakers cannot run:
# the generated arrays are COMMITTED, so ame_font below compiles them
# directly and every bake executable/custom command stays out.
#
# AME_FONT_FROM_COMMITTED makes that same path available to a NATIVE build
# that has no host FreeType and does not need the bakers. The windows clang CI
# job is exactly that case: its claim is that the engine's C23 sources compile
# natively for Windows, and the bakers are build-time tools outside that claim.
# It is an opt-in rather than a silent fallback, so a real desktop build still
# gets find_package(Freetype REQUIRED) and still re-bakes when a font or a
# baker changes - the committed arrays are a deliberate choice, never a way for
# a missing dependency to pass unnoticed.
if(CMAKE_CROSSCOMPILING OR AME_FONT_FROM_COMMITTED)
    add_library(ame_font STATIC ${CMAKE_SOURCE_DIR}/generated/font_atlas.c)
    set_target_properties(ame_font PROPERTIES EXPORT_NAME font)
    target_include_directories(ame_font PUBLIC
        $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/generated>
        $<INSTALL_INTERFACE:include/ame/generated>)
    target_sources(ame_font PRIVATE
        ${CMAKE_SOURCE_DIR}/generated/font_atlas_dsdf.c
        ${CMAKE_SOURCE_DIR}/generated/font_atlas_hires.c
        ${CMAKE_SOURCE_DIR}/generated/shaders_gen.c)
    target_compile_options(ame_font PRIVATE -w) # generated data: silence
    return()
endif()

find_package(Freetype REQUIRED)

add_executable(bake_font bake_font.c)
target_link_libraries(bake_font PRIVATE Freetype::Freetype)
target_compile_options(bake_font PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
if(UNIX AND NOT APPLE)
    target_link_libraries(bake_font PRIVATE m)
endif()
set_target_properties(bake_font PROPERTIES C_STANDARD 23)

# generate the atlas at build time; regenerate when font/tool change
set(AME_FONT_PX 32 CACHE STRING "baked font pixel size")
add_custom_command(
    OUTPUT  ${CMAKE_SOURCE_DIR}/generated/font_atlas.c
            ${CMAKE_SOURCE_DIR}/generated/font_atlas.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/generated
    COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_SOURCE_DIR}/generated
            $<TARGET_FILE:bake_font> ${CMAKE_SOURCE_DIR}/assets/fonts/Unifont.otf
            ${AME_FONT_PX} font_atlas ame_font AME_FONT 1.0 1024 1024 mono
    DEPENDS bake_font ${CMAKE_SOURCE_DIR}/assets/fonts/Unifont.otf
    COMMENT "baking font atlas (${AME_FONT_PX}px)"
    VERBATIM)
add_custom_target(generated_font DEPENDS ${CMAKE_SOURCE_DIR}/generated/font_atlas.c)

# hires coverage atlas: the SMOOTH text face (text.txt). DejaVuSans at
# 64px over a 2048 atlas, layout metrics divided back to 32px units so
# text keeps its size while sampling 2x cells through the plain
# textured pipeline (bilinear, no shader reconstruction).
add_custom_command(
    OUTPUT  ${CMAKE_SOURCE_DIR}/generated/font_atlas_hires.c
            ${CMAKE_SOURCE_DIR}/generated/font_atlas_hires.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/generated
    COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_SOURCE_DIR}/generated
            $<TARGET_FILE:bake_font> ${CMAKE_SOURCE_DIR}/assets/fonts/DejaVuSans.ttf
            64 font_atlas_hires ame_hires AME_HIRES 2 2048 2048
    DEPENDS bake_font ${CMAKE_SOURCE_DIR}/assets/fonts/DejaVuSans.ttf
    COMMENT "baking hires font atlas (DejaVuSans 64px)"
    VERBATIM)
add_custom_target(generated_font_hires
    DEPENDS ${CMAKE_SOURCE_DIR}/generated/font_atlas_hires.c)

# DSDF baker (dense first-order distance fields; Acta Cybernetica 25,
# 2021). bakes DejaVuSans -> RGBA atlas (R=dist GB=gradient) + metrics.
add_executable(bake_font_dsdf bake_font_dsdf.c)
target_link_libraries(bake_font_dsdf PRIVATE Freetype::Freetype)
target_compile_options(bake_font_dsdf PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
if(UNIX AND NOT APPLE)
    target_link_libraries(bake_font_dsdf PRIVATE m)
endif()
set_target_properties(bake_font_dsdf PROPERTIES C_STANDARD 23)
add_custom_command(
    OUTPUT  ${CMAKE_SOURCE_DIR}/generated/font_atlas_dsdf.c
            ${CMAKE_SOURCE_DIR}/generated/font_atlas_dsdf.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/generated
    COMMAND ${CMAKE_COMMAND} -E chdir ${CMAKE_SOURCE_DIR}/generated
            $<TARGET_FILE:bake_font_dsdf> ${CMAKE_SOURCE_DIR}/assets/fonts/DejaVuSans.ttf
            font_atlas_dsdf
    DEPENDS bake_font_dsdf ${CMAKE_SOURCE_DIR}/assets/fonts/DejaVuSans.ttf
    COMMENT "baking DSDF font atlas (DejaVuSans)"
    VERBATIM)
add_custom_target(generated_font_dsdf
    DEPENDS ${CMAKE_SOURCE_DIR}/generated/font_atlas_dsdf.c)

# shader baker: shaders/*.glsl -> generated/shaders_gen.c/.h (the GLSL
# lives in SEPARATE FILES; the baked C table is what ships). NOTE: the
# file list is explicit - adding a NEW shader module needs a CMake
# reconfigure (touch any CMakeLists), editing one just rebuilds.
add_executable(bake_shaders bake_shaders.c)
target_compile_options(bake_shaders PRIVATE -Wall -Wextra -ffp-contract=off)
set_target_properties(bake_shaders PROPERTIES C_STANDARD 23)
set(AME_SHADER_FILES
    textured.vert textured.frag
    lit.vert lit.frag
    dsdf.vert dsdf.frag
    shadow_depth.vert shadow_depth.frag
    post.vert post.frag
    geom_expand.comp
    common/lighting.glsl common/shadow_recv.glsl common/dsdf.glsl
    common/color.glsl)
set(AME_SHADER_ARGS "")
set(AME_SHADER_PATHS "")
foreach(sh ${AME_SHADER_FILES})
    get_filename_component(sh_name "${sh}" NAME)
    list(APPEND AME_SHADER_ARGS "${sh_name}=${CMAKE_SOURCE_DIR}/shaders/${sh}")
    list(APPEND AME_SHADER_PATHS "${CMAKE_SOURCE_DIR}/shaders/${sh}")
endforeach()
add_custom_command(
    OUTPUT  ${CMAKE_SOURCE_DIR}/generated/shaders_gen.c
            ${CMAKE_SOURCE_DIR}/generated/shaders_gen.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/generated
    COMMAND $<TARGET_FILE:bake_shaders>
            ${CMAKE_SOURCE_DIR}/generated/shaders_gen ${AME_SHADER_ARGS}
    DEPENDS bake_shaders ${AME_SHADER_PATHS}
    COMMENT "baking shader modules (shaders/*.glsl)"
    VERBATIM)
add_custom_target(generated_shaders
    DEPENDS ${CMAKE_SOURCE_DIR}/generated/shaders_gen.c)

# static lib the engine/game links to get the baked arrays
add_library(ame_font STATIC ${CMAKE_SOURCE_DIR}/generated/font_atlas.c)
set_target_properties(ame_font PROPERTIES EXPORT_NAME font)
target_include_directories(ame_font PUBLIC
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/generated>
    $<INSTALL_INTERFACE:include/ame/generated>)
add_dependencies(ame_font generated_font)
target_sources(ame_font PRIVATE ${CMAKE_SOURCE_DIR}/generated/font_atlas_dsdf.c)
add_dependencies(ame_font generated_font_dsdf)
target_sources(ame_font PRIVATE ${CMAKE_SOURCE_DIR}/generated/font_atlas_hires.c)
add_dependencies(ame_font generated_font_hires)
target_sources(ame_font PRIVATE ${CMAKE_SOURCE_DIR}/generated/shaders_gen.c)
add_dependencies(ame_font generated_shaders)
target_compile_options(ame_font PRIVATE -w) # generated data: silence

# assimp2c: build-time model baker (levels.txt Assimp rule). Optional -
# baked outputs are COMMITTED (tests/assets/*.h), so the engine/tests
# build fine without Assimp; install libassimp-dev only to re-bake.
find_package(assimp QUIET)
if(assimp_FOUND)
    add_executable(assimp2c assimp2c.c)
    target_link_libraries(assimp2c PRIVATE assimp::assimp)
    # S5 fidelity probe: the throwaway reader behind the WP1a measurement. It
    # is built ONLY when Assimp is present, exactly like assimp2c, so a build
    # without libassimp is unchanged. Built rather than left to rot: it is
    # 200 lines of Assimp C API that would otherwise never see a compiler
    # again after the spike, and the S6 baker is going to be written against
    # the same API surface.
    add_executable(fidelity_probe fidelity/fidelity_probe.c)
    target_link_libraries(fidelity_probe PRIVATE assimp::assimp)
    message(STATUS "ame: assimp2c tool available (assimp ${assimp_VERSION})")
else()
    message(STATUS "ame: assimp not found - assimp2c tool skipped "
                   "(baked assets are committed)")
endif()
# opus asset baker: deterministic Ogg Opus test asset (libopus encoder
# + hand-muxed container). Output feeds tests/test_audio_opus.c.
if(PkgConfig_FOUND AND OPUS_FOUND)
    add_executable(mkopus_sine mkopus_sine.c)
    target_link_libraries(mkopus_sine PRIVATE ${OPUS_LIBRARIES} m)
    target_include_directories(mkopus_sine PRIVATE ${OPUS_INCLUDE_DIRS})
    add_custom_command(
        OUTPUT ${CMAKE_SOURCE_DIR}/tests/assets/baked_sine_opus.h
        COMMAND mkopus_sine ${CMAKE_SOURCE_DIR}/tests/assets/baked_sine_opus.h
        DEPENDS mkopus_sine mkopus_sine.c
        COMMENT "baking tests/assets/baked_sine_opus.h")
    add_custom_target(bake_opus_asset
        DEPENDS ${CMAKE_SOURCE_DIR}/tests/assets/baked_sine_opus.h)
endif()
