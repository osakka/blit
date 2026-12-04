#!/bin/sh
set -eu
b=/usr/bin/busybox
finish() {
    code=$1
    $b poweroff -f 2>/dev/null || $b halt -f 2>/dev/null || true
    exit "$code"
}
$b mkdir -p /sys /proc /tmp /run /var/lib/blit
$b mount -t sysfs sysfs /sys 2>/dev/null || true
$b mount -t proc proc /proc 2>/dev/null || true
$b mount -t configfs configfs /sys/kernel/config 2>/dev/null || true
$b mkdir -p /sys/kernel/config/vkms/blit/planes/plane0 /sys/kernel/config/vkms/blit/planes/plane1 /sys/kernel/config/vkms/blit/crtcs/crtc0 /sys/kernel/config/vkms/blit/crtcs/crtc1 /sys/kernel/config/vkms/blit/encoders/encoder0 /sys/kernel/config/vkms/blit/encoders/encoder1 /sys/kernel/config/vkms/blit/connectors/connector0 /sys/kernel/config/vkms/blit/connectors/connector1
echo 1 > /sys/kernel/config/vkms/blit/planes/plane0/type
echo 1 > /sys/kernel/config/vkms/blit/planes/plane1/type
echo 1 > /sys/kernel/config/vkms/blit/connectors/connector0/status
echo 1 > /sys/kernel/config/vkms/blit/connectors/connector1/status
$b ln -s /sys/kernel/config/vkms/blit/crtcs/crtc0 /sys/kernel/config/vkms/blit/planes/plane0/possible_crtcs 2>/dev/null || true
$b ln -s /sys/kernel/config/vkms/blit/crtcs/crtc1 /sys/kernel/config/vkms/blit/planes/plane1/possible_crtcs 2>/dev/null || true
$b ln -s /sys/kernel/config/vkms/blit/crtcs/crtc0 /sys/kernel/config/vkms/blit/encoders/encoder0/possible_crtcs 2>/dev/null || true
$b ln -s /sys/kernel/config/vkms/blit/crtcs/crtc1 /sys/kernel/config/vkms/blit/encoders/encoder1/possible_crtcs 2>/dev/null || true
$b ln -s /sys/kernel/config/vkms/blit/encoders/encoder0 /sys/kernel/config/vkms/blit/connectors/connector0/possible_encoders 2>/dev/null || true
$b ln -s /sys/kernel/config/vkms/blit/encoders/encoder1 /sys/kernel/config/vkms/blit/connectors/connector1/possible_encoders 2>/dev/null || true
echo 1 > /sys/kernel/config/vkms/blit/enabled
$b mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
$b mkdir -p /dev/pts
$b mount -t devpts devpts /dev/pts -o gid=5,mode=620,ptmxmode=666 2>/dev/null || $b mount -t devpts devpts /dev/pts 2>/dev/null || true
$b ln -sf pts/ptmx /dev/ptmx
$b ls -l /dev/ptmx /dev/pts/ptmx 2>/dev/null || true
$b ifconfig lo 127.0.0.1 up 2>/dev/null || true
$b mkdir -p /tmp/guest-screenshots /tmp/host-screenshots
$b mount -t 9p -o trans=virtio,version=9p2000.L blitshots /tmp/host-screenshots 2>/dev/null || true

# Hibr is an ELF executable whose interpreter is the host glibc loader, run
# directly, so its loader, libc and the libraries it opens at run time
# (libpng16 for a picture, Gitea #114) go where glibc looks by default; the
# fixture's busybox tree has no /lib64 of its own.
$b mkdir -p /lib64 /usr/lib/x86_64-linux-gnu
$b cp /blit-stage/ld-linux-x86-64.so.2 /lib64/ld-linux-x86-64.so.2
$b cp /blit-stage/libc.so.6 /usr/lib/x86_64-linux-gnu/libc.so.6
$b cp -a /blit-stage/lib/. /usr/lib/x86_64-linux-gnu/

export HIBR_MODPATH=/blit-stage/mods
export HIBR_RC=/blit-stage/blit-console.hibr
export BLIT_SERVER_HOST=127.0.0.1
export BLIT_SERVER_PORT=19191
if [ -e /dev/dri/card1 ]; then
    export BLIT_DRM_DEVICE=/dev/dri/card1
elif [ -e /dev/dri/card0 ]; then
    export BLIT_DRM_DEVICE=/dev/dri/card0
else
    export BLIT_DRM_DEVICE=/dev/dri/card0
fi
if [ -f /blit-stage/fonts/Blit-Terminus16.psf ]; then
    export BLIT_PSF_FONT=/blit-stage/fonts/Blit-Terminus16.psf
    export BLIT_FONT_ROOT=/blit-stage/fonts
fi
export TERM=xterm-256color
export BLIT_KMS_TRACE_PHASES=1
export TMPDIR=/tmp
export HOME=/root
export XDG_STATE_HOME=/tmp/hibr-state
export XDG_CONFIG_HOME=/tmp/hibr-config
export XDG_DATA_HOME=/tmp/hibr-data
export BLIT_KMS_SCREENSHOT_DIR=/tmp/guest-screenshots
export BLIT_KMS_SCREENSHOT_AFTER=30
export BLIT_KMS_TRACE_TIMING=1
$b mkdir -p /root /tmp/hibr-state /tmp/hibr-config /tmp/hibr-data
$b mkdir -p /tmp/hibr-ctl-0
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.input_soak=1 "*) BLIT_INPUT_ONLY_TEST=1; BLIT_INPUT_SOAK_TEST=1 ;;
    *" blit.input_fairness=1 "*) BLIT_INPUT_ONLY_TEST=1; BLIT_INPUT_FAIRNESS_TEST=1 ;;
    *" blit.input_only=1 "*) BLIT_INPUT_ONLY_TEST=1 ;;
esac
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.input_loss=1 "*) BLIT_INPUT_ONLY_TEST=1; BLIT_INPUT_LOSS_TEST=1 ;;
esac
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.hibr_panes=1 "*) BLIT_HIBR_PANES_TEST=1 ;;
esac
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.hibr_relayout=1 "*) BLIT_HIBR_PANES_TEST=1; BLIT_HIBR_RELAYOUT_TEST=1 ;;
    *" blit.hibr_relayout=2 "*) BLIT_HIBR_PANES_TEST=1; BLIT_HIBR_RELAYOUT_TEST=1; BLIT_HIBR_RELAYOUT_STACK=1 ;;
esac
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.hibr_font_sizes=1 "*) BLIT_HIBR_PANES_TEST=1; BLIT_HIBR_FONT_SIZES_TEST=1 ;;
esac
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.hibr_restart=1 "*) BLIT_HIBR_PANES_TEST=1; BLIT_HIBR_RESTART_TEST=1 ;;
esac
BLIT_HIBR_PANE_WORKLOAD=/blit-stage/hibr_window_workload.hibr
pane_provider=
# The #114 check needs a picture wallpaper; Hibr's own is characters.
# DT_WALLIMG's default comes from the environment (wm/settings.hibr).
if [ "${BLIT_HIBR_FONT_SIZES_TEST:-0}" = 1 ]; then
    pane_provider='"DT_WALLIMG":"/blit-stage/themes/meadow.png",'
