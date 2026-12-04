# raymarch_arcade — the master's SDF game as a CPU shader into ONE
# dynamic texture + one batch quad (A-Monogoose port)
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(raymarch_arcade rm_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(raymarch_arcade PRIVATE ame::2d m)
target_compile_definitions(raymarch_arcade PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(raymarch_arcade PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
