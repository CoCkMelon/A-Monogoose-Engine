/* text_pad - a multi-line text editor on the ame-next public API.
 *
 * Uses only text.h (baked FreeType atlas + pure-CPU layout), render.h
 * (two-pass batch: document pass + UI chrome pass), camera.h, input.h,
 * fs.h, app.h. No platform types appear in this file.
 *
 * Threads: editing state lives on the fixed-step (logic) thread. The render
 * thread draws from a seqlock snapshot and lays out its own copy of the text,
 * so no pointer is shared. Viewport dimensions cross from main -> logic via
 * atomics only (strict single-writer ownership). Layout is pure CPU, so caret,
 * selection rectangles and mouse hit-tests use the exact glyph positions the
 * batch draws.
 *
 * The engine has no text-input event, so typing maps raw key ids to ASCII.
 *
 *   type, Enter (keeps indent), Backspace, Delete
 *   Tab: 4 spaces; over a multi-line selection (or with Shift) indents or
 *   unindents the selected lines. Shift+Tab unindents.
 *   arrows, Home, End, PgUp, PgDn      move; with Shift they extend selection
 *   Ctrl+Left / Ctrl+Right             move by word; Shift extends
 *   Ctrl+Backspace / Ctrl+Delete       delete word backward / forward
 *   Ctrl+Home / Ctrl+End               start / end of document
 *   Ctrl+A select all   Ctrl+C / X / V copy, cut, paste (in-app clipboard)
 *   Ctrl+Z undo         Ctrl+Y / Ctrl+Shift+Z redo
 *   Ctrl+D duplicate line or selection
 *   Ctrl+F find bar (Enter/F3 next, Shift+Enter/Shift+F3 prev, ESC closes)
 *   Ctrl+S save         F2 toggle pixel / smooth font face
 *   Ctrl+Q / ESC exit (or click Exit in the status bar; unsaved changes ask
 *   for confirmation first; Ctrl+Shift+Q exits immediately)
 *   mouse: click places caret, double-click selects word, triple-click
 *          selects line, drag selects, wheel scrolls, drop file opens it
 *
 * File: first CLI argument (text_pad [file]), else $AME_PAD_FILE, else
 * "pad.txt". Read from the working directory, else the pref dir. Saved to the
 * given absolute path or under the pref dir (ame_fs write rule).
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
#include <ame/time.h>

#include <errno.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIEW_W 1280
#define VIEW_H 720
#define BUF_CAP (1 << 15)
#define MAX_LINES 512
#define LINE_MAX_BYTES 400 /* below AME_TXT_MAX_GLYPHS: no line is truncated */
#define UNDO_DEPTH 32
#define HIST_CAP (UNDO_DEPTH + 1)
#define FIND_CAP 128
#define PAD 24.0f
#define GUTTER 64.0f          /* line-number column width */
#define TEXT_X (PAD + GUTTER) /* x where text starts */
#define SCROLLBAR_W 12.0f     /* right-edge vertical scrollbar strip */
#define TAB_SPACES 4
#define REPEAT_DELAY 400 /* fixed steps (1 ms each) before auto-repeat */
#define REPEAT_RATE 35   /* fixed steps between repeats */
#define DBLCLICK_STEPS 350
#define DBLCLICK_PX 8.0f
#define WHEEL_LINES 3.0f
#define BLINK_PERIOD 1.0 /* seconds for a full caret on/off cycle */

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
    int bracket_a, bracket_b; /* matching bracket byte indices, -1 = none */
    int scroll;             /* first visible line */
    float scroll_x;         /* horizontal pixel scroll, snapped */
    int face;               /* AME_FONT_PIXEL or AME_FONT_SMOOTH */
    bool find_open;
    bool quit_armed;
    int find_match_count;
    int find_match_idx;     /* 1-based active match, 0 = none */
    char find_query[FIND_CAP];
    char status[320];
    char notice[160];
} pad_snap_t;
AME_SNAP_DEFINE(pad_snap_t)

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static int g_chrome_pass = -1;
static int g_btn_pass = -1;
static bool g_hires_ok;
static pad_snap_t_snap SNAP;
static _Atomic int g_view_w = VIEW_W;
static _Atomic int g_view_h = VIEW_H;
/* Main -> logic drop-file handoff (0 = idle, 1 = writing, 2 = ready). */
static char g_drop_path[512];
static _Atomic int g_drop_state;

/* --- per-thread line geometry (text_layout_plain is pure CPU) -------------- */
typedef struct {
    ame_text_layout lay[MAX_LINES];
    int line_of[MAX_LINES]; /* flat BYTE index of each line start */
    int line_count;
    float line_h;
    int face;
} pad_geom;

typedef struct {
    float x, y, w, h;
    const char *label;
} pad_btn_rect;

static float bar_height_for(float lh) {
    return ceilf(lh) + 8.0f;
}

static void status_button_rects(float vw, float vh, float lh, int face,
                                bool armed,
                                pad_btn_rect *out_save,
                                pad_btn_rect *out_exit,
                                ame_text_layout *tmp_lay) {
    float bh = bar_height_for(lh);
    float sy = vh - bh;
    float pad_x = 8.0f;
    float gap = 6.0f;
    float btn_h = bh - 6.0f;
    float btn_y = sy + 3.0f;

    const char *exit_lbl = armed ? "Confirm Exit" : "Ctrl+Q Exit";
    text_layout_plain(exit_lbl, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, tmp_lay);
    float exit_w = ceilf(tmp_lay->w) + 2.0f * pad_x;
    float exit_x = vw - 0.5f * PAD - exit_w;

    const char *save_lbl = "Ctrl+S Save";
    text_layout_plain(save_lbl, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, tmp_lay);
    float save_w = ceilf(tmp_lay->w) + 2.0f * pad_x;
    float save_x = exit_x - gap - save_w;

    *out_save = (pad_btn_rect){ save_x, btn_y, save_w, btn_h, save_lbl };
    *out_exit = (pad_btn_rect){ exit_x, btn_y, exit_w, btn_h, exit_lbl };
}

static bool rect_contains(const pad_btn_rect *r, float px, float py) {
    return px >= r->x && px <= r->x + r->w && py >= r->y && py <= r->y + r->h;
}

static int visible_lines_for(float vh, float lh, bool find_bar_open) {
    float bh = bar_height_for(lh);
    float reserved = find_bar_open ? 2.0f * bh : bh;
    float avail = vh - reserved - PAD - 0.5f * PAD;
    int n = (int)(avail / lh);
    return n < 1 ? 1 : n;
}

static bool scrollbar_metrics(float chrome_bottom, int line_count, int vis,
                              int cur_scroll, float *thumb_y, float *thumb_h) {
    if (line_count <= vis || chrome_bottom <= 24.0f)
        return false;
    float track_h = chrome_bottom - 8.0f;
    float th = track_h * ((float)vis / (float)line_count);
    if (th < 28.0f)
        th = 28.0f;
    if (th > track_h)
        th = track_h;
    int maxs = line_count - vis;
    float t = maxs > 0 ? (float)cur_scroll / (float)maxs : 0.0f;
    if (t < 0.0f)
        t = 0.0f;
    if (t > 1.0f)
        t = 1.0f;
    *thumb_h = th;
    *thumb_y = 4.0f + t * (track_h - th);
    return true;
}

static char bracket_partner(char c, int *dir) {
    switch (c) {
    case '(': *dir = 1;  return ')';
    case '[': *dir = 1;  return ']';
    case '{': *dir = 1;  return '}';
    case ')': *dir = -1; return '(';
    case ']': *dir = -1; return '[';
    case '}': *dir = -1; return '{';
    default:  *dir = 0;  return 0;
    }
}

static void find_matching_bracket(const char *s, int len, int pos,
                                  int *out_a, int *out_b) {
    *out_a = -1;
    *out_b = -1;
    int cand[2] = { pos, pos - 1 };
    for (int ci = 0; ci < 2; ci++) {
        int p = cand[ci];
        if (p < 0 || p >= len)
            continue;
        int dir = 0;
        char want = bracket_partner(s[p], &dir);
        if (!want)
            continue;
        char stk[256];
        int top = 0;
        stk[top++] = want;
        for (int i = p + dir; i >= 0 && i < len; i += dir) {
            int d2 = 0;
            char p2 = bracket_partner(s[i], &d2);
            if (!p2)
                continue;
            if (d2 == dir) {
                if (top >= (int)sizeof stk)
                    break;
                stk[top++] = p2;
            } else {
                if (top == 0 || stk[top - 1] != s[i])
                    break;
                if (--top == 0) {
                    *out_a = p;
                    *out_b = i;
                    return;
                }
            }
        }
    }
}

