#!/bin/sh
# Builds Blit and runs all its gates in a sealed test box, from one command
# with one exit status (0: everything that ran passed). Operator tooling, not
# installed.
#
# The box starts it as root, which may be the root of a user namespace; no
# network and no sudo are needed. `all` and `renderer-gles` run as an account
# without rights, as a developer runs them, then the `root` suite as root, and
# the `packaging` suite on packages built here. The
# checkout is given to that account. A gate left out for want of root or of
# systemd is a failure here: the box is meant to have what they need.
#
# Beforehand, since there is no network here: the packages in
# tools/build-env/packages, Hibr's package, and what tools/fill-box-stock.sh
# puts in a folder: BLIT_STOCK, or build/ in the checkout. It is only read.
# What is missing ends the run at the start: its gates would be skipped, and
# a pass would be less.
#
# WORCA_CHANGED, when set, names a file with the paths a change touches, one a
# line: then a change that touches only documents, or only the fonts, runs the
# suites those can reach, and what was left out is written to the file
# WORCA_LEFT_OUT names. That is for a quick answer and is never enough to
# land. Unset, or whenever a path is not one of these, everything runs.
#
# The checkout may be a commit's files alone, without its history: the gates
# that compare a package with its commit get one made of those files.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
. tools/tests/gate_env.sh
[ "$(id -u)" = 0 ] || { echo "run-gates-boxed: start it as root (of the box)" >&2; exit 2; }
stock=${BLIT_STOCK:-$ROOT/build}
BLIT_HIBR_ROOT=${BLIT_HIBR_ROOT:-$stock/hibr-$(sed -n 1p packaging/HIBR_VERSION)}
BLIT_IME_ROOT=${BLIT_IME_ROOT:-$stock/hibr-ime-$(sed -n 1p packaging/IME_VERSION)}
BLIT_FONTTOOLS_DIR=${BLIT_FONTTOOLS_DIR:-$stock/deps/fonttools-4.60.1}
missing=0
for need in "$BLIT_HIBR_ROOT" "$BLIT_IME_ROOT" "$BLIT_FONTTOOLS_DIR/fontTools"; do
    [ -d "$need" ] || { echo "run-gates-boxed: missing: $need (tools/fill-box-stock.sh)" >&2; missing=1; }
done
[ "$missing" = 0 ] || exit 2
export BLIT_HIBR_ROOT BLIT_IME_ROOT BLIT_FONTTOOLS_DIR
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
# The packages as a release makes them, unsigned, and the gate of what is in
# them. Their manifest is a release's; none is kept here.
packaging() {
    as_account sh -eu -c '
        version=$(sed -n 1p packaging/VERSION) out=$PWD/build/box-packages
        rm -rf "$out"
        mkdir -p "$out"
        packaging/build-deb.sh "$out"
        tools/release/generate-manifest.sh "$out/blit_$version-1_amd64.deb" "releases/$version.yaml"
        status=0
        BLIT_GATE_PACKAGE="$out/blit_$version-1_amd64.deb" tools/run-gates.sh packaging || status=1
        rm -f "releases/$version.yaml"
        exit $status'
}
if [ ! -e .git ]; then
    as_account git init -q .
    as_account git add -A
    as_account git -c user.name=box -c user.email=box@localhost -c commit.gpgsign=false \
        commit -q -m 'The files under test, without their history'
    echo 'run-gates-boxed: no history here; a commit was made of the files under test'
fi
failed=''
part() {
    name=$1
    shift
    printf '\n== %s\n' "$name"
    { "$@" 2>&1 && echo 0 >"$scratch/log/$name.status" || echo 1 >"$scratch/log/$name.status"; } |
        tee "$scratch/log/$name"
    [ "$(cat "$scratch/log/$name.status")" = 0 ] && return 0
    failed="$failed $name"
    # The box is gone after the run, and what a gate said with it: its end,
    # here. A failure nobody can read sends good work back.
    sed -n 's/^    output: //p' "$scratch/log/$name" | while read -r said; do
        printf '\n-- %s\n' "${said##*/}"
        tail -c 60000 "$said" 2>/dev/null || true
    done
}

as_account tools/build-tcc.sh
as_account tools/build-tcc.sh build/blit/blit-update-helper helper
as_account tools/build-tcc.sh build/blit/blit-compositor compositor
# What the changed paths can reach: `everything` unless each one is known.
reach() {
    [ -n "${WORCA_CHANGED:-}" ] && [ -s "$WORCA_CHANGED" ] || { echo everything; return; }
    reached=documents
    while IFS= read -r path || [ -n "$path" ]; do
        case $path in
        *..*|'') reached=everything ;;
        # The font suite reads these two.
        docs/font-reference.md|docs/fonts/*|assets/fonts/*) [ "$reached" = everything ] || reached=fonts ;;
        docs/*.md|docs/images/*|man/*|README.md) ;;
        *) reached=everything ;;
        esac
    done <"$WORCA_CHANGED"
    echo "$reached"
}
reached=$(reach)
case $reached in
documents) suites=schema gone='terminal font renderer hibr lifecycle timing renderer-gles root' ;;
fonts) suites='font schema' gone='terminal renderer hibr lifecycle timing root' ;;
*) suites=all gone='' ;;
esac
if [ -n "${WORCA_LEFT_OUT:-}" ]; then
    for suite in $gone; do echo "$suite: the change touches only $reached"; done >"$WORCA_LEFT_OUT"
fi
if [ "$reached" != everything ]; then
    echo "run-gates-boxed: a part only, the change touches $reached; left out: $gone"
    # shellcheck disable=SC2086
    part some as_account tools/run-gates.sh $suites
    [ "$reached" != fonts ] || part renderer-gles as_account tools/run-gates.sh renderer-gles
    part packaging packaging
    # Not only the suites: each gate skipped inside one, and why.
    [ -z "${WORCA_LEFT_OUT:-}" ] || sed -n 's/^\([^ ]*\)  *SKIP  *\(.*\)$/\1: skipped: \2/p' "$scratch/log/"* |
        cut -c1-400 >>"$WORCA_LEFT_OUT"
    printf '\n'
    [ -z "$failed" ] || { printf 'RUN_GATES_BOXED_FAIL failed:%s a_part_only: %s\n' "$failed" "$reached"; exit 1; }
    echo "RUN_GATES_BOXED_PART_PASS reached=$reached left_out=$(echo "$gone" | tr ' ' ,)"
    exit 0
fi
part all as_account tools/run-gates.sh all
part renderer-gles as_account tools/run-gates.sh renderer-gles
part root as_root tools/run-gates.sh root
part packaging packaging

# `all` leaves out what needs root, and `root` has run that since.
passed_as_root=$(awk '$2 == "PASS" { print $1 }' "$scratch/log/root")
left=''
for gate in $(sed -n 's/^run-gates: LEFT OUT for want of root[^:]*: *//p' "$scratch/log/all" "$scratch/log/root"); do
    printf '%s\n' "$passed_as_root" | grep -qx "$gate" || left="$left $gate"
done
[ -z "$left" ] || failed="$failed left-out"
printf '\n'
if [ -z "$failed" ]; then
    echo 'RUN_GATES_BOXED_PASS parts=all,renderer-gles,root,packaging left_out=none'
    exit 0
fi
printf 'RUN_GATES_BOXED_FAIL failed:%s left_out:%s\n' "$failed" "${left:- none}"
exit 1
