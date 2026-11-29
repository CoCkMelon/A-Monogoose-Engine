/* text_pad logic tests.
 *
 * Part 1 drives the editor's edit, navigation, indent, undo, limit and file
 * functions directly. Part 2 drives the engine input path: key and mouse
 * state goes in through in_on_key / in_on_mouse_move / in_on_mouse_button,
 * then in_begin_step, then app_fixed, exactly as the SDL bootstrap does each
 * fixed step. No window, no GL, no compositor. */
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

/* the SDL bootstrap provides the clock; the test has no window */
double ame_time_seconds(void) { return 0.0; }

static void set_text(const char *s) {
    snprintf(buf, sizeof buf, "%s", s);
    buf_len = (int)strlen(buf);
    caret = anchor = buf_len;
    undo_n = 0;
    last_kind = K_NONE;
    msg[0] = '\0';
    geom_rebuild(&logic_geom, buf, buf_len);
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
static void tick(void) {
    in_begin_step();
    app_fixed(0.001f);
}

/* press and release a key across two steps */
static void press_key(int k) {
    in_on_key(k, true);
    tick();
    in_on_key(k, false);
    tick();
}

/* move the pointer, set the left button, and step once */
static void pointer(float x, float y, bool down) {
    in_on_mouse_move(x, y);
    in_on_mouse_button(AME_BTN_LEFT, down);
    tick();
}

static void input_setup(void) {
    in_reset();
    in_bind_button(AME_ACT_CONFIRM, AME_BTN_LEFT);
}

int main(void) {
    /* ---- part 1: editing logic ---------------------------------------------- */
    set_text("");
    type_str("hello");
    CHECK(text_is("hello"));
    CHECK(caret == 5);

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

    /* undo groups typing into one step */
    set_text("");
    type_str("abc");
    undo_pop();
    CHECK(text_is(""));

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

    /* Tab on one line without selection inserts spaces */
    set_text("");
    key_action(AME_KEY_TAB, false, false);
    CHECK(text_is("    "));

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
    int old_undo_n = undo_n;
    insert_text("yy", 2, K_EDIT);
    CHECK(buf_len == LINE_MAX_BYTES && caret == 1 && anchor == 0);
    CHECK(undo_n == old_undo_n);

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

    /* save then load: CRLF is normalised to LF. ame_fs writes under the pref
     * dir, so the fixture and the cleanup go through the same ame_fs path. */
    snprintf(file_name, sizeof file_name, "%s", "text_pad_logic_tmp.txt");
    set_text("line one\nline two");
    save_file();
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

    /* a held key auto-repeats after REPEAT_DELAY steps */
    set_text("");
    in_on_key(AME_KEY_B, true);
    for (int i = 0; i < REPEAT_DELAY + 2 * REPEAT_RATE + 1; i++)
        tick();
    in_on_key(AME_KEY_B, false);
    tick();
    CHECK(buf_len == 3); /* first press at step 1, repeats at 435 and 470 */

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

    /* mouse: press and drag selects from the press point to the drag point */
    set_text("hello\nworld");
    pointer(TEXT_X - 1.0f, y0, true);
    CHECK(caret == 0 && anchor == 0);
    pointer(1200.0f, y1, true); /* still held: drag */
    CHECK(sel_lo() == 0 && sel_hi() == buf_len);
    pointer(1200.0f, y1, false);
    CHECK(has_sel());

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("text_pad logic + input path: all checks passed\n");
    return 0;
}