/* Each line is laid out alone. The buffer is terminated in place at each
 * newline and then restored, so the layout never runs into the next line. */
static void geom_rebuild(pad_geom *g, char *text, int len, int face) {
    g->face = face;
    g->line_h = text_line_h(face);
    g->line_count = 0;
    int start = 0;
    for (int i = 0; i <= len && g->line_count < MAX_LINES; i++) {
        if (i == len || text[i] == '\n') {
            char saved = text[i];
            text[i] = '\0';
            g->line_of[g->line_count] = start;
            text_layout_plain(text + start, 0.0f, AME_TEXT_ALIGN_L, 1.0f,
                              face, &g->lay[g->line_count]);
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

/* byte index on a known line -> x relative to TEXT_X */
static float line_byte_to_rel_x(const pad_geom *g, int line, int idx) {
    int col = glyph_col(g, line, idx);
    const ame_text_layout *lay = &g->lay[line];
    return col < lay->count ? lay->el[col].x : lay->w;
}

/* byte index -> pen position, in the same px_y_down space the batch uses.
 * x and y are absolute document coordinates (caller subtracts scroll_x/scroll). */
static void index_to_px(const pad_geom *g, int idx, float *x, float *y) {
    int l = line_of_byte(g, idx);
    *x = TEXT_X + line_byte_to_rel_x(g, l, idx);
    *y = PAD + (float)l * g->line_h;
}

/* document px -> byte index (mx, my include scroll_x and vertical scroll) */
static int mouse_to_index(const pad_geom *g, float mx, float my, int len) {
    int l = (int)floorf((my - PAD) / g->line_h);
    if (l < 0)
        l = 0;
    if (l >= g->line_count)
        l = g->line_count - 1;
    const ame_text_layout *lay = &g->lay[l];
    float lx = mx - TEXT_X;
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

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool match_ci(const char *hay, int hay_len, int pos,
                     const char *needle, int nlen) {
    if (nlen <= 0 || pos < 0 || pos + nlen > hay_len)
        return false;
    for (int i = 0; i < nlen; i++) {
        if (ascii_lower(hay[pos + i]) != ascii_lower(needle[i]))
            return false;
    }
    return true;
}

/* --- logic-side editor state (logic thread only) --------------------------- */
enum { K_NONE, K_TYPE, K_DEL, K_EDIT };

static char buf[BUF_CAP];
static int buf_len, caret, anchor;
static int goal_col = -1; /* sticky column for Up/Down, -1 = unset */
static int scroll;
static float scroll_x;
static int logic_face = AME_FONT_PIXEL;
static int logic_view_w = VIEW_W;
static int logic_view_h = VIEW_H;
static bool dirty = true;
static bool modified;
static bool quit_armed;
static bool quit_requested;
static int last_kind;
static uint32_t pub_rev;
static uint64_t step_count;
static uint64_t last_click_step;
static float last_click_x, last_click_y;
static int click_streak;
static pad_geom logic_geom;
static ame_text_layout logic_btn_lay = { 0 };
static char file_name[512];
static char drop_armed_path[512];
static char msg[160];
static uint32_t held_steps[AME_KEYS_MAX];
static bool prev_left;
static bool drag_doc;
static uint64_t drag_scroll_step;
static bool drag_scrollbar;
static float drag_sb_grab;
static float wheel_acc;
static char clip[BUF_CAP];
static int clip_len;
static char scratch_a[BUF_CAP]; /* indent_lines and load_file work space */
static char scratch_b[BUF_CAP];

/* find bar state (logic thread only) */
static bool find_open;
static char find_query[FIND_CAP];
static int find_len;
static int find_match_count;
static int find_match_idx;

/* unified fixed-capacity undo/redo timeline */
typedef struct {
    char text[BUF_CAP];
    int len, caret, anchor;
    uint64_t epoch;
} undo_rec;
static undo_rec hist[HIST_CAP];
static int hist_pos;
static int hist_len = 1;
static uint64_t next_epoch = 1;
static uint64_t saved_epoch;

static void hist_reset(void) {
    memcpy(hist[0].text, buf, (size_t)buf_len);
    hist[0].len = buf_len;
    hist[0].caret = caret;
    hist[0].anchor = anchor;
    hist[0].epoch = next_epoch++;
    hist_pos = 0;
    hist_len = 1;
    saved_epoch = hist[0].epoch;
    modified = false;
    last_kind = K_NONE;
}

static void set_msg(const char *s) {
    snprintf(msg, sizeof msg, "%s", s);
}

static bool has_sel(void) { return anchor != caret; }
static int sel_lo(void) { return anchor < caret ? anchor : caret; }
static int sel_hi(void) { return anchor < caret ? caret : anchor; }
static bool is_cont(char c) { return ((unsigned char)c & 0xC0) == 0x80; }
static bool is_word(char c) {
    unsigned char u = (unsigned char)c;
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
           (u >= '0' && u <= '9') || u == '_' || u >= 0x80;
}

static int prev_cp(int p) {
    if (p <= 0)
        return 0;
    p--;
    while (p > 0 && is_cont(buf[p]))
        p--;
    return p;
}

static int next_cp(int p) {
    if (p >= buf_len)
        return buf_len;
    p++;
    while (p < buf_len && is_cont(buf[p]))
        p++;
    return p;
}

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

static int word_left(int p) {
    while (p > 0) {
        int np = prev_cp(p);
        if (is_word(buf[np]))
            break;
        p = np;
    }
    while (p > 0) {
        int np = prev_cp(p);
        if (!is_word(buf[np]))
            break;
        p = np;
    }
    return p;
}
static int word_right(int p) {
    while (p < buf_len && !is_word(buf[p]))
        p = next_cp(p);
    while (p < buf_len && is_word(buf[p]))
        p = next_cp(p);
    return p;
}

static int visible_lines(void) {
    return visible_lines_for((float)logic_view_h, logic_geom.line_h, find_open);
}

static float visible_text_w(void) {
    float w = (float)logic_view_w - TEXT_X - SCROLLBAR_W - 12.0f;
    return w < 40.0f ? 40.0f : w;
}

static void clamp_scroll(void) {
    int maxs = logic_geom.line_count - visible_lines();
    if (maxs < 0)
        maxs = 0;
    if (scroll > maxs)
        scroll = maxs;
    if (scroll < 0)
        scroll = 0;
    if (scroll_x < 0.0f)
        scroll_x = 0.0f;
}

static void reveal_caret(void) {
    int l = line_of_byte(&logic_geom, caret);
    int vis = visible_lines();
    if (l < scroll)
        scroll = l;
    if (l >= scroll + vis)
        scroll = l - vis + 1;

    float cx = line_byte_to_rel_x(&logic_geom, l, caret);
    float vw = visible_text_w();
    float margin = 32.0f;
    if (cx <= vw - margin)
        scroll_x = 0.0f;
    else if (cx < scroll_x)
        scroll_x = cx > margin ? cx - margin : 0.0f;
    else if (cx > scroll_x + vw)
        scroll_x = cx - vw + margin;
    if (scroll_x < 0.0f)
        scroll_x = 0.0f;
    scroll_x = floorf(scroll_x + 0.5f);
    clamp_scroll();
}

static void find_recount(int active_start) {
    find_match_count = 0;
    find_match_idx = 0;
    if (find_len <= 0)
        return;
    for (int i = 0; i + find_len <= buf_len;) {
        if (match_ci(buf, buf_len, i, find_query, find_len)) {
            find_match_count++;
            if (i == active_start)
                find_match_idx = find_match_count;
            i += find_len;
        } else {
            i++;
        }
    }
}

/* After a text mutation, update geometry, find matches, and dirty state. */
static void finish_change(void) {
    quit_armed = false;
    drop_armed_path[0] = '\0';
    msg[0] = '\0';
    geom_rebuild(&logic_geom, buf, buf_len, logic_face);
    if (find_open)
        find_recount(has_sel() ? sel_lo() : -1);
    reveal_caret();
    dirty = true;
}

/* Only the caret or selection moved. */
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
    int p = dir < 0 ? prev_cp(caret) : next_cp(caret);
    move_to(p, extend);
}

static void move_word(int dir, bool extend) {
    move_to(dir < 0 ? word_left(caret) : word_right(caret), extend);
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

/* --- undo / redo ----------------------------------------------------------- */
/* Typing and repeated backspace group into one undo step each. */
static void undo_prepare(int kind) {
    if (hist_len > hist_pos + 1)
        hist_len = hist_pos + 1; /* new edit discards redo branch */
    if (kind == last_kind && (kind == K_TYPE || kind == K_DEL))
        return;
    hist[hist_pos].caret = caret;
    hist[hist_pos].anchor = anchor;
    if (hist_pos + 1 == HIST_CAP) {
        memmove(&hist[0], &hist[1], (HIST_CAP - 1) * sizeof hist[0]);
        hist_pos--;
    }
    hist_pos++;
    hist_len = hist_pos + 1;
    last_kind = kind;
}

static void undo_commit(void) {
    undo_rec *r = &hist[hist_pos];
    memcpy(r->text, buf, (size_t)buf_len);
    r->len = buf_len;
    r->caret = caret;
    r->anchor = anchor;
    r->epoch = next_epoch++;
    modified = (r->epoch != saved_epoch);
    finish_change();
}

static void restore_hist(int pos) {
    undo_rec *r = &hist[pos];
    memcpy(buf, r->text, (size_t)r->len);
    buf_len = r->len;
    buf[buf_len] = '\0';
    caret = r->caret;
    anchor = r->anchor;
    last_kind = K_NONE;
    goal_col = -1;
    modified = (r->epoch != saved_epoch);
    finish_change();
}

static void undo_pop(void) {
    if (hist_pos == 0) {
        set_msg("nothing to undo");
        dirty = true;
        return;
    }
    hist_pos--;
    restore_hist(hist_pos);
}

static void redo_pop(void) {
    if (hist_pos + 1 >= hist_len) {
        set_msg("nothing to redo");
        dirty = true;
        return;
    }
    hist_pos++;
    restore_hist(hist_pos);
}

/* --- editing --------------------------------------------------------------- */
static void delete_range(int lo, int hi) {
    memmove(buf + lo, buf + hi, (size_t)(buf_len - hi));
    buf_len -= hi - lo;
    buf[buf_len] = '\0';
    caret = anchor = lo;
}

/* Validate the complete replacement before changing the document. In
 * particular, deleting a newline can join two otherwise legal long lines. */
static bool can_replace(int lo, int hi, const char *s, int n) {
    int total = buf_len - (hi - lo) + n;
    if (total >= BUF_CAP - 1) {
        set_msg("buffer is full");
        dirty = true;
        return false;
    }
    int lines = 1, width = 0;
    for (int i = 0; i < total; i++) {
        char c = i < lo ? buf[i] :
                 i < lo + n ? s[i - lo] : buf[hi + i - lo - n];
        if (c == '\n') {
            width = 0;
            if (++lines > MAX_LINES) {
                set_msg("document is full (512 lines)");
                dirty = true;
                return false;
            }
        } else if (++width > LINE_MAX_BYTES) {
            set_msg("line is full");
            dirty = true;
            return false;
        }
    }
    return true;
}

static void insert_text(const char *s, int n, int kind) {
    int lo = sel_lo(), hi = sel_hi();
    if (!can_replace(lo, hi, s, n))
        return;
    undo_prepare(kind);
    if (lo != hi)
        delete_range(lo, hi);
    memmove(buf + caret + n, buf + caret, (size_t)(buf_len - caret));
    memcpy(buf + caret, s, (size_t)n);
    buf_len += n;
    caret += n;
    anchor = caret;
    buf[buf_len] = '\0';
    undo_commit();
}

/* delete the selection, or one character / one word in the given direction */
static void delete_op(bool forward, bool word) {
    if (has_sel()) {
        if (!can_replace(sel_lo(), sel_hi(), "", 0))
            return;
        undo_prepare(K_EDIT);
        delete_range(sel_lo(), sel_hi());
        undo_commit();
        return;
    }
    int lo = caret, hi = caret;
    if (word) {
        if (forward)
            hi = word_right(caret);
        else
            lo = word_left(caret);
    } else if (forward) {
        if (caret >= buf_len)
            return;
        hi = next_cp(caret);
    } else {
        if (caret == 0)
            return;
        lo = prev_cp(caret);
    }
    if (lo == hi || !can_replace(lo, hi, "", 0))
        return;
    undo_prepare(word ? K_EDIT : (forward ? K_EDIT : K_DEL));
    delete_range(lo, hi);
    undo_commit();
}

/* Tab / Shift+Tab over whole lines: add or remove up to TAB_SPACES leading
 * spaces on every line the selection touches. The lines stay selected. */
static void indent_lines(bool dedent) {
    int lo = sel_lo(), hi = sel_hi();
    /* If a selection ends cleanly at col 0 of a subsequent line, don't touch
     * that trailing line. */
    int eff_hi = (hi > lo && hi == line_start_of(hi)) ? hi - 1 : hi;
    int ls = line_start_of(lo);
    int le = line_end_of(eff_hi);
    int n = 0; /* bytes written to scratch_a */
    int i = ls;
    for (;;) {
        int e = line_end_of(i);
        int skip = 0;
        if (dedent) {
            while (skip < TAB_SPACES && i + skip < e && buf[i + skip] == ' ')
                skip++;
        } else if (e - i + TAB_SPACES > LINE_MAX_BYTES) {
            set_msg("line is full");
            dirty = true;
            return;
        }
        int chunk = e - i - skip + (dedent ? 0 : TAB_SPACES);
        if (n + chunk + (e < le ? 1 : 0) >= BUF_CAP) {
            set_msg("buffer is full");
            dirty = true;
            return;
        }
        if (!dedent) {
            memset(scratch_a + n, ' ', TAB_SPACES);
            n += TAB_SPACES;
        }
        memcpy(scratch_a + n, buf + i + skip, (size_t)(e - i - skip));
        n += e - i - skip;
        if (e >= le)
            break;
        scratch_a[n++] = '\n';
        i = e + 1;
    }
    int delta = n - (le - ls);
    if (delta == 0)
        return; /* nothing changed (e.g. Shift+Tab on unindented lines) */
    int new_len = ls + n + (buf_len - le);
    if (new_len >= BUF_CAP - 1) {
        set_msg("buffer is full");
        dirty = true;
        return;
    }
    undo_prepare(K_EDIT);
    memcpy(scratch_b, buf, (size_t)ls);
    memcpy(scratch_b + ls, scratch_a, (size_t)n);
    memcpy(scratch_b + ls + n, buf + le, (size_t)(buf_len - le));
    memcpy(buf, scratch_b, (size_t)new_len);
    buf_len = new_len;
    buf[buf_len] = '\0';
    if (has_sel()) {
        bool fwd = anchor < caret;
        int a = ls, c = ls + n;
        anchor = fwd ? a : c;
        caret = fwd ? c : a;
    } else {
        caret += delta;
        if (caret < ls)
            caret = ls;
        anchor = caret;
    }
    undo_commit();
}

static void newline(void) {
    /* keep the surviving line's leading spaces (before any active selection) */
    char tmp[LINE_MAX_BYTES + 2];
    int start = has_sel() ? sel_lo() : caret;
    int ls = line_start_of(start);
    int n = 0;
    tmp[n++] = '\n';
    for (int i = ls; i < start && buf[i] == ' ' && n < LINE_MAX_BYTES; i++)
        tmp[n++] = ' ';
    insert_text(tmp, n, K_TYPE);
}

static void duplicate_op(void) {
    if (has_sel()) {
        int lo = sel_lo(), hi = sel_hi();
        int n = hi - lo;
        if (!can_replace(hi, hi, buf + lo, n))
            return;
        memcpy(scratch_a, buf + lo, (size_t)n);
        undo_prepare(K_EDIT);
        memmove(buf + hi + n, buf + hi, (size_t)(buf_len - hi));
        memcpy(buf + hi, scratch_a, (size_t)n);
        buf_len += n;
        buf[buf_len] = '\0';
        anchor = hi;
        caret = hi + n;
        undo_commit();
        return;
    }
    int ls = line_start_of(caret);
    int le = line_end_of(caret);
    int col_off = caret - ls;
    int line_n = le - ls;
    scratch_a[0] = '\n';
    memcpy(scratch_a + 1, buf + ls, (size_t)line_n);
    int n = line_n + 1;
    if (!can_replace(le, le, scratch_a, n))
        return;
    undo_prepare(K_EDIT);
    memmove(buf + le + n, buf + le, (size_t)(buf_len - le));
    memcpy(buf + le, scratch_a, (size_t)n);
    buf_len += n;
    buf[buf_len] = '\0';
    caret = le + 1 + col_off;
    anchor = caret;
    undo_commit();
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
    if (!can_replace(sel_lo(), sel_hi(), "", 0))
        return;
    copy_sel();
    undo_prepare(K_EDIT);
    delete_range(sel_lo(), sel_hi());
    undo_commit();
}

static void paste(void) {
    if (clip_len > 0)
        insert_text(clip, clip_len, K_EDIT);
}

/* --- find bar -------------------------------------------------------------- */
/* Jump to the next (dir >= 0) or previous (dir < 0) non-overlapping match
 * relative to `from`, wrapping around the buffer. Uses the same stepping rule
 * as find_recount and the renderer highlights so the match index is always
 * 1..find_match_count whenever any match exists. */
static bool find_jump(int dir, int from) {
    if (find_len <= 0 || buf_len < find_len) {
        find_match_count = 0;
        find_match_idx = 0;
        dirty = true;
        return false;
    }
    int first = -1, last = -1;
    int next_m = -1, prev_m = -1;
    for (int i = 0; i + find_len <= buf_len;) {
        if (match_ci(buf, buf_len, i, find_query, find_len)) {
            if (first < 0)
                first = i;
            last = i;
            if (next_m < 0 && i >= from)
                next_m = i;
            if (i <= from)
                prev_m = i;
            i += find_len;
        } else {
            i++;
        }
    }
    int found = -1;
    if (first >= 0)
        found = (dir >= 0) ? (next_m >= 0 ? next_m : first)
                           : (prev_m >= 0 ? prev_m : last);
    if (found >= 0) {
        anchor = found;
        caret = found + find_len;
        goal_col = -1;
        last_kind = K_NONE;
        find_recount(found);
        reveal_caret();
        dirty = true;
        return true;
    }
    find_match_count = 0;
    find_match_idx = 0;
    if (has_sel())
        anchor = caret = sel_lo();
    dirty = true;
    return false;
}

static void open_find(void) {
    find_open = true;
    if (has_sel()) {
        int lo = sel_lo(), hi = sel_hi();
        int n = hi - lo;
        bool single_line = true;
        for (int i = lo; i < hi; i++) {
            if (buf[i] == '\n') {
                single_line = false;
                break;
            }
        }
        if (single_line && n > 0 && n < FIND_CAP - 1) {
            memcpy(find_query, buf + lo, (size_t)n);
            find_len = n;
            find_query[find_len] = '\0';
        }
    }
    if (find_len > 0)
        find_jump(1, has_sel() ? sel_lo() : caret);
    else
        find_recount(-1);
    clamp_scroll();
    dirty = true;
}

static void close_find(void) {
    if (!find_open)
        return;
    find_open = false;
    clamp_scroll();
    dirty = true;
}

static void toggle_face(void) {
    if (!g_hires_ok) {
        set_msg("smooth font unavailable");
        dirty = true;
        return;
    }
    logic_face = (logic_face == AME_FONT_PIXEL) ? AME_FONT_SMOOTH : AME_FONT_PIXEL;
    geom_rebuild(&logic_geom, buf, buf_len, logic_face);
    reveal_caret();
    set_msg(logic_face == AME_FONT_SMOOTH ? "font: smooth" : "font: pixel");
    dirty = true;
}

/* --- word/line click selection --------------------------------------------- */
static void select_word_at(int idx) {
    if (buf_len == 0) {
        move_to(0, false);
        return;
    }
    int ls = line_start_of(idx);
    int le = line_end_of(idx);
    if (ls == le) {
        move_to(ls, false); /* empty line: keep caret here, do not select '\n' */
        return;
    }
    int p = idx < le ? idx : prev_cp(le);
    if (is_word(buf[p])) {
        int lo = p, hi = next_cp(p);
        while (lo > 0 && is_word(buf[prev_cp(lo)]))
            lo = prev_cp(lo);
        while (hi < buf_len && is_word(buf[hi]))
            hi = next_cp(hi);
        anchor = lo;
        move_to(hi, true);
    } else if (buf[p] == ' ') {
        int lo = p, hi = p + 1;
        while (lo > 0 && buf[lo - 1] == ' ')
            lo--;
        while (hi < buf_len && buf[hi] == ' ')
            hi++;
        anchor = lo;
        move_to(hi, true);
    } else {
        anchor = p;
        move_to(next_cp(p), true);
    }
}

static void select_line_at(int idx) {
    int ls = line_start_of(idx);
    int le = line_end_of(idx);
    anchor = ls;
    move_to(le, true);
}

/* --- file I/O -------------------------------------------------------------- */
/* Pick initial file path: first positional CLI arg (supports `--` end of
 * options), else $AME_PAD_FILE, else "pad.txt". Returns false on -h/--help,
 * bad options, extra args, or overlong path (prints a message to stderr). */
static bool select_initial_file(int argc, const char *(*get_arg)(int),
                                const char *env_file,
                                char *out, size_t out_cap) {
    const char *chosen = NULL;
    bool end_opts = false;
    for (int i = 1; i < argc; i++) {
        const char *a = get_arg(i);
        if (!a)
            break;
        if (!end_opts && strcmp(a, "--") == 0) {
            end_opts = true;
            continue;
        }
        if (!end_opts && (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0)) {
            fprintf(stderr,
                    "usage: text_pad [file]\n"
                    "  file          text file to edit (overrides $AME_PAD_FILE and pad.txt)\n"
                    "  Ctrl+S        save    Ctrl+Q / ESC  exit\n");
            return false;
        }
        if (!end_opts && a[0] == '-' && a[1] != '\0') {
            fprintf(stderr,
                    "text_pad: unknown option '%s' (use -- for files starting with '-')\n",
                    a);
            return false;
        }
        if (chosen) {
            fprintf(stderr,
                    "text_pad: expected at most one file argument (got '%s' and '%s')\n",
                    chosen, a);
            return false;
        }
        chosen = a;
    }
    if (!chosen || !chosen[0])
        chosen = (env_file && env_file[0]) ? env_file : "pad.txt";
    if (snprintf(out, out_cap, "%s", chosen) >= (int)out_cap) {
        fprintf(stderr, "text_pad: file path is too long\n");
        return false;
    }
    return true;
}

/* Refuse unsupported files instead of opening a truncated or damaged copy
 * that Ctrl+S could overwrite. Stage the read before touching the document. */
static bool load_file_from(const char *path, bool startup) {
    errno = 0;
    FILE *f = ame_fs_fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) {
            if (path != file_name)
                snprintf(file_name, sizeof file_name, "%s", path);
            buf_len = 0;
            buf[0] = '\0';
            caret = anchor = 0;
            scroll = 0;
            scroll_x = 0.0f;
            quit_armed = false;
            drop_armed_path[0] = '\0';
            hist_reset();
            set_msg("new file");
            return true;
        }
        if (startup)
            fprintf(stderr, "text_pad: cannot open %s for reading\n", path);
        else
            set_msg("cannot open file");
        return false;
    }
    int n = 0, c, lines = 1, width = 0;
    bool ok = true;
    while ((c = fgetc(f)) != EOF) {
        if (c == '\r')
            continue; /* existing CRLF normalization */
        if (c == 0 || n >= BUF_CAP - 2) { ok = false; break; }
        if (c == '\n') {
            width = 0;
            if (++lines > MAX_LINES) { ok = false; break; }
        } else if (++width > LINE_MAX_BYTES) { ok = false; break; }
        scratch_a[n++] = (char)c;
    }
    if (ferror(f))
        ok = false;
    if (fclose(f) != 0)
        ok = false;
    if (!ok) {
        if (startup)
            fprintf(stderr,
                    "text_pad: cannot open %s: read error or file exceeds editor limits / contains NUL\n",
                    path);
        else
            set_msg("cannot open file (binary or exceeds limits)");
        return false;
    }
    if (path != file_name)
        snprintf(file_name, sizeof file_name, "%s", path);
    memcpy(buf, scratch_a, (size_t)n);
    buf[n] = '\0';
    buf_len = n;
    caret = anchor = 0;
    scroll = 0;
    scroll_x = 0.0f;
    quit_armed = false;
    drop_armed_path[0] = '\0';
    hist_reset();
    set_msg("opened");
    return true;
}

static bool load_file(void) {
    return load_file_from(file_name, true);
}

static void save_file(void) {
    FILE *f = ame_fs_fopen(file_name, "wb");
    if (!f) {
        set_msg("save failed");
        dirty = true;
        return;
    }
    size_t w = fwrite(buf, 1, (size_t)buf_len, f);
    int close_result = fclose(f);
    if (w != (size_t)buf_len || close_result != 0) {
        set_msg("save failed (write error)");
        dirty = true;
        return;
    }
    saved_epoch = hist[hist_pos].epoch;
    modified = false;
    quit_armed = false;
    drop_armed_path[0] = '\0';
    last_kind = K_NONE; /* next edit starts a fresh undo step */
    char path[640];
    const char *p = ame_fs_write_path(file_name, path, sizeof path);
    LOGD("text_pad: saved %s (%d bytes)", p ? p : file_name, buf_len);
    snprintf(msg, sizeof msg, "saved to %.148s", p ? p : file_name);
    dirty = true;
}

static void request_exit(bool force) {
    if (force || !modified || quit_armed) {
        quit_requested = true;
        ame_request_quit();
        return;
    }
    quit_armed = true;
    set_msg("unsaved changes: Ctrl+S save, Ctrl+Q / ESC again to exit");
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
    find_matching_bracket(buf, buf_len, caret, &pub.bracket_a, &pub.bracket_b);
    pub.scroll = scroll;
    pub.scroll_x = scroll_x;
    pub.face = logic_face;
    pub.find_open = find_open;
    pub.quit_armed = quit_armed;
    pub.find_match_count = find_match_count;
    pub.find_match_idx = find_match_idx;
    memcpy(pub.find_query, find_query, (size_t)find_len + 1);

    int l = line_of_byte(&logic_geom, caret);
    int col = glyph_col(&logic_geom, l, caret);
    char sel_buf[32];
    if (has_sel())
        snprintf(sel_buf, sizeof sel_buf, "   Sel %d", sel_hi() - sel_lo());
    else
        sel_buf[0] = '\0';
    char disp_name[40];
    size_t fn_len = strlen(file_name);
    if (fn_len <= 36)
        snprintf(disp_name, sizeof disp_name, "%.36s", file_name);
    else
        snprintf(disp_name, sizeof disp_name, "...%.33s", file_name + (fn_len - 33));
    snprintf(pub.status, sizeof pub.status,
             "%s%s   Ln %d/%d, Col %d%s",
             disp_name, modified ? " *" : "",
             l + 1, logic_geom.line_count, col + 1,
             sel_buf);
    snprintf(pub.notice, sizeof pub.notice, "%s", msg);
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

static bool is_modifier_key(int k) {
    return k == AME_KEY_LCTRL || k == AME_KEY_RCTRL ||
           k == AME_KEY_LSHIFT || k == AME_KEY_RSHIFT ||
           k == AME_KEY_LALT || k == AME_KEY_RALT;
}

/* Chords that must not auto-repeat when held past REPEAT_DELAY. */
static bool is_oneshot_key(int k, bool ctrl) {
    if (k == AME_KEY_F2)
        return true;
    if (!ctrl)
        return false;
    return k == AME_KEY_S || k == AME_KEY_Q || k == AME_KEY_A || k == AME_KEY_C ||
           k == AME_KEY_X || k == AME_KEY_F || k == AME_KEY_D;
}

static void find_key_action(int k, bool ctrl, bool shift) {
    if (ctrl) {
        switch (k) {
        case AME_KEY_S: save_file(); break;
        case AME_KEY_Q: request_exit(shift); break;
        case AME_KEY_F: open_find(); break;
        case AME_KEY_V:
            if (clip_len > 0) {
                for (int i = 0; i < clip_len && clip[i] != '\n'
                                && find_len + 1 < FIND_CAP; i++)
                    find_query[find_len++] = clip[i];
                find_query[find_len] = '\0';
                if (find_len > 0)
                    find_jump(1, has_sel() ? sel_lo() : caret);
                dirty = true;
            }
            break;
        case AME_KEY_G:
            find_jump(shift ? -1 : 1,
                      shift ? (has_sel() ? sel_lo() - 1 : caret - 1)
                            : (has_sel() ? sel_lo() + 1 : caret));
            break;
        case AME_KEY_BACKSPACE:
            find_len = 0;
            find_query[0] = '\0';
            find_recount(-1);
            dirty = true;
            break;
        default: break;
        }
        return;
    }
    switch (k) {
    case AME_KEY_F3:
    case AME_KEY_RETURN:
    case AME_KEY_KP_ENTER:
        find_jump(shift ? -1 : 1,
                  shift ? (has_sel() ? sel_lo() - 1 : caret - 1)
                        : (has_sel() ? sel_lo() + 1 : caret));
        break;
    case AME_KEY_BACKSPACE:
        if (find_len > 0) {
            find_query[--find_len] = '\0';
            if (find_len > 0)
                find_jump(1, has_sel() ? sel_lo() : caret);
            else
                find_recount(-1);
            dirty = true;
        }
        break;
    default: {
        char c = map_key(k, shift);
        if (c && find_len + 1 < FIND_CAP) {
            find_query[find_len++] = c;
            find_query[find_len] = '\0';
            find_jump(1, has_sel() ? sel_lo() : caret);
            dirty = true;
        }
        break;
    }
    }
}

static void key_action(int k, bool ctrl, bool shift) {
    if (k == AME_KEY_F2 && !ctrl) {
        toggle_face();
        return;
    }
    if (find_open) {
        find_key_action(k, ctrl, shift);
        return;
    }
    if (ctrl) {
        switch (k) {
        case AME_KEY_A:
            anchor = 0;
            move_to(buf_len, true);
            break;
        case AME_KEY_S: save_file(); break;
        case AME_KEY_Q: request_exit(shift); break;
        case AME_KEY_C: copy_sel(); break;
        case AME_KEY_X: cut_sel(); break;
        case AME_KEY_V: paste(); break;
        case AME_KEY_Z:
            if (shift)
                redo_pop();
            else
                undo_pop();
            break;
        case AME_KEY_Y: redo_pop(); break;
        case AME_KEY_D: duplicate_op(); break;
        case AME_KEY_F: open_find(); break;
        case AME_KEY_LEFT: move_word(-1, shift); break;
        case AME_KEY_RIGHT: move_word(1, shift); break;
        case AME_KEY_BACKSPACE: delete_op(false, true); break;
        case KEY_DELETE: delete_op(true, true); break;
        case AME_KEY_HOME: move_to(0, shift); break;
        case AME_KEY_END: move_to(buf_len, shift); break;
        default: break; /* other Ctrl chords do nothing */
        }
        return;
    }
    int vis = visible_lines();
    switch (k) {
    case AME_KEY_F3:
        if (find_len > 0)
            find_jump(shift ? -1 : 1,
                      shift ? (has_sel() ? sel_lo() - 1 : caret - 1)
                            : (has_sel() ? sel_lo() + 1 : caret));
        break;
    case AME_KEY_BACKSPACE: delete_op(false, false); break;
    case KEY_DELETE: delete_op(true, false); break;
    case AME_KEY_RETURN:
    case AME_KEY_KP_ENTER: newline(); break;
    case AME_KEY_TAB:
        if (shift)
            indent_lines(true);
        else if (has_sel() && line_of_byte(&logic_geom, sel_lo())
                                  != line_of_byte(&logic_geom, sel_hi()))
            indent_lines(false);
        else
            insert_text("    ", TAB_SPACES, K_TYPE);
        break;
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
    quit_requested = false;
    quit_armed = false;
    drop_armed_path[0] = '\0';
    atomic_store_explicit(&g_drop_state, 0, memory_order_relaxed);

    const char *env = getenv("AME_PAD_FILE");
    if (!select_initial_file(ame_argc(), ame_argv, env,
                             file_name, sizeof file_name))
        return 1;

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

    /* Pass 0 draws document text/highlights/caret; chrome pass draws gutter,
     * scrollbar, find/notice bars and status text; button pass draws opaque
     * right-aligned Save/Exit controls strictly on top (render sort key is
     * pass -> tex -> layer). */
    g_chrome_pass = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED,
        .order = AME_RP_ORDER_DEFAULT + 10,
        .blend = AME_RP_BLEND_INHERIT,
        .depth = AME_RP_DEPTH_INHERIT,
    });
    if (g_chrome_pass < 0)
        return 1;
    g_btn_pass = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED,
        .order = AME_RP_ORDER_DEFAULT + 20,
        .blend = AME_RP_BLEND_INHERIT,
        .depth = AME_RP_DEPTH_INHERIT,
    });
    if (g_btn_pass < 0)
        return 1;

    if (text_init(true) < 0)
        return 1;
    g_hires_ok = (text_init_hires() >= 0);

    if (!load_file())
        return 1;

    geom_rebuild(&logic_geom, buf, buf_len, logic_face);
    pad_snap_t_snap_init(&SNAP);
    publish();
    return 0;
}

