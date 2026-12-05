COMPUTE FEASIBILITY PROBES
==========================

Three standalone probes behind docs/compute.txt. None is part of the build;
they are here so the claims in that document can be re-run rather than
believed.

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

Caveats belong with the numbers: one machine, and transform_bench measures
arithmetic only - not vertex write traffic, not compute dispatch and
synchronisation cost. See docs/compute.txt section 3.
