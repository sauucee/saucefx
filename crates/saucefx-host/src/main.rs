//! The real SauceFX host: the Slint interface bound to the live
//! DfxDsp/PipeWire engine through fxpw, with the same on-disk contracts as
//! the JUCE app (settings.txt, preset-session.txt, .fac library dirs).

mod autostart;
mod fxpw;
mod paths;
mod picker;
mod portal_picker;
mod presets;
mod single_instance;
mod updater;
mod visualizer;

use std::cell::{Cell, RefCell};
use std::path::{Path, PathBuf};
use std::rc::Rc;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use saucefx_core::session::{PresetSession, SESSION_MAX_BANDS, encode_session, parse_session};
use saucefx_core::settings::{GuiSettings, ThemeMode, encode_settings, parse_settings};
use saucefx_core::state::BAND_COUNT;
use saucefx_core::updates::UpdateStatus;
use saucefx_ui::AppWindow;
use saucefx_ui::binding::{MenuRow, UiBinding};
use slint::{ComponentHandle, Timer, TimerMode};

const OUTPUT_INTERVAL_MS: u64 = 1000;
const SAVE_INTERVAL_MS: u64 = 2000;

/// Boot-phase window captions (audit-036 #1): the user sees what the window
/// is doing while the audio stack lags, the desktop shell carries the state,
/// and the startup regression tests read the phase from the title.
const BOOT_WAITING_CAPTION: &str = "SauceFX — waiting for audio";
const BOOT_FAILED_CAPTION: &str = "SauceFX — audio unavailable";

/// Yield between showing the boot window and the first engine attempt so
/// the waiting card is painted before `fxpw_start` can block the UI thread
/// (audit-036 #3).
const BOOT_FIRST_PAINT_DELAY: Duration = Duration::from_millis(250);

/// How long the old instance lingers after the portal confirmed the
/// replacement started, waiting for the replacement's map ack (issue
/// #41). Bounded: when it expires the old instance exits exactly as
/// before, so a replacement that crashes before mapping cannot strand it.
const RESTART_ACK_TIMEOUT: Duration = Duration::from_secs(8);

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis() as u64)
        .unwrap_or(0)
}

fn home_dir() -> PathBuf {
    std::env::var("HOME")
        .ok()
        .filter(|home| !home.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("/tmp"))
}

fn state_dir() -> PathBuf {
    paths::app_dir(
        &home_dir(),
        std::env::var("XDG_STATE_HOME").ok().as_deref(),
        ".local/state",
    )
}

fn data_dir() -> PathBuf {
    paths::app_dir(
        &home_dir(),
        std::env::var("XDG_DATA_HOME").ok().as_deref(),
        ".local/share",
    )
}

fn user_preset_dir() -> PathBuf {
    data_dir().join("presets")
}

/// Match the previous host's autostart path, including Flatpak's host-side
/// ~/.config/autostart exception.
fn config_dir() -> PathBuf {
    paths::config_dir(
        &home_dir(),
        std::env::var("XDG_CONFIG_HOME").ok().as_deref(),
        std::env::var_os("FLATPAK_ID").is_some(),
    )
}

/// Resolve the factory library using the launch override and executable path.
fn preset_library_dir() -> PathBuf {
    let root = std::env::var("SAUCEFX_ROOT").ok().map(PathBuf::from);
    let exe = std::fs::read_link("/proc/self/exe").ok();
    presets::library_dir(root.as_deref(), exe.as_deref())
}

fn read_file(path: &Path) -> Option<String> {
    std::fs::read_to_string(path).ok()
}

/// Output menu rows from the engine. Row 1 is Automatic; an empty device
/// name routes automatically. Device and port together identify an output.
fn output_rows(entries: Vec<fxpw::OutputEntry>) -> Vec<MenuRow> {
    let entries = fxpw::listable_outputs(&entries);
    // The reference output menu: WITH SAUCEFX EFFECTS (automatic + devices),
    // WITHOUT EFFECTS (direct playback), matching webSetOutput's ids.
    let mut rows = vec![MenuRow::group("WITH SAUCEFX EFFECTS")];
    rows.push(MenuRow::output(
        "Automatic",
        "Chooses a connected headset or speakers",
        "",
        "",
        true,
    ));
    for entry in entries {
        let label = if entry.port_description.is_empty() {
            entry.description.clone()
        } else {
            entry.port_description.clone()
        };
        let label = if label.is_empty() {
            entry.device.clone()
        } else {
            label
        };
        rows.push(MenuRow::output(
            &label,
            &entry.description,
            &entry.device,
            &entry.port,
            entry.available,
        ));
    }
    rows.push(MenuRow::group("WITHOUT EFFECTS"));
    rows.push(MenuRow::direct());
    rows
}

