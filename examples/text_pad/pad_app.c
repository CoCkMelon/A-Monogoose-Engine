/* text_pad - a small multi-line text editor on the ame-next public API.
 *
 * Uses only text.h (baked FreeType atlas + pure-CPU layout), render.h,
 * camera.h, input.h, fs.h, app.h. No platform types appear in this file.
 *
 * Threads: editing state lives on the fixed-step (logic) thread. The render
 * thread draws from a seqlock snapshot and lays out its own copy of the text,
 * so no pointer is shared. Layout is pure CPU, so caret, selection rectangles
 * and mouse hit-tests use the exact glyph positions the batch draws.
 *
 * The engine has no text-input event, so typing maps raw key ids to ASCII.
 *
 *   type, Enter (keeps indent), Tab (4 spaces), Backspace, Delete
 *   arrows, Home, End, PgUp, PgDn      move; with Shift they extend the selection
 *   Ctrl+Home / Ctrl+End               start / end of document
 *   Ctrl+A select all   Ctrl+C / X / V copy, cut, paste (in-app clipboard)
 *   Ctrl+Z undo         Ctrl+S save
 *   mouse: click places the caret, drag selects, wheel scrolls
 *   ESC quits; with unsaved changes the first ESC only warns
 *
 * File: $AME_PAD_FILE or "pad.txt". Read from the working directory, else the
 * pref dir. Saved under the pref dir (ame_fs write rule).
 * Limits: MAX_LINES lines, LINE_MAX_BYTES bytes per line, BUF_CAP bytes total.
 */
#include <ame/ame.h>
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/error.h>
#include <ame/fs.h>
#include <ame/input.h>
#include <ame/render.h>
#include <ame/text.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIEW_W 1280
#define VIEW_H 720
#define BUF_CAP (1 << 15)
#define MAX_LINES 512
#define LINE_MAX_BYTES 400 /* below AME_TXT_MAX_GLYPHS: no line is truncated */
#define UNDO_DEPTH 32
#define PAD 24.0f
#define STATUS_H 32.0f
#define TAB_SPACES 4
#define REPEAT_DELAY 400 /* fixed steps (1 ms each) before auto-repeat */
#define REPEAT_RATE 35   /* fixed steps between repeats */
#define WHEEL_LINES 3.0f

/* USB HID ids that the engine's key enum does not name */
#define KEY_PAGEUP 75
#define KEY_DELETE 76
#define KEY_PAGEDOWN 78

/* --- published state (logic -> render, seqlock) ---------------------------- */
typedef struct {
    uint32_t rev;
    uint32_t len;
    char text[BUF_CAP];
    int caret;
    int sel_start, sel_end; /* equal = no selection */
    int scroll;             /* first visible line */
    char status[256];
} pad_snap_t;
AME_SNAP_DEFINE(pad_snap_t)

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static pad_snap_t_snap SNAP;
static _Atomic int g_view_w = VIEW_W;
static _Atomic int g_view_h = VIEW_H;

/* --- per-thread line geometry (text_layout_plain is pure CPU) -------------- */
typedef struct {
    ame_text_layout lay[MAX_LINES];
    int line_of[MAX_LINES]; /* flat BYTE index of each line start */
    int line_count;
    float line_h;
} pad_geom;

static int g_face = AME_FONT_PIXEL;

/* Each line is laid out alone. The buffer is terminated in place at each
 * newline and then restored, so the layout never runs into the next line. */
static void geom_rebuild(pad_geom *g, char *text, int len) {
    g->line_h = text_line_h(g_face);
    g->line_count = 0;
    int start = 0;
    for (int i = 0; i <= len && g->line_count < MAX_LINES; i++) {
        if (i == len || text[i] == '\n') {
            char saved = text[i];
            text[i] = '\0';
            g->line_of[g->line_count] = start;
            text_layout_plain(text + start, 0.0f, AME_TEXT_ALIGN_L, 1.0f,
                              g_face, &g->lay[g->line_count]);
            text[i] = saved;
            g->line_count++;
            start = i + 1;
        }
    }
}

static int line_of_byte(const pad_geom *g, int idx) {
    int l = 0;
    while (l + 1 < g->line_count && g->line_of[l + 1] <= idx)
        l++;
    return l;
}

