#!/usr/bin/env bash
# Regression for audit-036 fix #1, run against the extracted AppImage on a
# private X display (no audio service at first — that is the premise):
#
#   1. A deliberate Open with the audio service absent must map a visible
#      "waiting for audio" window promptly (inside 12s, far before the ~58s
#      retry budget is spent) instead of spending the budget invisibly.
#   2. When the audio stack starts mid-wait, the SAME window must become the
#      working session: exactly one window and one SauceFX sink, and the
#      seeded preset session must survive the transition.
#   3. A launch whose budget DOES exhaust must end in a visible failure
#      state (no silent exit with stderr only), and its Try again action
#      must really start the engine once audio is back.
#   4. A desktop Quit while the windowless --autostart login is still
#      retrying audio must stop the original instance cleanly (exit 0
#      within 3s of the request), leave no quit.request behind and map no
#      window or engine (audit-036 fix #2); Quit with no primary must stay
#      a no-op helper exit 0.
#
# The window caption carries the boot phase ("SauceFX — waiting for audio",
# "SauceFX — audio unavailable"), which is what these checks observe. The
# failure card's Try again button sits at a fixed offset in the 1040x568
# window: the action row is pinned at y = 568-84 (height 28) and holds a
# 108px Try again and an 84px Quit button centred (108+10+84=202), so the
# Try again centre is at (473, 498) in window coordinates. The waiting card
# shows only the 84px Quit button, centred at (520, 498).
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
IMAGE=$(realpath "${1:?pass the AppImage path}")
if [ "${2:-}" != --isolated ]; then
    exec "$SCRIPT_DIR/run-test-session.sh" x11 bash "$0" "$IMAGE" --isolated
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-audio-wait.XXXXXX")
RUN_DIR=$(mktemp -d "${TMPDIR:-/tmp}/sfx-wait-run.XXXXXX")
ROOT=$(cd -- "$SCRIPT_DIR/../../.." && pwd)
PIDS=()
AUDIO_PIDS=()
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
mkdir -p "$XDG_RUNTIME_DIR" "$HOME" "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d" \
    "$WORK/shots"
chmod 700 "$XDG_RUNTIME_DIR"
cat > "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d/90-isolated.conf" <<'EOF'
wireplumber.profiles = { main = {
  monitor.alsa = disabled
  monitor.bluez = disabled
  monitor.v4l2 = disabled
  monitor.libcamera = disabled
} }
EOF

# The premise: a healthy display, deliberately NO audio service yet.
test ! -S "$XDG_RUNTIME_DIR/pulse/native"
test ! -S "$XDG_RUNTIME_DIR/pipewire-0"

mkdir -p "$WORK/Portable App"
(cd "$WORK/Portable App" && "$IMAGE" --appimage-extract >/dev/null)
APPDIR_TEST="$WORK/Portable App/squashfs-root"
APP_STATE_DIR="$XDG_STATE_HOME/saucefx"
APP_RUNTIME_DIR="$XDG_RUNTIME_DIR/app/io.github.sauucee.SauceFX"
assert_no_quit_request() {
    test ! -e "$APP_RUNTIME_DIR/quit.request"
    test ! -e "$APP_STATE_DIR/quit.request"
}
mkdir -p "$APP_STATE_DIR"
printf 'theme=dark\noutput=saucefx\n' > "$APP_STATE_DIR/settings.txt"
python3 - "$APP_STATE_DIR/preset-session.txt" <<'PY'
import sys
from pathlib import Path
frequencies = [20, 25, 31.5, 40, 50, 63, 80, 100, 125, 160, 200, 250, 315, 400,
    500, 630, 800, 1000, 1250, 1600, 2000, 2500, 3150, 4000, 5000, 6300, 8000,
    10000, 12500, 16000, 20000]
lines = ['version=1', 'preset=/tmp/old-AppImage-mount/usr/share/saucefx/presets/Factsoft/Default.fac',
    'factory-preset=Default.fac', 'power=1', 'bands=31']
lines += [f'effect{i}=0' for i in range(5)]
for i, frequency in enumerate(frequencies):
    lines += [f'eq{i}freq={frequency}', f'eq{i}gain={3 if i == 17 else 0}']
Path(sys.argv[1]).write_text('\n'.join(lines) + '\n')
PY