/// Restore the live session (selected preset + unsaved tweaks + power).
/// Returns false when no usable session exists (first launch).
fn restore_session(binding: &Rc<RefCell<UiBinding>>, state_dir: &Path) -> bool {
    let Some(text) = read_file(&state_dir.join("preset-session.txt")) else {
        return false;
    };
    let Ok(session) = parse_session(&text) else {
        return false;
    };
    let index = binding
        .borrow()
        .find_preset_by_path(&session.preset_path)
        .or_else(|| {
            session
                .factory_preset_basename()
                .and_then(|basename| binding.borrow().find_preset_by_basename(basename))
        });
    if let Some(index) = index {
        binding.borrow_mut().choose_preset(index);
    }
    let mut ui = binding.borrow_mut();
    if !ui.restore_live_values(&session.effects, &session.eq_gains) {
        return false;
    }
    if session.power != ui.power() {
        ui.toggle_power();
    }
    true
}

/// State files are rewritten in place every few seconds; an in-place write
/// would leave a truncated file behind a crash or power loss, and the next
/// start would silently fall back to the Default preset. Write to a sibling
/// temp file and rename it over the target, so a reader sees either the old
/// complete file or the new complete one.
fn write_state_file(path: &Path, text: &str) -> bool {
    let dir = path.parent().unwrap_or_else(|| Path::new("."));
    let written = tempfile::NamedTempFile::new_in(dir).and_then(|tmp| {
        use std::io::Write as _;
        tmp.as_file().write_all(text.as_bytes())?;
        tmp.persist(path).map(|_| ()).map_err(|e| e.error)
    });
    match written {
        Ok(()) => true,
        Err(e) => {
            eprintln!("saucefx: could not write {}: {e}", path.display());
            false
        }
    }
}

/// Write settings.txt and preset-session.txt when their content changed.
fn save_state(
    binding: &Rc<RefCell<UiBinding>>,
    engine: &fxpw::FxpwEngine,
    state_dir: &Path,
    factory_dir: &Path,
    last_written: &RefCell<(String, String)>,
) {
    let binding = binding.borrow();
    let output = binding.state().output();
    let gui = GuiSettings {
        theme: binding.theme(),
        custom_accent: binding.custom_accent(),
        accent: binding.display_accent(),
        // The swatch belongs to the default accent: in custom mode the hex
        // is the whole story and the key is left out (settings.rs).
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
    // settings.txt and preset-session.txt are independent state: a failure to
    // encode one must not block the other's write. encode_session fails on a
    // preset path containing a line break (the scanner admits such file names)
    // or an engine reporting no EQ bands; bailing out of the whole save there
    // used to drop every settings write — theme, accent, autostart, output
    // preference — for as long as the unencodable selection persisted.
    if let Ok(settings_text) = encode_settings(&gui) {
        let mut last = last_written.borrow_mut();
        if last.0 != settings_text
            && write_state_file(&state_dir.join("settings.txt"), &settings_text)
        {
            last.0 = settings_text;
        }
    }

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
    if let Ok(session_text) = encode_session(&session) {
        let mut last = last_written.borrow_mut();
        if last.1 != session_text
            && write_state_file(&state_dir.join("preset-session.txt"), &session_text)
        {
            last.1 = session_text;
        }
    }
}

/// Wait for the actual native window: before the event loop starts, Slint's
/// synchronous accessor returns None even immediately after show().
fn prepare_visible_window(window: &AppWindow, raise: bool) {
    use slint::winit_030::WinitWindowAccessor;
    let weak = window.as_weak();
    slint::spawn_local(async move {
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
            let screen = monitor.size().to_logical::<f32>(native.scale_factor());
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
        }
        native.request_redraw();
    })
    .expect("prepare the visible SauceFX window on the UI thread");
}

