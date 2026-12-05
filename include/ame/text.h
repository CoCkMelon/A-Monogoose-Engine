/* ame-next — text: glyph-atlas layout + draw (text.txt).
 *
 * ONE layout engine feeds 2D and 3D: layout is pure CPU (utf-8 -> runs ->
 * wrap/align -> positioned glyphs), then glyphs are submitted as quads to
 * the shared batch — screen-space, world planar, or world billboard.
 *
 * Inline tags (case-insensitive): {c=RRGGBB} color ... {c} restore,
 * {p=seconds} typewriter pause marker (surfaced in the layout).
 * Missing glyphs render as a visible fallback box, never a crash.
 */
#ifndef AME_TEXT_H
#define AME_TEXT_H

#include <ame/ame.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AME_TEXT_ALIGN_L 0
#define AME_TEXT_ALIGN_C 1
#define AME_TEXT_ALIGN_R 2

/* AME_TXT_MAX_GLYPHS IS THE DEFAULT CAPACITY, NOT A LIMIT (the caps ruling).
 *
 * 512 elements x 20 bytes = 10 KB, inline in ame_text_layout - which callers
 * allocate on the stack and in arrays (the text editor keeps 512 of them, so
 * the default costs it 5.25 MB of static storage). That is why the capacity
 * cannot just become "a number you pass to an init call" the way the render
 * caps did (#28): the storage lives INSIDE a caller-allocated struct, and a
 * struct whose stride is chosen at runtime is a struct whose stride differs
 * between translation units - the layout hazard that kept the render
 * descriptor "one frame, one target" far longer than it should have.
 *
 * So the shape is: an inline default, plus optional app-owned storage.
 *
 *   layout.el[]        the inline 512, used when no heap is attached. Every
 *                      existing app keeps working unchanged and pays nothing.
 *   text_layout_reserve(&layout, n)
 *                      attaches room for n elements (heap). From then on the
 *                      layout can hold n, and text_layout_reserve(&l, 0)
 *                      detaches and goes back to the inline array.
 *   text_layout_free(&layout)
 *                      release the heap (does NOT free the layout itself,
 *                      which the caller owns).
 *
 * IF YOU USE reserve(), READ ELEMENTS THROUGH text_el(l, i) - never l->el[i],
 * which is the inline array and is not where the elements are any more. The
 * accessor is a no-op branch for every app that does not use reserve(), which
 * is why the default path stays byte-identical.
 *
 * Truncation is always detectable: text_layout returns the CODEPOINT count of
 * the whole string (whether or not it fit), out->count is how many were
 * stored, and out->truncated bit 1 is set when they differ.
 *
 * 512 inline is a paragraph: at 32px, ~40 columns of CJK or ~90 of latin.
 * Reserve more only for text the engine genuinely has to layout in one piece;
 * splitting across layouts (one per line, as the text editor does) also keeps
 * each ink box small enough to aim a camera at. */
#define AME_TXT_MAX_GLYPHS 512
#define AME_TXT_MAX_LINES  64  /* alignment bookkeeping cap (line_first[]) */
#define AME_TXT_MAX_PAUSES 32  /* .pause[] capacity (typewriter markers) */
#define AME_TXT_TAG_STACK  8

/* glyph = AME_TXT_TAB marks an invisible TAB element: it owns a snapped
 * pen cell and a fixed advance (4 spaces) but draws nothing. Caret and
 * hit-test math treat it exactly like a visible glyph. */
#define AME_TXT_TAB (-2)

typedef struct {
    float x, y;            /* pen-relative, baseline origin, layout px units */
    uint32_t color;        /* 0xRRGGBB (alpha from draw tint) */
    int    glyph;          /* glyph table index, -1 fallback box, AME_TXT_TAB */
    uint32_t src_byte;     /* BYTE offset of this element's codepoint in the
                            * input string - the exact byte<->element bridge
                            * (tags/tabs/CR skipped bytes simply have no
                            * element; consumers map bytes through these
                            * anchors instead of re-deriving columns) */
} ame_txt_el;

typedef struct {
    float    at;           /* reveal position (elements before are visible) */
    float    seconds;      /* pause length for the typewriter */
} ame_txt_pause;

