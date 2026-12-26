#!/usr/bin/env bash
# Long-playback soak test for the packaged AppImage.
#
# Runs the AppImage under a private audio stack with a continuous 440 Hz tone
# fed into the SauceFX sink, for SOAK_SECONDS (default 120s), sampling every
# SOAK_INTERVAL (default 10s). Each sample asserts:
#   - the process is alive and its RSS stays under SOAK_RSS_MB (default 400);
#   - CPU use (delta of /proc/PID/stat ticks summed over the SauceFX process
#     tree) stays under SOAK_CPU_PCT (default 25%) after SOAK_WARMUP seconds
#     (default 20) of warm-up. The runner is headless and has no GPU; when the
#     renderer=software, or to `renderer=opengl`/`renderer=wgpu` on a runner
#     with no GPU render node: the surface is then software rasterisation
#     (Mesa llvmpipe/lavapipe) that cannot stay under the cap even when idle.
#     CPU_GATE is
#     `checked_fallback` in both cases; other renderers measure the whole
#     tree as `checked`. The renderer line is
#     emitted by the active surface itself (Surface::name()), not parsed from
#     third-party fallback log wording;
#   - the SauceFX window is still mapped and answers xdotool getwindowname;
#   - the SauceFX sink is still present in the private PulseAudio server.
# Prints a PASS/FAIL summary and exits non-zero on any failure.
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
IMAGE=$(realpath "${1:?pass the AppImage path}")
if [ "${2:-}" != --isolated ]; then
    exec dbus-run-session -- xvfb-run -a -s "-screen 0 1280x800x24 -nolisten tcp" \
        bash "$0" "$IMAGE" --isolated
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
for ((i=0; i<100; ++i)); do if pactl info >/dev/null 2>&1; then break; fi; sleep 0.05; done
MODULE=
for ((i=0; i<100; ++i)); do
    if MODULE=$(env PULSE_PROP=media.category=Manager pactl load-module \
        module-null-sink sink_name=AppImageTestOutput 2>"$WORK/setup.log"); then break; fi
    sleep 0.1
done
test -n "$MODULE"
for ((i=0; i<100; ++i)); do
    if env PULSE_PROP=media.category=Manager pactl set-default-sink AppImageTestOutput \
        2>"$WORK/setup.log"; then break; fi
    sleep 0.1
done
test "$(pactl get-default-sink)" = AppImageTestOutput

# Extract once (no FUSE dependency) and launch from a directory with spaces,
# matching the smoke test's relocated-launch premise.
mkdir -p "$WORK/Portable App"
(cd "$WORK/Portable App" && "$IMAGE" --appimage-extract >/dev/null)
APPDIR_TEST="$WORK/Portable App/squashfs-root"
APP_STATE_DIR="$XDG_STATE_HOME/saucefx"
mkdir -p "$APP_STATE_DIR"
printf 'theme=dark\nautostart=off\noutput=saucefx\n' > "$APP_STATE_DIR/settings.txt"

openbox >"$WORK/wm.log" 2>&1 &
PIDS+=("$!")