int app_event(const ame_ev *ev) {
    if (!ev)
        return 0;
    if (ev->kind == AME_EV_DROP_FILE && ev->path && ev->path[0]) {
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                &g_drop_state, &expected, 1,
                memory_order_acquire, memory_order_relaxed)) {
            if (snprintf(g_drop_path, sizeof g_drop_path, "%s", ev->path)
                < (int)sizeof g_drop_path) {
                atomic_store_explicit(&g_drop_state, 2, memory_order_release);
            } else {
                atomic_store_explicit(&g_drop_state, 0, memory_order_release);
            }
        }
        return 1;
    }
    return 0;
}

static void handle_dropped_file(const char *path) {
    if (modified && strcmp(drop_armed_path, path) != 0) {
        snprintf(drop_armed_path, sizeof drop_armed_path, "%s", path);
        set_msg("unsaved changes: Ctrl+S save, or drop file again to open");
        dirty = true;
        return;
    }
    if (load_file_from(path, false)) {
        find_open = false;
        find_match_count = 0;
        find_match_idx = 0;
        geom_rebuild(&logic_geom, buf, buf_len, logic_face);
        clamp_scroll();
        reveal_caret();
    }
    dirty = true;
}

int app_fixed(float dt) {
    (void)dt;
    step_count++;

    /* Observe dropped file from main thread via atomic handoff. */
    if (atomic_load_explicit(&g_drop_state, memory_order_acquire) == 2) {
        char path[sizeof g_drop_path];
        snprintf(path, sizeof path, "%s", g_drop_path);
        atomic_store_explicit(&g_drop_state, 0, memory_order_release);
        handle_dropped_file(path);
    }

    /* Observe viewport resize on the logic thread (no race on `dirty`). */
    int vw = atomic_load(&g_view_w);
    int vh = atomic_load(&g_view_h);
    if (vw != logic_view_w || vh != logic_view_h) {
        logic_view_w = vw;
        logic_view_h = vh;
        clamp_scroll();
        reveal_caret();
        dirty = true;
    }

    bool ctrl = in_key_down_raw(AME_KEY_LCTRL) || in_key_down_raw(AME_KEY_RCTRL);
    bool shift = in_key_down_raw(AME_KEY_LSHIFT) || in_key_down_raw(AME_KEY_RSHIFT);

    if (in_pressed(AME_ACT_CANCEL)) {
        if (find_open) {
            close_find();
        } else {
            request_exit(false);
        }
    }

    /* keys: edge on press, then auto-repeat while held (except one-shot chords) */
    for (int k = 1; k < AME_KEYS_MAX && !quit_requested; k++) {
        if (!in_key_down_raw(k)) {
            held_steps[k] = 0;
            continue;
        }
        held_steps[k]++;
        if (is_modifier_key(k))
            continue;
        uint32_t s = held_steps[k];
        bool fire = s == 1 || (!is_oneshot_key(k, ctrl) && s > REPEAT_DELAY
                               && (s - REPEAT_DELAY) % REPEAT_RATE == 0);
        if (fire)
            key_action(k, ctrl, shift);
    }

    if (quit_requested) {
        if (dirty)
            publish();
        return 1;
    }

    /* mouse: status-bar Save/Exit buttons, scrollbar, or document click/drag */
    float mx = -1.0f, my = -1.0f;
    in_mouse_pos(&mx, &my);
    bool left = in_held(AME_ACT_CONFIRM);
    float bh = bar_height_for(logic_geom.line_h);
    float status_y = (float)logic_view_h - bh;
    float bottom = find_open ? status_y - bh : status_y;
    if (!left) {
        drag_doc = false;
        drag_scrollbar = false;
    }
    if (left && mx >= 0.0f) {
        if (!prev_left && my >= status_y) {
            pad_btn_rect save_btn, exit_btn;
            status_button_rects((float)logic_view_w, (float)logic_view_h,
                                logic_geom.line_h, logic_face, quit_armed,
                                &save_btn, &exit_btn, &logic_btn_lay);
            if (rect_contains(&save_btn, mx, my))
                save_file();
            else if (rect_contains(&exit_btn, mx, my))
                request_exit(false);
        } else if (!prev_left && my < bottom && mx >= (float)logic_view_w - SCROLLBAR_W) {
            float ty, th;
            int vis = visible_lines();
            if (scrollbar_metrics(bottom, logic_geom.line_count, vis, scroll, &ty, &th)) {
                drag_scrollbar = true;
                if (my >= ty && my <= ty + th)
                    drag_sb_grab = my - ty;
                else
                    drag_sb_grab = 0.5f * th;
            }
        }
        if (drag_scrollbar) {
            float ty, th;
            int vis = visible_lines();
            if (scrollbar_metrics(bottom, logic_geom.line_count, vis, scroll, &ty, &th)) {
                float track_span = (bottom - 8.0f) - th;
                int maxs = logic_geom.line_count - vis;
                if (track_span > 0.0f && maxs > 0) {
                    float t = (my - drag_sb_grab - 4.0f) / track_span;
                    if (t < 0.0f)
                        t = 0.0f;
                    if (t > 1.0f)
                        t = 1.0f;
                    int ns = (int)floorf(t * (float)maxs + 0.5f);
                    if (ns != scroll) {
                        scroll = ns;
                        clamp_scroll();
                        dirty = true;
                    }
                }
            }
        } else if (!prev_left && my < bottom) {
            float doc_x = mx < TEXT_X ? mx : mx + scroll_x;
            float doc_y = my < PAD ? PAD : my;
            int idx = mouse_to_index(&logic_geom, doc_x,
                                     doc_y + (float)scroll * logic_geom.line_h, buf_len);
            drag_doc = true;
            if (find_open)
                close_find();
            if (!shift && step_count - last_click_step <= DBLCLICK_STEPS
                && fabsf(mx - last_click_x) <= DBLCLICK_PX
                && fabsf(my - last_click_y) <= DBLCLICK_PX) {
                click_streak = (click_streak % 3) + 1;
            } else {
                click_streak = 1;
            }
            last_click_step = step_count;
            last_click_x = mx;
            last_click_y = my;
            if (click_streak == 2)
                select_word_at(idx);
            else if (click_streak == 3)
                select_line_at(idx);
            else
                move_to(idx, shift);
        } else if (drag_doc && click_streak == 1) {
            if ((my < PAD || my >= bottom) && step_count - drag_scroll_step >= 45u) {
                int old_scroll = scroll;
                scroll += my < PAD ? -1 : 1;
                clamp_scroll();
                drag_scroll_step = step_count;
                if (scroll != old_scroll)
                    dirty = true;
            }
            float doc_x = mx < TEXT_X ? mx : mx + scroll_x;
            float doc_y = my < PAD ? PAD : (my < bottom ? my : bottom - 1.0f);
            int idx = mouse_to_index(&logic_geom, doc_x,
                                     doc_y + (float)scroll * logic_geom.line_h, buf_len);
            if (idx != caret)
                move_to(idx, true);
        }
    }
    prev_left = left;

    /* wheel: vertical lines (or horizontal px with Shift held) */
    float w = in_axis(AME_AXIS_WHEEL);
    if (w != 0.0f) {
        if (shift) {
            float max_w = 0.0f;
            for (int l = 0; l < logic_geom.line_count; l++) {
                if (logic_geom.lay[l].w > max_w)
                    max_w = logic_geom.lay[l].w;
            }
            float max_sx = max_w - visible_text_w() + 32.0f;
            if (max_sx < 0.0f)
                max_sx = 0.0f;
            float nsx = floorf(scroll_x - w * 64.0f + 0.5f);
            if (nsx < 0.0f)
                nsx = 0.0f;
            if (nsx > max_sx)
                nsx = floorf(max_sx + 0.5f);
            if (nsx != scroll_x) {
                scroll_x = nsx;
                dirty = true;
            }
        } else {
            wheel_acc -= w * WHEEL_LINES;
            int n = (int)wheel_acc;
            wheel_acc -= (float)n;
            if (n != 0) {
                scroll += n;
                clamp_scroll();
                dirty = true;
            }
        }
    }

    if (dirty)
        publish();
    return quit_requested ? 1 : 0;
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
}