fi
# For Hibr (Gitea #166): every process, Hibr renames its own with brackets
# ("hold: blit", "supervisor [blit]", "desktop [blit]"), and the supervision
# settings each Hibr process was given.
hibr_process_report() {
    $b ps -o pid,ppid,stat,comm,args 2>/dev/null | $b grep -v " \[k\|kworker\|ksoftirq\|migration\|rcu_\|cpuhp\|idle_inject" || true
    for env in /proc/[0-9]*/environ; do
        pid=${env#/proc/}; pid=${pid%/environ}
        $b grep -q hibr "/proc/$pid/cmdline" 2>/dev/null || continue
        vars=$($b tr '\0' '\n' < "$env" 2>/dev/null | $b grep -E '^(DT_SUPERVISE|DT_TESTIDLE|XDG_STATE_HOME|HOME)=' | $b tr '\n' ' ')
        echo "env $pid: ${vars:-(none of DT_SUPERVISE DT_TESTIDLE XDG_STATE_HOME HOME)}"
    done
}
if [ "${BLIT_HIBR_RESTART_TEST:-0}" = 1 ]; then
    # The lifecycle variant must exercise the real held Hibr desktop and its
    # --join path. The small window workload is intentionally retained for the
    # pane matrix because it is faster and does not claim desktop ownership.
    BLIT_HIBR_PANE_WORKLOAD=/blit-stage/blit-session.hibr
    # The restart check kills Hibr's registered owner (ADR 0051), which only
    # the API provider registers: the packaged default is the terminal
    # provider (b79208c3), whose sessions report owner_pid 0.
    pane_provider='"BLIT_HIBR_PROVIDER":"api","HIBR_LOGLEVEL":"3",'
fi
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.hibr_stock=1 "*)
        BLIT_HIBR_PANE_WORKLOAD=/blit-stage/blit-stock-session.hibr
        $b ln -sf /blit-stage/hibr /usr/bin/hibr
        export HIBR_RC=/blit-stage/blit-hibr-console.hibr
        export DT_LOG=/tmp/hibr-stock.log
        ;;
esac
if [ "${BLIT_INPUT_ONLY_TEST:-0}" = 1 ]; then
    # The input-only gate measures routing and PTY bytes, not framebuffer
    # capture.  Avoid serializing two 1024x768 PPMs on the slow VKMS guest
    # while the synthetic pointer stress stream is running.
    unset BLIT_KMS_SCREENSHOT_DIR
    unset BLIT_KMS_SCREENSHOT_AFTER
    export BLIT_TRACE_KEYS=1
    export BLIT_TRACE_MOUSE_BUTTONS=1
    if [ "${BLIT_INPUT_FAIRNESS_TEST:-0}" = 1 ]; then
        /blit-stage/emit-uinput --flood >/tmp/uinput.log 2>&1 &
    else
        /blit-stage/emit-uinput >/tmp/uinput.log 2>&1 &
    fi
    emit_pid=$!
    echo INPUT_EMITTER_PID=$emit_pid
    # uinput creates the keyboard and both synthetic mice asynchronously.
    # Let all device nodes settle before Blit performs its initial scan; the
    # runtime still retains reconnect scanning for hotplug after startup.
    $b sleep 1
    if [ "${BLIT_INPUT_LOSS_TEST:-0}" = 1 ]; then
        (
            $b sleep 14
            /blit-stage/emit-uinput --hold >/tmp/uinput-reconnect.log 2>&1
        ) &
        echo INPUT_RECONNECT_SCHEDULER_PID=$!
    fi
fi
# Hibr's desktop scripts invoke mkdir as an external command.  The minimal
# fixture uses BusyBox directly, so expose the applet under the name Hibr
# resolves instead of making the fixture fail before its control socket binds.
$b ln -sf /usr/bin/busybox /usr/bin/mkdir
if [ ! -f /blit-stage/lib/ctl.hibr ]; then
    echo HIBR_CONTROL_CLIENT_MISSING
    finish 1
fi
if [ ! -f /blit-stage/hibr_window_workload.hibr ]; then
    echo HIBR_WINDOW_WORKLOAD_MISSING
    finish 1
fi
BLIT_DISPLAY_BACKEND=kms BLIT_BIND_ADDRESS=127.0.0.1 /blit-stage/ld-linux-x86-64.so.2 --library-path /blit-stage:/blit-stage/lib /blit-stage/blit-server 19191 >/tmp/blit.log 2>&1 &
server_pid=$!
echo BLIT_SERVER_PID=$server_pid
ready=0
for n in 1 2 3 4 5 6 7 8 9 10; do
    if $b wget -qO /tmp/server.json http://127.0.0.1:19191/v1/server; then
        ready=1
        break
    fi
    $b sleep 1
done
if [ "$ready" -ne 1 ]; then
    echo SERVER_RESPONSE; $b cat /tmp/server.json 2>/dev/null || true
    echo BLIT_LOG; $b cat /tmp/blit.log
    finish 1
fi
if [ "${BLIT_INPUT_ONLY_TEST:-0}" = 1 ]; then
    # Subscribe before topology/session setup; the synthetic producer can
    # begin emitting while the deterministic layout matrix is running.
    /blit-stage/ws-input-probe >/tmp/stream-input.log 2>&1 &
    stream_probe_pid=$!
    echo INPUT_STREAM_PROBE_PID=$stream_probe_pid
    stream_ready=0
    for stream_attempt in 1 2 3 4 5; do
        if $b grep -q 'subscription_received' /tmp/stream-input.log 2>/dev/null; then
            stream_ready=1
            break
        fi
        $b sleep 1
    done
    if [ "$stream_ready" -ne 1 ]; then
        echo BLIT_INPUT_STREAM_NOT_READY
        finish 1
    fi
fi
topology=$($b wget -qO- http://127.0.0.1:19191/v1/topology)
layout_matrix_pass=1
for layout in 1x1 2x1 1x2 2x2; do
    columns=$(echo "$layout" | $b cut -d x -f 1)
    rows=$(echo "$layout" | $b cut -d x -f 2)
    expected=$((columns * rows * 2))
    layout_response=$(/blit-stage/http-put 19191 /v1/topology "{\"layout\":{\"columns\":$columns,\"rows\":$rows}}")
    pane_count=$(echo "$layout_response" | $b tr ',' '\n' | $b sed -n 's/.*"id":"pane-[^"]*".*/x/p' | $b wc -l)
    echo LAYOUT_$layout; echo "$layout_response"
    if [ "$pane_count" -ne "$expected" ]; then
        layout_matrix_pass=0
    fi
done
topology=$(/blit-stage/http-put 19191 /v1/topology '{"layout":{"columns":1,"rows":1}}')
panes_cmd=$(echo "$topology" | $b tr ',' '\n' | $b sed -n 's/.*"id":"\(pane-[^"]*\)".*/\1/p')
pane1=$(echo "$panes_cmd" | $b sed -n '1p')
pane2=$(echo "$panes_cmd" | $b sed -n '2p')
display1=$(echo "$topology" | $b tr ',' '\n' | $b sed -n 's/.*"display_id":"\([^"]*\)".*/\1/p' | $b sed -n '1p')
display2=$(echo "$topology" | $b tr ',' '\n' | $b sed -n 's/.*"display_id":"\([^"]*\)".*/\1/p' | $b sed -n '2p')
echo TOPOLOGY; echo "$topology"
echo PANES; echo "pane1=$pane1 pane2=$pane2 display1=$display1 display2=$display2"

if [ "$layout_matrix_pass" -ne 1 ]; then
    echo LAYOUT_MATRIX_FAIL
    finish 1
fi
echo LAYOUT_MATRIX_PASS

if [ -z "$pane1" ] || [ -z "$pane2" ] || [ -z "$display1" ] || [ -z "$display2" ]; then
    echo MULTI_DISPLAY_FIXTURE_NOT_READY
    finish 1
fi

if [ "${BLIT_INPUT_ONLY_TEST:-0}" = 1 ]; then
    # Deterministic Blit-only input gate.  The PTY child enables SGR mouse
    # reporting and prints every received byte, so keyboard and pointer
    # routing are observable without involving Hibr.
    if [ ! -x /blit-stage/emit-uinput ] ||
       [ ! -x /blit-stage/pty-input-echo ] ||
       [ ! -x /blit-stage/ws-input-probe ]; then
        echo BLIT_INPUT_HELPERS_MISSING
        finish 1
    fi
    input_soak_args=''
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" = 1 ]; then input_soak_args=',"--soak"'; fi
    $b wget -qO /tmp/input-key.json --post-data="{\"command\":\"/blit-stage/pty-input-echo\",\"arguments\":[\"--key\"$input_soak_args],\"surface_mode\":\"terminal\",\"pane_id\":\"$pane1\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
    $b wget -qO /tmp/input-pointer.json --post-data="{\"command\":\"/blit-stage/pty-input-echo\",\"arguments\":[\"--mouse\",\"--focus\"$input_soak_args],\"surface_mode\":\"terminal\",\"pane_id\":\"$pane2\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
    input_key_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/input-key.json)
    input_pointer_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/input-pointer.json)
    /blit-stage/http-put 19191 /v1/input/routes/input-key "{\"device_id\":\"evdev-keyboard\",\"target_session_id\":\"session-$input_key_id\",\"enabled\":true}" > /tmp/input-key-route.json || true
    /blit-stage/http-put 19191 /v1/input/routes/input-pointer "{\"device_id\":\"evdev-pointer\",\"target_session_id\":\"session-$input_pointer_id\",\"enabled\":true}" > /tmp/input-pointer-route.json || true
    /blit-stage/http-put 19191 /v1/input/routes/input-gamepad "{\"device_id\":\"evdev-gamepad\",\"target_session_id\":\"session-$input_key_id\",\"enabled\":true}" > /tmp/input-gamepad-route.json || true
    input_devices=$($b wget -qO- http://127.0.0.1:19191/v1/input/devices || true)
    echo INPUT_DEVICES; echo "$input_devices"
    if echo "$input_devices" | $b grep -q '"gamepad"'; then
        echo BLIT_INPUT_GAMEPAD_DISCOVERY_PASS
    else
        echo BLIT_INPUT_GAMEPAD_DISCOVERY_FAIL
    fi
    echo BLIT_INPUT_READY
    $b cat /tmp/input-key.json; $b cat /tmp/input-pointer.json
    $b cat /tmp/input-key-route.json; $b cat /tmp/input-pointer-route.json
    $b cat /tmp/input-gamepad-route.json
    input_wait=30
    # The synthetic producer waits eight seconds before its bounded workload.
    # Start the observable probe early instead of adding another fixed guest
    # sleep: the twenty-second probe window below covers the complete producer
    # workload and remains usable on slow TCG hosts.
    [ "${BLIT_INPUT_SOAK_TEST:-0}" = 1 ] && input_wait=1
    input_wait_arg=$($b cat /proc/cmdline 2>/dev/null | $b sed -n 's/.*blit.input_wait=\([0-9][0-9]*\).*/\1/p')
    [ -n "$input_wait_arg" ] && input_wait=$input_wait_arg
    $b sleep "$input_wait"
    echo BLIT_LOG_BEFORE_INPUT_PROBES
    $b cat /tmp/blit.log 2>/dev/null || true
    # The synthetic producer starts before the gateway and waits before
    # emitting events. Poll the observable PTY surfaces with a bounded
    # deadline instead of assuming a fixed sleep covers slow QEMU scheduling.
    input_probe_wait=20
    while [ "$input_probe_wait" -gt 0 ]; do
        key_probe=$($b timeout 3 $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-$input_key_id/cells || true)
        pointer_probe=$($b timeout 3 $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-$input_pointer_id/cells || true)
        if echo "$key_probe" | $b grep -q '"text":"B"' &&
           echo "$pointer_probe" | $b grep -q '"text":"B"'; then
            break
        fi
        $b sleep 1
        input_probe_wait=$((input_probe_wait - 1))
    done
    $b timeout 3 $b wget -qO /tmp/input-key-surface.json http://127.0.0.1:19191/v1/surfaces/surface-$input_key_id/cells || true
    key_text=$($b tr ',' '\n' < /tmp/input-key-surface.json | \
        $b sed -n 's/.*"text":"\([^"]*\)".*/\1/p' | $b tr -d '\n')
    keypad_pass=1
    echo INPUT_KEY_TEXT=$key_text
    echo "$key_text" | $b grep -q 'BYTE 1B' || keypad_pass=0
    echo "$key_text" | $b grep -q 'BYTE 4F' || keypad_pass=0
    echo "$key_text" | $b grep -q 'BYTE 71' || keypad_pass=0
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" = 1 ]; then
        echo BLIT_INPUT_KEYPAD_SOAK_OBSERVED
    elif [ "$keypad_pass" -eq 1 ]; then
        echo BLIT_INPUT_KEYPAD_PASS
    else
        echo BLIT_INPUT_KEYPAD_FAIL
    fi
    echo BLIT_INPUT_SURFACE_KEY
    $b cat /tmp/input-key-surface.json | $b cut -c 1-4000
    echo BLIT_INPUT_SURFACE_POINTER
    pointer_surface=$($b timeout 3 $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-$input_pointer_id/cells || true)
    pointer_text=$(echo "$pointer_surface" | $b tr ',' '\n' | \
        $b sed -n 's/.*"text":"\([^"]*\)".*/\1/p' | $b tr -d '\n')
    echo INPUT_POINTER_TEXT=$pointer_text
    echo "$pointer_surface" | $b cut -c 1-4000
    echo BLIT_INPUT_LOG
    $b cat /tmp/blit.log
    mouse_device_events=$($b grep -c 'evdev mouse events received' /tmp/blit.log || true)
    if [ "${mouse_device_events:-0}" -ge 2 ]; then
        echo BLIT_INPUT_MULTI_MOUSE_PASS
    else
        echo BLIT_INPUT_MULTI_MOUSE_FAIL
    fi
    echo BLIT_INPUT_STREAM
    $b cat /tmp/stream-input.log
    stream_pass=1
    gamepad_pass=1
    $b grep -q "\"session_id\":\"session-$input_key_id\".*\"kind\":\"key\"" /tmp/stream-input.log || stream_pass=0
    $b grep -q '"pressed":false' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"button":0,"pressed":true' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"button":1,"pressed":true' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"button":2,"pressed":true' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"kind":"pointer_wheel"' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"kind":"gamepad_button"' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"kind":"gamepad_axis"' /tmp/stream-input.log || stream_pass=0
    $b grep -q '"session_id":"session-'"$input_key_id"'.*"kind":"gamepad_' /tmp/stream-input.log || gamepad_pass=0
    $b grep -q "\"session_id\":\"session-$input_pointer_id\".*\"kind\":\"pointer_motion\"" /tmp/stream-input.log || stream_pass=0
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" != 1 ] &&
       ! echo "$pointer_text" | $b grep -q 'BYTE 1B'; then stream_pass=0; fi
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" != 1 ] &&
       ! echo "$pointer_text" | $b grep -q 'BYTE 5B'; then stream_pass=0; fi
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" != 1 ] &&
       ! echo "$pointer_text" | $b grep -q 'BYTE 3C'; then stream_pass=0; fi
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" != 1 ] && [ "$keypad_pass" -ne 1 ]; then
        stream_pass=0
    fi
    if [ "$stream_pass" -eq 1 ] && [ "${mouse_device_events:-0}" -ge 2 ]; then
        echo BLIT_INPUT_STREAM_PASS
    else
        echo BLIT_INPUT_STREAM_FAIL
    fi
    if [ "$gamepad_pass" -eq 1 ] && $b grep -q 'evdev gamepad events received' /tmp/blit.log; then
        echo BLIT_INPUT_GAMEPAD_PASS
    else
        echo BLIT_INPUT_GAMEPAD_FAIL
    fi
    raw_runtime=$($b wget -qO- http://127.0.0.1:19191/v1/diagnostics/runtime || true)
    raw_mouse_events=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_mouse_events":\([0-9][0-9]*\).*/\1/p')
    raw_mouse_syncs=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_mouse_syncs":\([0-9][0-9]*\).*/\1/p')
    raw_mouse_motion=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_mouse_motion_events":\([0-9][0-9]*\).*/\1/p')
    raw_mouse_buttons=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_mouse_button_events":\([0-9][0-9]*\).*/\1/p')
    raw_mouse_repeats=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_mouse_button_repeats_ignored":\([0-9][0-9]*\).*/\1/p')
    raw_mouse_coalesced=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_mouse_button_state_coalesced":\([0-9][0-9]*\).*/\1/p')
    raw_budget_yields=$(echo "$raw_runtime" | $b sed -n 's/.*"evdev_service_budget_yields":\([0-9][0-9]*\).*/\1/p')
    echo "BLIT_INPUT_RAW_EVDEV events=${raw_mouse_events:-0} syncs=${raw_mouse_syncs:-0} motion=${raw_mouse_motion:-0} buttons=${raw_mouse_buttons:-0} repeats_ignored=${raw_mouse_repeats:-0} state_coalesced=${raw_mouse_coalesced:-0} budget_yields=${raw_budget_yields:-0}"
    if [ "${raw_mouse_events:-0}" -gt 0 ] &&
       [ "${raw_mouse_syncs:-0}" -gt 0 ] &&
       [ "${raw_mouse_motion:-0}" -gt 0 ] &&
       [ "${raw_mouse_buttons:-0}" -gt 0 ]; then
        echo BLIT_INPUT_RAW_EVDEV_PASS
    else
        echo BLIT_INPUT_RAW_EVDEV_FAIL
    fi
    if [ "${BLIT_INPUT_FAIRNESS_TEST:-0}" = 1 ]; then
        if [ "${raw_budget_yields:-0}" -gt 0 ]; then
            echo BLIT_INPUT_FAIRNESS_PASS
        else
            echo BLIT_INPUT_FAIRNESS_FAIL
        fi
    fi
    pointer_button_trace=$($b wget -qO- \
        'http://127.0.0.1:19191/v1/diagnostics/trace?kind=pointer_button&limit=128' || true)
    echo BLIT_INPUT_POINTER_BUTTON_TRACE
    echo "$pointer_button_trace"
    pointer_button_trace_pass=1
    echo "$pointer_button_trace" | $b grep -q '"kind":"pointer_button"' || pointer_button_trace_pass=0
    echo "$pointer_button_trace" | $b grep -q 'device=evdev-pointer' || pointer_button_trace_pass=0
    echo "$pointer_button_trace" | $b grep -q "target_session=$input_pointer_id" || pointer_button_trace_pass=0
    if [ "$pointer_button_trace_pass" -eq 1 ]; then
        echo BLIT_INPUT_POINTER_BUTTON_TRACE_PASS
    else
        echo BLIT_INPUT_POINTER_BUTTON_TRACE_FAIL
    fi
    if [ "${raw_mouse_repeats:-0}" -gt 0 ]; then
        echo BLIT_INPUT_MOUSE_REPEAT_PASS
    else
        echo BLIT_INPUT_MOUSE_REPEAT_FAIL
    fi
    if [ "${raw_mouse_coalesced:-0}" -gt 0 ]; then
        echo BLIT_INPUT_MULTI_MOUSE_BUTTON_STATE_PASS
    else
        echo BLIT_INPUT_MULTI_MOUSE_BUTTON_STATE_FAIL
    fi
    if [ "${BLIT_INPUT_LOSS_TEST:-0}" = 1 ]; then
        echo BLIT_INPUT_ROUTES_AFTER_DEVICE_LOSS
        echo BLIT_INPUT_ROUTE_TARGET_SESSIONS
        for target_session in 1 2; do
            $b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$target_session" || true
        done
        routes_after_loss=$($b wget -qO- http://127.0.0.1:19191/v1/input/routes)
        diagnostics_after_loss=$($b wget -qO- http://127.0.0.1:19191/v1/diagnostics)
        echo "$routes_after_loss"
        echo "$diagnostics_after_loss"
        loss_pass=1
        # QEMU also exposes its baseline keyboard and mouse. The synthetic
        # devices therefore exercise compaction while a live target keeps its
        # route enabled. The soak helper intentionally exits after its bounded
        # workload, so a stopped target must have its route disabled by the
        # session lifecycle; both outcomes are asserted explicitly.
        target_one_state=$($b wget -qO- http://127.0.0.1:19191/v1/terminal-sessions/1 |
            $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
        target_two_state=$($b wget -qO- http://127.0.0.1:19191/v1/terminal-sessions/2 |
            $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
        if [ "$target_one_state" = running ]; then
            echo "$routes_after_loss" | $b grep -q '"id":"input-key".*"device_id":"evdev-keyboard".*"enabled":true' || loss_pass=0
            echo "$routes_after_loss" | $b grep -q '"id":"input-gamepad".*"device_id":"evdev-gamepad".*"enabled":true' || loss_pass=0
        else
            echo "$routes_after_loss" | $b grep -q '"id":"input-key".*"device_id":"evdev-keyboard".*"enabled":false' || loss_pass=0
            echo "$routes_after_loss" | $b grep -q '"id":"input-gamepad".*"device_id":"evdev-gamepad".*"enabled":false' || loss_pass=0
        fi
        if [ "$target_two_state" = running ]; then
            echo "$routes_after_loss" | $b grep -q '"id":"input-pointer".*"device_id":"evdev-pointer".*"enabled":true' || loss_pass=0
        else
            echo "$routes_after_loss" | $b grep -q '"id":"input-pointer".*"device_id":"evdev-pointer".*"enabled":false' || loss_pass=0
        fi
        echo "$diagnostics_after_loss" | $b grep -q '"keyboards":[1-9]' || loss_pass=0
        echo "$diagnostics_after_loss" | $b grep -q '"pointers":[1-9]' || loss_pass=0
        $b grep -q 'evdev keyboard disappeared:' /tmp/blit.log || loss_pass=0
        $b grep -q 'evdev mouse disappeared:' /tmp/blit.log || loss_pass=0
        $b grep -q 'evdev keyboard reconnected:' /tmp/blit.log || loss_pass=0
        $b grep -q 'evdev mouse reconnected:' /tmp/blit.log || loss_pass=0
        $b grep -q '"code":"input_device_lost"' /tmp/stream-input.log || loss_pass=0
        $b grep -q '"code":"input_device_reconnected"' /tmp/stream-input.log || loss_pass=0
        if [ "$loss_pass" -eq 1 ]; then
            echo BLIT_INPUT_DEVICE_LOSS_PASS
        else
            echo BLIT_INPUT_DEVICE_LOSS_FAIL
        fi
    fi
    if [ "${BLIT_INPUT_SOAK_TEST:-0}" = 1 ]; then
        [ "$stream_pass" -eq 1 ] || { echo BLIT_INPUT_RENDER_SOAK_FAIL; finish 1; }
        [ "${mouse_device_events:-0}" -ge 2 ] || { echo BLIT_INPUT_RENDER_SOAK_FAIL; finish 1; }
        echo BLIT_INPUT_RENDER_SOAK_PASS
    fi
    finish 0
fi

if [ "${BLIT_HIBR_PANES_TEST:-0}" = 1 ]; then
    # Exercise the production orchestration shape: one held primary desktop
    # and three --join clients, each bound to a Blit-owned pane.
    topology=$(/blit-stage/http-put 19191 /v1/topology \
        '{"layout":{"columns":2,"rows":2}}')
    panes_cmd=$(echo "$topology" | $b tr ',' '\n' |
        $b sed -n 's/.*"id":"\(pane-[^"]*\)".*/\1/p')
    pane1=$(echo "$panes_cmd" | $b sed -n '1p')
    pane2=$(echo "$panes_cmd" | $b sed -n '2p')
    pane3=$(echo "$panes_cmd" | $b sed -n '3p')
    pane4=$(echo "$panes_cmd" | $b sed -n '4p')
    pane5=$(echo "$panes_cmd" | $b sed -n '5p')
    echo HIBR_PANE_MATRIX_TOPOLOGY; echo "$topology"
    if [ -z "$pane1" ] || [ -z "$pane2" ] ||
       [ -z "$pane3" ] || [ -z "$pane4" ]; then
        echo HIBR_PANE_MATRIX_NOT_READY
        finish 1
    fi
    # Keep argument construction explicit: it is part of the acceptance
    # evidence for primary versus auxiliary Hibr invocation.
    $b wget -qO /tmp/hibr-pane-1.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$BLIT_HIBR_PANE_WORKLOAD\",\"--session\",\"blit\",\"--name\",\"display-47\"],\"environment\":{$pane_provider\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"DT_LOG\":\"/tmp/hibr-pane-1.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane1\",\"surface\":{\"width\":64,\"height\":24}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
    primary_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/hibr-pane-1.json)
    $b sleep 3
    $b wget -qO /tmp/hibr-pane-2.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$BLIT_HIBR_PANE_WORKLOAD\",\"--session\",\"blit\",\"--join\",\"--name\",\"$pane2\"],\"environment\":{$pane_provider\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"DT_LOG\":\"/tmp/hibr-pane-2.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane2\",\"surface\":{\"width\":64,\"height\":24}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
    $b wget -qO /tmp/hibr-pane-3.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$BLIT_HIBR_PANE_WORKLOAD\",\"--session\",\"blit\",\"--join\",\"--name\",\"$pane3\"],\"environment\":{$pane_provider\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"DT_LOG\":\"/tmp/hibr-pane-3.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane3\",\"surface\":{\"width\":64,\"height\":24}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
    $b wget -qO /tmp/hibr-pane-4.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$BLIT_HIBR_PANE_WORKLOAD\",\"--session\",\"blit\",\"--join\",\"--name\",\"$pane4\"],\"environment\":{$pane_provider\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"DT_LOG\":\"/tmp/hibr-pane-4.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane4\",\"surface\":{\"width\":64,\"height\":24}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
    $b sleep 10
    pane_matrix_pass=1
    echo HIBR_PANE_MATRIX_SESSIONS
    for n in 1 2 3 4; do
        session_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' "/tmp/hibr-pane-$n.json")
        session_detail=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$session_id")
        state=$(echo "$session_detail" |
            $b sed -n 's/.*"state":"\([^\"]*\)".*/\1/p')
        surface_revision=$(echo "$session_detail" |
            $b sed -n 's/.*"surface_revision":\([0-9][0-9]*\).*/\1/p')
        surface_json=$($b wget -qO- \
            "http://127.0.0.1:19191/v1/surfaces/surface-$session_id/cells")
        cell_count=$(echo "$surface_json" | $b tr ',' '\n' |
            $b grep -c '"x":' || true)
        echo "pane$n session=$session_id state=$state surface_revision=${surface_revision:-0} cells=$cell_count"
        [ "$state" = running ] || pane_matrix_pass=0
        [ "${surface_revision:-0}" -ge 2 ] || pane_matrix_pass=0
        [ "${cell_count:-0}" -gt 0 ] || pane_matrix_pass=0
    done
    if [ "$pane_matrix_pass" -ne 1 ]; then
        echo HIBR_PANE_MATRIX_START_RESPONSES
        for n in 1 2 3 4; do
            echo "pane$n"; $b cat "/tmp/hibr-pane-$n.json" 2>/dev/null || true
            session_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' "/tmp/hibr-pane-$n.json")
            echo "surface$n"
            $b wget -qO- "http://127.0.0.1:19191/v1/surfaces/surface-$session_id/cells" 2>/dev/null |
                $b cut -c 1-3000 || true
        done
        echo HIBR_PANE_MATRIX_LOGS
        $b find /tmp -maxdepth 2 -type f -name '*.log' -print \
            -exec $b sh -c 'echo --- "$1"; cat "$1"' sh {} \; 2>/dev/null || true
    fi
    # Gitea #114: at odd cell heights (17, 19) every Hibr view once dropped
    # its wallpaper and never sent it again. Step the cell height and
    # require every view to hold a picture at each size.
    # Gitea #147 (Hibr #409, fixed in 0.99.556): a font change grows or
    # shrinks every view's grid; Hibr must keep the views' arrangement, so
    # no two views overlap after the change, and 22 -> 16 -> 22 ends where
    # it began. The rectangles are Hibr's own: hold clients.
    if [ "${BLIT_HIBR_RELAYOUT_TEST:-0}" = 1 ] && [ "$pane_matrix_pass" -eq 1 ]; then
        hold_clients() {
            /blit-stage/hibr -c 'mod load /usr/lib/hibr/hold.so; hold clients blit' 2>&1 |
                $b sort
        }
        relayout_pass=1
        step=0
        for size in 22 16 22; do
            step=$((step + 1))
            /blit-stage/http-put 19191 /v1/fonts "{\"size_px\":$size}" \
                > /tmp/relayout-font-$step.json 2>&1 || true
            $b sleep 60
            # Variant 2: a join directly below the primary, columns in
            # common, and another to the right of that one, so the bottom
            # edge's follow and a moved view carrying its neighbour are
            # both exercised (Hibr #409's own shape).
            if [ "$step" -eq 1 ] && [ "${BLIT_HIBR_RELAYOUT_STACK:-0}" = 1 ]; then
                hold_clients > /tmp/relayout-0.txt
                prim_rows=$($b awk '$6 == 1 { print $4 }' /tmp/relayout-0.txt)
                below_cols=$($b awk '$1 == "pane-display-49-3" { print $5 }' /tmp/relayout-0.txt)
                /blit-stage/hibr -c "mod load /usr/lib/hibr/hold.so; hold move blit pane-display-49-3 $prim_rows 0; hold move blit pane-display-49-2 $prim_rows $below_cols" 2>&1 || true
                $b sleep 30
            fi
            hold_clients > /tmp/relayout-$step.txt
            echo "HIBR_RELAYOUT step=$step size=$size"
            $b cat /tmp/relayout-$step.txt
            # Overlap: two clients' rectangles intersect, unless they are
            # the same rectangle (a mirror).
            overlaps=$($b awk 'NF >= 5 && $2 ~ /^-?[0-9]+$/ {
                    n++; r[n]=$2; c[n]=$3; h[n]=$4; w[n]=$5; id[n]=$1 }
                END { for (i = 1; i <= n; i++) for (j = i + 1; j <= n; j++) {
                    if (r[i]==r[j] && c[i]==c[j] && h[i]==h[j] && w[i]==w[j]) continue
                    if (r[i] < r[j]+h[j] && r[j] < r[i]+h[i] &&
                        c[i] < c[j]+w[j] && c[j] < c[i]+w[i])
                        printf "%s/%s ", id[i], id[j] } }' /tmp/relayout-$step.txt)
            echo "overlaps: ${overlaps:-none}"
            [ -z "$overlaps" ] || relayout_pass=0
            [ "$($b grep -c . /tmp/relayout-$step.txt)" -ge 4 ] || relayout_pass=0
        done
        if ! $b cmp -s /tmp/relayout-1.txt /tmp/relayout-3.txt; then
            echo "HIBR_RELAYOUT_NOT_RESTORED"
            relayout_pass=0
        fi
        if [ "$relayout_pass" -eq 1 ]; then
            echo HIBR_RELAYOUT_PASS
            finish 0
        fi
        echo HIBR_RELAYOUT_FAIL
        finish 1
    fi
    if [ "${BLIT_HIBR_FONT_SIZES_TEST:-0}" = 1 ] && [ "$pane_matrix_pass" -eq 1 ]; then
        pane_images() {
            out=
            for n in 1 2 3 4; do
                sid=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' "/tmp/hibr-pane-$n.json")
                img=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$sid" 2>/dev/null |
                    $b sed -n 's/.*"graphics_memory":{[^}]*"images":\([0-9][0-9]*\).*/\1/p')
                out="$out ${img:-0}"
            done
            echo "$out"
        }
        all_held() {
            for v in $1; do [ "$v" -ge 1 ] || return 1; done
        }
        font_sizes_pass=1
        for size in 16 17 18 19 20; do
            /blit-stage/http-put 19191 /v1/fonts "{\"size_px\":$size}" \
                > /tmp/font-$size.json 2>&1 || true
            cells=$($b sed -n 's/.*"cell_pixels":{\([^}]*\)}.*/\1/p' /tmp/font-$size.json)
            # Hibr deletes and re-sends its pictures after a resize; under
            # QEMU without KVM that takes a while. Settle, then wait for
            # every view to hold one, up to 5 minutes.
            $b sleep 30
            waited=30
            images=$(pane_images)
            until all_held "$images" || [ "$waited" -ge 300 ]; do
                $b sleep 10
                waited=$((waited + 10))
                images=$(pane_images)
            done
            echo "HIBR_FONT_SIZE size=$size cells={$cells} images_per_view=$images waited=${waited}s"
            all_held "$images" || font_sizes_pass=0
        done
        if [ "$font_sizes_pass" -eq 1 ]; then
            echo HIBR_FONT_SIZES_PASS
            finish 0
        fi
        echo HIBR_FONT_SIZES_FAIL
        finish 1
    fi
    if [ "${BLIT_HIBR_RESTART_TEST:-0}" = 1 ] && [ "$pane_matrix_pass" -eq 1 ]; then
        primary_session_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/hibr-pane-1.json)
        # Kill only a desktop that has started: until Hibr's desktop has
        # drawn (the adapter's owner_painted) the session's program has not
        # become its supervisor, and killing it ends the session and every
        # join with it. A fixed wait made that race; under QEMU without KVM
        # the desktop's start takes far longer than it did (Gitea #166).
        waited=0
        while :; do
            primary_detail=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$primary_session_id" 2>/dev/null || true)
            case "$primary_detail" in *'"owner_painted":true'*) break ;; esac
            [ "$waited" -lt 900 ] || break
            $b sleep 5
            waited=$((waited + 5))
        done
        # And Hibr's supervisor does not restart a desktop that dies within
        # 10 s of being started: the kill lands 10 s after it exists.
        supervisor_seen=
        while [ "$waited" -lt 900 ]; do
            for c in /proc/[0-9]*/cmdline; do
                case "$($b tr '\0' ' ' < "$c" 2>/dev/null)" in
                    *"supervisor [blit]"*) supervisor_seen=1 ;;
                esac
            done
            [ -z "$supervisor_seen" ] || break
            $b sleep 5
            waited=$((waited + 5))
        done
        $b sleep 10
        waited=$((waited + 10))
        primary_detail=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$primary_session_id" 2>/dev/null || true)
        owner_now=$(echo "$primary_detail" | $b sed -n 's/.*"owner_pid":\([0-9][0-9]*\).*/\1/p')
        echo "HIBR_PRIMARY_OWNER pid=$owner_now is: $($b tr '\0' ' ' < "/proc/$owner_now/cmdline" 2>/dev/null) supervisor=${supervisor_seen:-none}"
        echo "HIBR_PRIMARY_DESKTOP_UP waited=${waited}s owner=$(echo "$primary_detail" | $b sed -n 's/.*"owner_pid":\([0-9][0-9]*\).*/\1/p') painted=$(echo "$primary_detail" | $b sed -n 's/.*"owner_painted":\([a-z]*\).*/\1/p')"
        primary_pid=$(echo "$primary_detail" |
            $b sed -n 's/.*"process_id"[ ]*:[ ]*\([0-9][0-9]*\).*/\1/p')
        desktop_pid=$(echo "$primary_detail" |
            $b sed -n 's/.*"owner_pid":\([0-9][0-9]*\).*/\1/p')
        # The adapter's owner registration is the authoritative identity. A
        # process name is not stable across Hibr builds and previously made
        # this gate report a Blit failure before it ever tested restart.
        [ "$desktop_pid" != "$primary_pid" ] || desktop_pid=
        restart_pass=1
        [ -n "$desktop_pid" ] || restart_pass=0
        joins_before_restart=
        for n in 2 3 4; do
            sid=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' "/tmp/hibr-pane-$n.json")
            st=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$sid" 2>/dev/null |
                $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
            joins_before_restart="$joins_before_restart pane$n=$st"
        done
        echo HIBR_JOINS_BEFORE_RESTART$joins_before_restart
        # For Hibr: the process tree the restart check kills into (is the
        # registered owner the hold program's child, the supervisor, or its
        # grandchild, the desktop?).
        echo HIBR_PROCESS_TREE owner=$desktop_pid session_process=$primary_pid
        hibr_process_report
        # For Hibr: is the owner spinning or blocked, and on what?
        if [ -n "$desktop_pid" ] && [ -d "/proc/$desktop_pid" ]; then
            echo "HIBR_OWNER_STATE pid=$desktop_pid"
            echo "utime $($b cut -d ' ' -f 14 "/proc/$desktop_pid/stat")"
            for i in 1 2 3; do
                echo "wchan $($b cat "/proc/$desktop_pid/wchan" 2>/dev/null) syscall $($b cat "/proc/$desktop_pid/syscall" 2>/dev/null)"
                $b sleep 0.5
            done
            echo "utime $($b cut -d ' ' -f 14 "/proc/$desktop_pid/stat") (1.5 s later)"
            $b ls -l "/proc/$desktop_pid/fd" 2>/dev/null || true
        fi
        if [ "$restart_pass" -eq 1 ]; then
            echo HIBR_PRIMARY_RESTART_TARGET pid=$desktop_pid process_id=$primary_pid
            $b kill -SEGV "$desktop_pid" 2>/dev/null || restart_pass=0
            $b sleep 2
            echo HIBR_PROCESS_TREE_AFTER_KILL
            hibr_process_report
            $b sleep 13
        fi
        restart_state=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$primary_session_id" |
            $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
        [ "$restart_state" = running ] || restart_pass=0
        if [ "$restart_pass" -eq 1 ]; then
            echo HIBR_PRIMARY_RESTART_PASS
        else
            echo HIBR_PRIMARY_RESTART_FAIL target=$desktop_pid process_id=$primary_pid state=$restart_state detail="$primary_detail"
            pane_matrix_pass=0
        fi
        join_reconnect_pass=1
        # Each pane's state after the restart, before any join is touched:
        # on a failure it tells a join lost to the restart from one lost to
        # the kill below.
        join_states_before=
        for n in 2 3 4; do
            sid=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' "/tmp/hibr-pane-$n.json")
            st=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$sid" 2>/dev/null |
                $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
            join_states_before="$join_states_before pane$n=$st"
        done
        join_kill_status=
        join_session_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/hibr-pane-2.json)
        join_detail=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$join_session_id" 2>/dev/null || true)
        join_pid=$(echo "$join_detail" |
            $b sed -n 's/.*"process_id"[ ]*:[ ]*\([0-9][0-9]*\).*/\1/p')
        [ -n "$join_pid" ] || join_reconnect_pass=0
        if [ "$join_reconnect_pass" -eq 1 ]; then
            $b kill -KILL "$join_pid" 2>/dev/null || { join_reconnect_pass=0; join_kill_status=failed; }
            $b sleep 3
        fi
        join_state=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$join_session_id" |
            $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
        primary_after_join=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$primary_session_id" |
            $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
        [ "$join_state" = failed ] || join_reconnect_pass=0
        [ "$primary_after_join" = running ] || join_reconnect_pass=0
        if [ "$join_reconnect_pass" -eq 1 ] && [ -n "$pane5" ]; then
            $b wget -qO /tmp/hibr-pane-rejoin.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$BLIT_HIBR_PANE_WORKLOAD\",\"--session\",\"blit\",\"--join\",\"--name\",\"$pane5\"],\"environment\":{$pane_provider\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"DT_LOG\":\"/tmp/hibr-pane-rejoin.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane5\",\"surface\":{\"width\":64,\"height\":24}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
            rejoin_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/hibr-pane-rejoin.json)
            $b sleep 8
            rejoin_state=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$rejoin_id" |
                $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
            [ "$rejoin_state" = running ] || join_reconnect_pass=0
        else
            join_reconnect_pass=0
        fi
        if [ "$join_reconnect_pass" -eq 1 ]; then
            echo HIBR_JOIN_RECONNECT_PASS
        else
            echo HIBR_JOIN_RECONNECT_FAIL join_pid=$join_pid join_state=$join_state primary_state=$primary_after_join rejoin_state=${rejoin_state:-} before:$join_states_before kill=${join_kill_status:-sent} pane5=${pane5:-}
            echo HIBR_JOIN_REJOIN_RESPONSE; $b cat /tmp/hibr-pane-rejoin.json 2>/dev/null || true; echo
            # The supervisor writes a line to the session's desktop.log for
            # each death of the desktop, and whether it starts it again.
            for log in $($b find / \( -path /proc -o -path /sys \) -prune -o -name desktop.log -print 2>/dev/null); do
                echo "--- $log"; $b tail -30 "$log"
            done
            echo HIBR_JOIN_DETAIL; echo "$join_detail"
            $b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$join_session_id" 2>/dev/null || true; echo
            for log in /tmp/hibr-pane-1.log /tmp/hibr-pane-2.log /tmp/hibr-pane-3.log; do
                echo "--- $log"; $b tail -40 "$log" 2>/dev/null || true
            done
            echo "--- /tmp/blit.log"; $b grep -v "KMS phase\|KMS present" /tmp/blit.log 2>/dev/null | $b tail -60 || true
            pane_matrix_pass=0
        fi
    fi
    final_topology=$($b wget -qO- http://127.0.0.1:19191/v1/topology)
    echo HIBR_PANE_MATRIX_FINAL_TOPOLOGY; echo "$final_topology"
    surface_count=$(echo "$final_topology" | $b tr ',' '\n' |
        $b sed -n 's/.*"surface_id":"surface-[0-9][0-9]*".*/x/p' | $b wc -l)
    expected_surface_count=4
    [ "${BLIT_HIBR_RESTART_TEST:-0}" = 1 ] && expected_surface_count=5
    [ "$surface_count" -eq "$expected_surface_count" ] || pane_matrix_pass=0
    if [ "$pane_matrix_pass" -eq 1 ]; then
        echo HIBR_PANE_MATRIX_PASS
        finish 0
    fi
    echo HIBR_PANE_MATRIX_FAIL
    finish 1
fi

$b wget -qO /tmp/probe.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"--agent\",\"/blit-stage/blit-adapter-probe.hibr\"],\"surface_mode\":\"external\",\"display_id\":\"$display1\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
$b sleep 2
echo PROBE; $b cat /tmp/probe.json 2>/dev/null || true
echo PROBE_SURFACE; $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-1/cells | $b cut -c 1-1000

$b touch /tmp/primary.json /tmp/join.json
primary_script=/blit-stage/blit-session.hibr
join_script=/blit-stage/blit-session.hibr
case " $($b cat /proc/cmdline 2>/dev/null || true) " in
    *" blit.hibr_window_control=1 "*)
        primary_script=/blit-stage/hibr_window_workload.hibr
        join_script=/blit-stage/hibr_window_workload.hibr
        ;;
