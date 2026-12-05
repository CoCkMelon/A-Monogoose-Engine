/* ame-next — text layout + draw (text.txt). Layout is pure CPU (no GL);
 * draw submits glyph quads into the shared render batch. One .c owns state. */
#include <ame/text.h>
#include <ame/render.h>
#include <ame/math.h>
#include "font_atlas.h"
#include "font_atlas_dsdf.h"
#include "font_atlas_hires.h"
#include "internal/utf8.h" /* the engine's one strict UTF-8 rule set */

/* The hard ceiling on a reserved layout. A layout is ONE contiguous block that
 * layout, alignment and draw all walk in order, so the limit is memory, not
 * semantics: 65536 elements is 1.25 MB, past which an app is asking the text
 * engine to hold a book. Refused loudly rather than attempting the allocation,
 * the same way rp_init refuses an absurd sort-workspace bucket count. */
#define RP_TEXT_EL_CAP 65536

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_atlas_tex = -1;
static int g_dsdf_tex = -1;   /* -1: DSDF face unavailable */
static int g_hires_tex = -1;  /* -1: smooth (hires) face unavailable */
/* THE FACE IS AN ARGUMENT, NOT A MODE (state-audit.txt #2). A draw used to
 * depend on the last text_set_font call anywhere in the process - including
 * one made mid-frame by another subsystem - so the same call site produced
 * different pixels depending on history. Every entry point below resolves
 * the face it is GIVEN once, and the resolved value (never a global) is
 * threaded down to layout metrics and quads, so the two can never disagree.
 * A face whose atlas was not uploaded resolves to PIXEL: still never a
 * missing-glyph surprise, now decided per call instead of latched. */
static int face_resolve(int face) {
    if (face == AME_FONT_SMOOTH && g_hires_tex >= 0)
        return AME_FONT_SMOOTH;
    if (face == AME_FONT_DSDF && g_dsdf_tex >= 0)
        return AME_FONT_DSDF;
    return AME_FONT_PIXEL;
}

/* hires cells are baked 2x (64px) over 32px layout metrics: quads span
 * layout px while UVs span the full-res cell (text.txt smooth face) */
#define HIRES_CELL_K (AME_HIRES_LAYOUT_PX / (float)AME_HIRES_PX)

/* face-aware vertical metrics (all faces share 32px layout units) */
static float cur_line_h(int face) {
    if (face == AME_FONT_DSDF)
        return AME_DSDF_LINE_H;
    if (face == AME_FONT_SMOOTH)
        return AME_HIRES_LINE_H;
    return (float)AME_FONT_LINE_H;
}
static float cur_ascent(int face) {
    if (face == AME_FONT_DSDF)
        return AME_DSDF_ASCENT;
    if (face == AME_FONT_SMOOTH)
        return AME_HIRES_ASCENT;
    return (float)AME_FONT_ASCENT;
}
/* metrics come straight from the BAKED constants so layout works with no
 * GL/init (text.txt: layout is pure CPU, headless-testable) */
#define g_scale_font_px ((float)AME_FONT_PX)
#define g_line_h        ((float)AME_FONT_LINE_H)
#define g_ascent        ((float)AME_FONT_ASCENT)

/* fallback box metrics when a codepoint is missing (visible, not a crash) */
static void fallback_box(float *w, float *h) {
    *w = g_scale_font_px * 0.62f;
    *h = g_scale_font_px * 0.62f;
}

/* ASCII fast path: game/UI text is overwhelmingly ASCII, so cache the
 * binary-search answers for U+0000..U+007F in flat LUTs (both faces).
 * LUTs are built once on first use; the baked tables are process-lifetime
 * constants so entries never go stale. Thread safety: an atomic_flag
 * spinlock guards the one-time build (TSan-clean); a thread that finds
 * the lock held simply falls back to binary search for that lookup
 * rather than blocking the text hot path. */
static int g_ascii_lut[128];
static int g_ascii_lut_dsdf[128];
static int g_ascii_lut_hires[128];
static atomic_flag g_lut_lock = ATOMIC_FLAG_INIT;
static _Atomic bool g_lut_ready = false;

