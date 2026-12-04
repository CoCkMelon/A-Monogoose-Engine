# solar_cpu — GPU builds the mesh once, the CPU moves the bodies every frame.
# name what the SOURCE uses so the app is skipped with a reason when a
# component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(solar_cpu solar_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(solar_cpu PRIVATE ame::2d)
target_compile_definitions(solar_cpu PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(solar_cpu PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