esac
$b wget -qO /tmp/primary.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$primary_script\",\"--session\",\"blit\",\"--name\",\"$display1\"],\"environment\":{\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"CP_THEME\":\"retro_car\",\"DT_CTL\":\"1\",\"DT_CTLPATH\":\"/tmp/hibr-ctl-0/blit.ctl\",\"DT_LOG\":\"/tmp/primary-hibr.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane1\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
primary_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/primary.json)
ready=0
for n in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    primary_state=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$primary_id" 2>/dev/null || true)
    state=$(echo "$primary_state" | $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
    surface_revision=$(echo "$primary_state" | $b sed -n 's/.*"surface_revision":\([0-9][0-9]*\).*/\1/p')
    if [ "$state" = running ] && [ "${surface_revision:-0}" -ge 2 ]; then
        ready=1
        break
    fi
    $b sleep 1
done
if [ "$ready" -ne 1 ]; then
    echo PRIMARY_NOT_READY
    echo "$primary_state"
    echo PRIMARY_SURFACE
    $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-$primary_id/cells 2>/dev/null |
        $b cut -c 1-6000 || true
    echo PRIMARY_HIBR_LOG
    $b cat /tmp/primary-hibr.log 2>/dev/null || true
    echo HIBR_ADAPTER_ENV
    $b cat /tmp/blit-adapter-env.log 2>/dev/null || true
    echo HIBR_STATE_FILES
    $b find /tmp/hibr-state -type f -maxdepth 4 -print -exec $b cat {} \; 2>/dev/null || true
    echo BLIT_LOG; $b cat /tmp/blit.log
    exec $b sh
fi
$b wget -qO /tmp/join.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"$join_script\",\"--session\",\"blit\",\"--join\",\"--name\",\"$display2\"],\"environment\":{\"BLIT_HIBR_ADAPTER\":\"/blit-stage/mods/console-blit.so\",\"DT_LOG\":\"/tmp/hibr-join.log\"},\"surface_mode\":\"terminal\",\"pane_id\":\"$pane2\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
join_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/join.json)
$b sleep 8
ready=0
for n in 1 2 3 4 5 6 7 8 9 10; do
    primary_state=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$primary_id" 2>/dev/null || true)
    join_state=$($b wget -qO- "http://127.0.0.1:19191/v1/terminal-sessions/$join_id" 2>/dev/null || true)
    primary_running=$(echo "$primary_state" | $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
    join_running=$(echo "$join_state" | $b sed -n 's/.*"state":"\([^"]*\)".*/\1/p')
    if [ "$primary_running" = running ] && [ "$join_running" = running ]; then
        ready=1
        break
    fi
    $b sleep 1
done
echo PRIMARY; $b cat /tmp/primary.json 2>/dev/null || true
echo JOIN; $b cat /tmp/join.json 2>/dev/null || true
echo PRIMARY_STATE; echo "$primary_state"
echo JOIN_STATE; echo "$join_state"

# Exercise Hibr's released desktop control path against the same held session
# used by the primary and joined clients.  Blit owns transport and panes;
# Hibr owns desktop/display placement and reports its authoritative topology.
echo HIBR_CONTROL_SOCKETS
$b find /tmp -type s -print 2>/dev/null || true
control_displays_pass=1
control_displays=
for n in 1 2 3 4 5 6 7 8 9 10; do
    control_displays=$(/blit-stage/hibr /blit-stage/lib/ctl.hibr --session blit displays 2>/tmp/hibr-control.err || true)
    echo "$control_displays" | $b grep -q '"ok":true' || control_displays=
    [ -n "$control_displays" ] && break
    $b sleep 1
done
echo HIBR_CONTROL_DISPLAYS; echo "$control_displays"
echo "$control_displays" | $b grep -q '"ok":true' || control_displays_pass=0
echo "$control_displays" | $b grep -q "\"name\":\"$display1\"" || control_displays_pass=0
echo "$control_displays" | $b grep -q "\"name\":\"$display2\"" || control_displays_pass=0
if [ "$control_displays_pass" -ne 1 ]; then
    echo HIBR_CONTROL_DISPLAYS_FAIL
    $b cat /tmp/hibr-control.err 2>/dev/null || true
    echo HIBR_ADAPTER_ENV
    $b cat /tmp/blit-adapter-env.log 2>/dev/null || true
    echo HIBR_STATE_FILES
    $b find /tmp/hibr-state -maxdepth 4 -type f -print -exec $b cat {} \; 2>/dev/null || true
    echo PRIMARY_HIBR_LOG
    $b cat /tmp/primary-hibr.log 2>/dev/null || true
fi
control_windows=$(/blit-stage/hibr /blit-stage/lib/ctl.hibr --session blit windows 2>/tmp/hibr-control-windows.err || true)
echo HIBR_CONTROL_WINDOWS; echo "$control_windows"
window_id=$(echo "$control_windows" | $b sed -n 's/.*"id":\([0-9][0-9]*\).*/\1/p' | $b sed -n '1p')
window_control_pass=0
if [ -n "$window_id" ]; then
    move_window=$(/blit-stage/hibr /blit-stage/lib/ctl.hibr --session blit move "$window_id" "$display2" 2>/tmp/hibr-control-move.err || true)
    resize_window=$(/blit-stage/hibr /blit-stage/lib/ctl.hibr --session blit resize "$window_id" 20 60 2>/tmp/hibr-control-resize.err || true)
    focus_window=$(/blit-stage/hibr /blit-stage/lib/ctl.hibr --session blit focus "$window_id" 2>/tmp/hibr-control-focus.err || true)
    echo HIBR_CONTROL_MOVE; echo "$move_window"
    echo HIBR_CONTROL_RESIZE; echo "$resize_window"
    echo HIBR_CONTROL_FOCUS; echo "$focus_window"
    echo "$move_window" | $b grep -q '"ok":true' &&
        echo "$resize_window" | $b grep -q '"ok":true' &&
        echo "$focus_window" | $b grep -q '"ok":true' && window_control_pass=1
else
    echo HIBR_CONTROL_WINDOWS_EMPTY
    # The stock desktop session deliberately starts without application
    # windows.  That is a valid primary/join acceptance result; the
    # move/resize/focus contract is asserted separately by the explicit
    # blit.hibr_window_control=1 workload.
    case " $($b cat /proc/cmdline 2>/dev/null || true) " in
        *" blit.hibr_window_control=1 "*) ;;
        *) window_control_pass=1 ;;
    esac
