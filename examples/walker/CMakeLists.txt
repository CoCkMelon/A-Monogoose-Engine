# walker — the S18 vertical slice: greybox level baked from OBJ tiers,
# a kinematic actor walking it, and the third-person follow camera with
# the guards + occlusion arm. 3D, render + text are the only extras.
set(AME_APP_NEEDS_COMPONENTS render text)
ame_add_app(walker walker_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(walker PRIVATE ame::3d)
target_compile_definitions(walker PRIVATE AME_INPUT_SDL=1 AME_3D=1)
target_compile_options(walker PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
