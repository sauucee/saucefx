//! The real SauceFX host: the Slint interface bound to the live
//! DfxDsp/PipeWire engine through fxpw, with the same on-disk contracts as
//! the JUCE app (settings.txt, preset-session.txt, .fac library dirs).

mod autostart;
mod fxpw;
mod launcher_events;
mod paths;
mod picker;
mod portal_picker;
mod presets;
mod restart;
mod saved_state;
mod single_instance;
mod updater;
mod visualizer;

use std::cell::{Cell, RefCell};
use std::ffi::OsStr;
use std::io;
use std::path::{Path, PathBuf};
use std::rc::Rc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

use launcher_events::LauncherEvents;
use saucefx_core::session::{PresetSession, SESSION_MAX_BANDS};
use saucefx_core::settings::{GuiSettings, ThemeMode};
use saucefx_core::state::BAND_COUNT;
use saucefx_core::updates::UpdateStatus;
use saucefx_ui::AppWindow;
use saucefx_ui::binding::{MenuRow, UiBinding, now_ms};
use saved_state::{SaveMode, SavedState, read_file};
use slint::{ComponentHandle, Timer, TimerMode};

const OUTPUT_INTERVAL: Duration = Duration::from_secs(1);
const SAVE_INTERVAL: Duration = Duration::from_secs(2);

/// Share the launcher wakeup without letting frequent Opens postpone a save.
struct SessionSchedule {
    next_output: Instant,
    next_save: Instant,
}

impl SessionSchedule {
    fn new(now: Instant) -> Self {
        Self {
            next_output: now + OUTPUT_INTERVAL,
            next_save: now + SAVE_INTERVAL,
        }
    }

    fn refresh_due(&mut self, now: Instant, visible: bool, opened: bool) -> bool {
        if !visible || (!opened && now < self.next_output) {
            return false;
        }
        self.next_output = now + OUTPUT_INTERVAL;
        true
    }

    fn save_due(&mut self, now: Instant) -> bool {
        if now < self.next_save {
            return false;
        }
        self.next_save = now + SAVE_INTERVAL;
        true
    }
}

#[test]
fn reopening_refreshes_devices_immediately_without_delaying_hidden_saves() {
    let start = Instant::now();
    let at = |ms| start + Duration::from_millis(ms);
    let mut schedule = SessionSchedule::new(start);
    assert!(!schedule.refresh_due(at(800), true, false));
    assert!(schedule.refresh_due(at(1000), true, false));
    assert!(schedule.refresh_due(at(1400), true, true));
    assert!(!schedule.refresh_due(at(2000), true, false));
    assert!(schedule.save_due(at(2000)));
    assert!(!schedule.refresh_due(at(4000), false, false));
    assert!(schedule.save_due(at(4000)));
    assert!(schedule.refresh_due(at(4200), true, true));
    assert!(!schedule.save_due(at(4200)));
    assert!(schedule.refresh_due(at(5200), true, false));
}

/// Boot-phase window captions (audit-036 #1): the user sees what the window
/// is doing while the audio stack lags, the desktop shell carries the state,
/// and the startup regression tests read the phase from the title.
const BOOT_WAITING_CAPTION: &str = "SauceFX — waiting for audio";
const BOOT_FAILED_CAPTION: &str = "SauceFX — audio unavailable";

/// Alias of `restart::ACK_TIMEOUT`, kept for the existing call sites;
/// the timing rules live in the `restart` module.
const RESTART_ACK_TIMEOUT: Duration = restart::ACK_TIMEOUT;

/// The per-user directory used when HOME is unset (service units, stripped
/// sandboxes): two local users never share one state path by accident.
fn fallback_home_dir() -> PathBuf {
    // SAFETY: getuid is always safe to call.
    PathBuf::from(format!("/tmp/saucefx-{}", unsafe { libc::getuid() }))
}

fn home_dir() -> PathBuf {
    std::env::var_os("HOME")
        .filter(|home| !home.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(fallback_home_dir)
}

/// Pure HOME-gating predicate: returns true when the HOME value is set and
/// non-empty, i.e. the /tmp fallback is NOT in use. Takes the value as a
/// parameter so tests can exercise both branches without touching the
/// process-global environment.
fn home_is_set_and_nonempty(home: Option<&OsStr>) -> bool {
    home.is_some_and(|h| !h.is_empty())
}

/// Make the /tmp fallback usable before any state write: create the
/// `.local/state/saucefx` tree under `/tmp/saucefx-<uid>` with mode 0700
/// when missing, and reject every component that already exists but is a
/// symlink, owned by another uid, or not mode 0700. The path is
/// predictable, so a pre-created component could otherwise redirect state
/// writes at another user's files. Returns `None` when HOME is set and the
/// fallback is not in use.
fn ensure_private_home() -> Option<io::Result<PathBuf>> {
    let home = std::env::var_os("HOME").as_deref();
    if home_is_set_and_nonempty(home) {
        return None;
    }
    let root = fallback_home_dir();
    if let Err(error) = ensure_private_tree(&root) {
        return Some(Err(error));
    }
    Some(Ok(root))
}

/// Recursively ensure the directory tree exists with mode 0700, creating
/// each component from the base down and checking existing components.
fn ensure_private_tree(base: &Path) -> io::Result<()> {
    use std::os::unix::fs::{DirBuilderExt, MetadataExt, PermissionsExt};
    // SAFETY: getuid is always safe to call.
    let uid = unsafe { libc::getuid() };

    // Walk each path component from base down through .local/state/saucefx.
    let mut current = base.to_path_buf();

    // First ensure the base directory itself.
    ensure_private_component(&current, uid)?;

    // Then create .local/state/saucefx underneath.
    for part in [".local", "state", "saucefx"] {
        current.push(part);
        ensure_private_component(&current, uid)?;
    }

    Ok(())
}

/// Ensure a single path component exists with mode 0700 or reject it if
/// it is a symlink, owned by another uid, or has the wrong mode.
fn ensure_private_component(path: &Path, uid: u32) -> io::Result<()> {
    use std::os::unix::fs::{DirBuilderExt, MetadataExt, PermissionsExt};

    match std::fs::symlink_metadata(path) {
        Ok(metadata) => {
            // Existing component: verify it's safe.
            if !metadata.is_dir() {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!("{} is not a directory", path.display()),
                ));
            }
            if metadata.uid() != uid {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    format!("{} is owned by another user", path.display()),
                ));
            }
            if metadata.permissions().mode() & 0o777 != 0o700 {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    format!("{} is not mode 0700", path.display()),
                ));
            }
            Ok(())
        }
        Err(error) if error.kind() == io::ErrorKind::NotFound => {
            // Create this level with mode 0700, one at a time.
            std::fs::DirBuilder::new().mode(0o700).create(path)?;
            // DirBuilder's mode is masked by the process umask; set 0700
            // explicitly now that this process owns the fresh directory.
            std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o700))
        }
        Err(error) => Err(error),
    }
}

fn state_dir() -> PathBuf {
    paths::app_dir(
        &home_dir(),
        std::env::var_os("XDG_STATE_HOME").as_deref(),
        ".local/state",
    )
}

fn data_dir() -> PathBuf {
    paths::app_dir(
        &home_dir(),
        std::env::var_os("XDG_DATA_HOME").as_deref(),
        ".local/share",
    )
}

fn user_preset_dir() -> PathBuf {
    data_dir().join("presets")
}

/// Catalog index of the first-launch preset for a fresh install: the first
/// scanned fixture whose display label matches `label` exactly (the label
/// the preset menu shows), tried in order, then mapped to the catalog row
/// via its .fac path. Falls back to `fallback_basenames` matched by filename
/// when no label resolves, so a renamed or relocated library can never break
/// the first launch. Returns None when nothing resolves, so the caller can
/// fall back to loading whatever the catalog picked.
fn find_first_launch_preset(
    binding: &Rc<RefCell<UiBinding>>,
    fixtures: &[saucefx_ui::binding::PresetFixture],
    label: &str,
    fallback_labels: &[&str],
    fallback_basenames: &[&str],
) -> Option<usize> {
    let mut candidates: Vec<&str> = vec![label];
    candidates.extend(fallback_labels);
    for candidate in candidates {
        if let Some(fixture) = fixtures.iter().find(|fixture| fixture.label == candidate) {
            let index = binding.borrow().find_preset_by_path(&fixture.path);
            if index.is_some() {
                return index;
            }
        }
    }
    for basename in fallback_basenames {
        let index = binding.borrow().find_preset_by_basename(basename);
        if index.is_some() {
            return index;
        }
    }
    None
}