start_audio() {
    pipewire >"$WORK/pipewire-$1.log" 2>&1 &
    local pw=$!
    PIDS+=("$pw")
    AUDIO_PIDS+=("$pw")
    for ((i = 0; i < 100; ++i)); do [ ! -S "$XDG_RUNTIME_DIR/pipewire-0" ] || break; sleep 0.05; done
    test -S "$XDG_RUNTIME_DIR/pipewire-0"
    pipewire-pulse >"$WORK/pulse-$1.log" 2>&1 &
    local pu=$!
    PIDS+=("$pu")
    AUDIO_PIDS+=("$pu")
    wireplumber >"$WORK/wireplumber-$1.log" 2>&1 &
    local wp=$!
    PIDS+=("$wp")
    AUDIO_PIDS+=("$wp")
    for ((i = 0; i < 100; ++i)); do if pactl info >/dev/null 2>&1; then break; fi; sleep 0.05; done
    # WirePlumber may not have granted manager access to factories yet; retry
    # like smoke-test.sh does instead of failing on the first attempt.
    local module=
    for ((i = 0; i < 100; ++i)); do
        if module=$(env PULSE_PROP=media.category=Manager pactl load-module \
            module-null-sink sink_name=AppImageTestOutput 2>>"$WORK/setup-$1.log"); then break; fi
        sleep 0.1
    done
    test -n "$module"
    for ((i = 0; i < 50; ++i)); do
        if pactl list short sinks 2>/dev/null | grep -q AppImageTestOutput; then break; fi
        sleep 0.1
    done
    pactl list short sinks | grep -q AppImageTestOutput
}

stop_audio() {
    for pid in "${AUDIO_PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${AUDIO_PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
    AUDIO_PIDS=()
    for ((i = 0; i < 100; ++i)); do
        if [ ! -S "$XDG_RUNTIME_DIR/pipewire-0" ] && [ ! -S "$XDG_RUNTIME_DIR/pulse/native" ]; then
            break
        fi
        sleep 0.05
    done
    test ! -S "$XDG_RUNTIME_DIR/pipewire-0"
    test ! -S "$XDG_RUNTIME_DIR/pulse/native"
}

# Visible app windows of the running instance, one "id<TAB>name" per line.
app_windows() {
    local id
    for id in $(xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null || true); do
        printf '%s\t%s\n' "$id" "$(xdotool getwindowname "$id" 2>/dev/null || true)"
    done
}

launch() {
    local log=$1
    shift
    "$APPDIR_TEST/AppRun" "$@" >"$log" 2>&1 &
    APP_PID=$!
    PIDS+=("$APP_PID")
}

# Return the one visible window ID in this phase; duplicates fail the match.
phase_window() {
    app_windows | awk -F '\t' -v title="$1" '
        NR == 1 && $1 ~ /^[0-9]+$/ && $2 == title { id=$1 }
        END { if (NR != 1 || !id) exit 1; print id }'
}
wait_for_waiting() {
    local i
    for ((i=0; i<120; ++i)); do
        if WAIT_ID=$(phase_window 'SauceFX — waiting for audio'); then return 0; fi
        kill -0 "$APP_PID"
        sleep 0.1
    done
    echo "FAIL: expected one waiting window for PID $APP_PID at line ${BASH_LINENO[0]}" >&2
    echo 'Visible SauceFX windows (ID and title):' >&2
    app_windows >&2
    # Include unmapped windows and unexpected classes. A PID-only xdotool
    # search can mistake a chained command for its optional search pattern.
    timeout 5 bash -c '
        xprop -root _NET_SUPPORTING_WM_CHECK _NET_CLIENT_LIST _NET_ACTIVE_WINDOW
        for id in $(xdotool search --pid "$1"); do
            echo "X11 window $id"
            xprop -id "$id" _NET_WM_PID WM_CLASS WM_STATE _NET_WM_NAME
        done
    ' _ "$APP_PID" >&2 || true
    return 1
}
# On the standard-size window the two real edits below were independently
# exercised on the pre-fix packaged mixer. An unchanged seed cannot pass.
edit_and_check_save() {
    local id=$1 key=$2 before=$3 after=$4 px=$5 py=$6 geom i
    local file="$APP_STATE_DIR/preset-session.txt"
    test "$(phase_window 'SauceFX')" = "$id"
    geom=$(xdotool getwindowgeometry --shell "$id")
    grep -Fxq 'WIDTH=1040' <<<"$geom" && grep -Fxq 'HEIGHT=568' <<<"$geom" || return 1
    grep -Eq "^${key}=${before}([.]0+)?$" "$file" || return 1
    xdotool mousemove --window "$id" "$px" "$py" click 1
    for ((i=0; i<100; ++i)); do
        if grep -Eq "^${key}=${after}([.]0+)?$" "$file"; then return 0; fi
        kill -0 "$APP_PID"
        sleep 0.1
    done
    echo "FAIL: ${key} did not change from ${before} to ${after} on disk" >&2
    return 1
}