static int glyph_find_slow(uint32_t cp) {
    /* binary search over sorted baked table */
    int lo = 0, hi = ame_font_glyph_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if ((uint32_t)ame_font_glyphs[mid].cp == cp)
            return mid;
        if ((uint32_t)ame_font_glyphs[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static int dsdf_glyph_find_slow(uint32_t cp) {
    int lo = 0, hi = ame_dsdf_glyph_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (ame_dsdf_glyphs[mid].cp == cp)
            return mid;
        if (ame_dsdf_glyphs[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static int hires_glyph_find_slow(uint32_t cp) {
    int lo = 0, hi = ame_hires_glyph_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (ame_hires_glyphs[mid].cp == cp)
            return mid;
        if (ame_hires_glyphs[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static void glyph_lut_ensure(void) {
    if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
        return;
    if (atomic_flag_test_and_set_explicit(&g_lut_lock, memory_order_acquire))
        return; /* someone else is building; caller falls back to slow */
    if (!atomic_load_explicit(&g_lut_ready, memory_order_relaxed)) {
        for (uint32_t cp = 0; cp < 128; cp++) {
            g_ascii_lut[cp] = glyph_find_slow(cp);
            g_ascii_lut_dsdf[cp] = dsdf_glyph_find_slow(cp);
            g_ascii_lut_hires[cp] = hires_glyph_find_slow(cp);
        }
        atomic_store_explicit(&g_lut_ready, true, memory_order_release);
    }
    atomic_flag_clear_explicit(&g_lut_lock, memory_order_release);
}

static int glyph_find(uint32_t cp) {
    if (cp < 128) {
        if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
            return g_ascii_lut[cp];
        glyph_lut_ensure();
        if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
            return g_ascii_lut[cp];
    }
    return glyph_find_slow(cp);
}

static int dsdf_glyph_find(uint32_t cp) {
    if (cp < 128) {
        if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
            return g_ascii_lut_dsdf[cp];
        glyph_lut_ensure();
        if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
            return g_ascii_lut_dsdf[cp];
    }
    return dsdf_glyph_find_slow(cp);
}

static int hires_glyph_find(uint32_t cp) {
    if (cp < 128) {
        if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
            return g_ascii_lut_hires[cp];
        glyph_lut_ensure();
        if (atomic_load_explicit(&g_lut_ready, memory_order_acquire))
            return g_ascii_lut_hires[cp];
    }
    return hires_glyph_find_slow(cp);
}

int text_init_dsdf(void) {
    if (g_dsdf_tex >= 0)
        return g_dsdf_tex;
    /* atlas bytes are already RGBA-encoded DSDF samples */
    g_dsdf_tex = rp_load_texture_linear(ame_dsdf_atlas, AME_DSDF_ATLAS_W,
                                 AME_DSDF_ATLAS_H, 4, false /*linear*/);
    if (g_dsdf_tex < 0) {
        if (ame_last_error_code() == AME_ERR_OK)
            ame_set_error(AME_ERR_TEXT_ATLAS, "DSDF atlas upload failed");
        return -1;
    }
    ame_rp_dsdf_atlas a = { AME_DSDF_RANGE, AME_DSDF_ATLAS_W,
                            AME_DSDF_ATLAS_H };
    rp_set_dsdf_atlas(&a);
    return g_dsdf_tex;
}

int text_init_hires(void) {
    if (g_hires_tex >= 0)
        return g_hires_tex;
    /* A8 coverage (comps=1: CPU-expanded to white+alpha RGBA at load)
     * with linear sampling: the smooth face renders through the plain
     * branchless textured pipeline, no shader reconstruction */
    g_hires_tex = rp_load_texture(ame_hires_atlas_a8, AME_HIRES_ATLAS_WIDTH,
                                  AME_HIRES_ATLAS_HEIGHT, 1,
                                  false /*linear*/);
    if (g_hires_tex < 0 && ame_last_error_code() == AME_ERR_OK)
        ame_set_error(AME_ERR_TEXT_ATLAS, "smooth atlas upload failed");
    return g_hires_tex;
}

/* which face a request draws with right now: the requested face when its
 * atlas is registered, PIXEL otherwise. Public so callers (and tests) can
 * predict the outcome of a call without asking a mode variable. */
int text_face_resolve(int face) { return face_resolve(face); }



/* test-only: mark a face AVAILABLE without a GL upload, so pure-CPU
 * layout tests can exercise its metrics (draw is NOT valid in that
 * state - the texture id is a stub). */
int text_test_force_dsdf(void) {
    if (g_dsdf_tex < 0)
        g_dsdf_tex = 0;
    return g_dsdf_tex;
}

int text_test_force_hires(void) {
    if (g_hires_tex < 0)
        g_hires_tex = 0;
    return g_hires_tex;
}

static float g_cap_px;

/* tallest ink cell over digits + upper case for a face: the range card
 * faces and scoreboards actually print. PIXEL reuses the value computed at
 * init; the other faces read their own baked tables (cheap: 36 lookups). */
static float cap_h_for(int face) {
    if (face == AME_FONT_SMOOTH) {
        float cap = 0.0f;
        for (uint32_t c = '0'; c <= '9'; c++)
            { int g = hires_glyph_find(c);
              if (g >= 0 && (float)ame_hires_glyphs[g].ah > cap)
                  cap = (float)ame_hires_glyphs[g].ah; }
        for (uint32_t c = 'A'; c <= 'Z'; c++)
            { int g = hires_glyph_find(c);
              if (g >= 0 && (float)ame_hires_glyphs[g].ah > cap)
                  cap = (float)ame_hires_glyphs[g].ah; }
        return cap > 0.0f ? cap : 1.0f;
    }
    if (face == AME_FONT_DSDF) {
        float cap = 0.0f;
        for (uint32_t c = '0'; c <= '9'; c++)
            { int g = dsdf_glyph_find(c);
              if (g >= 0 && (float)ame_dsdf_glyphs[g].ah > cap)
                  cap = (float)ame_dsdf_glyphs[g].ah; }
        for (uint32_t c = 'A'; c <= 'Z'; c++)
            { int g = dsdf_glyph_find(c);
              if (g >= 0 && (float)ame_dsdf_glyphs[g].ah > cap)
                  cap = (float)ame_dsdf_glyphs[g].ah; }
        return cap > 0.0f ? cap : 1.0f;
    }
    return g_cap_px > 0.0f ? g_cap_px : 1.0f;
}

float text_cap_h(int face) { return cap_h_for(face_resolve(face)); }

float text_ascent_h(int face) { return cur_ascent(face_resolve(face)); }

/* cap height: tallest ink cell over digits + upper case (the range card
 * faces and scoreboards actually print). Computed once per init. */
static void text_compute_cap(void)
{
    float cap = 0.0f;
    for (uint32_t c = '0'; c <= '9'; c++) {
        int g = glyph_find(c);
        if (g >= 0 && (float)ame_font_glyphs[g].ah > cap)
            cap = (float)ame_font_glyphs[g].ah;
    }
    for (uint32_t c = 'A'; c <= 'Z'; c++) {
        int g = glyph_find(c);
        if (g >= 0 && (float)ame_font_glyphs[g].ah > cap)
            cap = (float)ame_font_glyphs[g].ah;
    }
    g_cap_px = cap > 0.0f ? cap : 1.0f;
}

int text_init(bool nearest_sampling) {
    /* renderer-restart re-entry: ALL faces went stale with the GL
     * context; re-registering the pixel atlas is the reset point (the
     * smooth/DSDF faces need an explicit text_init_* again) */
    g_dsdf_tex = -1;
    g_hires_tex = -1;

    /* expand A8 to RGBA (white, alpha = coverage) once, upload, free */
    size_t n = (size_t)AME_FONT_ATLAS_WIDTH * (size_t)AME_FONT_ATLAS_HEIGHT;
    uint8_t *rgba = malloc(n * 4);
    if (!rgba) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY, "text atlas expansion failed");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        rgba[i * 4] = 255;
        rgba[i * 4 + 1] = 255;
        rgba[i * 4 + 2] = 255;
        rgba[i * 4 + 3] = ame_font_atlas_a8[i];
    }
    g_atlas_tex = rp_load_texture_linear(rgba, AME_FONT_ATLAS_WIDTH, AME_FONT_ATLAS_HEIGHT,
                                  4, nearest_sampling);
    free(rgba);
    if (g_atlas_tex < 0 && ame_last_error_code() == AME_ERR_OK)
        ame_set_error(AME_ERR_TEXT_ATLAS, "pixel atlas upload failed");
    text_compute_cap();
    return g_atlas_tex;
}

int text_font_px(void)    { return AME_FONT_PX; }
float text_line_h(int face) { return cur_line_h(face_resolve(face)); }

/* Snap a coordinate to the pixel grid: floor(x + 0.5). THE text-grid
 * contract (mirrored in lean/Ame/Text.lean): layout stores el
 * positions ALREADY snapped, draw snaps its origin once, and every
 * consumer (caret, selection, hit-testing) must use el[]/w as-is -
 * one snapped pen array, no independent rounding anywhere. This is
 * what keeps the caret exactly on the ink grid and glyphs crisp. */
/* snap on DOUBLE: the layout pen accumulates in double so float error
 * can never flip a floor(x+0.5) boundary (the Lean model's exact Rat) */
static float pen_snap(double x) { return (float)floor(x + 0.5); }

/* --- utf-8 decode ---------------------------------------------------------
 *
 * STRICT, and strict in ONE place: the rule set lives in
 * src/internal/utf8.h, shared with the IME composed-text validator
 * (app_ime.c) and the persistence validator (internal/persist.h).
 *
 * This used to be permissive: it accepted overlong encodings (C0/C1
 * lead bytes, so "C1 81" decoded to a REAL 'A'), UTF-16 surrogate
 * halves (ED A0 80 -> U+D800) and codepoints above U+10FFFF (F5..F7
 * lead bytes, F4 90 80 80 -> U+110000). The engine already shipped a
 * strict decoder for IME input, so the same bytes meant different
 * codepoints depending on which door they came through.
 *
 * An ill-formed sequence now decodes to U+FFFD. U+FFFD has NO glyph in
 * any baked face (generated/font_atlas*.h), so it renders as the
 * documented fallback box - docs/text.txt: "A missing glyph renders as
 * a visible fallback box, never a crash" - instead of silently drawing
 * some OTHER character.
 */
static uint32_t utf8_next(const char **s) {
    size_t len = 0;
    uint32_t cp = ame_utf8_decode_cstr(*s, &len);
    *s += len; /* on failure len is the maximal subpart: always >= 1 */
    return cp ? cp : 0xFFFDu;
}

/* --- tag parser: {c=RRGGBB} {c} {p=0.5} ------------------------------------ */
static int parse_hex_nibble(char c, bool *ok) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    *ok = false;
    return 0;
}

/* returns: 0 no tag, 1 color tag (out_color), 2 pause (out_sec), 3 close tag */
static int parse_tag(const char *s, uint32_t *out_color, float *out_sec,
                     int *out_len) {
    if (s[0] != '{')
        return 0;
    if (s[1] == '/' && (s[2] == 'c' || s[2] == 'C') && s[3] == '}') {
        *out_len = 4;
        return 3; /* close tag: restore default colour */
    }
    if (s[1] == 'c' || s[1] == 'C') {
        if (s[2] == '}') { *out_len = 3; return 3; }
        if (s[2] == '=' && s[3] != 0) {
            bool ok = true;
            uint32_t col = 0;
            for (int i = 0; i < 6; i++) {
                if (s[3 + i] == '\0') {
                    ok = false;
                    break;
                }
                col = (col << 4) | (uint32_t)parse_hex_nibble(s[3 + i], &ok);
            }
            if (ok && s[9] == '}') {
                *out_color = col;
                *out_len = 10;
                return 1;
            }
        }
        return 0;
    }
    if ((s[1] == 'p' || s[1] == 'P') && s[2] == '=' && s[3] != 0) {
        char *end;
        float v = strtof(s + 3, &end);
        if (end && end != s + 3 && *end == '}' && isfinite(v) && v >= 0.0f) {
            *out_sec = v;
            *out_len = (int)(end - s) + 1;
            return 2;
        }
    }
    return 0;
}

static float tab_advance(float scale, int face); /* 4 spaces of the face */

/* advance of one visible codepoint at scale - through the ACTIVE face
 * (glyph indexes the pixel table; the smooth face resolves by codepoint) */
static float glyph_advance(int glyph, float scale, int face) {
    if (glyph == AME_TXT_TAB)
        return tab_advance(scale, face);
    if (glyph < 0) {
        float w, h;
        fallback_box(&w, &h);
        return w * scale + 2.0f * scale;
    }
    if (face == AME_FONT_SMOOTH) {
        /* hires advances are baked pre-divided to 32px layout units */
        int d = hires_glyph_find(ame_font_glyphs[glyph].cp);
        if (d >= 0)
            return ame_hires_glyphs[d].advance * scale;
    }
    if (face == AME_FONT_DSDF) {
        int d = dsdf_glyph_find(ame_font_glyphs[glyph].cp);
        if (d >= 0)
            return ame_dsdf_glyphs[d].advance * scale;
    }
    return ame_font_glyphs[glyph].advance * scale;
}

/* TAB advance: 4 spaces of the ACTIVE face - a modelled constant, not
 * a fallback box (the caret/hit-test math owns it like any glyph) */
static float tab_advance(float scale, int face) {
    return 4.0f * glyph_advance(glyph_find(' '), scale, face);
}

/* ------------------------------------------------------------------ */
/* layout core. `tags` false = the no-markup entry (editor): braces are
 * literal glyphs. Invariants (mirrored in lean/Ame/Text.lean):
 *  - the pen accumulates in DOUBLE: float error can never flip a snap
 *    boundary (the Lean model's exact Rat);
 *  - el[].x/.y are snapped whole px - the one grid ink and carets share;
 *  - el[].src_byte is the byte offset of the element's codepoint: the
 *    exact byte<->element bridge (consumed tags/CR have no element);
 *  - w = snapped pen AFTER THE LAST STORED ELEMENT (no phantom EOL
 *    caret when the glyph cap truncates);
 *  - a leading space drops only right after a WRAP - indentation after
 *    an explicit '\n' is content;
 *  - '\r' is consumed silently (CRLF paste = one break);
 *  - '\t' = invisible AME_TXT_TAB element, 4-space advance. */
/* THE ONE PLACE THAT KNOWS WHERE ELEMENTS LIVE. 8 read sites + this cap
 * check; everything else in the file goes through el_of(). */
static ame_txt_el *el_of(ame_text_layout *l) {
    return text_el(l);
}
/* HOW MANY ELEMENTS FIT. One decision, taken from the TAG alone.
 *
 * This used to also compare `text_el_c(l) == l->el_heap`, which reads the
 * pointer on the inline path - and on that path `el_heap` is UNINITIALISED,
 * because the documented calling convention is a bare `ame_text_layout l;` on
 * the stack (text.h says so at the tag, and every caller in the tree does it).
 * Testing an indeterminate pointer value is UB even though the tag already
 * decides the answer, and it is the kind of UB that changes with
 * optimisation: valgrind measured 165 conditional jumps on uninitialised
 * values from this one expression.
 *
 * The tag is written ONLY by text_layout_reserve, so `tag == TAG` is exactly
 * "reserve succeeded and the heap is live" - it implies el_heap != NULL and
 * el_cap > 0, with no need to touch either. */
static int cap_of(const ame_text_layout *l) {
    return l->el_tag == AME_TXT_EL_TAG ? l->el_cap : AME_TXT_MAX_GLYPHS;
}

bool text_layout_reserve(ame_text_layout *layout, int capacity) {
    if (!layout) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "text_layout_reserve: NULL layout");
        return false;
    }
    if (capacity < 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "text_layout_reserve: capacity %d is negative",
                       capacity);
        return false;
    }
    if (capacity == 0) {          /* detach, back to the inline array */
        free(layout->el_tag == AME_TXT_EL_TAG ? layout->el_heap : NULL);
        layout->el_heap = NULL;
        layout->el_cap = 0;
        layout->el_tag = 0;
        return true;
    }
    if (capacity > RP_TEXT_EL_CAP) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "text_layout_reserve: %d elements exceeds the %d "
                       "limit (a layout is one contiguous block: %zu bytes "
                       "at %d)", capacity, RP_TEXT_EL_CAP,
                       (size_t)capacity * sizeof(ame_txt_el), capacity);
        return false;
    }
    /* realloc only a heap WE own: an uninitialised layout has garbage in
     * el_heap, and realloc(garbage) is the segfault this tag exists to avoid */
    ame_txt_el *p = realloc(layout->el_tag == AME_TXT_EL_TAG ? layout->el_heap
                                                             : NULL,
                            (size_t)capacity * sizeof *p);
    if (!p) {
        /* leave the layout EXACTLY as it was: a reserve that half-succeeded
         * would be a layout truncating at a cap nobody chose */
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "text_layout_reserve: no memory for %d elements",
                       capacity);
        return false;
    }
    layout->el_heap = p;
    layout->el_cap = capacity;
    layout->el_tag = AME_TXT_EL_TAG;
    return true;
}

