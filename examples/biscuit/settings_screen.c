#include "settings_screen.h"

#include <ame/error.h>
#include <ame/render.h>
#include <ame/text.h>

#include <stdio.h>
#include <string.h>

/* screen-space text draw, same path as ui.c (text.txt: (0,0) is the window
 * corner at any camera/size through rp_push_sprite_screen anchoring). */
static void draw(const char *txt, float x, float y, float scale,
                 const float tint[4], float layer, int align, int vw)
{
    ame_text_layout l = { 0 };
    if (text_layout(txt, 0, align, scale, AME_FONT_PIXEL, &l) < 0)
        return;
    if (align == AME_TEXT_ALIGN_C)
        x -= l.w * 0.5f;
    else if (align == AME_TEXT_ALIGN_R)
        x = (float)vw - x - l.w;
    ame_text_draw(&(ame_text_draw_arg){
        .layout = &l, .x = x, .y = y,
        .tint = { tint[0], tint[1], tint[2], tint[3] },
        .layer = layer,
        .face = AME_FONT_PIXEL,
    });
}

/* flat visible-row model: category order (category_at), one row per setting,
 * hidden rows excluded entirely (docs/settings.txt filter). */
static int visible_rows(const ame_settings *st)
{
    int n = 0;
    for (size_t c = 0; c < ame_settings_category_count(st); ++c) {
        ame_setting_category cat;
        if (!ame_settings_category_at(st, c, &cat))
            continue;
        for (size_t k = 0; k < cat.count; ++k) {
            ame_setting_info info;
            if (ame_settings_info_at(st, cat.first + k, &info) &&
                info.support != AME_SETTING_HIDDEN)
                ++n;
        }
    }
    return n;
}

static bool nth_visible(const ame_settings *st, int row, size_t *out_index,
                        size_t *out_cat)
{
    int n = 0;
    for (size_t c = 0; c < ame_settings_category_count(st); ++c) {
        ame_setting_category cat;
        if (!ame_settings_category_at(st, c, &cat))
            continue;
        for (size_t k = 0; k < cat.count; ++k) {
            ame_setting_info info;
            if (!ame_settings_info_at(st, cat.first + k, &info) ||
                info.support == AME_SETTING_HIDDEN)
                continue;
            if (n == row) {
                *out_index = cat.first + k;
                *out_cat = c;
                return true;
            }
            ++n;
        }
    }
    return false;
}

void bf_screen_init(BfSettingsScreen *s, ame_settings *settings)
{
    s->settings = settings;
    s->open = false;
    s->row = 0;
    s->notice[0] = 0;
}

void bf_screen_set_open(BfSettingsScreen *s, bool open)
{
    s->open = open;
    s->notice[0] = 0;
    if (open) {
        int n = s->settings ? visible_rows(s->settings) : 0;
        if (s->row >= n)
            s->row = n > 0 ? n - 1 : 0;
    }
}

static void notice(BfSettingsScreen *s, const char *msg)
{
    snprintf(s->notice, sizeof s->notice, "%s", msg);
}

static void value_text(const ame_settings *st, const ame_setting_info *info,
                       char *buf, size_t cap)
{
    ame_setting_value v;
    if (!ame_settings_pending(st, info->id, &v)) {
        snprintf(buf, cap, "?");
        return;
    }
    switch (info->type) {
    case AME_SETTING_BOOL:
        snprintf(buf, cap, "%s", v.as.b ? "on" : "off");
        break;
    case AME_SETTING_INT:
        snprintf(buf, cap, "%lld%s%s", (long long)v.as.i, info->unit ? " " : "",
                 info->unit ? info->unit : "");
        break;
    case AME_SETTING_FLOAT:
        snprintf(buf, cap, "%.3g%s%s", v.as.f, info->unit ? " " : "",
                 info->unit ? info->unit : "");
        break;
    default:
        snprintf(buf, cap, "%s", v.as.s ? v.as.s : "");
        break;
    }
}

static void edit(BfSettingsScreen *s, const ame_setting_info *info, int dir)
{
    ame_settings *st = s->settings;
    if (info->support != AME_SETTING_IMPLEMENTED) {
        notice(s, info->support == AME_SETTING_UNSUPPORTED_BUILD
                      ? "Unavailable in this build."
                      : "Not implemented yet.");
        return;
    }
    ame_setting_value v;
    if (!ame_settings_pending(st, info->id, &v))
        return;
    switch (info->type) {
    case AME_SETTING_BOOL:
        v.as.b = !v.as.b;
        break;
    case AME_SETTING_ENUM: {
        size_t n = info->option_count, at = 0;
        for (size_t i = 0; i < n; ++i) {
            const char *opt = ame_settings_option_at(st, info->id, i);
            if (opt && v.as.s && !strcmp(opt, v.as.s)) {
                at = i;
                break;
            }
        }
        at = (at + (dir > 0 ? 1 : n - 1)) % (n ? n : 1);
        v.as.s = ame_settings_option_at(st, info->id, at);
        break;
    }
    case AME_SETTING_INT: {
        double step = info->has_step ? info->step.as.i : 1.0;
        double next = (double)v.as.i + (dir > 0 ? step : -step);
        if (info->has_min && next < (double)info->min.as.i)
            next = (double)info->min.as.i;
        if (info->has_max && next > (double)info->max.as.i)
            next = (double)info->max.as.i;
        v.as.i = (int64_t)next;
        break;
    }
    case AME_SETTING_FLOAT: {
        double step = info->has_step ? info->step.as.f : 0.1;
        double next = v.as.f + (dir > 0 ? step : -step);
        if (info->has_min && next < info->min.as.f)
            next = info->min.as.f;
        if (info->has_max && next > info->max.as.f)
            next = info->max.as.f;
        v.as.f = next;
        break;
    }
    default:
        notice(s, "Text values are read-only here.");
        return;
    }
    if (!ame_settings_set(st, info->id, &v))
        notice(s, "Edit rejected.");
    else
        s->notice[0] = 0;
}

