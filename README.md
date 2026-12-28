<p align="center"><img src="assets/Images/saucefx-logo.svg" width="76" alt="SauceFX logo"></p>

# SauceFX

**SauceFX is a free and open-source FxSound alternative for Linux.** It runs the FxSound audio engine natively and applies a 31-band equalizer and five effects across your desktop. Use it with any audio output device available through PipeWire.

**[Install SauceFX for Linux](https://sauucee.github.io/saucefx/#install)** · [Download the latest packages](https://github.com/sauucee/saucefx/releases/latest)

**First listen:** In SauceFX, choose **Output → Automatic** to send normal desktop playback through the equalizer. Play a song you know, select **Music**, then switch the effects off and on to compare. Choose **Direct playback** to send sound straight to your device again. [Share what you heard on your setup](https://github.com/sauucee/saucefx/issues/27), or tell us where installation stopped.

![SauceFX desktop interface with effect sliders and a 31-band equalizer](assets/Screenshots/saucefx-main.png)

SauceFX is independent of [FxSound](https://github.com/fxsound2/fxsound-app). The desktop interface uses Rust and [Slint](https://slint.dev/); it does not run the Windows application. The FxSound engine, factory presets, and legacy artwork retain their upstream attribution. See [License and attribution](#license-and-attribution).

## What you can do

- Choose a factory preset like **Music**, **Movies**, or **Voice**, or save your own.
- Adjust the 31-band EQ and five effects: Clarity, Ambience, Surround Sound, Dynamic Boost, and Bass Boost.
- Switch outputs without losing your settings. Choose **Direct playback** to listen without effects.
- The **×** inside SauceFX hides the window and keeps your audio running. To stop the engine, use **Settings → Quit SauceFX** or right-click its launcher and choose **Quit SauceFX**, even if the window is hidden.

## Download and install

For a 64-bit Intel or AMD Linux desktop running PipeWire, WirePlumber and
`pipewire-pulse`, choose **[Flatpak](#flatpak-any-distro-sandboxed)** for in-app
updates or **[AppImage](#appimage-any-distro)** for a standalone file.
[Fedora, Debian/Ubuntu, and Arch packages](https://github.com/sauucee/saucefx/releases/latest)
are also available. You don’t need to clone the repository or build the app.

### AppImage (any distro)

Download `SauceFX-<version>-x86_64.AppImage`, make it executable, and run it:

```sh
chmod +x SauceFX-*-x86_64.AppImage
./SauceFX-*-x86_64.AppImage
```

The image bundles the app, presets and the version-matched PipeWire client
libraries. It uses the host's PipeWire/WirePlumber audio services and graphics
drivers. Requires glibc 2.35+ (Ubuntu 22.04+, Debian 12+, Fedora 36+, Arch,
openSUSE and derivatives). If FUSE mounting is unavailable, use
`--appimage-extract-and-run`. Keep the file in a permanent location before
enabling login startup.

### Flatpak (any distro, sandboxed)

Open [SauceFX.flatpakref](https://sauucee.github.io/saucefx/flatpak/SauceFX.flatpakref) in your software manager to install from the signed SauceFX update source. Or run:

```sh
flatpak install --user --from https://sauucee.github.io/saucefx/flatpak/SauceFX.flatpakref
flatpak run io.github.sauucee.SauceFX
```

A single-file `.flatpak` bundle is also available on the release page.

In **Settings → Updates**, choose **Check & update**. Flatpak checks the signed
SauceFX repository and installs available updates for the running installation.
The first update may ask for permission through your desktop. When installation
finishes, choose **Restart now**; SauceFX saves your session before restarting.
Updates run only when requested, and audio keeps playing during the download.

If you currently use a release older than the Settings updater, install the
newer `.flatpakref` or bundle once to gain the feature. Your custom presets and
settings stay in the same application data directory. The current application ID is `io.github.sauucee.SauceFX`. If you still use the legacy ID `com.saucefx.SauceFX`, export your custom presets before uninstalling the old app.

**Updating from 0.3.7:** the 0.3.8 sandbox adds network access and read-only
access to the Flatpak installation so the updater can verify its source. A
0.3.7 install cannot grant those permissions in-app, so install the 0.3.8
`.flatpakref` or bundle once (your presets and settings stay); in-app updates
work normally afterwards.

**Updating from 0.3.8:** 0.3.8's new update check could report the update
source as unusable and ask for a reinstall even though updates worked. 0.3.9
fixes the check; updating from 0.3.8 in-app works normally.

The bundle uses the `org.gnome.Platform//51` runtime; Flatpak offers to install
it from Flathub if missing. The sandbox has access to PipeWire, your audio
output, the Downloads folder for preset import/export, the network for update
checks, and read-only access to the Flatpak installation. In-app updates use
the Flatpak portal and do not grant SauceFX host-command access.

### Fedora / openSUSE (RPM)

```sh
sudo dnf install ./saucefx-<version>-1.fc42.x86_64.rpm
```

DNF resolves all runtime dependencies automatically. The RPM installs the app
under `/usr/bin/SauceFX`, shared data under `/usr/share/saucefx`, and a launcher
plus AppStream metadata for the desktop.

### Debian / Ubuntu / Mint / Pop!_OS (DEB)

```sh
sudo apt install ./saucefx_<version>_amd64.deb
```

APT resolves all runtime dependencies automatically. Built on Ubuntu 22.04, so
it runs on Debian 12+ and any newer Ubuntu-family release.

### Arch / Manjaro / EndeavourOS (pacman)

```sh
sudo pacman -U ./saucefx-<version>-1-x86_64.pkg.tar.zst
```

The package is compiled from source against Arch's current libraries. An AUR
package may follow later.

## Run

Launch **SauceFX** from the desktop menu. From a source build, run
`./target/release/saucefx`. The app looks for `presets/Factsoft` relative to
the executable. Native packages install the library under `/usr/share/saucefx`
and Flatpak uses `/app/share/saucefx`. If you move a source build outside the
checkout, set `SAUCEFX_ROOT` to the repository root.

Play audio into the `SauceFX` virtual sink, or use the output list in the app to
route system audio into it.

If the window says **waiting for audio**, leave it open while PipeWire starts.
The mixer opens in the same window when the audio services are ready. If
SauceFX reports **audio unavailable**, check that PipeWire, WirePlumber and
`pipewire-pulse` are running, then choose **Try again**.

### Audio outputs

The **Output** menu lists the devices and ports reported by PipeWire, including
**Speakers**, wired **Headphones**, USB audio interfaces and connected Bluetooth
headsets. Wired headphones commonly share the built-in sound card's sink and
appear as a separate port. An unplugged output you selected stays in the
menu as **Disconnected**.

- **Automatic** processes system audio and follows physical output changes,
  including newly connected USB/Bluetooth devices.
- Selecting a named device processes audio through that output and remembers
  the choice. If it disconnects, SauceFX temporarily uses another available
  output and returns to the selected device when it reconnects.
- **Direct playback**, under **Without effects**, uses the system output
  without SauceFX effects. The power switch can also bypass the effects while
  keeping the selected routing.

Device changes refresh the menu without restarting the app or resetting EQ and
effects. Pair and connect wireless headsets in the desktop's Bluetooth settings
first; SauceFX lists outputs provided by Linux rather than pairing devices.

## Presets and theme

The gear in the title bar opens Settings: switch between the dark and soft
light themes, choose an accent swatch or a custom colour, import `.fac` presets
into `~/.local/share/saucefx/presets`, save the current sound as a named custom
preset, or export the live settings as a `.fac` file. Imported and saved
presets appear in the preset list alongside the factory library. The theme and
accent are saved in `~/.local/state/saucefx/settings.txt`.

**Save preset** opens a name dialog. It suggests a free `<current name>
Custom` variant, adding a numeric suffix when that name is already in use.
Duplicate factory or custom names are rejected inline. Factory `.fac` files are
never modified. Saving adds the preset to the user library and selects it.

The app remembers the selected preset and the current effect/EQ values across a
full quit and relaunch (including login/reboot). It loads the saved `.fac`, then
restores the live session snapshot from
`~/.local/state/saucefx/preset-session.txt`, so unsaved slider and EQ tweaks
survive without modifying the factory or imported preset file. A first launch
with no session loads the **Default** preset, matching the original app.

These paths follow `XDG_DATA_HOME` and `XDG_STATE_HOME`. Flatpak keeps custom
presets in `data/saucefx/presets` and state in `.local/state/saucefx` under
`~/.var/app/io.github.sauucee.SauceFX/`.
If a session file is readable but cannot be restored, SauceFX leaves it alone
and loads the default controls. The first mixer edit saves the old file as
`preset-session.txt.backup-*` before replacing it.

## Closing and background

Close the window to keep listening with your current effects. The visualizer
stops drawing, and SauceFX keeps the virtual sink available and follows output
changes. Launch SauceFX again to reopen the same session. To stop the engine,
use **Settings → Quit SauceFX**, the launcher's **Quit SauceFX** action, or
the `--quit` command-line option.

When playback stops, SauceFX lets effects such as Ambience fade out before
it skips processing silent audio. PipeWire can then suspend the audio streams
until playback resumes. Older PipeWire versions and players that keep sending
silent audio can keep the streams active.

## Autostart

**Settings → Start at login** is **enabled by default**. It controls
`autostart/saucefx.desktop` in your XDG configuration directory (normally
`~/.config`). Turning it off removes the entry. If you disable the entry in
your desktop's startup settings, SauceFX respects that choice.

At login, `--autostart` restores your preset, unsaved adjustments and output
routing without creating a window or connecting to the display. The first
time you open SauceFX, it creates the window for that running session and
scans the rest of your custom presets for the menu.

Flatpak uses the host's autostart directory and starts the app with
`flatpak run io.github.sauucee.SauceFX --autostart`. The AppImage remembers
its own path and whether it needed `--appimage-extract-and-run`, so keep it
in a permanent location.

## Contributing

You don’t need to fork the project to use SauceFX or report a bug. If something breaks, [open an issue](https://github.com/sauucee/saucefx/issues) and tell us your Linux distribution, how you installed SauceFX, and what happened.

If you’re planning a feature or a large change, please open an issue first so we can discuss it before you spend time building it. For a small fix, you can go straight to a pull request.

To contribute code, fork the repository (make your own GitHub copy), make your change on a branch, then [open a pull request back to SauceFX](https://github.com/sauucee/saucefx/compare) and say how you tested it. If your change could help other users, we’d love a pull request before you decide to maintain a separate version.

## Source build requirements

The Rust/Slint host links the native DSP and PipeWire bridge. Build with
the following tools and libraries.

- Current stable Rust and Cargo (available through [rustup](https://rustup.rs/)),
  `make`, GCC with C99 and C++17 support, `pkg-config` and `ninja`.
- Clang/LLVM with `libclang` (Skia's bindings generate code at build time).
- PipeWire and PulseAudio client development headers.
- FreeType, Fontconfig, libxkbcommon (with X11 support), OpenGL and EGL
  development headers.

For playback, run PipeWire, WirePlumber and `pipewire-pulse`. The app uses
`libpulse` to create the virtual sink. The routing tests also use `pactl`.
For preset file dialogs, install Zenity or a desktop portal with a file chooser.

**Fedora**

```sh
sudo dnf install make gcc-c++ clang llvm-devel pkgconf-pkg-config ninja-build \
  pipewire-devel pulseaudio-libs-devel freetype-devel fontconfig-devel \
  libxkbcommon-devel libxkbcommon-x11-devel mesa-libGL-devel mesa-libEGL-devel \
  wireplumber pipewire-pulseaudio pulseaudio-utils zenity
```

**Debian and Ubuntu**

```sh
sudo apt install build-essential clang libclang-dev pkg-config ninja-build \
  libpipewire-0.3-dev libpulse-dev libfreetype-dev libfontconfig1-dev \
  libxkbcommon-dev libxkbcommon-x11-0 libgl1-mesa-dev libegl1-mesa-dev \
  wireplumber pipewire-pulse pulseaudio-utils zenity
```

**Arch**

```sh
sudo pacman -S --needed base-devel rust clang ninja pipewire pipewire-pulse \
  wireplumber libpulse fontconfig freetype2 libxkbcommon libxkbcommon-x11 libglvnd zenity
```

## Build from source

Build the native archives first, then the Rust host with the packaged Skia
renderer. Run these commands from the root of the checkout.

```sh
make -C src rt
cargo build --locked --release -p saucefx-host --no-default-features --features renderer-skia
```

Launch the app with the compiled binary.

```sh
./target/release/saucefx
```

The packaged build defaults to `winit-skia-software`, which redraws the
changed parts of the window without keeping a GPU context alive. An explicit
`SLINT_BACKEND` overrides this choice. A plain `cargo build` uses FemtoVG.

### Tests

The workspace tests exercise the engine binding, settings, presets,
window interactions and launcher. The command below uses `xvfb-run`,
`xauth` and `dbus-run-session` for a temporary display and session bus.

```sh
cargo fmt --all -- --check
env -u WAYLAND_DISPLAY -u WAYLAND_SOCKET xvfb-run -a dbus-run-session -- \
  cargo test --workspace --locked --no-default-features \
  --features saucefx-host/renderer-skia,saucefx-ui/renderer-skia -- --test-threads=1
```

On Linux without a display or an explicit `SLINT_BACKEND`, the view and
effect tests use Slint’s software renderer offscreen. Use the command above
to exercise the native window backend too.

These DSP and callback tests use synthetic audio and temporary state.
They run without an audio server.

```sh
make -C src test-eq-registry test-dsp-signals test-vals-read \
  test-audio-latency test-silence-gate
python3 -B -m unittest discover -s src/harness -p 'test_idle_audio.py'
```

`make -C src test-output-routing` starts a private PipeWire session.
**Run the full `make -C src test` only on a disposable audio session.**
Its restart and live-sibling tests create and remove sinks on the current
server. The [audio workflow](.github/workflows/audio-idle.yml) shows how
CI isolates those tests and compares idle playback against a reference.
Both engines run with `--quiet` to match the desktop host. The comparison
checks mean and median process CPU before and after playback. Each candidate
report also records the `saucefx-worker` thread's CPU time and scheduling
count in `cold_worker` and `post_worker`. Linux counts every time the scheduler
runs the thread, including after device events or preemption. Those counts
alone cannot identify timer wakeups.

Both the idle comparison and the restart test check the opening note on each
speaker. They also reject silent gaps of 5 ms or more inside the continuous
test tone. On failure, the JSON report gives the starting frame and length
of the first such gap on each affected channel.

The restart test keeps one engine process alive while restarting PipeWire,
PipeWire-Pulse and WirePlumber. It plays through the system default before
and after the restart and compares the Music preset’s reverb tail. Quit must
restore the original output.

### How background processing works

The desktop host and `src/build/bin/saucefxrt` share the
[PipeWire bridge](src/pwbridge/fxpw.cpp). It captures stereo float audio
from the `SauceFX` virtual sink and sends processed audio to the selected
output. The two streams share a group and use passive links so they can
wake together when a player starts.

- The [silence check](src/pwbridge/silence_gate.h) requires four seconds of
  exact-zero input and an independent 500 ms of output below `1e-20` in
  magnitude. The first block with nonzero input goes through the DSP.
- Both streams request `256/48000` during playback. Once settled, capture
  relaxes its request to `1024/48000` and releases its keep-alive. PipeWire
  decides the actual buffer size. These hints do not set end-to-end latency.
- Once both streams settle and the output is confirmed, the quiet worker
  waits up to 60 seconds between checks. Playback, output changes and Quit
  signal it directly. Startup and active audio keep a 100 ms check, and
  unresolved routes retry within about a second.
- The [visualizer](crates/saucefx-host/src/visualizer.rs) samples from visible
  redraws at up to 20 Hz. After the bars fade, it checks for activity every
  500 ms without drawing. Audio wakeup is independent of this timer.
- The host skips re-encoding unchanged settings and session data. The bridge
  batches preset edits before writing the DSP registry, normally
  `~/.local/state/saucefx/registry.txt`. Set `FXSOUND_REG_FILE` to use a
  separate registry for engine experiments.

## Packaging (maintainers)

GitHub Actions builds all five formats for pull requests to `main`, pushes
to `rust-native-ui` and release tags.

| Format | Job | Script |
| --- | --- | --- |
| AppImage | ubuntu-22.04 + LLVM 18 | `packaging/native/appimage/build-appimage.sh` |
| Flatpak | source build in the GNOME 51 SDK | `packaging/native/flatpak/build-flatpak.sh` |
| Arch | `archlinux:base-devel` container, makepkg | `packaging/native/arch/build-pkg.sh` |
| RPM | `fedora:42` container, rpmbuild | `packaging/native/rpm/build-rpm.sh` |
| DEB | ubuntu-22.04, dpkg-deb | `packaging/native/deb/build-deb.sh` |

The [package workflow](.github/workflows/native-packages.yml) verifies each
artifact before upload. The AppImage tests cover X11 and Wayland, desktop
actions, accessibility, delayed audio startup and session restore. A playback
test measures CPU and memory with the mixer open and closed and checks both
output channels. It runs for 20 seconds of foreground playback on ordinary
builds and 120 seconds on weekly and manual runs.

The Flatpak build compiles the host inside the SDK and bundles Zenity for
preset import and export. Tests check upgrades, hidden login, the virtual
sink and the launcher's Show and Quit actions. The Arch, RPM and Debian jobs
check dynamic libraries, the desktop entry and the factory preset library.
The legacy JUCE packaging under `packaging/` remains for the 0.2.x release line.

## Layout

```text
crates/
  saucefx-core/    settings, session, preset catalog and save/import/export
  saucefx-ui/      Slint interface (app window, settings, dialogs) + binding
  saucefx-host/    native window host: engine FFI, PipeWire, autostart,
                   single instance, tray-less background lifecycle
third-party/
  accesskit_unix/         AccessKit 0.24.2 with AT-SPI cleanup on window close
  i-slint-renderer-skia/  Slint 1.19.1 renderer with text and resize fixes
dsp/               FxSound engine with Linux, LP64 and processing fixes
audiopassthru/     helper modules the engine links against
src/
  include/         Win32 stub headers + POSIX shims
  shims/           registry / misc POSIX implementations
  pwbridge/        PipeWire bridge (fxpw) + saucefxrt CLI
  harness/         diagnostic tools (WAV harness, route/EQ probes)
  gui/             legacy JUCE desktop host (0.2.x release line)
frontend/          legacy React interface (0.2.x release line)
packaging/
  native/          appimage/ flatpak/ arch/ rpm/ deb/ builders + smoke tests
  linux/           desktop entry and AppStream metadata
  appimage/ flatpak/ rpm/  legacy JUCE packaging (0.2.x)
presets/           factory preset library (Factsoft .fac files)
assets/            Figtree UI fonts, title-bar mark and application icon
```

The Rust host owns the engine and preset model directly: `saucefx-core`
implements the settings/session/preset logic, `saucefx-ui` binds it to the
Slint interface, and `saucefx-host` links the same `fxpw` PipeWire bridge and
DSP archives the released app uses. The native host uses the FxSound engine for audio processing.

## License and attribution

SauceFX is licensed under the **GNU Affero General Public License, version 3
or later** (AGPL-3.0-or-later); see [`LICENSE`](LICENSE).

The DSP engine, preset library and legacy interface artwork are derived from
the [FxSound open-source project](https://github.com/fxsound2/fxsound-app) and
remain under their original AGPL-3.0-or-later terms. The SauceFX name, new
logo and interface design are original to this project. SauceFX is not
affiliated with or endorsed by FxSound.

The native interface is built with **Slint** (GPLv3, compatible with
AGPL-3.0-or-later), **Skia** (BSD-style) and **winit**; the legacy web
interface used React, Base UI, Vite and Lucide. Their licenses are compatible
with AGPL-3.0-or-later.

The packages include the [MIT license for the AccessKit Unix adapter](third-party/accesskit_unix/LICENSE-MIT)
and the [SIL Open Font License 1.1 for Figtree](assets/Fonts/OFL.txt).
