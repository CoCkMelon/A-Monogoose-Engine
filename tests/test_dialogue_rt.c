/* test_dialogue_rt — the dialogue WALKER with zero dependencies.
 *
 * This suite is the walker/loader split's regression pin (#8 S21): a
 * dlg2c-BAKED scene (a plain const initializer, exactly what
 * tools/dlg2c.c emits) must run through ame_dlg_start/advance/select/
 * take_events with NO libfyaml and NO parser linked. It builds in every
 * configuration - including armeabi-v7a and wasm builds where the YAML
 * loader is filtered out entirely - which is what makes the baked
 * dialogue path measurable and shippable there.
 */
#include "utest.h"

#include <string.h>

#include <ame/dialogue.h>

/* a baked scene in dlg2c's output shape */
static const ame_dialogue_scene BAKED = {
    .name = "rt_test",
    .speaker_count = 2,
    .alias = { "A", "B" },
    .display = { "Ada", "Bea" },
    .count = 5,
    .line = {
        { .speaker = "A", .text = "hello", .label = "start",
          .on_count = 1, .on = { "evt_open" }, .choice_count = 0 },
        { .speaker = "B", .text = "pick", .label = "hub",
          .on_count = 0, .choice_count = 2,
          .choice = { { "yes", "yes_path" }, { "no", "" } } },
        { .speaker = "A", .text = "yes!", .label = "yes_path",
          .on_count = 1, .on = { "evt_yes" }, .choice_count = 0 },
        { .speaker = "A", .text = "again", .label = "loop",
          .on_count = 0, .choice_count = 1,
          .choice = { { "back", "hub" } } },
        { .speaker = "B", .text = "bye", .label = "end",
          .on_count = 1, .on = { "evt_bye" }, .choice_count = 0 },
    },
};

static int walk_linear(void) {
    UT_CASE("baked scene: start/advance walks lines and finishes");
    ame_dialogue_rt rt;
    const ame_dlg_line *l = ame_dlg_start(&rt, &BAKED);
    UT_ASSERT(l && !strcmp(l->label, "start"));
    l = ame_dlg_advance(&rt);
    UT_ASSERT(l && !strcmp(l->label, "hub"));
    /* hub has choices: advance must wait for a select */
    UT_ASSERT(ame_dlg_advance(&rt) == l);
    UT_ASSERT(!ame_dlg_select(&rt, 1)); /* "no" has no target: ends */
    UT_ASSERT(rt.finished);
    return 0;
}

static int walk_branch(void) {
    UT_CASE("baked scene: select jumps to the label, events fire once");
    ame_dialogue_rt rt;
    char evs[4][AME_DLG_NAME];
    const ame_dlg_line *l = ame_dlg_start(&rt, &BAKED);
    UT_ASSERT(l != NULL);
    UT_ASSERTF(ame_dlg_take_events(&rt, evs, 4) == 1, "first line's on");
    UT_ASSERTF(ame_dlg_take_events(&rt, evs, 4) == 0, "events fire ONCE");
    ame_dlg_advance(&rt); /* -> hub */
    l = ame_dlg_select(&rt, 0); /* "yes" -> yes_path */
    UT_ASSERT(l && !strcmp(l->label, "yes_path"));
    UT_ASSERTF(ame_dlg_take_events(&rt, evs, 4) == 1
               && !strcmp(evs[0], "evt_yes"),
               "the branch line's event fires with its name");
    l = ame_dlg_advance(&rt); /* linear continuation: -> loop */
    UT_ASSERT(l && !strcmp(l->label, "loop"));
    l = ame_dlg_select(&rt, 0); /* back to hub (label jump) */
    UT_ASSERT(l && !strcmp(l->label, "hub"));
    return 0;
}

static int walk_refusals(void) {
    UT_CASE("baked scene: refusals and dangling targets end, not crash");
    ame_dialogue_rt rt;
    UT_ASSERT(ame_dlg_start(&rt, NULL) == NULL);
    ame_dialogue_scene empty = { .count = 0 };
    UT_ASSERT(ame_dlg_start(&rt, &empty) == NULL);
    UT_ASSERT(ame_dlg_advance(NULL) == NULL);
    UT_ASSERT(ame_dlg_select(NULL, 0) == NULL);

    /* a dangling label ends the scene rather than wandering */
    static const ame_dialogue_scene DANGLING = {
        .count = 2,
        .line = {
            { .speaker = "A", .text = "q", .label = "q",
              .choice_count = 1, .choice = { { "go", "nowhere" } } },
            { .speaker = "A", .text = "r", .label = "r" },
        },
    };
    UT_ASSERT(ame_dlg_start(&rt, &DANGLING) != NULL);
    UT_ASSERT(ame_dlg_select(&rt, 0) == NULL && rt.finished);
    /* out-of-range select is refused while choices are pending */
    UT_ASSERT(ame_dlg_start(&rt, &DANGLING) != NULL);
    UT_ASSERT(ame_dlg_select(&rt, 7) == NULL && !rt.finished);
    return 0;
}

int main(void) {
    if (walk_linear())   return 1;
    if (walk_branch())   return 1;
    if (walk_refusals()) return 1;
    return ut_done("test_dialogue_rt");
}