void bf_screen_input(BfSettingsScreen *s, bool up, bool down, bool left,
                     bool right)
{
    if (!s->open || !s->settings)
        return;
    int n = visible_rows(s->settings);
    if (n <= 0)
        return;
    if (up) {
        s->row = (s->row + n - 1) % n;
        s->notice[0] = 0;
    }
    if (down) {
        s->row = (s->row + 1) % n;
        s->notice[0] = 0;
    }
    if (left || right) {
        size_t index, cat;
        if (nth_visible(s->settings, s->row, &index, &cat)) {
            ame_setting_info info;
            if (ame_settings_info_at(s->settings, index, &info))
                edit(s, &info, right ? 1 : -1);
        }
    }
}

int bf_screen_selected_category(const BfSettingsScreen *s)
{
    if (!s->open || !s->settings)
        return -1;
    size_t index, cat;
    if (!nth_visible(s->settings, s->row, &index, &cat))
        return -1;
    return (int)cat;
}

void bf_screen_render(const BfSettingsScreen *s, int vw, int vh)
{
    if (!s->open || !s->settings)
        return;
    const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const float gold[4] = { 1.0f, 0.85f, 0.3f, 1.0f };
    const float dim[4] = { 0.62f, 0.66f, 0.72f, 1.0f };
    const float red[4] = { 0.95f, 0.35f, 0.28f, 1.0f };
    char line[160], val[96];

    /* the screen dogfoods the live ui.text_scale row (read every frame). */
    float scale = 1.4f;
    ame_setting_value tv;
    if (ame_settings_effective(s->settings, "ui.text_scale", &tv) &&
        tv.type == AME_SETTING_INT)
        scale = 1.4f * (float)tv.as.i / 100.0f;

    draw("SETTINGS", 24.0f, 24.0f, scale * 1.4f, gold, 46,
         AME_TEXT_ALIGN_L, vw);
    draw("F10 CLOSE", (float)vw - 24.0f, 28.0f, scale, dim, 46,
         AME_TEXT_ALIGN_R, vw);

    float y = 64.0f + scale * 8.0f;
    float row_h = 13.0f * scale + 12.0f;
    int row = 0;
    for (size_t c = 0; c < ame_settings_category_count(s->settings); ++c) {
        ame_setting_category cat;
        if (!ame_settings_category_at(s->settings, c, &cat))
            continue;
        bool any = false;
        for (size_t k = 0; k < cat.count; ++k) {
            ame_setting_info info;
            if (ame_settings_info_at(s->settings, cat.first + k, &info) &&
                info.support != AME_SETTING_HIDDEN)
                any = true;
        }
        if (!any)
            continue;
        snprintf(line, sizeof line, "%s", cat.label ? cat.label : cat.name);
        draw(line, 24.0f, y, scale * 1.15f, dim, 46, AME_TEXT_ALIGN_L, vw);
        y += row_h;
        for (size_t k = 0; k < cat.count; ++k) {
            ame_setting_info info;
            if (!ame_settings_info_at(s->settings, cat.first + k, &info) ||
                info.support == AME_SETTING_HIDDEN)
                continue;
            value_text(s->settings, &info, val, sizeof val);
            const float *tint = white;
            if (info.support != AME_SETTING_IMPLEMENTED)
                tint = dim;
            else if (row == s->row)
                tint = gold;
            snprintf(line, sizeof line, "%s%s %s   %s%s",
                     row == s->row ? "> " : "  ", info.label, val,
                     info.dirty ? "*" : "",
                     info.support == AME_SETTING_IMPLEMENTED
                         ? ""
                         : (info.support == AME_SETTING_UNSUPPORTED_BUILD
                                ? "  [this build]"
                                : "  [not implemented]"));
            draw(line, 24.0f, y, scale, tint, 46, AME_TEXT_ALIGN_L, vw);
            y += row_h;
            ++row;
        }
    }
    if (s->notice[0])
        draw(s->notice, 24.0f, y + 6.0f, scale, red, 46, AME_TEXT_ALIGN_L, vw);
    draw("UP/DOWN MOVE  LEFT/RIGHT EDIT  ENTER APPLY  BKSP REVERT  F9 RESET "
         "GROUP  F8 SAVE  1/2/3 PRESET",
         24.0f, (float)vh - 28.0f, scale * 0.85f, dim, 46, AME_TEXT_ALIGN_L,
         vw);
}
