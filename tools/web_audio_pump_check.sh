#!/bin/sh
# web_audio_pump_check.sh - THE AUDIO PUMP GATE (tools/web_audio_pump_run.mjs):
# the SITE's game must feed its audio sink. The web sink is a push ring
# the page drains (web/ame_audio.mjs) and nothing on wasm pulls the
# mixer (SDLop has no audio callback by design), so app_web.c's frame
# must call audio_pump_device() or every Pages build plays SILENCE -
# the bug this gate exists for (found by recording the site through a
# PulseAudio null sink: 0 frames of game audio while a browser
# oscillator on the same rig recorded at full level).
#
# The run boots Biscuit on docs/, drives it with trusted input, and
# taps the wasm mixer through ame_web_audio_drain: the ring must be
# MOVING (the pump feeds) and the mixer must SOUND (cues mix to PCM).
# Both measurements are wasm-side; headless Chromium's own device
# output is not this gate's subject.
set -eu
ROOT="${1:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
[ -f "$ROOT/docs/index.html" ] || { echo "audio-pump: no docs/ - run web/build.sh" >&2; exit 2; }
node "$ROOT/tools/web_audio_pump_run.mjs" "$ROOT/docs" --factory AmeBiscuit
