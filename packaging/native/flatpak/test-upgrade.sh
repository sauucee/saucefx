#!/usr/bin/env bash
# Exercise Flatpak's built-in update path in a disposable installation.
# The application and its audio engine are never launched.
set -euo pipefail
if [ "$#" -ne 2 ]; then
    echo "Usage: bash test-upgrade.sh OLD.flatpak NEW.flatpak" >&2
    exit 1
fi
OLD_BUNDLE=$(realpath -- "$1")
NEW_BUNDLE=$(realpath -- "$2")
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
python3 -I "$SCRIPT_DIR/upgrade_base.py" check "$OLD_BUNDLE" "$NEW_BUNDLE"
REAL_FLATPAK=$(command -v flatpak)
export REAL_FLATPAK
WORK=$(mktemp -d "${TMPDIR:-/tmp}/saucefx-upgrade.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
export HOME="$WORK/home"
export XDG_DATA_HOME="$WORK/data"
export XDG_CONFIG_HOME="$WORK/config"
export XDG_CACHE_HOME="$WORK/cache"
export XDG_STATE_HOME="$WORK/state"
export FLATPAK_USER_DIR="$WORK/user-install"
export FLATPAK_SYSTEM_DIR="$WORK/system-install"
export SAUCEFX_TEST_CALLS="$WORK/flatpak-commands"
mkdir -p "$WORK/bin" "$XDG_CONFIG_HOME" "$HOME"

# Skip runtime downloads and interactive prompts only in this test. All
# bundle import/deploy and installed-scope queries still use real Flatpak.
cat > "$WORK/bin/flatpak" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
printf '%s\n' "${1:-}" >> "$SAUCEFX_TEST_CALLS"
if [ "${1:-}" = install ]; then
    shift
    exec "$REAL_FLATPAK" install --no-deps --no-related --assumeyes --noninteractive "$@"
fi
exec "$REAL_FLATPAK" "$@"
EOF
chmod +x "$WORK/bin/flatpak"
export PATH="$WORK/bin:$PATH"
APP_ID=io.github.sauucee.SauceFX
flatpak install --user --bundle "$OLD_BUNDLE"
OLD_COMMIT=$(flatpak info --user --show-commit "$APP_ID")
OLD_REF=$(flatpak info --user --show-ref "$APP_ID")
# Seed the same XDG settings/session and custom-preset paths used by both
# application versions, inside this disposable test environment.
APP_HOME="$HOME/.var/app/$APP_ID"
STATE_DIR="$APP_HOME/.local/state/saucefx"
PRESET_DIR="$APP_HOME/data/saucefx/presets"
mkdir -p "$STATE_DIR" "$PRESET_DIR"
printf 'theme=light\nautostart=off\noutput=system\n' > "$STATE_DIR/settings.txt"
printf 'version=1\nfactory-preset=Default.fac\npower=1\n' > "$STATE_DIR/preset-session.txt"
printf 'CLASS1 : Effect Type\n9: Version\nMy preset\n' > "$PRESET_DIR/My preset.fac"
sha256sum "$STATE_DIR/settings.txt" "$STATE_DIR/preset-session.txt" \
    "$PRESET_DIR/My preset.fac" > "$WORK/user-data.sha256"

flatpak install --user --bundle --or-update "$NEW_BUNDLE"
NEW_COMMIT=$(flatpak info --user --show-commit "$APP_ID")
NEW_REF=$(flatpak info --user --show-ref "$APP_ID")
test "$OLD_COMMIT" != "$NEW_COMMIT"
test "$OLD_REF" = "$NEW_REF"
sha256sum --check "$WORK/user-data.sha256"
LOCATION=$(flatpak info --user --show-location "$APP_ID")
test -r "$LOCATION/files/share/saucefx/presets/Factsoft/Default.fac"
# Flatpak reports an identical bundle as already installed. Regardless of
# that command's status, the deployed commit and saved data must stay intact.
flatpak install --user --bundle --or-update "$NEW_BUNDLE" >"$WORK/repeat.log" 2>&1 || true
test "$(flatpak info --user --show-commit "$APP_ID")" = "$NEW_COMMIT"
sha256sum --check "$WORK/user-data.sha256"
if grep -qx uninstall "$SAUCEFX_TEST_CALLS"; then
    echo "FAIL: an upgrade must not uninstall the existing application" >&2
    exit 1
fi
echo "PASS: bundle upgrades in place and preserves user data and factory Default"
