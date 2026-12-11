/* ame-next — dialogue RUNTIME walker (dialogue.txt).
 *
 * THIS FILE IS THE ZERO-DEPENDENCY HALF. It walks an already-loaded
 * ame_dialogue_scene - a game that consumes dlg2c-baked scenes links this
 * file and nothing else (no libfyaml, no parser), which is what makes the
 * baked path measurable and shippable on targets without libfyaml
 * (armeabi-v7a, wasm). The YAML loader lives in dialogue_yaml.c and is
 * the only part that needs libfyaml; without it this walker still builds.
 *
 * The split (2026-12, #8 S21 readiness) is mechanical: helpers scpy and
 * the four entry points moved here unchanged. */
#include "ame/dialogue.h"

#include <string.h>

static void scpy(char *dst, const char *src, int cap) {
    if (!dst || cap <= 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    int i = 0;
    for (; src[i] && i < cap - 1; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

const ame_dlg_line *ame_dlg_start(ame_dialogue_rt *rt,
                                  const ame_dialogue_scene *s) {
    if (!rt || !s || s->count == 0)
        return NULL;
    rt->scene = s;
    rt->cur = 0;
    rt->finished = false;
    memset(rt->fired_on, 0, sizeof rt->fired_on);
    return &s->line[0];
}

const ame_dlg_line *ame_dlg_advance(ame_dialogue_rt *rt) {
    if (!rt || rt->finished || !rt->scene)
        return NULL;
    if (ame_dlg_has_choices(rt))
        return &rt->scene->line[rt->cur]; /* wait for a select */
    if (rt->cur + 1 >= rt->scene->count) {
        rt->finished = true;
        return NULL;
    }
    rt->cur++;
    return &rt->scene->line[rt->cur];
}

const ame_dlg_line *ame_dlg_select(ame_dialogue_rt *rt, int choice) {
    if (!rt || rt->finished || !ame_dlg_has_choices(rt))
        return NULL;
    const ame_dlg_line *l = &rt->scene->line[rt->cur];
    if (choice < 0 || choice >= l->choice_count)
        return NULL;
    const char *target = l->choice[choice].target;
    if (!target[0]) { /* no target: ends the branch/scene */
        rt->finished = true;
        return NULL;
    }
    for (int i = 0; i < rt->scene->count; i++)
        if (!strcmp(rt->scene->line[i].label, target)) {
            rt->cur = i;
            return &rt->scene->line[i];
        }
    rt->finished = true; /* dangling label: end rather than crash */
    return NULL;
}

int ame_dlg_take_events(ame_dialogue_rt *rt, char out[][AME_DLG_NAME],
                        int cap) {
    if (!rt || !rt->scene || rt->finished || !out || cap <= 0)
        return 0;
    if (rt->cur < 0 || rt->cur >= rt->scene->count)
        return 0;
    const ame_dlg_line *l = &rt->scene->line[rt->cur];
    int n = 0;
    if (!rt->fired_on[rt->cur]) {
        rt->fired_on[rt->cur] = true;
        for (int i = 0; i < l->on_count && n < cap; i++)
            scpy(out[n++], l->on[i], AME_DLG_NAME);
    }
    return n;
}
