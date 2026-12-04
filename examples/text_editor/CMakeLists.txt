# text_editor — editing buffer + caret + selection through the ONE
# batch (A-Monogoose port; baked font atlas instead of SDL_ttf)
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(text_editor ed_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(text_editor PRIVATE ame::2d ame_font)
target_compile_definitions(text_editor PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(text_editor PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