# --- 1: a headless login receives exactly ONE deliberate Open ---
launch "$WORK/app1.log" --autostart
for ((i=0; i<100; ++i)); do
    test -z "$(app_windows)"
    if grep -q 'retrying the audio engine' "$WORK/app1.log"; then break; fi
    kill -0 "$APP_PID"
    sleep 0.1
done
grep -q 'retrying the audio engine' "$WORK/app1.log"
test -z "$(app_windows)"
# A window manager taking over the desktop at login can lose the first
# MapRequest. Reproduce that race without depending on Openbox startup speed.
# Accept just that request on the private display, then let Openbox take over.
timeout 8 python3 - "$APPDIR_TEST/AppRun" >"$WORK/open-once.log" 2>&1 <<'PY'
import ctypes as c
import subprocess, sys

x = c.CDLL('libX11.so.6')
x.XOpenDisplay.restype = c.c_void_p
x.XDefaultRootWindow.restype = c.c_ulong
display = c.c_void_p(x.XOpenDisplay(None))
assert display, 'no private X display'
root = c.c_ulong(x.XDefaultRootWindow(display))
x.XSelectInput(display, root, c.c_long(1 << 20))  # SubstructureRedirectMask
x.XSync(display, 0)
subprocess.run([sys.argv[1]], check=True, timeout=5)
event = (c.c_long * 24)()  # XEvent
while True:
    x.XNextEvent(display, c.byref(event))
    if c.c_int.from_buffer(event).value == 20:  # MapRequest
        break
x.XCloseDisplay(display)
PY
grep -Fq 'asked it to show its window' "$WORK/open-once.log"
openbox >"$WORK/wm.log" 2>&1 &
PIDS+=("$!")
wait_for_waiting
LOGIN_WAIT_ID=$WAIT_ID
import -window root "$WORK/shots/1-waiting.png" 2>/dev/null || true
echo "audio-wait: visible waiting window mapped with the retry budget still running"

# --- 2: audio arrives mid-wait: the SAME window becomes the session ---
# A default-device change alone does not prove that the mixer responds.
# Identify the original window, check the restored session, then edit it.
start_audio 1
TRANSITION=
for ((i = 0; i < 300; ++i)); do
    if kill -0 "$APP_PID" 2>/dev/null &&
        pactl list short sinks 2>/dev/null | grep -q SauceFX &&
        app_windows | grep -vq 'waiting for audio' &&
        app_windows | grep -q $'\tSauceFX$'; then
        TRANSITION=1
        break
    fi
    sleep 0.1
done
test -n "$TRANSITION" || {
    echo "FAIL: no working transition within 30s of audio ready" >&2
    app_windows >&2 || true
    pactl list short sinks >&2 || true
    exit 1
}
import -window root "$WORK/shots/2-transitioned.png" 2>/dev/null || true
test "$(app_windows | wc -l)" -eq 1
test "$(pactl list short sinks | grep -c SauceFX)" -eq 1
# The seeded session survived the boot: the save timer rewrites it with the
# real preset path and the non-default band value.
for ((i = 0; i < 100; ++i)); do
    if grep -Fqx "preset=$APPDIR_TEST/usr/share/saucefx/presets/Factsoft/Default.fac" \
        "$APP_STATE_DIR/preset-session.txt" &&
        grep -qx 'eq17gain=3.000000' "$APP_STATE_DIR/preset-session.txt"; then
        break
    fi
    sleep 0.1
done
grep -Fqx "preset=$APPDIR_TEST/usr/share/saucefx/presets/Factsoft/Default.fac" \
    "$APP_STATE_DIR/preset-session.txt"
grep -qx 'eq17gain=3.000000' "$APP_STATE_DIR/preset-session.txt"
kill -0 "$APP_PID"
edit_and_check_save "$LOGIN_WAIT_ID" effect0 0 7 212 354
echo "audio-wait: one Open became the working mixer on the same window; Clarity 0 -> 7 saved"

# --- 3: quit session one, exhaust the budget, fail visibly, retry works ---
"$APPDIR_TEST/AppRun" --quit >"$WORK/quit1.log" 2>&1
for ((i = 0; i < 100; ++i)); do kill -0 "$APP_PID" 2>/dev/null || break; sleep 0.1; done
test "$(kill -0 "$APP_PID" 2>/dev/null && echo alive || echo dead)" = dead
wait "$APP_PID"  # The working session must quit cleanly, not just disappear.

