#!/bin/sh
# sdlop_pin.sh - the ONE place the SDLop pin lives.
#
# WHY. Before this file the pin was typed into five places: ci.yml (two jobs)
# and four gate scripts (S2, platform, W1, W3b.1). Nothing made them agree.
# W3b.1 sat two weeks behind the other three through a whole pin move, in the
# same CI job that shared its build directory - the drift was invisible because
# every script asserted only against ITS OWN copy of the number.
#
# SO: one literal SHA, and everything that needs it asks this file. The gates
# still assert, and their assertion is now the interesting one - the dist they
# consume must carry THIS commit (BUILD_INFO.txt), and the release they
# consume it from must still point at THIS commit (git/ref/tags). A mismatch
# is exit 5 out of tools/sdlop_dist.sh, not a silent older library.
#
# WHY A SHA AND A TAG. The SHA is the pin: it is what the gates name, what the
# artifact is verified against, and what makes a run reproducible. The tag is
# only the TRANSPORT: GitHub release assets (v0.2.0, 17 configurations) are
# permanent and downloadable without any credential, unlike Actions artifacts,
# which need a token and die after 30 days. A tag can be moved, so it is never
# trusted on its own - sdlop_dist.sh resolves it to a commit every time and
# refuses if that commit is not the pin.
#
# WHY THE SDL VERSION. SDLop vendors its own copy of the SDL3 public headers,
# and the engine compiles against whatever that copy says. A pin move that also
# bumped the vendored headers would change the engine's compile environment
# while every gate stayed green (they only check that it builds). The platform
# gate now asserts this number against the prefix's headers, so the bump has to
# be named here.
#
# Usage:
#   tools/sdlop_pin.sh            the pinned commit
#   tools/sdlop_pin.sh --tag      the release that carries it ("" if none)
#   tools/sdlop_pin.sh --sdlver   the SDL version its headers must claim
set -eu

SDLOP_SHA=9fe8cca1b8d453d78d07253015bf7b3552a92b00
SDLOP_TAG=v0.2.0
SDLOP_SDL_VERSION=3.4.20

case "${1:-}" in
    "")       printf '%s\n' "$SDLOP_SHA" ;;
    --tag)    printf '%s\n' "$SDLOP_TAG" ;;
    --sdlver) printf '%s\n' "$SDLOP_SDL_VERSION" ;;
    -h|--help) sed -n '/^# Usage:/,/^#   tools\/sdlop_pin.sh --sdlver/p' "$0" | sed 's/^# \{0,1\}//' ;;
    *) printf 'sdlop_pin.sh: unknown option %s\n' "$1" >&2; exit 2 ;;
esac
