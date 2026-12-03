#!/bin/sh
set -eu

# Refresh a VKMS capture initroot with the exact TCC-built Blit runtime and
# every helper consumed by qemu_kms_capture_init.sh. This keeps the visual
# fixture from silently depending on stale or incomplete historical trees.
stage=${1:?usage: stage_kms_qemu.sh INITROOT}
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
repo_root=$(CDPATH= cd -- "$script_dir/../.." && pwd)
binary=${BLIT_QEMU_BINARY:-$repo_root/build/blit/blit-server}
version=$(sed -n '1p' "$repo_root/packaging/VERSION")

test -d "$stage/blit-stage"
test -x "$binary"
test -n "$version"
mkdir -p "$stage/blit-stage/fonts"
cp "$binary" "$stage/blit-stage/blit-server"
strings "$stage/blit-stage/blit-server" | grep -Fx "$version" >/dev/null
cp "$repo_root/assets/fonts/Blit-Terminus16.psf" \
    "$stage/blit-stage/fonts/Blit-Terminus16.psf"
# The wide PSF beside it: the font root (BLIT_FONT_ROOT) holds both.
cp "$repo_root/assets/fonts/Blit-Unifont16.psf" \
    "$stage/blit-stage/fonts/Blit-Unifont16.psf"

test -x "$stage/usr/bin/busybox"
find "$stage/usr/bin/sh" -delete 2>/dev/null || true
cp "$stage/usr/bin/busybox" "$stage/usr/bin/sh"
chmod 0755 "$stage/usr/bin/sh"

tcc "$script_dir/pty_input_echo.c" -o "$stage/blit-stage/pty-input-echo"
tcc "$script_dir/http_put.c" -o "$stage/blit-stage/http-put"
tcc "$script_dir/ppm_assert.c" -o "$stage/blit-stage/ppm-assert"
tcc "$script_dir/bmp_assert.c" -o "$stage/blit-stage/bmp-assert"
tcc "$script_dir/bmp_pixel_assert.c" -o "$stage/blit-stage/bmp-pixel-assert"
tcc "$script_dir/bmp_content_assert.c" -o "$stage/blit-stage/bmp-content-assert"
tcc "$script_dir/ws_pixel_frame_probe.c" -o "$stage/blit-stage/ws-pixel-frame-probe"
cp "$script_dir/qemu_kms_capture_init.sh" "$stage/init"
chmod 0755 "$stage/init"

test -x "$stage/blit-stage/blit-server"
test -x "$stage/blit-stage/pty-input-echo"
test -x "$stage/blit-stage/http-put"
test -x "$stage/blit-stage/ppm-assert"
test -x "$stage/blit-stage/bmp-assert"
test -x "$stage/blit-stage/bmp-pixel-assert"
test -x "$stage/blit-stage/bmp-content-assert"
test -x "$stage/blit-stage/ws-pixel-frame-probe"
echo "staged Blit $version $(sha256sum "$stage/blit-stage/blit-server" | cut -d ' ' -f 1)"
