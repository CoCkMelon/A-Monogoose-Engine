/* text_editor — port of A-Monogoose text_editor onto ame-next.
 *
 * Editing buffer + caret + mouse selection, rendered with the
 * engine's baked-atlas text module through the ONE batch (master
 * used a font library plus a second solid-color shader; ours is one batch:
 * glyphs AND caret/selection rects are quads in it).
 *
 * Layout is per line; text_layout gives per-glyph x, so caret and
 * selection rects are exact for ANY font. text_layout is pure CPU,
 * so BOTH sides keep their own geometry: the logic thread re-layouts
 * for mouse hit-testing, the render thread for drawing - no shared
 * arrays to race. State crosses via the engine seqlock snapshot
 * {rev, text, caret, selection}. Typing is raw-scancode ASCII (the
 * engine input surface - the equivalent of master's xkb path). */
#include <ame/app.h>
#include <ame/ame.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/render.h>
#include <ame/text.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIEW_W 1280
#define VIEW_H 720
#define BUF_CAP (1 << 15)
#define MAX_LINES 512
#define PAD 24.0f

/* --- published editing state (logic -> render, seqlock) ------------------ */
typedef struct {
    uint32_t rev; /* bumped on every edit/caret move */
    uint32_t len;
    char text[BUF_CAP];
    int caret;              /* flat byte index */
    int sel_start, sel_end; /* flat indices, start <= end; equal = no sel */
} ed_snap_t;
AME_SNAP_DEFINE(ed_snap_t)

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static ed_snap_t_snap SNAP;

/* --- per-thread line geometry (text_layout is pure CPU) ------------------- */
typedef struct {
    ame_text_layout lay[MAX_LINES];
    int line_of[MAX_LINES]; /* flat BYTE index at each line start */
    int line_count;
    float line_h;
    char text[BUF_CAP];     /* the bytes the geom was built from */
    int len;
} ed_geom;

/* byte <-> glyph-column maps, mirroring src/text.c's utf8_next
 * exactly. el[] is per GLYPH; the caret is per BYTE - conflating
 * them (an ASCII habit) is the Cyrillic caret bug the two-ways
 * test caught. */
/* byte -> element column and back, through the layout's OWN src_byte
 * anchors (el[].src_byte = byte offset of each element's codepoint).
 * The old pure-UTF-8 stepper re-derived columns tag-blind: with tabs,
 * CRs or consumed markup the two alphabets desynced and the caret froze
 * while ink kept moving. Anchors make the map exact BY CONSTRUCTION. */
