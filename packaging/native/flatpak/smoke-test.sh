#!/usr/bin/env bash
# Launch-check the installed native Flatpak: private PipeWire session (ALSA
# monitor disabled) + Xvfb, then assert the app starts and creates its
# virtual sink inside the sandbox. Exact-PID cleanup only.
set -euo pipefail
if [ "${1:-}" != --isolated ]; then
    WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-flatpak-test.XXXXXX")
    # Flatpak adds long socket names under .flatpak-helper. A nested TMPDIR
    # can put them beyond the Unix socket path limit before the app starts.
    RUN_DIR=$(mktemp -d /tmp/sfx-fp.XXXXXX) || { rmdir "$WORK"; exit 1; }
    # Both paths are disposable session dirs we just created. Flatpak leaves
    # mount points inside the runtime dir, so a --one-file-system delete
    # refuses to finish and turns a passing launch-check into a failure.
    trap 'rm -rf -- "$WORK" "$RUN_DIR" 2>/dev/null || true' EXIT
    # Keep the existing installation visible while giving the desktop, the
    # sandbox's ~/.var/app and all the audio servers a disposable login session.
    export FLATPAK_USER_DIR="${FLATPAK_USER_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/flatpak}"
    export HOME="$WORK/home" XDG_RUNTIME_DIR="$RUN_DIR"
    # Exercise a host configuration path distinct from both ~/.config and the
    # sandbox's private config directory. Flatpak grants xdg-config/autostart.
    export XDG_CONFIG_HOME="$WORK/host-config" XDG_DATA_HOME="$HOME/.local/share"
    export XDG_CACHE_HOME="$HOME/.cache" XDG_STATE_HOME="$HOME/.local/state"
    # Flatpak mounts xdg-run/pipewire-0 at the host socket's absolute path.
    # In a disposable runtime that differs from /run/user/$UID in the sandbox.
    export PIPEWIRE_RUNTIME_DIR="$XDG_RUNTIME_DIR"
    export PULSE_SERVER="unix:$XDG_RUNTIME_DIR/pulse/native"
    export GIO_USE_VFS=local
    unset PIPEWIRE_REMOTE PIPEWIRE_CONFIG_DIR WIREPLUMBER_CONFIG_DIR PULSE_RUNTIME_PATH FXSOUND_REG_FILE
    mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d" \
        "$XDG_DATA_HOME" "$XDG_STATE_HOME" "$XDG_CACHE_HOME"
    chmod 700 "$XDG_RUNTIME_DIR"
    unset WAYLAND_DISPLAY WAYLAND_SOCKET
    # Activated desktop services must inherit the same home and X display.
    xvfb-run -a dbus-run-session -- bash "$0" --isolated "$WORK"
    exit
fi

