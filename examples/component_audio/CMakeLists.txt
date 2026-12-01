# Proves the Allegro component model end to end: this game links ONLY audio
# (plus the fs/error core it sits on) - no renderer, no geometry, no text.
add_executable(component_audio audio_only_app.c)
# ame_core carries the substrate (error/fs/time/math headers) every component
# needs; audio is the component under test. Deliberately NOT ame::2d/3d.
# SDL3 (${AME_SDL3_LINK}) and -lm are inherited PUBLICly from ame_comp_audio_2d,
# so Release builds with SDL3::SDL3-static never collide with SDL3::SDL3.
target_link_libraries(component_audio PRIVATE ame_comp_audio_2d)
target_include_directories(component_audio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
