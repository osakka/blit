#!/bin/sh
# Gitea #218: when a Hibr session's own process has exited, the attach
# reassert has nothing to signal. Blit must not report that as a failed
# signal with an unrelated errno ("No child processes"), once per retry.
set -eu
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/gate_port.sh"
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/gate_display.sh"
gate_display_setup

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
server=${BLIT_SERVER:-$root/build/blit/blit-server}
port=${BLIT_EXITED_REASSERT_PORT:-19237}
port=$(gate_port "$port")
log=$(mktemp "${TMPDIR:-/tmp}/blit-exited-reassert.XXXXXX")
server_pid=

cleanup() {
    gate_display_cleanup
    if [ -n "$server_pid" ]; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    rm -f "$log"
}
trap cleanup EXIT INT TERM

env $GATE_SERVER_ENV $GATE_DISPLAY_ENV "$server" "$port" >"$log" 2>&1 &
server_pid=$!

i=0
until curl -fsS --max-time 1 "http://127.0.0.1:$port/v1/version" >/dev/null 2>&1; do
    i=$((i + 1))
    [ "$i" -lt 50 ] || { echo "EXITED_REASSERT_FAIL server_not_ready"; exit 1; }
    sleep 0.1
done

response=$(curl -fsS --max-time 5 -H 'Content-Type: application/json' \
    --data '{"command":"'"$root"'/tools/tests/fixtures/exited-hibr/desktop","surface_mode":"external","surface":{"width":80,"height":24}}' \
    "http://127.0.0.1:$port/v1/terminal-sessions")
session_id=$(printf '%s' "$response" | sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p')
[ -n "$session_id" ] || { echo "EXITED_REASSERT_FAIL no_session_id response=$response"; exit 1; }

# The reassert retries every 250 ms; give it a few seconds of them.
sleep 4
detail=$(curl -fsS --max-time 2 "http://127.0.0.1:$port/v1/terminal-sessions/$session_id" || true)
if grep -q "attach reassert signal for session $session_id failed" "$log"; then
    echo "EXITED_REASSERT_FAIL stale_signal_error count=$(grep -c "attach reassert signal for session $session_id failed" "$log")"
    grep "attach reassert signal" "$log" | head -2
    exit 1
fi
case "$detail" in
    *'"process_id"'*) ;;
    *) echo "EXITED_REASSERT_FAIL no_session_detail"; exit 1 ;;
esac
echo "EXITED_REASSERT_PASS session=$session_id"