/// The Flatpak login entry lives in the host's XDG config directory.
fn config_dir() -> PathBuf {
    paths::config_dir(
        &home_dir(),
        std::env::var_os("XDG_CONFIG_HOME").as_deref(),
        std::env::var_os("HOST_XDG_CONFIG_HOME").as_deref(),
        std::env::var_os("FLATPAK_ID").is_some(),
    )
}

/// A restart marker is only ever written by this process into a temp dir it
/// created under the state dir (`tempdir_in(&state)` in the restart handler).
/// An environment-supplied path outside the state dir or the system temp dir
/// is not a marker the app created, so ignore it rather than create or
/// reserve a file at an attacker-chosen location.
fn confined_restart_path(value: &std::ffi::OsStr, state: &Path) -> Option<PathBuf> {
    let path = PathBuf::from(value);
    let confined = path.is_absolute()
        && path.file_name().is_some()
        && !path.components().any(|c| {
            matches!(
                c,
                std::path::Component::ParentDir | std::path::Component::CurDir
            )
        })
        && (path.starts_with(state) || path.starts_with(std::env::temp_dir()));
    if confined {
        Some(path)
    } else {
        eprintln!(
            "saucefx: ignoring restart marker outside the state and temp directories: {}",
            path.display()
        );
        None
    }
}

/// SAUCEFX_ROOT redirects the factory preset library. In release builds only
/// absolute paths under a known install root (or beside the executable, as
/// the AppImage layout does) are trusted; anything else falls back to the
/// executable-relative lookup. Debug builds accept any absolute path so
/// developers can point at a checkout.
fn validated_root() -> Option<PathBuf> {
    validated_root_from(std::env::var_os("SAUCEFX_ROOT").as_deref())
}

/// `.` and `..` components are lexical traversal: they must be rejected
/// before any starts_with confinement test, exactly as confined_restart_path
/// does, or `/usr/share/saucefx/../../<attacker>` would pass the prefix check.
fn has_dot_components(path: &Path) -> bool {
    path.components().any(|c| {
        matches!(
            c,
            std::path::Component::ParentDir | std::path::Component::CurDir
        )
    })
}

fn validated_root_from(raw: Option<&std::ffi::OsStr>) -> Option<PathBuf> {
    let root = PathBuf::from(raw?);
    if !root.is_absolute() {
        eprintln!(
            "saucefx: ignoring non-absolute SAUCEFX_ROOT: {}",
            root.display()
        );
        return None;
    }
    if has_dot_components(&root) {
        eprintln!(
            "saucefx: ignoring SAUCEFX_ROOT containing . or .. components: {}",
            root.display()
        );
        return None;
    }
    #[cfg(debug_assertions)]
    {
        return Some(root);
    }
    #[cfg(not(debug_assertions))]
    {
        let exe = std::fs::read_link("/proc/self/exe").ok();
        let install_roots: Vec<PathBuf> = [
            PathBuf::from("/usr/share/saucefx"),
            PathBuf::from("/usr/local/share/saucefx"),
            PathBuf::from("/app/share/saucefx"),
        ]
        .into_iter()
        .chain(
            exe.iter()
                .flat_map(|exe| exe.ancestors().skip(1).map(|dir| dir.join("share/saucefx"))),
        )
        .collect();
        if install_roots.iter().any(|base| root.starts_with(base)) {
            Some(root)
        } else {
            eprintln!(
                "saucefx: ignoring SAUCEFX_ROOT outside install roots: {}",
                root.display()
            );
            None
        }
    }
}

/// Resolve the factory library using the launch override and executable path.
fn preset_library_dir() -> PathBuf {
    let root = validated_root();
    let exe = std::fs::read_link("/proc/self/exe").ok();
    presets::library_dir(root.as_deref(), exe.as_deref())
}

/// Output menu rows from the engine. Row 1 is Automatic; an empty device
/// name routes automatically. Device and port together identify an output.
fn output_rows(entries: Vec<fxpw::OutputEntry>, active: Option<&(String, String)>) -> Vec<MenuRow> {
    use saucefx_ui::binding::{automatic_detail, output_display};
    let entries = fxpw::listable_outputs(&entries);
    // The reference output menu: WITH SAUCEFX EFFECTS (automatic + devices),
    // NOT CONNECTED (unavailable devices), WITHOUT EFFECTS (direct playback).
    let mut rows = vec![MenuRow::group("WITH SAUCEFX EFFECTS")];
    rows.push(MenuRow::output(
        "Automatic",
        &automatic_detail(active_raw(&entries, active).as_deref()),
        "",
        "",
        true,
    ));
    let mut unavailable: Vec<&fxpw::OutputEntry> = Vec::new();
    for entry in &entries {
        if !entry.available {
            unavailable.push(entry);
            continue;
        }
        let (label, detail) = output_display(&raw_output_label(entry), &entry.device, true);
        rows.push(MenuRow::output(
            &label,
            &detail,
            &entry.device,
            &entry.port,
            true,
        ));
    }
    if !unavailable.is_empty() {
        rows.push(MenuRow::group("NOT CONNECTED"));
        for entry in unavailable {
            let (label, detail) = output_display(&raw_output_label(entry), &entry.device, false);
            rows.push(MenuRow::output(
                &label,
                &detail,
                &entry.device,
                &entry.port,
                false,
            ));
        }
    }
    rows.push(MenuRow::group("WITHOUT EFFECTS"));
    rows.push(MenuRow::direct());
    rows
}

/// Producer string for one entry, as the React reference builds it:
/// `port_description — description`, falling back to the description
/// and then the raw device name.
fn raw_output_label(entry: &fxpw::OutputEntry) -> String {
    if !entry.port_description.is_empty() && !entry.description.is_empty() {
        format!("{} — {}", entry.port_description, entry.description)
    } else if !entry.description.is_empty() {
        entry.description.clone()
    } else {
        entry.device.clone()
    }
}

/// Raw active-device string for the Automatic caption: the matching
/// entry's producer string, the raw active name when no entry matches,
/// or `None` (waiting) when no device is active.
fn active_raw(entries: &[fxpw::OutputEntry], active: Option<&(String, String)>) -> Option<String> {
    let (name, port) = active?;
    if name.is_empty() {
        return None;
    }
    // Mirror Main.cpp:3653-3656: when port is empty, match by device/name alone.
    entries
        .iter()
        .find(|entry| entry.device == *name && (port.is_empty() || entry.port == *port))
        .map(raw_output_label)
        .or_else(|| Some(name.clone()))
}

/// The native worker follows devices while hidden. Read its latest snapshot
/// before showing the menu and report all changes in one window sync.
fn refresh_outputs(binding: &mut UiBinding, engine: &mut fxpw::FxpwEngine) -> bool {
    let active = engine.active_output();
    let mut changed = engine.take_outputs_changed()
        && binding.refresh_outputs(
            output_rows(engine.outputs(), Some(&active)),
            active.as_ref(),
        );
    let connected = engine.connected();
    if binding.audio_connected() != connected {
        binding.set_audio_connected(connected);
        changed = true;
    }
    // Leave the one-shot check pending while a startup error is on screen.
    if binding.toast_message().is_none() && engine.output_delayed() {
        binding.show_toast("The audio output hasn't switched yet. SauceFX will keep trying.");
        changed = true;
    }
    changed
}

/// Write settings.txt and preset-session.txt when their content changed.
fn save_state(
    binding: &Rc<RefCell<UiBinding>>,
    engine: &fxpw::FxpwEngine,
    state_dir: &Path,
    factory_dir: &Path,
    last_written: &RefCell<SavedState>,
    mode: SaveMode,
) {
    let binding = binding.borrow();
    let output = binding.state().output();
    let gui = GuiSettings {
        theme: binding.theme(),
        custom_accent: binding.custom_accent(),
        // Persist the model's raw hex, never the drawn fallback: in custom
        // mode the hex is the whole story (settings.rs), and writing
        // display_accent() here would silently replace an unset or invalid
        // custom colour with the swatch colour the UI happens to draw.
        accent: binding.accent(),
        // The swatch belongs to the default accent: in custom mode the key
        // is left out entirely (settings.rs).
        selected_accent: if binding.custom_accent() {
            None
        } else {
            Some(binding.selected_accent())
        },
        autostart: binding.autostart(),
        output_routed: output.routed,
        output_device: output.preferred_name.clone(),
        output_port: output.preferred_port.clone(),
        first_listen_hinted: binding.first_listen_hinted(),
    };
    let path = binding.selected_preset_path().to_string();
    let factory_preset = if !path.is_empty() && Path::new(&path).parent() == Some(factory_dir) {
        Path::new(&path)
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
    } else {
        None
    };
    let mut eq_freqs = [0.0; SESSION_MAX_BANDS];
    let mut eq_gains = [0.0; SESSION_MAX_BANDS];
    let bands = engine.band_freqs().len().min(SESSION_MAX_BANDS);
    eq_freqs[..bands].copy_from_slice(&engine.band_freqs()[..bands]);
    let gains = binding.eq_gains();
    eq_gains[..BAND_COUNT].copy_from_slice(&gains);
    let session = PresetSession {
        preset_path: path,
        factory_preset,
        power: binding.power(),
        effects: binding.effects(),
        eq_bands: bands,
        eq_freqs,
        eq_gains,
    };
    last_written
        .borrow_mut()
        .save(state_dir, gui, session, mode);
}

