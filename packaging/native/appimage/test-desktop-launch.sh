#!/usr/bin/env bash
# Desktop-entry launch proxy for the GNOME dock-click proof.
#
# Installs the shipped .desktop entry into a private XDG_DATA_HOME with its
# Exec/TryExec pointing at the AppImage, refreshes the desktop database, and
# launches it the way a desktop shell would (gio launch, falling back to
# gtk-launch, then to parsing Exec from the installed entry). Asserts that:
#
#   1. The installed entry validates and keeps
#      StartupWMClass=io.github.sauucee.SauceFX.
#   2. A visible window with class io.github.sauucee.SauceFX and title
#      "SauceFX" is mapped.
#   3. The process owning that window is the AppImage (its /proc/PID/exe is
#      inside an AppImage mount/extraction and its environment carries
#      APPIMAGE=<image>), not a host-installed SauceFX.
#   4. The login entry preserves extraction mode, and Show Window and Quit
#      reach the original process from a new runtime extraction.
#
# This is the cheap proxy for the GNOME dock-click proof: it exercises the
# desktop entry + desktop database + StartupWMClass path under Xvfb, without
# a full GNOME Shell session.
set -euo pipefail
if [ -n "${DEBUG_TRACE:-}" ]; then set -x; fi

fail() {
    echo "FAIL: $*" >&2
    exit 1
}
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
IMAGE=$(realpath "${1:?pass the AppImage path}")
if [ "${2:-}" != --isolated ]; then
    exec "$SCRIPT_DIR/run-test-session.sh" x11 bash "$0" "$IMAGE" --isolated
fi

