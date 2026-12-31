#!/usr/bin/env bash
# Exercise the bump script offline, without building a package or touching the recipe.
set -euo pipefail
command -v vercmp >/dev/null || { echo 'requires Arch vercmp (pacman)' >&2; exit 1; }
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/aur"
cp "$here/../pkgver.sh" "$tmp/"
cp "$here"/{PKGBUILD,.SRCINFO,bump-aur.sh} "$tmp/aur/"
cd "$tmp/aur"

# Supply a local fixture for the checksum step. Require the original tag URL.
curl() {
    [[ $2 == -o && $4 == "$expected_url" ]] || { echo "wrong download: $*" >&2; return 1; }
    cp "$fixture" "$3"
}
export -f curl
export fixture="$tmp/aur/bump-aur.sh"
for pair in 0.3.12-rc1:0.3.12rc1 0.3.12-rc.2:0.3.12rc.2 0.3.12-1:0.3.12pre1 0.3.12:0.3.12; do
    version=${pair%:*}
    export expected_url="https://github.com/sauucee/saucefx/archive/refs/tags/v$version.tar.gz"
    bash ./bump-aur.sh "$version"
    source ./PKGBUILD
    if [[ $version == *-* ]]; then
        [[ $(vercmp "$pkgver-$pkgrel" "${version%%-*}-1") == -1 ]] || {
            echo "stable release would not upgrade $pkgver" >&2; exit 1;
        }
    fi
    [[ $pkgver == "${pair#*:}" && ${source[0]} == "$expected_url" ]] || {
        echo "wrong pkgver/source: $pkgver ${source[0]}" >&2; exit 1;
    }
    grep -Fx $'\tpkgver = '"$pkgver" .SRCINFO
    grep -Fx $'\tsource = '"$expected_url" .SRCINFO
    mkdir "saucefx-$version"
    # Stop the recipe at its first build or installation command.
    for phase in build package; do
        (
            verify_dir() {
                [[ $PWD == "$tmp/aur/saucefx-$version" ]] || { echo "wrong $phase directory: $PWD" >&2; exit 1; }
                exit 0
            }
            make() { verify_dir; }
            install() { verify_dir; }
            pkgdir="$tmp/pkg"
            "$phase"
            echo "$phase never reached the expected command" >&2; exit 1
        )
    done
done