fn create_window() -> Result<AppWindow, slint::PlatformError> {
    // This compact window changes only a small region during playback.
    // Skia's raster surface repaints that region without keeping a GPU
    // context and swapchain alive after the user closes the window. Defer
    // selection until the first Open so autostart stays display-independent.
    #[cfg(feature = "renderer-skia")]
    let opaque = match std::env::var_os("SLINT_BACKEND").filter(|v| !v.is_empty()) {
        Some(backend) => backend
            .to_str()
            .is_some_and(|name| name.eq_ignore_ascii_case("winit-skia-software")),
        None => {
            // A failed show() may be retried by a later Open. Slint permits
            // a successful platform selection only once on the UI thread.
            thread_local! { static SELECTED: Cell<bool> = const { Cell::new(false) }; }
            if !SELECTED.get() {
                slint::BackendSelector::new()
                    .backend_name("winit".into())
                    .renderer_name("skia-software".into())
                    .select()?;
                SELECTED.set(true);
            }
            true
        }
    };
    let window = AppWindow::new()?;
    #[cfg(feature = "renderer-skia")]
    window.set_opaque_surface(opaque);
    slint::set_xdg_app_id("io.github.sauucee.SauceFX")?;
    Ok(window)
}

/// Wait for the actual native window: before the event loop starts, Slint's
/// synchronous accessor returns None even immediately after show().
fn prepare_visible_window(window: &AppWindow, raise: bool) {
    use slint::winit_030::WinitWindowAccessor;
    let weak = window.as_weak();
    if let Err(e) = slint::spawn_local(async move {
        let Some(window) = weak.upgrade() else {
            return;
        };
        let handle = window.window();
        let Ok(native) = handle.winit_window().await else {
            return;
        };
        if !handle.is_visible() {
            return;
        }
        if let Some(monitor) = native
            .current_monitor()
            .or_else(|| native.primary_monitor())
            .or_else(|| native.available_monitors().next())
        {
            // Slint may override the compositor scale. The screen and the
            // logical size sent back to Slint must use the same factor.
            let screen = monitor
                .size()
                .to_logical::<f32>(f64::from(handle.scale_factor()));
            let layout = window.global::<saucefx_ui::Layout>();
            let size = slint::LogicalSize::new(
                layout.get_window_width().min(screen.width),
                layout.get_window_height().min(screen.height),
            );
            window.set_screen_width(screen.width);
            window.set_screen_height(screen.height);
            if handle.size() != size.to_physical(handle.scale_factor()) {
                handle.set_size(size);
            }
        }
        if raise {
            handle.set_minimized(false);
            native.focus_window();
            // At login a starting X11 window manager can drop the first
            // MapRequest. winit then waits forever for VisibilityNotify and
            // ignores another set_visible(true). Retry once on that same
            // still-unmapped window. Wayland reports visibility as None.
            if native.is_visible() == Some(false) {
                let id = native.id();
                Timer::single_shot(Duration::from_millis(500), move || {
                    let Some(window) = weak.upgrade() else {
                        return;
                    };
                    let handle = window.window();
                    if !handle.is_visible() || handle.is_minimized() {
                        return;
                    }
                    handle.with_winit_window(|w| {
                        if w.id() == id
                            && w.is_visible() == Some(false)
                            && w.is_minimized() != Some(true)
                        {
                            w.set_visible(false);
                            w.set_visible(true);
                            w.request_redraw();
                        }
                    });
                });
            }
        }
        native.request_redraw();
    }) {
        eprintln!("saucefx: could not prepare the window: {e}");
    }
}

// A normal service stop or a terminal closing must restore the physical
// output and unload the virtual sink. The sticky flag covers startup and
// the polling fallback even if a wakeup can't be delivered.
static TERMINATE_REQUESTED: AtomicBool = AtomicBool::new(false);

extern "C" fn request_termination(_: libc::c_int) {
    TERMINATE_REQUESTED.store(true, Ordering::Relaxed);
    launcher_events::signal_shutdown();
}

fn install_termination_handlers() -> std::io::Result<()> {
    launcher_events::prepare_shutdown();
    // SAFETY: sigaction is initialized before use. The callback has the C
    // signal-handler ABI and uses only atomics and a nonblocking write.
    unsafe {
        let mut action: libc::sigaction = std::mem::zeroed();
        action.sa_sigaction = request_termination as *const () as libc::sighandler_t;
        action.sa_flags = libc::SA_RESTART;
        libc::sigemptyset(&mut action.sa_mask);
        for signal in [libc::SIGTERM, libc::SIGINT, libc::SIGHUP] {
            let mut previous: libc::sigaction = std::mem::zeroed();
            if libc::sigaction(signal, std::ptr::null(), &mut previous) != 0 {
                return Err(std::io::Error::last_os_error());
            }
            // Respect an inherited ignore disposition, for example nohup.
            if previous.sa_sigaction != libc::SIG_IGN
                && libc::sigaction(signal, &action, std::ptr::null_mut()) != 0
            {
                return Err(std::io::Error::last_os_error());
            }
        }
    }
    Ok(())
}

fn shutdown_requested(lock: &single_instance::Instance) -> bool {
    lock.consume_quit() || TERMINATE_REQUESTED.load(Ordering::Relaxed)
}

