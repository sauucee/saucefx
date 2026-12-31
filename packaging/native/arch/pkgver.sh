#!/usr/bin/env bash
# Only normalize Arch metadata. Keep the original release tag in source paths.
set -euo pipefail
version=${1:?expected a release version}
if [[ ! $version =~ ^[0-9]+(\.[0-9]+)*(-[A-Za-z0-9]+(\.[A-Za-z0-9]+)*)?$ ]]; then
    echo "error: invalid release version '$version' (expected e.g. 0.3.12 or 0.3.12-rc1)" >&2
    exit 1
fi
# vercmp ranks 0.3.12.rc1 above 0.3.12, but 0.3.12rc1 below it.
# A numeric suffix needs a letter too, or it would extend the patch number.
case $version in
    *-[0-9]*) printf '%s\n' "${version/-/pre}" ;;
    *) printf '%s\n' "${version/-/}" ;;
esac
