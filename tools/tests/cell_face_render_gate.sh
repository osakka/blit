#!/bin/sh
# Gitea #212 (ADR 0243 step 4): a cell's face, drawn on the CPU and the GPU
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/blit-cell-face-render.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
cd "$ROOT"
cflags=$(tools/build-flags.sh --cflags drm font zlib)
libs=$(tools/build-flags.sh --libs drm font zlib)
# shellcheck disable=SC2086
tcc -O2 -std=c99 $cflags \
    tools/tests/cell_face_render_gate.c src/blit_font.c src/blit_raster.c \
    $libs -o "$work/cell-face-render"
BLIT_FONT_ROOT="$ROOT/assets/fonts" "$work/cell-face-render"
