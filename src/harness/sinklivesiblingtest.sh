#!/usr/bin/env bash
# Regression test: a live sibling engine's sink must not be reaped.
#
# Two engines can briefly share a sink name while one is starting (for
# example a second instance racing the single-instance handoff). The reaper
# must only unload sinks whose owning process is gone, never a live peer.
#
# This test starts two saucefxrt instances with the same isolated sink name in
# the same PID namespace. When the second starts it scans the existing sink
# modules; the first module must still be present and the first process must
# still be alive after the second reaches ready.
#
# Usage: src/harness/sinklivesiblingtest.sh [path/to/saucefxrt]
# Exit 77 means the environment cannot run the test (no pactl/PipeWire).

set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
RT=${1:-"$ROOT/src/build/bin/saucefxrt"}
SINK="SauceFXLiveSiblingTest-$$"
LOG1=$(mktemp)
LOG2=$(mktemp)
FIRST_PID=
SECOND_PID=

# Unload failures are fatal in CI so a leaked fixture is reported instead of
# silently masking the next run; local runs stay tolerant of a racing daemon.
STRICT=0
if [ -n "${GITHUB_ACTIONS:-}" ] || [ "${SAUCEFX_HARNESS_STRICT:-}" = "1" ]; then
    STRICT=1
fi

sink_rows()
{
    pactl list short modules 2>/dev/null |
        awk -v name="sink_name=$SINK " \
            'index($0, name) && $2 == "module-null-sink" { print }'
}

count_sinks()
{
    sink_rows | wc -l | tr -d '[:space:]'
}

cleanup()
{
    for pid in "$SECOND_PID" "$FIRST_PID"; do
        if [ -n "$pid" ]; then
            kill -KILL "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    SECOND_PID=
    FIRST_PID=
    if command -v pactl >/dev/null 2>&1; then
        for idx in $(pactl list short modules 2>/dev/null |
                awk -v name="sink_name=$SINK " \
                    'index($0, name) && $2 == "module-null-sink" { print $1 }'); do
            if [ "$STRICT" -eq 1 ]; then
                pactl unload-module "$idx" || {
                    echo "error: failed to unload leftover module $idx ($SINK)" >&2
                    exit 1
                }
            else
                pactl unload-module "$idx" 2>/dev/null || true
            fi
        done
    fi
    rm -f "$LOG1" "$LOG2"
}
trap cleanup EXIT

if [ ! -x "$RT" ]; then
    echo "error: $RT is missing; run 'make -C src rt' first" >&2
    exit 1
fi
if ! command -v pactl >/dev/null 2>&1 ||
        ! pactl info >/dev/null 2>&1; then
    echo "SKIP: PulseAudio/PipeWire is not available" >&2
    exit 77
fi

wait_ready()
{
    local pid=$1
    local log=$2
    for _ in $(seq 1 300); do
        if grep -q 'fxpw: ready' "$log"; then
            return 0
        fi
        if ! kill -0 "$pid" 2>/dev/null; then
            echo "engine exited before becoming ready:" >&2
            cat "$log" >&2
            return 1
        fi
        sleep 0.1
    done
    echo "timeout waiting for engine readiness:" >&2
    cat "$log" >&2
    return 1
}

# A user may already have a sink with this name. Comparing only module
# indexes misses removal followed by index reuse, so compare the full row.
foreign=$(pactl load-module module-null-sink "sink_name=$SINK" "sink_properties=device.description=External")
foreign_row=$(sink_rows)
status=0
timeout -k 2 8 "$RT" --quiet --sink-name "$SINK" >"$LOG1" 2>&1 || status=$?
if [ "$status" -ne 1 ] || ! grep -Fq "audio output '$SINK' is already in use" "$LOG1"; then
    echo "FAIL: expected a prompt name conflict, got status $status" >&2
    cat "$LOG1" >&2
    exit 1
fi
if [ "$(sink_rows)" != "$foreign_row" ]; then
    echo "FAIL: replaced or removed a user-created module" >&2
    exit 1
fi
pactl unload-module "$foreign"
echo "PASS: a user-created null sink was left untouched"

"$RT" --sink-name "$SINK" >"$LOG1" 2>&1 &
FIRST_PID=$!
wait_ready "$FIRST_PID" "$LOG1"

first_row=$(sink_rows)
if [ "$(count_sinks)" -ne 1 ]; then
    echo "FAIL: first engine did not create exactly one $SINK sink" >&2
    echo "sinks:" >&2
    sink_rows >&2
    exit 1
fi

"$RT" --sink-name "$SINK" >"$LOG2" 2>&1 &
SECOND_PID=$!
wait_ready "$SECOND_PID" "$LOG2"

if ! kill -0 "$FIRST_PID" 2>/dev/null; then
    echo "FAIL: second engine killed the live first engine" >&2
    echo "first engine log:" >&2
    cat "$LOG1" >&2
    exit 1
fi

if ! sink_rows | grep -Fqx -- "$first_row"; then
    echo "FAIL: second engine reaped the live first engine's sink" >&2
    echo "first sink:" >&2
    printf '%s\n' "$first_row" >&2
    echo "current sinks:" >&2
    sink_rows >&2
    exit 1
fi

if [ "$(count_sinks)" -ne 2 ]; then
    echo "FAIL: expected both live sinks to remain after the second start" >&2
    echo "sinks:" >&2
    sink_rows >&2
    exit 1
fi

echo "PASS: second engine left the live sibling's sink and process intact"

# Both sinks have the same name. A name-only capture target can connect
# both engines to the first one, playing its audio twice and muting the other.
if command -v pw-dump >/dev/null && command -v python3 >/dev/null; then
    python3 "$ROOT/src/harness/outputgraphtest.py" --siblings "$SINK"
    echo "PASS: live siblings capture independent virtual sinks"
fi
