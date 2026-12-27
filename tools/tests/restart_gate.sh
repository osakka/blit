#!/bin/sh
set -eu
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/gate_port.sh"
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/gate_display.sh"
gate_display_setup

binary=${BLIT_GATE_BINARY:-build/blit/blit-server}
port=${BLIT_RESTART_PORT:-19198}
port=$(gate_port "$port")
log=${TMPDIR:-/tmp}/blit-restart-gate.$$.log
pid=

cleanup()
{
    gate_display_cleanup
    if [ -n "${pid}" ] && kill -0 "${pid}" 2>/dev/null; then
        kill -TERM "${pid}" 2>/dev/null || true
        wait "${pid}" 2>/dev/null || true
    fi
    rm -f "$log"
}
trap cleanup EXIT INT TERM

env $GATE_SERVER_ENV $GATE_DISPLAY_ENV \
    "$binary" "$port" >"$log" 2>&1 &
pid=$!
gate_wait_ready "$pid" "$log" "http://127.0.0.1:$port/v1/version"

response=$(curl --connect-timeout 2 --max-time 3 --fail --silent --show-error \
    --request POST "http://127.0.0.1:$port/v1/control/restart")
printf '%s\n' "$response" | grep -q '"state":"restarting"'

gate_wait_ready "$pid" "$log" "http://127.0.0.1:$port/v1/version"
runtime=$(curl --connect-timeout 2 --max-time 3 --fail --silent \
    "http://127.0.0.1:$port/v1/diagnostics/runtime")
printf '%s\n' "$runtime" | grep -q '"ready":true'
printf 'RESTART_GATE_PASS same_binary=1 port=%s\n' "$port"