void text_layout_free(ame_text_layout *layout) {
    if (!layout)
        return;
    if (layout->el_tag == AME_TXT_EL_TAG)
        free(layout->el_heap);
    layout->el_heap = NULL;
    layout->el_cap = 0;
    layout->el_tag = 0;
}

static int text_layout_core(const char *utf8, float box_w, int align,
                            float scale, int face, ame_text_layout *out,
                            bool tags) {
    face = face_resolve(face); /* ONE decision, used by metrics AND ink box */
    if (out) {
        /* NOT zeroing el_tag here: reserve() sets it, and layout() must
         * respect a layout that already owns a heap. Clearing it made
         * reserve(2000) fall back to the inline 512 - caught by
         * test_text's own cap test. The tag is the caller's to initialise
         * (`ame_text_layout l = { 0 };`); see text.h. */
        out->count = 0;
        out->npause = 0;
        out->w = 0;
        out->h = 0;
        out->scale = scale;
        out->truncated = 0;
    }
    if (!utf8 || !isfinite(scale) || !(scale > 0.0f)) {
        if (out)
            out->scale = 0.0f;
        return 0;
    }
    if (!isfinite(box_w) || box_w < 0.0f)
        box_w = 0.0f;

    uint32_t color = 0xFFFFFFu;
    int line_first[AME_TXT_MAX_LINES];
    int line_count = 0;
    int line_start_el = 0;
    double pen_x = 0, pen_y = 0;
    double max_line_w = 0;       /* max over lines of last-STORED pen end */
    double stored_line_end = -1; /* this line's pen after its last store */
    double stored_h = (double)cur_line_h(face) * scale;
    bool wrapped = false;        /* last break was a wrap (space dropping) */
    int total = 0;

    const unsigned char *base = (const unsigned char *)utf8;
    const char *s = utf8;
    line_first[line_count++] = 0;

    while (*s) {
        const unsigned char *el_start = (const unsigned char *)s;

        if (tags) { /* markup consumers only; the plain entry keeps '{' */
            uint32_t tag_col;
            float tag_sec;
            int tag_len;
            int tag = parse_tag(s, &tag_col, &tag_sec, &tag_len);
            if (tag) {
                s += tag_len;
                if (tag == 1) color = tag_col;
                if (tag == 3) color = 0xFFFFFFu;
                if (tag == 2 && out && out->npause < 32) {
                    out->pause[out->npause].at = (float)out->count;
                    out->pause[out->npause].seconds = tag_sec;
                    out->npause++;
                }
                continue;
            }
        }
        uint32_t cp = utf8_next(&s);

        if (cp == '\r')
            continue; /* CRLF pastes: the '\n' carries the break alone */

        if (cp == '\n') { /* explicit newline: finish line */
            if (line_start_el < (out ? out->count : total)) {
                if (stored_line_end > max_line_w)
                    max_line_w = stored_line_end;
                if (line_count < AME_TXT_MAX_LINES) {
                    line_first[line_count++] = out ? out->count : total;
                } else if (out) {
                    out->truncated |= 2; /* line bookkeeping capped */
                }
                line_start_el = out ? out->count : total;
            }
            pen_x = 0;
            stored_line_end = -1;
            wrapped = false; /* indentation after '\n' is content */
            if (!out || out->count < cap_of(out)) {
                pen_y += (double)cur_line_h(face) * scale;
                stored_h = pen_y + (double)cur_line_h(face) * scale;
            }
            continue;
        }

        int glyph = cp == '\t' ? AME_TXT_TAB : glyph_find(cp);
        float adv = glyph_advance(glyph, scale, face);

        /* greedy word wrap */
        if (box_w > 0 && pen_x + adv > box_w && cp != ' ') {
            if (pen_x > 0) {
                if (stored_line_end > max_line_w)
                    max_line_w = stored_line_end;
                if (line_count < AME_TXT_MAX_LINES) {
                    line_first[line_count++] = out ? out->count : total;
                } else if (out) {
                    out->truncated |= 2;
                }
                pen_x = 0;
                stored_line_end = -1;
                wrapped = true; /* only NOW may a leading space drop */
                if (!out || out->count < cap_of(out)) {
                    pen_y += (double)cur_line_h(face) * scale;
                    stored_h = pen_y + (double)cur_line_h(face) * scale;
                }
            }
        }
        if (cp == ' ' && pen_x == 0 && total > 0 && wrapped)
            continue; /* dropped ONLY right after a wrap */

        if (out && out->count < cap_of(out)) {
            ame_txt_el *e = &el_of(out)[out->count];
            e->x = pen_snap(pen_x); /* snapped pen: the one grid */
            e->y = pen_snap(pen_y);
            e->color = color;
            e->glyph = glyph;
            e->src_byte = (uint32_t)(el_start - base);
            out->count++;
            stored_line_end = pen_x + (double)adv;
            stored_h = pen_y + (double)cur_line_h(face) * scale;
        } else if (out) {
            out->truncated |= 1; /* glyph cap: further pens don't exist */
        }
        total++;
        pen_x += (double)adv;
    }
    if (stored_line_end > max_line_w)
        max_line_w = stored_line_end;

    if (!out)
        return total;

    /* alignment: shift each line's elements */
    for (int li = 0; li < line_count; li++) {
        int first = line_first[li];
        int last = (li + 1 < line_count) ? line_first[li + 1] : out->count;
        if (last <= first)
            continue;
        double line_w = 0;
        for (int i = first; i < last; i++) {
            int g = el_of(out)[i].glyph;
            float a = glyph_advance(g, scale, face);
            if ((double)el_of(out)[i].x + a > line_w)
                line_w = (double)el_of(out)[i].x + a;
        }
        double shift = 0;
        if (align == AME_TEXT_ALIGN_C)
            shift = (box_w > 0 ? (double)box_w : max_line_w) * 0.5 - line_w * 0.5;
        else if (align == AME_TEXT_ALIGN_R)
            shift = (box_w > 0 ? (double)box_w : max_line_w) - line_w;
        shift = pen_snap(shift); /* keep the grid under alignment */
        for (int i = first; i < last; i++)
            el_of(out)[i].x += (float)shift;
    }

    out->w = pen_snap(max_line_w); /* EOL caret sits here exactly */
    out->h = (float)stored_h;

    /* tight ink box: same per-face cell math the draw paths use, so a
     * caller fitting text to a surface centres/sizes by real ink. */
    float ix0 = 1e9f, iy0 = 1e9f, ix1 = -1e9f, iy1 = -1e9f;
    for (int i = 0; i < out->count; i++) {
        const ame_txt_el *e = &el_of(out)[i];
        if (e->glyph == AME_TXT_TAB || e->glyph < 0)
            continue;
        float x0, y0, w, h;
        if (face == AME_FONT_SMOOTH
            && hires_glyph_find(ame_font_glyphs[e->glyph].cp) >= 0) {
            const ame_hires_glyph *d =
                &ame_hires_glyphs[hires_glyph_find(ame_font_glyphs[e->glyph].cp)];
            x0 = e->x + (float)d->xoff * scale;
            y0 = e->y + (AME_HIRES_ASCENT + (float)d->yoff) * scale;
            w = (float)d->aw * HIRES_CELL_K * scale;
            h = (float)d->ah * HIRES_CELL_K * scale;
        } else if (face == AME_FONT_DSDF
                   && dsdf_glyph_find(ame_font_glyphs[e->glyph].cp) >= 0) {
            const ame_dsdf_glyph *d =
                &ame_dsdf_glyphs[dsdf_glyph_find(ame_font_glyphs[e->glyph].cp)];
            x0 = e->x + (float)d->xoff * scale;
            y0 = e->y + (AME_DSDF_ASCENT + (float)d->yoff) * scale;
            w = (float)d->aw * scale;
            h = (float)d->ah * scale;
        } else {
            const ame_font_glyph *g = &ame_font_glyphs[e->glyph];
            x0 = e->x + (float)g->xoff * scale;
            y0 = e->y + (cur_ascent(face) + (float)g->yoff) * scale;
            w = (float)g->aw * scale;
            h = (float)g->ah * scale;
        }
        if (w <= 0.0f || h <= 0.0f)
            continue; /* spaces: pen only, no ink */
        if (x0 < ix0) ix0 = x0;
        if (y0 < iy0) iy0 = y0;
        if (x0 + w > ix1) ix1 = x0 + w;
        if (y0 + h > iy1) iy1 = y0 + h;
    }
    out->ink_x0 = ix0;
    out->ink_y0 = iy0;
    out->ink_x1 = ix1;
    out->ink_y1 = iy1;
    /* THE CODEPOINT COUNT, not out->count. They differ exactly when the string
     * did not fit AME_TXT_MAX_GLYPHS, and that difference is the only way an
     * app can detect truncation without counting the string itself. The
     * comment above text_layout has said this for a long time and the code
     * returned out->count: a documented contract that was simply false, found
     * by the test that compares the two numbers. */
    return total;
}