static int glyph_cols(const ed_geom *g, int line, int byte_idx) {
    const ame_text_layout *lay = &g->lay[line];
    /* anchors are LOCAL to the line slice; byte_idx is buffer-global */
    uint32_t local = (uint32_t)(byte_idx - g->line_of[line]);
    int lo = 0, hi = lay->count;
    while (lo < hi) { /* first element with src_byte >= local */
        int m = (lo + hi) / 2;
        if (lay->el[m].src_byte < local)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}
static int byte_at_glyph(const ed_geom *g, int line, int col) {
    const ame_text_layout *lay = &g->lay[line];
    if (col < lay->count)
        return g->line_of[line] + (int)lay->el[col].src_byte;
    /* EOL: the newline byte itself (or buffer end) */
    return (line + 1 < g->line_count) ? g->line_of[line + 1] - 1 : g->len;
}

/* Each line is laid out ALONE. The buffer is terminated IN PLACE at
 * the newline (both sides own their copy: logic edits `buf`, render
 * owns `cur.text`), then restored - text_layout would otherwise keep
 * consuming the following lines as sub-lines of ONE layout, and the
 * element at the EOL column would be the NEXT line's first glyph at
 * x~0: the caret at any non-final line's end jumped to the left
 * margin (the "too left" bug), and hit-tests past a line's end read
 * garbage positions. */
/* THE EDITOR'S FACE, chosen once at startup and passed to every layout and
 * draw by name (text.h: the face is an argument, not a mode). One variable
 * the app owns, read at each call site - not engine state that a draw
 * elsewhere can change. */
static int g_face = AME_FONT_PIXEL;

static void geom_rebuild(ed_geom *g, char *text, int len) {
    g->line_h = text_line_h(g_face);
    g->line_count = 0;
    int start = 0;
    for (int i = 0; i <= len && g->line_count < MAX_LINES; i++) {
        if (i == len || text[i] == '\n') {
            char saved = text[i];
            text[i] = '\0';
            g->line_of[g->line_count] = start;
            text_layout_plain(text + start, 0.0f, AME_TEXT_ALIGN_L,
                               1.0f, g_face, &g->lay[g->line_count]);
            text[i] = saved;
            g->line_count++;
            start = i + 1;
        }
    }
    memcpy(g->text, text, (size_t)len);
    g->text[len] = '\0';
    g->len = len;
}

/* flat index -> px (x within line, y top of line); both sides use this
 * on their OWN geometry */
static void index_to_px(const ed_geom *g, int idx, float *x, float *y) {
    int l = 0;
    while (l + 1 < g->line_count && g->line_of[l + 1] <= idx)
        l++;
    int col = glyph_cols(g, l, idx); /* BYTES -> glyph column */
    const ame_text_layout *lay = &g->lay[l];
    /* BOTH coordinates are PAD-relative (the same basis
       ame_text_draw uses: origin + PAD + pen). The historic
       "caret 24px too left" was exactly this inconsistency: x was a
       raw pen, y carried PAD - every internal A/B check passed
       because both sides were wrong by the same constant, and only
       comparing the DRAWN bar against the DRAWN ink exposed it. */
    *x = PAD + (col < lay->count ? lay->el[col].x : lay->w);
    *y = PAD + l * g->line_h;
}

static int mouse_to_index(const ed_geom *g, float mx, float my) {
    if (g->line_count == 0)
        return 0;
    int l = (int)((my - PAD) / g->line_h);
    if (l < 0)
        l = 0;
    if (l >= g->line_count)
        l = g->line_count - 1;
    const ame_text_layout *lay = &g->lay[l];
    float lx = mx - PAD;
    if (lx <= 0 || lay->count == 0)
        return g->line_of[l];
    int col = lay->count;
    for (int i = 0; i < lay->count; i++) {
        /* glyph i occupies pen el[i].x .. next pen (w at EOL): land
           BEFORE it when clicked in the left half of its advance */
        float pen1 = (i + 1 < lay->count) ? lay->el[i + 1].x : lay->w;
        float mid = 0.5f * (lay->el[i].x + pen1);
        if (lx < mid) {
            col = i;
            break;
        }
    }
    return byte_at_glyph(g, l, col); /* glyph column -> BYTE */
}

/* --- logic-side editor state ---------------------------------------------- */
static char buf[BUF_CAP];
static int buf_len, caret, sel_anchor, sel_start, sel_end, sel_active;
static uint32_t pub_rev;
static ed_geom logic_geom;
static uint32_t geom_rev = 0xFFFFFFFFu;

static void sel_normalize(void) {
    sel_start = sel_anchor;
    sel_end = caret;
    if (sel_start > sel_end) {
        int t = sel_start;
        sel_start = sel_end;
        sel_end = t;
    }
}
static void sel_clear(void) {
    sel_active = 0;
    sel_start = sel_end = sel_anchor = caret;
}
static void del_selection(void) {
    if (!sel_active || sel_start == sel_end)
        return;
    memmove(buf + sel_start, buf + sel_end, (size_t)(buf_len - sel_end));
    buf_len -= sel_end - sel_start;
    buf[buf_len] = 0;
    caret = sel_start;
    sel_clear();
}
static void insert_char(char c) {
    if (sel_active)
        del_selection();
    if (buf_len + 1 >= BUF_CAP)
        return;
    memmove(buf + caret + 1, buf + caret, (size_t)(buf_len - caret));
    buf[caret++] = c;
    buf_len++;
    buf[buf_len] = 0;
}
static void backspace(void) {
    if (sel_active) {
        del_selection();
        return;
    }
    if (caret <= 0)
        return;
    /* The caret is a BYTE index, and the byte before it is the LAST byte of
     * the glyph that ends there. So the walk-back starts at that byte and
     * steps over the CONTINUATION bytes before it - which is the same
     * alignment the arrow keys use (see AME_KEY_LEFT below).
     *
     * It used to start AT THE CARET and look only at continuation bytes, so
     * on ASCII it never moved and the function deleted NOTHING, and on a
     * multi-byte glyph it stopped one byte past the lead byte, deleting
     * only the continuation bytes and leaving an orphaned lead byte in the
     * buffer. Both failures are silent: the buffer stays NUL-terminated
     * and the caret stays in range, so the text simply does not change. */
    int start = caret - 1;
    while (start > 0 && (buf[start] & 0xC0) == 0x80)
        start--;
    memmove(buf + start, buf + caret, (size_t)(buf_len - caret));
    buf_len -= caret - start;
    caret = start;
    buf[buf_len] = 0;
}

static char map_key(int k, bool shift) {
    if (k >= AME_KEY_A && k <= AME_KEY_Z)
        return (char)((shift ? 'A' : 'a') + (k - AME_KEY_A));
    if (k >= AME_KEY_1 && k <= AME_KEY_9)
        return shift ? ")!@#$%^&*"[k - AME_KEY_1]
                     : (char)('1' + (k - AME_KEY_1));
    if (k == AME_KEY_0)
        return shift ? ')' : '0';
    switch (k) {
    case AME_KEY_SPACE: return ' ';
    case AME_KEY_MINUS: return shift ? '_' : '-';
    case AME_KEY_EQUALS: return shift ? '+' : '=';
    case AME_KEY_LEFTBRACKET: return shift ? '{' : '[';
    case AME_KEY_RIGHTBRACKET: return shift ? '}' : ']';
    case AME_KEY_SEMICOLON: return shift ? ':' : ';';
    case AME_KEY_APOSTROPHE: return shift ? '"' : '\'';
    case AME_KEY_COMMA: return shift ? '<' : ',';
    case AME_KEY_PERIOD: return shift ? '>' : '.';
    case AME_KEY_SLASH: return shift ? '?' : '/';
    case AME_KEY_BACKSLASH: return shift ? '|' : '\\';
    case AME_KEY_GRAVE: return shift ? '~' : '`';
    default: return 0;
    }
}

static uint8_t prev_keys[AME_KEYS_MAX];
static bool prev_left;

/* loop declaration (app.h, loop.txt): this app is stepped at a fixed rate,
 * so dt is exactly 1/hz every call and replays stay frame-rate independent.
 * ame_loop_defaults() = FIXED 1000 Hz, 4-step gate: copy and change hz. */
ame_loop_desc app_loop(void) {
    return ame_loop_defaults();
}

int app_init(void) {
    if (!in_bind_key(AME_ACT_CANCEL, AME_KEY_ESCAPE)
        || !in_bind_button(AME_ACT_CONFIRM, AME_BTN_LEFT))
        return 1;
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = VIEW_W, .vh = VIEW_H,
        .pos = { (float)VIEW_W * 0.5f, (float)VIEW_H * 0.5f, 0 },
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1,
        .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    /* world (0,0) = window TOP-LEFT: pos = view center. Without
     * this the view centers on world origin and every sprite
     * pushed in window-px coordinates lands half a window off. */
ame_rp_desc d = {
        .width = VIEW_W, .height = VIEW_H,
        .max_quads = 16384,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .cam = CAM,
        .depth_test = false,
        .blend = true,
    };
    if (rp_init(&d))
        return 1;
    if (text_init(true) < 0) {
        printf("text_editor: font atlas unavailable\n");
        return 1;
    }
    /* AME_ED_SMOOTH=1: the SMOOTH face (DejaVu hires coverage) -
     * anti-aliased at any scale, same grid contract, carets still land on
     * the pen grid. This used to call text_init_dsdf() and then request
     * AME_FONT_SMOOTH: the hires atlas was never uploaded, so the request
     * fell back to PIXEL and the knob did nothing at all. The face is now
     * named at every call, and the atlas that face needs is the one
     * uploaded - the knob actually switches the render. */
    if (getenv("AME_ED_SMOOTH") && text_init_hires() >= 0)
        g_face = text_face_resolve(AME_FONT_SMOOTH);
    strcpy(buf,
           "ame-next text editor\n"
           "port of A-Monogoose text_editor\n"
           "\n"
           "type - backspace - arrows - home/end\n"
           "shift+arrows select, drag with the mouse.\n"
           "ESC quits.\n");
    buf_len = (int)strlen(buf);
    caret = buf_len;
    sel_clear();
    ed_snap_t_snap_init(&SNAP);
    /* publish the initial state so render has something at rev 1 */
    pub_rev = 0;
    return 0;
}

/* measurement hooks (QA): AME_ED_CARET=<flat> pins the caret,
 * AME_ED_SOLID_CARET stops the blink, AME_ED_TRACE prints the live
 * two-ways check each 30 frames: the DRAWN caret (way A) vs the pen
 * where a symbol inserted at the caret actually lands (way B). */
static int env_caret(void) {
    const char *s = getenv("AME_ED_CARET");
    return s ? atoi(s) : -1;
}

static int ed_fixed(float dt);

int app_fixed(float dt) {

    return ed_fixed(dt);
}

static int ed_fixed(float dt) {
    (void)dt;
    int dirty = 0;

    {
        static int text_forced = 0;
        if (!text_forced) {
            text_forced = 1;
            const char *t = getenv("AME_ED_TEXT");
            if (t && *t && strlen(t) < BUF_CAP - 1) {
                strcpy(buf, t);
                buf_len = (int)strlen(buf);
                caret = buf_len;
                sel_clear();
                dirty = 1;
            }
        }
        int pin = env_caret();
        if (pin >= 0 && pin <= buf_len && pin != caret) {
            caret = pin;
            /* align like every real input path (arrows/mouse/backspace
               are glyph-stepping): the QA pin must not park mid-glyph,
               where the two-ways law is vacuous by construction */
            while (caret > 0 && (buf[caret] & 0xC0) == 0x80)
                caret--;
            sel_clear();
            dirty = 1;
        }
    }

    if (in_held(AME_ACT_CANCEL))
        return 1;

    for (int k = 0; k < AME_KEYS_MAX; k++) {
        bool now = in_key_down_raw(k);
        if (!now || prev_keys[k]) {
            prev_keys[k] = now;
            continue;
        }
        prev_keys[k] = 1;
        bool shift = in_key_down_raw(AME_KEY_LSHIFT)
                     || in_key_down_raw(AME_KEY_RSHIFT);
        switch (k) {
        case AME_KEY_BACKSPACE:
            backspace();
            dirty = 1;
            break;
        case AME_KEY_RETURN:
        case AME_KEY_KP_ENTER:
            insert_char('\n');
            dirty = 1;
            break;
        case AME_KEY_LEFT:
        case AME_KEY_RIGHT: {
            int step = k == AME_KEY_LEFT ? -1 : 1;
            if (shift && !sel_active) {
                sel_anchor = caret;
                sel_active = 1;
            }
            if (step < 0) {
                if (caret > 0)
                    caret--;
                while (caret > 0 && (buf[caret] & 0xC0) == 0x80)
                    caret--; /* skip UTF-8 continuation bytes */
            } else {
                if (caret < buf_len)
                    caret++;
                while (caret < buf_len && (buf[caret] & 0xC0) == 0x80)
                    caret++;
            }
            if (shift)
                sel_normalize();
            else
                sel_clear();
            dirty = 1;
            break;
        }
        case AME_KEY_HOME:
            caret = 0;
            sel_clear();
            dirty = 1;
            break;
        case AME_KEY_END:
            caret = buf_len;
            sel_clear();
            dirty = 1;
            break;
        default: {
            char c = map_key((int)k, shift);
            if (c) {
                insert_char(c);
                dirty = 1;
            }
            break;
        }
        }
    }

    /* mouse: press sets caret+anchor, drag extends (logic-side geometry) */
    float mx = -1, my = -1;
    in_mouse_pos(&mx, &my);
    bool left = in_held(AME_ACT_CONFIRM);
    if (left && mx >= 0) {
        int idx = mouse_to_index(&logic_geom, mx, my);
        if (!prev_left) {
            caret = idx;
            sel_anchor = idx;
            sel_active = 1;
            sel_start = sel_end = idx;
            dirty = 1;
        } else if (sel_active && idx != caret) {
            caret = idx;
            sel_normalize();
            dirty = 1;
        }
    }
    prev_left = left;

    if (dirty || pub_rev == 0) {
        static ed_snap_t pub;
        pub.rev = ++pub_rev;
        pub.len = (uint32_t)buf_len;
        memcpy(pub.text, buf, (size_t)buf_len + 1);
        pub.caret = caret;
        pub.sel_start = sel_active ? sel_start : caret;
        pub.sel_end = sel_active ? sel_end : caret;
        ed_snap_t_publish(&SNAP, &pub);
        geom_rebuild(&logic_geom, buf, buf_len);
        geom_rev = pub_rev;
    }
    return 0;
}

void app_resize(int w, int h) {
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0.0f);
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

/* --- render: own geometry, caret + selection as batch quads ---------------- */
static ed_snap_t cur;
static ed_geom draw_geom;
static uint32_t draw_rev = 0xFFFFFFFFu;

int app_render(void) {
    static ed_snap_t keep; /* survives a failed copy attempt */
    if (ed_snap_t_latest_copy(&SNAP, &keep))
        cur = keep;
    if (cur.rev != draw_rev) {
        geom_rebuild(&draw_geom, cur.text, (int)cur.len);
        draw_rev = cur.rev;
    }

    rp_begin_frame();
    /* the text grid: index_to_px is already PAD-relative px_y_down, which is
     * exactly the space rp_push_sprite_screen takes - so the manual caret and
     * selection quads go straight through the same conversion ame_text_draw
     * uses, with no hand-rolled origin (coords.txt rule 2). */

    /* selection highlights (behind text) */
    if (cur.sel_start != cur.sel_end) {
        float sel_tint[4] = { 0.35f, 0.45f, 0.75f, 0.45f };
        for (int l = 0; l < draw_geom.line_count; l++) {
            int ls = draw_geom.line_of[l];
            int le = l + 1 < draw_geom.line_count
                         ? draw_geom.line_of[l + 1]
                         : (int)cur.len;
            if (cur.sel_start >= le || cur.sel_end <= ls)
                continue;
            float x0, y0, x1, y1;
            int i0 = cur.sel_start > ls ? cur.sel_start : ls;
            int i1 = cur.sel_end < le ? cur.sel_end : le;
            index_to_px(&draw_geom, i0, &x0, &y0);
            index_to_px(&draw_geom, i1, &x1, &y1);
            rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(),
                .x = x0, .y = y0 + 3.0f, .w = x1 - x0,
                .h = draw_geom.line_h - 6.0f, .u0 = 0, .v0 = 0, .u1 = 1,
                .v1 = 1,
                .tint = { sel_tint[0], sel_tint[1], sel_tint[2],
                          sel_tint[3] },
                .layer = 5 });
        }
    }

    /* text, line by line (ame_text_draw applies the same conversion) */
    float white[4] = { 0.9f, 0.9f, 0.92f, 1 };
    for (int l = 0; l < draw_geom.line_count; l++)
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &draw_geom.lay[l],
            .x = PAD, .y = PAD + l * draw_geom.line_h,
            .tint = { white[0], white[1], white[2], white[3] },
            .layer = 10,
            .face = g_face,
        });

    /* caret (blink 1 Hz - presentation-only clock; solid for QA) */
    static double t0;
    if (!t0)
        t0 = ame_time_seconds();
    static int solid = -1;
    if (solid < 0)
        solid = getenv("AME_ED_SOLID_CARET") ? 1 : 0;
    static int trace = -1;
    if (trace < 0)
        trace = getenv("AME_ED_TRACE") ? 1 : 0;
    if (trace) {
        /* way A: the caret we are about to draw. way B: insert 'X' at
           the caret, rebuild, read where IT lands - must be the same
           grid point, and its ink must be at/after the caret. */
        static ed_geom probe;
        static char scratch[BUF_CAP];
        static int frame;
        if ((++frame % 30) == 1) {
            float sox, soy;
            rp_screen_origin_y_up(&sox, &soy);
            printf("[ed trace] screen origin=(%.1f,%.1f) PAD=%.0f\n", sox,
                   soy, (float)PAD);
            float ax, ay;
            index_to_px(&draw_geom, cur.caret, &ax, &ay);
            int n = (int)cur.len < BUF_CAP - 1 ? (int)cur.len : BUF_CAP - 2;
            int at = cur.caret < n ? cur.caret : n;
            memcpy(scratch, cur.text, (size_t)at);
            scratch[at] = 'X';
            memcpy(scratch + at + 1, cur.text + at, (size_t)(n - at));
            geom_rebuild(&probe, scratch, n + 1);
            float bx, by;
            index_to_px(&probe, at, &bx, &by);
            printf("[ed trace] f%d caret flat %d: A (drawn) x %.1f y %.1f | "
                   "B (new glyph pen) x %.1f y %.1f | delta %.1f %s\n",
                   frame, cur.caret, ax, ay, bx, by, bx - ax,
                   (ax == bx && ay == by) ? "OK" : "MISMATCH");
        }
    }
    if (solid || (int)((ame_time_seconds() - t0) / 0.5) % 2 == 0) {
        float cx, cy;
        index_to_px(&draw_geom, cur.caret, &cx, &cy);
        rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(),
            .x = cx, .y = cy + 3.0f, .w = 2.0f,
            .h = draw_geom.line_h - 6.0f, .u0 = 0, .v0 = 0, .u1 = 1,
            .v1 = 1, .tint = { white[0], white[1], white[2], white[3] },
            .layer = 6 });
    }

    rp_end_frame();
    return 0;
}

