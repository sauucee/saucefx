#!/usr/bin/env bash
# Run routing changes on a private audio server, never on the desktop session.
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
TEST=${1:-"$ROOT/build/bin/outputroutingtest"}

if [ "${2:-}" != --isolated ]; then
    for tool in pipewire pipewire-pulse wireplumber pactl pw-dump pw-cli pw-metadata dbus-run-session python3 timeout; do
        if ! command -v "$tool" >/dev/null 2>&1; then
            echo "SKIP: output routing tests need $tool" >&2
            exit 77
        fi
    done
    exec dbus-run-session -- bash "$0" "$TEST" --isolated
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-outputs.XXXXXX")
PIDS=()
PULSE_PID=
MONITOR_PID=
cleanup() {
    local result=$?
    if [ -n "${PULSE_PID:-}" ]; then
        kill -CONT "$PULSE_PID" 2>/dev/null || true
        PIDS+=("$PULSE_PID")
    fi
    if [ -n "${MONITOR_PID:-}" ]; then PIDS+=("$MONITOR_PID"); fi
    if [ "$result" -ne 0 ]; then
        cat "$WORK"/*.log >&2 || true
    fi
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
    rm -rf "$WORK"
}
trap cleanup EXIT

export XDG_RUNTIME_DIR="$WORK/run"
export PIPEWIRE_RUNTIME_DIR="$XDG_RUNTIME_DIR"
export XDG_CONFIG_HOME="$WORK/config"
export XDG_STATE_HOME="$WORK/state"
export XDG_CACHE_HOME="$WORK/cache"
export PULSE_RUNTIME_PATH="$XDG_RUNTIME_DIR/pulse"
export PULSE_SERVER="unix:$PULSE_RUNTIME_PATH/native"
export FXSOUND_REG_FILE="$WORK/registry.txt"
export SAUCEFX_TEST_ISOLATED=1
export GIO_USE_VFS=local
unset PIPEWIRE_REMOTE PIPEWIRE_CONFIG_DIR WIREPLUMBER_CONFIG_DIR PULSE_PROP
mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d"
chmod 700 "$XDG_RUNTIME_DIR"
cat > "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d/90-isolated.conf" <<'EOF'
wireplumber.profiles = {
  main = {
    monitor.alsa = disabled
    monitor.bluez = disabled
    monitor.v4l2 = disabled
    monitor.libcamera = disabled
  }
}
EOF

# Have the private Pulse socket apply its real Flatpak access policy to clients.
mkdir -p "$XDG_CONFIG_HOME/pipewire/pipewire-pulse.conf.d"
cat > "$XDG_CONFIG_HOME/pipewire/pipewire-pulse.conf.d/90-isolated.conf" <<'EOF'
override.pulse.properties = {
  server.address = [ { address = "unix:native", client.access = "flatpak" } ]
}
EOF

pipewire >"$WORK/pipewire.log" 2>&1 &
PIDS+=("$!")
for ((i=0; i<100; ++i)); do
    if [ -S "$XDG_RUNTIME_DIR/pipewire-0" ]; then break; fi
    sleep 0.05
done
test -S "$XDG_RUNTIME_DIR/pipewire-0"
wireplumber >"$WORK/wireplumber.log" 2>&1 &
PIDS+=("$!")
start_pulse() {
    pipewire-pulse >>"$WORK/pulse.log" 2>&1 &
    PULSE_PID=$!
    for ((i=0; i<100; ++i)); do
        if pactl info >/dev/null 2>&1; then return; fi
        sleep 0.05
    done
    pactl info >/dev/null
}
start_pulse
cd "$ROOT"

wait_for_step() {
    for ((i=0; i<400; ++i)); do
        if [ -s "$1" ]; then return; fi
        if ! kill -0 "$MONITOR_PID" 2>/dev/null; then break; fi
        sleep 0.05
    done
    test -s "$1"
}

kill -STOP "$PULSE_PID"
"$TEST" --cancel
RT=$(dirname -- "$TEST")/saucefxrt
if [ -x "$RT" ]; then
    # A blocked signal must interrupt startup before its five-second timeout.
    timeout --preserve-status --kill-after=2 0.5 "$RT" --quiet --sink-name SauceFXCliCancel
    echo "PASS: CLI respects SIGTERM during stalled audio startup"
fi
kill -CONT "$PULSE_PID"

# Leave native PipeWire running while the monitor reaches its retry cap.
"$TEST" "$WORK/monitor-ready" &
MONITOR_PID=$!
wait_for_step "$WORK/monitor-ready"
kill "$PULSE_PID"
wait "$PULSE_PID" || true
unset PULSE_PID
wait_for_step "$WORK/monitor-ready.restart"
start_pulse
# A replacement server can answer info before WirePlumber grants permission
# to create a sink. Keep this wait inside the monitor's recovery deadline.
for ((attempt=0; attempt<50; ++attempt)); do
    if PULSE_PROP=media.category=Manager pactl load-module module-null-sink sink_name=Test_Recovery >/dev/null; then
        break
    fi
    sleep 0.1
done
if ((attempt == 50)); then
    echo "FAIL: could not create Test_Recovery after the Pulse restart" >&2
    exit 1
fi
wait_for_step "$WORK/monitor-ready.stop"
kill "$PULSE_PID"
wait "$PULSE_PID" || true
unset PULSE_PID
wait "$MONITOR_PID"
unset MONITOR_PID
start_pulse
"$TEST"

# Only this fixture signals its own child. The client must remain responsive
# during both an output switch and Quit, without leaving a silent default.
"$TEST" --stalled "$WORK/" &
MONITOR_PID=$!
for step in scan switch reverse stop immediate external waking; do
    wait_for_step "$WORK/$step"
    kill -STOP "$PULSE_PID"
    printf 'paused\n' > "$WORK/$step.paused"
    wait_for_step "$WORK/$step.done"
    if [ "$step" = immediate ] || [ "$step" = waking ]; then sleep 0.25; fi
    kill -CONT "$PULSE_PID"
done
wait_for_step "$WORK/loss"
kill "$PULSE_PID"
wait "$PULSE_PID" || true
unset PULSE_PID
printf 'stopped\n' > "$WORK/loss.paused"
wait_for_step "$WORK/loss.done"
start_pulse
printf 'started\n' > "$WORK/loss.restart"
wait "$MONITOR_PID"
unset MONITOR_PID
if compgen -G "$XDG_RUNTIME_DIR/app/io.github.sauucee.SauceFX/fxpw-*" >/dev/null; then
    echo "FAIL: a confirmed sink removal left an abandoned lease" >&2
    exit 1
fi
