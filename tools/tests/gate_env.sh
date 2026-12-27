# Sourced by shell gates (tools/tests/gate_display.sh sources it and runs the
# setup): the environment of every Blit process a gate starts. One rule, the
# same in all three gate languages: tools/tests/gate_env.rb (Ruby),
# tools/tests/gate_env.py (Python) and tools/tests/gate_env.sh (sh).
#
#   1. Start from the gate's own environment minus everything a Blit session,
#      Hibr or systemd puts there: every BLIT_*, HIBR_* and LISTEN_* variable,
#      WAYLAND_DISPLAY, WAYLAND_SOCKET and NOTIFY_SOCKET. PATH, HOME, LANG,
#      TMPDIR, XDG_RUNTIME_DIR and the rest stay.
#   2. BLIT_INPUT_ROOT is an empty directory of this gate's own, so the
#      server opens no real /dev/input device.
#   3. The NAME=value words of BLIT_GATE_SERVER_ENV, the one sanctioned way for
#      an operator to give gate servers a variable.
#   4. What the gate sets itself, which wins over all of the above.
#
#   gate_env_setup                     # gate_display_setup does this
#   env $GATE_SERVER_ENV BLIT_PSF_FONT="$FONT" $GATE_DISPLAY_ENV "$BINARY" "$port" &
#   $GATE_ROOT env $GATE_SERVER_ENV ...  # the same for a server run as root
#   gate_env_cleanup                   # gate_display_cleanup does this
#
# $GATE_SERVER_ENV starts with env's -u options, so it comes first after env,
# and the gate's own NAME=value words come after it -- never as assignments in
# front of env, which step 1 would remove again. $! of `env ... &` is the
# server: env execs it.

# What makes a command root's: sudo, or nothing when the gate is root already
# (a test box may start the gates as the root of a user namespace, without
# sudo in it). gate_has_root: whether that works.
GATE_ROOT='sudo -n'
[ "$(id -u)" != 0 ] || GATE_ROOT=
gate_has_root() { [ -z "$GATE_ROOT" ] || sudo -n true >/dev/null 2>&1; }

# The account without rights: nobody, or daemon where this user namespace has
# no id for nobody.
gate_user() {
	for gate_user_name in nobody daemon; do
		gate_user_id=$(id -u "$gate_user_name" 2>/dev/null) || continue
		awk -v id="$gate_user_id" 'id >= $1 && id < $1 + $3 { found = 1 } END { exit !found }' \
			/proc/self/uid_map && { printf '%s\n' "$gate_user_name"; return 0; }
	done
	return 1
}

# gate_wait_ready PID LOG URL [CURL-ARGUMENT...]: until the server answers.
# Only a wait, it asserts nothing about how fast a start is: half a minute, for
# a loaded host, but over at once when the server is gone. It says what failed.
gate_wait_ready() {
	gate_ready_pid=$1 gate_ready_log=$2 gate_ready_url=$3
	shift 3
	gate_ready_tries=0
	until curl --connect-timeout 1 --max-time 2 --fail --silent --output /dev/null \
			"$@" "$gate_ready_url" 2>/dev/null; do
		gate_ready_tries=$((gate_ready_tries + 1))
		gate_ready_why=
		[ "$gate_ready_tries" -lt 150 ] || gate_ready_why='does not answer'
		# Not kill -0: a server of root's is not this user's to signal.
		case $(sed -n 's/^State:[[:space:]]*//p' "/proc/$gate_ready_pid/status" 2>/dev/null) in
		'' | Z*) gate_ready_why='has ended' ;;
		esac
		if [ -n "$gate_ready_why" ]; then
			echo "GATE_SERVER_FAIL the gate's server $gate_ready_why ($gate_ready_url)" >&2
			tail -n 20 "$gate_ready_log" >&2 2>/dev/null || true
			return 1
		fi
		sleep 0.2
	done
}

gate_env_setup() {
	GATE_ENV_INPUT=$(mktemp -d "${TMPDIR:-/tmp}/blit-gate-no-input.XXXXXX") || return 1
	# awk's ENVIRON names every exported variable exactly, whatever its value
	# holds; the names matched are plain identifiers, so they split cleanly.
	GATE_SERVER_ENV=$(awk 'BEGIN {
		for (name in ENVIRON)
			if (name ~ /^(BLIT_|HIBR_|LISTEN_)/ || name ~ /^(WAYLAND_DISPLAY|WAYLAND_SOCKET|NOTIFY_SOCKET)$/)
				printf "-u %s ", name
	}')
	GATE_SERVER_ENV="${GATE_SERVER_ENV}BLIT_INPUT_ROOT=$GATE_ENV_INPUT ${BLIT_GATE_SERVER_ENV:-}"
}

gate_env_cleanup() {
	[ -n "${GATE_ENV_INPUT:-}" ] && rm -rf "$GATE_ENV_INPUT"
	GATE_ENV_INPUT=
}