fi
if [ "$control_displays_pass" -ne 1 ]; then
    echo HIBR_CONTROL_BLOCKED
    finish 1
fi
keyboard_route=$(/blit-stage/http-put 19191 /v1/input/routes/keyboard-primary '{"device_id":"evdev-keyboard","target_session_id":"session-2","enabled":true}' || true)
pointer_route=$(/blit-stage/http-put 19191 /v1/input/routes/pointer-join '{"device_id":"evdev-pointer","target_session_id":"session-3","enabled":true}' || true)
routes=$($b wget -qO- http://127.0.0.1:19191/v1/input/routes)
echo INPUT_ROUTES; echo "$routes"
input_routes_pass=1
echo "$routes" | $b grep -q '"id":"keyboard-primary"' || input_routes_pass=0
echo "$routes" | $b grep -q '"target_session_id":"session-2"' || input_routes_pass=0
echo "$routes" | $b grep -q '"id":"pointer-join"' || input_routes_pass=0
echo "$routes" | $b grep -q '"target_session_id":"session-3"' || input_routes_pass=0

    # Leave the primary keyboard route active long enough for the harness to send
    # a real Hibr menu shortcut before the probe routes take ownership.
    echo READY_FOR_WINDOW_INPUT
    $b sleep 8

$b wget -qO /tmp/input-key.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"--agent\",\"/blit-stage/input_probe.hibr\"],\"surface_mode\":\"external\",\"display_id\":\"$display1\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
$b wget -qO /tmp/input-pointer.json --post-data="{\"command\":\"/blit-stage/hibr\",\"arguments\":[\"--agent\",\"/blit-stage/input_probe.hibr\"],\"surface_mode\":\"external\",\"display_id\":\"$display2\",\"surface\":{\"width\":128,\"height\":48}}" --header='Content-Type: application/json' http://127.0.0.1:19191/v1/terminal-sessions || true
input_key_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/input-key.json)
input_pointer_id=$($b sed -n 's/.*"id":"\([0-9][0-9]*\)".*/\1/p' /tmp/input-pointer.json)
$b sleep 3
/blit-stage/http-put 19191 /v1/input/routes/input-key-probe "{\"device_id\":\"evdev-keyboard\",\"target_session_id\":\"session-$input_key_id\",\"enabled\":true}" > /tmp/input-key-route.json || true
/blit-stage/http-put 19191 /v1/input/routes/input-pointer-probe "{\"device_id\":\"evdev-pointer\",\"target_session_id\":\"session-$input_pointer_id\",\"enabled\":true}" > /tmp/input-pointer-route.json || true
echo INPUT_PROBE_SESSIONS; $b cat /tmp/input-key.json; $b cat /tmp/input-pointer.json
echo INPUT_PROBE_ROUTES; $b cat /tmp/input-key-route.json; $b cat /tmp/input-pointer-route.json
$b sleep 3
control_windows=$(/blit-stage/hibr /blit-stage/lib/ctl.hibr --session blit windows 2>/tmp/hibr-control-windows.err || true)
echo HIBR_CONTROL_WINDOWS; echo "$control_windows"
echo TOPOLOGY; $b wget -qO- http://127.0.0.1:19191/v1/topology
echo SURFACE1; $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-1/cells | $b cut -c 1-1000
echo SURFACE2; $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-2/cells | $b cut -c 1-1000
echo SURFACE3; $b wget -qO- http://127.0.0.1:19191/v1/surfaces/surface-3/cells | $b cut -c 1-1000
echo BLIT_LOG; $b cat /tmp/blit.log
echo HIBR_LOGS; $b find /tmp /root -type f -name '*.log' -exec $b sh -c 'echo --- "$1"; cat "$1"' sh {} \; 2>/dev/null || true
$b echo GUEST_SCREENSHOTS; $b ls -l /tmp/guest-screenshots 2>/dev/null || true
$b echo HIBR_TOP_LEFT_PIXELS
for point in '4 4' '24 24' '32 32'; do
    px=${point% *}
    py=${point#* }
    offset=$((16 + (py * 1024 + px) * 3))
    for image in /tmp/guest-screenshots/display-*.ppm; do
        [ -f "$image" ] || continue
        rgb=$($b dd if="$image" bs=1 skip="$offset" count=3 2>/dev/null |
            $b od -An -tu1 | $b tr -s ' ' ',' )
        echo "${image##*/} x=$px y=$py rgb=$rgb"
    done
done
$b cp /tmp/guest-screenshots/display-*.ppm /tmp/host-screenshots/ 2>/dev/null || true
if [ "$ready" -eq 1 ] && [ "$input_routes_pass" -eq 1 ] && [ "$control_displays_pass" -eq 1 ] && [ "$window_control_pass" -eq 1 ]; then
    echo ACCEPTANCE_PASS
    finish 0
else
    echo ACCEPTANCE_FAIL
    finish 1
fi
