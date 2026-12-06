Browser filesystem probe

The IDBFS check is a browser test, not a Node.js or native ctest. Build with an
Emscripten SDK and serve the resulting files over HTTP from a secure context
(localhost works). For example, from the repository root:

  mkdir -p /tmp/ame-fs-web-test
  emcc -std=c23 -Wall -Wextra -Werror -Iinclude src/fs.c \
    tests/web/test_fs_idbfs.c -lidbfs.js \
    --pre-js tests/web/test_fs_idbfs_pre.js -sASSERTIONS=1 \
    -o /tmp/ame-fs-web-test/index.html
  python3 -m http.server --directory /tmp/ame-fs-web-test 8765

Open http://localhost:8765/index.html in a fresh browser profile. It mounts
and populates IDBFS, tests missing mount, injected sync failure and concurrent
sync refusal, writes/replaces a file, synchronizes, then reloads the page and
reads it after a new populate. The page title must become PASS IDBFS reload;
FAIL/PRELOAD_ERROR or a page that never completes is not a pass. Browser
storage, profile lifetime and the host's persistence policy still matter.

A no-IDBFS build must fail the sync callback instead of reporting a false
success; the following separate check runs without a browser:

  emcc -std=c23 -Wall -Wextra -Werror -Iinclude src/fs.c \
    tests/web/test_fs_no_idbfs.c -sENVIRONMENT=node -sSINGLE_FILE=1 \
    -o /tmp/ame-fs-web-test/no-idbfs.js
  node /tmp/ame-fs-web-test/no-idbfs.js

Settings in-memory profile export also runs in WebAssembly under Node, in
addition to native 2D/3D tests (this does not exercise browser storage):

  emcc -std=c23 -Wall -Wextra -Werror -Iinclude src/fs.c src/error.c \
    src/settings.c src/internal/toml_private.c tests/test_settings_export.c \
    -sENVIRONMENT=node -sSINGLE_FILE=1 -o /tmp/settings-export.js
  node /tmp/settings-export.js

Settings persistence browser probe (requires the settings + fs increments):

  emcc -std=c23 -Wall -Wextra -Werror -Iinclude src/fs.c src/error.c \
    src/settings.c src/internal/toml_private.c tests/web/test_settings_idbfs.c \
    -lidbfs.js --pre-js tests/web/test_fs_idbfs_pre.js -sASSERTIONS=1 \
    -o /tmp/ame-fs-web-test/index.html

Serve as above with a fresh profile. The required title is PASS settings IDBFS
reload. It mounts/populates, writes the applied settings through pref-path,
checks injected sync failure, performs a real successful sync, reloads,
populates, constructs a fresh settings object, loads and applies the values.
A pre-existing legacy .tmp remains intact across this write and reload.
A successful virtual write before the real sync is not persistence proof.

Game-save browser probe (requires the save, parser and fs increments):

  emcc -std=c23 -Wall -Wextra -Werror -Iinclude src/fs.c src/error.c \
    src/save.c src/internal/toml_private.c tests/web/test_save_idbfs.c \
    -lidbfs.js --pre-js tests/web/test_fs_idbfs_pre.js -sASSERTIONS=1 \
    -o /tmp/ame-fs-web-test/index.html

Serve as above with a fresh browser profile. The required title is PASS save
IDBFS reload. After mount/population it writes representative app-owned state,
syncs, reloads, repopulates and checks the restored fields and an untouched
legacy .tmp. It is a manual
browser probe, not an automated CTest or a power-loss durability guarantee.

