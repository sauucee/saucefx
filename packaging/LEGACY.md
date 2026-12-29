# Legacy packaging — do not use for new releases

The top-level `appimage/`, `flatpak/` and `rpm/` directories in this
folder build the old JUCE/C++ GUI (release line 0.2.x, version read
from `src/gui/CMakeLists.txt`). They are retained only so the 0.2.x
artifacts remain reproducible.

Authoritative packaging for the current native Rust/Slint app lives
in `packaging/native/`:

| Format | Script |
| --- | --- |
| AppImage | `packaging/native/appimage/build-appimage.sh` |
| Flatpak | `packaging/native/flatpak/build-flatpak.sh` |
| Arch | `packaging/native/arch/build-pkg.sh` |
| RPM | `packaging/native/rpm/build-rpm.sh` |
| DEB | `packaging/native/deb/build-deb.sh` |

CI builds only the `native/` tree; nothing in `.github/workflows/`
references the legacy directories.
