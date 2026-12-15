#!/usr/bin/env bash
# Per-PR AT-SPI accessibility smoke test, run against the extracted AppImage.
#
# What it proves: the live Slint accessible tree (Slint -> AccessKit ->
# AT-SPI) exposes the names and roles the UI declares:
#   - Settings button (push button, "Settings")
#   - EQ reset button (push button, "Reset equalizer")
#   - power switch (toggle button, "Audio effects")
#   - the 31 EQ band sliders ("20 Hz band" .. "20 kHz band")
#   - after opening Settings: the "Accent color" radio group with the
#     Red/Blue/Green/Teal/Amber/Violet radio buttons, the "Start at login"
#     switch, and the "Custom accent color" text field (revealed by the
#     "Custom color" radio button).
# test-atspi.py prints PASS/FAIL per check and exits non-zero on any failure.
#
# How it runs: dbus-run-session -> xvfb-run -> a private pipewire /
# pipewire-pulse / wireplumber stack + openbox, a private AT-SPI accessibility
# bus, the AppImage extracted to a temp dir with a temp HOME/XDG tree, then
# test-atspi.py walks the tree.
#
# AT-SPI under Xvfb needs a session bus and an accessibility bus:
#   DBUS_SESSION_BUS_ADDRESS  set by dbus-run-session; org.a11y.Bus is D-Bus
#                             activated from /usr/share/dbus-1/services.
#   AT_SPI_BUS_ADDRESS        resolved here from org.a11y.Bus.GetAddress and
#                             exported to the app and test-atspi.py (both
#                             accesskit_unix and libatspi honor it).
#   NO_AT_BRIDGE=0            keep the AT-SPI bridge enabled.
#   org.a11y.Status.IsEnabled must be true: accesskit_unix only registers its
#   tree while IsEnabled is true, and it reacts to the property *change*
#   signal (a fresh session bus defaults it to false). The script therefore
#   toggles IsEnabled false -> true after the window is mapped, so the app's
#   D-Bus listener is guaranteed to observe the transition.
#
# Packages (Ubuntu 22.04/24.04): at-spi2-core, dbus-x11, python3-gi,
# gir1.2-atspi-2.0, plus the existing pipewire/pipewire-pulse/wireplumber,
# pulseaudio-utils, xvfb, xauth, openbox, xdotool, python3.
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
IMAGE=$(realpath "${1:?pass the AppImage path}")
if [ "${2:-}" != --isolated ]; then
    exec dbus-run-session -- xvfb-run -a -s "-screen 0 1280x800x24 -nolisten tcp" \
        bash "$0" "$IMAGE" --isolated
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-a11y.XXXXXX")
RUN_DIR=$(mktemp -d "${TMPDIR:-/tmp}/sfx-a11y-run.XXXXXX")
PIDS=()
cleanup() {
    local result=$?
    if [ "$result" -ne 0 ]; then
        echo "--- app log ---" >&2
        cat "$WORK"/app.log >&2 2>/dev/null || true
        echo "--- at-spi bus log ---" >&2
        cat "$WORK"/at-spi-bus.log >&2 2>/dev/null || true
    fi
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null || true; done
    for pid in "${PIDS[@]}"; do wait "$pid" 2>/dev/null || true; done
    # at-spi-bus-launcher spawns its own dbus-daemon and at-spi2-registryd;
    # kill anything still carrying this run's private XDG_RUNTIME_DIR.
    local proc_dir pid
    for proc_dir in /proc/[0-9]*; do
        pid=${proc_dir#/proc/}
        if [ "$pid" = "$$" ]; then continue; fi
        if tr '\0' '\n' < "$proc_dir/environ" 2>/dev/null |
            grep -Fqx "XDG_RUNTIME_DIR=$RUN_DIR"; then
            kill "$pid" 2>/dev/null || true
        fi
    done
    rm -rf -- "$WORK" "$RUN_DIR"
}
trap cleanup EXIT

export XDG_RUNTIME_DIR="$RUN_DIR" XDG_CONFIG_HOME="$WORK/config"
export XDG_STATE_HOME="$WORK/state" XDG_DATA_HOME="$WORK/data" XDG_CACHE_HOME="$WORK/cache"
export HOME="$WORK/home" GIO_USE_VFS=local
export PIPEWIRE_RUNTIME_DIR="$XDG_RUNTIME_DIR"
export PULSE_SERVER="unix:$XDG_RUNTIME_DIR/pulse/native"
export NO_AT_BRIDGE=0
unset APPDIR APPIMAGE APPIMAGE_EXTRACT_AND_RUN FXSOUND_REG_FILE PIPEWIRE_REMOTE PULSE_RUNTIME_PATH
unset AT_SPI_BUS_ADDRESS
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

openbox >"$WORK/wm.log" 2>&1 &
PIDS+=("$!")

pipewire >"$WORK/pipewire.log" 2>&1 &
PIDS+=("$!")
for ((i = 0; i < 100; ++i)); do [ ! -S "$XDG_RUNTIME_DIR/pipewire-0" ] || break; sleep 0.05; done
test -S "$XDG_RUNTIME_DIR/pipewire-0"
pipewire-pulse >"$WORK/pulse.log" 2>&1 &
PIDS+=("$!")
wireplumber >"$WORK/wireplumber.log" 2>&1 &
PIDS+=("$!")
for ((i = 0; i < 100; ++i)); do if pactl info >/dev/null 2>&1; then break; fi; sleep 0.05; done
MODULE=
for ((i = 0; i < 100; ++i)); do
    if MODULE=$(env PULSE_PROP=media.category=Manager pactl load-module \
        module-null-sink sink_name=AppImageTestOutput 2>"$WORK/setup.log"); then break; fi
    sleep 0.1
done
test -n "$MODULE"
for ((i = 0; i < 100; ++i)); do
    if env PULSE_PROP=media.category=Manager pactl set-default-sink AppImageTestOutput \
        2>"$WORK/setup.log"; then break; fi
    sleep 0.1
done
test "$(pactl get-default-sink)" = AppImageTestOutput

# Start the AT-SPI accessibility bus ourselves so it inherits this run's
# private XDG_RUNTIME_DIR (a D-Bus-activated launcher would inherit the outer
# one and could collide with a desktop session's bus).
AT_SPI_LAUNCHER=
for candidate in /usr/libexec/at-spi-bus-launcher /usr/lib/at-spi2-core/at-spi-bus-launcher; do
    if [ -x "$candidate" ]; then AT_SPI_LAUNCHER=$candidate; break; fi
done
if [ -z "$AT_SPI_LAUNCHER" ] && command -v at-spi-bus-launcher >/dev/null 2>&1; then
    AT_SPI_LAUNCHER=$(command -v at-spi-bus-launcher)
fi
if [ -n "$AT_SPI_LAUNCHER" ]; then
    "$AT_SPI_LAUNCHER" --launch-immediately >"$WORK/at-spi-bus.log" 2>&1 &
    PIDS+=("$!")
else
    echo "note: at-spi-bus-launcher not found; relying on D-Bus activation" >&2
fi

a11y_get_address() {
    if command -v gdbus >/dev/null 2>&1; then
        gdbus call --session --dest org.a11y.Bus --object-path /org/a11y/bus \
            --method org.a11y.Bus.GetAddress 2>/dev/null |
            sed -n "s/^('\(.*\)',)$/\1/p"
    else
        dbus-send --session --print-reply=literal --dest=org.a11y.Bus \
            /org/a11y/bus org.a11y.Bus.GetAddress 2>/dev/null | tr -d '[:space:]'
    fi
}
a11y_set_enabled() {
    if command -v gdbus >/dev/null 2>&1; then
        gdbus call --session --dest org.a11y.Bus --object-path /org/a11y/bus \
            --method org.freedesktop.DBus.Properties.Set org.a11y.Status IsEnabled \
            "<$1>" >/dev/null 2>&1
    else
        dbus-send --session --print-reply --dest=org.a11y.Bus /org/a11y/bus \
            org.freedesktop.DBus.Properties.Set string:org.a11y.Status \
            string:IsEnabled "variant:boolean:$1" >/dev/null 2>&1
    fi
}
a11y_get_enabled() {
    if command -v gdbus >/dev/null 2>&1; then
        gdbus call --session --dest org.a11y.Bus --object-path /org/a11y/bus \
            --method org.freedesktop.DBus.Properties.Get org.a11y.Status IsEnabled 2>/dev/null
    else
        dbus-send --session --print-reply --dest=org.a11y.Bus /org/a11y/bus \
            org.freedesktop.DBus.Properties.Get string:org.a11y.Status string:IsEnabled 2>/dev/null
    fi
}

A11Y_BUS=
for ((i = 0; i < 100; ++i)); do
    A11Y_BUS=$(a11y_get_address || true)
    if [ -n "$A11Y_BUS" ]; then break; fi
    sleep 0.1
done
if [ -z "$A11Y_BUS" ]; then
    echo "FAIL: could not resolve the AT-SPI bus address via org.a11y.Bus.GetAddress" >&2
    exit 1
fi
export AT_SPI_BUS_ADDRESS="$A11Y_BUS"

mkdir -p "$WORK/Portable App"
(cd "$WORK/Portable App" && "$IMAGE" --appimage-extract >/dev/null)
APPDIR_TEST="$WORK/Portable App/squashfs-root"
APP_STATE_DIR="$XDG_STATE_HOME/saucefx"
mkdir -p "$APP_STATE_DIR"
printf 'theme=dark\nautostart=on\noutput=saucefx\n' > "$APP_STATE_DIR/settings.txt"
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
    lines += [f'eq{i}freq={frequency}', f'eq{i}gain=0']
Path(sys.argv[1]).write_text('\n'.join(lines) + '\n')
PY

"$APPDIR_TEST/AppRun" >"$WORK/app.log" 2>&1 &
APP_PID=$!
PIDS+=("$APP_PID")

WINDOW_ID=
for ((i = 0; i < 300; ++i)); do
    if ! kill -0 "$APP_PID" 2>/dev/null; then
        echo "FAIL: SauceFX exited before mapping its window" >&2
        exit 1
    fi
    for id in $(xdotool search --onlyvisible --class 'io.github.sauucee.SauceFX' 2>/dev/null || true); do
        if [ "$(xdotool getwindowname "$id" 2>/dev/null || true)" = "SauceFX" ]; then
            WINDOW_ID=$id
            break
        fi
    done
    if [ -n "$WINDOW_ID" ]; then break; fi
    sleep 0.1
done
if [ -z "$WINDOW_ID" ]; then
    echo "FAIL: SauceFX window did not appear within 30s" >&2
    exit 1
fi
for ((i = 0; i < 300; ++i)); do
    if pactl list short sinks 2>/dev/null | grep -q SauceFX; then break; fi
    sleep 0.1
done
if ! pactl list short sinks 2>/dev/null | grep -q SauceFX; then
    echo "FAIL: SauceFX audio sink did not appear within 30s" >&2
    exit 1
fi

# accesskit_unix reacts to the org.a11y.Status.IsEnabled change signal, so
# flip it false -> true now that the app's D-Bus listener is running.
a11y_set_enabled false
sleep 0.2
a11y_set_enabled true
ENABLED=$(a11y_get_enabled || true)
case "$ENABLED" in
    *true*) ;;
    *)
        echo "FAIL: org.a11y.Status.IsEnabled did not become true: $ENABLED" >&2
        exit 1
        ;;
esac

python3 "$SCRIPT_DIR/test-atspi.py"