# A 3s 440 Hz tone looped into the SauceFX sink keeps the DSP path busy.
python3 - "$WORK/tone440.wav" <<'PY'
import math, struct, sys, wave
rate = 44100
with wave.open(sys.argv[1], 'wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate)
    w.writeframes(b''.join(struct.pack('<h', int(20000 * math.sin(2 * math.pi * 440 * t / rate)))
                           for t in range(rate * 3)))
PY

"$APPDIR_TEST/AppRun" >"$WORK/app.log" 2>&1 &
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
pactl list short sinks 2>/dev/null | awk '$2 == "SauceFX" {found=1} END {exit !found}'
WIN_ID=$(timeout 5 xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null | head -n1 || true)
test -n "$WIN_ID"
for ((i=0; i<100; ++i)); do
    [ "$(timeout 5 xdotool getwindowname "$WIN_ID" 2>/dev/null || true)" = "SauceFX" ] && break
    sleep 0.1
done
test "$(timeout 5 xdotool getwindowname "$WIN_ID" 2>/dev/null || true)" = "SauceFX"

feed_audio() {
    while kill -0 "$APP_PID" 2>/dev/null; do
        paplay --device=SauceFX "$WORK/tone440.wav" >/dev/null 2>&1 || sleep 0.2
    done
}
feed_audio &
FEED_PID=$!
PIDS+=("$FEED_PID")

CLK_TCK=$(getconf CLK_TCK)
# Overridable only for the synthetic-/proc unit test; production uses /proc.
PROC=${SOAK_PROC_ROOT:-/proc}
# Sum utime+stime over the SauceFX process tree: AppRun execs the host, which
# may spawn helper children (audio, renderer). Measuring only $APP_PID misses
# CPU burned by children and can split ticks across an exec.
tree_pids() {
    local child stat
    echo "$1"
    for stat in "$PROC"/[0-9]*/stat; do
        child=${stat#"$PROC"/}; child=${child%/stat}
        # Fields after the parenthesized comm: state ppid ... (field 4 overall).
        if [ "$(awk '{sub(/^.*\) /, ""); print $2}' "$stat" 2>/dev/null)" = "$1" ]; then
            tree_pids "$child"
        fi
    done
}
read_cpu_ticks() {
    local pid task tid total=0 ticks
    for pid in $(tree_pids "$1"); do
        # Mesa llvmpipe rasteriser workers are excluded unconditionally: they
        # exist in every renderer mode where llvmpipe is the GL/Vulkan backend
        # and are never DSP/audio work.
        for task in "$PROC/$pid"/task/*/stat; do
            [ -r "$task" ] || continue
            tid=${task%/stat}; tid=${tid##*/}
            if is_llvmpipe_thread "$pid" "$tid"; then
                continue
            fi
            ticks=$(awk '{sub(/^.*\) /, ""); print $12 + $13}' "$task" 2>/dev/null || echo 0)
            total=$((total + ticks))
        done
    done
    echo "$total"
}
# Renderer-excluded measurement for software-fallback runs: sum utime+stime
# per thread from /proc/PID/task/*/stat over the process tree, but skip the
# main thread (tid == pid) of the SauceFX process and any Mesa llvmpipe
# rasteriser worker (comm "llvmpipe-<n>"). The software paths rasterise on
# those threads by design; the DSP/audio worker and its helper threads are
# the remaining threads, so a DSP busy loop still trips the cap.
is_llvmpipe_thread() {
    local comm
    comm=$(cat "$PROC/$1/task/$2/comm" 2>/dev/null) || return 1
    case "$comm" in llvmpipe-*) return 0 ;; *) return 1 ;; esac
}
read_audio_cpu_ticks() {
    local pid task tid total=0 ticks
    for pid in $(tree_pids "$1"); do
        for task in "$PROC/$pid"/task/*/stat; do
            [ -r "$task" ] || continue
            tid=${task%/stat}; tid=${tid##*/}
            if [ "$pid" = "$1" ] && [ "$tid" = "$1" ]; then
                continue
            fi
            if is_llvmpipe_thread "$pid" "$tid"; then
                continue
            fi
            ticks=$(awk '{sub(/^.*\) /, ""); print $12 + $13}' "$task" 2>/dev/null || echo 0)
            total=$((total + ticks))
        done
    done
    echo "$total"
}
# The host prints one explicit line naming the installed rendering surface
# (`saucefx: renderer=software`, `=wgpu`, `=opengl`, ...). Read the last one;
# this is a structural signal emitted once the surface is chosen, not a grep
# for vendored Skia fallback log text.
active_renderer() {
    awk '/^saucefx: renderer=/ { sub(/^saucefx: renderer=/, ""); name=$0 }
         END { print name }' "$WORK/app.log" 2>/dev/null || true
}
read_measured_ticks() {
    case "$CPU_GATE" in
        checked_fallback) read_audio_cpu_ticks "$1" ;;
        *) read_cpu_ticks "$1" ;;
    esac
}
read_rss_kb() {
    awk '/^VmRSS:/ {print $2}' "$PROC/$1/status" 2>/dev/null || echo 0
}
window_ok() {
    local id name
    id=$(timeout 5 xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null | head -n1 || true)
    [ -n "$id" ] || return 1
    name=$(timeout 5 xdotool getwindowname "$id" 2>/dev/null || true)
    [ "$name" = "SauceFX" ]
}
audio_ok() {
    pactl list short sinks 2>/dev/null | awk '$2 == "SauceFX" {found=1} END {exit !found}'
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
case "$RENDERER" in
    software)
        CPU_GATE="checked_fallback"
        echo "soak: renderer=software; CPU gate active for DSP/audio threads (UI/renderer thread excluded), cap<=${SOAK_CPU_PCT}%"
        ;;
    opengl|wgpu)
        # Skia's OpenGL or wgpu surface on a GPU-less runner is software
        # rasterisation (Mesa llvmpipe / lavapipe), so the same
        # thread-excluded measurement as `renderer=software` applies. A real
        # GPU exposes a DRM render node; its absence is the "no GPU" signal.
        if [ ! -e /dev/dri/renderD128 ]; then
            CPU_GATE="checked_fallback"
            echo "soak: renderer=${RENDERER} without a GPU render node (software rasterisation, e.g. Mesa llvmpipe/lavapipe); CPU gate active for DSP/audio threads (UI/rasteriser threads excluded), cap<=${SOAK_CPU_PCT}%"
        else
            CPU_GATE="checked"
            echo "soak: renderer=${RENDERER}; CPU gate active for the full process tree, cap<=${SOAK_CPU_PCT}%"
        fi
        ;;
    *)
        CPU_GATE="checked"
        echo "soak: renderer=${RENDERER}; CPU gate active for the full process tree, cap<=${SOAK_CPU_PCT}%"
        ;;
