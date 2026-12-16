# Web audio stall experiment

Run from the repository root:

```sh
# Requires ziglang, Node, Chromium and puppeteer-core. The latter can be
# installed outside the repository with: npm install --prefix /path/to/deps puppeteer-core
PUPPETEER_CORE=/path/to/deps/node_modules CHROME_PATH=/path/to/chromium \
  sh tools/web_audio_stall_probe.sh /path/to/trace.json
```

The trace path is optional. Without it the probe prints a summary only. The
script builds a temporary WASI reactor from the real web sink, real audio
mixer, existing demo oscillator, and a test-only translation unit exposing
ring fill and capacity. It launches Chromium and imports the **unmodified**
`web/ame_audio.mjs`. The source nodes are routed through a test-only
AudioWorklet that forwards their samples and reports peak amplitude using the
audio clock. The graph continues rendering while JavaScript is blocked; its
messages may arrive later. Browser/Node/Zig versions are printed.

The producer is a **controlled demo**, not the shipping game's frame loop: it
prefills the ring and advances the demo mixer on elapsed `requestAnimationFrame`
time with a catch-up cap. The cases each use a fresh page and audio context:
normal observation; brief and long busy-loop main-thread stalls; and a
negative control that stops the producer while leaving the scheduler running.

The command reports:

* physical ring capacity and fill, both in frames, plus the pre-event
  scheduled horizon from the source start times and the context clock;
* drain calls, short reads, and a histogram of timer callbacks by drain count.
  The first synchronous scheduler invocation precedes timer instrumentation;
* rendered graph blocks with tone or near-zero signal in the pre-event, event
  and recovery windows, plus total event-time silent-block duration. Time
  windows use the audio clock, not main-thread delivery time;
* total gaps between nominal source starts as an additional **scheduling
  diagnostic** (including startup), not a measurement of audible silence;
* requested stall vs observed wall/audio duration. The drain count inside
  the event uses wall-clock timestamps, avoiding audio-clock quantization.

A passing experiment requires real tone in warm and recovery windows, pump
instrumentation, a truly blocked main-thread interval, and both silent graph
output and short drains in the deliberately starved control. These controls
verify the instrument, not a maximum permitted dropout. Scheduling and
startup vary across browsers; values are measurements, not pinned constants.

A silent output block can mean either unscheduled time or queued zero-filled
PCM. Peak-per-block detection can miss a partial-block gap; a non-silent block
is not evidence that every sample in it was nonzero. This probe does **not** establish audibility at speakers, input-to-sound
latency, end-to-end device latency, the production game's rAF or startup
behavior, all browsers, or a safe ring budget. Ring capacity is not occupancy;
scheduled horizon is not input-to-sound latency. Trace arrays permit further
analysis without presenting the capacity inequality as an underrun guarantee.

To mutation-test the instrument, with the same prerequisites and environment:

```sh
sh tools/web_audio_stall_selftest.sh
```

This reruns the clean baseline, then deliberately disables the starve action
mutes the observed graph, and zeroes the reported ring fill in separate runs.
All must fail for their
specified reason; a missing toolchain or unrelated error is not accepted as a
successful negative control. `AUDIO_STALL_INJECT_FAULT` is reserved for this
self-test and should normally be unset.
