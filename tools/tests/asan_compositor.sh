#!/bin/sh
# blit-compositor under AddressSanitizer and UndefinedBehaviorSanitizer, for
# the gates that run it so: compositor_gate and xwayland_gate built the same
# program each for itself, 15 s of processor time apiece.
#
#   asan_compositor.sh PROTOCOL_DIR OUTPUT
#
# PROTOCOL_DIR is what tools/build-tcc.sh made. One is built for one set of
# ingredients -- every source and header, the protocol code, the input
# methods, the flags and the compiler -- and kept under build/tests/asan by
# their hash; a change of any of them is another. Two gates at once: the
# second waits for the first's.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$ROOT"
[ "$#" = 2 ] || { echo "usage: asan_compositor.sh PROTOCOL_DIR OUTPUT" >&2; exit 2; }
proto=$1
cc=${CC:-cc}
san="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
sources="src/blit_compositor.c $(cat "$proto/sources") $(tools/build-flags.sh --ime-sources)"
cflags="$san -std=c99 -Wall -Wno-unused-function -Isrc $(tools/build-flags.sh --cflags compositor)"
libs=$(tools/build-flags.sh --libs compositor)
# shellcheck disable=SC2086
key=$({
    "$cc" --version
    echo "$cflags $libs"
    cat src/*.h $sources "$proto"/*.h
    for source in $sources; do
        case $source in src/*|"$proto"/*) ;; *) cat "$(dirname "$source")"/*.h 2>/dev/null || true ;; esac
    done
} | sha256sum | cut -c1-32)
kept=build/tests/asan
mkdir -p "$kept"
exec 9>"$kept/lock"
flock 9
if [ ! -x "$kept/blit-compositor-$key" ]; then
    rm -f "$kept"/blit-compositor-*
    # shellcheck disable=SC2086
    "$cc" $cflags -I"$proto" "-DBLIT_BUILD_VERSION=\"asan\"" $sources $libs -o "$kept/new"
    mv "$kept/new" "$kept/blit-compositor-$key"
fi
cp "$kept/blit-compositor-$key" "$2"
