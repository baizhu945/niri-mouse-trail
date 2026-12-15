#!/usr/bin/env bash
# Isolated CLI/config/IPC smoke tests. Never launch the overlay daemon.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BINARY="${1:-$SCRIPT_DIR/mouse-trail}"
for tool in python3 strace timeout; do
    command -v "$tool" >/dev/null || { echo "Missing test dependency: $tool" >&2; exit 1; }
done
[ -x "$BINARY" ] || { echo "Executable not found: $BINARY (pass its path as argument)" >&2; exit 1; }

# Keep all paths (including the fake control sockets) in our own directory.
WORK="$(mktemp -d "${XDG_RUNTIME_DIR:-${TMPDIR:-/tmp}}/mouse-trail-test.XXXXXXXX")"
SERVER_PID=
cleanup() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    /run/current-system/sw/bin/remove-without-permission -rf -- "$WORK"
}
trap cleanup EXIT

# Isolate all invocations, including malformed CLI options and inherited Wayland FDs.
unset WAYLAND_SOCKET NIRI_SOCKET SWAYSOCK I3SOCK HYPRLAND_INSTANCE_SIGNATURE
export HOME="$WORK/home" XDG_RUNTIME_DIR="$WORK" WAYLAND_DISPLAY="no-compositor.sock"
mkdir -p "$HOME/.config/mouse-trail"

pass() { printf 'PASS: %s\n' "$1"; }
fail() { printf 'FAIL: %s\n' "$1" >&2; exit 1; }

"$BINARY" --help >"$WORK/help" 2>&1 || fail '--help exit status'
grep -q 'Usage:' "$WORK/help" && grep -q -- '--socket PATH' "$WORK/help" || fail '--help CLI options'
pass 'help and CLI options'
if "$BINARY" --not-a-real-option >"$WORK/invalid" 2>&1; then
    fail 'unknown option should fail'
fi
pass 'unknown option returns failure'

# --ctl does not start a daemon and must not fall back to the real runtime socket.
if timeout 5 "$BINARY" --socket "$WORK/missing.sock" --ctl show >"$WORK/missing.out" 2>&1; then
    fail 'missing isolated socket should fail'
else
    status=$?
    [ "$status" -ne 124 ] || fail 'missing-socket IPC timed out'
fi
pass 'missing isolated socket returns failure'

# Exercise the client against our own one-request UNIX server, never the user's service.
start_server() {
    local reply=$1 sock=$2
    python3 - "$sock" "$reply" "$WORK/ready" "$WORK/message" <<'PY' &
import socket
import sys

path, reply, ready, message = sys.argv[1:]
with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
    server.bind(path)
    server.listen(1)
    open(ready, 'w').close()
    server.settimeout(5)
    client, _ = server.accept()
    with client:
        client.settimeout(5)
        data = client.recv(4096)
        with open(message, 'wb') as out:
            out.write(data)
        client.sendall((reply + '\n').encode())
PY
    SERVER_PID=$!
    for ((i=0; i<100; i++)); do
        [ -f "$WORK/ready" ] && return 0
        kill -0 "$SERVER_PID" 2>/dev/null || fail 'fake IPC server exited'
        sleep 0.05
    done
    fail 'fake IPC server did not become ready'
}

finish_server() {
    wait "$SERVER_PID" || fail 'fake IPC server failed'
    SERVER_PID=
    [ "$(<"$WORK/message")" = 'color 123abc' ] || fail 'IPC command bytes'
    /run/current-system/sw/bin/remove-without-permission -f -- "$WORK/ready" "$WORK/message"
}

start_server OK "$WORK/ok.sock"
timeout 5 "$BINARY" --socket "$WORK/ok.sock" --ctl 'color 123abc' >"$WORK/ok.out" 2>&1 || fail 'OK reply should succeed'
finish_server
pass 'IPC sends command and accepts OK'

start_server ERR "$WORK/err.sock"
if timeout 5 "$BINARY" --socket "$WORK/err.sock" --ctl 'color 123abc' >"$WORK/err.out" 2>&1; then
    fail 'ERR reply should fail'