/* byte index -> glyph column on its line (layout src_byte anchors) */
static int glyph_col(const pad_geom *g, int line, int idx) {
    const ame_text_layout *lay = &g->lay[line];
    uint32_t local = (uint32_t)(idx - g->line_of[line]);
    int lo = 0, hi = lay->count;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (lay->el[m].src_byte < local)
            lo = m + 1;
        else
            hi = m;
    }
    return lo;
}

/* glyph column -> byte index; past the last glyph is the line's newline */
static int byte_at(const pad_geom *g, int line, int col, int len) {
    const ame_text_layout *lay = &g->lay[line];
    if (col < lay->count)
        return g->line_of[line] + (int)lay->el[col].src_byte;
    return (line + 1 < g->line_count) ? g->line_of[line + 1] - 1 : len;
}

/* byte index -> pen position, in the same PAD-relative px_y_down space the
 * batch uses. y is absolute (the caller subtracts the scroll). */
static void index_to_px(const pad_geom *g, int idx, float *x, float *y) {
    int l = line_of_byte(g, idx);
    int col = glyph_col(g, l, idx);
    const ame_text_layout *lay = &g->lay[l];
    *x = PAD + (col < lay->count ? lay->el[col].x : lay->w);
    *y = PAD + (float)l * g->line_h;
}

/* window px -> byte index (y absolute, same space as index_to_px) */
static int mouse_to_index(const pad_geom *g, float mx, float my, int len) {
    int l = (int)((my - PAD) / g->line_h);
    if (l < 0)
        l = 0;
    if (l >= g->line_count)
        l = g->line_count - 1;
    const ame_text_layout *lay = &g->lay[l];
    float lx = mx - PAD;
    if (lx <= 0.0f || lay->count == 0)
        return g->line_of[l];
    int col = lay->count;
    for (int i = 0; i < lay->count; i++) {
        float pen1 = (i + 1 < lay->count) ? lay->el[i + 1].x : lay->w;
        float mid = 0.5f * (lay->el[i].x + pen1);
        if (lx < mid) {
            col = i;
            break;
        }
    }
    return byte_at(g, l, col, len);
}

/* --- logic-side editor state (logic thread only) --------------------------- */
enum { K_NONE, K_TYPE, K_DEL, K_EDIT };

static char buf[BUF_CAP];
static int buf_len, caret, anchor;
static int goal_col = -1; /* sticky column for Up/Down, -1 = unset */
static int scroll;
static bool dirty = true;
static bool modified;
static bool quit_armed;
static int last_kind;
static uint32_t pub_rev;
static pad_geom logic_geom;
static char file_name[256];
static char msg[96];
static uint32_t held_steps[AME_KEYS_MAX];
static bool prev_left;
static float wheel_acc;
static char clip[BUF_CAP];
static int clip_len;

typedef struct {
    char text[BUF_CAP];
    int len, caret, anchor;
} undo_rec;
static undo_rec undo[UNDO_DEPTH];
static int undo_n;

static void set_msg(const char *s) {
    snprintf(msg, sizeof msg, "%s", s);
}

static bool has_sel(void) { return anchor != caret; }
static int sel_lo(void) { return anchor < caret ? anchor : caret; }
static int sel_hi(void) { return anchor < caret ? caret : anchor; }
static bool is_cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }

static int line_start_of(int idx) {
    while (idx > 0 && buf[idx - 1] != '\n')
        idx--;
    return idx;
}
static int line_end_of(int idx) {
    while (idx < buf_len && buf[idx] != '\n')
        idx++;
    return idx;
}
static int count_nl(void) {
    int n = 0;
    for (int i = 0; i < buf_len; i++)
        if (buf[i] == '\n')
            n++;
    return n;
}

static int visible_lines(void) {
    float h = (float)atomic_load(&g_view_h);
    float avail = h - STATUS_H - PAD - 0.5f * PAD;
    int n = (int)(avail / logic_geom.line_h);
    return n < 1 ? 1 : n;
}

static void clamp_scroll(void) {
    int maxs = logic_geom.line_count - visible_lines();
    if (maxs < 0)
        maxs = 0;
    if (scroll > maxs)
        scroll = maxs;
    if (scroll < 0)
        scroll = 0;
}

static void reveal_caret(void) {
    int l = line_of_byte(&logic_geom, caret);
    int vis = visible_lines();
    if (l < scroll)
        scroll = l;
    if (l >= scroll + vis)
        scroll = l - vis + 1;
    clamp_scroll();
}