/* --- render thread --------------------------------------------------------- */
static pad_snap_t cur;
static pad_geom draw_geom;
static uint32_t draw_rev = 0xFFFFFFFFu;
static ame_text_layout status_lay = { 0 };
static ame_text_layout notice_lay = { 0 };
static ame_text_layout btn_lay = { 0 };

/* Layout `src` truncated with "..." if needed so it fits within `max_w` px. */
static void layout_fitted(const char *src, float max_w, int face,
                          ame_text_layout *out) {
    text_layout_plain(src, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, out);
    if (max_w <= 0.0f) {
        text_layout_plain("", 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, out);
        return;
    }
    if (out->w <= max_w)
        return;
    char tmp[360];
    int n = (int)strlen(src);
    if (n > (int)sizeof tmp - 4)
        n = (int)sizeof tmp - 4;
    while (n > 0) {
        /* step back to a UTF-8 codepoint boundary */
        n--;
        while (n > 0 && ((unsigned char)src[n] & 0xC0u) == 0x80u)
            n--;
        memcpy(tmp, src, (size_t)n);
        memcpy(tmp + n, "...", 4);
        text_layout_plain(tmp, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, out);
        if (out->w <= max_w)
            return;
    }
    text_layout_plain("", 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, out);
}
static ame_text_layout find_lay = { 0 };
static ame_text_layout find_cnt_lay = { 0 };
static ame_text_layout num_lay = { 0 };
static double blink_t0;

