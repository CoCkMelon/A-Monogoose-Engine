# tilemap_render — .tmj through the one batch (A-Monogoose port)
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(tilemap_render tile_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(tilemap_render PRIVATE ame::2d)
target_compile_definitions(tilemap_render PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(tilemap_render PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
# asset lands beside the binary (sample.tmj opens relative to cwd)
file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/sample.tmj DESTINATION ${CMAKE_CURRENT_BINARY_DIR})
