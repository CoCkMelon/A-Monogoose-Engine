COMPUTE FEASIBILITY PROBES
==========================

Two standalone probes behind docs/compute.txt. Neither is part of the build;
both are here so the claims in that document can be re-run rather than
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
