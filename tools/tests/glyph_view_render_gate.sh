#!/bin/sh
# ADR 0245 phase 2b: an installed codepoint drawn only in a view that holds
# it, the view checked before the raster's cache and the GLES atlas, on the
# CPU compositor and the GPU one (tools/tests/glyph_view_render_gate.c).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/blit-glyph-view-render.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
cd "$ROOT"
cflags=$(tools/build-flags.sh --cflags drm font zlib)
libs=$(tools/build-flags.sh --libs drm font zlib)
# shellcheck disable=SC2086
tcc -O2 -std=c99 $cflags \
    tools/tests/glyph_view_render_gate.c src/blit_font.c src/blit_raster.c \
    $libs -o "$work/glyph-view-render"
BLIT_FONT_ROOT="$ROOT/assets/fonts" "$work/glyph-view-render"
