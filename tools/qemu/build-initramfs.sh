#!/bin/sh
# tools/qemu/build-initramfs.sh FIXTURE kms
# tools/qemu/build-initramfs.sh FIXTURE hibr HIBR_GIT_DIR REF
#
# Assembles an initramfs for the QEMU/VKMS fixtures (Gitea #166) from
# FIXTURE/initroot (tools/qemu/build-fixture.sh) and this checkout's
# build/blit/blit-server: FIXTURE/kms.cpio.gz for qemu_kms_capture_init.sh,
# FIXTURE/hibr.cpio.gz for qemu_hibr_init.sh. The guest runs every program
# through the glibc loader in /blit-stage, so blit-server's (and Hibr's and
# its modules') libraries are copied there from the build environment that
# built them. For hibr, Hibr is exported at REF from HIBR_GIT_DIR (read, never
# changed) and built in the same environment. Then stage_kms_qemu.sh or
# stage_hibr_qemu.sh stages the binaries, probes and init as before.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
fixture=${1:?usage: tools/qemu/build-initramfs.sh FIXTURE kms|hibr [HIBR_GIT_DIR REF]}
kind=${2:?usage: tools/qemu/build-initramfs.sh FIXTURE kms|hibr [HIBR_GIT_DIR REF]}
fixture=$(CDPATH= cd -- "$fixture" && pwd)
case "$fixture" in
    "$ROOT"/*) ;;
    *) echo "blit: FIXTURE must be under the checkout ($ROOT)" >&2; exit 2 ;;
esac
[ -x "$fixture/initroot/usr/bin/busybox" ] ||
    { echo "blit: $fixture/initroot is missing; run tools/qemu/build-fixture.sh" >&2; exit 1; }
[ -x "$ROOT/build/blit/blit-server" ] ||
    { echo "blit: build blit-server first (tools/build-tcc.sh)" >&2; exit 1; }
case "$kind" in
    kms) ;;
    hibr)
        hibr_git=${3:?usage: tools/qemu/build-initramfs.sh FIXTURE hibr HIBR_GIT_DIR REF}
        ref=${4:?usage: tools/qemu/build-initramfs.sh FIXTURE hibr HIBR_GIT_DIR REF}
        rm -rf "$fixture/hibr-src"
        mkdir -p "$fixture/hibr-src"
        git -C "$hibr_git" archive "$ref" | tar -x -C "$fixture/hibr-src"
        ;;
    *) echo "blit: KIND is kms or hibr" >&2; exit 2 ;;
esac
inside=/blit${fixture#"$ROOT"}

"$ROOT/tools/build-env/run.sh" sh -eu -c '
fixture=$1 kind=$2
stage=$fixture/root-$kind
rm -rf "$stage"
cp -a "$fixture/initroot" "$stage"
mkdir -p "$stage/blit-stage/lib" "$stage/blit-stage/mods"
libraries() {   # FILE... -> each shared library they load, resolved
    for f in "$@"; do ldd "$f" 2>/dev/null; done |
        sed -n "s/.*=> \(\/[^ ]*\) .*/\1/p; s/^[[:space:]]*\(\/[^ ]*\) .*/\1/p" | sort -u
}
programs=build/blit/blit-server
if [ "$kind" = hibr ]; then
    # PREFIX=/usr, as the Hibr package builds it: its modules are then in
    # /usr/lib/hibr, the one folder Hibr run as root loads them from
    # (HIBR_MODPATH is refused for root, Hibr ADR 0016).
    make -s -C "$fixture/hibr-src" -j2 PREFIX=/usr >/dev/null
    programs="$programs $fixture/hibr-src/build/hibr $(ls "$fixture"/hibr-src/build/mods/*.so)"
fi
# shellcheck disable=SC2086
for lib in $(libraries $programs); do
    case "$lib" in
        */ld-linux-x86-64.so.2) cp -L "$lib" "$stage/blit-stage/ld-linux-x86-64.so.2" ;;
        */libc.so.6) cp -L "$lib" "$stage/blit-stage/libc.so.6" ;;
        *) cp -L "$lib" "$stage/blit-stage/lib/" ;;
    esac
done
[ -f "$stage/blit-stage/ld-linux-x86-64.so.2" ] && [ -f "$stage/blit-stage/libc.so.6" ]
# The keyboard maps xkbcommon reads.
mkdir -p "$stage/usr/share/X11"
cp -a /usr/share/X11/xkb "$stage/usr/share/X11/"
if [ "$kind" = kms ]; then
    sh tools/probes/stage_kms_qemu.sh "$stage"
else
    sh tools/probes/stage_hibr_qemu.sh "$stage" "$fixture/hibr-src"
    mkdir -p "$stage/usr/lib/hibr"
    cp -a "$stage/blit-stage/mods/." "$stage/usr/lib/hibr/"
fi
(cd "$stage" && find . | "$stage/usr/bin/busybox" cpio -o -H newc 2>/dev/null | gzip -9) > "$fixture/$kind.cpio.gz.new"
mv "$fixture/$kind.cpio.gz.new" "$fixture/$kind.cpio.gz"
echo "initramfs $kind $(du -h "$fixture/$kind.cpio.gz" | cut -f1) $(sha256sum "$fixture/$kind.cpio.gz" | cut -c1-64)"
' build-initramfs "$inside" "$kind"
