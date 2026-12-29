#!/usr/bin/env bash
# Long-playback soak test for the packaged AppImage.
#
# Runs the AppImage under a private audio stack with a continuous 440 Hz tone
# fed into the SauceFX sink, for SOAK_SECONDS (default 120s), sampling every
# SOAK_INTERVAL (default 10s). Each sample asserts:
#   - the app is alive and its tree RSS stays under SOAK_RSS_MB (default 400);
#   - CPU use (delta of /proc/PID/stat ticks summed over the SauceFX process
#     tree) stays under SOAK_CPU_PCT (default 25%) after SOAK_WARMUP seconds
#     (default 20) of warm-up. Include the native software renderer in the
#     full-process budget. Only an explicit OpenGL/wgpu surface on a runner
#     without a render node or running llvmpipe gets the Mesa fallback
#     measurement, which still caps the non-rendering threads.
#   - the SauceFX window is still mapped and drawing spectrum frames;
#   - the tone is still playing through the private SauceFX sink.
# Then measure the full process tree with the window closed, both while
# playing and after silence settles on older, always-running PipeWire graphs.

# Sample once per interval. Starting awk for every PID, for every descendant,
# adds seconds of work per sample and distorts short measurements.
read_metrics() {
    python3 - "${SOAK_PROC_ROOT:-/proc}" "$1" "$2" <<'PY'
import os, sys, time
from collections import defaultdict
from pathlib import Path

proc, app, gate = Path(sys.argv[1]), sys.argv[2], sys.argv[3]


def stat(path):
    # comm may contain spaces, closing parentheses or non-UTF-8 bytes.
    name, fields = path.read_bytes().rsplit(b') ', 1)
    return name.partition(b'(')[2], fields.split()


def resident_kb(pid, pages):
    # The kernel batches RSS updates in stat. Read exact resident memory
    # for the app and its children when the kernel permits it.
    try:
        for line in (proc / pid / 'smaps_rollup').read_bytes().splitlines():
            if line.startswith(b'Rss:'):
                return int(line.split()[1])
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        pass
    return int(pages) * os.sysconf('SC_PAGE_SIZE') // 1024


children = defaultdict(list)
stats = {}
for path in proc.glob('[0-9]*/stat'):
    try:
        _, fields = stat(path)
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        continue  # unrelated or short-lived process
    pid = path.parent.name
    children[fields[1].decode()].append(pid)
    stats[pid] = fields
if app not in stats or stats[app][0] == b'Z':
    sys.exit('FAIL: cannot sample live SauceFX process ' + app)

total = raster = rss = 0
pending = [app]
while pending:
    pid = pending.pop()
    pending.extend(children[pid])
    fields = stats[pid]
    rss += resident_kb(pid, fields[21])  # RSS, field 24
    # utime + stime include exited threads too. cutime + cstime retain the
    # CPU of children already waited for, so their exit cannot erase CPU.
    total += sum(map(int, fields[11:15]))
    if gate == 'checked_fallback':
        for path in (proc / pid / 'task').glob('*/stat'):
            try:
                name, task = stat(path)
            except (FileNotFoundError, ProcessLookupError):
                continue
            if path.parent.name == app or name.startswith(b'llvmpipe-'):
                raster += int(task[11]) + int(task[12])
print(time.monotonic_ns() // 1_000_000, total - raster, rss, total)
PY
}

cpu_percent() {
    # CPU is percent of a single core. Use actual monotonic milliseconds.
    awk -v d="$(($3 - $1))" -v t="$(($4 - $2))" -v c="$CLK_TCK" \
        'BEGIN { if (t <= 0) exit 1; printf "%.2f", (d > 0 ? d : 0) * 100000 / (c * t) }'
}

# A render node can exist on the host even if Xvfb uses Mesa's CPU driver.
# Its worker threads are a positive signal from this SauceFX process.
cpu_gate() {
    case "$1" in
        opengl|wgpu)
            if ! compgen -G "$3/renderD[0-9]*" >/dev/null ||
                grep -qsE '^llvmpipe-[0-9]+$' "$2"/*/comm; then
                echo checked_fallback
                return
            fi
            ;;
    esac
    echo checked
}

validate_timing() {
    # At least one interval must start after warmup to exercise the CPU cap.
    (( $1 > $3 && $2 > 0 ))
}

window_ok() {
    local id name
    id=$(timeout 5 xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null | head -n1 || true)
    [ -n "$id" ] || return 1
    name=$(timeout 5 xdotool getwindowname "$id" 2>/dev/null || true)
    [ "$name" = "SauceFX" ] || return 1
    if (( $# )); then
        # A cached X11 title survives an event-loop stall. Look only at
        # trace lines appended since the last visible playback sample.
        tail -c "+$(($1 + 1))" "$WORK/app.log" | grep -Fx 'saucefx: spectrum sample' >/dev/null
    fi
}

# A client can stay attached to a suspended sink. Require both halves of
# the private path to be running throughout foreground playback too.
audio_ok() {
    local sink
    kill -0 "$FEED_PID" 2>/dev/null || return 1
    sink=$(timeout --kill-after=1s 4s pactl list short sinks |
        awk '$2 == "SauceFX" && $NF == "RUNNING" {id=$1}
             $2 == "AppImageTestOutput" && $NF == "RUNNING" {output=1}
             END {if (id != "" && output) print id; else exit 1}') || return 1
    timeout --kill-after=1s 4s pactl list short sink-inputs |
        awk -v id="$sink" '$2 == id {found=1} END {exit !found}'
}

# Even a running sink can carry silence. Confirm the processed tone on
# both channels after Close without waking the graph during CPU sampling.
downstream_audio_ok() {
    local capture="${WORK:?}/downstream-audio.raw" record_status=0
    if ! timeout --kill-after=1s 4s pactl list short sinks 2>/dev/null |
        awk '$2 == "AppImageTestOutput" && $NF == "RUNNING" {found=1}
             END {exit !found}'; then
        echo 'downstream output was not running before capture' >&2
        return 1
    fi
    timeout --kill-after=1s 4s parecord \
        --device=AppImageTestOutput.monitor --raw --format=s16le \
        --channels=2 --rate=44100 >"$capture" 2>"$WORK/downstream-audio.log" || record_status=$?
    # GNU timeout returns 124 when it ends the intentionally long-running
    # recorder at the capture limit. Other errors indicate no valid capture.
    [[ $record_status == 0 || $record_status == 124 ]] || return 1
    python3 - "$capture" <<'PY'
import math, struct, sys
from pathlib import Path

rate = 44100
raw = Path(sys.argv[1]).read_bytes()
if len(raw) % 4:
    sys.exit('downstream capture is not stereo s16le')
frames = len(raw) // 4
if frames < rate // 4:
    sys.exit(f'downstream capture too short: {frames / rate:.2f}s')
samples = struct.unpack(f'<{frames * 2}h', raw)
segment = samples[max(0, frames - rate) * 2:]

def goertzel(samples):
    xs = [v / 32768.0 for v in samples]
    coeff = 2 * math.cos(2 * math.pi * 440 / rate)
    s1 = s2 = 0.0
    for x in xs:
        s0 = x + coeff * s1 - s2
        s2, s1 = s1, s0
    return math.sqrt(max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) * 2 / len(xs), \
        math.sqrt(sum(x * x for x in xs) / len(xs))

for channel in (0, 1):
    # Check each complete quarter-second as well as the whole segment.
    # A loud onset alone could otherwise hide a sustained dropout.
    data = segment[channel::2]
    size = rate // 4
    windows = [data] + [data[end-size:end] for end in range(len(data), size-1, -size)]
    for window in windows:
        tone, rms = goertzel(window)
        if rms <= 0.05 or tone <= 0.08:
            sys.exit(f'downstream channel {channel + 1} lacks the 440 Hz tone (rms={rms:.4f}, 440={tone:.4f})')
print('downstream audio ok')
PY
}

# Allow the sampler to be tested with a disposable /proc tree.
if [[ ${BASH_SOURCE[0]} != "$0" ]]; then return 0; fi
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
IMAGE=$(realpath "${1:?pass the AppImage path}")
if [ "${2:-}" != --isolated ]; then
    exec "$SCRIPT_DIR/appimage/run-test-session.sh" x11 bash "$0" "$IMAGE" --isolated
fi

SOAK_SECONDS=${SOAK_SECONDS:-120}
SOAK_INTERVAL=${SOAK_INTERVAL:-10}
SOAK_WARMUP=${SOAK_WARMUP:-20}
SOAK_RSS_MB=${SOAK_RSS_MB:-400}
SOAK_CPU_PCT=${SOAK_CPU_PCT:-25}
for value in "$SOAK_SECONDS" "$SOAK_INTERVAL" "$SOAK_WARMUP" "$SOAK_RSS_MB" "$SOAK_CPU_PCT"; do
    case "$value" in
        ''|*[!0-9]*) echo "soak: non-numeric setting: $value" >&2; exit 2 ;;
    esac
done
if ! validate_timing "$SOAK_SECONDS" "$SOAK_INTERVAL" "$SOAK_WARMUP"; then
    echo 'soak: duration must exceed warmup and interval must be positive' >&2
    exit 2
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-soak.XXXXXX")
RUN_DIR=$(mktemp -d "${TMPDIR:-/tmp}/sfx-soak-run.XXXXXX")
PIDS=()
cleanup() {
    local result=$?
    if [ "$result" -ne 0 ]; then cat "$WORK"/*.log >&2 || true; fi
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
    rm -rf -- "$WORK" "$RUN_DIR"
}
trap cleanup EXIT

export XDG_RUNTIME_DIR="$RUN_DIR" XDG_CONFIG_HOME="$WORK/config"
export XDG_STATE_HOME="$WORK/state" XDG_DATA_HOME="$WORK/data" XDG_CACHE_HOME="$WORK/cache"
export HOME="$WORK/home" GIO_USE_VFS=local
export PIPEWIRE_RUNTIME_DIR="$XDG_RUNTIME_DIR"
export PULSE_SERVER="unix:$XDG_RUNTIME_DIR/pulse/native"
unset APPDIR APPIMAGE APPIMAGE_EXTRACT_AND_RUN FXSOUND_REG_FILE PIPEWIRE_REMOTE PULSE_RUNTIME_PATH
unset PIPEWIRE_CONFIG_DIR WIREPLUMBER_CONFIG_DIR
mkdir -p "$XDG_RUNTIME_DIR" "$HOME" "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d"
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
PIDS+=("$!")
wireplumber >"$WORK/wireplumber.log" 2>&1 &
PIDS+=("$!")
bash "$SCRIPT_DIR/appimage/setup-test-output.sh" "$PULSE_SERVER" 2>"$WORK/setup.log"

# Extract once (no FUSE dependency) and launch from a directory with spaces,
# matching the smoke test's relocated-launch premise.
mkdir -p "$WORK/Portable App"
(cd "$WORK/Portable App" && "$IMAGE" --appimage-extract >/dev/null)
APPDIR_TEST="$WORK/Portable App/squashfs-root"
APP_STATE_DIR="$XDG_STATE_HOME/saucefx"
mkdir -p "$APP_STATE_DIR"
printf 'theme=dark\nhinted=on\nautostart=off\noutput=saucefx\n' > "$APP_STATE_DIR/settings.txt"

openbox >"$WORK/wm.log" 2>&1 &
PIDS+=("$!")

SAUCEFX_TRACE_SPECTRUM=1 "$APPDIR_TEST/AppRun" >"$WORK/app.log" 2>&1 &
APP_PID=$!
PIDS+=("$APP_PID")

# Wait for the engine's sink and the normal window.
for ((i=0; i<600; ++i)); do
    if ! kill -0 "$APP_PID" 2>/dev/null; then
        echo "FAIL: app exited during startup" >&2
        exit 1
    fi
    if pactl list short sinks 2>/dev/null | awk '$2 == "SauceFX" {found=1} END {exit !found}' &&
        [ -n "$(timeout 5 xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null | head -n1 || true)" ]; then
        break
    fi
    sleep 0.1
done
if ! pactl list short sinks | awk '$2 == "SauceFX" {found=1} END {exit !found}'; then
    echo 'FAIL: SauceFX sink missing after startup' >&2
    timeout 5 pactl list short sinks >&2 || true
    exit 1
fi
WIN_ID=$(timeout 5 xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null | head -n1 || true)
if [ -z "$WIN_ID" ]; then
    echo 'FAIL: no visible io.github.sauucee.SauceFX window on the test display' >&2
    timeout 5 xdotool search --onlyvisible --name '^SauceFX' getwindowname %@ >&2 || true
    exit 1
fi
for ((i=0; i<100; ++i)); do
    [ "$(timeout 5 xdotool getwindowname "$WIN_ID" 2>/dev/null || true)" = "SauceFX" ] && break
    sleep 0.1
done
if [ "$(timeout 5 xdotool getwindowname "$WIN_ID" || true)" != "SauceFX" ]; then
    echo 'FAIL: SauceFX window did not reach the main screen' >&2
    timeout 5 xdotool getwindowname "$WIN_ID" >&2 || true
    exit 1
fi

# Keep one uninterrupted player alive. Looping paplay on short files leaves
# gaps and can falsely pass the soak even when every playback attempt fails.
python3 - <<'PY' | paplay --raw --format=s16le --channels=1 --rate=44100 --device=SauceFX >"$WORK/play.log" 2>&1 &
import math, signal, struct, sys
signal.signal(signal.SIGPIPE, signal.SIG_DFL)
rate = 44100
tone = b''.join(struct.pack('<h', int(20000 * math.sin(2 * math.pi * 440 * t / rate)))
                for t in range(rate))
while True:
    sys.stdout.buffer.write(tone)
PY
FEED_PID=$!
PIDS+=("$FEED_PID")

CLK_TCK=$(getconf CLK_TCK)
# The host prints one explicit line naming the installed rendering surface
# (`saucefx: renderer=software`, `=wgpu`, `=opengl`, ...). Read the last one;
# this is a structural signal emitted once the surface is chosen, not a grep
# for vendored Skia fallback log text.
active_renderer() {
    awk '/^saucefx: renderer=/ { sub(/^saucefx: renderer=/, ""); name=$0 }
         END { print name }' "$WORK/app.log" 2>/dev/null || true
}

FAILURES=()
fail() {
    FAILURES+=("$1")
    echo "FAIL: $1" >&2
}

# Wait (bounded) for the renderer signal emitted when the surface is installed.
RENDERER=
for ((i=0; i<300; ++i)); do
    RENDERER=$(active_renderer)
    [ -n "$RENDERER" ] && break
    sleep 0.1
done
if [ -z "$RENDERER" ]; then
    echo "FAIL: renderer signal missing from app.log (expected 'saucefx: renderer=<name>')" >&2
    exit 1
fi
CPU_GATE=$(cpu_gate "$RENDERER" "${SOAK_PROC_ROOT:-/proc}/$APP_PID/task" /dev/dri)
if [ "$CPU_GATE" = checked_fallback ]; then
    echo "soak: renderer=$RENDERER on Mesa fallback, CPU cap excludes UI and llvmpipe workers"
else
    echo "soak: renderer=$RENDERER, CPU cap includes the full process tree"
fi

read -r PREV_TIME PREV_TICKS _ PREV_FULL < <(read_metrics "$APP_PID" "$CPU_GATE")
TRACE_OFFSET=$(stat -c %s "$WORK/app.log")
START=$PREV_TIME
ELAPSED=0
SAMPLE=0
MAX_RSS=0
MAX_CPU=0
CPU_TICKS=0
CPU_MS=0
echo "soak: duration=${SOAK_SECONDS}s interval=${SOAK_INTERVAL}s warmup=${SOAK_WARMUP}s caps: RSS<=${SOAK_RSS_MB}MB CPU<=${SOAK_CPU_PCT}%"

while [ "$ELAPSED" -lt "$SOAK_SECONDS" ]; do
    REMAIN=$((SOAK_SECONDS - ELAPSED))
    SLEEP=$SOAK_INTERVAL
    [ "$SLEEP" -le "$REMAIN" ] || SLEEP=$REMAIN
    if ((ELAPSED < SOAK_WARMUP && ELAPSED + SLEEP > SOAK_WARMUP)); then
        SLEEP=$((SOAK_WARMUP - ELAPSED))
    fi
    sleep "$SLEEP"
    SAMPLE=$((SAMPLE + 1))

    if ! kill -0 "$APP_PID" 2>/dev/null; then
        fail "process exited during playback"
        break
    fi
    read -r NOW_TIME NOW_TICKS RSS_KB NOW_FULL < <(read_metrics "$APP_PID" "$CPU_GATE")
    CPU=$(cpu_percent "$PREV_TICKS" "$PREV_TIME" "$NOW_TICKS" "$NOW_TIME")
    ELAPSED=$(((NOW_TIME - START) / 1000))

    RSS_MB=$(((RSS_KB + 1023) / 1024))
    [ "$RSS_MB" -le "$MAX_RSS" ] || MAX_RSS=$RSS_MB
    if [ "$RSS_MB" -gt "$SOAK_RSS_MB" ]; then
        fail "t=${ELAPSED}s RSS ${RSS_MB}MB exceeds ${SOAK_RSS_MB}MB"
    fi

    if ((PREV_TIME - START >= SOAK_WARMUP * 1000)); then
        CPU_TICKS=$((CPU_TICKS + NOW_TICKS - PREV_TICKS))
        CPU_MS=$((CPU_MS + NOW_TIME - PREV_TIME))
        if awk -v m="$MAX_CPU" -v c="$CPU" 'BEGIN { exit !(c > m) }'; then
            MAX_CPU=$CPU
        fi
        if awk -v c="$CPU" -v cap="$SOAK_CPU_PCT" 'BEGIN { exit !(c > cap) }'; then
            fail "t=${ELAPSED}s CPU ${CPU}% exceeds ${SOAK_CPU_PCT}% (renderer=${RENDERER}, gate=${CPU_GATE})"
        fi
    fi

    FULL=
    if [ "$CPU_GATE" = checked_fallback ]; then
        FULL=" full_cpu=$(cpu_percent "$PREV_FULL" "$PREV_TIME" "$NOW_FULL" "$NOW_TIME")%"
    fi
    PREV_TICKS=$NOW_TICKS
    PREV_TIME=$NOW_TIME
    PREV_FULL=$NOW_FULL

    WIN=ok
    if ! window_ok "$TRACE_OFFSET"; then
        WIN=missing
        fail "t=${ELAPSED}s window missing or unresponsive"
    fi
    TRACE_OFFSET=$(stat -c %s "$WORK/app.log")
    AUDIO=ok
    if ! audio_ok; then
        AUDIO=missing
        fail "t=${ELAPSED}s playback missing or a sink stopped running"
    fi
    printf 'soak: t=%ss rss=%sMB cpu=%s%%%s window=%s audio=%s\n' \
        "$ELAPSED" "$RSS_MB" "$CPU" "$FULL" "$WIN" "$AUDIO"
done

AVG_CPU=n/a
if ((CPU_MS > 0)); then
    AVG_CPU=$(cpu_percent 0 0 "$CPU_TICKS" "$CPU_MS")
else
    fail 'no playback CPU sample after warmup'
fi
echo "soak summary: samples=${SAMPLE} max_rss=${MAX_RSS}MB max_cpu=${MAX_CPU}% avg_cpu=${AVG_CPU}% renderer=${RENDERER} cpu_gate=${CPU_GATE}"

# No renderer exclusions apply in the background, even on Mesa.
measure_closed() {
    local phase=$1 cap=$2 before after
    if [ "$cap" -gt "$SOAK_CPU_PCT" ]; then cap=$SOAK_CPU_PCT; fi
    if window_ok; then fail 'Close left the SauceFX window visible'; fi
    before=$(grep -c '^saucefx: spectrum sample$' "$WORK/app.log" || true)
    if [ "$before" -eq 0 ]; then fail 'visible playback produced no spectrum samples'; fi
    read -r PREV_TIME PREV_TICKS _ < <(read_metrics "$APP_PID" checked)
    sleep 5
    read -r NOW_TIME NOW_TICKS RSS_KB _ < <(read_metrics "$APP_PID" checked)
    CPU=$(cpu_percent "$PREV_TICKS" "$PREV_TIME" "$NOW_TICKS" "$NOW_TIME")
    RSS_MB=$(((RSS_KB + 1023) / 1024))
    after=$(grep -c '^saucefx: spectrum sample$' "$WORK/app.log" || true)
    if [ "$before" -ne "$after" ]; then fail "closed $phase window kept sampling the visualizer"; fi
    echo "soak: closed $phase rss=${RSS_MB}MB cpu=${CPU}% (full tree, cap<=${cap}%)"
    if awk -v c="$CPU" -v cap="$cap" 'BEGIN { exit !(c > cap) }'; then
        fail "closed $phase CPU ${CPU}% exceeds ${cap}%"
    fi
    if [ "$RSS_MB" -gt "$SOAK_RSS_MB" ]; then
        fail "closed $phase RSS ${RSS_MB}MB exceeds ${SOAK_RSS_MB}MB"
    fi
}

if [ "${#FAILURES[@]}" -eq 0 ]; then
    timeout 5 xdotool windowactivate --sync "$WIN_ID" key --clearmodifiers alt+F4
    sleep 1
    measure_closed playing 6
    downstream_audio_ok || fail 'downstream AppImageTestOutput monitor lost the 440 Hz stereo tone after Close'
    audio_ok || fail 'playback stopped when the window closed'
    kill "$FEED_PID" 2>/dev/null || true
    wait "$FEED_PID" 2>/dev/null || true
    unset 'PIDS[-1]'
    # Give the four-second silence detector and the last samples time to drain.
    sleep 6
    measure_closed idle 3
    if ! pactl list short sinks | awk '$2 == "SauceFX" {found=1} END {exit !found}'; then
        fail 'SauceFX sink missing after Close'
    fi
fi

if [ "${#FAILURES[@]}" -eq 0 ]; then
    echo "PASS: AppImage stayed alive, responsive and audio-connected for ${SOAK_SECONDS}s and settled in the background"
else
    printf 'FAIL: %s\n' "${FAILURES[@]}"
    exit 1
fi