/* the text changed: relayout, mark modified, drop the quit warning */
static void edited(void) {
    modified = true;
    quit_armed = false;
    msg[0] = '\0';
    geom_rebuild(&logic_geom, buf, buf_len);
    reveal_caret();
    dirty = true;
}

/* only the caret or selection moved */
static void moved(void) {
    reveal_caret();
    dirty = true;
}

static void move_to(int pos, bool extend) {
    if (pos < 0)
        pos = 0;
    if (pos > buf_len)
        pos = buf_len;
    caret = pos;
    if (!extend)
        anchor = pos;
    goal_col = -1;
    last_kind = K_NONE;
    moved();
}

static void horizontal(int dir, bool extend) {
    if (!extend && has_sel()) {
        move_to(dir < 0 ? sel_lo() : sel_hi(), false);
        return;
    }
    int p = caret;
    if (dir < 0) {
        if (p > 0)
            p--;
        while (p > 0 && is_cont(buf[p]))
            p--;
    } else {
        if (p < buf_len)
            p++;
        while (p < buf_len && is_cont(buf[p]))
            p++;
    }
    move_to(p, extend);
}

static void move_vertical(int dir, bool extend) {
    int l = line_of_byte(&logic_geom, caret);
    int nl = l + dir;
    if (nl < 0 || nl >= logic_geom.line_count) {
        move_to(dir < 0 ? 0 : buf_len, extend);
        return;
    }
    if (goal_col < 0)
        goal_col = glyph_col(&logic_geom, l, caret);
    int keep = goal_col;
    move_to(byte_at(&logic_geom, nl, keep, buf_len), extend);
    goal_col = keep;
}

/* --- undo ------------------------------------------------------------------ */
/* Typing and repeated backspace group into one undo step each. */
static void undo_push(int kind) {
    if (kind == last_kind && (kind == K_TYPE || kind == K_DEL))
        return;
    if (undo_n == UNDO_DEPTH) {
        memmove(&undo[0], &undo[1], (UNDO_DEPTH - 1) * sizeof undo[0]);
        undo_n--;
    }
    undo_rec *r = &undo[undo_n++];
    memcpy(r->text, buf, (size_t)buf_len);
    r->len = buf_len;
    r->caret = caret;
    r->anchor = anchor;
    last_kind = kind;
}

static void undo_pop(void) {
    if (undo_n == 0) {
        set_msg("nothing to undo");
        dirty = true;
        return;
    }
    undo_rec *r = &undo[--undo_n];
    memcpy(buf, r->text, (size_t)r->len);
    buf_len = r->len;
    buf[buf_len] = '\0';
    caret = r->caret;
    anchor = r->anchor;
    last_kind = K_NONE;
    goal_col = -1;
    edited();
}

/* --- editing --------------------------------------------------------------- */
static void delete_range(int lo, int hi) {
    memmove(buf + lo, buf + hi, (size_t)(buf_len - hi));
    buf_len -= hi - lo;
    buf[buf_len] = '\0';
    caret = anchor = lo;
}

/* would inserting s at the caret keep every line within its limit? */
static bool fits(const char *s, int n) {
    int ls = line_start_of(caret), le = line_end_of(caret);
    int first = 0;
    while (first < n && s[first] != '\n')
        first++;
    if (first == n) /* no newline: one line grows */
        return (caret - ls) + n + (le - caret) <= LINE_MAX_BYTES;
    if ((caret - ls) + first > LINE_MAX_BYTES)
        return false;
    int last = n;
    while (last > 0 && s[last - 1] != '\n')
        last--;
    if ((n - last) + (le - caret) > LINE_MAX_BYTES)
        return false;
    int seg = 0;
    for (int i = first + 1; i < last; i++) {
        if (s[i] == '\n')
            seg = 0;
        else if (++seg > LINE_MAX_BYTES)
            return false;
    }
    return true;
}

static void insert_text(const char *s, int n, int kind) {
    undo_push(kind);
    if (has_sel())
        delete_range(sel_lo(), sel_hi());
    int nl = 0;
    for (int i = 0; i < n; i++)
        if (s[i] == '\n')
            nl++;
    if (nl && count_nl() + nl + 1 > MAX_LINES) {
        set_msg("document is full (512 lines)");
        dirty = true;
        return;
    }
    if (buf_len + n >= BUF_CAP - 1) {
        set_msg("buffer is full");
        dirty = true;
        return;
    }
    if (!fits(s, n)) {
        set_msg("line is full");
        dirty = true;
        return;
    }
    memmove(buf + caret + n, buf + caret, (size_t)(buf_len - caret));
    memcpy(buf + caret, s, (size_t)n);
    buf_len += n;
    caret += n;
    anchor = caret;
    buf[buf_len] = '\0';
    edited();
}

