STANDALONE PROBES
=================

Four standalone probes. None is part of the build; they are here so the claims
in the documents they serve can be re-run rather than believed. Three serve
docs/compute.txt; the fourth serves docs/audio_backend.txt and the vendor
patch recorded in external/miniaudio/AME-VENDOR.txt.

compute_probe.c
  Asks a real GL context what it actually is, using the SAME SDL attributes
  the engine sets (3.3 core), then tries to compile a #version 430 compute
  shader and to create a 4.3 core context.
  Build: gcc compute_probe.c -o cp $(pkg-config --cflags --libs sdl3) -lGLESv2
  Run:   SDL_VIDEODRIVER=offscreen LIBGL_ALWAYS_SOFTWARE=1 ./cp
  Measured on Mesa 25.0.7 / llvmpipe: a 3.3 request yields a 4.5 core
  context and compute COMPILES. A GL version request is a minimum, not an
  exact match - which is why docs/compute.txt no longer calls the context a
  blocker on desktop.

imul_probe.c
  Measures what imulExtended does on the driver actually in front of you,
  because the exact 64-bit rotation in shaders/geom_expand.comp is built on
  it. Part A compares imulExtended's high and low words against int64_t for
  18 operand pairs, and compares the ROTATION the kernel performs (the
  16.16 multiply, the sum, and the shift) against an int64_t reference.
  Part B does the same for constant-folded operands, because a compiler is
  free to fold imulExtended differently from how it evaluates it at
  runtime.
  Build: gcc -std=c2x -O1 -Wall -Wextra imul_probe.c -o ip -lEGL -lGL
  Run:   ./ip
  Measured on Mesa 25.0.7 / llvmpipe, GLSL 4.50: 0 of 18 part-A cases and
  0 of 16 part-B cases disagree with int64_t, and glGetError after the
  dispatch is 0. The high word is the sign-extended one and the low word
  is the low 32 bits, so (int64)msb * 2^32 + lsb is the exact product.
  A software rasteriser is a measurement of the ARITHMETIC, not of any
  particular GPU's behaviour; the point of the probe is that the answer
  does not depend on the driver.

transform_bench.c
  Reproduces the per-vertex CPU transform from src/render.c:3219-3245
  arithmetic-for-arithmetic and times it across batch sizes.
  Build: gcc -O2 transform_bench.c -o tb -lm
  Measured: 46.5 us/frame at 1k quads, 3.79 ms at 100k. The engine default
  .max_quads is 8192, i.e. roughly a third of a millisecond - so the CPU
  transform loop is not a bottleneck at the sizes this engine is built for.

ma_uninit_window_probe.c (+ .sh driver)
  Answers "is the #247 vendor guard load-bearing, or decoration?" without
  measuring a rate. external/miniaudio/miniaudio.h carries one local patch:
  the NULL guard on ma_device_op_do_uninit() in ma_audio_thread's epilogue,
  defending a check-then-act window in ma_device_uninit() - the device status
  is set to uninitialized BEFORE the UNINIT op is pushed, and the thread reads
  that status without holding startStopLock. A reader inside the window takes
  the non-blocking path over an empty queue, gets MA_NO_DATA_AVAILABLE with
  *ppOp == NULL, and dereferences it.
  A rate is a poor defence: observed at roughly 1 in 20 CI runs on Windows,
  ten clean runs are worth a likelihood ratio under 2. So the driver copies
  the vendored header into a temp directory, derives the UNGUARDED copy by
  putting upstream's line back, widens the window on BOTH sides (reader 1 ms
  before its status read, writer 3 ms between the flip and the push), and
  builds three variants against the null backend - no audio hardware, no
  engine, no SDL. The vendored file is never modified and the widening sits
  behind AME_WINDOW_TEST.
  Build/Run: tools/probes/ma_uninit_window_probe.sh        (about a minute)
  Measured on Linux, gcc 14.2, ASan, null backend:
      unguarded + widened   FAULT at round 0, 3 of 3 runs,
                            SEGV on unknown address 0x20 in ma_audio_thread
                            (0x20 = offsetof(ma_device_op, pCompletionEvent))
      guarded   + widened   0 faults in 50 rounds
      unguarded, stock      0 faults in 200 rounds
  The guard does not lower a rate, it removes the fault. The stock line is the
  honest reason the CI failure is "not reproducible on a dev box".
  BOTH sides must be widened: a writer-side sleep alone proves nothing, because
  the reader is already blocked in the op queue by then and the push wakes it
  with a valid pOp. That version was built first and it survives - it would
  have been reported as "no bug" if the trace had not been checked.
  The driver asserts that the widening is present and that the unguarded build
  really faults; if the control does not fire it exits 1 and refuses to report
  the guarded run as a pass. It does not measure the natural rate, and does not
  prove this was the CI crash.

Caveats belong with the numbers: one machine, and transform_bench measures
arithmetic only - not vertex write traffic, not compute dispatch and
synchronisation cost. See docs/compute.txt section 3.