DESKTOP_ID=io.github.sauucee.SauceFX
WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-desktop-launch.XXXXXX")
RUN_DIR=$(mktemp -d "${TMPDIR:-/tmp}/sfx-launch-run.XXXXXX")
PIDS=()
LAUNCH_PID=
launch_appimage() {
    # GIO exits after spawning the image. Give each launch its own process
    # group so failed attempts and their children can be cleaned up together.
    setsid "$@" &
    LAUNCH_PID=$!
}
is_test_appimage() {
    # Check membership before reading the environment of a window owner.
    [ "$(ps -o sid= -p "${1##*/}" 2>/dev/null | tr -d ' ')" = "$LAUNCH_PID" ] &&
        [ -r "$1/environ" ] &&
        grep -zFxq "XDG_RUNTIME_DIR=$RUN_DIR" "$1/environ" 2>/dev/null &&
        grep -zFxq "APPIMAGE=$IMAGE" "$1/environ" 2>/dev/null
}
kill_appimage() {
    if [ -n "$LAUNCH_PID" ]; then
        kill -- "-$LAUNCH_PID" 2>/dev/null || true
        wait "$LAUNCH_PID" 2>/dev/null || true
        LAUNCH_PID=
    fi
}
cleanup() {
    local result=$?
    if [ "$result" -ne 0 ]; then cat "$WORK"/*.log >&2 || true; fi
    kill_appimage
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
unset APPDIR APPIMAGE FXSOUND_REG_FILE PIPEWIRE_REMOTE PULSE_RUNTIME_PATH
unset PIPEWIRE_CONFIG_DIR WIREPLUMBER_CONFIG_DIR
# Avoid a FUSE dependency on CI runners: the runtime extracts and runs the
# AppImage in place, still setting APPIMAGE and exposing the bundled binary.
export APPIMAGE_EXTRACT_AND_RUN=1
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

# Private audio stack, so the app reaches its normal "SauceFX" window instead
# of the waiting-for-audio surface.
pipewire >"$WORK/pipewire.log" 2>&1 &
PIDS+=("$!")
for ((i=0; i<100; ++i)); do [ ! -S "$XDG_RUNTIME_DIR/pipewire-0" ] || break; sleep 0.05; done
[ -S "$XDG_RUNTIME_DIR/pipewire-0" ] || fail "pipewire did not create its socket"
pipewire-pulse >"$WORK/pulse.log" 2>&1 &
PIDS+=("$!")
wireplumber >"$WORK/wireplumber.log" 2>&1 &
PIDS+=("$!")
bash "$SCRIPT_DIR/setup-test-output.sh" "$PULSE_SERVER" 2>"$WORK/setup.log"

openbox >"$WORK/wm.log" 2>&1 &
PIDS+=("$!")

# Extract the desktop entry after linuxdeploy and appimagetool have rewritten
# it. A source-tree entry would miss broken or dropped packaged actions.
(cd "$WORK" && env -u APPIMAGE_EXTRACT_AND_RUN "$IMAGE" --appimage-extract "$DESKTOP_ID.desktop" >/dev/null)
DESKTOP_SRC="$WORK/squashfs-root/$DESKTOP_ID.desktop"
DESKTOP_DIR="$XDG_DATA_HOME/applications"
DESKTOP_FILE="$DESKTOP_DIR/$DESKTOP_ID.desktop"
mkdir -p "$DESKTOP_DIR"
python3 - "$DESKTOP_SRC" "$DESKTOP_FILE" "$IMAGE" <<'PY'
import configparser, sys
src, dst, image = sys.argv[1:4]
entry = configparser.ConfigParser(interpolation=None)
entry.read(src)
assert entry['Desktop Entry']['Exec'] == entry['Desktop Entry']['TryExec'] == 'AppRun'
assert {'ShowWindow', 'Quit'} <= set(entry['Desktop Entry']['Actions'].split(';'))
assert entry['Desktop Action ShowWindow']['Exec'] == 'AppRun'
assert entry['Desktop Action Quit']['Exec'] == 'AppRun --quit'
out = []
for line in open(src):
    if line.startswith('Exec='):
        rest = line[len('Exec='):]
        assert rest.startswith('AppRun'), line
        line = f'Exec="{image}"' + rest[len('AppRun'):]
    elif line.startswith('TryExec='):
        line = f'TryExec={image}\n'
    out.append(line)
open(dst, 'w').write(''.join(out))
PY
grep -Fxq "StartupWMClass=$DESKTOP_ID" "$DESKTOP_FILE" || fail "the entry lost StartupWMClass=$DESKTOP_ID"
if command -v desktop-file-validate >/dev/null 2>&1; then
    desktop-file-validate "$DESKTOP_FILE" || fail "desktop-file-validate rejected the installed entry"
fi
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$DESKTOP_DIR"
fi

wait_for_window() {
    local seconds=$1 i id name
    for ((i=0; i<seconds*10; ++i)); do
        id=$(timeout 5 xdotool search --onlyvisible --class "$DESKTOP_ID" 2>/dev/null | head -n1 || true)
        if [ -n "$id" ]; then
            name=$(timeout 5 xdotool getwindowname "$id" 2>/dev/null || true)
            if [ "$name" = "SauceFX" ]; then
                printf '%s\n' "$id"
                return 0
            fi
        fi
        sleep 0.1
    done
    return 1
}

WIN_ID=
LAUNCH_METHOD=
# Preferred: launch through the installed desktop entry via GIO's desktop
# database lookup. gio launch returns after spawning the app.
if command -v gio >/dev/null 2>&1; then
    launch_appimage gio launch "$DESKTOP_FILE" >"$WORK/launch-gio.log" 2>&1
    if WIN_ID=$(wait_for_window 25); then
        LAUNCH_METHOD=gio
    else
        kill_appimage
        sleep 1
    fi
fi
# Fallback 1: gtk-launch resolves the desktop ID from XDG_DATA_HOME.
if [ -z "$LAUNCH_METHOD" ] && command -v gtk-launch >/dev/null 2>&1; then
    launch_appimage gtk-launch "$DESKTOP_ID" >"$WORK/launch-gtk.log" 2>&1
    if WIN_ID=$(wait_for_window 25); then
        LAUNCH_METHOD=gtk-launch
    else
        kill_appimage
        sleep 1
    fi
fi
# Fallback 2: parse Exec from the installed entry and run it directly. This
# still proves the entry's command launches the AppImage, but skips the
# desktop database lookup; used when gio/gtk-launch are unavailable or cannot
# spawn under bare Xvfb/dbus.
if [ -z "$LAUNCH_METHOD" ]; then
    mapfile -t EXEC_ARGV < <(python3 - "$DESKTOP_FILE" <<'PY'
import shlex, sys
for line in open(sys.argv[1]):
    if line.startswith('Exec='):
        print('\n'.join(shlex.split(line[5:].strip())))
        break
PY
)
    test "${#EXEC_ARGV[@]}" -gt 0
    launch_appimage "${EXEC_ARGV[@]}" >"$WORK/launch-exec.log" 2>&1
    if WIN_ID=$(wait_for_window 30); then
        LAUNCH_METHOD=exec-parse
    fi
fi
test -n "$LAUNCH_METHOD" || {
    echo "FAIL: desktop entry launch produced no SauceFX window" >&2
    exit 1
}

# The window must carry the declared WM class. xdotool's
# getwindowclassname returns the *instance* part of WM_CLASS, so read the
# full property and require the class part to be the desktop id.
WM_CLASS_LINE=$(timeout 5 xprop -id "$WIN_ID" WM_CLASS 2>/dev/null || true)
case "$WM_CLASS_LINE" in
    *"\"$DESKTOP_ID\""*) ;;
    *) fail "WM_CLASS is '$WM_CLASS_LINE', expected class \"$DESKTOP_ID\"" ;;
esac
[ "$(timeout 5 xdotool getwindowname "$WIN_ID" 2>/dev/null || true)" = "SauceFX" ] || \
    fail "window title is '$(timeout 5 xdotool getwindowname "$WIN_ID" 2>/dev/null || true)', expected SauceFX"

# Identify the process behind the window and prove it is the AppImage.
WIN_PID=$(timeout 5 xdotool getwindowpid "$WIN_ID" 2>/dev/null || true)
if [ -z "$WIN_PID" ] || [ "$WIN_PID" = 0 ]; then
    for pid in $(ps -o pid= --sid "$LAUNCH_PID"); do
        if is_test_appimage "/proc/$pid"; then
            WIN_PID=$pid
            break
        fi
    done
fi
[ -n "${WIN_PID:-}" ] && [ "$WIN_PID" != 0 ] || fail "no process found for the SauceFX window"
kill -0 "$WIN_PID" 2>/dev/null || fail "window process $WIN_PID is gone"
EXE=$(readlink "/proc/$WIN_PID/exe")
[ "$(basename -- "$EXE")" = "SauceFX" ] || fail "window process binary is $EXE, expected SauceFX"
case "$EXE" in
    */appimage_extracted_*/*|*/.mount_*/*) ;;
    *)
        echo "FAIL: window process is not running from the AppImage: $EXE" >&2
        exit 1
        ;;
esac
is_test_appimage "/proc/$WIN_PID" || {
    echo "FAIL: window process is outside the test AppImage or runtime" >&2
    exit 1
}
# The next login won't inherit APPIMAGE_EXTRACT_AND_RUN. Verify that the
# generated command can still start the portable image on a FUSE-less host.
LOGIN_ENTRY="$XDG_CONFIG_HOME/autostart/saucefx.desktop"
grep -Fxq "Exec=\"$IMAGE\" --appimage-extract-and-run --autostart" "$LOGIN_ENTRY" || \
    fail 'login entry did not preserve the AppImage path and extraction mode'
if command -v desktop-file-validate >/dev/null 2>&1; then
    desktop-file-validate "$LOGIN_ENTRY" || fail 'desktop-file-validate rejected the login entry'
fi

# Use both actions from the installed entry and ensure they address the
# original window process across separate runtime extractions.
desktop_action() {
    python3 - "$DESKTOP_FILE" "$1" <<'PY'
import configparser, shlex, subprocess, sys
entry = configparser.ConfigParser(interpolation=None)
entry.read(sys.argv[1])
command = shlex.split(entry['Desktop Action ' + sys.argv[2]]['Exec'])
subprocess.run(command, check=True, timeout=20)
PY
}
xdotool windowminimize "$WIN_ID"
for ((i=0; i<100; ++i)); do
    if ! xdotool search --onlyvisible --class "$DESKTOP_ID" >/dev/null; then break; fi
    sleep 0.1
done
if xdotool search --onlyvisible --class "$DESKTOP_ID" >/dev/null; then fail 'could not minimize the window'; fi
desktop_action ShowWindow
[ "$(wait_for_window 10)" = "$WIN_ID" ] || fail 'Show Window did not restore the original window'
desktop_action Quit
for ((i=0; i<100; ++i)); do
    if ! is_test_appimage "/proc/$WIN_PID"; then break; fi
    sleep 0.1
done
if is_test_appimage "/proc/$WIN_PID"; then fail 'Quit left the original instance running'; fi
echo "PASS: desktop entry launched the AppImage via $LAUNCH_METHOD and restored and quit $EXE (pid $WIN_PID)"
