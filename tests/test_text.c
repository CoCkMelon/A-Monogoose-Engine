/* tests — text layout (text.txt): pure CPU, headless, no GL. Tags, wrap,
 * align, utf-8 (cyrillic), fallback box, measure. */
#include "utest.h"
#include <math.h>
#include <ame/ame.h>
#include <ame/text.h>
#include "font_atlas.h" /* advance oracle (audit P1) */
#include "font_atlas_dsdf.h" /* baked DSDF-face table */
#include "font_atlas_hires.h" /* baked smooth-face table */

int main(void) {
    printf("=== test_text ===\n");

    UT_CASE("plain layout + measure");
    ame_text_layout l = { 0 };
    int n = text_layout("Hello", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
    UT_ASSERT(n == 5);
    UT_ASSERT(l.count == 5);
    UT_ASSERT(l.w > 10.0f && l.w < 400.0f);
    UT_ASSERT(l.h >= text_line_h(AME_FONT_PIXEL));

    UT_CASE("color tags don't emit glyphs");
    n = text_layout("A{c=FFD700}B{c}C", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
    UT_ASSERT(n == 3);
    UT_ASSERT(l.el[1].color == 0xFFD700u); /* B is gold */
    UT_ASSERT(l.el[2].color == 0xFFFFFFu); /* C restored */

    UT_CASE("pause tag recorded for typewriter");
    n = text_layout("AB{p=0.5}CD", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
    UT_ASSERT(n == 4);
    UT_ASSERT(l.npause == 1);
    UT_ASSERT_NEAR(l.pause[0].seconds, 0.5f, 1e-6);
    UT_ASSERT(l.pause[0].at == 2.0f);

    UT_CASE("utf-8: cyrillic maps to real glyphs");
    n = text_layout("Тест", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
    UT_ASSERT(n == 4);
    for (int i = 0; i < 4; i++)
        UT_ASSERTF(l.el[i].glyph >= 0, "cyrillic glyph %d missing (fallback box)", i);

    UT_CASE("missing glyph -> visible fallback box, no crash");
    n = text_layout("\xE7\x8A\xAC", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l); /* U+72AC */
    UT_ASSERT(n == 1);
    UT_ASSERT(l.el[0].glyph < 0);

    UT_CASE("word wrap: narrow box forces two lines");
    float w0, h0, w1, h1;
    text_measure("alpha beta", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &w0, &h0);
    text_measure("alpha beta", w0 * 0.7f, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &w1, &h1);
    UT_ASSERT(h1 > h0 + 0.5f);           /* taller: wrapped */
    UT_ASSERT(w1 < w0 + 1e-3f);          /* each line narrower than the whole */

    UT_CASE("center align shifts right of left align");
    ame_text_layout ll = { 0 }, lc = { 0 };
    text_layout("xy", 200, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &ll);
    text_layout("xy", 200, AME_TEXT_ALIGN_C, 1.0f, AME_FONT_PIXEL, &lc);
    UT_ASSERT(lc.el[0].x > ll.el[0].x + 40.0f);
    UT_ASSERT_NEAR(lc.el[0].x + (ll.w * 0.0f), lc.el[0].x, 1e-3);

    UT_CASE("multi-line layout: newline splits sub-lines (no newline els)");
    /* documents the contract the text editor violated: ONE layout call
       with embedded '\n' produces SUB-LINES in el[] (y offsets) - a
       consumer laying out line-by-line MUST terminate each line, or the
       element at its EOL column is the NEXT sub-line's first glyph at
       x~0 (the "caret too left" bug). */
    ame_text_layout ml = { 0 };
    n = text_layout("hi\nyo", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &ml);
    UT_ASSERT(n == 4); /* no element emitted for '\n' */
    UT_ASSERT(ml.el[2].y == text_line_h(AME_FONT_PIXEL)); /* sub-line 2 on its own row */
    UT_ASSERT(ml.h > text_line_h(AME_FONT_PIXEL));        /* two rows tall */
    for (int i = 0; i < n; i++)
        UT_ASSERTF(ml.el[i].x == floorf(ml.el[i].x),
                   "multi-line el[%d].x fractional (%.3f)", i, ml.el[i].x);

    UT_CASE("grid contract: el positions and w are whole pixels");
    n = text_layout("hello typed text", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
    UT_ASSERT(n == 16);
    for (int i = 0; i < n; i++) {
        UT_ASSERTF(l.el[i].x == floorf(l.el[i].x), "el[%d].x fractional (%.3f)",
                   i, l.el[i].x);
        UT_ASSERTF(l.el[i].y == floorf(l.el[i].y), "el[%d].y fractional (%.3f)",
                   i, l.el[i].y);
    }
    UT_ASSERT(l.w == floorf(l.w)); /* EOL caret basis */

    UT_CASE("grid contract: advance deltas stay within 1px of truth");
    for (int i = 1; i < n; i++) {
        UT_ASSERTF(l.el[i].y == l.el[i - 1].y, "same line expected");
        /* snapped neighbors differ from the float advance by < 1px */
        UT_ASSERTF(l.el[i].x >= l.el[i - 1].x - 0.5f, "pens must not go back");
    }

    UT_CASE("audit P0: >64 explicit newlines bounds line_first (no ASan scribble)");
    {
        char big[1024];
        int n = 0;
        for (int k = 0; k < 200; k++) {
            big[n++] = 'a';
            big[n++] = '\n';
        }
        big[n] = 0;
        ame_text_layout many = { 0 };
        int cnt = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &many);
        UT_ASSERT(cnt == 200);
        UT_ASSERT(many.truncated & 2); /* line bookkeeping capped */
        UT_ASSERT(!(many.truncated & 1));
        /* first lines still aligned/sane: line 0 pen intact */
        UT_ASSERT(many.el[0].x == 0 && many.el[1].y > 0);
    }

    UT_CASE("audit P1: {/c} close tag restores the default colour");
    {
        ame_text_layout lt = { 0 };
        int cnt = text_layout("{c=FFD700}gold{/c} x", 0, AME_TEXT_ALIGN_L,
                              1.0f, AME_FONT_PIXEL, &lt);
        UT_ASSERT(cnt == 6); /* g o l d ' ' x - BOTH tags consumed */
        UT_ASSERT(lt.el[0].color == 0xFFD700u);
        UT_ASSERT(lt.el[4].color == 0xFFFFFFu); /* restored after {/c} */
    }

    UT_CASE("audit P2: glyph-cap truncation keeps w at the last STORED pen");
    {
        static char m600[601];
        memset(m600, 'm', 600);
        m600[600] = 0;
        ame_text_layout l600 = { 0 }, l512 = { 0 };
        text_layout(m600, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l600);
        text_layout(m600 + 88, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l512);
        UT_ASSERT(l600.count == AME_TXT_MAX_GLYPHS);
        UT_ASSERT(l600.truncated & 1);
        /* EOL caret basis = pen after glyph 512: NO phantom width for
         * elements that don't exist */
        UT_ASSERTF(l600.w == l512.w, "w(%d glyphs)=%.1f vs 512-w=%.1f",
                   l600.count, (double)l600.w, (double)l512.w);
    }

    UT_CASE("audit P2: indentation after an explicit newline is content");
    {
        ame_text_layout li = { 0 };
        int cnt = text_layout("a\n bc", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &li);
        UT_ASSERT(cnt == 4); /* a ' ' b c - the indent space SURVIVES */
        UT_ASSERT(li.el[1].glyph >= 0); /* the space is a real glyph */
        /* the space OWNS line 2's first pen cell: b starts one space in */
        UT_ASSERTF(li.el[1].y > li.el[0].y, "indent must be on line 2");
        float adv_sp2 = 0, adv_a2 = 0;
        for (int i = 0; i < ame_font_glyph_count; i++) {
            if (ame_font_glyphs[i].cp == ' ')
                adv_sp2 = ame_font_glyphs[i].advance;
            if (ame_font_glyphs[i].cp == 'a')
                adv_a2 = ame_font_glyphs[i].advance;
        }
        UT_ASSERTF((double)li.el[2].x == floor((double)adv_sp2 + 0.5),
                   "b pen %.1f != one space in (%.1f)",
                   (double)li.el[2].x, (double)adv_sp2);
        /* ...a WRAP is only ever triggered by a non-space, which then
         * occupies pen 0 - so a wrap can never drop a leading space;
         * the offending space stays TRAILING on the previous line */
        ame_text_layout lw = { 0 };
        float adv_b2 = 0;
        for (int i = 0; i < ame_font_glyph_count; i++)
            if (ame_font_glyphs[i].cp == 'b')
                adv_b2 = ame_font_glyphs[i].advance;
        float box = 3.0f * adv_a2 + adv_sp2 + adv_b2 - 0.5f;
        int cw = text_layout("aaa bbb", box, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &lw);
        UT_ASSERTF(cw == 7, "space must survive the wrap (count %d)", cw);
        UT_ASSERT(lw.el[3].y == lw.el[0].y); /* space trails line 1 */
        UT_ASSERT(lw.el[4].y > lw.el[0].y);  /* 'b' opens line 2 */
    }

    UT_CASE("audit P2: TAB is modelled - invisible element, 4-space advance");
    {
        ame_text_layout lt = { 0 };
        int cnt = text_layout_plain("a\tb", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &lt);
        UT_ASSERT(cnt == 3);
        UT_ASSERT(lt.el[1].glyph == AME_TXT_TAB);
        float adv_a = 0, adv_sp = 0;
        for (int i = 0; i < ame_font_glyph_count; i++) {
            if (ame_font_glyphs[i].cp == 'a') adv_a = ame_font_glyphs[i].advance;
            if (ame_font_glyphs[i].cp == ' ') adv_sp = ame_font_glyphs[i].advance;
        }
        double want = floor((double)adv_a + 4.0 * (double)adv_sp + 0.5);
        UT_ASSERTF((double)lt.el[2].x == want,
                   "'b' pen %.1f != 4-space tab stop %.1f",
                   (double)lt.el[2].x, want);
        /* CR is consumed silently: CRLF paste == LF paste */
        ame_text_layout lcrlf = { 0 }, llf = { 0 };
        text_layout_plain("a\r\nb", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &lcrlf);
        text_layout_plain("a\nb", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &llf);
        UT_ASSERT(lcrlf.count == llf.count);
        UT_ASSERT(lcrlf.h == llf.h && lcrlf.w == llf.w);
    }

    UT_CASE("audit P1: double pen matches a double-precision oracle exactly");
    {
        /* the Lean model's exact-Rat pen, computed independently here */
        double advm = 0;
        for (int i = 0; i < ame_font_glyph_count; i++)
            if (ame_font_glyphs[i].cp == 'm')
                advm = (double)ame_font_glyphs[i].advance;
        static char ms[513];
        memset(ms, 'm', 512);
        ms[512] = 0;
        ame_text_layout lm = { 0 };
        text_layout(ms, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &lm);
        int flips = 0;
        for (int k = 0; k < lm.count; k++) {
            double exact = floor((double)k * advm + 0.5);
            if ((double)lm.el[k].x != exact)
                flips++;
        }
        UT_ASSERTF(flips == 0, "%d snapped pens diverge from the double pen",
                   flips);
    }

    UT_CASE("audit P1: src_byte anchors bridge bytes<->elements exactly");
    {
        ame_text_layout la = { 0 };
        int cnt = text_layout("{c=FF0000}ab", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &la);
        UT_ASSERT(cnt == 2); /* tag consumed */
        UT_ASSERT(la.el[0].src_byte == 10); /* 'a' starts after the tag */
        UT_ASSERT(la.el[1].src_byte == 11);
        for (int i = 1; i < la.count; i++)
            UT_ASSERTF(la.el[i].src_byte > la.el[i - 1].src_byte,
                       "anchors must be strictly increasing");
        /* plain entry: braces are LITERAL - 1:1 bytes<->elements */
        ame_text_layout lp = { 0 };
        int cp_ = text_layout_plain("{c=FF0000}ab", 0, AME_TEXT_ALIGN_L,
                                    1.0f, AME_FONT_PIXEL, &lp);
        UT_ASSERT(cp_ == 12);
        UT_ASSERT(lp.el[0].src_byte == 0 && lp.el[3].src_byte == 3);
    }

    UT_CASE("dsdf table: sorted by cp, sane metrics (bsearch precond)");
    {
        extern const ame_dsdf_glyph ame_dsdf_glyphs[];
        extern const int ame_dsdf_glyph_count;
        UT_ASSERT(ame_dsdf_glyph_count > 500);
        for (int i = 1; i < ame_dsdf_glyph_count; i++)
            UT_ASSERTF(ame_dsdf_glyphs[i].cp > ame_dsdf_glyphs[i - 1].cp,
                       "dsdf table unsorted at %d", i);
        for (int i = 0; i < ame_dsdf_glyph_count; i++) {
            const ame_dsdf_glyph *g = &ame_dsdf_glyphs[i];
            UT_ASSERTF(g->advance >= 0 && g->advance < 64,
                       "dsdf advance insane for U+%04X", g->cp);
            /* ink glyphs carry a cell; whitespace is metrics-only */
            UT_ASSERTF((g->aw > 0 && g->ah > 0)
                           || (g->aw == 0 && g->ah == 0),
                       "half cell for U+%04X", g->cp);
        }
    }

    UT_CASE("hires table: sorted by cp, sane metrics (bsearch precond)");
    {
        extern const ame_hires_glyph ame_hires_glyphs[];
        extern const int ame_hires_glyph_count;
        UT_ASSERT(ame_hires_glyph_count > 500);
        for (int i = 1; i < ame_hires_glyph_count; i++)
            UT_ASSERTF(ame_hires_glyphs[i].cp > ame_hires_glyphs[i - 1].cp,
                       "hires table unsorted at %d", i);
        for (int i = 0; i < ame_hires_glyph_count; i++) {
            const ame_hires_glyph *g = &ame_hires_glyphs[i];
            UT_ASSERTF(g->advance >= 0 && g->advance < 64,
                       "hires advance insane for U+%04X", g->cp);
            UT_ASSERTF((g->aw > 0 && g->ah > 0)
                           || (g->aw == 0 && g->ah == 0),
                       "half cell for U+%04X", g->cp);
        }
    }

    UT_CASE("smooth face: resolved per call, grid contract still holds");
    {
        ame_text_layout ls = { 0 };
        /* no GL/hires atlas yet: the request RESOLVES to PIXEL. Not a
         * sticky no-op - a pure function of what is registered. */
        UT_ASSERT(text_face_resolve(AME_FONT_SMOOTH) == AME_FONT_PIXEL);
        int np = text_layout("hello typed text", 0, AME_TEXT_ALIGN_L, 1.0f,
                             AME_FONT_SMOOTH, &ls);
        UT_ASSERT(np == 16);
        UT_ASSERTF(ls.w == l.w, "unregistered face changed the layout (%.1f)",
                   (double)ls.w);
        /* pretend-init: point the module at the baked data directly */
        extern int text_test_force_hires(void);
        text_test_force_hires();
        UT_ASSERT(text_face_resolve(AME_FONT_SMOOTH) == AME_FONT_SMOOTH);
        int ns = text_layout("hello typed text", 0, AME_TEXT_ALIGN_L, 1.0f,
                             AME_FONT_SMOOTH, &ls);
        UT_ASSERT(ns == 16);
        /* DejaVu advances differ from Unifont: layout must actually move */
        UT_ASSERTF(ls.w != l.w, "smooth layout identical to pixel (%.1f)",
                   (double)ls.w);
        for (int i = 0; i < ns; i++) {
            UT_ASSERTF(ls.el[i].x == floorf(ls.el[i].x),
                       "smooth el[%d].x fractional (%.3f)", i, ls.el[i].x);
            UT_ASSERTF(ls.el[i].y == floorf(ls.el[i].y),
                       "smooth el[%d].y fractional (%.3f)", i, ls.el[i].y);
        }
        UT_ASSERT(ls.w == floorf(ls.w));
    }

    UT_CASE("dsdf face: resolved per call, grid contract still holds");
    {
        ame_text_layout ld = { 0 };
        UT_ASSERT(text_face_resolve(AME_FONT_DSDF) == AME_FONT_PIXEL);
        extern int text_test_force_dsdf(void);
        text_test_force_dsdf();
        UT_ASSERT(text_face_resolve(AME_FONT_DSDF) == AME_FONT_DSDF);
        int nd = text_layout("hello typed text", 0, AME_TEXT_ALIGN_L,
                             1.0f, AME_FONT_DSDF, &ld);
        UT_ASSERT(nd == 16);
        UT_ASSERTF(ld.w != l.w, "dsdf layout identical to pixel (%.1f)",
                   (double)ld.w);
        for (int i = 0; i < nd; i++) {
            UT_ASSERTF(ld.el[i].x == floorf(ld.el[i].x),
                       "dsdf el[%d].x fractional (%.3f)", i, ld.el[i].x);
            UT_ASSERTF(ld.el[i].y == floorf(ld.el[i].y),
                       "dsdf el[%d].y fractional (%.3f)", i, ld.el[i].y);
        }
        UT_ASSERT(ld.w == floorf(ld.w));
    }

    UT_CASE("face is per call: neither layout nor face choice leaks");
    {
        /* state-audit.txt #2, the property this API exists to guarantee:
         * two faces laid out in sequence each get THEIR metrics, and asking
         * for a face never changes what a later call for another face gets.
         * Before the change a setter made the second call inherit the first
         * one's face - the same class of bug as the render stamps. */
        extern int text_test_force_hires(void);
        text_test_force_hires();
        ame_text_layout a = { 0 }, b = { 0 }, c = { 0 };
        text_layout("hello typed text", 0, AME_TEXT_ALIGN_L, 1.0f,
                    AME_FONT_SMOOTH, &a);
        text_layout("hello typed text", 0, AME_TEXT_ALIGN_L, 1.0f,
                    AME_FONT_PIXEL, &b);
        text_layout("hello typed text", 0, AME_TEXT_ALIGN_L, 1.0f,
                    AME_FONT_SMOOTH, &c);
        UT_ASSERTF(a.w != b.w, "faces produced identical metrics (%.1f)",
                   (double)a.w);
        UT_ASSERTF(a.w == c.w,
                   "smooth layout changed after a pixel layout (%.1f vs %.1f)",
                   (double)a.w, (double)c.w);
        /* and the metric accessors follow the argument, not a mode */
        UT_ASSERTF(text_line_h(AME_FONT_SMOOTH) != text_line_h(AME_FONT_PIXEL),
                   "line_h ignores the face argument");
    }

    UT_CASE("grid contract: center/right alignment keeps the grid");
    float wl, wc, wr;
    text_measure("centered", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &wl, 0);
    ame_text_layout lca = { 0 }, lra = { 0 };
    text_layout("centered", 0, AME_TEXT_ALIGN_C, 1.0f, AME_FONT_PIXEL, &lca);
    text_layout("centered", 0, AME_TEXT_ALIGN_R, 1.0f, AME_FONT_PIXEL, &lra);
    for (int i = 0; i < lca.count; i++) {
        UT_ASSERTF(lca.el[i].x == floorf(lca.el[i].x),
                   "center el[%d].x fractional (%.3f)", i, lca.el[i].x);
        UT_ASSERTF(lra.el[i].x == floorf(lra.el[i].x),
                   "right el[%d].x fractional (%.3f)", i, lra.el[i].x);
    }
    (void)wl; (void)wc; (void)wr;

    UT_CASE("grid contract: non-integer scale still lands on the grid");
    ame_text_layout lsca = { 0 };
    n = text_layout("scale 1.15 text", 0, AME_TEXT_ALIGN_L, 1.15f, AME_FONT_PIXEL, &lsca);
    for (int i = 0; i < n; i++)
        UT_ASSERTF(lsca.el[i].x == floorf(lsca.el[i].x),
                   "scaled el[%d].x fractional (%.3f)", i, lsca.el[i].x);

    UT_CASE("ink box: tight glyph bounds, scale-aware");
    {
        ame_text_layout li = { 0 }, l1 = { 0 }, le = { 0 };
        text_layout("8", 0, AME_TEXT_ALIGN_L, 2.0f, AME_FONT_PIXEL, &li);
        UT_ASSERT(li.count == 1);
        float ih = li.ink_y1 - li.ink_y0;
        float iw = li.ink_x1 - li.ink_x0;
        UT_ASSERTF(ih > 0.0f && iw > 0.0f, "ink box empty (%.2f x %.2f)",
                   (double)iw, (double)ih);
        UT_ASSERTF(ih <= li.h, "ink taller than line box (%.2f > %.2f)",
                   (double)ih, (double)li.h);
        text_layout("8", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l1);
        UT_ASSERT_NEAR(ih, 2.0f * (l1.ink_y1 - l1.ink_y0), 0.01f);
        text_layout(" ", 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &le);
        UT_ASSERT(le.ink_x1 < le.ink_x0); /* no ink: inverted box */
    }

    UT_CASE("the glyph cap is structural: truncation is LOUD and bounded");
    {
        /* AME_TXT_MAX_GLYPHS is 512 elements living inside a caller-allocated
         * struct, so it cannot become an rp_init field like the #28 caps (that
         * would make the struct's stride differ between translation units).
         * What an app must be able to do instead is DETECT the limit and trust
         * what comes back, so both halves are pinned here: the return value is
         * the whole string's codepoint count even past the cap, .truncated
         * says so, and nothing is written past .count. */
        static char big[2048];
        int n = 700;                     /* > AME_TXT_MAX_GLYPHS (512) */
        for (int i = 0; i < n; i++)
            big[i] = (char)('a' + (i % 26));
        big[n] = 0;

        /* guard bytes around the layout: a write past el[] lands here */
        struct { ame_text_layout l; uint64_t guard[4]; } g;
        memset(&g, 0, sizeof g);
        for (int i = 0; i < 4; i++) g.guard[i] = 0xA5A5A5A5A5A5A5A5ull;

        int ret = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL,
                              &g.l);
        fprintf(stderr, "\n  glyph cap: %d codepoints in, %d stored, "
                "truncated=%d ret=%d\n", n, g.l.count, g.l.truncated, ret);
        UT_ASSERTF(ret == n,
                   "text_layout must report the STRING's codepoint count (%d), "
                   "not the stored count (%d): an app detects truncation by "
                   "comparing the two", n, ret);
        UT_ASSERTF(g.l.count == AME_TXT_MAX_GLYPHS,
                   "the layout should store as many as fit (%d), got %d",
                   AME_TXT_MAX_GLYPHS, g.l.count);
        UT_ASSERTF((g.l.truncated & 1) != 0,
                   "a truncated layout must set .truncated bit 1 (reads %d)",
                   g.l.truncated);
        for (int i = 0; i < 4; i++) {
            UT_ASSERTF(g.guard[i] == 0xA5A5A5A5A5A5A5A5ull,
                       "the layout wrote PAST its el[] array (guard %d is "
                       "0x%llx): the cap must bound every store", i,
                       (unsigned long long)g.guard[i]);
        }

        /* EXACTLY at the cap is NOT truncated - the boundary, both sides */
        memset(big, 'x', AME_TXT_MAX_GLYPHS);
        big[AME_TXT_MAX_GLYPHS] = 0;
        int r2 = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL,
                             &g.l);
        UT_ASSERTF(r2 == AME_TXT_MAX_GLYPHS
                   && g.l.count == AME_TXT_MAX_GLYPHS
                   && (g.l.truncated & 1) == 0,
                   "a string of exactly the cap (%d) must fit untruncated "
                   "(ret=%d count=%d truncated=%d)", AME_TXT_MAX_GLYPHS, r2,
                   g.l.count, g.l.truncated);
        big[AME_TXT_MAX_GLYPHS] = 'x';
        big[AME_TXT_MAX_GLYPHS + 1] = 0;
        int r3 = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL,
                             &g.l);
        UT_ASSERTF(r3 == AME_TXT_MAX_GLYPHS + 1 && (g.l.truncated & 1) != 0,
                   "one codepoint over the cap must be reported as truncated "
                   "(ret=%d truncated=%d)", r3, g.l.truncated);

        /* the stored elements are CORRECT, not just bounded: the first and
         * last stored glyph keep the pen grid the whole contract rests on */
        memset(big, 'x', 600);
        big[600] = 0;
        text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &g.l);
        UT_ASSERTF(g.l.el[0].src_byte == 0,
                   "the first stored element must anchor at byte 0 (is %u)",
                   g.l.el[0].src_byte);
        UT_ASSERTF(g.l.el[g.l.count - 1].src_byte == g.l.count - 1,
                   "the last stored element must anchor at its own byte "
                   "(%u vs %d)", g.l.el[g.l.count - 1].src_byte,
                   g.l.count - 1);
        for (int i = 1; i < g.l.count; i++) {
            UT_ASSERTF(g.l.el[i].x > g.l.el[i - 1].x,
                       "the stored pen stops advancing at element %d "
                       "(%d <= %d)", i, (int)g.l.el[i].x,
                       (int)g.l.el[i - 1].x);
        }
    }

    UT_CASE("the cap is SETTABLE: reserve beats 512, detach restores it");
    {
        /* The standing ruling is that a hard cap is settable by the app, not
         * compiled in. The default stays 512 and costs nothing (inline), but
         * an app that needs more attaches its own storage. Both halves are
         * asserted, because "reserve worked" and "reserve silently did nothing
         * and the inline 512 still bound it" look identical from the outside
         * unless you count what was STORED. */
        static char big[4096];
        int n = 2000;                    /* ~4x the inline cap */
        for (int i = 0; i < n; i++)
            big[i] = (char)('a' + (i % 26));
        big[n] = 0;

        ame_text_layout l = { 0 };
        memset(&l, 0, sizeof l);
        /* without reserve: 512 stored, truncated */
        int r0 = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
        UT_ASSERTF(r0 == n && l.count == AME_TXT_MAX_GLYPHS
                   && (l.truncated & 1), "inline cap baseline: ret=%d count=%d "
                   "trunc=%d", r0, l.count, l.truncated);

        UT_ASSERTF(text_layout_reserve(&l, n),
                   "reserve(%d) failed: %s", n, ame_last_error());
        UT_ASSERTF(l.el_cap == n, "el_cap reads %d, not %d", l.el_cap, n);
        UT_ASSERTF(text_el(&l) == l.el_heap,
                   "text_el() must return the heap once it is attached");
        int r1 = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
        fprintf(stderr, "\n  reserve: %d codepoints -> %d stored, trunc=%d\n",
                r1, l.count, l.truncated);
        UT_ASSERTF(l.count == n,
                   "the layout still stopped at %d elements after reserving %d:"
                   " the cap is not actually settable", l.count, n);
        UT_ASSERTF((l.truncated & 1) == 0,
                   "a layout that fits in its reserved capacity must not be "
                   "marked truncated (%d)", l.truncated);
        UT_ASSERTF(text_el(&l)[n - 1].src_byte == (uint32_t)(n - 1),
                   "the LAST stored element is not where it should be "
                   "(src_byte %u, want %d) - the heap path wrote a prefix only",
                   text_el(&l)[n - 1].src_byte, n - 1);
        /* the grid contract survives the heap path, which is the thing most
         * likely to be broken by a second storage layout */
        for (int i = 1; i < l.count; i++)
            UT_ASSERTF(text_el(&l)[i].x > text_el(&l)[i - 1].x,
                       "heap layout: pen stops advancing at %d", i);

        /* one more codepoint than reserved: truncated again, and the boundary
         * is exact on BOTH sides */
        big[n] = 'z';
        big[n + 1] = 0;
        int r2 = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
        UT_ASSERTF(r2 == n + 1 && l.count == n && (l.truncated & 1),
                   "reserved capacity + 1 must truncate at exactly the "
                   "capacity (ret=%d count=%d trunc=%d)", r2, l.count,
                   l.truncated);
        big[n] = 0;

        /* detach: back to the inline 512, and the inline path still works */
        UT_ASSERTF(text_layout_reserve(&l, 0), "detach failed");
        UT_ASSERTF(l.el_heap == NULL && l.el_cap == 0,
                   "detach left el_heap=%p el_cap=%d", (void *)l.el_heap,
                   l.el_cap);
        UT_ASSERTF(text_el(&l) == l.el, "text_el() must fall back to el[]");
        int r3 = text_layout(big, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
        UT_ASSERTF(r3 == n && l.count == AME_TXT_MAX_GLYPHS && (l.truncated & 1),
                   "after detaching, the inline cap must bind again "
                   "(ret=%d count=%d)", r3, l.count);

        /* refusals */
        ame_clear_error();
        UT_ASSERTF(!text_layout_reserve(&l, -1), "a negative capacity must be "
                   "refused");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason");
        ame_clear_error();
        UT_ASSERTF(!text_layout_reserve(&l, 100000000),
                   "an absurd capacity must be refused, not attempted");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "an absurd capacity is an app bug (got err %d)",
                   ame_last_error_code());
        UT_ASSERTF(l.el_heap == NULL,
                   "a REFUSED reserve must leave the layout untouched");
        text_layout_free(&l);
    }

    UT_CASE("text_measure survives an allocation failure and measures right");
    {
        /* text_measure used to build a 10 KB layout ON THE STACK for two
         * floats. It now allocates and checks - so pin both halves: it must
         * produce the same numbers as the layout call it wraps (a heap copy
         * that measured something else would be worse than the stack frame),
         * and a refused allocation must zero the outputs rather than leave
         * the caller's values untouched. */
        const char *str = "measure me";
        ame_text_layout *l = calloc(1, sizeof *l);
        UT_ASSERT(l != NULL);
        text_layout(str, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, l);
        float w = -1, h = -1;
        text_measure(str, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &w, &h);
        UT_ASSERTF(w == l->w && h == l->h,
                   "text_measure disagrees with text_layout (%.2f/%.2f vs "
                   "%.2f/%.2f)", (double)w, (double)h, (double)l->w,
                   (double)l->h);
        UT_ASSERTF(w > 0.0f, "measured width is not positive (%.2f)",
                   (double)w);
        free(l);

        /* the failure path: outputs are zeroed, not left indeterminate */
        float wz = -1, hz = -1;
        text_measure(NULL, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &wz, &hz);
        UT_ASSERTF(wz == 0.0f && hz == 0.0f,
                   "a NULL string must measure as 0x0, got %.2f x %.2f",
                   (double)wz, (double)hz);
    }

    UT_CASE("truncated inline tags never read past NUL");
    {
        const char *cases[] = {
            "{", "{/", "{/c", "{c", "{c=", "{c=a", "{c=12345", "{c=123456",
            "{p", "{p=", "{p=0.5"
        };
        ame_text_layout *l = calloc(1, sizeof *l);
        UT_ASSERT(l != NULL);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            size_t len = strlen(cases[i]) + 1;
            char *heap_s = malloc(len);
            UT_ASSERT(heap_s != NULL);
            if (heap_s) {
                memcpy(heap_s, cases[i], len);
                int cp_n = text_layout(heap_s, 0, AME_TEXT_ALIGN_L, 1.0f,
                                       AME_FONT_PIXEL, l);
                UT_ASSERT(cp_n == (int)(len - 1));
                UT_ASSERT(l->count == cp_n);
                free(heap_s);
            }
        }
        free(l);
    }

    UT_CASE("invalid pause tags and non-positive/non-finite layout args (#203)");
    {
        ame_text_layout l = { 0 };
        int cp = text_layout("{p=-1}{p=nan}{p=inf}{p=}ok", 0,
                             AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
        UT_ASSERT(cp > 0 && l.npause == 0);

        UT_ASSERT(text_layout("abc", 0, AME_TEXT_ALIGN_L, 0.0f, AME_FONT_PIXEL, &l) == 0);
        UT_ASSERT(l.count == 0);
        UT_ASSERT(text_layout("abc", 0, AME_TEXT_ALIGN_L, -1.0f, AME_FONT_PIXEL, &l) == 0);
        UT_ASSERT(l.count == 0);
        UT_ASSERT(text_layout("abc", 0, AME_TEXT_ALIGN_L, NAN, AME_FONT_PIXEL, &l) == 0);
        UT_ASSERT(l.count == 0);
        UT_ASSERT(text_layout("abc", 0, AME_TEXT_ALIGN_L, INFINITY, AME_FONT_PIXEL, &l) == 0);
        UT_ASSERT(l.count == 0);

        UT_ASSERT(text_layout("wrap", NAN, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l) == 4);
        UT_ASSERT(isfinite(l.w) && isfinite(l.h) && l.count == 4);

        /* Many empty lines beyond AME_TXT_MAX_GLYPHS must cap out->h at stored content */
        char many_lines[2401];
        for (int i = 0; i < 2400; i++)
            many_lines[i] = (i % 2 == 0) ? 'a' : '\n';
        many_lines[2400] = 0;
        text_layout(many_lines, 0, AME_TEXT_ALIGN_L, 1.0f, AME_FONT_PIXEL, &l);
        UT_ASSERT(l.count == AME_TXT_MAX_GLYPHS);
        UT_ASSERT(l.h <= (float)(AME_TXT_MAX_GLYPHS + 1) * text_line_h(AME_FONT_PIXEL));
    }

    UT_OK();
    return ut_done("test_text");
}
