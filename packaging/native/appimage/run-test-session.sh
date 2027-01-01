#!/usr/bin/env bash
# Start only the display and bus needed by the requested AppImage test.
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
case "$1" in
    # Use the full-size mixer for the visualizer and coordinate checks.
    x11) display=(xvfb-run -a -s "-screen 0 1280x800x24 -nolisten tcp") ;;
    # The Wayland smoke test starts a headless Sway in its own runtime dir.
    wayland) display=() ;;
    *) echo "Unknown display mode: $1" >&2; exit 2 ;;
esac
shift
unset DISPLAY XAUTHORITY WAYLAND_DISPLAY WAYLAND_SOCKET SWAYSOCK
unset DBUS_SESSION_BUS_ADDRESS AT_SPI_BUS_ADDRESS FLATPAK_ID HOST_XDG_CONFIG_HOME
exec "${display[@]}" dbus-run-session --config-file="$SCRIPT_DIR/test-session.conf" -- "$@"
