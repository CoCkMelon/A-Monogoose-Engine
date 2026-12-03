/* text_pad logic tests.
 *
 * Part 1 drives the editor's edit, navigation, indent, undo/redo, duplicate,
 * find, horizontal scroll, UTF-8 word, limit and file functions directly.
 * Part 2 drives the engine input path: key and mouse state goes in through
 * in_on_key / in_on_mouse_move / in_on_mouse_button, then in_begin_step, then
 * app_fixed, matching the desktop bootstrap each fixed step. No window, no GL,
 * no compositor. */
#include "pad_app.c"

#include <stdio.h>

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* the platform bootstrap provides these services; the test has no window */
static int test_argc;
static const char *const *test_argv;
static int test_quit_requests;
void ame_request_quit(void) { test_quit_requests++; }
double ame_time_seconds(void) { return 0.0; }
int ame_argc(void) { return test_argc; }
const char *ame_argv(int index) {
    return (index >= 0 && index < test_argc && test_argv) ? test_argv[index] : NULL;
}

static int undo_available(void) { return hist_pos; }
static int redo_available(void) { return hist_len - 1 - hist_pos; }

static void set_text(const char *s) {
    snprintf(buf, sizeof buf, "%s", s);
    buf_len = (int)strlen(buf);
    caret = anchor = buf_len;
    scroll = 0;
    scroll_x = 0.0f;
    find_open = false;
    find_len = 0;
    find_query[0] = '\0';
    find_match_count = 0;
    find_match_idx = 0;
    click_streak = 0;
    last_click_step = 0;
    drag_doc = false;
    drag_scroll_step = 0;
    drag_scrollbar = false;
    quit_armed = false;
    quit_requested = false;
    prev_left = false;
    memset(held_steps, 0, sizeof held_steps);
    drop_armed_path[0] = '\0';
    atomic_store_explicit(&g_drop_state, 0, memory_order_relaxed);
    msg[0] = '\0';
    hist_reset();
    geom_rebuild(&logic_geom, buf, buf_len, logic_face);
}

static void type_str(const char *s) {
    for (; *s; s++) {
        char c = *s;
        insert_text(&c, 1, K_TYPE);
    }
}

static bool text_is(const char *s) {
    return buf_len == (int)strlen(s) && memcmp(buf, s, (size_t)buf_len) == 0;
}

/* --- engine input path helpers ---------------------------------------------- */
/* one fixed step: the same calls the bootstrap makes before app_fixed */
static int tick(void) {
    in_begin_step();
    return app_fixed(0.001f);
}

/* press and release a key across two steps */
static int press_key(int k) {
    in_on_key(k, true);
    int r = tick();
    in_on_key(k, false);
    tick();
    return r;
}

/* move the pointer, set the left button, and step once */
static void pointer(float x, float y, bool down) {
    in_on_mouse_move(x, y);
    in_on_mouse_button(AME_BTN_LEFT, down);
    tick();
}

static void input_setup(void) {
    in_reset();
    in_bind_key(AME_ACT_CANCEL, AME_KEY_ESCAPE);
    in_bind_button(AME_ACT_CONFIRM, AME_BTN_LEFT);
    atomic_store(&g_view_w, VIEW_W);
    atomic_store(&g_view_h, VIEW_H);
    logic_view_w = VIEW_W;
    logic_view_h = VIEW_H;
}