WORK=$2
PIDS=()
cleanup() {
    local result=$?
    if [ "$result" -ne 0 ]; then cat "$WORK"/*.log >&2 || true; fi
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
}
trap cleanup EXIT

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
for ((i=0; i<100; ++i)); do [ ! -S "${XDG_RUNTIME_DIR}/pipewire-0" ] || break; sleep 0.05; done
test -S "${XDG_RUNTIME_DIR}/pipewire-0"
pipewire-pulse >"$WORK/pulse.log" 2>&1 &
PIDS+=("$!")
wireplumber >"$WORK/wireplumber.log" 2>&1 &
PIDS+=("$!")
for ((i=0; i<100; ++i)); do if pactl info >/dev/null 2>&1; then break; fi; sleep 0.05; done
pactl info >/dev/null

app=io.github.sauucee.SauceFX
flatpak run --user --no-documents-portal "$app" --autostart >"$WORK/app.log" 2>&1 &
APP_PID=$!
PIDS+=("$APP_PID")
for ((i=0; i<300; ++i)); do
    if pactl list short sinks 2>/dev/null | grep -q SauceFX; then break; fi
    if ! kill -0 "$APP_PID" 2>/dev/null; then cat "$WORK/app.log" >&2; exit 1; fi
    sleep 0.1
done
if ! pactl list short sinks | grep -q SauceFX; then
    {
        echo "FAIL: the app announced no SauceFX sink within 30 s"
        echo '--- sinks ---'
        pactl list short sinks || true
        echo '--- app.log ---'
        cat "$WORK/app.log" || true
    } >&2
    exit 1
fi
kill -0 "$APP_PID"
# First launch must discover and apply the installed factory preset the app
# starts on (the Music preset, 2.fac), matching the reference. Check the saved
# app state rather than just the presence of a file in the package.
for ((i=0; i<100; ++i)); do
    if flatpak run --user --no-documents-portal --command=sh "$app" -c \
        'grep -qx "preset=/app/share/saucefx/presets/Factsoft/2.fac" "$XDG_STATE_HOME/saucefx/preset-session.txt"' \
        2>/dev/null; then break; fi
    sleep 0.1
done
if ! flatpak run --user --no-documents-portal --command=sh "$app" -c \
    'grep -qx "preset=/app/share/saucefx/presets/Factsoft/2.fac" "$XDG_STATE_HOME/saucefx/preset-session.txt" && grep -qx "factory-preset=2.fac" "$XDG_STATE_HOME/saucefx/preset-session.txt"' \
    2>/dev/null; then
    {
        echo 'FAIL: the first launch did not save the factory Music preset (2.fac)'
        echo '--- preset-session.txt ---'
        flatpak run --user --no-documents-portal --command=sh "$app" -c \
            'cat "$XDG_STATE_HOME/saucefx/preset-session.txt" || echo "(missing)"' || true
        echo '--- app.log ---'
        cat "$WORK/app.log" || true
    } >&2
    exit 1
fi
grep -Fxq "Exec=flatpak run $app --autostart" "$XDG_CONFIG_HOME/autostart/saucefx.desktop" || {
    echo "FAIL: autostart entry missing or wrong at $XDG_CONFIG_HOME/autostart/saucefx.desktop" >&2
    cat "$XDG_CONFIG_HOME/autostart/saucefx.desktop" >&2 || true
    exit 1
}
test ! -e "$HOME/.config/autostart/saucefx.desktop" || {
    echo "FAIL: autostart leaked into \$HOME/.config/autostart" >&2
    exit 1
}
test -f "$XDG_RUNTIME_DIR/app/$app/app.lock" || {
    echo "FAIL: single-instance lock missing at $XDG_RUNTIME_DIR/app/$app/app.lock" >&2
    echo "host XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR" >&2
    ls -la "$XDG_RUNTIME_DIR/app/$app/" >&2 || true
    echo '--- sandbox view ---' >&2
    flatpak run --user --no-documents-portal --command=sh "$app" -c \
        'echo "sandbox XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR"; ls -la "$XDG_RUNTIME_DIR/app" 2>&1' >&2 || true
    exit 1
}
# The login instance is processing audio, but should not yet have a mapped window.
if xdotool search --onlyvisible --name '^SauceFX' >/dev/null; then
    echo 'FAIL: the login window was already visible' >&2; exit 1
fi
# Run the action from the installed export, not from our source .desktop file.
# CI has no documents portal; otherwise use the exact Flatpak-exported command.
exported="$(flatpak info --user --show-location "$app")/export/share/applications/$app.desktop"
python3 - "$exported" "$app" <<'PY'
import configparser, pathlib, shlex, subprocess, sys
path, app = sys.argv[1:]
entry = configparser.ConfigParser(interpolation=None)
with open(path) as stream:
    entry.read_file(stream)
assert 'ShowWindow' in entry['Desktop Entry']['Actions'].split(';')
cmd = shlex.split(entry['Desktop Action ShowWindow']['Exec'])
assert pathlib.Path(cmd[0]).name == 'flatpak' and cmd[1] == 'run' and cmd[-1] == app, cmd
result = subprocess.run(cmd[:2] + ['--user', '--no-documents-portal'] + cmd[2:],
                        check=True, timeout=12, capture_output=True, text=True)
assert 'asked it to show its window' in result.stderr, result.stderr
PY
for ((i=0; i<100; ++i)); do
    if wid=$(xdotool search --onlyvisible --name '^SauceFX' 2>/dev/null); then break; fi
    sleep 0.1
done
[[ "$wid" =~ ^[0-9]+$ ]] || { echo "FAIL: Show Window did not map a SauceFX window within 10 s" >&2; cat "$WORK/app.log" >&2 || true; exit 1; }
test "$(xdotool getwindowname "$wid")" = 'SauceFX' || { echo "FAIL: window title was '$(xdotool getwindowname "$wid")'" >&2; exit 1; }
kill -0 "$APP_PID"
pactl list short sinks | grep -q SauceFX || { echo "FAIL: the SauceFX sink vanished after Show Window" >&2; pactl list short sinks >&2 || true; exit 1; }
# Use the separately exported Quit command even while the window is inaccessible.
python3 - "$exported" "$app" <<'PY'
import configparser, pathlib, shlex, subprocess, sys
entry = configparser.ConfigParser(interpolation=None)
entry.read(sys.argv[1]); app = sys.argv[2]
assert 'Quit' in entry['Desktop Entry']['Actions'].split(';')
cmd = shlex.split(entry['Desktop Action Quit']['Exec'])
assert pathlib.Path(cmd[0]).name == 'flatpak' and cmd[1] == 'run' and cmd[-2:] == [app, '--quit'], cmd
subprocess.run(cmd[:2] + ['--user', '--no-documents-portal'] + cmd[2:], check=True, timeout=12)
PY
for ((i=0; i<100; ++i)); do if ! kill -0 "$APP_PID" 2>/dev/null; then break; fi; sleep .1; done
! kill -0 "$APP_PID" 2>/dev/null || { echo 'Quit left the original instance running' >&2; exit 1; }
wait "$APP_PID"
flatpak run --user --no-documents-portal "$app" --quit
! pactl list short sinks | grep -qw SauceFX || { echo 'Quit started another engine' >&2; exit 1; }
echo "PASS: custom host autostart path, hidden login, normal Show Window and graceful desktop Quit"
