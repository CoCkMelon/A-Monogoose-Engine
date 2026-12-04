# audio_ray — occlusion raytracer visualization (A-Monogoose port)
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(audio_ray ray_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(audio_ray PRIVATE ame::2d ame_comp_audio_2d ame_comp_audio_ray_2d ame_comp_geometry_2d)
target_compile_definitions(audio_ray PRIVATE AME_INPUT_SDL=1 AME_2D=1)
target_compile_options(audio_ray PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