# Leave Pulse operational but make the capture connection hang. A second
# Open must reach the login process and allow Alt+F4 during the FIRST
# connection attempt. A server that immediately refuses a connection does
# not exercise this path.
python3 - "$APPDIR_TEST/AppRun" "$WORK" <<'PY'
import os, pathlib, socket, subprocess, sys, time
app, work = sys.argv[1:]
remote = 'saucefx-stalled'
with socket.socket(socket.AF_UNIX) as server, open(work + '/stalled.log', 'wb') as log:
    server.bind(os.path.join(os.environ['PIPEWIRE_RUNTIME_DIR'], remote))
    server.listen()
    server.settimeout(10)
    primary = subprocess.Popen([app, '--autostart'], env=dict(os.environ, PIPEWIRE_REMOTE=remote),
                               stdout=log, stderr=log)
    try:
        with server.accept()[0] as connection:
            deadline = time.monotonic() + 4
            subprocess.run([app], stdout=log, stderr=log, check=True, timeout=3)
            window = subprocess.check_output(
                ['xdotool', 'search', '--sync', '--onlyvisible', '--name', '^SauceFX .*waiting for audio$'],
                text=True, timeout=max(0.01, deadline - time.monotonic())).strip()
            assert window.isdigit(), window
            subprocess.run(['xdotool', 'windowactivate', '--sync', window, 'key', 'alt+F4'],
                           timeout=2, check=True)
            assert primary.wait(timeout=2) == 0
    finally:
        if primary.poll() is None:
            primary.kill()
            primary.wait()
assert 'retrying the audio engine' not in pathlib.Path(work, 'stalled.log').read_text()
PY
if pactl list short modules | grep -F 'sink_name=SauceFX '; then
    echo 'FAIL: closing the waiting window left a virtual sink behind' >&2
    exit 1
fi
echo 'audio-wait: Open and Alt+F4 work while PipeWire is stalled, no leaked sink'
stop_audio

# --- 3b (audit-036 fix #2): desktop Quit stops the windowless login wait ---
# The windowless autostart retry polls the request markers between attempts:
# a packaged --quit must end the ORIGINAL instance promptly, leave no
# quit.request behind and map no window — the helper already reported
# success to the desktop shell, so a leftover retrying process is the bug.
launch "$WORK/app3.log" --autostart
for ((i=0; i<100; ++i)); do
    test -z "$(app_windows)"
    if grep -q 'retrying the audio engine' "$WORK/app3.log"; then break; fi
    kill -0 "$APP_PID"
    sleep 0.1
done
grep -q 'retrying the audio engine' "$WORK/app3.log"
test -z "$(app_windows)"
HEADLESS_PID=$APP_PID
kill -0 "$HEADLESS_PID"
test -f "$APP_RUNTIME_DIR/app.lock"
assert_no_quit_request
# One deadline from invocation, not three seconds starting after an
# unbounded helper. The parent still owns and reaps the original instance.
if ! timeout -k 1 3 bash -c '
    "$1" --quit || exit 1
    while kill -0 "$2" 2>/dev/null; do sleep 0.05; done
' _ "$APPDIR_TEST/AppRun" "$HEADLESS_PID" >"$WORK/quit-headless.log" 2>&1; then
    echo "FAIL: desktop Quit did not stop the windowless retrying instance within 3s" >&2
    exit 1
fi
wait "$HEADLESS_PID"  # disappearing with an error is not a clean Quit
assert_no_quit_request
test -z "$(app_windows)"  # Quit must not map a window
test ! -S "$XDG_RUNTIME_DIR/pulse/native"  # Quit must not start an engine
assert_no_instance() {
    local proc_dir
    for proc_dir in /proc/[0-9]*; do
        if [ "$(readlink "$proc_dir/exe" 2>/dev/null)" = "$APPDIR_TEST/usr/bin/SauceFX" ]; then
            echo "FAIL: a SauceFX process survived Quit: $proc_dir" >&2
            return 1
        fi
    done
    return 0
}
assert_no_instance
echo "audio-wait: desktop Quit stopped the windowless retrying instance cleanly"
# Quit with no primary: the helper must exit 0 and start nothing.
timeout 10 "$APPDIR_TEST/AppRun" --quit >"$WORK/quit-no-primary.log" 2>&1
assert_no_quit_request
test -z "$(app_windows)"
test ! -S "$XDG_RUNTIME_DIR/pulse/native"
assert_no_instance

launch "$WORK/app2.log"
APP2_PID=$APP_PID
wait_for_waiting
FOREGROUND_WAIT_ID=$WAIT_ID
FAILED=
for ((i = 0; i < 1200; ++i)); do
    if app_windows | grep -q 'audio unavailable'; then
        FAILED=1
        break
    fi
    if ! kill -0 "$APP2_PID" 2>/dev/null; then
        echo "FAIL: the launch exited instead of showing the failure state (code will be logged)" >&2
        exit 1
    fi
    sleep 0.1