fn main() {
    // wcstombs in the C shim layer is locale-dependent; the legacy JUCE host
    // called setlocale(LC_CTYPE, "") for the same reason (Main.cpp:4929).
    // Without it, every wide-to-narrow conversion fails for non-ASCII paths
    // (homedir, preset names) under the default C locale.
    unsafe { libc::setlocale(libc::LC_CTYPE, b"\0".as_ptr().cast()) };
    let state = state_dir();
    let factory_dir = preset_library_dir();

    // Single instance: the first launch holds an flock on app.lock for the
    // process lifetime. A second launch drops a show.request marker and
    // leaves without starting a second engine/sink — silently when the
    // launch came from login autostart (Main.cpp's instance lock).
    if let Err(e) = std::fs::create_dir_all(&state) {
        eprintln!(
            "saucefx: cannot create the state directory {}: {e}",
            state.display()
        );
        std::process::exit(1);
    }
    let auto_start_launch = std::env::args().any(|arg| arg == "--autostart");
    let restart_launch = std::env::args().any(|arg| arg == "--restart-wait");
    let quit_launch = std::env::args().any(|arg| arg == "--quit");
    let lock = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .open(single_instance::lock_file(&state))
        .unwrap_or_else(|e| {
            eprintln!(
                "saucefx: cannot open {}: {e}",
                single_instance::lock_file(&state).display()
            );
            std::process::exit(1);
        });
    {
        let wait = if restart_launch {
            Duration::from_secs(15)
        } else {
            Duration::ZERO
        };
        if !single_instance::acquire(&lock, wait).expect("acquire the SauceFX process lock") {
            if quit_launch {
                if let Err(e) = single_instance::write_quit_request(&state) {
                    eprintln!(
                        "saucefx: cannot write {}: {e}",
                        single_instance::quit_request_file(&state).display()
                    );
                    std::process::exit(1);
                }
                return;
            }
            if !auto_start_launch {
                if !single_instance::write_show_request(&state) {
                    eprintln!(
                        "saucefx: could not write {}",
                        single_instance::show_request_file(&state).display()
                    );
                }
                eprintln!(
                    "saucefx: another SauceFX instance is running - asked it to show its window"
                );
                if std::env::var_os("SAUCEFX_TRACE_INPUT").is_some() {
                    eprintln!(
                        "saucefx: SAUCEFX_TRACE_INPUT is set but this launch deferred to the \
                         running instance and exits here, so no input trace is installed. \
                         Quit the running instance first (SauceFX tray icon -> Quit, or \
                         `flatpak run io.github.sauucee.SauceFX --quit`), then relaunch with \
                         SAUCEFX_TRACE_INPUT set."
                    );
                }
            } else {
                eprintln!("saucefx: autostart launch ignored; another instance is running");
            }
            std::process::exit(0);
        }
    }
    if quit_launch {
        return;
    } // No primary: Quit must never start an engine.
    single_instance::consume_quit_request(&state);
    // A stale show marker belongs to a previous session.
    let _ = std::fs::remove_file(single_instance::show_request_file(&state));
    // The lock file handle stays open for the process lifetime. The
    // restart handshake (issue #41) unlocks it early — the replacement
    // may start while this window, the activation token's origin
    // surface, is still mapped — so the session UI needs the handle:
    // share it as an Rc and pass it down to run_ui.
    let lock = Rc::new(lock);
    let settings = read_file(&state.join("settings.txt"))
        .map(|text| parse_settings(&text))
        .unwrap_or_default();

    // At login the session audio stack can lag the app by seconds, so the
    // start is retried within a budget instead of leaving a windowless
    // process behind (the boot failure reported while testing 0.3.3). A
    // deliberate Open must never spend that budget invisibly (audit-036
    // #1), and its window must be on screen before the first attempt can
    // block (audit-036 #3): a foreground launch goes straight to the boot
    // phase, which shows the window and spends the whole budget on the UI
    // thread. Only the headless login keeps the windowless first attempt.
    if !auto_start_launch {
        run_boot_phase(
            settings,
            state,
            factory_dir,
            0,
            String::new(),
            Rc::clone(&lock),
        );
    }
    let engine = match fxpw::FxpwEngine::start_cancellable(&state).map_err(|error| {
        eprintln!("saucefx: {error}; retrying the audio engine");
        error.to_string()
    }) {
        Ok(engine) => engine,
        Err(first_error) => {
            // Headless login: keep the windowless retry (the display is not
            // even connected at this point), but a second Open during the
            // wait is a user request to see a window, not for another
            // engine — abort the budget and hand over to the visible boot
            // phase with whatever is left of it.
            let attempts = Cell::new(1u32);
            let show_requested = Cell::new(false);
            // A desktop Quit during the windowless wait (audit-036 #2): the
            // helper already reported success to the shell, so the wait must
            // abort and the process must end instead of retrying for the
            // rest of the budget and leaving the marker behind.
            let quit_requested = Cell::new(false);
            // The failure card shows what actually broke last, not attempt
            // #1's stale message.
            let last_error = RefCell::new(first_error.clone());
            match fxpw::start_with_retry(
                || {
                    attempts.set(attempts.get() + 1);
                    fxpw::FxpwEngine::start_cancellable(&state).map_err(|error| {
                        eprintln!("saucefx: {error}; retrying the audio engine");
                        *last_error.borrow_mut() = error.clone();
                        error
                    })
                },
                // The first attempt above already spent one slot of the
                // budget; retry with exactly the remainder so the launch
                // cannot exceed ENGINE_START_MAX_ATTEMPTS attempts.
                fxpw::ENGINE_START_MAX_ATTEMPTS.saturating_sub(attempts.get()),
                &mut |delay| {
                    let deadline = Instant::now() + delay;
                    while Instant::now() < deadline {
                        if single_instance::consume_quit_request(&state) {
                            quit_requested.set(true);
                            return true;
                        }
                        if single_instance::consume_show_request(&state) {
                            show_requested.set(true);
                            return true;
                        }
                        std::thread::sleep(Duration::from_millis(100));
                    }
                    false
                },
            ) {
                Some(engine) => engine,
                None if quit_requested.get() => {
                    // Desktop Quit ended the windowless wait: every attempt
                    // failed, so no engine handle exists to stop and there
                    // is nothing to save. End cleanly (exit 0) without
                    // another attempt, a window, or a stale quit.request.
                    return;
                }
                None if show_requested.get() => {
                    run_boot_phase(
                        settings.clone(),
                        state,
                        factory_dir,
                        attempts.get(),
                        last_error.into_inner(),
                        Rc::clone(&lock),
                    );
                }
                None => {
                    // A Quit can land between the last wait poll and this
                    // wake-up, exactly like the Open below: honour it as a
                    // clean end instead of dying with a stale marker.
                    if single_instance::consume_quit_request(&state) {
                        return;
                    }
                    // The budget ran out with an Open still pending (the
                    // marker can land between the last attempt and this
                    // wake-up): a deliberate Open gets the visible boot
                    // phase instead of a silent exit.
                    if single_instance::consume_show_request(&state) {
                        run_boot_phase(
                            settings.clone(),
                            state,
                            factory_dir,
                            attempts.get(),
                            last_error.into_inner(),
                            Rc::clone(&lock),
                        );
                    }
                    eprintln!("saucefx: audio engine did not come up after retries");
                    std::process::exit(1);
                }
            }
        }
    };

    // Nothing above touches the window: the session UI (model, wiring,
    // timers, event loop) lives in run_ui so the visible boot phase can
    // enter it from its retry loop as well.
    let ui = run_ui(
        engine,
        &settings,
        state,
        factory_dir,
        auto_start_launch,
        None,
        Rc::clone(&lock),
    );
    if ui.is_none() {
        // The headless login wait was ended by a Quit request; the engine
        // is already stopped and no window was created.
        return;
    }
    // `ui` owns the window and the timers. Slint stops a timer when its
    // handle drops, so the value must outlive the event loop — it sits in
    // this frame until main returns.
    slint::run_event_loop_until_quit().expect("run the SauceFX event loop");
}

