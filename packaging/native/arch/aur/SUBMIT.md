# Submitting saucefx to the AUR

The package name `saucefx` is unclaimed on the AUR (checked via the RPC API
on 2026-11-19). Submission must be done by the maintainer personally, from
their own AUR account — the files here are ready to copy.

## One-time setup

1. Create an account at https://aur.archlinux.org (if you do not have one).
2. Add your SSH public key under "My Account" → SSH Pubkey.

## First submission

```sh
git clone ssh://aur@aur.archlinux.org/saucefx.git
cd saucefx
cp /path/to/saucefx/packaging/native/arch/aur/PKGBUILD .
cp /path/to/saucefx/packaging/native/arch/aur/.SRCINFO .
# Optional but recommended on an Arch machine: test the build
makepkg -si
git add PKGBUILD .SRCINFO
git commit -m "saucefx <version>"
git push
```

GitHub CI checks AUR version ordering and source paths offline. It builds
a separate package from the checkout. Use `makepkg -si` on Arch to test
the actual tagged source and checksum before submission.

## Updating for a new release

After the `v<version>` tag exists, run the bump script (it downloads the
tag tarball and rewrites `pkgver`, `pkgrel` and the checksum in both
files):

```sh
packaging/native/arch/aur/bump-aur.sh  # version defaults to Cargo.toml
```

Then copy `PKGBUILD` and `.SRCINFO` to the AUR repo, commit and push.
To refresh by hand instead: set `_upstream_ver` to the exact version without `v`,
use `bash packaging/native/arch/pkgver.sh <version>` to get `pkgver`
(`0.3.12-rc1` becomes `0.3.12rc1` so stable sorts later), and reset `pkgrel=1` in
`PKGBUILD`, refresh the checksum (`makepkg -g`, or download the new tag
tarball and `sha256sum` it), and regenerate `.SRCINFO` with
`makepkg --printsrcinfo > .SRCINFO`.

## Notes

- This is a source package: it compiles the DSP engine and the Rust/Slint
  host from the tagged release tarball. A `saucefx-bin` variant repackaging
  the release `.pkg.tar.zst` is possible later if there is demand.
- The AUR has no Flathub-style restriction on AI-assisted packaging, but
  review the files yourself before submitting — they are published under
  your account and you are the maintainer of record.