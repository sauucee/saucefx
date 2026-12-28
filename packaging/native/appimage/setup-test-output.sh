#!/usr/bin/env bash
# The caller passes its private Pulse socket explicitly. Never fall back to
# the desktop's default server when the test stack hasn't started yet.
set -euo pipefail
server=${1:?pass the private test server}
for ((i=0; i<100; ++i)); do
    if pactl --server="$server" info >/dev/null 2>&1; then break; fi
    sleep 0.05
done
pactl --server="$server" info >/dev/null || { echo 'FAIL: pipewire-pulse never answered pactl' >&2; exit 1; }

# A listening socket can precede WirePlumber granting manager access.
module=
for ((i=0; i<100; ++i)); do
    if module=$(env PULSE_PROP=media.category=Manager pactl --server="$server" load-module \
        module-null-sink sink_name=AppImageTestOutput); then break; fi
    sleep 0.1
done
test -n "$module" || { echo 'FAIL: could not create AppImageTestOutput' >&2; exit 1; }

# WirePlumber can report @DEFAULT_SINK@ briefly after a successful request.
# Confirm the observed default before letting SauceFX enumerate outputs.
sink=
for ((i=0; i<100; ++i)); do
    if env PULSE_PROP=media.category=Manager pactl --server="$server" set-default-sink AppImageTestOutput; then
        sink=$(pactl --server="$server" get-default-sink || true)
        if [ "$sink" = AppImageTestOutput ]; then exit 0; fi
    fi
    sleep 0.1
done
echo "FAIL: expected AppImageTestOutput as the default, got '$sink'" >&2
exit 1
