# render_targets — the whole offscreen story in one small app: draw into a
# target and sample it, write a DEPTH-ONLY map and shadow with it, and present
# the frame from a target instead of the window.
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(render_targets rt_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(render_targets PRIVATE ame::2d)
target_compile_definitions(render_targets PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(render_targets PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