Web drop-coordinate probe (#208 section 4) - the web bootstrap's dropped
file position must reach the game in WINDOW PIXELS. SDL reports it in
CSS pixels, and the mouse positions were scaled while the drop was not,
so on a 2x display the game was told half the truth. The web bootstrap is
Emscripten-only, so this probe is built with emcc and run under Node:

  sh tests/web/build_drop_scale_test.sh /tmp/ame-drop-scale-web
  node /tmp/ame-drop-scale-web/drop-scale-web.js

It exits non-zero on failure. The probe INCLUDES src/app_web.c, so it
drives the real handler with a real SDL event and reads the real ame_ev
the game would have received; the game's event hook is captured from a
second translation unit (tests/drop_event_hook.c), because the bootstrap
defines a weak app_event and a strong one in the same TU would collide.
The desktop path has its own suite (tests/test_drop_scale.c) that drives
src/app_sdl.c the same way.

Biscuit adapter browser probe (render/audio are stubbed; this is NOT the full
Biscuit web app):

  emcc -std=c23 -Wall -Wextra -Werror -ffp-contract=off -DAME_2D=1 \
    -Iinclude -Iexamples/biscuit \
    src/fs.c src/error.c src/save.c src/internal/toml_private.c \
    src/mesh.c src/obj.c src/prefab.c \
    examples/biscuit/save_game.c examples/biscuit/abilities.c \
    examples/biscuit/dialogue_manager.c examples/biscuit/gameplay.c \
    examples/biscuit/level_gen.c examples/biscuit/phys_geo.c \
    examples/biscuit/physics.c examples/biscuit/triggers.c \
    examples/biscuit/entities/car.c examples/biscuit/entities/human.c \
    tests/web/test_biscuit_save_idbfs.c -lidbfs.js \
    --pre-js tests/web/test_fs_idbfs_pre.js -sASSERTIONS=1 \
    -o /tmp/ame-fs-web-test/index.html

Serve as above with a fresh browser profile. The title must be PASS Biscuit
IDBFS reload. It collects real sim pickups, reaches a checkpoint, saves, syncs,
reloads, rebuilds the baked course and checks durable fields. It then checks
that out-of-range and non-finite fuel values reject without committing or
modifying the virtual file, and that an unknown pickup field also rejects.
Those invalid fixtures are not synced and reloaded; the checks run in memory. This manual adapter harness supplies its own IDBFS lifecycle; it does not
test the full app F6 guard.

Biscuit debug-watch setting adapter browser probe (not the full web app):

  emcc -std=c23 -Wall -Wextra -Werror -Iinclude -Iexamples/biscuit \
    src/fs.c src/error.c src/settings.c src/internal/toml_private.c \
    examples/biscuit/watch_settings.c tests/web/test_biscuit_watch_idbfs.c \
    -lidbfs.js --pre-js tests/web/test_fs_idbfs_pre.js -sASSERTIONS=1 \
    -o /tmp/ame-fs-web-test/index.html

Serve with a fresh browser profile. Required title: PASS Biscuit watch IDBFS
reload. It mounts/populates, loads defaults, toggles, saves, syncs, reloads,
repopulates and restores. This harness supplies its own lifecycle wiring; it does not test the full app.


Full Biscuit browser app integration probe (separate from adapter tests)

Requires emsdk with the SDL3 port, node, Python 3, Chromium and a compatible
chromedriver. The test intentionally corrupts storage. Build the instrumented
bundle ONLY into a disposable directory and never deploy it or use it with
player storage. From the repository root:

  sh tests/web/build_biscuit_full.sh /tmp/ame-biscuit-web --instrument
  python3 tests/web/run_biscuit_full_browser.py /tmp/ame-biscuit-web

The runner starts local HTTP and ChromeDriver servers on ephemeral ports,
creates a fresh headless browser session for each probe, and cleans them up.
It exits nonzero on failure. The full persistence probe checks synchronized
reload, injected sync failure and retry, beforeunload dirty warning,
serialization, Web Locks, failed population and unknown-file protection.
The reset probe checks that an unsaved reset does not persist, explicit save
does persist, and an unknown field disables saving without altering the file.
The profile probe uses the real file picker input and download on a disposable
browser profile. It checks strict rejection, the bounded import queue, explicit
save/reload, protected files and preservation of sync warnings. All three
probes run in the web CI job. The runner also has a negative-control
check (`python3 tests/web/test_biscuit_runner.py`) ensuring a timeout after an
earlier passing probe fails the run. A production build excludes --instrument
and the test hooks; the normal site build remains web/build.sh. Browsers may
evict storage and do not guarantee power-loss durability; export/backups and
storage permissions remain user responsibilities.
