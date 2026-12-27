#!/usr/bin/env bash
set -euo pipefail

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
source "$root/tools/diagnostics/http.sh"

# One of the gates' fixed ports (ADR 0216): the same offset rule as the rest.
. "$root/tools/tests/gate_port.sh"
port=$(gate_port 19830)
ready=$(mktemp "${TMPDIR:-/tmp}/blit-diagnostic-auth-ready.XXXXXX")
out=$(mktemp "${TMPDIR:-/tmp}/blit-diagnostic-auth-output.XXXXXX")
token_file=$(mktemp "${TMPDIR:-/tmp}/blit-diagnostic-auth-token.XXXXXX")
unlink "$ready"
printf '%s\n' diagnostic-test-token >"$token_file"
server_pid=''
cleanup() {
    [ -z "$server_pid" ] || kill "$server_pid" 2>/dev/null || true
    [ -z "$server_pid" ] || wait "$server_pid" 2>/dev/null || true
    unlink "$ready" 2>/dev/null || true
    unlink "$out" 2>/dev/null || true
    unlink "$token_file" 2>/dev/null || true
}
trap cleanup EXIT HUP INT TERM

python3 - "$port" "$ready" <<'PY' &
import http.server
import pathlib
import sys

port = int(sys.argv[1])
ready = pathlib.Path(sys.argv[2])

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.headers.get('Authorization') != 'Bearer diagnostic-test-token':
            self.send_response(401)
            self.end_headers()
            return
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b'authenticated')

    def log_message(self, *_):
        pass

server = http.server.HTTPServer(('127.0.0.1', port), Handler)
ready.touch()
server.serve_forever()
PY
server_pid=$!
# Only a wait: a loaded machine takes seconds to start an interpreter.
for _ in $(seq 300); do
    [ -f "$ready" ] && break
    kill -0 "$server_pid" 2>/dev/null || break
    sleep 0.1
done
[ -f "$ready" ] || { echo "DIAGNOSTIC_AUTH_FAIL its stand-in server on port $port did not start" >&2; exit 1; }

# The file is the one input under test: a token inherited from a Blit session
# would make the client refuse two, so it goes.
unset BLIT_AUTH_TOKEN
BLIT_AUTH_TOKEN_FILE=$token_file
diag_init_auth
diag_curl --fail --silent --show-error \
    "http://127.0.0.1:$port/health" >"$out"
grep -Fx 'authenticated' "$out" ||
    { echo "DIAGNOSTIC_AUTH_FAIL the token of the file was not sent: $(head -c 200 "$out")" >&2; exit 1; }

echo 'DIAGNOSTIC_AUTH_PASS bearer_file=propagated'
