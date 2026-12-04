#ifndef BF_SETTINGS_SCREEN_H
#define BF_SETTINGS_SCREEN_H

/* Procedural, data-driven settings screen (docs/settings.txt): walks the
 * settings manifest in category order and renders one control row per
 * setting. Bounded tabular renderer only - rows and groups, no nesting.
 * All value state lives in the ame_settings object; this module owns just
 * the selection and a transient notice line. Edits stage pending values;
 * nothing here applies, resets or saves on its own - app.c owns those keys
 * so persistence and commits stay explicit. */
#include <ame/settings.h>
#include <stdbool.h>

typedef struct BfSettingsScreen {
    ame_settings *settings; /* borrowed; owned by the watch glue */
    bool open;
    int row;                /* flat visible-row index (hidden rows excluded) */
    char notice[96];
} BfSettingsScreen;

void bf_screen_init(BfSettingsScreen *s, ame_settings *settings);
void bf_screen_set_open(BfSettingsScreen *s, bool open);

/* One step per pressed input frame. up/down move the selection; left/right
 * edit the selected value (bool/enum cycle, int/float step, string is
 * read-only in v0). Edits on unsupported/unbound rows are refused with a
 * notice. */
void bf_screen_input(BfSettingsScreen *s, bool up, bool down, bool left,
                     bool right);

/* Category index (category_at order) of the selected row, for the indexed
 * per-category reset; -1 when nothing is selectable. */
int bf_screen_selected_category(const BfSettingsScreen *s);

/* Screen-space text rendering via the trunk text module. */
void bf_screen_render(const BfSettingsScreen *s, int vw, int vh);

#endif /* BF_SETTINGS_SCREEN_H */
