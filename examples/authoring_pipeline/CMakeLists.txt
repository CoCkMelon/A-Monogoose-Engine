# authoring_pipeline - the marker authoring chain as a runnable reference
# (#223): .obj -> marker tier -> prefab registry -> sidecar tunables, with
# the failure output on screen. No gameplay; the load path is the example.
set(AME_APP_NEEDS_COMPONENTS render text)
ame_add_app(authoring_pipeline pipeline_app.c ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_link_libraries(authoring_pipeline PRIVATE ame::2d ame_font)
target_compile_definitions(authoring_pipeline PRIVATE
    AME_INPUT_SDL=1 AME_2D=1
    # the fixtures travel with the SOURCE, like the tests' fixture defines
    AME_PIPELINE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_options(authoring_pipeline PRIVATE -Wall -Wextra -Werror -ffp-contract=off)

# generated-artifact drift gate (#220 idiom): editing the sidecar without
# regenerating scene_ids.h/scene_vars.h breaks the build here and in CI.
add_custom_target(authoring_pipeline_sidecar_check ALL
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/gen_sidecar.py --check
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    VERBATIM)
add_dependencies(authoring_pipeline authoring_pipeline_sidecar_check)
