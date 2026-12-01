# Component proof 2: geometry ONLY. No renderer, no audio, no text, no window.
# A collision/level-validation tool is the natural shape for this - it runs in
# CI, it needs the broadphase, and it has no business linking a GL renderer.
add_executable(component_geometry geo_only_app.c)
target_link_libraries(component_geometry PRIVATE ame_comp_geometry_2d)
if(UNIX AND NOT APPLE)
    target_link_libraries(component_geometry PRIVATE m)
endif()
