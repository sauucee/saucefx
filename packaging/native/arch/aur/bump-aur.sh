#!/usr/bin/env bash
# Bump the AUR recipe (PKGBUILD + .SRCINFO) to a release tag.
#
# Usage: bump-aur.sh [version]
#   version defaults to the workspace version in Cargo.toml.
#
# Downloads the v<version> release tarball from GitHub, records its
# sha256, and rewrites pkgver/pkgrel/sha256sums in PKGBUILD plus the
# matching fields in .SRCINFO — the same sed-from-Cargo.toml approach
# build-rpm.sh uses for the RPM spec. Run after the tag exists, then
# commit both files and push them to the AUR repo (see SUBMIT.md).
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd -- "$SCRIPT_DIR/../../../.." && pwd)
VERSION=${1:-$(sed -n 's/^version = "\([^"]*\)".*/\1/p' "$ROOT/Cargo.toml" | head -n 1)}
if [ -z "$VERSION" ]; then
    echo "error: no version given and none read from Cargo.toml" >&2
    exit 1
fi
# Accept a dotted version with an optional suffix, e.g. 0.3.12 or 0.3.12-rc1.
# The suffix stays part of the tag/source URL, but AUR pkgver must not
# contain '-' (makepkg would parse it as pkgver-pkgrel), so the pkgver
# fields below use the dash-converted form (0.3.12-rc1 -> 0.3.12.rc1).
case "$VERSION" in
    *[!0-9A-Za-z.+-]*|'')
        echo "error: version '$VERSION' is not a valid release version (e.g. 0.3.12 or 0.3.12-rc1)" >&2
        exit 1 ;;
    -*)
        echo "error: version '$VERSION' has an invalid suffix" >&2
        exit 1 ;;
esac
[[ "$VERSION" =~ ^[0-9]+(\.[0-9]+)*(-[A-Za-z0-9.]+)?$ ]] || {
    echo "error: version '$VERSION' is not a valid release version (e.g. 0.3.12 or 0.3.12-rc1)" >&2
    exit 1
}
PKGVER=${VERSION//-/.}

TARBALL=$(mktemp)
trap 'rm -f "$TARBALL"' EXIT
echo "==> Downloading v$VERSION release tarball"
curl -fsSL -o "$TARBALL" \
    "https://github.com/sauucee/saucefx/archive/refs/tags/v$VERSION.tar.gz"
SHA256=$(sha256sum "$TARBALL" | awk '{print $1}')
[ -n "$SHA256" ] || { echo "error: could not checksum the tarball" >&2; exit 1; }

sed -i -e "s/^pkgver=.*/pkgver=$PKGVER/" \
       -e "s/^pkgrel=.*/pkgrel=1/" \
       -e "s/^sha256sums=.*/sha256sums=('$SHA256')/" \
       -e "s|^source=.*|source=(\"https://github.com/sauucee/saucefx/archive/refs/tags/v$VERSION.tar.gz\")|" \
       -e "s/^# Source build of the native Rust\/Slint UI, pinned to the v[^ ]* release/# Source build of the native Rust\/Slint UI, pinned to the v$VERSION release/" \
    "$SCRIPT_DIR/PKGBUILD"
sed -i -e "s/^\tpkgver = .*/\tpkgver = $PKGVER/" \
       -e "s/^\tpkgrel = .*/\tpkgrel = 1/" \
       -e "s|^\tsource = .*|\tsource = https://github.com/sauucee/saucefx/archive/refs/tags/v$VERSION.tar.gz|" \
       -e "s/^\tsha256sums = .*/\tsha256sums = $SHA256/" \
    "$SCRIPT_DIR/.SRCINFO"
grep -E '^(pkgver|pkgrel|sha256sums)=' "$SCRIPT_DIR/PKGBUILD"
grep -P '^\t(pkgver|pkgrel|source|sha256sums) =' "$SCRIPT_DIR/.SRCINFO"
echo "AUR recipe bumped to $VERSION (sha256 $SHA256)"