typedef struct {
    ame_txt_el   el[AME_TXT_MAX_GLYPHS]; /* inline storage (see above) */
    /* App-owned storage, attached by text_layout_reserve(). When the TAG
     * matches, it REPLACES el[] and every read must go through text_el().
     *
     * The tag is not paranoia. text_layout has always been free to leave
     * unknown fields alone, so a plain `el_heap` here was garbage on entry and
     * the first layout wrote elements through it and segfaulted. The heap is
     * therefore used only when a value that reserve() itself set is present.
     *
     * CALLERS MUST ZERO-INITIALISE: `ame_text_layout l = { 0 };`
     *
     * This used to say the opposite - that zero-initialisation would break
     * existing apps, so the fields were left to stack garbage - and that
     * advice cost 165 conditional jumps on uninitialised values in text.c
     * alone (measured by valgrind). `el_tag` is READ to decide which array to
     * use, and reading an indeterminate value is UB even when the branch it
     * feeds gives the right answer. The zero is free, the UB is not. */
    ame_txt_el  *el_heap;
    int          el_cap;   /* heap capacity; 0 == use the inline el[] */
    uint32_t     el_tag;   /* AME_TXT_EL_TAG when el_heap is live */
    int          count;
    float        scale;   /* draw scale captured at layout time */
    ame_txt_pause pause[AME_TXT_MAX_PAUSES];
    int          npause;
    float        w, h;     /* measured box: w = snapped pen AFTER the last
                            * STORED element (the EOL caret basis - never a
                            * phantom pen for elements that don't exist) */
    int          truncated; /* bit 1: more than AME_TXT_MAX_GLYPHS codepoints
                             * bit 2: more than AME_TXT_MAX_LINES lines */
    /* INK BOX in scaled layout px: tight bounds of the glyph cells that
     * actually draw (face metrics at layout time). w/h are the line box
     * (leading included); callers that fit text to a surface (card faces,
     * labels on props) must size/centre by ink, not by w/h. Empty layout:
     * ink_x1 < ink_x0. */
    float        ink_x0, ink_y0, ink_x1, ink_y1;
} ame_text_layout;

/* Written into .el_tag by text_layout_reserve() and nowhere else. */
#define AME_TXT_EL_TAG 0x4C41594Fu   /* "LAYO" */

/* the element array in use: the heap when reserve() was called, else the
 * inline one. A no-op branch on the default path. */
/* The TAG decides, alone. Reading `l->el_heap` to test whether it is set is
 * UB on the inline path: the documented calling convention is a bare
 * `ame_text_layout l;` on the stack, so on that path el_heap holds whatever
 * was there before. reserve() writes the tag only after it has a live heap, so
 * tag == TAG already implies a non-NULL pointer. Same bug shape as cap_of() in
 * text.c - 165 uninitialised conditional jumps were measured from these two
 * expressions. */
static inline ame_txt_el *text_el(ame_text_layout *l) {
    return l->el_tag == AME_TXT_EL_TAG ? l->el_heap : l->el;
}
static inline const ame_txt_el *text_el_c(const ame_text_layout *l) {
    return l->el_tag == AME_TXT_EL_TAG ? l->el_heap : l->el;
}

/* Attach room for `capacity` elements (heap), or detach with 0 and go back to
 * the inline 512. FALSE on allocation failure, with the layout left exactly as
 * it was - a reserve that half-succeeded would be a layout that truncates at a
 * cap nobody asked for. Contents are NOT preserved: re-layout after this. */
bool text_layout_reserve(ame_text_layout *layout, int capacity);
void text_layout_free(ame_text_layout *layout);

/* register the baked atlas with the renderer (creates one texture).
 * Returns the texture id (>=0) or -1. Call once at init. */
int  text_init(bool nearest_sampling);

/* --- font faces ----------------------------------------------------------- */
/* PIXEL: the baked bitmap atlas (crisp: nearest sampling + snapped pens -
 * the default and the path the grid contract was proven on).
 * SMOOTH: the baked HIRES coverage atlas (DejaVu at 2x over 32px layout
 * metrics) - anti-aliased at any scale in 2D and 3D through the plain
 * branchless textured pipeline (bilinear, no shader reconstruction).
 * DSDF: the baked DSDF atlas (DejaVu) - first-order densely sampled
 * distance fields (Acta Cybernetica 25, 2021). EXPERIMENTAL (known
 * artifacts; improving it is another agent's task): needs an app-created
 * DSDF render pass (pushes target the current pass).
 * THE FACE IS A PARAMETER, NOT A MODE (state-audit.txt #2): layout,
 * measure and both draw calls take an `int face`. Nothing is stored, so one
 * call can never restyle another - the face a draw uses is visible at that
 * call site and nowhere else. Layout metrics follow the SAME face the draw
 * is given, so metrics and quads cannot disagree even in one frame. The
 * snapped-pen GRID CONTRACT itself is face-independent and holds for all
 * faces. */
enum { AME_FONT_PIXEL = 0, AME_FONT_SMOOTH = 1, AME_FONT_DSDF = 2 };

/* upload the baked DSDF atlas (RGBA8, linear sampling) + bind its
 * parameters to the renderer. Call once at init; optional - without it
 * the DSDF face request is a no-op. */
int  text_init_dsdf(void);

/* upload the baked hires coverage atlas (A8 direct, linear sampling).
 * Call once at init; optional - without it the smooth face request is
 * a no-op and text stays on the pixel face. */
int  text_init_hires(void);

/* the face a request will actually draw with RIGHT NOW: the face you ask
 * for when its atlas is registered (text_init_hires / text_init_dsdf),
 * AME_FONT_PIXEL otherwise. Pure query - the fallback is decided per call,
 * so it is never a missing-glyph surprise and never a sticky mode. */
