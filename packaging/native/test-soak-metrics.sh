#!/usr/bin/env bash
# Exercise the packaged soak sampler without a desktop, audio service or GPU.
set -euo pipefail
source "$(dirname -- "${BASH_SOURCE[0]}")/test-soak.sh"
WORK=$(mktemp -d)
trap 'rm -rf -- "$WORK"' EXIT
SOAK_PROC_ROOT=$WORK/proc
mkdir -p "$WORK/dri"

# A process or task with supplied utime, stime, cutime, cstime and RSS pages.
fixture() {
    local path=$SOAK_PROC_ROOT/$1
    mkdir -p "$path"
    printf '%s (%s) S %d 0 0 0 0 0 0 0 0 0 %d %d %d %d 0 0 0 0 0 0 %d\n' \
        "${path##*/}" "$2" "$3" "$4" "$5" "$6" "$7" "$8" > "$path/stat"
    printf '%s\n' "$2" > "$path/comm"
}
fixture 10 'App ) Name' 1 180 20 15 5 1000
fixture 10/task/10 'App ) Name' 1 80 10 0 0 1000
fixture 10/task/11 llvmpipe-0 1 75 5 0 0 1000
fixture 10/task/12 audio 1 25 5 0 0 1000
fixture 20 helper 10 30 10 0 0 500
fixture 20/task/20 helper 10 30 10 0 0 500
fixture 30 nested 20 50 10 0 0 250
fixture 40 unrelated 1 1000 0 0 0 1000

# Include reaped and nested children, never duplicate thread RSS. Only the
# Mesa fallback removes the UI thread and raster workers from the CPU cap.
read -r _ ticks rss full < <(read_metrics 10 checked)
[[ $ticks == 320 && $full == 320 && $rss == $((1750 * $(getconf PAGE_SIZE) / 1024)) ]]
read -r _ ticks rss full < <(read_metrics 10 checked_fallback)
[[ $ticks == 150 && $full == 320 ]]

# RSS in stat is a batched approximation. Prefer rollup when readable
# and fall back per process for kernels without that interface.
printf 'Rss:                4608 kB\nPss:                2800 kB\n' > "$SOAK_PROC_ROOT/10/smaps_rollup"
read -r _ ticks rss full < <(read_metrics 10 checked)
[[ $rss == $((4608 + 750 * $(getconf PAGE_SIZE) / 1024)) ]]

if read_metrics 99 checked >/dev/null 2>&1; then exit 1; fi
fixture 99 'dead app' 1 0 0 0 0 0
sed -i 's/) S /) Z /' "$SOAK_PROC_ROOT/99/stat"
if read_metrics 99 checked >/dev/null 2>&1; then exit 1; fi
printf '99 (partial) S 1\n' > "$SOAK_PROC_ROOT/99/stat"
if read_metrics 99 checked >/dev/null 2>&1; then exit 1; fi

[[ $(cpu_gate software "$SOAK_PROC_ROOT/10/task" "$WORK/dri") == checked ]]
[[ $(cpu_gate opengl "$SOAK_PROC_ROOT/20/task" "$WORK/dri") == checked_fallback ]]
touch "$WORK/dri/renderD129"
[[ $(cpu_gate wgpu "$SOAK_PROC_ROOT/20/task" "$WORK/dri") == checked ]]
[[ $(cpu_gate wgpu "$SOAK_PROC_ROOT/10/task" "$WORK/dri") == checked_fallback ]]
CLK_TCK=100
[[ $(cpu_percent 500 1250 550 3250) == 25.00 ]]
validate_timing 20 5 5
if validate_timing 20 5 20; then echo 'An all-warmup test skipped the playback CPU gate.' >&2; exit 1; fi
if validate_timing 120 0 20; then exit 1; fi
if validate_timing 0 10 0; then exit 1; fi
validate_timing 5 5 0

# The X server still knows a frozen window's title. Playback also needs
# evidence of a new application redraw within the measurement interval.
mkdir -p "$WORK/x-bin"
cat > "$WORK/x-bin/xdotool" <<'EOF'
#!/usr/bin/env bash
case $1 in
    search) echo 666 ;;
    getwindowname) echo SauceFX ;;
    *) exit 1 ;;