fn main() {
    // Wayland already releases its native window on Close. Ask winit to do
    // the same on X11 so the raster buffer (about 9 MiB at 2x) need not
    // live for the rest of the login session. Respect renderer overrides.
    #[cfg(feature = "renderer-skia")]
    if std::env::var_os("SLINT_BACKEND").is_none_or(|value| value.is_empty())
        && std::env::var_os("SLINT_DESTROY_WINDOW_ON_HIDE").is_none()
    {
        // SAFETY: this is the start of main, before Slint, PipeWire, or any
        // worker threads are started. The winit backend checks for presence.
        unsafe { std::env::set_var("SLINT_DESTROY_WINDOW_ON_HIDE", "1") };
    }
    // wcstombs in the C shim layer is locale-dependent; the legacy JUCE host
    // called setlocale(LC_CTYPE, "") for the same reason (Main.cpp:4929).
    // Without it, every wide-to-narrow conversion fails for non-ASCII paths
    // (homedir, preset names) under the default C locale.
    unsafe { libc::setlocale(libc::LC_CTYPE, c"".as_ptr()) };
    // The /tmp fallback must be private before any state write.
    if let Some(result) = ensure_private_home()
        && let Err(error) = result
    {
        eprintln!("saucefx: /tmp fallback state directory is unsafe: {error}");
        std::process::exit(1);
    }
    let state = state_dir();
    let factory_dir = preset_library_dir();

    use single_instance::{Instance, Request};
    let auto_start_launch = std::env::args_os().any(|arg| arg == "--autostart");
    let restart_launch = std::env::args_os().any(|arg| arg == "--restart-wait");
    let ready = std::env::var_os(updater::RESTART_READY_ENV)
        .filter(|path| !path.is_empty())
        .and_then(|path| confined_restart_path(&path, &state));
    let request = if std::env::args_os().any(|arg| arg == "--quit") {
        Request::Quit
    } else if auto_start_launch {
        Request::Autostart
    } else if restart_launch {
        Request::Restart(ready.as_deref())
    } else {
        Request::Show
    };
    let runtime = std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from);
    let wait = if matches!(request, Request::Restart(_)) {
        updater::RESTART_LOCK_WAIT
    } else {
        Duration::ZERO
    };
    let mut prepared_window = None;
    let mut prepare_window = || {
        prepared_window = Some(boot_window().map_err(|e| {
            std::io::Error::other(format!("could not open a replacement window: {e}"))
        })?);
        Ok(())
    };
    let claim = if request == Request::Show
        && ["WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DISPLAY"]
            .iter()
            .any(|key| std::env::var_os(key).is_some_and(|value| !value.is_empty()))
    {
        Instance::open(&state, runtime.as_deref(), prepare_window)
    } else if matches!(request, Request::Restart(Some(_))) {
        // Publishing readiness tells the running app to stop its engine.
        // Check the replacement's display before that point. The event loop
        // and map acknowledgement still wait until we own the session.
        prepare_window().and_then(|()| Instance::claim(&state, runtime.as_deref(), request, wait))
    } else {
        Instance::claim(&state, runtime.as_deref(), request, wait)
    };
    let lock = match claim {
        Ok(Some(primary)) => Rc::new(primary),
        Ok(None) => {
            if request == Request::Show {
                eprintln!(
                    "saucefx: another SauceFX instance is running - asked it to show its window"
                );
                if std::env::var_os("SAUCEFX_TRACE_INPUT").is_some() {
                    eprintln!(
                        "saucefx: SAUCEFX_TRACE_INPUT is set but this launch deferred to the \
                        running instance and exits here, so no input trace is installed. \
                        Quit the running instance first (Settings -> Quit, or \
                        flatpak run io.github.sauucee.SauceFX --quit), then relaunch with \
                        SAUCEFX_TRACE_INPUT set."
                    );
                }
            }
            return;
        }
        Err(e) => {
            eprintln!("saucefx: could not coordinate launch: {e}");
            std::process::exit(1);
        }
    };
    if let Err(error) = install_termination_handlers() {
        eprintln!("saucefx: could not install shutdown handlers: {error}");
    }
    // Keep a single startup worker across a headless login and an Open.
    // A stuck sound server must not block painting or desktop actions.
    if !auto_start_launch {
        let window = prepared_window
            .map_or_else(boot_window, Ok)
            .unwrap_or_else(|e| {
                eprintln!("saucefx: could not open the window: {e}");
                std::process::exit(1);
            });
        return run_boot_phase(window, fxpw::Startup::new(), state, factory_dir, lock);
    }
    let mut startup = fxpw::Startup::new();
    let engine = loop {
        if shutdown_requested(&lock) {
            lock.cancel_restart();
            return;
        }
        if lock.handoff_requested() {
            // Drop Startup (cancel and join) before releasing the app lock.
            return;
        }
        if lock.consume_show() {
            let window = boot_window();
            lock.first_window_result(window.is_ok());
            match window {
                Ok(window) => {
                    return run_boot_phase(window, startup, state, factory_dir, lock);
                }
                Err(e) => eprintln!("saucefx: could not open the window: {e}"),
            }
        }
        if let Some(result) = startup.poll() {
            match result {
                Ok(engine) => break engine,
                Err(error) => {
                    if shutdown_requested(&lock) {
                        lock.cancel_restart();
                        return;
                    }
                    eprintln!("saucefx: audio engine did not come up after retries: {error}");
                    std::process::exit(1);
                }
            }
        }
        std::thread::sleep(Duration::from_millis(100));
    };

    // Healthy background login has no display connection until Open.
    let ui = run_ui(
        engine,
        state,
        factory_dir,
        auto_start_launch,
        None,
        Rc::clone(&lock),
    );
    if ui.is_none() {
        // Quit or a handoff to a launcher with a working display stopped
        // the headless engine before the app lock is released.
        return;
    }
    // `ui` owns the window and the timers. Slint stops a timer when its
    // handle drops, so the value must outlive the event loop — it sits in
    // this frame until main returns.
    if let Err(e) = slint::run_event_loop_until_quit() {
        eprintln!("saucefx: the window event loop ended: {e}");
    }
}

/// Everything the session UI keeps alive: the window and its timers. Slint
/// timers stop when dropped, so the owner must hold this until the event
/// loop ends.
struct RunningUi {
    #[allow(dead_code)] // held for the window's lifetime, never read
    window: AppWindow,
    #[allow(dead_code)] // held so the timers outlive the loop, never read
    timer: Rc<Timer>,
}

