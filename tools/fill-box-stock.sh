#!/bin/sh
# Fills the folder run-gates-boxed.sh reads what is not Blit's from
# (BLIT_STOCK), with network, before the box is sealed. Operator tooling.
#
#   tools/fill-box-stock.sh DIRECTORY HIBR_GIT IME_GIT
#
# HIBR_GIT and IME_GIT are what git can clone from (a URL or a path):
#   hibr-VERSION            Hibr's files at packaging/HIBR_VERSION
#   hibr-ime-VERSION        hibr-ime's at packaging/IME_VERSION
#   deps/fonttools-4.60.1   the pinned wheel, checked by its hash
# Each part is made beside its place and moved there whole, so a filling that
# fails changes nothing, and one that is there already is left as it is.
# Versions no longer pinned stay: another commit under test may want them.
set -eu
[ "$#" = 3 ] || { echo "usage: $0 DIRECTORY HIBR_GIT IME_GIT" >&2; exit 2; }
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$1"
stock=$(CDPATH= cd -- "$1" && pwd)
new=$(mktemp -d "$stock/.filling.XXXXXX")
trap 'rm -rf "$new"' EXIT
trap 'exit 1' HUP INT TERM

# tree NAME VERSION GIT: the files of tag vVERSION, no history.
tree() {
    [ ! -d "$stock/$1-$2" ] || { echo "$1-$2 is there"; return 0; }
    git -c advice.detachedHead=false clone -q --depth 1 --branch "v$2" "$3" "$new/$1"
    rm -rf "$new/$1/.git"
    chmod -R a+rX "$new/$1"
    mv "$new/$1" "$stock/$1-$2"
    echo "$1-$2 filled"
}
tree hibr "$(sed -n 1p "$ROOT/packaging/HIBR_VERSION")" "$2"
tree hibr-ime "$(sed -n 1p "$ROOT/packaging/IME_VERSION")" "$3"
if [ ! -d "$stock/deps/fonttools-4.60.1" ]; then
    BLIT_FONTTOOLS_DIR=$new/fonttools "$ROOT/tools/fonts/fonttools.sh" >/dev/null
    chmod -R a+rX "$new/fonttools"
    mkdir -p "$stock/deps"
    mv "$new/fonttools" "$stock/deps/fonttools-4.60.1"
    echo 'deps/fonttools-4.60.1 filled'
else
    echo 'deps/fonttools-4.60.1 is there'
fi
