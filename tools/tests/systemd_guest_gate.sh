#!/bin/sh
# systemd_guest.sh's judgement: only a guest that ended by itself, in this
# run, with the gate's PASS and status 0, is a pass. No guest is booted.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/blit-guest-verdict.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
: >"$work/console"
good='SERVICE_BOUNDARY_PASS socket=x'
cases=0
expect() { # WANTED WHAT STATUS RESULT-TEXT
    printf "$4" >"$work/result"
    got=pass
    sh "$root/tools/tests/systemd_guest.sh" --verdict "$work/console" "$work/result" n1 "$3" 2>/dev/null || got=fail
    [ "$got" = "$1" ] || { echo "SYSTEMD_GUEST_GATE_FAIL $2: $got, not $1" >&2; exit 1; }
    cases=$((cases + 1))
}
expect pass 'a passed gate' 0 "$good\r\nBLIT_GUEST_END n1 rc=0\r\n"
expect fail 'nothing came back' 0 ''
expect fail 'a guest over its time' 124 "$good\nBLIT_GUEST_END n1 rc=0\n"
expect fail 'a log cut off before the end line' 0 "$good\n"
expect fail 'an end line cut off' 0 "$good\nBLIT_GUEST_END n1 rc="
expect fail 'an end line of another run' 0 "$good\nBLIT_GUEST_END n2 rc=0\n"
expect fail 'a failed gate' 0 "$good\nBLIT_GUEST_END n1 rc=1\n"
expect fail 'a gate skipped in the guest' 0 "SERVICE_BOUNDARY_SKIP x\nBLIT_GUEST_END n1 rc=77\n"
expect fail 'status 0 without a PASS' 0 "BLIT_GUEST_END n1 rc=0\n"
expect fail 'two PASS lines' 0 "$good\n$good\nBLIT_GUEST_END n1 rc=0\n"
expect fail 'two end lines' 0 "$good\nBLIT_GUEST_END n1 rc=0\nBLIT_GUEST_END n1 rc=0\n"
echo "SYSTEMD_GUEST_GATE_PASS cases=$cases"
