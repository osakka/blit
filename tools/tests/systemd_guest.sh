#!/bin/sh
# Runs service_boundary_gate.rb where no systemd runs: in a QEMU guest whose
# PID 1 is this system's own systemd, on Debian's kernel. No root, network or
# KVM is needed. service_boundary_gate.rb starts it; the assertions are there.
#
#   systemd_guest.sh            exit 0: the gate passed in the guest
#   systemd_guest.sh --check    exit 0: what it needs is here (says what not)
#   systemd_guest.sh --verdict CONSOLE RESULT NONCE STATUS
#                               the judgement alone, for systemd_guest_gate.sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)

# A pass is the guest's own end line, with this run's nonce, once, with status
# 0, and the gate's PASS line, once, from a QEMU that ended by itself. A panic,
# a hang, a cut-off log or a skip in the guest has not all of them.
verdict() {
    [ "$4" = 0 ] || { echo "guest: QEMU ended with $4 (124: over its time)" >&2; return 1; }
    [ "$(tr -d '\r' <"$2" | grep -c '^BLIT_GUEST_END ')" = 1 ] ||
        { echo 'guest: not exactly one end line' >&2; return 1; }
    [ "$(tr -d '\r' <"$2" | grep -cx "BLIT_GUEST_END $3 rc=0")" = 1 ] ||
        { echo 'guest: the gate did not end with 0 in this run' >&2; return 1; }
    [ "$(tr -d '\r' <"$2" | grep -c '^SERVICE_BOUNDARY_PASS ')" = 1 ] ||
        { echo 'guest: not exactly one PASS line' >&2; return 1; }
}
if [ "${1:-}" = --verdict ]; then shift; verdict "$@"; exit; fi

kernel=${BLIT_GUEST_KERNEL:-$(ls /boot/vmlinuz-*-amd64 2>/dev/null | sort -V | tail -1)}
commands='qemu-system-x86_64 cpio gzip ruby dbus-daemon systemctl systemd-run'
missing=''
for command in $commands; do
    command -v "$command" >/dev/null 2>&1 || missing="$missing $command"
done
[ -x /usr/lib/systemd/systemd ] || missing="$missing systemd"
[ -n "$kernel" ] && [ -r "$kernel" ] || missing="$missing a-readable-kernel-in-/boot"
[ -z "$missing" ] || { echo "guest: missing:$missing" >&2; exit 77; }
[ "${1:-}" != --check ] || exit 0