int app_render(void) {
    static pad_snap_t keep; /* survives a failed copy attempt */
    if (pad_snap_t_latest_copy(&SNAP, &keep))
        cur = keep;
    if (cur.rev != draw_rev) {
        geom_rebuild(&draw_geom, cur.text, (int)cur.len, cur.face);
        draw_rev = cur.rev;
        blink_t0 = ame_time_seconds(); /* a keypress shows the caret at once */
    }

    float vw = (float)atomic_load(&g_view_w);
    float vh = (float)atomic_load(&g_view_h);
    float lh = draw_geom.line_h;
    float bh = bar_height_for(lh);
    float status_y = vh - bh;
    float chrome_bottom = cur.find_open ? status_y - bh : status_y;
    float scroll_px = (float)cur.scroll * lh;
    int vis = visible_lines_for(vh, lh, cur.find_open);
    int cur_line = line_of_byte(&draw_geom, cur.caret);
    int face = cur.face;
    double now = ame_time_seconds();
    bool caret_on = fmod(now - blink_t0, BLINK_PERIOD) < 0.5 * BLINK_PERIOD;

    float bg[4] = { 0.08f, 0.09f, 0.12f, 1.0f };
    float cur_bg[4] = { 0.13f, 0.14f, 0.19f, 1.0f };
    float white[4] = { 0.90f, 0.90f, 0.92f, 1.0f };
    float dim[4] = { 0.42f, 0.45f, 0.52f, 1.0f };
    float active_num[4] = { 0.78f, 0.81f, 0.90f, 1.0f };

    rp_begin_frame();

    /* ---- Pass 0: document canvas (highlights, text, caret) ---------------- */
    if (cur_line >= cur.scroll && cur_line < cur.scroll + vis) {
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = TEXT_X - 8.0f, .y = PAD + (float)cur_line * lh - scroll_px,
            .w = vw - (TEXT_X - 8.0f) - SCROLLBAR_W, .h = lh,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { cur_bg[0], cur_bg[1], cur_bg[2], cur_bg[3] },
            .layer = 3 });
    }

    /* matching bracket highlights (behind selection, subtle teal) */
    if (cur.bracket_a >= 0 && cur.bracket_b >= 0) {
        int pair[2] = { cur.bracket_a, cur.bracket_b };
        for (int pi = 0; pi < 2; pi++) {
            int idx = pair[pi];
            int l = line_of_byte(&draw_geom, idx);
            if (l < cur.scroll || l >= cur.scroll + vis)
                continue;
            float x0 = TEXT_X + line_byte_to_rel_x(&draw_geom, l, idx) - cur.scroll_x;
            float x1 = TEXT_X + line_byte_to_rel_x(&draw_geom, l, idx + 1) - cur.scroll_x;
            if (x1 > x0) {
                float ty = PAD + (float)(l - cur.scroll) * lh;
                rp_push_sprite_screen(&(ame_rp_sprite){
                    .tex = rp_white_texture(),
                    .x = x0, .y = ty + 3.0f,
                    .w = x1 - x0, .h = lh - 6.0f,
                    .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                    .tint = { 0.24f, 0.56f, 0.54f, 0.42f },
                    .layer = 4 });
            }
        }
    }

    /* find-match highlights across visible lines (behind selection) */
    if (cur.find_open && cur.find_query[0]) {
        int qlen = (int)strlen(cur.find_query);
        for (int l = cur.scroll; l < draw_geom.line_count && l < cur.scroll + vis; l++) {
            int ls = draw_geom.line_of[l];
            int le = (l + 1 < draw_geom.line_count)
                         ? draw_geom.line_of[l + 1] - 1 : (int)cur.len;
            float ty = PAD + (float)(l - cur.scroll) * lh;
            for (int p = ls; p + qlen <= le;) {
                if (match_ci(cur.text, le, p, cur.find_query, qlen)) {
                    float x0 = TEXT_X + line_byte_to_rel_x(&draw_geom, l, p) - cur.scroll_x;
                    float x1 = TEXT_X + line_byte_to_rel_x(&draw_geom, l, p + qlen) - cur.scroll_x;
                    rp_push_sprite_screen(&(ame_rp_sprite){
                        .tex = rp_white_texture(),
                        .x = x0, .y = ty + 3.0f,
                        .w = x1 - x0, .h = lh - 6.0f,
                        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                        .tint = { 0.72f, 0.56f, 0.16f, 0.45f },
                        .layer = 4 });
                    p += qlen;
                } else {
                    p++;
                }
            }
        }
    }

    /* selection rectangles, behind the text; handles multi-line & empty lines */
    if (cur.sel_start != cur.sel_end) {
        float tint[4] = { 0.35f, 0.45f, 0.75f, 0.48f };
        for (int l = cur.scroll; l < draw_geom.line_count && l < cur.scroll + vis; l++) {
            int ls = draw_geom.line_of[l];
            int line_end = (l + 1 < draw_geom.line_count)
                               ? draw_geom.line_of[l + 1] - 1 : (int)cur.len;
            int next_ls = (l + 1 < draw_geom.line_count)
                              ? draw_geom.line_of[l + 1] : (int)cur.len;
            if (cur.sel_end <= ls || cur.sel_start >= next_ls)
                continue;
            int i0 = cur.sel_start > ls ? cur.sel_start : ls;
            int i1 = cur.sel_end < line_end ? cur.sel_end : line_end;
            float x0 = TEXT_X + line_byte_to_rel_x(&draw_geom, l, i0) - cur.scroll_x;
            float x1 = TEXT_X + line_byte_to_rel_x(&draw_geom, l, i1) - cur.scroll_x;
            if (cur.sel_end > line_end && l + 1 < draw_geom.line_count)
                x1 += 10.0f; /* visible stub when a line's newline is selected */
            if (x1 > x0) {
                float ty = PAD + (float)(l - cur.scroll) * lh;
                rp_push_sprite_screen(&(ame_rp_sprite){
                    .tex = rp_white_texture(),
                    .x = x0, .y = ty + 3.0f,
                    .w = x1 - x0, .h = lh - 6.0f,
                    .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                    .tint = { tint[0], tint[1], tint[2], tint[3] },
                    .layer = 5 });
            }
        }
    }

    /* visible document text lines */
    for (int l = cur.scroll; l < draw_geom.line_count && l < cur.scroll + vis; l++) {
        float ty = PAD + (float)(l - cur.scroll) * lh;
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &draw_geom.lay[l],
            .x = TEXT_X - cur.scroll_x,
            .y = ty,
            .tint = { white[0], white[1], white[2], white[3] },
            .layer = 10,
            .face = face,
        });
    }

    /* document caret (hidden while find bar has focus or scrolled out of view) */
    if (caret_on && !cur.find_open
        && cur_line >= cur.scroll && cur_line < cur.scroll + vis) {
        float cx, cy;
        index_to_px(&draw_geom, cur.caret, &cx, &cy);
        cx -= cur.scroll_x;
        cy -= scroll_px;
        if (cx >= TEXT_X - 2.0f && cx <= vw - SCROLLBAR_W) {
            rp_push_sprite_screen(&(ame_rp_sprite){
                .tex = rp_white_texture(),
                .x = cx, .y = cy + 3.0f, .w = 2.0f, .h = lh - 6.0f,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { white[0], white[1], white[2], white[3] },
                .layer = 6 });
        }
    }

    /* ---- Pass 1: UI chrome (gutter mask, line numbers, scrollbar, bars) --- */
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = g_chrome_pass });

    /* opaque gutter background masks horizontally scrolled text cleanly */
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = 0, .y = 0, .w = TEXT_X - 8.0f, .h = chrome_bottom,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { bg[0], bg[1], bg[2], bg[3] },
        .layer = 1 });

    /* active-line highlight inside the gutter */
    if (cur_line >= cur.scroll && cur_line < cur.scroll + vis) {
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 0, .y = PAD + (float)cur_line * lh - scroll_px,
            .w = TEXT_X - 8.0f, .h = lh,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { cur_bg[0], cur_bg[1], cur_bg[2], cur_bg[3] },
            .layer = 2 });
    }

    /* gutter divider */
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = TEXT_X - 8.0f, .y = 0, .w = 1.0f, .h = chrome_bottom,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.25f, 0.27f, 0.33f, 1.0f },
        .layer = 3 });

    /* gutter line numbers */
    for (int l = cur.scroll; l < draw_geom.line_count && l < cur.scroll + vis; l++) {
        float ty = PAD + (float)(l - cur.scroll) * lh;
        char num[16];
        snprintf(num, sizeof num, "%d", l + 1);
        text_layout_plain(num, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, &num_lay);
        const float *c = (l == cur_line) ? active_num : dim;
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &num_lay,
            .x = TEXT_X - 16.0f - num_lay.w,
            .y = ty,
            .tint = { c[0], c[1], c[2], c[3] },
            .layer = 10,
            .face = face,
        });
    }

    /* right-edge vertical scrollbar track + thumb (also masks right overflow) */
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = vw - SCROLLBAR_W, .y = 0, .w = SCROLLBAR_W, .h = chrome_bottom,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.10f, 0.11f, 0.15f, 1.0f },
        .layer = 2 });
    float thumb_y, thumb_h;
    if (scrollbar_metrics(chrome_bottom, draw_geom.line_count, vis, cur.scroll,
                          &thumb_y, &thumb_h)) {
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = vw - SCROLLBAR_W + 2.0f, .y = thumb_y,
            .w = SCROLLBAR_W - 4.0f, .h = thumb_h,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.34f, 0.37f, 0.46f, 1.0f },
            .layer = 3 });
    }

    /* find bar (directly above status bar when open) */
    if (cur.find_open) {
        float fy = chrome_bottom;
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 0, .y = fy, .w = vw, .h = bh,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.13f, 0.15f, 0.21f, 1.0f },
            .layer = 4 });
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 0, .y = fy, .w = vw, .h = 1.0f,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { 0.28f, 0.32f, 0.42f, 1.0f },
            .layer = 5 });

        char fbuf[FIND_CAP + 16];
        snprintf(fbuf, sizeof fbuf, "Find: %s", cur.find_query);
        text_layout_plain(fbuf, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, &find_lay);
        float fty = floorf(fy + 0.5f * (bh - lh));
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &find_lay,
            .x = 0.5f * PAD,
            .y = fty,
            .tint = { 0.92f, 0.93f, 0.96f, 1.0f },
            .layer = 11,
            .face = face,
        });
        if (caret_on) {
            rp_push_sprite_screen(&(ame_rp_sprite){
                .tex = rp_white_texture(),
                .x = 0.5f * PAD + find_lay.w + 1.0f, .y = fty + 3.0f,
                .w = 2.0f, .h = lh - 6.0f,
                .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
                .tint = { 0.92f, 0.93f, 0.96f, 1.0f },
                .layer = 6 });
        }
        char cnt[48];
        if (!cur.find_query[0])
            snprintf(cnt, sizeof cnt, "type to search (ESC closes)");
        else if (cur.find_match_count == 0)
            snprintf(cnt, sizeof cnt, "no matches");
        else
            snprintf(cnt, sizeof cnt, "%d/%d", cur.find_match_idx, cur.find_match_count);
        text_layout_plain(cnt, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, &find_cnt_lay);
        float cnt_col[4] = { 0.72f, 0.76f, 0.84f, 1.0f };
        if (cur.find_query[0] && cur.find_match_count == 0) {
            cnt_col[0] = 0.92f; cnt_col[1] = 0.48f; cnt_col[2] = 0.45f;
        }
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &find_cnt_lay,
            .x = vw - 0.5f * PAD - find_cnt_lay.w,
            .y = fty,
            .tint = { cnt_col[0], cnt_col[1], cnt_col[2], cnt_col[3] },
            .layer = 11,
            .face = face,
        });
    }

    /* status bar along the bottom edge */
    pad_btn_rect save_btn, exit_btn;
    status_button_rects(vw, vh, lh, face, cur.quit_armed,
                        &save_btn, &exit_btn, &btn_lay);
    float status_max_w = save_btn.x - 16.0f - 0.5f * PAD;
    if (status_max_w < 0.0f)
        status_max_w = 0.0f;

    /* Show transient notice inline when it fits cleanly (and not quit_armed);
     * otherwise show a dedicated 100% opaque banner above the status/find bar
     * so warnings like unsaved changes are always fully readable. */
    bool show_notice_banner = false;
    char left_status[512];
    if (cur.notice[0] && !cur.quit_armed) {
        snprintf(left_status, sizeof left_status, "%s   %s",
                 cur.status, cur.notice);
        text_layout_plain(left_status, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face,
                          &status_lay);
        if (status_lay.w > status_max_w) {
            show_notice_banner = true;
            layout_fitted(cur.status, status_max_w, face, &status_lay);
        }
    } else {
        if (cur.notice[0])
            show_notice_banner = true;
        layout_fitted(cur.status, status_max_w, face, &status_lay);
    }

    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = 0, .y = status_y, .w = vw, .h = bh,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.16f, 0.17f, 0.22f, 1.0f },
        .layer = 4 });
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = 0, .y = status_y, .w = vw, .h = 1.0f,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.25f, 0.27f, 0.33f, 1.0f },
        .layer = 5 });
    float status_ty = floorf(status_y + 0.5f * (bh - lh));
    ame_text_draw(&(ame_text_draw_arg){
        .layout = &status_lay,
        .x = 0.5f * PAD,
        .y = status_ty,
        .tint = { 0.85f, 0.87f, 0.90f, 1.0f },
        .layer = 11,
        .face = face,
    });

    /* ---- Pass 2: opaque notice banner + right-aligned Save/Exit buttons --- */
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = g_btn_pass });

    if (show_notice_banner) {
        float ny = chrome_bottom - bh;
        float nbg[4] = { 0.14f, 0.17f, 0.24f, 1.0f };
        float nbd[4] = { 0.30f, 0.36f, 0.48f, 1.0f };
        float ntx[4] = { 0.92f, 0.94f, 0.98f, 1.0f };
        if (cur.quit_armed) {
            nbg[0] = 0.34f; nbg[1] = 0.14f; nbg[2] = 0.14f;
            nbd[0] = 0.68f; nbd[1] = 0.28f; nbd[2] = 0.26f;
            ntx[0] = 0.99f; ntx[1] = 0.94f; ntx[2] = 0.93f;
        }
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 0, .y = ny, .w = vw, .h = bh,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { nbg[0], nbg[1], nbg[2], nbg[3] },
            .layer = 1 });
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 0, .y = ny, .w = vw, .h = 1.0f,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { nbd[0], nbd[1], nbd[2], nbd[3] },
            .layer = 2 });
        layout_fitted(cur.notice, vw - PAD, face, &notice_lay);
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &notice_lay,
            .x = 0.5f * PAD,
            .y = floorf(ny + 0.5f * (bh - lh)),
            .tint = { ntx[0], ntx[1], ntx[2], ntx[3] },
            .layer = 3,
            .face = face,
        });
    }

    float mask_x = save_btn.x - 10.0f;
    if (mask_x < 0.0f)
        mask_x = 0.0f;
    rp_push_sprite_screen(&(ame_rp_sprite){
        .tex = rp_white_texture(),
        .x = mask_x, .y = status_y + 1.0f,
        .w = vw - mask_x, .h = bh - 1.0f,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.16f, 0.17f, 0.22f, 1.0f },
        .layer = 1 });

    pad_btn_rect btns[2] = { save_btn, exit_btn };
    for (int bi = 0; bi < 2; bi++) {
        bool is_exit = (bi == 1);
        float fill[4] = { 0.22f, 0.24f, 0.31f, 1.0f };
        float txt_col[4] = { 0.88f, 0.90f, 0.94f, 1.0f };
        if (is_exit && cur.quit_armed) {
            fill[0] = 0.62f; fill[1] = 0.23f; fill[2] = 0.22f;
            txt_col[0] = 0.98f; txt_col[1] = 0.96f; txt_col[2] = 0.96f;
        }
        rp_push_sprite_screen(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = btns[bi].x, .y = btns[bi].y,
            .w = btns[bi].w, .h = btns[bi].h,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { fill[0], fill[1], fill[2], fill[3] },
            .layer = 2 });
        text_layout_plain(btns[bi].label, 0.0f, AME_TEXT_ALIGN_L, 1.0f, face, &btn_lay);
        ame_text_draw(&(ame_text_draw_arg){
            .layout = &btn_lay,
            .x = floorf(btns[bi].x + 0.5f * (btns[bi].w - btn_lay.w)),
            .y = status_ty,
            .tint = { txt_col[0], txt_col[1], txt_col[2], txt_col[3] },
            .layer = 3,
            .face = face,
        });
    }

    rp_end_frame();
    return 0;
}
