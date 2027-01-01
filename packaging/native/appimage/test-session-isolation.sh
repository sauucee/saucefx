#!/usr/bin/env bash
# Exercise the session launcher without a package or any audio services.
set -euo pipefail
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
WORK=$(mktemp -d "${TMPDIR:-/tmp}/sfx-session.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
export XDG_DATA_HOME="$WORK/data" XDG_RUNTIME_DIR="$WORK/run" HOME="$WORK/home"
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR"
mkdir -p "$XDG_DATA_HOME/dbus-1/services"
cat >"$XDG_DATA_HOME/dbus-1/services/org.example.SauceFXTest.service" <<'EOF'
[D-BUS Service]
Name=org.example.SauceFXTest
Exec=/bin/false
EOF

# A stock session bus must discover the caller's service. Query the daemon
# directly so a broken bus cannot look like a correctly isolated one.
query=(dbus-send --session --print-reply --dest=org.freedesktop.DBus
       /org/freedesktop/DBus org.freedesktop.DBus.ListActivatableNames)
names=$(dbus-run-session -- "${query[@]}")
grep -Fq org.example.SauceFXTest <<<"$names"

export DISPLAY=:9999 WAYLAND_DISPLAY=foreign WAYLAND_SOCKET=987 SWAYSOCK="$WORK/foreign"
export DBUS_SESSION_BUS_ADDRESS=unix:path="$WORK/foreign" AT_SPI_BUS_ADDRESS=unix:path="$WORK/foreign-atspi"
export FLATPAK_ID=io.github.sauucee.SauceFX HOST_XDG_CONFIG_HOME="$WORK/foreign"
for mode in wayland x11; do
    names=$("$SCRIPT_DIR/run-test-session.sh" "$mode" bash -euc '
        [[ ! -v WAYLAND_DISPLAY && ! -v WAYLAND_SOCKET && ! -v SWAYSOCK ]]
        [[ ! -v AT_SPI_BUS_ADDRESS && ! -v FLATPAK_ID && ! -v HOST_XDG_CONFIG_HOME ]]
        if [[ $1 == x11 ]]; then
            [[ -n $DISPLAY && $DISPLAY != :9999 ]]
            xprop -root >/dev/null
        else
            [[ ! -v DISPLAY ]]
        fi
        shift
        exec "$@"
    ' _ "$mode" "${query[@]}")
    if grep -Fq org.example.SauceFXTest <<<"$names"; then
        echo "FAIL: $mode test bus can activate a service from the caller" >&2
        exit 1
    fi
    echo "PASS: $mode test session isolated from caller display, bus and Flatpak settings"
done
