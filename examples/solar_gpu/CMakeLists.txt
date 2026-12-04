# solar_gpu — everything on the GPU: meshes, textures, per-frame simulation and
# input handling all live in compute shaders.
# name what the SOURCE uses so the app is skipped with a reason when a
# component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(solar_gpu solar_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(solar_gpu PRIVATE ame::2d)
target_compile_definitions(solar_gpu PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(solar_gpu PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