int main(void) {
    /* ---- part 1: editing logic ---------------------------------------------- */
    set_text("");
    type_str("hello");
    CHECK(text_is("hello"));
    CHECK(caret == 5);
    CHECK(modified);

    /* Enter keeps the leading spaces of the current line */
    set_text("  x");
    key_action(AME_KEY_RETURN, false, false);
    CHECK(text_is("  x\n  "));
    CHECK(line_of_byte(&logic_geom, caret) == 1);

    /* word movement and word deletion */
    set_text("foo bar baz");
    CHECK(word_left(buf_len) == 8);
    CHECK(word_left(8) == 4);
    CHECK(word_right(0) == 3);
    key_action(AME_KEY_BACKSPACE, true, false); /* Ctrl+Backspace */
    CHECK(text_is("foo bar "));
    set_text("foo bar baz");
    caret = anchor = 0;
    key_action(KEY_DELETE, true, false); /* Ctrl+Delete */
    CHECK(text_is(" bar baz"));

    /* UTF-8 word movement never splits multi-byte codepoints */
    set_text("hi caf\xC3\xA9 ok");
    CHECK(word_left(buf_len) == 9);
    CHECK(word_left(9) == 3);
    CHECK(word_right(3) == 8);
    caret = anchor = 8;
    key_action(AME_KEY_BACKSPACE, true, false);
    CHECK(text_is("hi  ok"));

    /* undo groups typing into one step; redo restores it; saved clean state tracks */
    set_text("");
    CHECK(!modified);
    type_str("abc");
    CHECK(modified);
    CHECK(undo_available() == 1 && redo_available() == 0);
    undo_pop();
    CHECK(text_is(""));
    CHECK(!modified); /* back to initial clean state */
    CHECK(undo_available() == 0 && redo_available() == 1);
    key_action(AME_KEY_Y, true, false); /* Ctrl+Y redo */
    CHECK(text_is("abc"));
    CHECK(modified);
    CHECK(undo_available() == 1 && redo_available() == 0);
    key_action(AME_KEY_Z, true, false); /* Ctrl+Z undo */
    CHECK(text_is(""));
    key_action(AME_KEY_Z, true, true); /* Ctrl+Shift+Z redo */
    CHECK(text_is("abc"));
    /* a new edit discards the redo branch */
    undo_pop();
    type_str("xyz");
    CHECK(redo_available() == 0);
    redo_pop();
    CHECK(text_is("xyz"));

    /* undo groups repeated backspace into one step */
    set_text("abcdef");
    key_action(AME_KEY_BACKSPACE, false, false);
    key_action(AME_KEY_BACKSPACE, false, false);
    CHECK(text_is("abcd"));
    undo_pop();
    CHECK(text_is("abcdef"));

    /* Tab over a multi-line selection indents every line; Shift+Tab undoes it */
    set_text("a\nb\nc");
    anchor = 0;
    caret = buf_len;
    key_action(AME_KEY_TAB, false, false);
    CHECK(text_is("    a\n    b\n    c"));
    CHECK(sel_lo() == 0 && sel_hi() == buf_len);
    key_action(AME_KEY_TAB, false, true); /* Shift+Tab */
    CHECK(text_is("a\nb\nc"));

    /* Shift+Tab on unindented text is a true no-op (no undo entry, no modified) */
    set_text("plain");
    int u0 = undo_available();
    key_action(AME_KEY_TAB, false, true);
    CHECK(text_is("plain"));
    CHECK(!modified);
    CHECK(undo_available() == u0);

    /* Tab on one line without selection inserts spaces */
    set_text("");
    key_action(AME_KEY_TAB, false, false);
    CHECK(text_is("    "));

    /* Ctrl+D duplicates current line (without sel) or selected text (with sel) */
    set_text("first\nsecond");
    caret = anchor = 2; /* middle of "first" */
    key_action(AME_KEY_D, true, false);
    CHECK(text_is("first\nfirst\nsecond"));
    CHECK(caret == 8); /* preserved column offset on duplicated line */
    anchor = 0; caret = 5;
    key_action(AME_KEY_D, true, false);
    CHECK(text_is("firstfirst\nfirst\nsecond"));
    CHECK(sel_lo() == 5 && sel_hi() == 10);

    /* horizontal scroll reveals caret on long lines and resets on short lines */
    char long_line[230];
    memcpy(long_line, "short line\n", 11);
    memset(long_line + 11, 'm', sizeof long_line - 12);
    long_line[sizeof long_line - 1] = '\0';
    set_text(long_line);
    move_to(buf_len, false);
    CHECK(scroll_x > 0.0f);
    move_to(5, false); /* jump back to short line -> scroll_x resets to 0 */
    CHECK(scroll_x == 0.0f);
    move_to(buf_len, false);
    CHECK(scroll_x > 0.0f);
    key_action(AME_KEY_HOME, false, false);
    CHECK(scroll_x == 0.0f);

    /* find bar: pre-fill from selection, case-insensitive next/prev wrap */
    set_text("Alpha beta alpha ALPHA");
    anchor = 0; caret = 5; /* select "Alpha" */
    key_action(AME_KEY_F, true, false);
    CHECK(find_open);
    CHECK(strcmp(find_query, "Alpha") == 0);
    CHECK(find_match_count == 3);
    CHECK(find_match_idx == 1);
    CHECK(sel_lo() == 0 && sel_hi() == 5);
    key_action(AME_KEY_RETURN, false, false); /* next -> 2/3 */
    CHECK(find_match_idx == 2 && sel_lo() == 11 && sel_hi() == 16);
    key_action(AME_KEY_F3, false, false); /* next -> 3/3 */
    CHECK(find_match_idx == 3 && sel_lo() == 17 && sel_hi() == 22);
    key_action(AME_KEY_RETURN, false, false); /* wrap -> 1/3 */
    CHECK(find_match_idx == 1 && sel_lo() == 0 && sel_hi() == 5);
    key_action(AME_KEY_RETURN, false, true); /* prev wrap -> 3/3 */
    CHECK(find_match_idx == 3 && sel_lo() == 17 && sel_hi() == 22);
    /* typing a non-matching char clears stale selection */
    key_action(AME_KEY_Z, false, false);
    CHECK(find_match_count == 0 && !has_sel());
    close_find();
    CHECK(!find_open);

    /* find bar Ctrl+V pastes first line of clipboard and searches */
    set_text("hello world");
    anchor = 6; caret = 11; /* "world" */
    copy_sel();
    caret = anchor = 0;
    open_find();
    find_len = 0;
    find_query[0] = '\0';
    key_action(AME_KEY_V, true, false);
    CHECK(strcmp(find_query, "world") == 0);
    CHECK(find_match_count == 1 && sel_lo() == 6 && sel_hi() == 11);
    close_find();

    /* matching brackets: nested pairs, before/after caret, unmatched -> -1 */
    {
        const char *code = "f(a[0], {1, (2)})";
        int clen = (int)strlen(code), a = -1, b = -1;
        find_matching_bracket(code, clen, 1, &a, &b); /* at '(' */
        CHECK(a == 1 && b == 16);
        find_matching_bracket(code, clen, 17, &a, &b); /* just after ')' */
        CHECK(a == 16 && b == 1);
        find_matching_bracket(code, clen, 8, &a, &b); /* at '{' */
        CHECK(a == 8 && b == 15);
        find_matching_bracket(code, clen, 3, &a, &b); /* at '[' */
        CHECK(a == 3 && b == 5);
        find_matching_bracket("([)", 3, 0, &a, &b); /* cross-nested */
        CHECK(a == -1 && b == -1);
        find_matching_bracket("((a)", 4, 0, &a, &b); /* unclosed '(' */
        CHECK(a == -1 && b == -1);
    }

    /* per-line limit refuses the insert and leaves the text alone */
    set_text("");
    for (int i = 0; i < LINE_MAX_BYTES; i++)
        type_str("x");
    CHECK(buf_len == LINE_MAX_BYTES);
    type_str("y");
    CHECK(buf_len == LINE_MAX_BYTES);
    CHECK(strcmp(msg, "line is full") == 0);

    /* Failed replacement is atomic: selection, text and undo stay intact. */
    set_text("");
    for (int i = 0; i < LINE_MAX_BYTES; i++)
        type_str("x");
    caret = 1; anchor = 0;
    int old_undo = undo_available();
    insert_text("yy", 2, K_EDIT);
    CHECK(buf_len == LINE_MAX_BYTES && caret == 1 && anchor == 0);
    CHECK(undo_available() == old_undo);

    /* Removing a newline cannot create an over-limit line. */
    char long_lines[LINE_MAX_BYTES * 2 + 2];
    memset(long_lines, 'a', LINE_MAX_BYTES);
    long_lines[LINE_MAX_BYTES] = '\n';
    memset(long_lines + LINE_MAX_BYTES + 1, 'b', LINE_MAX_BYTES);
    long_lines[sizeof long_lines - 1] = '\0';
    set_text(long_lines);
    caret = anchor = LINE_MAX_BYTES;
    delete_op(true, false);
    CHECK(text_is(long_lines));
    CHECK(caret == LINE_MAX_BYTES);

    /* Indenting an almost-full document must not overrun the scratch buffer. */
    static char many_lines[BUF_CAP];
    int pos = 0;
    for (int line = 0; line < MAX_LINES; line++) {
        for (int j = 0; j < 62; j++) many_lines[pos++] = 'a';
        if (line + 1 < MAX_LINES) many_lines[pos++] = '\n';
    }
    many_lines[pos] = '\0';
    set_text(many_lines);
    anchor = 0; caret = buf_len;
    indent_lines(false);
    CHECK(text_is(many_lines));
    CHECK(strcmp(msg, "buffer is full") == 0);

    /* select all + cut + paste round-trips through the clipboard */
    set_text("hello world");
    key_action(AME_KEY_A, true, false);
    key_action(AME_KEY_X, true, false);
    CHECK(text_is(""));
    key_action(AME_KEY_V, true, false);
    CHECK(text_is("hello world"));

    /* save then load: CRLF is normalised to LF, and undoing back to saved
     * state clears modified. */
    snprintf(file_name, sizeof file_name, "%s", "text_pad_logic_tmp.txt");
    set_text("line one\nline two");
    save_file();
    CHECK(!modified);
    type_str("!");
    CHECK(modified);
    undo_pop();
    CHECK(text_is("line one\nline two"));
    CHECK(!modified);

    FILE *f = ame_fs_fopen(file_name, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs("crlf\r\nfile", f);
        fclose(f);
    }
    CHECK(load_file());
    CHECK(text_is("crlf\nfile"));

    /* Oversize and binary files are rejected without replacing the buffer. */
    f = ame_fs_fopen(file_name, "wb");
    CHECK(f != NULL);
    if (f) {
        for (int i = 0; i < LINE_MAX_BYTES + 1; i++) fputc('x', f);
        fclose(f);
        CHECK(!load_file());
        CHECK(text_is("crlf\nfile"));
    }
    f = ame_fs_fopen(file_name, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs("abc", f); fputc(0, f); fputs("def", f);
        fclose(f);
        CHECK(!load_file());
        CHECK(text_is("crlf\nfile"));
    }
    char wp[1024];
    if (ame_fs_write_path(file_name, wp, sizeof wp))
        remove(wp);

    /* ---- part 2: engine input path (keys and mouse through app_fixed) ----- */
    input_setup();

    /* typing: each key is one press; shift gives capitals */
    set_text("");
    press_key(AME_KEY_H);
    press_key(AME_KEY_I);
    CHECK(text_is("hi"));
    in_on_key(AME_KEY_LSHIFT, true);
    press_key(AME_KEY_A);
    in_on_key(AME_KEY_LSHIFT, false);
    tick();
    CHECK(text_is("hiA"));

    /* ESC closes find bar without exiting; ESC on clean doc exits */
    in_on_key(AME_KEY_LCTRL, true);
    press_key(AME_KEY_F);
    in_on_key(AME_KEY_LCTRL, false);
    tick();
    CHECK(find_open);
    CHECK(press_key(AME_KEY_ESCAPE) == 0);
    CHECK(!find_open);

    /* a held key auto-repeats after REPEAT_DELAY steps */
    set_text("");
    in_on_key(AME_KEY_B, true);
    for (int i = 0; i < REPEAT_DELAY + 2 * REPEAT_RATE + 1; i++)
        tick();
    in_on_key(AME_KEY_B, false);
    tick();
    CHECK(buf_len == 3); /* first press at step 1, repeats at 435 and 470 */

    /* one-shot Ctrl+D does NOT auto-repeat when held past REPEAT_DELAY */
    set_text("solo");
    in_on_key(AME_KEY_LCTRL, true);
    in_on_key(AME_KEY_D, true);
    for (int i = 0; i < REPEAT_DELAY + 2 * REPEAT_RATE + 1; i++)
        tick();
    in_on_key(AME_KEY_D, false);
    in_on_key(AME_KEY_LCTRL, false);
    tick();
    CHECK(text_is("solo\nsolo"));

    /* mouse: click at the end of line 2 puts the caret at the end of the text */
    set_text("hello\nworld");
    float lh = logic_geom.line_h;
    float y0 = PAD + 0.5f * lh;
    float y1 = PAD + 1.5f * lh;
    pointer(1200.0f, y1, true);
    pointer(1200.0f, y1, false);
    CHECK(caret == buf_len);
    CHECK(anchor == caret);

    /* mouse: click left of the text on line 1 puts the caret at its start */
    pointer(TEXT_X - 1.0f, y0, true);
    pointer(TEXT_X - 1.0f, y0, false);
    CHECK(caret == 0);

    /* mouse: a click just left of the glyph boundary lands before that glyph */
    set_text("hello\nworld");
    float xc = TEXT_X + logic_geom.lay[0].el[2].x + 1.0f;
    pointer(xc, y0, true);
    pointer(xc, y0, false);
    CHECK(caret == 2);

    /* mouse: double-click selects word; triple-click selects line */
    set_text("alpha beta gamma\nsecond");
    float xb = TEXT_X + logic_geom.lay[0].el[7].x + 1.0f; /* inside "beta" */
    pointer(xb, y0, true);
    pointer(xb, y0, false);
    pointer(xb, y0, true);
    pointer(xb, y0, false);
    CHECK(sel_lo() == 6 && sel_hi() == 10); /* "beta" */
    pointer(xb, y0, true);
    pointer(xb, y0, false);
    CHECK(sel_lo() == 0 && sel_hi() == 16); /* entire first line */

    /* mouse: press and drag selects from the press point to the drag point */
    set_text("hello\nworld");
    pointer(TEXT_X - 1.0f, y0, true);
    CHECK(caret == 0 && anchor == 0);
    pointer(1200.0f, y1, true); /* still held: drag */
    CHECK(sel_lo() == 0 && sel_hi() == buf_len);
    pointer(1200.0f, y1, false);
    CHECK(has_sel());

    /* resize observed atomically by logic thread (no race on dirty) */
    set_text("a\nb\nc\nd\ne\nf\ng\nh\ni\nj");
    scroll = 5;
    atomic_store(&g_view_h, 1200);
    tick();
    CHECK(logic_view_h == 1200);
    CHECK(scroll == 0); /* clamped because all 10 lines now fit */
    atomic_store(&g_view_h, VIEW_H);
    tick();

    /* vertical scrollbar click/drag scrolls without moving the caret */
    {
        char lines40[256];
        int p = 0;
        for (int i = 0; i < 40; i++) {
            lines40[p++] = 'a';
            if (i + 1 < 40)
                lines40[p++] = '\n';
        }
        lines40[p] = '\0';
        set_text(lines40);
        caret = anchor = 0;
        scroll = 0;
        float sb_x = (float)VIEW_W - 4.0f;
        pointer(sb_x, 500.0f, true);
        CHECK(scroll > 0);
        CHECK(caret == 0); /* caret untouched by scrollbar click */
        pointer(sb_x, 10.0f, true);
        CHECK(scroll == 0);
        pointer(sb_x, 10.0f, false);
    }

    /* Shift+wheel scrolls horizontally on a long line */
    {
        char wide[220];
        memset(wide, 'w', sizeof wide - 1);
        wide[sizeof wide - 1] = '\0';
        set_text(wide);
        caret = anchor = 0;
        scroll_x = 0.0f;
        in_on_key(AME_KEY_LSHIFT, true);
        in_on_wheel(-2.0f);
        tick();
        CHECK(scroll_x > 0.0f);
        in_on_wheel(4.0f);
        tick();
        CHECK(scroll_x == 0.0f);
        in_on_key(AME_KEY_LSHIFT, false);
        tick();
    }

    /* Enter over cross-line selection keeps surviving start line's indent */
    set_text("top\n    deep");
    anchor = 2; /* "to|p" on unindented line 1 */
    caret = 10; /* "    de|ep" on 4-space indented line 2 */
    newline();
    CHECK(text_is("to\nep"));

    /* clicking status bar and dragging into document does not select text */
    set_text("hello\nworld");
    caret = anchor = 0;
    pointer(200.0f, (float)VIEW_H - 10.0f, true);  /* press on status bar */
    pointer(200.0f, y0, true);                     /* drag up into document */
    CHECK(!has_sel() && caret == 0);
    pointer(200.0f, y0, false);

    /* dragging from document past bottom bar keeps updating selection */
    pointer(TEXT_X, y0, true);                     /* press at line 1 col 0 */
    pointer(1200.0f, (float)VIEW_H - 5.0f, true);  /* drag past status bar */
    CHECK(sel_lo() == 0 && sel_hi() == buf_len);
    pointer(1200.0f, (float)VIEW_H - 5.0f, false);

    /* double-click past EOL selects last word; on empty line stays collapsed */
    set_text("hello world\n\nnext");
    select_word_at(11); /* EOL of line 1 ('\n') */
    CHECK(sel_lo() == 6 && sel_hi() == 11); /* "world", not '\n' */
    select_word_at(12); /* empty line 2 */
    CHECK(!has_sel() && caret == 12);

    /* dragging past bottom edge of a long file auto-scrolls and extends sel */
    {
        char lines40[256];
        int p = 0;
        for (int i = 0; i < 40; i++) {
            lines40[p++] = 'a';
            if (i + 1 < 40)
                lines40[p++] = '\n';
        }
        lines40[p] = '\0';
        set_text(lines40);
        caret = anchor = 0;
        scroll = 0;
        pointer(TEXT_X, y0, true);
        pointer(TEXT_X, (float)VIEW_H - 4.0f, true);
        int sel_before = sel_hi();
        for (int i = 0; i < 200; i++)
            tick();
        CHECK(scroll > 0);
        CHECK(sel_hi() > sel_before);
        pointer(TEXT_X, (float)VIEW_H - 4.0f, false);
    }

    /* clicking top margin while scrolled lands on first visible line */
    {
        char lines40[256];
        int p = 0;
        for (int i = 0; i < 40; i++) {
            lines40[p++] = 'a';
            if (i + 1 < 40)
                lines40[p++] = '\n';
        }
        lines40[p] = '\0';
        set_text(lines40);
        scroll = 10;
        pointer(TEXT_X, 4.0f, true); /* inside top PAD margin */
        pointer(TEXT_X, 4.0f, false);
        CHECK(line_of_byte(&logic_geom, caret) == 10);
    }

    /* overlapping find matches keep find_match_idx consistent (never 0/N) */
    set_text("aaa");
    open_find();
    snprintf(find_query, sizeof find_query, "aa");
    find_len = 2;
    CHECK(find_jump(1, 0));
    CHECK(find_match_count == 1 && find_match_idx == 1 && sel_lo() == 0);
    CHECK(find_jump(1, sel_lo() + 1));
    CHECK(find_match_count == 1 && find_match_idx == 1 && sel_lo() == 0);
    set_text("aaaa");
    open_find();
    snprintf(find_query, sizeof find_query, "aa");
    find_len = 2;
    CHECK(find_jump(1, 0));
    CHECK(find_match_count == 2 && find_match_idx == 1 && sel_lo() == 0);
    CHECK(find_jump(1, sel_lo() + 1));
    CHECK(find_match_count == 2 && find_match_idx == 2 && sel_lo() == 2);
    CHECK(find_jump(-1, sel_lo() - 1));
    CHECK(find_match_count == 2 && find_match_idx == 1 && sel_lo() == 0);
    close_find();

    /* CLI argument file selection (overrides AME_PAD_FILE and default) */
    {
        char out[64];
        const char *av1[] = { "text_pad", "notes.txt" };
        test_argc = 2; test_argv = av1;
        CHECK(select_initial_file(ame_argc(), ame_argv, "env.txt", out, sizeof out));
        CHECK(strcmp(out, "notes.txt") == 0);

        const char *av_dash[] = { "text_pad", "--", "-weird.txt" };
        test_argc = 3; test_argv = av_dash;
        CHECK(select_initial_file(ame_argc(), ame_argv, "env.txt", out, sizeof out));
        CHECK(strcmp(out, "-weird.txt") == 0);

        const char *av_none[] = { "text_pad" };
        test_argc = 1; test_argv = av_none;
        CHECK(select_initial_file(ame_argc(), ame_argv, "env.txt", out, sizeof out));
        CHECK(strcmp(out, "env.txt") == 0);
        CHECK(select_initial_file(ame_argc(), ame_argv, NULL, out, sizeof out));
        CHECK(strcmp(out, "pad.txt") == 0);

        const char *av_help[] = { "text_pad", "--help" };
        test_argc = 2; test_argv = av_help;
        CHECK(!select_initial_file(ame_argc(), ame_argv, NULL, out, sizeof out));

        const char *av_bad[] = { "text_pad", "--bogus" };
        test_argc = 2; test_argv = av_bad;
        CHECK(!select_initial_file(ame_argc(), ame_argv, NULL, out, sizeof out));

        const char *av_two[] = { "text_pad", "a.txt", "b.txt" };
        test_argc = 3; test_argv = av_two;
        CHECK(!select_initial_file(ame_argc(), ame_argv, NULL, out, sizeof out));
        test_argc = 0; test_argv = NULL;
    }

    /* Ctrl+Q exit (clean, unsaved confirmation, one-shot hold, find-open, force) */
    input_setup();
    set_text("clean");
    test_quit_requests = 0;
    in_on_key(AME_KEY_LCTRL, true);
    in_on_key(AME_KEY_Q, true);
    CHECK(tick() == 1);
    CHECK(test_quit_requests == 1);
    in_on_key(AME_KEY_Q, false);
    in_on_key(AME_KEY_LCTRL, false);
    tick();

    /* Ctrl+Q with unsaved changes arms on first press, does not auto-repeat */
    input_setup();
    set_text("dirty");
    type_str("!");
    CHECK(modified);
    test_quit_requests = 0;
    in_on_key(AME_KEY_LCTRL, true);
    in_on_key(AME_KEY_Q, true);
    CHECK(tick() == 0);
    CHECK(quit_armed && !quit_requested && test_quit_requests == 0);
    for (int i = 0; i < REPEAT_DELAY + REPEAT_RATE * 3; i++)
        CHECK(tick() == 0);
    in_on_key(AME_KEY_Q, false);
    tick();
    /* second Ctrl+Q confirms exit */
    in_on_key(AME_KEY_Q, true);
    CHECK(tick() == 1);
    CHECK(test_quit_requests == 1);
    in_on_key(AME_KEY_Q, false);
    in_on_key(AME_KEY_LCTRL, false);
    tick();

    /* Ctrl+Q exits even while the Find bar is open; Ctrl+Shift+Q forces exit */
    input_setup();
    set_text("abc");
    type_str("d");
    open_find();
    test_quit_requests = 0;
    in_on_key(AME_KEY_LCTRL, true);
    in_on_key(AME_KEY_LSHIFT, true);
    in_on_key(AME_KEY_Q, true);
    CHECK(tick() == 1);
    CHECK(test_quit_requests == 1);
    in_on_key(AME_KEY_Q, false);
    in_on_key(AME_KEY_LSHIFT, false);
    in_on_key(AME_KEY_LCTRL, false);
    tick();

    /* clickable status-bar Save and Exit buttons */
    {
        char tmp_btn_path[128];
        snprintf(tmp_btn_path, sizeof tmp_btn_path, "text_pad_btn_test.txt");
        input_setup();
        set_text("hello");
        snprintf(file_name, sizeof file_name, "%s", tmp_btn_path);
        type_str(" world");
        CHECK(modified);

        pad_btn_rect save_btn, exit_btn;
        status_button_rects((float)VIEW_W, (float)VIEW_H,
                            logic_geom.line_h, logic_face, quit_armed,
                            &save_btn, &exit_btn, &logic_btn_lay);
        /* click Exit once while modified -> arms quit_armed without exiting */
        test_quit_requests = 0;
        pointer(exit_btn.x + 0.5f * exit_btn.w, exit_btn.y + 0.5f * exit_btn.h, true);
        pointer(exit_btn.x + 0.5f * exit_btn.w, exit_btn.y + 0.5f * exit_btn.h, false);
        CHECK(quit_armed && !quit_requested && test_quit_requests == 0);

        /* click Save -> saves file and clears modified + quit_armed */
        status_button_rects((float)VIEW_W, (float)VIEW_H,
                            logic_geom.line_h, logic_face, quit_armed,
                            &save_btn, &exit_btn, &logic_btn_lay);
        pointer(save_btn.x + 0.5f * save_btn.w, save_btn.y + 0.5f * save_btn.h, true);
        pointer(save_btn.x + 0.5f * save_btn.w, save_btn.y + 0.5f * save_btn.h, false);
        CHECK(!modified && !quit_armed);

        /* click Exit now that buffer is saved -> exits immediately */
        status_button_rects((float)VIEW_W, (float)VIEW_H,
                            logic_geom.line_h, logic_face, quit_armed,
                            &save_btn, &exit_btn, &logic_btn_lay);
        in_on_mouse_move(exit_btn.x + 0.5f * exit_btn.w,
                         exit_btn.y + 0.5f * exit_btn.h);
        in_on_mouse_button(AME_BTN_LEFT, true);
        CHECK(tick() == 1);
        CHECK(test_quit_requests == 1);
        in_on_mouse_button(AME_BTN_LEFT, false);
        tick();
        remove(tmp_btn_path);
    }

    /* drag-and-drop file via AME_EV_DROP_FILE */
    {
        const char *drop_a = "text_pad_drop_a.txt";
        FILE *f = ame_fs_fopen(drop_a, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("dropped content", f);
            fclose(f);
        }
        input_setup();
        set_text("original");
        ame_ev ev = { .kind = AME_EV_DROP_FILE, .path = drop_a };
        CHECK(app_event(&ev) == 1);
        CHECK(tick() == 0);
        CHECK(text_is("dropped content"));
        CHECK(strcmp(file_name, drop_a) == 0);

        /* dropping over modified doc warns first, opens on second drop */
        type_str("!");
        CHECK(modified);
        CHECK(app_event(&ev) == 1);
        CHECK(tick() == 0);
        CHECK(text_is("!dropped content")); /* untouched on first drop */
        CHECK(app_event(&ev) == 1);
        CHECK(tick() == 0);
        CHECK(text_is("dropped content")); /* opened on second drop */
        remove(drop_a);
    }

    /* layout_fitted guarantees status text never overflows into buttons */
    {
        ame_text_layout fit = { 0 };
        layout_fitted("very_long_directory_name/another_long_segment/example_file.txt *   Ln 12/40, Col 5",
                      240.0f, AME_FONT_PIXEL, &fit);
        CHECK(fit.w <= 240.0f && fit.w > 0.0f);
        layout_fitted("short", 240.0f, AME_FONT_PIXEL, &fit);
        CHECK(fit.w <= 240.0f && fit.w > 0.0f);
    }

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("text_pad logic + input path: all checks passed\n");
    return 0;
}