esac
EOF
chmod +x "$WORK/x-bin/xdotool"
printf 'saucefx: spectrum sample\n' > "$WORK/app.log"
offset=$(stat -c %s "$WORK/app.log")
printf 'saucefx: unrelated log line\n' >> "$WORK/app.log"
PATH="$WORK/x-bin:$PATH" window_ok
if PATH="$WORK/x-bin:$PATH" window_ok "$offset"; then
    echo 'A frozen window passed on a stale spectrum trace.' >&2
    exit 1
fi
printf 'saucefx: spectrum sample\n' >> "$WORK/app.log"
PATH="$WORK/x-bin:$PATH" window_ok "$offset"

# Downstream audio regression fixtures. The output must be RUNNING and a
# stereo 440 Hz capture must reach both channels.
AUDIO_BIN="$WORK/audio-bin"
mkdir -p "$AUDIO_BIN"
cat > "$AUDIO_BIN/pactl" <<'EOF'
#!/usr/bin/env bash
if [[ $1 == list && $2 == short && $3 == sinks ]]; then
    upstream=RUNNING
    downstream=RUNNING
    case ${AUDIO_FIXTURE:-pass} in
        upstream-idle) upstream=IDLE ;;
        attached-suspended) downstream=SUSPENDED ;;
    esac
    printf '42\tSauceFX\tmodule-null.c\ts16le 2ch 44100Hz\t%s\n' "$upstream"
    printf '43\tAppImageTestOutput\tmodule-null.c\ts16le 2ch 44100Hz\t%s\n' "$downstream"
elif [[ $1 == list && $2 == short && $3 == sink-inputs ]]; then
    sink=42
    if [[ ${AUDIO_FIXTURE:-pass} == wrong-sink ]]; then sink=43; fi
    printf '45\t%s\t7\tprotocol-native.c\ts16le 1ch 44100Hz\n' "$sink"
fi
EOF
cat > "$AUDIO_BIN/parecord" <<'EOF'
#!/usr/bin/env bash
[[ "$*" == '--device=AppImageTestOutput.monitor --raw --format=s16le --channels=2 --rate=44100' ]] || exit 1
python3 -c '
import math, os, struct, sys
mode = os.environ.get("AUDIO_FIXTURE", "pass")
frames = 1000 if mode == "short-capture" else 44100
frequency = 660 if mode == "wrong-frequency" else 440
with open(sys.stdout.fileno(), "wb", closefd=False) as out:
    for i in range(frames):
        x = int(18000 * math.sin(2 * math.pi * frequency * i / 44100))
        left = 0 if mode in ("running-silence", "missing-left") else x
        right = 0 if mode in ("running-silence", "missing-right") else x
        if mode == "late-dropout" and i >= frames // 2:
            right = 0
        out.write(struct.pack("<hh", left, right))
'
if [[ ${AUDIO_FIXTURE:-pass} == timed-capture ]]; then exec sleep 30; fi
EOF
chmod +x "$AUDIO_BIN/pactl" "$AUDIO_BIN/parecord"
FEED_PID=$$
PATH="$AUDIO_BIN:$PATH" AUDIO_FIXTURE=pass audio_ok
for fixture_case in attached-suspended upstream-idle wrong-sink; do
    if PATH="$AUDIO_BIN:$PATH" AUDIO_FIXTURE="$fixture_case" audio_ok; then
        echo "playback fixture unexpectedly passed: $fixture_case" >&2
        exit 1
    fi
done
for fixture_case in attached-suspended running-silence missing-left missing-right wrong-frequency short-capture late-dropout; do
    if PATH="$AUDIO_BIN:$PATH" AUDIO_FIXTURE="$fixture_case" downstream_audio_ok; then
        echo "downstream fixture unexpectedly passed: $fixture_case" >&2
        exit 1
    fi
done
PATH="$AUDIO_BIN:$PATH" AUDIO_FIXTURE=pass downstream_audio_ok
PATH="$AUDIO_BIN:$PATH" AUDIO_FIXTURE=timed-capture downstream_audio_ok
echo 'PASS: soak process accounting, renderer selection, CPU percentages and downstream audio'
