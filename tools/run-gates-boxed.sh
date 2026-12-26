#!/bin/sh
# Builds Blit and runs all its gates in a sealed test box, from one command
# with one exit status (0: everything that ran passed). Operator tooling, not
# installed.
#
# The box starts it as root, which may be the root of a user namespace; no
# network and no sudo are needed. `all` and `renderer-gles` run as an account
# without rights, as a developer runs them, then the `root` suite as root. The
# checkout is given to that account. A gate left out for want of root or of
# systemd is a failure here: the box is meant to have what they need.
#
# Beforehand: the packages in tools/build-env/packages, Hibr's package, and
# its source at packaging/HIBR_VERSION in build/hibr-VERSION (or
# BLIT_HIBR_ROOT).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
. tools/tests/gate_env.sh
[ "$(id -u)" = 0 ] || { echo "run-gates-boxed: start it as root (of the box)" >&2; exit 2; }
BLIT_HIBR_ROOT=${BLIT_HIBR_ROOT:-$ROOT/build/hibr-$(sed -n 1p packaging/HIBR_VERSION)}
# Without it the adapter gates would be skipped, and a pass would be less.
[ -d "$BLIT_HIBR_ROOT" ] || { echo "run-gates-boxed: no Hibr source at $BLIT_HIBR_ROOT" >&2; exit 2; }
export BLIT_HIBR_ROOT
account=$(gate_user) || { echo "run-gates-boxed: neither nobody nor daemon has an id here" >&2; exit 2; }
uid=$(id -u "$account") gid=$(id -g "$account")

# Blit keeps glyphs and keys only under directories that are root's. In a user
# namespace a box's /tmp can belong to an id that is not there: then this gets
# one of its own, in the mount namespace it was started in.
[ "$(stat -c %u /)" = 0 ] || { echo "run-gates-boxed: / is not root's here" >&2; exit 2; }
[ "$(stat -c %u /tmp)" = 0 ] || mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs /tmp ||
    { echo "run-gates-boxed: /tmp is not root's here, and no other could be mounted" >&2; exit 2; }

# Short: a socket's path holds 107 bytes, and gates nest directories.
scratch=$(mktemp -d /tmp/box.XXXX)
trap 'rm -rf "$scratch"' EXIT
chmod 0755 "$scratch"
mkdir "$scratch/home" "$scratch/log"
chown "$uid:$gid" "$scratch/home"
chown -R "$uid:$gid" "$ROOT"

as_account() {
    setpriv --reuid="$uid" --regid="$gid" --clear-groups -- env \
        HOME="$scratch/home" TMPDIR=/tmp USER="$account" LOGNAME="$account" SHELL=/bin/bash "$@"
}
as_root() {
    # The checkout is the account's; git asks before it reads another's.
    env GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory GIT_CONFIG_VALUE_0="$ROOT" "$@"
}
failed=''
part() {
    name=$1
    shift
    printf '\n== %s\n' "$name"
    { "$@" 2>&1 && echo 0 >"$scratch/log/$name.status" || echo 1 >"$scratch/log/$name.status"; } |
        tee "$scratch/log/$name"
    [ "$(cat "$scratch/log/$name.status")" = 0 ] || failed="$failed $name"
}

as_account tools/build-tcc.sh
as_account tools/build-tcc.sh build/blit/blit-update-helper helper
as_account tools/build-tcc.sh build/blit/blit-compositor compositor
part all as_account tools/run-gates.sh all
part renderer-gles as_account tools/run-gates.sh renderer-gles
part root as_root tools/run-gates.sh root

# `all` leaves out what needs root, and `root` has run that since.
passed_as_root=$(awk '$2 == "PASS" { print $1 }' "$scratch/log/root")
left=''
for gate in $(sed -n 's/^run-gates: LEFT OUT for want of root[^:]*: *//p' "$scratch/log/all" "$scratch/log/root"); do
    printf '%s\n' "$passed_as_root" | grep -qx "$gate" || left="$left $gate"
done
[ -z "$left" ] || failed="$failed left-out"
printf '\n'
if [ -z "$failed" ]; then
    echo 'RUN_GATES_BOXED_PASS parts=all,renderer-gles,root left_out=none'
    exit 0
fi
printf 'RUN_GATES_BOXED_FAIL failed:%s left_out:%s\n' "$failed" "${left:- none}"
exit 1