done
test -n "$FAILED" || { echo "FAIL: no visible failure state within 120s" >&2; exit 1; }
kill -0 "$APP2_PID"
# Derive the retry budget from the source instead of hardcoding it.
EXPECTED_RETRIES=$(grep -Eo 'ENGINE_START_MAX_ATTEMPTS: u32 = [0-9]+' \
    "$ROOT/crates/saucefx-host/src/fxpw.rs" | grep -Eo '[0-9]+$')
test -n "$EXPECTED_RETRIES" || { echo "FAIL: could not read ENGINE_START_MAX_ATTEMPTS" >&2; exit 1; }
test "$(grep -c 'retrying the audio engine' "$WORK/app2.log")" -eq "$EXPECTED_RETRIES"
import -window root "$WORK/shots/3-failed.png" 2>/dev/null || true
echo "audio-wait: spent budget ends in the visible failure state, process alive"

FAILED_ID=$(phase_window 'SauceFX — audio unavailable')
test "$FAILED_ID" = "$FOREGROUND_WAIT_ID"
GEOM=$(xdotool getwindowgeometry --shell "$FAILED_ID")
grep -Fxq 'WIDTH=1040' <<<"$GEOM"
grep -Fxq 'HEIGHT=568' <<<"$GEOM"
# Keep audio unavailable through a repeated click. The failure overlay must
# clear and the same window must actually enter a fresh waiting phase.
xdotool mousemove --window "$FAILED_ID" 473 498 click --repeat 2 --delay 80 1
wait_for_waiting
test "$WAIT_ID" = "$FAILED_ID"
start_audio 2
RECOVERED=
for ((i = 0; i < 200; ++i)); do
    if kill -0 "$APP2_PID" 2>/dev/null &&
        pactl list short sinks 2>/dev/null | grep -q SauceFX &&
        app_windows | grep -q $'\tSauceFX$' &&
        ! app_windows | grep -q 'audio unavailable'; then
        RECOVERED=1
        break
    fi
    sleep 0.1
done
test -n "$RECOVERED" || {
    echo "FAIL: Try again did not start the engine within 20s" >&2
    app_windows >&2 || true
    exit 1
}
import -window root "$WORK/shots/4-recovered.png" 2>/dev/null || true
for ((i = 0; i < 100; ++i)); do
    if grep -Fqx "preset=$APPDIR_TEST/usr/share/saucefx/presets/Factsoft/Default.fac" \
        "$APP_STATE_DIR/preset-session.txt"; then
        break
    fi
    sleep 0.1
done
grep -Fqx "preset=$APPDIR_TEST/usr/share/saucefx/presets/Factsoft/Default.fac" \
    "$APP_STATE_DIR/preset-session.txt"
kill -0 "$APP2_PID"
test "$(pactl list short sinks | awk '$2 == "SauceFX" {n++} END {print n+0}')" -eq 1
edit_and_check_save "$FAILED_ID" eq17gain 3 6 694 388
echo "PASS: after Retry the same window accepted and saved a new 1 kHz edit (+3 to +6 dB)"

# --- 6: the waiting card is actionable before the budget is spent ---
# A deliberate Open with no audio service must offer Quit immediately, not
# only after the ~58s retry budget: click the centred Quit button on the
# waiting card and require a clean exit with no leftover marker.
"$APPDIR_TEST/AppRun" --quit >"$WORK/quit2.log" 2>&1
for ((i = 0; i < 100; ++i)); do kill -0 "$APP2_PID" 2>/dev/null || break; sleep 0.1; done
test "$(kill -0 "$APP2_PID" 2>/dev/null && echo alive || echo dead)" = dead
wait "$APP2_PID"
stop_audio
launch "$WORK/app4.log"
wait_for_waiting
WAITING_QUIT_ID=$WAIT_ID
xdotool mousemove --window "$WAITING_QUIT_ID" 520 498 click 1
for ((i = 0; i < 50; ++i)); do kill -0 "$APP_PID" 2>/dev/null || break; sleep 0.1; done
test "$(kill -0 "$APP_PID" 2>/dev/null && echo alive || echo dead)" = dead
wait "$APP_PID"  # a clean Quit exits 0; disappearing with an error is not enough
test -z "$(app_windows)"
assert_no_quit_request
assert_no_instance
echo "audio-wait: the waiting card's Quit button ended the launch before the budget was spent"