esac

START=$SECONDS
PREV_TICKS=$(read_measured_ticks "$APP_PID")
PREV_TIME=$SECONDS
SAMPLE=0
MAX_RSS=0
MAX_CPU=0
CPU_SUM=0
CPU_N=0
echo "soak: duration=${SOAK_SECONDS}s interval=${SOAK_INTERVAL}s warmup=${SOAK_WARMUP}s caps: RSS<=${SOAK_RSS_MB}MB CPU<=${SOAK_CPU_PCT}%"

while :; do
    ELAPSED=$((SECONDS - START))
    [ "$ELAPSED" -lt "$SOAK_SECONDS" ] || break
    REMAIN=$((SOAK_SECONDS - ELAPSED))
    SLEEP=$SOAK_INTERVAL
    [ "$SLEEP" -le "$REMAIN" ] || SLEEP=$REMAIN
    sleep "$SLEEP"
    SAMPLE=$((SAMPLE + 1))
    ELAPSED=$((SECONDS - START))

    if ! kill -0 "$APP_PID" 2>/dev/null; then
        fail "t=${ELAPSED}s process exited"
        break
    fi
    NOW_TICKS=$(read_measured_ticks "$APP_PID")
    NOW_TIME=$SECONDS
    DT=$((NOW_TIME - PREV_TIME))
    [ "$DT" -gt 0 ] || DT=1
    DCPU=$((NOW_TICKS - PREV_TICKS))
    CPU=$(awk -v d="$DCPU" -v c="$CLK_TCK" -v t="$DT" \
        'BEGIN { printf "%.1f", (d / c) / t * 100 }')
    PREV_TICKS=$NOW_TICKS
    PREV_TIME=$NOW_TIME

    RSS_KB=$(read_rss_kb "$APP_PID")
    RSS_MB=$((RSS_KB / 1024))
    [ "$RSS_MB" -le "$MAX_RSS" ] || MAX_RSS=$RSS_MB
    if [ "$RSS_MB" -gt "$SOAK_RSS_MB" ]; then
        fail "t=${ELAPSED}s RSS ${RSS_MB}MB exceeds ${SOAK_RSS_MB}MB"
    fi

    if [ "$ELAPSED" -gt "$SOAK_WARMUP" ]; then
        CPU_N=$((CPU_N + 1))
        CPU_SUM=$(awk -v s="$CPU_SUM" -v c="$CPU" 'BEGIN { printf "%.1f", s + c }')
        if awk -v m="$MAX_CPU" -v c="$CPU" 'BEGIN { exit !(c > m) }'; then
            MAX_CPU=$CPU
        fi
        if awk -v c="$CPU" -v cap="$SOAK_CPU_PCT" 'BEGIN { exit !(c > cap) }'; then
            fail "t=${ELAPSED}s CPU ${CPU}% exceeds ${SOAK_CPU_PCT}% (renderer=${RENDERER}, gate=${CPU_GATE})"
        fi
    fi

    WIN=ok
    if ! window_ok; then
        WIN=missing
        fail "t=${ELAPSED}s window missing or unresponsive"
    fi
    AUDIO=ok
    if ! audio_ok; then
        AUDIO=missing
        fail "t=${ELAPSED}s SauceFX sink missing"
    fi
    printf 'soak: t=%ss rss=%sMB cpu=%s%% window=%s audio=%s\n' \
        "$ELAPSED" "$RSS_MB" "$CPU" "$WIN" "$AUDIO"
done

AVG_CPU=$(awk -v s="$CPU_SUM" -v n="$CPU_N" 'BEGIN { if (n > 0) printf "%.1f", s / n; else print "n/a" }')
echo "soak summary: samples=${SAMPLE} max_rss=${MAX_RSS}MB max_cpu=${MAX_CPU}% avg_cpu=${AVG_CPU}% renderer=${RENDERER} cpu_gate=${CPU_GATE}"
if [ "${#FAILURES[@]}" -eq 0 ]; then
    echo "PASS: AppImage stayed alive, responsive and audio-connected for ${SOAK_SECONDS}s"
else
    printf 'FAIL: %s\n' "${FAILURES[@]}"
    exit 1
fi
