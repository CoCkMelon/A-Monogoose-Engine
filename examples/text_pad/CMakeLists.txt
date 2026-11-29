# text_pad - multi-line text editor: undo, in-app clipboard, save/load, scrolling.
# Built only on the public ame-next API (baked FreeType font atlas, no SDL_ttf).
ame_add_app(text_pad pad_app.c ${AME_BOOTSTRAP_SRC})
target_link_libraries(text_pad PRIVATE ame::2d ame_font)
target_compile_definitions(text_pad PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(text_pad PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
