/* text_pad logic tests: drive the editor's edit, navigation, indent, undo,
 * limit and file functions directly (no window, no GL, no input timing). */
#include "pad_app.c"

#include <stdio.h>

static int failures;

/* the SDL bootstrap provides the clock; the test has no window */
double ame_time_seconds(void) { return 0.0; }

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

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

int main(void) {
    /* typing and caret */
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

    /* select all + cut + paste round-trips through the clipboard */
    set_text("hello world");
    key_action(AME_KEY_A, true, false);
    key_action(AME_KEY_X, true, false);
    CHECK(text_is(""));
    key_action(AME_KEY_V, true, false);
    CHECK(text_is("hello world"));

    /* save then load: CRLF is normalised to LF */
    snprintf(file_name, sizeof file_name, "%s", "/tmp/text_pad_test.txt");
    set_text("line one\nline two");
    save_file();
    CHECK(!modified);
    FILE *f = fopen(file_name, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs("crlf\r\nfile", f);
        fclose(f);
    }
    load_file();
    CHECK(text_is("crlf\nfile"));
    remove(file_name);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("text_pad logic: all checks passed\n");
    return 0;
}