int  text_face_resolve(int face);

/* layout/measure are pure CPU — no GL needed (headless-testable).
 * box_w <= 0 disables wrapping. scale multiplies glyph metrics.
 * Returns the CODEPOINT count of the whole string, ALWAYS - including the
 * codepoints that did not fit (see .truncated bit 1 and the AME_TXT_MAX_GLYPHS
 * note above). It is therefore "how much text is here", not "how much was
 * stored": out->count is the latter. Comparing the two is how an app detects
 * truncation without counting anything itself.
 * out may be NULL to just measure.
 *
 * UTF-8 INPUT IS DECODED STRICTLY (RFC 3629 / Unicode 5.2). An
 * ill-formed sequence becomes U+FFFD, which has no glyph in any baked
 * face and renders as the documented fallback box - the engine never
 * substitutes a different character for the one that was written. A
 * rejected sequence consumes its MAXIMAL SUBPART (lead byte plus the
 * continuation bytes that could still have begun a valid sequence), so
 * a truncated tail is ONE replacement character and the decoder always
 * makes progress. See docs/text.txt, "INVALID UTF-8".
 *
 * GRID CONTRACT (mirrored in lean/Ame/Text.lean): el[].x/.y and w are
 * SNAPPED to whole pixels (floor(+0.5)) - the pen grid. Draw snaps
 * its origin once and consumes them as-is. Carets, selection rects
 * and hit-tests must read el[]/w DIRECTLY (never re-round against
 * fractional advances): caret_i.x = origin + el[i].x, EOL caret =
 * origin + w. Then caret and ink share one grid BY CONSTRUCTION. */
int  text_layout(const char *utf8, float box_w, int align, float scale,
                 int face, ame_text_layout *out);
/* no-markup layout: '{'/'}' are LITERAL glyphs, no tags are consumed -
 * the entry point for plain-text consumers (the editor). Element
 * src_byte anchors are 1:1 with visible codepoints. */
int  text_layout_plain(const char *utf8, float box_w, int align, float scale,
                       int face, ame_text_layout *out);
void text_measure(const char *utf8, float box_w, int align, float scale,
                  int face, float *w, float *h);

/* drawing submits glyph quads to the render batch (render.txt single pass).
 *
 * ONE entry point, one descriptor. The old pair (text_draw_screen/_world) took
 * seven positional arguments whose last four were float/int and therefore
 * silently transposable; naming them makes a wrong argument a compile error
 * rather than a wrong-looking frame.
 *
 * Position: screen px_y_down when .pose is NULL, otherwise the glyph quads
 * are transformed by that 4x4 column-major pose (the old _world path) and
 * .x/.y are ignored. Billboard helpers stay in the game/camera layer.
 *
 * .tint is rgba, multiplied with each run's own colour; the ALPHA term is the
 * one to get right - tint[3] = 0 draws every quad and every pixel of it is
 * blended away, so text silently disappears with no error and an unchanged
 * quad count. It is required, not defaulted (a zeroed descriptor would
 * otherwise mean "invisible" by omission).
 *
 * .face is AME_FONT_PIXEL (0), AME_FONT_SMOOTH or AME_FONT_DSDF; a face whose
 * texture is not resident falls back to PIXEL, so omitting .face is safe -
 * 0 is the value the overwhelming majority of call sites want anyway. */
typedef struct {
    const ame_text_layout *layout;  /* required; NULL draws nothing */
    float  x, y;                    /* screen px_y_down anchor (pose == NULL) */
    const float *pose;              /* optional 4x4 column-major world pose */
    float  tint[4];                 /* REQUIRED rgba; tint[3] = 0 is invisible */
    float  layer;                   /* batch draw order within a texture page */
    int    face;                    /* AME_FONT_* ; 0 == PIXEL */
    /* .angle radians counter-clockwise, applied to EACH GLYPH about its own
     * centre; 0 == upright, and the 0 path emits exactly the bytes it did
     * before the field existed. Per-glyph rather than per-block because a
     * rotated line has to keep its letter spacing, and per-block rotation
     * needs the layout box, which the screen path never computes.
     *
     * .angle and .pose COMPOSE: with a pose set, the glyph is rotated in the
     * layout plane and then transformed by the pose, so a billboard can be
     * rotated within itself (a tilted sign) without touching the pose. */
    float  angle;
} ame_text_draw_arg;

void ame_text_draw(const ame_text_draw_arg *a);

/* baked atlas info (for tests and draw math) */
int   text_font_px(void);
float text_line_h(int face);
/* cap height of the current face in FACE px (max ink height over the
 * digit/upper-case range): world-space text that must FIT a surface
 * sizes by ink, not by the line box (line_h includes leading). */
float text_cap_h(int face);
/* baseline ascent of the current face in FACE px (line origin -> ink top
 * for cap glyphs); pairs with text_cap_h for ink-box centering. */
float text_ascent_h(int face);

#ifdef __cplusplus
}
#endif

#endif /* AME_TEXT_H */
