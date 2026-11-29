S5 (MEASURE, issue #4) WP1a — Assimp glTF fidelity spike
=======================================================

Four files, and none of them is engine code:

  mk_fixture.py      builds the fixture in headless Blender AND dumps
                     Blender's own view of the same data as JSON, in the same
                     run. The JSON is the ground truth.
  fixture.glb        the export (5916 bytes), committed.
  fidelity_probe.c   throwaway Assimp reader; prints what Assimp sees, as JSON.
                     Built only when libassimp is found (tools/CMakeLists.txt),
                     never linked into the engine.
  compare.py         numeric compare of the two JSONs -> one table, one verdict
                     per property. The verdicts are computed, not asserted.
  motion_check.py    the interpolation question: does the BEZIER -> LINEAR
                     change move anything? Answered by comparing Assimp's
                     linear key interpolation against Blender's sub-frame
                     evaluation at 19 points, with a LINEAR-authored control
                     run to attribute the difference.

REPRODUCE
  Blender is not a system package in every sandbox. bpy on PyPI works:
    pip install bpy            (Blender 5.3.0, no display needed)
  and if libxkbcommon.so.0 is missing, the .deb can be unpacked without root:
    dpkg-deb -x libxkbcommon0_*.deb /tmp/kb && \
      LD_LIBRARY_PATH=/tmp/kb/usr/lib/x86_64-linux-gnu python3 ...

    python3 tools/fidelity/mk_fixture.py -- /tmp/fx
    python3 tools/fidelity/mk_fixture.py -- /tmp/fx_lin --linear   # control
    gcc -std=c11 -I/usr/include tools/fidelity/fidelity_probe.c \
        -o /tmp/probe -lassimp
    /tmp/probe /tmp/fx/fixture.glb > /tmp/fx/assimp_truth.json
    python3 tools/fidelity/compare.py /tmp/fx/blender_truth.json \
            /tmp/fx/assimp_truth.json
    python3 tools/fidelity/motion_check.py /tmp/fx/blender_truth.json \
            /tmp/fx/assimp_truth.json

TRAPS THIS FIXTURE ALREADY HIT, so the S6 baker does not have to
  * Action.fcurves DOES NOT EXIST in Blender 4.4+. It is
    action.layers[*].strips[*].channelbags[*].fcurves. The helper
    action_fcurves() in mk_fixture.py handles both.
  * Assimp's aiBone has NO parent field. The hierarchy lives in the node tree
    and must be walked separately; aiBone only gives you an unordered list.
  * Assimp emits a channel for EVERY bone, including bones with no keys
    (they get 2 rest-value keys). A "channels == animated bones" assumption
    is wrong.
  * The glTF skinning product is globalTransform(joint) * inverseBindMatrix,
    NOT the inverse. Getting the order backwards yields -2x the rest
    translation and looks like a fidelity failure.
  * aiMatrix4x4 layout depends on the ABI the library was built with
    (ai_real is float in the stock Debian build, double if
    ASSIMP_DOUBLE_PRECISION). Compiling against headers from a different
    Assimp version than the .so silently misreads every matrix - ASan caught
    this as a heap-buffer-overflow at the last element.