int text_layout(const char *utf8, float box_w, int align, float scale,
                int face, ame_text_layout *out) {
    return text_layout_core(utf8, box_w, align, scale, face, out, true);
}

int text_layout_plain(const char *utf8, float box_w, int align, float scale,
                      int face, ame_text_layout *out) {
    return text_layout_core(utf8, box_w, align, scale, face, out, false);
}

void text_measure(const char *utf8, float box_w, int align, float scale,
                  int face, float *w, float *h) {
    /* A layout is 10 KB (AME_TXT_MAX_GLYPHS elements) and this function lays
     * the whole string out just to read two floats. Measured: no caller in the
     * tree uses it, so it was NOT a hot stack frame - but 10 KB per call is a
     * landmine for the first caller that does, so it says so. */
    /* calloc, not malloc: text_layout reads el_tag to decide inline-vs-heap,
     * and malloc's bytes are indeterminate. Same UB as the stack case, just
     * from the heap - valgrind flagged it from here. */
    ame_text_layout *tmp = calloc(1, sizeof *tmp);
    if (!tmp) {
        ame_set_error(AME_ERR_OUT_OF_MEMORY,
                      "text_measure: no memory for a layout");
        if (w) *w = 0;
        if (h) *h = 0;
        return;
    }
    (void)text_layout(utf8, box_w, align, scale, face, tmp);
    if (w) *w = tmp->w;
    if (h) *h = tmp->h;
    free(tmp);
}