/// The whole session UI: model construction from the live engine, the real
/// window, its wiring and its timers. `window` passes an already-created
/// window (the visible boot phase reuses the one it showed while waiting);
/// None creates it here, which keeps the healthy startup flow identical to
/// the pre-boot-phase code. Returns None when the headless login wait was
/// ended by Quit or a display handoff (no window, engine stopped); otherwise
/// the caller must keep the returned UI alive while the event loop runs.
fn run_ui(
    engine: Rc<RefCell<fxpw::FxpwEngine>>,
    state: PathBuf,
    factory_dir: PathBuf,
    auto_start_launch: bool,
    window: Option<(AppWindow, visualizer::WindowFocus)>,
    lock: Rc<single_instance::Instance>,
) -> Option<RunningUi> {
    // Construct only the model here. On native Wayland even constructing a
    // hidden window can register a top-level window with the desktop shell.
    let binding = Rc::new(RefCell::new(UiBinding::new()));
    // Save As, Import and autosave must agree about what is on disk.
    let mut profile = SavedState::load(&state);
    let loaded_settings = profile.settings();
    let settings_readable = loaded_settings.is_some();
    let settings = loaded_settings.unwrap_or_default();
    let session = profile.session();
    let headless = window.is_none();
    let fixtures = if headless {
        let selected = session.as_ref().map(|s| Path::new(&s.preset_path));
        presets::scan_for_login(&factory_dir, &user_preset_dir(), selected)
    } else {
        presets::scan(&factory_dir, &user_preset_dir())
    };

    {
        let mut binding = binding.borrow_mut();
        binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
        binding.set_light(settings.theme == ThemeMode::Light);
        if settings.custom_accent {
            binding.set_accent(settings.accent);
        }
        binding.set_custom_accent(settings.custom_accent);
        // Repopulate the swatch selection the dialog shows. choose_accent
        // validates against the shipped accent table, so a stale index from
        // an older build is a no-op; custom mode keeps its hex instead.
        if !settings.custom_accent
            && let Some(index) = settings.selected_accent
        {
            binding.choose_accent(index);
        }
        binding.set_autostart(settings.autostart);
        binding.set_first_listen_hinted(settings.first_listen_hinted);
        // The scan keeps the factory flag per file; the catalog groups by it,
        // so user presets land under CUSTOM instead of FACTORY.
        // The output preference is independent of the menu. A login may
        // run headless for hours before it needs a device list.
        binding.install_catalog(fixtures.clone(), Vec::new(), Vec::new(), 0);
    }
    // First launch (no usable session): new users start on the Music preset
    // like the reference (App.tsx selects `music` as DEFAULT_PRESET). The
    // factory library's file order is not fixed and the library can be
    // relocated, so locate the preset by its display label — the same label
    // the preset menu shows — rather than by a hardcoded filename. The
    // Default preset stays as the fallback when no Music row exists, so a
    // missing file can never break the first launch.
    if !session.is_some_and(|session| {
        fxpw::with_control_batch(|| binding.borrow_mut().restore_session(&session))
    }) {
        profile.reject_session();
        let first =
            find_first_launch_preset(&binding, &fixtures, "Music", &["Default"], &["Default.fac"]);
        match first {
            Some(index) => {
                binding.borrow_mut().choose_preset(index);
            }
            None => {
                binding.borrow_mut().load_selected_preset();
            }
        }
    }
    // Restore the saved identity directly, including a disconnected device's
    // port. Choosing a fallback menu row here would erase that preference.
    binding.borrow_mut().restore_output(
        &settings.output_device,
        &settings.output_port,
        settings.output_routed,
    );
    // Re-apply the login item at startup (the saved state, or on by default
    // for new users) — registering it must not depend on the user toggling
    // the switch, matching the reference's startup behaviour. The desktop's
    // own Startup Applications dialog edits the same file (GNOME writes
    // Hidden=true and X-GNOME-Autostart-enabled=false to turn it off), so a
    // desktop-disabled entry is adopted and left alone instead of being
    // overwritten on the next launch.
    {
        let saved = binding.borrow().autostart();
        let file = autostart::autostart_file(&config_dir());
        match autostart::startup_enabled(saved, read_file(&file)) {
            Ok(enabled) => {
                binding.borrow_mut().set_autostart(enabled);
                // A failed refresh keeps the user's choice for the next start.
                if settings_readable
                    && enabled
                    && !autostart::write_current(true, &file, &data_dir())
                {
                    binding
                        .borrow_mut()
                        .show_toast("Could not update the login item.");
                }
            }
            Err(error) => {
                eprintln!("saucefx: preserving unreadable {}: {error}", file.display());
                binding
                    .borrow_mut()
                    .show_toast("Could not read the login item. It was left unchanged.");
            }
        }
    }

    if profile.read_failed() {
        binding.borrow_mut().show_toast(
            "Some settings couldn't be read. SauceFX will leave those files untouched until restart.",
        );
    } else if profile.session_rejected() {
        binding.borrow_mut().show_toast(
            "Couldn't restore the session. Your first edit will back up the previous file.",
        );
    }
    let last_written = Rc::new(RefCell::new(profile));

    // Register before checking the markers, so an Open arriving between
    // that check and the wait remains queued.
    let mut launcher = LauncherEvents::new(&lock.requests, &state);
    if headless || last_written.borrow().session_rejected() {
        save_state(
            &binding,
            &engine.borrow(),
            &state,
            &factory_dir,
            &last_written,
            SaveMode::Immediate,
        );
    }
    let (window, focus) = if let Some(window) = window {
        window
    } else {
        if std::env::var_os("SAUCEFX_TRACE_SPECTRUM").is_some() {
            eprintln!("saucefx: login audio ready; no window created");
        }
        // The native audio worker already processes and follows devices. Do
        // not even connect to the display until the user's first Open request.
        loop {
            let quitting = shutdown_requested(&lock);
            if quitting || lock.handoff_requested() {
                if quitting {
                    lock.cancel_restart();
                }
                last_written
                    .borrow_mut()
                    .retry_pending(&state, SaveMode::Immediate);
                engine.borrow_mut().stop();
                return None;
            }
            if lock.consume_show() {
                // Background processing is independent of a display. Even
                // creating the first window can fail on a headless login.
                let window = create_window().and_then(|window| {
                    window.show()?;
                    Ok(window)
                });
                lock.first_window_result(window.is_ok());
                match window {
                    Ok(window) => break (window, visualizer::WindowFocus::default()),
                    Err(e) => eprintln!("saucefx: could not open the window: {e}"),
                }
            }
            let pending_save = last_written
                .borrow_mut()
                .retry_pending(&state, SaveMode::Periodic(Instant::now()));
            // A prepared peer normally wakes the watch. Retain the short
            // wait after a failed Open in case its second marker fails.
            if let Some(events) = launcher.as_ref() {
                if events
                    .wait(pending_save || lock.waiting_for_display())
                    .is_err()
                {
                    launcher = None;
                }
            } else {
                std::thread::sleep(launcher_events::FALLBACK);
            }
        }
    };
    if headless {
        // Build the full menu on the first successful Open. Preserve both
        // the live edits and their reset baseline without touching the DSP.
        binding
            .borrow_mut()
            .install_presets(presets::scan(&factory_dir, &user_preset_dir()));
    }
    refresh_outputs(&mut binding.borrow_mut(), &mut engine.borrow_mut());
    if std::env::var("FLATPAK_ID").as_deref() != Ok("io.github.sauucee.SauceFX") {
        binding
            .borrow_mut()
            .set_update_status(UpdateStatus::Unsupported);
    }
    let binding = UiBinding::attach(&window, binding);
    let updates = Rc::new(RefCell::new(updater::Updater::new()));
    // One-shot first-listen guide (audit F12): offer it only to a real
    // profile that has never been asked and never routed the system default.
    // Model sync() deliberately does not push this — tests and previews must
    // not inherit an input-covering overlay.
    window.set_first_listen_hint(!settings.first_listen_hinted && !settings.output_routed);

    // The update service runs off the UI thread; only this explicit action
    // starts a check/install or asks Flatpak to spawn the updated version.
    // Armed right before a restart with the handler that delivers the
    // Wayland activation token to the updater (issue #41).
    let activation_token: visualizer::ActivationTokenSink = Rc::new(RefCell::new(None));
    // The old instance owns this unique directory until its replacement
    // has mapped. Dropping it also cancels a delayed or failed Spawn.
    let pending_ack = Rc::new(RefCell::new(None::<tempfile::TempDir>));
    let handshake = Rc::new(RefCell::new(None::<(tempfile::TempDir, Instant)>));
    // The action handlers own these timers. Poll only while there is a
    // worker or a restart acknowledgement to wait for, including when hidden.
    let update_timer = Rc::new(Timer::default());
    {
        let updates = Rc::clone(&updates);
        let timer = Rc::clone(&update_timer);
        let binding = Rc::clone(&binding);
        let activation_token = Rc::clone(&activation_token);
        let window_weak = window.as_weak();
        let state = state.clone();
        let pending_ack = Rc::clone(&pending_ack);
        let lock = Rc::clone(&lock);
        window.on_update_clicked(move || {
            if !lock.active() {
                return;
            }
            let status = binding.borrow().update_status().clone();
            if !status.action_enabled() {
                return;
            }
            let started = if status == UpdateStatus::RestartRequired {
                let dir = match tempfile::Builder::new()
                    .prefix("restart-")
                    .tempdir_in(&state)
                {
                    Ok(dir) => dir,
                    Err(error) => {
                        eprintln!("saucefx: could not prepare restart: {error}");
                        binding.borrow_mut().set_update_status(UpdateStatus::Failed(
                            "Couldn't prepare to restart. Check that the state folder is writable."
                                .into(),
                        ));
                        if let Some(window) = window_weak.upgrade() {
                            binding.borrow().sync(&window);
                        }
                        return;
                    }
                };
                let (sender, receiver) = std::sync::mpsc::channel();
                *activation_token.borrow_mut() = Some(Box::new(move |token: String| {
                    let _ = sender.send(token);
                }));
                // Ask the compositor for a token to hand the replacement.
                // Without one the relaunched window appears but GNOME never
                // activates it, leaving buttons that look alive and do
                // nothing (issue #41). Failures here are benign: the
                // updater times out waiting and restarts without a token.
                if let Some(window) = window_weak.upgrade() {
                    use slint::winit_030::{
                        WinitWindowAccessor,
                        winit::platform::startup_notify::WindowExtStartupNotify,
                    };
                    let _ = window
                        .window()
                        .with_winit_window(|native| native.request_activation_token());
                }
                let started = updates
                    .borrow_mut()
                    .restart_with_token(receiver, dir.path().join("mapped"));
                if started {
                    *pending_ack.borrow_mut() = Some(dir);
                } else {
                    activation_token.borrow_mut().take();
                }
                started
            } else {
                updates.borrow_mut().start()
            };
            if started {
                timer.restart();
                binding
                    .borrow_mut()
                    .set_update_status(UpdateStatus::Checking);
                if let Some(window) = window_weak.upgrade() {
                    binding.borrow().sync(&window);
                }
            }
        });
    }
    let dialog = Rc::new(RefCell::new(picker::Dialog::default()));
    {
        let timer = Rc::downgrade(&update_timer);
        let updates = Rc::clone(&updates);
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let window = window.as_weak();
        let lock = Rc::clone(&lock);
        let pending_ack = Rc::clone(&pending_ack);
        let handshake = Rc::clone(&handshake);
        let last_written = Rc::clone(&last_written);
        let dialog = Rc::clone(&dialog);
        update_timer.start(TimerMode::Repeated, Duration::from_millis(100), move || {
            // Restart handshake (issue #41): once a replacement was
            // spawned, this window is the activation token's origin
            // surface and mutter refuses a token whose origin was
            // destroyed (mutter#3811). Keep it alive until the
            // replacement acknowledges that its window mapped — bounded
            // by RESTART_ACK_TIMEOUT, after which the old behaviour
            // resumes, so a replacement that crashed before mapping
            // cannot strand this instance.
            let handshake_state = handshake.borrow_mut().take();
            if let Some((dir, deadline)) = handshake_state {
                let decision = restart::poll_wait(
                    Instant::now(),
                    deadline,
                    restart::probe_ack(&dir.path().join("mapped")),
                );
                if decision == restart::WaitDecision::Wait {
                    *handshake.borrow_mut() = Some((dir, deadline));
                } else {
                    let _ = slint::quit_event_loop();
                }
                return;
            }
            loop {
                let event = updates.borrow_mut().poll();
                match event {
                    Some(updater::Event::Status(status)) => {
                        if !status.busy() {
                            pending_ack.borrow_mut().take();
                            if let Some(timer) = timer.upgrade() {
                                timer.stop();
                            }
                        }
                        binding.borrow_mut().set_update_status(status);
                        if let Some(window) = window.upgrade() {
                            binding.borrow().sync(&window);
                        }
                    }
                    Some(updater::Event::RestartLaunched) => {
                        dialog.borrow_mut().cancel();
                        save_state(
                            &binding,
                            &engine.borrow(),
                            &state,
                            &factory_dir,
                            &last_written,
                            SaveMode::Immediate,
                        );
                        engine.borrow_mut().stop();
                        // The replacement reserved the next claim before
                        // asking us to retire. Keep the activation token's
                        // origin window alive until it maps (issue #41).
                        lock.release();
                        if let Some(dir) = pending_ack.borrow_mut().take() {
                            *handshake.borrow_mut() =
                                Some((dir, Instant::now() + RESTART_ACK_TIMEOUT));
                        } else {
                            let _ = slint::quit_event_loop();
                        }
                        break;
                    }
                    None => break,
                }
            }
        });
        update_timer.stop();
    }

    // Settings -> Quit SauceFX: save, stop the engine, end the process.
    {
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let quit_last = Rc::clone(&last_written);
        let lock = Rc::clone(&lock);
        let dialog = Rc::clone(&dialog);
        window.on_quit_clicked(move || {
            if !lock.cancel_restart() {
                return;
            }
            pending_ack.borrow_mut().take();
            if !lock.active() {
                // The replacement now owns persistence and the engine.
                let _ = slint::quit_event_loop();
                return;
            }
            dialog.borrow_mut().cancel();
            save_state(
                &binding,
                &engine.borrow(),
                &state,
                &factory_dir,
                &quit_last,
                SaveMode::Immediate,
            );
            engine.borrow_mut().stop();
            let _ = slint::quit_event_loop();
        });
    }

    // The window manager's close (titlebar X, Alt+F4, GNOME Close) hides the
    // session to the background and keeps the EQ running: closing the visible
    // window must never silently stop a system-wide processor. Quitting is
    // explicit — the in-app Quit, the launcher's Quit action, or `--quit`.
    // Relaunching re-shows this hidden window through the show-request
    // marker, exactly like the in-app X path.
    {
        let weak = window.as_weak();
        let binding = Rc::clone(&binding);
        window.window().on_close_requested(move || {
            if let Some(window) = weak.upgrade() {
                UiBinding::prepare_to_hide(&window);
                binding.borrow_mut().clear_spectrum();
            }
            slint::CloseRequestResponse::HideWindow
        });
    }

    // Save dialog -> confirm: the engine writes the live state as
    // <name>.fac into the user preset directory (sanitized, never
    // overwriting an existing file or display name), the library is
    // rescanned, the saved preset is selected and both layers close —
    // the reference webSavePreset/writeCustomPreset semantics.
    {
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let factory_dir = factory_dir.clone();
        let state = state.clone();
        let last_written = Rc::clone(&last_written);
        let lock = Rc::clone(&lock);
        let weak = window.as_weak();
        window.on_save_confirmed(move || {
            if !lock.active() {
                return;
            }
            let Some(window) = weak.upgrade() else {
                return;
            };
            let save = || -> Result<(String, PathBuf), String> {
                let name = presets::sanitized_preset_name(binding.borrow().save_name());
                if name.is_empty() {
                    return Err("Enter a valid preset name.".into());
                }
                let labels = binding.borrow().preset_labels();
                let folder = user_preset_dir();
                let unique = presets::unique_custom_preset_name(&name, &folder, &labels);
                std::fs::create_dir_all(&folder)
                    .map_err(|_| "Could not create the preset folder.")?;
                let target = picker::SaveTarget::new_preset(folder.join(format!("{unique}.fac")))
                    .write(|name, dir| engine.borrow().save_preset(name, dir))?;
                Ok((unique, target))
            };
            let (unique, target) = match save() {
                Ok(saved) => saved,
                Err(err) => {
                    binding.borrow_mut().show_toast(&err);
                    binding.borrow().sync(&window);
                    return;
                }
            };
            let factory = presets::scan(&factory_dir, &user_preset_dir());
            binding
                .borrow_mut()
                .apply_saved_preset(&unique, &target.to_string_lossy(), factory);
            binding.borrow().sync(&window);
            save_state(
                &binding,
                &engine.borrow(),
                &state,
                &factory_dir,
                &last_written,
                SaveMode::Immediate,
            );
        });
    }

    // Choosing a file can take arbitrarily long. Keep launcher requests,
    // restart handling and the UI alive while the chooser owns the dialog.
    let dialog_timer = Rc::new(Timer::default());
    for save in [false, true] {
        let timer = Rc::clone(&dialog_timer);
        let binding = Rc::clone(&binding);
        let lock = Rc::clone(&lock);
        let dialog = Rc::clone(&dialog);
        let weak = window.as_weak();
        let open = move || {
            if !lock.active() {
                return;
            }
            let start = if save {
                presets::export_suggested_file(
                    &binding.borrow().selected_preset_label(),
                    &home_dir(),
                )
            } else if user_preset_dir().is_dir() {
                user_preset_dir()
            } else {
                home_dir()
            };
            if let Err(err) = dialog.borrow_mut().start(start, save) {
                binding.borrow_mut().show_toast(&err);
                if let Some(window) = weak.upgrade() {
                    binding.borrow().sync(&window);
                }
            } else {
                timer.restart();
            }
        };
        if save {
            window.on_export_clicked(open);
        } else {
            window.on_import_clicked(open);
        }
    }
    {
        let timer = Rc::downgrade(&dialog_timer);
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let factory_dir = factory_dir.clone();
        let state = state.clone();
        let last_written = Rc::clone(&last_written);
        let lock = Rc::clone(&lock);
        let weak = window.as_weak();
        dialog_timer.start(TimerMode::Repeated, Duration::from_millis(100), move || {
            let (Some(window), Some(timer)) = (weak.upgrade(), timer.upgrade()) else {
                return;
            };
            if !lock.active() || !window.window().is_visible() {
                timer.stop();
                dialog.borrow_mut().cancel();
                return;
            }
            let Some(selection) = dialog.borrow_mut().poll() else {
                return;
            };
            timer.stop();
            let message = match selection {
                Err(error) => error,
                Ok(picker::Selection::Cancelled) => return,
                Ok(picker::Selection::Export(target)) => {
                    match target.write(|name, dir| engine.borrow().save_preset(name, dir)) {
                        Ok(path) => presets::export_message(&path, true),
                        Err(error) => error,
                    }
                }
                Ok(picker::Selection::Import(files)) => {
                    let labels = binding.borrow().preset_labels();
                    let outcome = presets::import_preset_files(&files, &user_preset_dir(), &labels);
                    let mut message = presets::import_outcome_message(&outcome);
                    if let Some(last) = outcome.last.as_deref() {
                        let fixtures = presets::scan(&factory_dir, &user_preset_dir());
                        binding.borrow_mut().install_presets(fixtures);
                        let index = binding
                            .borrow()
                            .find_preset_by_path(&last.to_string_lossy());
                        if !index.is_some_and(|i| binding.borrow_mut().load_imported_preset(i)) {
                            message.push_str(" The last preset could not be loaded.");
                        }
                        save_state(
                            &binding,
                            &engine.borrow(),
                            &state,
                            &factory_dir,
                            &last_written,
                            SaveMode::Immediate,
                        );
                    }
                    message
                }
            };
            binding.borrow_mut().show_toast(&message);
            binding.borrow().sync(&window);
        });
        dialog_timer.stop();
    }

    // The autostart toggle registers/unregisters the XDG entry immediately,
    // reverting the switch and warning when the registration fails — the
    // reference applyAutostartSetting flow ("Could not update the login
    // item.").
    {
        let binding = Rc::clone(&binding);
        let window_weak = window.as_weak();
        let file = autostart::autostart_file(&config_dir());
        let lock = Rc::clone(&lock);
        let engine = Rc::clone(&engine);
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let last_written = Rc::clone(&last_written);
        window.on_autostart_changed(move |enabled| {
            if !lock.active() || enabled == binding.borrow().autostart() {
                return;
            }
            let persist = |enabled| {
                binding.borrow_mut().set_autostart(enabled);
                save_state(
                    &binding,
                    &engine.borrow(),
                    &state,
                    &factory_dir,
                    &last_written,
                    SaveMode::Immediate,
                );
                last_written.borrow().settings_saved()
            };
            if !autostart::toggle(enabled, &file, &data_dir(), persist) {
                binding
                    .borrow_mut()
                    .show_toast("Could not update the login item.");
            }
            if let Some(window) = window_weak.upgrade() {
                binding.borrow().sync(&window);
            }
        });
    }

    {
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let trace = std::env::var_os("SAUCEFX_TRACE_SPECTRUM").is_some();
        if trace {
            eprintln!("saucefx: spectrum trace ready");
        }
        let mut idle_synced = false;
        let playback = Rc::clone(&engine);
        visualizer::install(
            &window,
            move || playback.borrow().spectrum_active(),
            move |window, fresh| {
                let bands = engine.borrow().spectrum();
                if trace {
                    eprintln!("saucefx: spectrum sample");
                }
                let now = now_ms();
                let mut binding = binding.borrow_mut();
                let bars = binding.spectrum_bars();
                let cadence = visualizer::frame_cadence(&bands, &bars, binding.spectrum_alpha(now));
                let bands_live = bands.iter().any(|band| *band != 0.0);
                let bars_live = bars.iter().any(|bar| *bar != 0.0);
                if bands_live || bars_live {
                    if fresh {
                        binding.clear_spectrum();
                    }
                    binding.push_spectrum(&bands, now);
                    binding.sync_spectrum(window, now);
                    idle_synced = false;
                } else if cadence == visualizer::Cadence::Active {
                    // Bars are empty but the activity highlight is still inside
                    // its 1200 ms window. Stay on the 50 ms cadence until the
                    // highlight expires without sending more empty rows.
                    idle_synced = false;
                } else if !idle_synced {
                    // One final sync paints the alpha at its idle floor; the idle
                    // poll then skips both the binding update and the sync.
                    binding.sync_spectrum(window, now);
                    idle_synced = true;
                }
                cadence
            },
            Rc::clone(&activation_token),
            focus.clone(),
        );
    }
    prepare_visible_window(&window, auto_start_launch);

    // Restart input recovery (issue #41): the updater-spawned replacement
    // window can come up rendering but receiving no input — the 0.3.11 field
    // report shows the window visible and drawing with every click dead, and
    // the compositor journal shows the cure: the next show request recreated
    // the native winit window (a second `renderer=` line) and input worked
    // instantly. Do that cure automatically: after the old instance has
    // exited (it leaves within RESTART_ACK_TIMEOUT of this map), hide and
    // re-show once so Slint builds a fresh native window on a clean
    // compositor surface state. Slint keeps all property state on the
    // logical window across the recreate; the visualizer's Destroyed arm
    // resets its per-native-window caches.
    if std::env::args_os().any(|arg| arg == "--restart-wait") {
        let window = window.as_weak();
        let lock = Rc::clone(&lock);
        Timer::single_shot(RESTART_ACK_TIMEOUT + Duration::from_secs(2), move || {
            use slint::winit_030::WinitWindowAccessor;
            let Some(window) = window.upgrade() else {
                return;
            };
            let handle = window.window();
            // Mapping a new surface can itself take focus, even without
            // focus_window(). Leave another app or a file picker in front.
            if !lock.active()
                || focus.switched_away()
                || !handle.is_visible()
                || handle.is_minimized()
                || handle.with_winit_window(|w| w.is_minimized()).flatten() == Some(true)
            {
                return;
            }
            UiBinding::prepare_to_hide(&window);
            if let Err(e) = handle.hide().and_then(|_| window.show()) {
                eprintln!("saucefx: could not remap the restart window: {e}");
                return;
            }
            eprintln!("saucefx: restart window re-mapped (issue #41 input recovery)");
            prepare_visible_window(&window, true);
        });
    }

    // Open and Quit have priority on every tick. Check the two slower
    // deadlines here too, so neither causes a separate wakeup at idle.
    let weak = window.as_weak();
    let mut schedule = SessionSchedule::new(Instant::now());
    let timer = LauncherEvents::start_timer(launcher, move || {
        use std::ops::ControlFlow::{Break, Continue};
        if lock.quitting() {
            return Break(());
        }
        if shutdown_requested(&lock) {
            // A signal sent to the retiring process is local to it.
            // Only an explicit Quit should also close its replacement.
            if !lock.active() {
                let _ = slint::quit_event_loop();
            } else if let Some(window) = weak.upgrade() {
                window.invoke_quit_clicked();
            }
            return Break(());
        }
        if !lock.active() {
            return Continue(());
        }
        let now = Instant::now();
        if let Some(window) = weak.upgrade() {
            let opened = lock.consume_show()
                && match window.show() {
                    Ok(()) => {
                        prepare_visible_window(&window, true);
                        eprintln!("saucefx: handled show request");
                        true
                    }
                    Err(e) => {
                        eprintln!("saucefx: could not re-show the window: {e}");
                        false
                    }
                };
            if schedule.refresh_due(now, window.window().is_visible(), opened) {
                let changed = refresh_outputs(&mut binding.borrow_mut(), &mut engine.borrow_mut());
                if opened || changed {
                    binding.borrow().sync(&window);
                }
            }
        }
        // An edit just before Close still needs saving. Failed writes keep
        // retrying while hidden and unchanged files are never rewritten.
        if schedule.save_due(now) {
            save_state(
                &binding,
                &engine.borrow(),
                &state,
                &factory_dir,
                &last_written,
                SaveMode::Periodic(now),
            );
        }
        Continue(())
    });
    Some(RunningUi { window, timer })
}

