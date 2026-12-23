#!/bin/sh
# Builds and runs the present failure gate (tools/tests/kms_present_gate.c).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
bin=${TMPDIR:-/tmp}/blit-kms-present-$$
trap 'rm -f "$bin"' EXIT
cflags=$("$ROOT/tools/build-flags.sh" --cflags drm zlib)
libs=$("$ROOT/tools/build-flags.sh" --libs drm zlib)
# shellcheck disable=SC2086
tcc -O2 -std=c99 $cflags \
    "$ROOT/tools/tests/kms_present_gate.c" "$ROOT/src/blit_font.c" \
    $libs -o "$bin"
"$bin" "$ROOT/assets/fonts/Blit-Terminus16.psf"