/* --- draw ------------------------------------------------------------------ */

static void col4(uint32_t c, const float tint[4], float out[4]) {
    out[0] = ((c >> 16) & 0xFF) / 255.0f * tint[0];
    out[1] = ((c >> 8) & 0xFF) / 255.0f * tint[1];
    out[2] = (c & 0xFF) / 255.0f * tint[2];
    out[3] = tint[3];
}

/* Glyph layout is px_y_down by construction (atlas rows and the baseline
 * walk both grow downward), while the renderer's sprite anchor is
 * world_y_up lower-left. This wrapper is the ONE place the two meet: a cell
 * given as (x, y_top, w, h) becomes (x, y_top - h, w, h). Every face - pixel,
 * hires, fallback - goes through it, so a new face cannot forget the flip. */
/* g_rot: the current text block's rotation, set once per ame_text_draw call
 * and read here. A file-scope value rather than a parameter because draw_glyph
 * has three glyph paths (pixel, hires, dsdf) and threading an angle through
 * all three invites exactly the "five of six got it" defect the render guards
 * were added for. Reset by every ame_text_draw entry, so a rotated block can
 * never leak its angle into the next one. */
static float g_rot;

static void push_sprite(int tex, float x, float y, float w, float h,
                        float u0, float v0, float u1, float v1,
                        const float col[4], float layer) {
    ame_rp_sprite sp;
    sp.tex = tex;
    sp.x = x; sp.y = y - h; sp.w = w; sp.h = h;
    sp.u0 = u0; sp.v0 = v0; sp.u1 = u1; sp.v1 = v1;
    sp.tint[0] = col[0]; sp.tint[1] = col[1];
    sp.tint[2] = col[2]; sp.tint[3] = col[3];
    sp.layer = layer;
    sp.z = 0.0f;          /* layer-driven, as before */
    sp.rot = g_rot;       /* 0 for every unrotated call: same bytes as before */
    rp_push_sprite(&sp);
}