/* --- QA SELF-TEST -----------------------------------------------------------
 * Compiled from the REAL app source (tests/test_editor_geom) so the
 * invariant binds the code that ships, not a replica. THE LAW (user
 * demand): the drawn caret (way A: index_to_px on the current geom)
 * and the place a newly typed symbol actually appears (way B: insert
 * 'X' at the caret, rebuild the geom, read ITS pen) are TWO WAYS of
 * computing one quantity - they must match exactly, on the grid, and
 * the new ink must land at/after the caret. The historic bugs both
 * broke this: sub-line swallowing made B read the next line's glyph
 * (EOL caret at x~0), fractional pens made A and B drift apart. */
#ifdef AME_ED_SELFTEST
#include <font_atlas.h>

static int ed_failures;

static int glyph_xoff(uint32_t cp) {
    int lo = 0, hi = ame_font_glyph_count - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if ((uint32_t)ame_font_glyphs[m].cp == cp)
            return ame_font_glyphs[m].xoff;
        if ((uint32_t)ame_font_glyphs[m].cp < cp)
            lo = m + 1;
        else
            hi = m - 1;
    }
    return 0;
}

static void two_ways_at(const char *label, const char *buf, int len, int i) {
    static ed_geom A, B;
    static char with_x[BUF_CAP];
    char tmp[BUF_CAP];
    memcpy(tmp, buf, (size_t)len); /* geom_rebuild terminates in place */

    geom_rebuild(&A, tmp, len);
    float ax, ay;
    index_to_px(&A, i, &ax, &ay); /* way A: the drawn caret */

    int n = len + 1;
    memcpy(with_x, buf, (size_t)i);
    with_x[i] = 'X';
    memcpy(with_x + i + 1, buf + i, (size_t)(len - i));
    geom_rebuild(&B, with_x, n);
    float bx, by;
    index_to_px(&B, i, &bx, &by); /* way B: where the new symbol lands */

    if (ax != bx || ay != by) {
        printf("FAIL %s i=%d '%c': caret A(%.1f,%.1f) != new-glyph pen "
               "B(%.1f,%.1f)\n", label, i, i < len ? buf[i] : '#', ax, ay,
               bx, by);
        ed_failures++;
        return;
    }
    /* caret must sit LEFT of (or at) the new symbol's ink */
    float ink = bx + (float)glyph_xoff('X');
    if (ax > ink + 0.001f) {
        printf("FAIL %s i=%d: caret %.1f RIGHT of new ink %.1f\n", label, i,
               ax, ink);
        ed_failures++;
    }
}