/// The boot-phase state owner (audit-036 #1 review): one `Cell` decides
/// which card is up. Every transition goes through [`set_boot_phase`], and
/// the Try-again handler only acts from `Failed`, switching synchronously
/// to `Waiting` — which hides the card's buttons, so duplicate activation
/// is impossible.
#[derive(Clone, Copy, PartialEq)]
enum BootPhase {
    /// Visible waiting card while the audio worker is starting.
    Waiting,
    /// Budget spent: the failure card with the Try again / Quit actions.
    Failed,
    /// Engine up: the window is the working session.
    Running,
}

/// Write one boot phase to the window: the overlay variant and the caption
/// the desktop shell (and the startup regression tests) read.
fn set_boot_phase(window: &AppWindow, phase: BootPhase) {
    match phase {
        BootPhase::Waiting => {
            window.set_boot_waiting(true);
            window.set_boot_failed(false);
            window.set_window_caption(BOOT_WAITING_CAPTION.into());
        }
        BootPhase::Failed => {
            window.set_boot_waiting(false);
            window.set_boot_failed(true);
            window.set_window_caption(BOOT_FAILED_CAPTION.into());
        }
        BootPhase::Running => {
            window.set_boot_waiting(false);
            window.set_boot_failed(false);
            window.set_window_caption("SauceFX".into());
        }
    }
}

