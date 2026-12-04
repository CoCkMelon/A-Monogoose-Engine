# Biscuit Fuel — the game-lineage vertical slice ported onto trunk:
# app_* hooks (loop.txt), trunk renderer (rp_push_*), trunk text HUD,
# trunk pools/prefab, and the dual geometry path (runtime OBJ in dev,
# baked level_gen arrays as the cook fallback). Folder split kept as the
# template for games: gameplay/ sim vs render/ vs entities/.

find_package(Threads REQUIRED)
# the umbrella is "everything present"; name what the SOURCE actually uses
# so the app is skipped with a reason when a component is AME_WITH_*=OFF
# bf_audio.c calls audio_new_synth: the audio component is a real dependency,
# and leaving it off this line made -DAME_WITH_AUDIO=OFF fail at LINK with
# "undefined reference to audio_new_synth" instead of skipping the app.
set(AME_APP_NEEDS_COMPONENTS render text audio)
ame_add_app(biscuit
    abilities.c
    app.c
    bf_audio.c
    dialogue_manager.c
    gameplay.c
    input.c
    level_gen.c
    phys_geo.c
    physics.c
    triggers.c
    ui.c
    entities/car.c
    entities/human.c
    render/pipeline.c
    ${AME_BOOTSTRAP_SRC})
if(AME_ADD_APP_SKIPPED)
    return()
endif()
target_include_directories(biscuit PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/render)
# Threads::Threads dropped: sim.h used to lock a raw pthread_mutex_t and now
# locks an SDL_Mutex, which comes with ame::2d. Keeping the link would hide the
# next accidental pthread dependency on a platform that has no pthreads.
target_link_libraries(biscuit PRIVATE ame::2d ame_comp_audio_2d ame_font)
target_compile_definitions(biscuit PRIVATE AME_INPUT_SDL=1)
# Native desktop example only. No browser IDBFS lifecycle is wired here.
# Turning AME_WITH_SAVE off keeps the original app, without save controls.
if(TARGET ame_comp_save_2d AND NOT EMSCRIPTEN AND NOT ANDROID)
    target_sources(biscuit PRIVATE save_game.c)
    target_compile_definitions(biscuit PRIVATE BF_WITH_SAVE=1)
endif()
# One native desktop settings binding; no browser IDBFS lifecycle here.
if(TARGET ame_comp_settings_2d AND NOT EMSCRIPTEN AND NOT ANDROID)
    target_sources(biscuit PRIVATE watch_settings.c settings_screen.c)
    target_compile_definitions(biscuit PRIVATE BF_WITH_SETTINGS=1)
endif()
# dev path: the level OBJ straight from the source tree, so editing the
# export + hot reload needs no recompile and no rebake (levels.txt)
target_compile_definitions(biscuit PRIVATE
    BF_LEVEL_OBJ="${CMAKE_SOURCE_DIR}/assets/level/biscuit.obj")
target_compile_options(biscuit PRIVATE -Wall -Wextra -Werror -ffp-contract=off)