static void delete_op(bool forward) {
    if (has_sel()) {
        undo_push(K_EDIT);
        delete_range(sel_lo(), sel_hi());
        edited();
        return;
    }
    if (forward) {
        if (caret >= buf_len)
            return;
        int e = caret + 1;
        while (e < buf_len && is_cont(buf[e]))
            e++;
        undo_push(K_DEL);
        delete_range(caret, e);
    } else {
        if (caret == 0)
            return;
        int s = caret - 1;
        while (s > 0 && is_cont(buf[s]))
            s--;
        undo_push(K_DEL);
        delete_range(s, caret);
    }
    edited();
}

static void newline(void) {
    /* keep the current line's leading spaces */
    char tmp[LINE_MAX_BYTES + 2];
    int ls = line_start_of(caret);
    int n = 0;
    tmp[n++] = '\n';
    for (int i = ls; i < caret && buf[i] == ' ' && n < LINE_MAX_BYTES; i++)
        tmp[n++] = ' ';
    insert_text(tmp, n, K_TYPE);
}

static void copy_sel(void) {
    if (!has_sel())
        return;
    clip_len = sel_hi() - sel_lo();
    memcpy(clip, buf + sel_lo(), (size_t)clip_len);
    set_msg("copied");
    dirty = true;
}

static void cut_sel(void) {
    if (!has_sel())
        return;
    copy_sel();
    undo_push(K_EDIT);
    delete_range(sel_lo(), sel_hi());
    edited();
}

static void paste(void) {
    if (clip_len > 0)
        insert_text(clip, clip_len, K_EDIT);
}

/* --- file I/O -------------------------------------------------------------- */
static void load_file(void) {
    FILE *f = ame_fs_fopen(file_name, "rb");
    if (!f) {
        set_msg("new file");
        return;
    }
    int n = 0, c;
    while ((c = fgetc(f)) != EOF && n < BUF_CAP - 2) {
        if (c == '\r')
            continue;
        buf[n++] = (c == '\0') ? ' ' : (char)c;
    }
    fclose(f);
    buf[n] = '\0';
    buf_len = n;
    caret = anchor = 0;
    modified = false;
    set_msg("opened");
}

static void save_file(void) {
    FILE *f = ame_fs_fopen(file_name, "wb");
    if (!f) {
        set_msg("save failed");
        dirty = true;
        return;
    }
    size_t w = fwrite(buf, 1, (size_t)buf_len, f);
    fclose(f);
    if (w != (size_t)buf_len) {
        set_msg("save failed (write error)");
        dirty = true;
        return;
    }
    modified = false;
    quit_armed = false;
    set_msg("saved");
    char path[512];
    const char *p = ame_fs_write_path(file_name, path, sizeof path);
    ame_log(AME_LOG_INFO, "text_pad: saved %s (%d bytes)", p ? p : file_name,
            buf_len);
    dirty = true;
}

/* --- snapshot publish ------------------------------------------------------ */
static void publish(void) {
    static pad_snap_t pub;
    pub.rev = ++pub_rev;
    pub.len = (uint32_t)buf_len;
    memcpy(pub.text, buf, (size_t)buf_len + 1);
    pub.caret = caret;
    pub.sel_start = has_sel() ? sel_lo() : caret;
    pub.sel_end = has_sel() ? sel_hi() : caret;
    pub.scroll = scroll;
    int l = line_of_byte(&logic_geom, caret);
    int col = glyph_col(&logic_geom, l, caret);
    snprintf(pub.status, sizeof pub.status, "%s%s   Ln %d, Col %d%s%s",
             file_name, modified ? " *" : "", l + 1, col + 1,
             msg[0] ? "   " : "", msg);
    pad_snap_t_publish(&SNAP, &pub);
    dirty = false;
}