fn boot_window() -> Result<AppWindow, slint::PlatformError> {
    let window = create_window()?;
    set_boot_phase(&window, BootPhase::Waiting);
    window.show()?;
    prepare_visible_window(&window, true);
    Ok(window)
}

/// Keep the activation token's origin window alive until the replacement
/// maps (issue #41). Audio can become ready before an X11 MapRequest is
/// granted, so this must outlive the boot timer without delaying the mixer.
fn acknowledge_restart(window: slint::Weak<AppWindow>, path: PathBuf, deadline: Instant) {
    use slint::winit_030::WinitWindowAccessor;
    Timer::single_shot(Duration::from_millis(200), move || {
        let Some(ui) = window.upgrade() else {
            return;
        };
        if Instant::now() >= deadline {
            return;
        }
        let handle = ui.window();
        // Wayland provides no visibility query. Retain the first-tick
        // fallback there, but only once the native window exists.
        let visible = handle.is_visible()
            && handle.with_winit_window(|w| w.is_visible() != Some(false)) == Some(true);
        match restart::should_ack(Instant::now(), deadline, visible) {
            restart::AckAction::Write => {
                // A cancelled restart may already have removed the directory.
                let _ = std::fs::File::create_new(path);
            }
            restart::AckAction::Retry => acknowledge_restart(window, path, deadline),
            restart::AckAction::Stop => {}
        }
    });
}

