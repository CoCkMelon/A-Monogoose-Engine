# Proves the Allegro component model end to end: this game links ONLY audio
# (plus the fs/error core it sits on) - no renderer, no geometry, no text.
#
# DECLARED NEED + SKIP. Without these, `-DAME_WITH_AUDIO=OFF` configured a target
# that links ame_comp_audio_2d while that component does not exist, and the build
# failed on a missing <ame/ame.h> instead of saying "audio is switched off" -
# which is exactly the outcome the AME_WITH_* absence gate exists to prevent.
set(AME_APP_NEEDS_COMPONENTS audio)
ame_add_app(component_audio audio_only_app.c)
if(AME_ADD_APP_SKIPPED)
    return()
endif()
# ame_core carries the substrate (error/fs/time/math headers) every component
# needs; audio is the component under test. Deliberately NOT ame::2d/3d.
# SDL3 (${AME_SDL3_LINK}) and -lm are inherited PUBLICly from ame_comp_audio_2d,
# so Release builds with SDL3::SDL3-static never collide with SDL3::SDL3.
target_link_libraries(component_audio PRIVATE ame_comp_audio_2d)
target_include_directories(component_audio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