int main(void) {
    static const char *corpus[] = {
        "hello typed text",
        "hi\n  ind(x)\nx",
        "a",
        "",
        "\n",
        "\n\n",
        "line\n\nnext",
        "trailing   \nlast",
        "0123456789 abcdefghijklmnop",
        "a\tb",
        "{c=FF0000}abc{/c}",
        "a\r\nb",
        "угщ ютф",
    };
    int ncases = (int)(sizeof corpus / sizeof corpus[0]);
    for (int c = 0; c < ncases; c++) {
        const char *b = corpus[c];
        int len = (int)strlen(b);
        int step = 1;
        int from = 0;
        /* multibyte corpus: only insert at char boundaries so the 'X'
           keeps the byte<->element arithmetic strict */
        for (int k = 0; k < len; k++)
            if ((unsigned char)b[k] >= 0x80) {
                while (k < len && (unsigned char)b[k] >= 0x80)
                    k++;
                (void)0;
            }
        (void)from; (void)step;
        int ascii = 1;
        for (int k = 0; k < len; k++)
            if ((unsigned char)b[k] >= 0x80)
                ascii = 0;
        for (int i = 0; i <= len; i++) {
            if (!ascii && i < len) {
                /* skip only mid-codepoint bytes: a caret rests on
                 * CHARACTER starts; every real start IS tested */
                unsigned char bk = (unsigned char)b[i];
                if (i > 0 && (bk & 0xC0) == 0x80)
                    continue; /* UTF-8 continuation byte */
            }
            two_ways_at(corpus[c], b, len, i);
        }
    }

    /* determinism: two rebuilds of the same buffer agree byte-for-byte */
    {
        static ed_geom G1, G2;
        char t1[BUF_CAP], t2[BUF_CAP];
        strcpy(t1, "abc\n def\\ ghi\nj");
        strcpy(t2, t1);
        geom_rebuild(&G1, t1, (int)strlen(t1));
        geom_rebuild(&G2, t2, (int)strlen(t2));
        if (memcmp(&G1.line_of, &G2.line_of, sizeof G1.line_of) != 0
            || G1.line_count != G2.line_count
            || memcmp(&G1.lay, &G2.lay, sizeof G1.lay) != 0) {
            printf("FAIL determinism\n");
            ed_failures++;
        }
    }

    /* hit-test consistency: clicking in the LEFT half of glyph i's
       advance must land the caret BEFORE glyph i (== its pen) */
    {
        static ed_geom G;
        char t[BUF_CAP];
        strcpy(t, "hit testing here");
        geom_rebuild(&G, t, (int)strlen(t));
        const ame_text_layout *lay = &G.lay[0];
        for (int i = 0; i < lay->count; i++) {
            float pen1 = (i + 1 < lay->count) ? lay->el[i + 1].x : lay->w;
            float mid = 0.5f * (lay->el[i].x + pen1);
            for (float f = 0.0f; f <= 0.49f; f += 0.12f) {
                float lx = lay->el[i].x + f * (pen1 - lay->el[i].x);
                if (lx >= mid)
                    continue;
                int got = mouse_to_index(&G, PAD + lx,
                                         PAD + 0.5f * G.line_h);
                if (got != G.line_of[0] + i) {
                    printf("FAIL hit-test: click at %.1f (left half of "
                           "glyph %d, pen %.1f..%.1f) -> flat %d, want "
                           "%d\n", lx, i, lay->el[i].x, pen1, got,
                           G.line_of[0] + i);
                    ed_failures++;
                }
            }
        }
    }

    /* absolute basis: index_to_px must equal PAD + (el pen | w) -
       the exact quantity ame_text_draw renders. A constant
       offset here (the historic 24px) hides from every relative
       A/B check but breaks caret-vs-ink on screen. */
    {
        static ed_geom G;
        char t[BUF_CAP];
        strcpy(t, "abc\n деф\nx");
        geom_rebuild(&G, t, (int)strlen(t));
        for (int idx = 0; idx <= (int)strlen(t); idx++) {
            int l = 0;
            while (l + 1 < G.line_count && G.line_of[l + 1] <= idx)
                l++;
            int col = glyph_cols(&G, l, idx);
            const ame_text_layout *lay = &G.lay[l];
            float want_x = PAD + (col < lay->count ? lay->el[col].x
                                                   : lay->w);
            float ax, ay;
            index_to_px(&G, idx, &ax, &ay);
            if (ax != want_x) {
                printf("FAIL basis: idx %d px %.1f != PAD+pen %.1f\n", idx,
                       ax, want_x);
                ed_failures++;
            }
        }
    }

    /* backspace must delete EXACTLY ONE GLYPH: the whole codepoint, and
     * nothing else.
     *
     * It used to do neither. The walk-back started AT THE CARET and only
     * ever looked at CONTINUATION bytes (0x80..0xBF), so on ASCII it never
     * moved at all and the function deleted ZERO bytes; and on a multi-byte
     * glyph it stopped one byte past the lead byte, deleting only the
     * continuation bytes and leaving an orphaned lead byte in the buffer.
     * Both halves are silent - the buffer is still NUL-terminated, the
     * caret is still in range, and the text simply does not change - which
     * is why a smoke test that types a character and looks at the screen
     * never sees it.
     *
     * The caret is a BYTE index (this editor's law, see the header comment),
     * so "one glyph" means "one codepoint", and the deletion has to land on
     * a codepoint boundary or it cuts a character in half. */
    {
        /* text, caret offset, expected buffer after the backspace, and the
         * caret the editor must end up with (the two differ only in the
         * "nothing to delete" case, where the caret stays where it was) */
        static const struct {
            const char *text;
            int at;
            const char *want;
            int want_caret;
            const char *what;
        } cases[] = {
            { "abc", 3, "ab", 2, "ASCII deletes one byte" },
            { "abc", 1, "bc", 0, "ASCII in the middle" },
            { "abc", 0, "abc", 0, "caret at 0 deletes nothing" },
            { "a\xD0\xB1", 3, "a", 1, "two-byte glyph (U+0431)" },
            { "\xE2\x82\xAC", 3, "", 0, "three-byte glyph (U+20AC)" },
            { "x\xF0\x9F\x98\x80", 5, "x", 1, "four-byte glyph (U+1F600)" },
            { "a\xE2\x82\xAC" "b", 4, "ab", 1, "multi-byte before ASCII" },
            { "a\xE2\x82\xAC" "b", 1, "\xE2\x82\xAC" "b", 0,
              "ASCII before multi-byte" },
        };
        for (unsigned c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            const char *t = cases[c].text;
            int len = (int)strlen(t);
            memcpy(buf, t, (size_t)len + 1);
            buf_len = len;
            caret = cases[c].at;
            sel_clear();
            backspace();
            int want_len = (int)strlen(cases[c].want);
            if (buf_len != want_len ||
                memcmp(buf, cases[c].want, (size_t)want_len) != 0 ||
                buf[buf_len] != '\0' ||
                caret != cases[c].want_caret) {
                printf("FAIL backspace: %s - len %d (want %d), caret %d "
                       "(want %d), buffer \"", cases[c].what, buf_len, want_len,
                       caret, cases[c].want_caret);
                for (int i = 0; i < buf_len; i++)
                    printf("%02X ", (unsigned char)buf[i]);
                printf("\" want \"");
                for (int i = 0; i < want_len; i++)
                    printf("%02X ", (unsigned char)cases[c].want[i]);
                printf("\"\n");
                ed_failures++;
            }
        }
    }
    {
        /* the same rule, swept: for EVERY codepoint boundary of a mixed
         * corpus, one backspace removes exactly the previous codepoint and
         * leaves the rest byte-identical. The expected result is a prefix
         * of a well-formed string, so this also rules out the orphaned
         * lead byte - a buffer that lost only the continuation bytes would
         * still be NUL-terminated and still have a plausible length. */
        static const char *corpus =
            "abc" "\xD0\xB1" "\xE2\x82\xAC" "x" "\xF0\x9F\x98\x80" "de";
        int len = (int)strlen(corpus);
        int starts[64];
        int ns = 0;
        for (int i = 0; i < len && ns < 64;) {
            starts[ns++] = i;
            unsigned char b0 = (unsigned char)corpus[i];
            int w = (b0 < 0x80) ? 1 : (b0 < 0xE0) ? 2 : (b0 < 0xF0) ? 3 : 4;
            i += w;
        }
        for (int s = 1; s < ns; s++) {
            int at = starts[s];      /* a codepoint boundary */
            int want_len = starts[s - 1];
            memcpy(buf, corpus, (size_t)at);
            buf[at] = '\0';
            buf_len = at;
            caret = at;
            sel_clear();
            backspace();
            if (buf_len != want_len ||
                memcmp(buf, corpus, (size_t)want_len) != 0 ||
                buf[buf_len] != '\0' || caret != want_len) {
                printf("FAIL backspace sweep at byte %d: len %d (want %d), "
                       "caret %d (want %d)\n", at, buf_len, want_len, caret,
                       want_len);
                ed_failures++;
            }
        }
    }

    if (ed_failures) {
        printf("== test_editor_geom: %d FAILURE(S) ==\n", ed_failures);
        return 1;
    }
    printf("== test_editor_geom: two-ways caret law holds "
           "(A == B, caret <= ink) ==\n");
    return 0;
}
#endif /* AME_ED_SELFTEST */