else
    status=$?
    [ "$status" -ne 124 ] || fail 'ERR reply IPC timed out'
fi
finish_server
pass 'IPC rejects ERR'

# Trace config reads and check the selected parameters in startup logs.
# With a nonexistent Wayland socket, the hotplug manager is never started:
# no overlay is mapped and no real input devices are opened.
config="$HOME/.config/mouse-trail/config"
printf 'device=%s\n' "$WORK/import-device" > "$WORK/import.conf"
printf 'import=%s\ndevice=%s\nwidth=4\n' "$WORK/import.conf" "$WORK/config-device" > "$config"
trace_start() {
    local trace=$1; shift
    run_status=0
    timeout 10 strace -qq -e trace=file -o "$trace" \
        "$BINARY" --socket "$WORK/no-daemon.sock" "$@" \
        >"$WORK/run.out" 2>&1 || run_status=$?
    [ "$run_status" -ne 124 ] || fail 'isolated config test timed out'
    # Returning nonzero is expected without a real compositor / mouse.
}

trace_start "$WORK/config.trace"
grep -Fq "$WORK/import.conf" "$WORK/config.trace" || fail 'config import not read'
grep -Fq "mouse=$WORK/config-device " "$WORK/run.out" || fail 'config device not applied'
expect_layer() {
    grep -Fq "desktop calibration layer: $1" "$WORK/run.out" || fail "expected calibration layer: $1"
}
expect_layer background
grep -Fq 'foreground capture: on' "$WORK/run.out" || fail 'foreground capture default'
pass 'default config and import parsed; background sensor and foreground capture enabled'

trace_start "$WORK/cli.trace" --config "$WORK/home/.config/mouse-trail/config" --device "$WORK/cli-device"
grep -Fq "mouse=$WORK/cli-device " "$WORK/run.out" || fail '--device not applied'
if grep -Fq "mouse=$WORK/config-device " "$WORK/run.out"; then
    fail 'config device incorrectly overrides CLI device'
fi
pass 'CLI device overrides config device'
trace_start "$WORK/width.trace" --width 17 --config "$config"
grep -Fq 'trail_init: width=17.00' "$WORK/run.out" || fail 'CLI width overridden by config'
pass 'CLI width overrides config regardless of option order'

trace_start "$WORK/bottom-cli.trace" --calibration-layer bottom
expect_layer bottom
printf 'calibration_layer=bottom\nguard_outputs=on\n' >> "$config"
trace_start "$WORK/bottom-config.trace"
expect_layer bottom
trace_start "$WORK/override.trace" --calibration-layer background --config "$config"
expect_layer background
pass 'calibration layer from CLI and config; CLI wins regardless of option order'

for value in on off; do
    trace_start "$WORK/guard-$value.trace" --guard-outputs "$value"
    expect_layer bottom
done
pass 'deprecated guard options accepted without changing desktop calibration layer'
printf 'foreground_capture=off\n' >> "$config"
trace_start "$WORK/foreground-off.trace" --guard-outputs on
grep -Fq 'foreground capture: off' "$WORK/run.out" || fail 'guard option overrode opt-out'
trace_start "$WORK/foreground-on.trace" --foreground-capture on --config "$config"
grep -Fq 'foreground capture: on' "$WORK/run.out" || fail 'foreground CLI override'
pass 'foreground opt-out, CLI override and independent background policy'

# Normal startup also exits nonzero without Wayland. Check that invalid values
# fail *before* reaching the startup log, not merely at compositor connection.
for option in --calibration-layer --guard-outputs --foreground-capture; do
    trace_start "$WORK/invalid-$option.trace" "$option" invalid
    [ "$run_status" -ne 0 ] || fail "$option accepted invalid value"
    if grep -Fq 'desktop calibration layer:' "$WORK/run.out"; then
        fail "invalid $option reached daemon startup"
    fi
done
pass 'invalid calibration layer and guard values rejected'

echo 'All isolated mouse-trail tests passed.'
