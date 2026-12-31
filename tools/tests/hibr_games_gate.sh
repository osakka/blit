#!/bin/sh
# A game in a window through the real Hibr desktop, blit-compositor and
# Xwayland (hibr_games_gate.py says what is checked). The Hibr is the
# installed one, from 0.99.634, the first that knows all of it, or a built
# tree named by BLIT_HIBR_BUILD. 77 without it, Xwayland or the compositor's
# build dependencies.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$ROOT"
skip() { echo "HIBR_GAMES_SKIP $*"; exit 77; }
if [ -n "${BLIT_HIBR_BUILD:-}" ]; then
    hibr=$BLIT_HIBR_BUILD/build/hibr session=$BLIT_HIBR_BUILD/programs/desktop/session.hibr
    modules=$BLIT_HIBR_BUILD/build/mods
else
    hibr=$(command -v hibr) || skip 'Hibr is not installed'
    session=/usr/share/hibr/desktop/session.hibr modules=''
fi
version=$("$hibr" -v 2>/dev/null | awk 'NR == 1 { print $2 }')
[ "$(printf '%s\n' 0.99.634 "$version" | sort -V | head -n 1)" = 0.99.634 ] || skip "Hibr is $version, older than 0.99.634"
command -v Xwayland >/dev/null || skip 'no Xwayland on PATH (Debian: xwayland)'
why=$(tools/build-flags.sh --check compositor xcb 2>&1 >/dev/null) || skip "$why"
out=build/tests/hibr-games
mkdir -p "$out"
BLIT_PROTOCOL_DIR=$out/protocol sh tools/build-tcc.sh "$out/blit-compositor" compositor >/dev/null
# shellcheck disable=SC2046
tcc -std=c99 -Wall $(tools/build-flags.sh --cflags xcb) tools/tests/x_game_client.c \
    $(tools/build-flags.sh --libs xcb) -o "$out/x_game_client"
. tools/tests/gate_display.sh
gate_display_setup
trap gate_display_cleanup EXIT
echo "HIBR_GAMES_HIBR $version"
HIBR_GAMES_VERSION=$version BLIT_GATE_SERVER_ENV="$GATE_DISPLAY_ENV ${BLIT_GATE_SERVER_ENV:-}" python3 tools/tests/hibr_games_gate.py \
    "$out/blit-compositor" "$out/x_game_client" "$hibr" "$session" "$modules"
