#!/bin/sh
# What the head of packaging/build tells hibr-distributor, which reads it
# without running it, is what Blit's own files say: the versions of Hibr and
# hibr-ime it is built against, and packages Blit's own build environment
# has. A build with the wrong ones would fail only after a tag.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
build=${1:-$ROOT/packaging/build}
fail() { echo "PACKAGING_BUILD_FAIL $*" >&2; exit 1; }
head_line() { sed -n "s/^# $1: //p" "$build"; }
want="hibr@v$(sed -n 1p "$ROOT/packaging/HIBR_VERSION") hibr-ime@v$(sed -n 1p "$ROOT/packaging/IME_VERSION")"
[ "$(head_line needs)" = "$want" ] || fail "needs '$(head_line needs)', not '$want' (packaging/HIBR_VERSION, IME_VERSION)"
[ "$(head_line builds)" = debian ] || fail "builds '$(head_line builds)'"
packages=$(head_line 'packages debian')
[ -n "$packages" ] || fail "no packages line"
for package in $packages; do
    grep -qx "$package" "$ROOT/tools/build-env/packages" || fail "$package is not in tools/build-env/packages"
done
# And every library the environment has to build with is named.
for package in $(grep -E '^lib.*-dev$|^wayland|wayland-(bin|protocols)$' "$ROOT/tools/build-env/packages" | grep -vx libc6-dev); do
    case " $packages " in *" $package "*) ;; *) fail "$package is missing from the packages line" ;; esac
done
for file in "$build" "$ROOT/packaging/check"; do
    [ -x "$file" ] || fail "$file is not executable"
    sh -n "$file" || fail "$file does not parse"
done
PKG_VERSION=0.0.0 "$build" deb "${TMPDIR:-/tmp}" >/dev/null 2>&1 && fail "a version other than packaging/VERSION is built"
"$build" rpm "${TMPDIR:-/tmp}" >/dev/null 2>&1 && fail "an rpm is promised"
echo "PACKAGING_BUILD_PASS needs=pinned packages=$(echo "$packages" | wc -w) version=tag"