/// Everything the session UI keeps alive: the window and its timers. Slint
/// timers stop when dropped, so the owner must hold this until the event
/// loop ends.
struct RunningUi {
    #[allow(dead_code)] // held for the window's lifetime, never read
    window: AppWindow,
    #[allow(dead_code)] // held so the timers outlive the loop, never read
    timers: Vec<Timer>,
}

/// The whole session UI: model construction from the live engine, the real
/// window, its wiring and its timers. `window` passes an already-created
/// window (the visible boot phase reuses the one it showed while waiting);
/// None creates it here, which keeps the healthy startup flow identical to
/// the pre-boot-phase code. Returns None when the headless login wait was
/// ended by a Quit request (no window, engine already stopped); otherwise
/// the caller must keep the returned UI alive while the event loop runs.
fn run_ui(
    engine: Rc<RefCell<fxpw::FxpwEngine>>,
    settings: &GuiSettings,
    state: PathBuf,
    factory_dir: PathBuf,
    auto_start_launch: bool,
    window: Option<AppWindow>,
    lock: Rc<std::fs::File>,
) -> Option<RunningUi> {
    // Construct only the model here. On native Wayland even constructing a
    // hidden window can register a top-level window with the desktop shell.
    let binding = Rc::new(RefCell::new(UiBinding::new()));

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
        if !settings.custom_accent {
            if let Some(index) = settings.selected_accent {
                binding.choose_accent(index);
            }
        }
        binding.set_autostart(settings.autostart);
        binding.set_first_listen_hinted(settings.first_listen_hinted);
        let fixtures = presets::scan(&factory_dir, &user_preset_dir());
        // The scan keeps the factory flag per file; the catalog groups by it,
        // so user presets land under CUSTOM instead of FACTORY.
        let outputs = output_rows(engine.borrow().outputs());
        binding.install_catalog(fixtures, Vec::new(), outputs, 1);
    }
    // First launch (no usable session): new users start on the Default
    // preset like the reference, located by name — the scanned library's
    // row order is not fixed, so the catalog's default row index is not
    // reliably Default. Loading it here also keeps the engine from running
    // preset-less until the user picks one.
    if !restore_session(&binding, &state) {
        let default = binding.borrow().find_preset_by_basename("Default.fac");
        match default {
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
        let launch = autostart::resolve_launch(
            &std::env::current_exe().unwrap_or_else(|_| PathBuf::from("saucefx")),
            std::env::var("FLATPAK_ID").ok().as_deref(),
            std::env::var("APPIMAGE").ok().as_deref(),
            &data_dir(),
        );
        let entry = autostart::autostart_entry(&launch.0, &launch.1);
        let file = autostart::autostart_file(&config_dir());
        let existing = std::fs::read_to_string(&file).ok();
        let (enabled, write) = autostart::startup_plan(saved, existing.as_deref());
        if enabled != saved {
            binding.borrow_mut().set_autostart(enabled);
        }
        if write && !autostart::apply_autostart(enabled, &file, &entry) {
            // A transient write failure must not rewrite the saved
            // preference into settings.txt: the switch keeps the user's
            // choice and the next start retries the registration. The
            // toggle handler, by contrast, reflects the real outcome of
            // an explicit user action.
            binding
                .borrow_mut()
                .show_toast("Could not update the login item.");
        }
    }

    if auto_start_launch {
        save_state(
            &binding,
            &engine.borrow(),
            &state,
            &factory_dir,
            &RefCell::new((String::new(), String::new())),
        );
        if std::env::var_os("SAUCEFX_TRACE_SPECTRUM").is_some() {
            eprintln!("saucefx: login audio ready; no window created");
        }
        // The native audio worker already processes and follows devices. Do
        // not even connect to the display until the user's first Open request.
        loop {
            if single_instance::consume_quit_request(&state) {
                engine.borrow_mut().stop();
                return None;
            }
            if single_instance::consume_show_request(&state) {
                break;
            }
            std::thread::sleep(Duration::from_millis(200));
        }
    }
    let window = match window {
        Some(window) => window,
        None => AppWindow::new().expect("create the SauceFX window"),
    };
    slint::set_xdg_app_id("io.github.sauucee.SauceFX").expect("set desktop application identity");
    let binding = UiBinding::attach(&window, binding);
    let updates = Rc::new(RefCell::new(updater::Updater::new()));
    if std::env::var("FLATPAK_ID").as_deref() != Ok("io.github.sauucee.SauceFX") {
        binding
            .borrow_mut()
            .set_update_status(UpdateStatus::Unsupported);
    }
    binding.borrow().sync(&window);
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
    // Restart handshake (issue #41), UI-thread-only state shared between
    // the update click handler and the update timer: `pending_ack` holds
    // the ack path generated for the restart in flight; `handshake` the
    // armed (ack path, deadline) pair the timer polls. The replacement
    // writes the ack once its window maps, so this window — the
    // activation token's origin surface — outlives the token's validity
    // (mutter#3811). See RESTART_ACK_TIMEOUT and run_boot_phase's ack.
    let pending_ack: Rc<RefCell<Option<PathBuf>>> = Rc::new(RefCell::new(None));
    let handshake: Rc<RefCell<Option<(PathBuf, Instant)>>> = Rc::new(RefCell::new(None));
    {
        let updates = Rc::clone(&updates);
        let binding = Rc::clone(&binding);
        let activation_token = Rc::clone(&activation_token);
        let window_weak = window.as_weak();
        let state = state.clone();
        let pending_ack = Rc::clone(&pending_ack);
        window.on_update_clicked(move || {
            let status = binding.borrow().update_status().clone();
            if !status.action_enabled() {
                return;
            }
            let started = if status == UpdateStatus::RestartRequired {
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
                // The ack path must exist before the portal spawn — it
                // rides in the Spawn env the replacement inherits — so it
                // is generated here, not when RestartLaunched lands. The
                // pid + timestamp make it unique per restart: a stale ack
                // file from an earlier restart can never false-positive
                // (issue #41).
                let ack_path = state.join(format!(
                    "restart-ack-{}-{}.txt",
                    std::process::id(),
                    now_ms()
                ));
                let started = updates
                    .borrow_mut()
                    .restart_with_token(receiver, ack_path.clone());
                if started {
                    *pending_ack.borrow_mut() = Some(ack_path);
                }
                started
            } else {
                updates.borrow_mut().start()
            };
            if started {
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
    let update_timer = Timer::default();
    {
        let updates = Rc::clone(&updates);
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let window = window.as_weak();
        let lock = Rc::clone(&lock);
        let pending_ack = Rc::clone(&pending_ack);
        let handshake = Rc::clone(&handshake);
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
            if let Some((ack_path, deadline)) = handshake_state {
                if ack_path.exists() || Instant::now() >= deadline {
                    let _ = std::fs::remove_file(&ack_path);
                    let _ = slint::quit_event_loop();
                } else {
                    *handshake.borrow_mut() = Some((ack_path, deadline));
                }
                return;
            }
            loop {
                let event = updates.borrow_mut().poll();
                match event {
                    Some(updater::Event::Status(status)) => {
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
                            &RefCell::new((String::new(), String::new())),
                        );
                        engine.borrow_mut().stop();
                        // Free the single-instance lock (flock LOCK_UN)
                        // so the replacement can acquire it and start
                        // while this window stays mapped — the activation
                        // token's origin surface (issue #41). Accepted
                        // edge: a second launch during this linger finds
                        // the lock free and starts its own instance.
                        single_instance::release(&lock);
                        // Start the bounded ack wait with the path
                        // generated when the restart was requested;
                        // without one (not expected) keep the old
                        // immediate exit.
                        match pending_ack.borrow_mut().take() {
                            Some(ack_path) => {
                                *handshake.borrow_mut() =
                                    Some((ack_path, Instant::now() + RESTART_ACK_TIMEOUT));
                            }
                            None => {
                                let _ = slint::quit_event_loop();
                            }
                        }
                        break;
                    }
                    None => break,
                }
            }
        });
    }

    // Settings -> Quit SauceFX: save, stop the engine, end the process.
    {
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let last_written = Rc::new(RefCell::new((String::new(), String::new())));
        let quit_last = Rc::clone(&last_written);
        let dialog = Rc::clone(&dialog);
        window.on_quit_clicked(move || {
            dialog.borrow_mut().cancel();
            save_state(&binding, &engine.borrow(), &state, &factory_dir, &quit_last);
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
    window
        .window()
        .on_close_requested(|| slint::CloseRequestResponse::HideWindow);

    let last_written = Rc::new(RefCell::new((String::new(), String::new())));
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
        let weak = window.as_weak();
        window.on_save_confirmed(move || {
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
            );
        });
    }

    // Choosing a file can take arbitrarily long. Keep launcher requests,
    // restart handling and the UI alive while the chooser owns the dialog.
    let dialog_timer = Rc::new(Timer::default());
    for save in [false, true] {
        let timer = Rc::clone(&dialog_timer);
        let binding = Rc::clone(&binding);
        let dialog = Rc::clone(&dialog);
        let weak = window.as_weak();
        let open = move || {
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
        let weak = window.as_weak();
        dialog_timer.start(TimerMode::Repeated, Duration::from_millis(100), move || {
            let (Some(window), Some(timer)) = (weak.upgrade(), timer.upgrade()) else {
                return;
            };
            if !window.window().is_visible() {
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
        let launch = autostart::resolve_launch(
            &std::env::current_exe().unwrap_or_else(|_| PathBuf::from("saucefx")),
            std::env::var("FLATPAK_ID").ok().as_deref(),
            std::env::var("APPIMAGE").ok().as_deref(),
            &data_dir(),
        );
        let entry = autostart::autostart_entry(&launch.0, &launch.1);
        let file = autostart::autostart_file(&config_dir());
        window.on_autostart_changed(move |enabled| {
            if autostart::apply_autostart(enabled, &file, &entry) {
                binding.borrow_mut().set_autostart(enabled);
            } else {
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
        visualizer::install(
            &window,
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
                    binding.sync(window);
                    idle_synced = false;
                } else if cadence == visualizer::Cadence::Active {
                    // Bars are empty but the activity highlight is still inside
                    // its 1200 ms window. Do not push: push_spectrum re-stamps
                    // last_active_ms and would keep alpha at 1.0 forever. Stay on
                    // the 50 ms cadence until the highlight expires.
                    idle_synced = false;
                } else if !idle_synced {
                    // One final sync paints the alpha at its idle floor; the idle
                    // poll then skips both the binding update and the sync.
                    binding.sync(window);
                    idle_synced = true;
                }
                cadence
            },
            Rc::clone(&activation_token),
        );
    }
    window.show().expect("show the SauceFX window");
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
    let restart_launch = std::env::args().any(|arg| arg == "--restart-wait");
    if restart_launch {
        let window = window.as_weak();
        let remap = Timer::default();
        remap.start(
            TimerMode::SingleShot,
            RESTART_ACK_TIMEOUT + Duration::from_secs(2),
            move || {
                if let Some(window) = window.upgrade() {
                    eprintln!("saucefx: restart window re-mapped (issue #41 input recovery)");
                    window.window().hide().expect("hide the SauceFX window");
                    window.show().expect("re-show the SauceFX window");
                    prepare_visible_window(&window, true);
                }
            },
        );
        // Keep the timer handle alive for the process lifetime without
        // dropping its callbacks: the event loop owns started timers, but a
        // dropped Timer stops it, so leak it deliberately (one-shot, tiny).
        std::mem::forget(remap);
    }

    // Keep the device menu current without applying routing again.
    let output_timer = Timer::default();
    // Last host-reported link state, so only a change repaints the window.
    let link_up = Rc::new(Cell::new(true));
    {
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let window = window.as_weak();
        let link_up = Rc::clone(&link_up);
        output_timer.start(
            TimerMode::Repeated,
            Duration::from_millis(OUTPUT_INTERVAL_MS),
            move || {
                // The worker rebuilds its PipeWire session after an audio
                // server restart; mirror that into the binding so the output
                // caption says it is reconnecting instead of going quiet.
                let connected = engine.borrow().connected();
                if link_up.get() != connected {
                    link_up.set(connected);
                    binding.borrow_mut().set_audio_connected(connected);
                    if let Some(window) = window.upgrade() {
                        binding.borrow().sync(&window);
                    }
                }
                let rows = output_rows(engine.borrow().outputs());
                let changed = binding.borrow_mut().refresh_outputs(rows);
                if changed && let Some(window) = window.upgrade() {
                    binding.borrow().sync(&window);
                }
            },
        );
    }

    // Persist settings and the live session; timers run on the event
    // loop thread, matching the fxpw and RefCell threading rules.
    let save_timer = Timer::default();
    {
        let binding = Rc::clone(&binding);
        let engine = Rc::clone(&engine);
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let last_written = Rc::new(RefCell::new((String::new(), String::new())));
        save_timer.start(
            TimerMode::Repeated,
            Duration::from_millis(SAVE_INTERVAL_MS),
            move || {
                save_state(
                    &binding,
                    &engine.borrow(),
                    &state,
                    &factory_dir,
                    &last_written,
                );
            },
        );
    }

    // A second launch dropped a show.request marker: bring the (possibly
    // hidden) window back and refresh its state.
    let restore_timer = Timer::default();
    {
        let binding = Rc::clone(&binding);
        let window_weak = window.as_weak();
        let state = state.clone();
        restore_timer.start(TimerMode::Repeated, Duration::from_millis(200), move || {
            if single_instance::consume_quit_request(&state) {
                if let Some(window) = window_weak.upgrade() {
                    window.invoke_quit_clicked();
                }
                return;
            }
            if single_instance::consume_show_request(&state) {
                if let Some(window) = window_weak.upgrade() {
                    // A failed re-show must not abort the process (and the
                    // running audio engine with it); log and keep going.
                    if let Err(e) = window.show() {
                        eprintln!("saucefx: could not re-show the window: {e}");
                        return;
                    }
                    prepare_visible_window(&window, true);
                    binding.borrow().sync(&window);
                }
                eprintln!("saucefx: handled show request");
            }
        });
    }

    // The timers keep the session current for the rest of the process; hand
    // them to the caller together with the window, because a dropped Timer
    // stops. (The toast timer is not here: the binding owns it so the preview
    // and capture binaries expire toasts identically to the real session.)
    Some(RunningUi {
        window,
        timers: vec![update_timer, output_timer, save_timer, restore_timer],
    })
}

/// The boot-phase state owner (audit-036 #1 review): one `Cell` decides
/// which card is up. Every transition goes through [`set_boot_phase`], and
/// the Try-again handler only acts from `Failed`, switching synchronously
/// to `Waiting` — which hides the card's buttons, so duplicate activation
/// is impossible.
#[derive(Clone, Copy, PartialEq)]
enum BootPhase {
    /// Visible waiting card; a boot future holds the remaining budget.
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

/// The visible boot phase (audit-036 #1): a deliberate Open whose engine is
/// not up yet must see a window immediately and must not spend the retry
/// budget invisibly or exit with stderr only. The real window is shown in
/// the waiting state before the first attempt, and the budget is retried on
/// the UI thread — the fxpw calls live on the event-loop thread, where every
/// other engine call already lives. On success the very same window becomes
/// the working session via run_ui (no second Open is waited for: the boot
/// window already is the answered foreground request); on a spent budget
/// the failure card offers a working Try again instead of the old silent
/// exit. Both a foreground launch and a headless login whose budget was
/// aborted by a second Open enter here; a healthy autostart launch never
/// does (no window exists until the user's first Open).
///
/// Responsiveness bounds (audit-036 #3): the waiting card is painted before
/// the first attempt, and the retry delay awaits an event-loop timer, so
/// the loop runs between attempts. The audited paths stay responsive —
/// missing audio sockets fail fast, and a healthy server starts in seconds.
/// Residual exposure: `fxpw_start` itself can block for up to ~15s per
/// attempt (the bridge waits for outputs and the pipeline; fxpw.cpp) and
/// must stay on this thread — the engine handle is !Send and fxpw forbids
/// concurrent fxpw_* calls — so a half-alive audio server (sockets up,
/// pipeline never ready) freezes the boot window for the duration of each
/// such attempt. The surface resumes between attempts; not universally
/// responsive.
///
/// Runs the event loop until the session ends and never returns.
fn run_boot_phase(
    settings: GuiSettings,
    state: PathBuf,
    factory_dir: PathBuf,
    attempts_spent: u32,
    first_error: String,
    lock: Rc<std::fs::File>,
) -> ! {
    let window = AppWindow::new().expect("create the SauceFX window");
    // The app identity must be set before the first map, so the waiting
    // window already belongs to the SauceFX desktop application.
    slint::set_xdg_app_id("io.github.sauucee.SauceFX").expect("set desktop application identity");
    set_boot_phase(&window, BootPhase::Waiting);
    window.set_boot_error(first_error.into());
    window.show().expect("show the SauceFX waiting window");
    prepare_visible_window(&window, true);
    // Closing the boot window ends the process: no engine is running yet,
    // so there is nothing to hide-to-background for.
    window.window().on_close_requested(|| {
        let _ = slint::quit_event_loop();
        slint::CloseRequestResponse::HideWindow
    });
    let phase = Rc::new(Cell::new(BootPhase::Waiting));
    // The session UI (window + timers) is stored here by the boot future
    // once the engine is up. This slot on the run_boot_phase frame owns it
    // across the event loop: i-slint-core keeps a spawned future alive only
    // while a pending timer's waker holds the runner (future.rs drops it
    // once the last wake-up is processed), so a parked future must never be
    // the owner of the session timers. The retry handler upgrades a Weak to
    // this slot, which keeps the slot the only strong owner (no window ->
    // closure -> slot cycle) so the drop below really tears the session
    // down.
    let ui_slot: Rc<RefCell<Option<RunningUi>>> = Rc::new(RefCell::new(None));
    // Restart handshake (issue #41): when the in-app updater spawned this
    // instance, SAUCEFX_RESTART_ACK_PATH names the ack file the old
    // instance waits for before exiting — its window is the activation
    // token's origin surface, and mutter refuses a token whose origin was
    // destroyed (mutter#3811). A normal launch leaves the variable unset
    // and nothing is written. `mut`: the boot timer's move closure takes
    // the path out once (rustc requires the binding mutable for that).
    let mut restart_ack = std::env::var("SAUCEFX_RESTART_ACK_PATH")
        .ok()
        .filter(|value| !value.is_empty())
        .map(PathBuf::from);
    // Second-launch markers while booting: a Quit request ends the process
    // (nothing to save or stop before the engine exists) and an Open raises
    // the already-visible boot window. Once the session owns the window the
    // markers belong to run_ui's restore timer.
    let boot_timer = Timer::default();
    {
        let phase = Rc::clone(&phase);
        let window = window.as_weak();
        let state = state.clone();
        boot_timer.start(TimerMode::Repeated, Duration::from_millis(200), move || {
            // Ack the restart handshake once, before any phase logic: the
            // first tick after show() is safely past the map, and the ack
            // is correct even on the failure card — the activation was
            // applied at map. A write failure is ignored; the old
            // instance's bounded wait expires and it exits as before.
            if let Some(path) = restart_ack.take() {
                let _ = std::fs::OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .open(&path);
            }
            if phase.get() == BootPhase::Running {
                return;
            }
            if single_instance::consume_quit_request(&state) {
                let _ = slint::quit_event_loop();
                return;
            }
            if single_instance::consume_show_request(&state)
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
        });
    }
    // Quit has nothing to save or stop before the engine exists.
    window.on_boot_quit_clicked(|| {
        let _ = slint::quit_event_loop();
    });
    // Try again restarts a fresh budget. The button exists only while the
    // failure card is up, and the synchronous Failed -> Waiting switch
    // below hides it before the new future starts, so a second click cannot
    // start a second future.
    {
        let weak = window.as_weak();
        let phase = Rc::clone(&phase);
        let ui_slot = Rc::downgrade(&ui_slot);
        let settings = settings.clone();
        let state = state.clone();
        let factory_dir = factory_dir.clone();
        let lock = Rc::clone(&lock);
        window.on_boot_retry_clicked(move || {
            if phase.get() != BootPhase::Failed {
                return;
            }
            let Some(window) = weak.upgrade() else {
                return;
            };
            let Some(ui_slot) = ui_slot.upgrade() else {
                return;
            };
            phase.set(BootPhase::Waiting);
            set_boot_phase(&window, BootPhase::Waiting);
            spawn_boot_future(
                &window,
                &settings,
                &state,
                &factory_dir,
                &phase,
                0,
                &ui_slot,
                &lock,
            );
        });
    }
    spawn_boot_future(
        &window,
        &settings,
        &state,
        &factory_dir,
        &phase,
        attempts_spent,
        &ui_slot,
        &lock,
    );
    slint::run_event_loop_until_quit().expect("run the SauceFX event loop");
    // The session ended: Quit already saved and stopped the engine, and
    // dropping the slot stops the session timers (the window drops with
    // them). The boot timer cannot fire anymore — the loop is gone.
    drop(ui_slot);
    std::process::exit(0);
}

/// One audio-wait run on the UI thread: paint the waiting card first, then
/// try the engine with the same attempt/delay cadence as
/// `start_with_retry`, and on success turn the boot window into the working
/// session. `attempts_spent` continues the budget of the launch that
/// entered the boot phase; a user-pressed Try again passes 0 for a fresh
/// budget. The future owns nothing long-lived: on success it hands the
/// `RunningUi` to `ui_slot` (owned by run_boot_phase across the event
/// loop) and ends — i-slint-core keeps a spawned future alive only while a
/// pending timer's waker holds its runner (i-slint-core/future.rs), so a
/// parked future must not be the owner of the session timers.
fn spawn_boot_future(
    window: &AppWindow,
    settings: &GuiSettings,
    state: &Path,
    factory_dir: &Path,
    phase: &Rc<Cell<BootPhase>>,
    attempts_spent: u32,
    ui_slot: &Rc<RefCell<Option<RunningUi>>>,
    lock: &Rc<std::fs::File>,
) {
    let weak = window.as_weak();
    let settings = settings.clone();
    let state = state.to_path_buf();
    let factory_dir = factory_dir.to_path_buf();
    let phase = Rc::clone(phase);
    let ui_slot = Rc::clone(ui_slot);
    let lock = Rc::clone(lock);
    slint::spawn_local(async move {
        let Some(window) = weak.upgrade() else {
            return;
        };
        // First paint before the first attempt (audit-036 #3): yield to the
        // event loop so the waiting card is on screen before fxpw_start can
        // block this thread.
        async_io::Timer::after(BOOT_FIRST_PAINT_DELAY).await;
        let mut spent = attempts_spent;
        let engine = loop {
            if spent >= fxpw::ENGINE_START_MAX_ATTEMPTS {
                // The budget is gone without a live engine: stay visible and
                // actionable instead of the old exit with stderr only.
                phase.set(BootPhase::Failed);
                set_boot_phase(&window, BootPhase::Failed);
                return;
            }
            if spent > attempts_spent {
                // The delay between attempts runs on the event loop, so the
                // waiting card stays responsive; the attempt itself is the
                // only blocking stretch (see run_boot_phase's exposure
                // note). No delay after the final failure — the failure
                // card comes up at once, like start_with_retry.
                async_io::Timer::after(fxpw::ENGINE_START_RETRY_DELAY).await;
            }
            spent += 1;
            match fxpw::FxpwEngine::start_cancellable(&state) {
                Ok(engine) => break engine,
                Err(error) => {
                    eprintln!("saucefx: {error}; retrying the audio engine");
                    window.set_boot_error(error.into());
                }
            }
        };
        // The engine is up: hide the boot card and turn the very same
        // window into the working session. run_ui must not take the
        // headless wait here — the foreground intent was already expressed
        // when this window was shown (audit-036 #1: no second Open).
        phase.set(BootPhase::Running);
        set_boot_phase(&window, BootPhase::Running);
        let ui = run_ui(
            engine,
            &settings,
            state,
            factory_dir,
            false,
            Some(window),
            lock,
        )
        .expect("attach the session UI to the boot window");
        *ui_slot.borrow_mut() = Some(ui);
    })
    .expect("run the audio wait on the UI thread");
}