/// A visible launch and an Open during login use the same waiting card.
/// The startup worker is joined on completion or cancelled on any exit.
fn run_boot_phase(
    window: AppWindow,
    startup: fxpw::Startup,
    state: PathBuf,
    factory_dir: PathBuf,
    lock: Rc<single_instance::Instance>,
) {
    // Closing the boot window ends the process: no engine is running yet,
    // so there is nothing to hide-to-background for.
    window.window().on_close_requested(|| {
        let _ = slint::quit_event_loop();
        slint::CloseRequestResponse::HideWindow
    });
    let phase = Rc::new(Cell::new(BootPhase::Waiting));
    let focus = visualizer::WindowFocus::default();
    focus.watch_boot(&window);
    let startup = Rc::new(RefCell::new(startup));
    let ui_slot: Rc<RefCell<Option<RunningUi>>> = Rc::new(RefCell::new(None));
    window.on_boot_quit_clicked(|| {
        let _ = slint::quit_event_loop();
    });
    {
        let weak = window.as_weak();
        let phase = Rc::clone(&phase);
        let startup = Rc::downgrade(&startup);
        window.on_boot_retry_clicked(move || {
            if phase.get() != BootPhase::Failed {
                return;
            }
            let (Some(window), Some(startup)) = (weak.upgrade(), startup.upgrade()) else {
                return;
            };
            phase.set(BootPhase::Waiting);
            set_boot_phase(&window, BootPhase::Waiting);
            *startup.borrow_mut() = fxpw::Startup::new();
        });
    }
    if let Some(path) =
        restart::ack_path_from_env_value(std::env::var_os(restart::ACK_PATH_ENV).as_deref())
            .and_then(|path| confined_restart_path(path.as_os_str(), &state))
    {
        acknowledge_restart(
            window.as_weak(),
            path,
            restart::deadline(Instant::now(), RESTART_ACK_TIMEOUT),
        );
    }
    // Second-launch markers while booting: a Quit request ends the process
    // (nothing to save or stop before the engine exists) and an Open raises
    // the already-visible boot window. Once the session owns the window the
    // markers belong to run_ui's restore timer.
    let boot_timer = Rc::new(Timer::default());
    {
        let phase = Rc::clone(&phase);
        let window = window.as_weak();
        let lock = Rc::clone(&lock);
        let timer = Rc::downgrade(&boot_timer);
        let ui_slot = Rc::clone(&ui_slot);
        let startup = Rc::downgrade(&startup);
        boot_timer.start(TimerMode::Repeated, Duration::from_millis(200), move || {
            if phase.get() == BootPhase::Running {
                return;
            }
            if shutdown_requested(&lock) {
                lock.cancel_restart();
                let _ = slint::quit_event_loop();
                return;
            }
            if lock.consume_show()
                && let Some(window) = window.upgrade()
            {
                // The boot wait must survive a failed re-show; the engine
                // has not started yet, but the retry budget should not be
                // abandoned over a mapping hiccup either.
                if let Err(e) = window.show() {
                    eprintln!("saucefx: could not re-show the waiting window: {e}");
                } else {
                    prepare_visible_window(&window, true);
                }
            }
            if phase.get() != BootPhase::Waiting {
                return;
            }
            let (Some(window), Some(startup)) = (window.upgrade(), startup.upgrade()) else {
                return;
            };
            let Some(result) = startup.borrow_mut().poll() else {
                return;
            };
            match result {
                Err(error) => {
                    window.set_boot_error(error.into());
                    phase.set(BootPhase::Failed);
                    set_boot_phase(&window, BootPhase::Failed);
                }
                Ok(engine) => {
                    phase.set(BootPhase::Running);
                    set_boot_phase(&window, BootPhase::Running);
                    if let Some(timer) = timer.upgrade() {
                        timer.stop();
                    }
                    *ui_slot.borrow_mut() = run_ui(
                        engine,
                        state.clone(),
                        factory_dir.clone(),
                        false,
                        Some((window, focus.clone())),
                        Rc::clone(&lock),
                    );
                }
            }
        });
    }
    if let Err(e) = slint::run_event_loop_until_quit() {
        eprintln!("saucefx: the window event loop ended: {e}");
    }
    // Keep ownership of the app lock until startup and its sink are gone.
    drop(startup);
    drop(boot_timer);
    drop(ui_slot);
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;
    use std::os::unix::fs::{DirBuilderExt, MetadataExt, PermissionsExt};

    /// Create a unique temporary directory for testing and return its path.
    fn temp_test_dir(prefix: &str) -> PathBuf {
        use std::sync::atomic::{AtomicU32, Ordering};
        static COUNTER: AtomicU32 = AtomicU32::new(0);
        let id = COUNTER.fetch_add(1, Ordering::SeqCst);
        let mut path = std::env::temp_dir();
        path.push(format!("{}-{}-{}", prefix, std::process::id(), id));
        let _ = fs::remove_dir_all(&path);
        path
    }

    #[test]
    fn ensure_private_tree_creates_missing_tree_with_0700() {
        let base = temp_test_dir("saucefx-test-create");
        // ensure_private_tree should create the full tree.
        ensure_private_tree(&base).expect("fresh tree should be created");
        // Verify the tree exists with mode 0700.
        let mut dir = base.clone();
        for part in [".local", "state", "saucefx"] {
            dir.push(part);
            let metadata = fs::symlink_metadata(&dir).unwrap();
            assert!(metadata.is_dir(), "{} should be a directory", dir.display());
            assert_eq!(
                metadata.permissions().mode() & 0o777,
                0o700,
                "{} should have mode 0700",
                dir.display()
            );
        }
        // Clean up.
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn ensure_private_tree_rejects_symlinked_component() {
        let base = temp_test_dir("saucefx-test-symlink");
        // Create the base with a symlinked .local component.
        fs::create_dir_all(&base).unwrap();
        let real_local = base.with_file_name("real_local");
        fs::create_dir_all(&real_local).unwrap();
        fs::set_permissions(&real_local, fs::Permissions::from_mode(0o700)).unwrap();
        std::os::unix::fs::symlink(&real_local, base.join(".local")).unwrap();
        // ensure_private_tree should reject the symlink.
        let result = ensure_private_tree(&base);
        assert!(result.is_err(), "symlinked .local should be rejected");
        // Clean up.
        let _ = fs::remove_dir_all(&base);
        let _ = fs::remove_dir_all(&real_local);
    }

    #[test]
    fn ensure_private_tree_rejects_wrong_owner_component() {
        // This test can only run as a non-root user (chown requires privilege).
        let euid = unsafe { libc::geteuid() };
        if euid == 0 {
            // Running as root: explicitly skip with a loud note.
            eprintln!("WARNING: wrong-owner test skipped because running as root (uid 0)");
            return;
        }

        let base = temp_test_dir("saucefx-test-owner");
        // Create the tree, then change ownership of .local to another uid.
        ensure_private_tree(&base).expect("fresh tree should be created");

        // Try to change ownership (will fail if not root or not our uid).
        let local = base.join(".local");
        let chown_result = std::os::unix::fs::chown(&local, Some(65534), None);

        if chown_result.is_err() {
            // chown failed (likely EPERM): explicitly note the skip.
            eprintln!(
                "WARNING: wrong-owner test skipped because chown failed (insufficient privilege)"
            );
            let _ = fs::remove_dir_all(&base);
            return;
        }

        // Ownership changed: ensure_private_tree should now reject.
        let metadata = fs::symlink_metadata(&local).unwrap();
        assert_ne!(
            metadata.uid(),
            unsafe { libc::getuid() },
            "chown did not change ownership as expected"
        );

        let result = ensure_private_tree(&base);
        assert!(result.is_err(), "wrong-owner .local should be rejected");

        // Clean up.
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn ensure_private_tree_rejects_non_0700_component() {
        let base = temp_test_dir("saucefx-test-mode");
        // Create the tree, then change .local to mode 0755.
        ensure_private_tree(&base).expect("fresh tree should be created");
        let local = base.join(".local");
        fs::set_permissions(&local, fs::Permissions::from_mode(0o755)).unwrap();
        // ensure_private_tree should now reject.
        let result = ensure_private_tree(&base);
        assert!(result.is_err(), "0755 .local should be rejected");
        // Clean up.
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn ensure_private_home_returns_none_when_home_is_set() {
        // The gating predicate is the whole fallback decision: ensure_private_home
        // returns None when the predicate is true. Test the pure predicate
        // directly so both branches are covered without mutating process-global HOME.
        let set = Some(OsStr::new("/home/tester"));
        assert!(
            home_is_set_and_nonempty(set),
            "HOME set and non-empty: fallback must not be used"
        );

        let empty = Some(OsStr::new(""));
        assert!(
            !home_is_set_and_nonempty(empty),
            "HOME set but empty: fallback must be used"
        );

        assert!(
            !home_is_set_and_nonempty(None),
            "HOME unset: fallback must be used"
        );
    }

    #[test]
    fn validated_root_rejects_lexical_traversal() {
        // A `..` path that lexically starts with an install root must be
        // rejected, exactly as confined_restart_path rejects dot components.
        assert_eq!(
            validated_root_from(Some(std::ffi::OsStr::new(
                "/usr/share/saucefx/../../etc/attacker/presets/Factsoft"
            ))),
            None
        );
        assert_eq!(
            validated_root_from(Some(std::ffi::OsStr::new("/usr/share/saucefx/presets/."))),
            None
        );
        // A plain legit path under an install root still passes.
        assert_eq!(
            validated_root_from(Some(std::ffi::OsStr::new("/usr/share/saucefx/presets"))),
            Some(PathBuf::from("/usr/share/saucefx/presets"))
        );
        assert_eq!(
            validated_root_from(Some(std::ffi::OsStr::new("relative/presets"))),
            None
        );
        assert_eq!(validated_root_from(None), None);
    }
}
