#!/usr/bin/env bash
# Run the audio-reconnect regression on a private audio server in CI:
# restart pipewire-pulse under a live engine and require it to recover on
# its own (sink respawned once, default back on SauceFX, outputs listed).
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd -- "$SCRIPT_DIR/../.." && pwd)
if [ "${1:-}" != --isolated ]; then
    exec dbus-run-session -- xvfb-run -a bash "$0" --isolated
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-restart.XXXXXX")
PIDS=()
cleanup() {
    local result=$?
    if [ "$result" -ne 0 ]; then cat "$WORK"/*.log >&2 || true; fi
    # The test respawns pipewire-pulse itself; pulse.pid tracks the live one.
    if [ -f "$WORK/pulse.pid" ]; then
        kill "$(cat "$WORK/pulse.pid")" 2>/dev/null || true
    fi
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
    rm -rf -- "$WORK"
}
trap cleanup EXIT
export XDG_RUNTIME_DIR="$WORK/run" PIPEWIRE_RUNTIME_DIR="$WORK/run"
export XDG_CONFIG_HOME="$WORK/config" XDG_STATE_HOME="$WORK/state"
export XDG_CACHE_HOME="$WORK/cache" FXSOUND_REG_FILE="$WORK/registry.txt"
export PULSE_SERVER="unix:$WORK/run/pulse/native" SAUCEFX_TEST_ISOLATED=1
unset PIPEWIRE_REMOTE PIPEWIRE_CONFIG_DIR WIREPLUMBER_CONFIG_DIR PULSE_RUNTIME_PATH
mkdir -p "$XDG_RUNTIME_DIR/pulse" "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d"
chmod 700 "$XDG_RUNTIME_DIR"
cat > "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d/90-isolated.conf" <<'EOF'
wireplumber.profiles = { main = {
  monitor.alsa = disabled
  monitor.bluez = disabled
  monitor.v4l2 = disabled
  monitor.libcamera = disabled
} }
EOF
pipewire >"$WORK/pipewire.log" 2>&1 &
PIDS+=("$!")
for ((i=0; i<100; ++i)); do [ ! -S "$XDG_RUNTIME_DIR/pipewire-0" ] || break; sleep 0.05; done
test -S "$XDG_RUNTIME_DIR/pipewire-0"
pipewire-pulse >"$WORK/pulse.log" 2>&1 &
PULSE_PID=$!
PIDS+=("$PULSE_PID")
echo "$PULSE_PID" > "$WORK/pulse.pid"
wireplumber >"$WORK/wireplumber.log" 2>&1 &
PIDS+=("$!")
PROBE=
for ((i=0; i<100; ++i)); do
    if PROBE=$(env PULSE_PROP=media.category=Manager pactl load-module \
        module-null-sink sink_name=RestoreProbe 2>"$WORK/setup.log"); then break; fi
    sleep 0.1
done
test -n "$PROBE"
env PULSE_PROP=media.category=Manager pactl unload-module "$PROBE"
# The probe must be gone before the test runs, or its teardown races the
# test's own sinks and the restart.
PROBE_GONE=
for ((i=0; i<100; ++i)); do
    if ! pactl list short sinks 2>>"$WORK/setup.log" | awk '{print $2}' | grep -qx RestoreProbe; then
        PROBE_GONE=1
        break
    fi
    sleep 0.05
done
if [ -z "$PROBE_GONE" ]; then
    echo "FAIL: RestoreProbe null-sink is still listed after unload-module $PROBE" >&2
    cat "$WORK/setup.log" >&2 || true
    exit 1
fi
# The test runs this with the work dir as its only argument. It restarts the
# pulse server and only returns once a fresh one answers on the same socket.
cat > "$WORK/restart-pulse.sh" <<'EOF'
# A killed child of the test script lingers as a zombie until the parent
# reaps it; treat that as gone so the old server really has exited.
alive() {
    local stat
    stat=$(ps -o stat= -p "$1" 2>/dev/null) || return 1
    case "$stat" in Z*) return 1 ;; esac
    return 0
}
OLD_PID=$(cat "$1/pulse.pid")
kill "$OLD_PID" 2>/dev/null || true
# Wait until the old server has exited and stops answering, so the
# replacement binds the same pulse socket instead of losing the race to the
# dying one.
for _ in $(seq 1 100); do
    alive "$OLD_PID" || break
    sleep 0.05
done
if alive "$OLD_PID"; then
    echo "restart-pulse: old pipewire-pulse $OLD_PID did not exit" >&2
    exit 1
fi
for _ in $(seq 1 100); do
    pactl info >/dev/null 2>&1 || break
    sleep 0.05
done
pipewire-pulse >>"$1/pulse.log" 2>&1 &
NEW_PID=$!
echo "$NEW_PID" >"$1/pulse.pid"
if ! alive "$NEW_PID"; then
    echo "restart-pulse: new pipewire-pulse $NEW_PID exited immediately" >&2
    exit 1
fi
for _ in $(seq 1 100); do
    if alive "$NEW_PID" && pactl info >/dev/null 2>&1; then exit 0; fi
    sleep 0.05
done
echo "restart-pulse: new pipewire-pulse $NEW_PID did not answer pactl info" >&2
exit 1
EOF
chmod +x "$WORK/restart-pulse.sh"
export SAUCEFX_TEST_RESTART_PULSE="$WORK/restart-pulse.sh $WORK"
TEST_OUTPUT=$(cargo test --manifest-path "$ROOT/Cargo.toml" --locked --jobs 2 \
    -p saucefx-host --no-default-features --features renderer-skia \
    fxpw::tests::engine_reconnects_after_pulse_restart \
    -- --exact --ignored --test-threads=1 2>&1) || {
    printf '%s\n' "$TEST_OUTPUT" >&2
    exit 1
}
printf '%s\n' "$TEST_OUTPUT"
# A renamed or removed test makes cargo run 0 tests and still exit 0.
grep -Eq 'test result: ok\. 1 passed' <<<"$TEST_OUTPUT" || {
    echo "FAIL: expected exactly 1 test to pass, cargo did not report 'test result: ok. 1 passed'" >&2
    exit 1
}