static void draw_glyph(const ame_txt_el *e, float x, float y, float scale,
                       const float tint[4], float layer, int face) {
    if (e->glyph == AME_TXT_TAB)
        return; /* invisible: owns a pen cell, draws nothing */
    float col[4];
    col4(e->color, tint, col);
    if (e->glyph < 0) { /* fallback box */
        float w, h;
        fallback_box(&w, &h);
        w *= scale;
        h *= scale;
        push_sprite(g_atlas_tex >= 0 ? g_atlas_tex : rp_white_texture(),
                    x + e->x, y - e->y - cur_ascent(face) * scale + h, w, h,
                    0.5f, 0.5f, 0.504f, 0.504f, col, layer);
        return;
    }
    const ame_font_glyph *g = &ame_font_glyphs[e->glyph];

    if (face == AME_FONT_SMOOTH) {
        int hi = hires_glyph_find(g->cp);
        if (hi >= 0) {
            const ame_hires_glyph *d = &ame_hires_glyphs[hi];
            /* hires: the QUAD spans layout px (metrics carry the bake
             * divisor) while the UVs span the full-res 2x cell; plain
             * textured pipeline (bilinear), no marker, no DSDF math */
            float u0 = (float)d->ax / (float)AME_HIRES_ATLAS_WIDTH;
            float v0 = (float)d->ay / (float)AME_HIRES_ATLAS_HEIGHT;
            float u1 = (float)(d->ax + d->aw) / (float)AME_HIRES_ATLAS_WIDTH;
            float v1 = (float)(d->ay + d->ah) / (float)AME_HIRES_ATLAS_HEIGHT;
            push_sprite(g_hires_tex,
                        x + e->x + d->xoff * scale,
                        y - e->y - AME_HIRES_ASCENT * scale - d->yoff * scale,
                        (float)d->aw * HIRES_CELL_K * scale,
                        (float)d->ah * HIRES_CELL_K * scale,
                        u0, v0, u1, v1, col, layer);
            return;
        }
        /* missing in the smooth table: fall through to the pixel glyph */
    }

    if (face == AME_FONT_DSDF) {
        int di = dsdf_glyph_find(g->cp);
        if (di >= 0) {
            const ame_dsdf_glyph *d = &ame_dsdf_glyphs[di];
            /* cell INCLUDES the DSDF margin; xoff/yoff already carry it.
             * Marked quad: only a DSDF pass reconstructs it (pushes
             * target the current pass - the app begins it). */
            ame_rp_quad q;
            q.tex = g_dsdf_tex;
            q.u0 = (float)d->ax / (float)AME_DSDF_ATLAS_W;
            q.v0 = (float)d->ay / (float)AME_DSDF_ATLAS_H;
            q.u1 = (float)(d->ax + d->aw) / (float)AME_DSDF_ATLAS_W;
            q.v1 = (float)(d->ay + d->ah) / (float)AME_DSDF_ATLAS_H;
            float px = x + e->x + d->xoff * scale;
            float py = y - e->y - AME_DSDF_ASCENT * scale - d->yoff * scale;
            float qz = 0.001f * layer; /* match rp_push_sprite z */
            float qw = (float)d->aw * scale, qh = (float)d->ah * scale;
            /* py is the cell's TOP edge; in world_y_up the cell extends to
             * py - qh. Corners stay ordered so p0/p1 carry the image's top
             * row (uv ladder in push_quad_common) - upright either way. */
            q.p0[0] = px;      q.p0[1] = py;      q.p0[2] = qz;
            q.p1[0] = px + qw; q.p1[1] = py;      q.p1[2] = qz;
            q.p2[0] = px + qw; q.p2[1] = py - qh; q.p2[2] = qz;
            q.p3[0] = px;      q.p3[1] = py - qh; q.p3[2] = qz;
            q.tint[0] = col[0]; q.tint[1] = col[1];
            q.tint[2] = col[2]; q.tint[3] = col[3];
            q.layer = layer;
            rp_push_text_quad(&q);
            return;
        }
        /* missing in the DSDF table: fall through to the pixel glyph */
    }

    float u0 = (float)g->ax / (float)AME_FONT_ATLAS_WIDTH;
    float v0 = (float)g->ay / (float)AME_FONT_ATLAS_HEIGHT;
    float u1 = (float)(g->ax + g->aw) / (float)AME_FONT_ATLAS_WIDTH;
    float v1 = (float)(g->ay + g->ah) / (float)AME_FONT_ATLAS_HEIGHT;
    push_sprite(g_atlas_tex,
                x + e->x + g->xoff * scale,
                y - e->y - cur_ascent(face) * scale - g->yoff * scale,
                (float)g->aw * scale, (float)g->ah * scale,
                u0, v0, u1, v1, col, layer);
}