/* --- keys ------------------------------------------------------------------ */
static char map_key(int k, bool shift) {
    if (k >= AME_KEY_A && k <= AME_KEY_Z)
        return (char)((shift ? 'A' : 'a') + (k - AME_KEY_A));
    if (k >= AME_KEY_1 && k <= AME_KEY_9)
        return shift ? "!@#$%^&*("[k - AME_KEY_1] : (char)('1' + (k - AME_KEY_1));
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

static void key_action(int k, bool ctrl, bool shift) {
    if (ctrl) {
        switch (k) {
        case AME_KEY_A:
            anchor = 0;
            move_to(buf_len, true);
            break;
        case AME_KEY_S: save_file(); break;
        case AME_KEY_C: copy_sel(); break;
        case AME_KEY_X: cut_sel(); break;
        case AME_KEY_V: paste(); break;
        case AME_KEY_Z: undo_pop(); break;
        case AME_KEY_HOME: move_to(0, shift); break;
        case AME_KEY_END: move_to(buf_len, shift); break;
        default: break; /* other Ctrl chords do nothing */
        }
        return;
    }
    int vis = visible_lines();
    switch (k) {
    case AME_KEY_BACKSPACE: delete_op(false); break;
    case KEY_DELETE: delete_op(true); break;
    case AME_KEY_RETURN:
    case AME_KEY_KP_ENTER: newline(); break;
    case AME_KEY_TAB: insert_text("    ", TAB_SPACES, K_TYPE); break;
    case AME_KEY_LEFT: horizontal(-1, shift); break;
    case AME_KEY_RIGHT: horizontal(1, shift); break;
    case AME_KEY_UP: move_vertical(-1, shift); break;
    case AME_KEY_DOWN: move_vertical(1, shift); break;
    case AME_KEY_HOME: move_to(line_start_of(caret), shift); break;
    case AME_KEY_END: move_to(line_end_of(caret), shift); break;
    case KEY_PAGEUP:
        for (int i = 0; i < vis; i++)
            move_vertical(-1, shift);
        break;
    case KEY_PAGEDOWN:
        for (int i = 0; i < vis; i++)
            move_vertical(1, shift);
        break;
    default: {
        char c = map_key(k, shift);
        if (c)
            insert_text(&c, 1, K_TYPE);
        break;
    }
    }
}

/* --- engine hooks ---------------------------------------------------------- */
ame_loop_desc app_loop(void) {
    return ame_loop_defaults(); /* fixed 1000 Hz step */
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
    if (text_init(true) < 0)
        return 1;

    const char *env = getenv("AME_PAD_FILE");
    snprintf(file_name, sizeof file_name, "%s", (env && *env) ? env : "pad.txt");
    load_file();

    geom_rebuild(&logic_geom, buf, buf_len);
    pad_snap_t_snap_init(&SNAP);
    publish();
    return 0;
}

int app_fixed(float dt) {
    (void)dt;
    bool ctrl = in_key_down_raw(AME_KEY_LCTRL) || in_key_down_raw(AME_KEY_RCTRL);
    bool shift = in_key_down_raw(AME_KEY_LSHIFT) || in_key_down_raw(AME_KEY_RSHIFT);

    if (in_pressed(AME_ACT_CANCEL)) {
        if (!modified || quit_armed)
            return 1;
        quit_armed = true;
        set_msg("unsaved changes: Ctrl+S to save, ESC again to quit");
        dirty = true;
    }

    /* keys: edge on press, then auto-repeat while held */
    for (int k = 1; k < AME_KEYS_MAX; k++) {
        if (!in_key_down_raw(k)) {
            held_steps[k] = 0;
            continue;
        }
        held_steps[k]++;
        uint32_t s = held_steps[k];
        bool fire = s == 1 || (s > REPEAT_DELAY && (s - REPEAT_DELAY) % REPEAT_RATE == 0);
        if (fire)
            key_action(k, ctrl, shift);
    }

    /* mouse: press places the caret (Shift extends), drag selects */
    float mx = -1.0f, my = -1.0f;
    in_mouse_pos(&mx, &my);
    bool left = in_held(AME_ACT_CONFIRM);
    float bottom = (float)atomic_load(&g_view_h) - STATUS_H;
    if (left && mx >= 0.0f && my < bottom) {
        int idx = mouse_to_index(&logic_geom, mx,
                                 my + (float)scroll * logic_geom.line_h, buf_len);
        if (!prev_left)
            move_to(idx, shift);
        else if (idx != caret)
            move_to(idx, true);
    }
    prev_left = left;

    /* wheel: whole lines, accumulated so fractional notches are not lost */
    float w = in_axis(AME_AXIS_WHEEL);
    if (w != 0.0f) {
        wheel_acc -= w * WHEEL_LINES;
        int n = (int)wheel_acc;
        wheel_acc -= (float)n;
        if (n != 0) {
            scroll += n;
            clamp_scroll();
            dirty = true;
        }
    }

    if (dirty)
        publish();
    return 0;
}

void app_resize(int w, int h) {
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = (ame_v3){ (float)w * 0.5f, (float)h * 0.5f, 0 };
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
    atomic_store(&g_view_w, w);
    atomic_store(&g_view_h, h);
    dirty = true;
}

/* --- render thread --------------------------------------------------------- */
static pad_snap_t cur;
static pad_geom draw_geom;
static uint32_t draw_rev = 0xFFFFFFFFu;
static ame_text_layout status_lay;

int app_render(void) {
    static pad_snap_t keep; /* survives a failed copy attempt */
    if (pad_snap_t_latest_copy(&SNAP, &keep))
        cur = keep;
    if (cur.rev != draw_rev) {
        geom_rebuild(&draw_geom, cur.text, (int)cur.len);
        draw_rev = cur.rev;
    }

    float vw = (float)atomic_load(&g_view_w);
    float vh = (float)atomic_load(&g_view_h);
    float scroll_px = (float)cur.scroll * draw_geom.line_h;
    int vis = (int)((vh - STATUS_H - PAD - 0.5f * PAD) / draw_geom.line_h);

    rp_begin_frame();

    /* selection rectangles, behind the text */
    if (cur.sel_start != cur.sel_end) {
        float tint[4] = { 0.35f, 0.45f, 0.75f, 0.45f };
        for (int l = cur.scroll; l < draw_geom.line_count && l < cur.scroll + vis; l++) {
            int ls = draw_geom.line_of[l];
            int le = l + 1 < draw_geom.line_count ? draw_geom.line_of[l + 1]
                                                  : (int)cur.len;
            if (cur.sel_start >= le || cur.sel_end <= ls)
                continue;
            int i0 = cur.sel_start > ls ? cur.sel_start : ls;
            int i1 = cur.sel_end < le ? cur.sel_end : le;
            float x0, y0, x1, y1;
            index_to_px(&draw_geom, i0, &x0, &y0);
            index_to_px(&draw_geom, i1, &x1, &y1);
            rp_push_sprite_screen(&(ame_rp_sprite){
                .tex = rp_white_texture(),
                .x = x0, .y = y0 - scroll_px + 3.0f,
                .w = x1 - x0, .h = draw_geom.line_h - 6.0f,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { tint[0], tint[1], tint[2], tint[3] },
                .layer = 5 });
        }
    }

    /* visible text lines only */
    float white[4] = { 0.9f, 0.9f, 0.92f, 1.0f };
    for (int l = cur.scroll; l < draw_geom.line_count && l < cur.scroll + vis; l++)
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &draw_geom.lay[l],
            .x = PAD,
            .y = PAD + (float)(l - cur.scroll) * draw_geom.line_h,
            .tint = { white[0], white[1], white[2], white[3] },
            .layer = 10,
            .face = g_face,
        });

    /* caret: steady (the render thread has no clock for blinking) */
    float cx, cy;
    index_to_px(&draw_geom, cur.caret, &cx, &cy);
    cy -= scroll_px;
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = cx, .y = cy + 3.0f, .w = 2.0f, .h = draw_geom.line_h - 6.0f,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { white[0], white[1], white[2], white[3] },
        .layer = 6 });

    /* status bar along the bottom edge */
    float bar_y = vh - STATUS_H;
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = 0, .y = bar_y, .w = vw, .h = STATUS_H,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.16f, 0.17f, 0.22f, 1.0f },
        .layer = 20 });
    text_layout_plain(cur.status, 0.0f, AME_TEXT_ALIGN_L, 1.0f, g_face, &status_lay);
    ame_text_draw(&(ame_text_draw_arg){
        .layout = &status_lay,
        .x = 0.5f * PAD,
        .y = bar_y + 0.5f * (STATUS_H - draw_geom.line_h),
        .tint = { 0.85f, 0.87f, 0.9f, 1.0f },
        .layer = 21,
        .face = g_face,
    });

    rp_end_frame();
    return 0;
}
