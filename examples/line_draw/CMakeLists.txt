# line_draw — freehand lines as thin quads in the one batch
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(line_draw line_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(line_draw PRIVATE ame::2d)
target_compile_definitions(line_draw PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(line_draw PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