void ame_text_draw(const ame_text_draw_arg *a) {
    if (!a || !a->layout)
        return;                      /* nothing to draw: no layout */
    const ame_text_layout *l = a->layout;
    /* tint is REQUIRED, but a zeroed descriptor still reaches here: treat a
     * fully-zero tint as the identity rather than as "invisible". A caller
     * that genuinely wants no text can skip the call; one that forgot the
     * field gets readable text instead of a silent blank frame. */
    float tint[4];
    if (a->tint[0] == 0.0f && a->tint[1] == 0.0f && a->tint[2] == 0.0f
        && a->tint[3] == 0.0f) {
        tint[0] = tint[1] = tint[2] = tint[3] = 1.0f;
    } else {
        for (int t = 0; t < 4; t++) tint[t] = a->tint[t];
    }
    int face = face_resolve(a->face); /* one decision for metrics and texture */
    /* Rotation is per BLOCK: one angle for the whole call, about each glyph's
     * own centre, so a rotated line keeps its spacing instead of fanning out.
     * Rotating about the block origin would also need the layout box, which
     * the screen path does not compute (the pen advances per glyph). Set here
     * and cleared at the end of the call - see the comment on g_rot. */
    g_rot = a->angle;

    if (!a->pose) {
        /* SCREEN path: x,y are px_y_down WINDOW px. Translate to world_y_up by
         * the view's TOP-LEFT corner and step DOWN in y for each layout row,
         * which is why oy subtracts. The ortho camera centres on pos, so world
         * 0,0 is the screen CENTRE otherwise. */
        float ox, oy;
        rp_screen_origin_y_up(&ox, &oy);
        /* one snap for the whole call: glyph quads AND any caret/selection the
         * caller derives from the same el[]/origin stay on one grid */
        ox = pen_snap(ox + a->x);
        oy = pen_snap(oy - a->y);
        float sc = l->scale > 0.0f ? l->scale : 1.0f;
        for (int i = 0; i < l->count; i++)
            draw_glyph(&text_el_c(l)[i], ox, oy, sc, tint, a->layer, face);
        g_rot = 0.0f;
        return;
    }

    /* WORLD path: transform each glyph quad by the pose. */
    const float *pose = a->pose;
    ame_m4 m;
    memcpy(m.m, pose, sizeof m.m);
    /* layout scale: el[] pens are already scaled at layout time, but the
     * glyph cells below are raw atlas metrics - scale them here exactly
     * like draw_glyph does, or scale!=1 world text renders at face size
     * (screen path was correct; world path silently dropped it). */
    const float sc = l->scale > 0.0f ? l->scale : 1.0f;
    for (int i = 0; i < l->count; i++) {
        const ame_txt_el *e = &text_el_c(l)[i];
        if (e->glyph == AME_TXT_TAB)
            continue; /* invisible: owns a pen cell, draws nothing */
        float col[4];
        col4(e->color, tint, col);
        float x0, y0, w, h, u0, v0, u1, v1;
        int tex = g_atlas_tex >= 0 ? g_atlas_tex : rp_white_texture();
        bool marked = false; /* DSDF face: marked quad for a DSDF pass */
        if (e->glyph < 0) {
            fallback_box(&w, &h);
            w *= sc;
            h *= sc;
            u0 = v0 = 0.5f;
            u1 = v1 = 0.504f;
            x0 = e->x;
            y0 = e->y + cur_ascent(face) * sc - h;
        } else if (face == AME_FONT_SMOOTH
                   && hires_glyph_find(ame_font_glyphs[e->glyph].cp) >= 0) {
            /* smooth face in WORLD space: pose-transformed hires cell
             * (quad spans layout px, UVs the full-res 2x cell) */
            const ame_hires_glyph *d =
                &ame_hires_glyphs[hires_glyph_find(ame_font_glyphs[e->glyph].cp)];
            w = (float)d->aw * HIRES_CELL_K * sc;
            h = (float)d->ah * HIRES_CELL_K * sc;
            u0 = (float)d->ax / (float)AME_HIRES_ATLAS_WIDTH;
            v0 = (float)d->ay / (float)AME_HIRES_ATLAS_HEIGHT;
            u1 = (float)(d->ax + d->aw) / (float)AME_HIRES_ATLAS_WIDTH;
            v1 = (float)(d->ay + d->ah) / (float)AME_HIRES_ATLAS_HEIGHT;
            x0 = e->x + (float)d->xoff * sc;
            y0 = e->y + (AME_HIRES_ASCENT + (float)d->yoff) * sc;
            tex = g_hires_tex;
        } else if (face == AME_FONT_DSDF
                   && dsdf_glyph_find(ame_font_glyphs[e->glyph].cp) >= 0) {
            /* DSDF face in WORLD space: pose-transformed DSDF cell
             * (margins included; bearings already carry them) */
            const ame_dsdf_glyph *d =
                &ame_dsdf_glyphs[dsdf_glyph_find(ame_font_glyphs[e->glyph].cp)];
            w = (float)d->aw * sc;
            h = (float)d->ah * sc;
            u0 = (float)d->ax / (float)AME_DSDF_ATLAS_W;
            v0 = (float)d->ay / (float)AME_DSDF_ATLAS_H;
            u1 = (float)(d->ax + d->aw) / (float)AME_DSDF_ATLAS_W;
            v1 = (float)(d->ay + d->ah) / (float)AME_DSDF_ATLAS_H;
            x0 = e->x + (float)d->xoff * sc;
            y0 = e->y + (AME_DSDF_ASCENT + (float)d->yoff) * sc;
            tex = g_dsdf_tex;
            marked = true;
        } else {
            const ame_font_glyph *g = &ame_font_glyphs[e->glyph];
            w = (float)g->aw * sc;
            h = (float)g->ah * sc;
            u0 = (float)g->ax / (float)AME_FONT_ATLAS_WIDTH;
            v0 = (float)g->ay / (float)AME_FONT_ATLAS_HEIGHT;
            u1 = (float)(g->ax + g->aw) / (float)AME_FONT_ATLAS_WIDTH;
            v1 = (float)(g->ay + g->ah) / (float)AME_FONT_ATLAS_HEIGHT;
            x0 = e->x + (float)g->xoff * sc;
            y0 = e->y + (cur_ascent(face) + (float)g->yoff) * sc;
        }
        /* glyph quad corners in layout space -> world pose. The layout is
         * y-DOWN from the pose origin while pose space is world_y_up, so the
         * local y is negated before the transform: the cell hangs BELOW the
         * pose origin and p0/p1 keep the image's top row (v0), which is what
         * makes pose text upright in 2D and on 3D billboards alike. */
        ame_v3 c0 = ame_m4_xform_point(m, ame_v3_(x0, -y0, 0));
        ame_v3 c1 = ame_m4_xform_point(m, ame_v3_(x0 + w, -y0, 0));
        ame_v3 c2 = ame_m4_xform_point(m, ame_v3_(x0 + w, -(y0 + h), 0));
        ame_v3 c3 = ame_m4_xform_point(m, ame_v3_(x0, -(y0 + h), 0));
        ame_rp_quad q;
        q.tex = tex;
        q.p0[0] = c0.x; q.p0[1] = c0.y; q.p0[2] = c0.z;
        q.p1[0] = c1.x; q.p1[1] = c1.y; q.p1[2] = c1.z;
        q.p2[0] = c2.x; q.p2[1] = c2.y; q.p2[2] = c2.z;
        q.p3[0] = c3.x; q.p3[1] = c3.y; q.p3[2] = c3.z;
        q.u0 = u0; q.v0 = v0; q.u1 = u1; q.v1 = v1;
        q.tint[0] = col[0]; q.tint[1] = col[1];
        q.tint[2] = col[2]; q.tint[3] = col[3];
        q.layer = a->layer;
        if (marked)
            rp_push_text_quad(&q);
        else
            rp_push_quad(&q);
    }
    g_rot = 0.0f;
}
