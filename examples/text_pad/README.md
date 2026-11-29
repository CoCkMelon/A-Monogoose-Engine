# Text pad

A multiline text editor example using the engine's public camera, rendering,
text, input and filesystem APIs. The logic and render threads exchange a
snapshot; text layout is performed independently on each thread.

## Build and run

From the repository root, initialize the submodule and follow the dependencies
and compiler requirements in `docs/build.txt` (C23, SDL3 and FreeType):

```sh
git submodule update --init
cmake -S . -B build
cmake --build build --target text_pad text_pad_logic_test
ctest --test-dir build -R '^text_pad_logic$' --output-on-failure
./build/examples/text_pad/text_pad
```

Set `AME_PAD_FILE` to choose a file, e.g. `AME_PAD_FILE=/tmp/notes.txt
./build/examples/text_pad/text_pad`. The default is `pad.txt`. Relative files
are read from the working directory first, then the engine preference directory;
relative saves go to the preference directory, which may be a different path.
Use an absolute path to read and save the same file. The status bar displays
the destination after saving.

## Controls

Type, Enter, Backspace, Delete; click or drag to select; scroll with the wheel.
Arrow keys, Home, End, Page Up/Down move the caret; Shift extends selection.
Ctrl+Left/Right and Ctrl+Backspace/Delete move or delete by word. Ctrl+Home/End
move to document boundaries. Tab inserts four spaces; Tab/Shift+Tab over lines
indent/unindent. Ctrl+A selects all, Ctrl+C/X/V use an **in-app** clipboard,
Ctrl+Z undoes, and Ctrl+S saves. Escape quits; press twice if there are unsaved
changes.

The engine input API here maps raw keys to US-layout ASCII, not system text
input; the clipboard is not shared with other applications. Files are limited
to 512 lines, 400 bytes per line and less than 32767 bytes total. Loading an
unsupported file fails instead of opening a truncated copy. CR characters are
removed when loading (so CRLF becomes LF). The editor is a small example, not
a replacement for a production editor; save a backup of important files.
