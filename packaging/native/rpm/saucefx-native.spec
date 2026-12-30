Name:           saucefx
# build-rpm.sh seds this version from Cargo.toml at build time
Version:        0.3.12
Release:        1%{?dist}
Summary:        Sound EQ and audio enhancement for Linux (native Rust/Slint UI)
License:        AGPL-3.0-or-later
URL:            https://github.com/sauucee/saucefx
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc-c++ make rust cargo clang llvm-devel ninja-build
BuildRequires:  pipewire-devel pulseaudio-libs-devel fontconfig-devel
BuildRequires:  freetype-devel libxkbcommon-devel mesa-libGL-devel
BuildRequires:  mesa-libEGL-devel desktop-file-utils libappstream-glib appstream
Requires:       pipewire pipewire-pulseaudio pulseaudio-libs pulseaudio-utils zenity
Requires:       fontconfig freetype libxkbcommon libxkbcommon-x11 mesa-libGL mesa-libEGL
Requires:       hicolor-icon-theme

%description
SauceFX is a system-wide sound EQ and audio enhancement tool for Linux.
This package ships the native Rust/Slint interface over the same DSP
engine and PipeWire bridge as the original application.

%prep
%setup -q

%build
make -C src rt %{?_smp_mflags}
CARGO_BUILD_JOBS=2 cargo build --release -p saucefx-host \
    --no-default-features --features renderer-skia

%install
install -Dm0755 target/release/saucefx %{buildroot}%{_bindir}/SauceFX
install -d %{buildroot}%{_datadir}/saucefx
cp -a presets %{buildroot}%{_datadir}/saucefx/presets
install -Dm0644 packaging/linux/io.github.sauucee.SauceFX.desktop \
    %{buildroot}%{_datadir}/applications/io.github.sauucee.SauceFX.desktop
install -Dm0644 packaging/linux/io.github.sauucee.SauceFX.metainfo.xml \
    %{buildroot}%{_datadir}/metainfo/io.github.sauucee.SauceFX.metainfo.xml
install -Dm0644 assets/Images/saucefx-logo-512.png \
    %{buildroot}%{_datadir}/icons/hicolor/512x512/apps/io.github.sauucee.SauceFX.png

%check
desktop-file-validate \
    %{buildroot}%{_datadir}/applications/io.github.sauucee.SauceFX.desktop
appstreamcli validate --no-net \
    %{buildroot}%{_datadir}/metainfo/io.github.sauucee.SauceFX.metainfo.xml

%files
%{_bindir}/SauceFX
%{_datadir}/saucefx
%{_datadir}/applications/io.github.sauucee.SauceFX.desktop
%{_datadir}/metainfo/io.github.sauucee.SauceFX.metainfo.xml
%{_datadir}/icons/hicolor/512x512/apps/io.github.sauucee.SauceFX.png
%license LICENSE assets/Fonts/OFL.txt third-party/accesskit_unix/LICENSE-MIT

%changelog
* Tue Dec 22 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.10-1
- Complete the 0.3.9 audit round: fix the preset-switch crash risk while
  audio is running, harden audio-engine thread safety, make settings
  (theme, accent, autostart) save reliably with the accent surviving
  restarts, improve settings theme-control accessibility, pin the build
  supply chain, and refresh the packaging metadata.

* Wed Dec 16 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.9-1
- Verify the published update commit with a plain detached signature instead
  of ostree's summary signature, so the update check no longer reports the
  update source as unusable on every installed copy.

* Wed Dec 16 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.8-1
- Recover audio automatically after a sound-service restart, honour Quit while
  the engine starts, keep a desktop-disabled login item disabled, fix preset
  save/grouping and path handling, verify the update source before saying up
  to date, and complete the accessibility and keyboard navigation round.

* Mon Nov 30 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.7-1
- Complete the 0.3.6 audit fixes: safe preset save/export/import, first-listen
  routing guide, accessibility bridge, compact-screen layout, startup audio
  wait, and the whole-repo bug sweep.

* Sat Nov 28 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.6-1
- Match the website EQ curve and restore the band-centered hover guide.

* Sat Nov 28 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.5-1
- Preserve fractional equalizer band levels in presets and saved sessions.

* Thu Nov 19 2026 SauceFX <sauucee@users.noreply.github.com> - 0.3.0-1
- Native Rust/Slint UI; five package formats; start at login on by default.

* Thu Nov 19 2026 SauceFX <sauucee@users.noreply.github.com> - 0.2.4-1
- Native Rust/Slint UI package.
