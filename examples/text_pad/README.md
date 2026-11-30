# Text pad

A multiline text editor example using the engine's public camera, rendering,
text, input and filesystem APIs. The logic and render threads exchange a
seqlock snapshot; text layout is performed independently on each thread, and
rendering uses two passes on the shared batch (document pass + UI chrome pass)
so horizontally scrolled text clips cleanly behind the gutter and scrollbar.

## Build and run

From the repository root, initialize the submodule and follow the dependencies
and compiler requirements in `docs/build.txt` (C23, SDL3 and FreeType):

```sh
git submodule update --init
cmake -S . -B build
cmake --build build --target text_pad text_pad_logic_test
ctest --test-dir build -R '^text_pad_logic$' --output-on-failure
./build/examples/text_pad/text_pad /tmp/notes.txt
```

Pass the file to edit as a command-line argument (e.g. `./text_pad notes.txt`,
or `./text_pad -- -odd.txt` for names starting with `-`). If omitted,
`AME_PAD_FILE` is used, falling back to `pad.txt`. You can also drag and drop a
text file onto the window to open it. Relative files are read from the working
directory first, then the engine preference directory; relative saves go to the
preference directory, which may be a different path. Use an absolute path to
read and save the same file. The status bar displays the destination after
saving.

## Controls

Type, Enter (keeps leading indentation), Backspace, Delete; click to place
caret, double-click to select a word, triple-click to select a line, drag to
select, drag the vertical scrollbar or scroll with the wheel (Shift+wheel
scrolls horizontally), or drag-and-drop a file onto the window. Long lines
scroll horizontally to keep the caret in view, and matching brackets (`()`,
`[]`, `{}`) highlight next to the caret.

- Arrow keys, Home, End, Page Up/Down move the caret; Shift extends selection.
- Ctrl+Left/Right and Ctrl+Backspace/Delete move or delete by word (UTF-8 safe).
- Ctrl+Home/End move to document boundaries.
- Tab inserts four spaces; Tab/Shift+Tab over selected lines indent/unindent.
- Ctrl+A selects all, Ctrl+C/X/V use an **in-app** clipboard, Ctrl+D duplicates
  the current line or selection.
- Ctrl+Z undoes, Ctrl+Y / Ctrl+Shift+Z redoes (returning to the last saved
  state clears the modified indicator).
- Ctrl+F opens the case-insensitive find bar (pre-filled from a single-line
  selection): Enter / F3 jumps to the next match, Shift+Enter / Shift+F3 jumps
  to the previous match, Escape closes the find bar.
- Ctrl+S (or clicking **Ctrl+S Save** on the status bar) saves. F2 toggles
  between the pixel (Unifont) and smooth (DejaVuSans) baked font faces.
- Ctrl+Q, Escape (when the find bar is closed), or clicking **Ctrl+Q Exit** on
  the status bar exits; if there are unsaved changes, the first press/click
  asks for confirmation and the second exits (Ctrl+Shift+Q exits immediately).

The engine input API here maps raw keys to US-layout ASCII, not system text
input; the clipboard is not shared with other applications. Files are limited
to 512 lines, 400 bytes per line and less than 32767 bytes total. Loading an
unsupported file fails instead of opening a truncated copy. CR characters are
removed when loading (so CRLF becomes LF). The editor is a small example, not
a replacement for a production editor; save a backup of important files.
