# text_pad - multi-line text editor: undo, in-app clipboard, save/load, scrolling.
# Built only on the public ame-next API (baked FreeType font atlas, no SDL_ttf).
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(text_pad pad_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(text_pad PRIVATE ame::2d ame_font)
target_compile_definitions(text_pad PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(text_pad PRIVATE -Wall -Wextra -Werror -ffp-contract=off)

# logic test: edits, navigation, indent, undo/redo, find, limits, save/load (no window)
if(AME_BUILD_TESTS)
    add_executable(text_pad_logic_test test_pad_logic.c)
    target_link_libraries(text_pad_logic_test PRIVATE ame::2d ame_font)
    target_compile_definitions(text_pad_logic_test PRIVATE AME_INPUT_SDL=1 AME_2D=1)
    target_compile_options(text_pad_logic_test PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
    add_test(NAME text_pad_logic COMMAND text_pad_logic_test)
endif()
