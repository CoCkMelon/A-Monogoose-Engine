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