work=$(mktemp -d "${TMPDIR:-/tmp}/blit-systemd-guest.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
g=$work/root
mkdir -p "$g/usr/bin" "$g/usr/lib64" "$g/usr/lib/x86_64-linux-gnu" "$g/etc/systemd/system" \
    "$g/usr/lib/systemd/system" "$g/usr/share" "$g/proc" "$g/sys" "$g/dev" "$g/run" "$g/tmp" \
    "$g/var/tmp" "$g/blit/packaging" "$g/blit/tools/tests"
chmod 1777 "$g/tmp" "$g/var/tmp"
ln -s bin "$g/usr/sbin"
for name in bin sbin lib lib64; do ln -s "usr/$name" "$g/$name"; done

binaries='/usr/lib/systemd/systemd /usr/lib/systemd/systemd-executor /usr/lib/systemd/systemd-shutdown'
for command in ruby dbus-daemon systemctl systemd-run sh false; do
    binaries="$binaries /usr/bin/$command"
done
cp -L --parents $binaries "$g"
arch=/usr/lib/x86_64-linux-gnu
cp -a --parents /usr/lib/ruby $arch/ruby $arch/systemd /usr/share/dbus-1 "$g"
{ ldd $binaries; find $arch/ruby $arch/systemd -name '*.so*' -type f -exec ldd {} +; } 2>/dev/null |
    awk '$3 ~ /^\// { print $3 } $1 ~ /^\/lib64\// { print $1 }' | sort -u |
    while read -r library; do
        case $library in
        /lib64/*) cp -L "$library" "$g/usr/lib64/" ;;
        *) cp -L "$library" "$g$arch/" ;;
        esac
    done
# What systemd opens by name when it wants it (dlopen), so ldd does not say.
for library in $arch/libmount.so.1 $arch/libblkid.so.1 $arch/libseccomp.so.2; do
    [ ! -e "$library" ] || cp -L "$library" "$g$arch/"
done
for unit in sysinit basic sockets slices timers paths shutdown umount final poweroff; do
    cp /usr/lib/systemd/system/$unit.target "$g/usr/lib/systemd/system/"
done
cp /usr/lib/systemd/system/systemd-poweroff.service "$g/usr/lib/systemd/system/"

printf '%s\n' 'root:x:0:0:root:/:/bin/sh' 'messagebus:x:100:100::/nonexistent:/bin/false' \
    'nobody:x:65534:65534:nobody:/nonexistent:/bin/false' >"$g/etc/passwd"
printf '%s\n' 'root:x:0:' 'messagebus:x:100:' 'nogroup:x:65534:' \
    'video:x:44:' 'render:x:105:' 'input:x:106:' 'audio:x:29:' >"$g/etc/group"
echo 'passwd: files
group: files' >"$g/etc/nsswitch.conf"
echo 'ID=blit-gate' >"$g/etc/os-release"
echo 0123456789abcdef0123456789abcdef >"$g/etc/machine-id"
cat >"$g/etc/systemd/system.conf" <<'CONF'
[Manager]
DefaultStandardOutput=null
CONF
cat >"$g/etc/systemd/system/dbus.socket" <<'UNIT'
[Socket]
ListenStream=/run/dbus/system_bus_socket
UNIT
cat >"$g/etc/systemd/system/dbus.service" <<'UNIT'
[Unit]
Requires=dbus.socket
[Service]
ExecStart=/usr/bin/dbus-daemon --system --address=systemd: --nofork --nopidfile --systemd-activation
UNIT
cat >"$g/etc/systemd/system/blit-gate.target" <<'UNIT'
[Unit]
Requires=basic.target dbus.socket
After=basic.target dbus.socket
Wants=blit-gate.service
AllowIsolate=yes
UNIT
cat >"$g/etc/systemd/system/blit-gate.service" <<'UNIT'
[Unit]
After=dbus.socket
[Service]
Type=oneshot
TimeoutStartSec=infinity
Environment=LANG=C.UTF-8 BLIT_SYSTEMD_GUEST=1
ExecStart=/bin/sh /blit/run
UNIT
cat >"$g/blit/run" <<'RUN'
exec >/dev/ttyS1 2>&1
cd /blit
for word in $(while read -r line; do echo "$line"; done </proc/cmdline); do
    case $word in blit.nonce=*) nonce=${word#*=} ;; esac
done
rc=0
ruby tools/tests/service_boundary_gate.rb || rc=$?
echo "BLIT_GUEST_END $nonce rc=$rc"
systemctl poweroff
RUN
cp "$root/packaging/blit.service" "$g/blit/packaging/"
cp "$root/packaging/blit.service" "$g/etc/systemd/system/"
printf '#!/bin/sh\nexit 1\n' >"$g/usr/bin/blit"
chmod 0755 "$g/usr/bin/blit"
cp "$root/tools/tests/service_boundary_gate.rb" "$root/tools/tests/gate_env.rb" "$g/blit/tools/tests/"

(cd "$g" && find . -print0 | cpio --null --quiet -o -H newc -R +0:+0 | gzip -1) >"$work/initramfs"
rm -rf "$g"
nonce=$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')
status=0
timeout --foreground "${BLIT_GUEST_TIMEOUT:-420}" qemu-system-x86_64 -accel tcg -M q35 -smp 1 -m 512 \
    -nodefaults -display none -nic none -no-reboot -kernel "$kernel" -initrd "$work/initramfs" \
    -append "console=ttyS0 rdinit=/usr/lib/systemd/systemd systemd.unit=blit-gate.target systemd.show_status=1 panic=-1 blit.nonce=$nonce" \
    -serial "file:$work/console" -serial "file:$work/result" </dev/null || status=$?
if verdict "$work/console" "$work/result" "$nonce" "$status"; then
    tr -d '\r' <"$work/result" | sed -n 's/^SERVICE_BOUNDARY_PASS .*/& via=guest/p'
    exit 0
fi
echo '--- the guest'\''s console' >&2; tail -60 "$work/console" >&2
echo '--- the gate in the guest' >&2; cat "$work/result" >&2
exit 1
