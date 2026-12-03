#!/bin/sh
# tools/qemu/build-fixture.sh OUT
#
# Builds the QEMU/VKMS fixtures' two inputs from Debian packages, in a
# throwaway container of Blit's build environment (Gitea #166):
#   OUT/bzImage   Linux from Debian's linux-source-7.3 (trixie-backports),
#                 x86_64_defconfig plus tools/probes/qemu-kernel.input.config:
#                 VKMS, configfs, evdev, uinput and PS/2 built in, no modules.
#                 Debian's own kernels do not build VKMS.
#   OUT/initroot  a base tree: Debian's static busybox at /usr/bin/busybox
#                 and an empty /blit-stage, ready for stage_kms_qemu.sh or
#                 stage_hibr_qemu.sh (tools/qemu/build-initramfs.sh).
# Root in the container only installs packages; the build runs as the
# calling user, so OUT is the caller's. Takes the suite lock's place on a
# shared host: it is a kernel build (docs/testing-gateway.md, "QEMU").
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=${1:?usage: tools/qemu/build-fixture.sh OUT (a directory under the checkout)}
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)
case "$out" in
    "$ROOT"/*) ;;
    *) echo "blit: OUT must be under the checkout ($ROOT)" >&2; exit 2 ;;
esac
inside=/blit${out#"$ROOT"}

BLIT_BUILD_ENV_ROOT=1 "$ROOT/tools/build-env/run.sh" sh -eu -c '
out=$1 uid=$2 gid=$3
printf "Acquire::Retries \"10\";\n" > /etc/apt/apt.conf.d/80retries
echo "deb http://deb.debian.org/debian trixie-backports main" > /etc/apt/sources.list.d/backports.list
apt-get update -qq
apt-get install -y -qq --no-install-recommends -t trixie-backports linux-source-7.3 >/dev/null
apt-get install -y -qq --no-install-recommends bc bison flex libelf-dev libssl-dev cpio xz-utils busybox-static >/dev/null
src=$(ls /usr/src/linux-source-7.3.tar.xz)
cp /bin/busybox /tmp/busybox
chmod 0755 /tmp/busybox
setpriv --reuid="$uid" --regid="$gid" --clear-groups sh -eu -c "
    out=\$1 src=\$2
    work=\$out/linux
    rm -rf \"\$work\"
    mkdir -p \"\$work\"
    tar -xJf \"\$src\" -C \"\$work\" --strip-components=1
    cd \"\$work\"
    make -s x86_64_defconfig
    scripts/kconfig/merge_config.sh -m .config /blit/tools/probes/qemu-kernel.input.config >/dev/null
    make -s olddefconfig
    for c in CONFIG_DRM_VKMS CONFIG_CONFIGFS_FS CONFIG_INPUT_EVDEV CONFIG_INPUT_UINPUT CONFIG_MOUSE_PS2 CONFIG_DEVTMPFS_MOUNT; do
        grep -qx \"\$c=y\" .config || { echo \"blit: \$c is not built in\" >&2; exit 1; }
    done
    make -s -j\$(nproc) bzImage
    cp arch/x86/boot/bzImage \"\$out/bzImage\"
    release=\$(make -s kernelrelease)
    cd \"\$out\"
    rm -rf linux initroot
    mkdir -p initroot/usr/bin initroot/blit-stage
    cp /tmp/busybox initroot/usr/bin/busybox
    # Merged /usr, as the inits expect: their #!/bin/sh is /usr/bin/sh.
    ln -s usr/bin initroot/bin
    ln -s usr/bin initroot/sbin
    echo \"kernel Linux \$release \$(sha256sum bzImage | cut -c1-64)\"
" sh "$out" "$src"
' build-fixture "$inside" "$(id -u)" "$(id -g)"
echo "blit: built $out/bzImage and $out/initroot"
