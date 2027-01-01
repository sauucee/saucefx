//! Bound-view regressions for the confirmed Packet 008/010 modal and EQ
//! defects.
//!
//! These checks dispatch real Slint window events and read the same properties
//! the window paints, so a source-substring change cannot satisfy them.
//!
//! Each scenario runs as its own test against a fresh window, so a failure
//! names the scenario that broke. All scenarios run on one dedicated worker
//! thread: Slint's platform context is thread-local while its event-loop
//! proxy is process-global, so a second test thread cannot install a
//! platform (see `run_scenario`). The same assertions run offscreen on a
//! headless Linux host.

mod support;

use std::cell::RefCell;
use std::rc::Rc;

use saucefx_core::settings::ThemeMode;
use saucefx_core::state::{BAND_COUNT, EFFECT_COUNT};
use saucefx_core::updates::UpdateStatus;
use saucefx_ui::AppWindow;
use saucefx_ui::binding::{UiBinding, eq_curve_commands};
use slint::ComponentHandle;
use slint::Model;
use slint::platform::{PointerEventButton, WindowEvent};

/// Absolute x of the drawn EQ chart, taken from the protected reference DOM
/// (`visual-013/reference-013-rects.json`): the `.eq-chart` box starts at 324
/// and is 655 wide. The panel's 1px border is part of the child inset, so this
/// is a measured source value, not an arithmetic guess from the padding chain.
const EQ_CHART_X: f32 = 324.0;
/// Reference `.eq-chart` width (1002 panel row - 308 panel left - 1px border
/// - 15 pad - 1px border - 26 scale reserve).
const EQ_CHART_WIDTH: f32 = 655.0;
/// `Layout.eq-bands`.
const EQ_BANDS: usize = BAND_COUNT;
/// A y inside the drawn chart (chart spans roughly y=344..530).
const EQ_Y: f32 = 429.0;

fn press(window: &AppWindow, text: &str) {
    window
        .window()
        .dispatch_event(WindowEvent::KeyPressed { text: text.into() });
}

fn move_to(window: &AppWindow, x: f32, y: f32) {
    window.window().dispatch_event(WindowEvent::PointerMoved {
        position: slint::LogicalPosition::new(x, y),
    });
}

fn click(window: &AppWindow, x: f32, y: f32) {
    let position = slint::LogicalPosition::new(x, y);
    window.window().dispatch_event(WindowEvent::PointerPressed {
        position,
        button: PointerEventButton::Left,
    });
    window
        .window()
        .dispatch_event(WindowEvent::PointerReleased {
            position,
            button: PointerEventButton::Left,
        });
}

fn report(window: &AppWindow) -> String {
    window.get_focus_report().to_string()
}

fn readout(window: &AppWindow) -> String {
    window.get_eq_readout().to_string()
}

/// Let Slint finish the layout/focus pass that a visibility change schedules.
/// The first-open probe shows the dialog focus is synchronous, but a reopen
/// after a reset needs the queued layout pass before `fs.focus()` sticks.
fn settle() {
    slint::platform::update_timers_and_animations();
}

fn sync(window: &AppWindow, binding: &Rc<RefCell<UiBinding>>) {
    binding.borrow().sync(window);
    settle();
}

fn open_settings(window: &AppWindow, binding: &Rc<RefCell<UiBinding>>) {
    binding.borrow_mut().open_settings();
    sync(window, binding);
}

fn open_save(window: &AppWindow, binding: &Rc<RefCell<UiBinding>>) {
    binding.borrow_mut().open_save();
    sync(window, binding);
}

/// Collects failures instead of panicking on the first one, so one red run
/// reports every confirmed defect that is still present.
struct Checks {
    failures: Vec<String>,
}

impl Checks {
    fn new() -> Self {
        Self {
            failures: Vec::new(),
        }
    }

    fn is(&mut self, label: &str, ok: bool, detail: impl Into<String>) {
        if !ok {
            self.failures.push(format!("{label}: {}", detail.into()));
        }
    }

    fn eq<T: PartialEq + std::fmt::Debug>(&mut self, label: &str, actual: T, expected: T) {
        if actual != expected {
            self.failures
                .push(format!("{label}: expected {expected:?}, got {actual:?}"));
        }
    }

    fn finish(self) {
        if !self.failures.is_empty() {
            panic!(
                "EXPECTED BASELINE FAILURES — {} confirmed Packet 008/010 defect(s) still present \
                 (free-pi/Freebuff Slint patches not integrated):\n{}",
                self.failures.len(),
                self.failures.join("\n")
            );
        }
    }
}

/// Return the window to the clean startup state between scenarios.
fn reset(window: &AppWindow, binding: &Rc<RefCell<UiBinding>>) {
    {
        let mut state = binding.borrow_mut();
        if state.save_open() {
            state.close_save();
        }
        if state.settings_open() {
            state.close_settings();
        }
        if state.preset_menu_open() {
            state.toggle_preset_menu();
        }
        if state.output_menu_open() {
            state.toggle_output_menu();
        }
        if !state.power() {
            state.toggle_power();
        }
        if state.theme() == ThemeMode::Light {
            state.set_light(false);
        }
        state.reset_effects();
        state.reset_eq();
        state.set_active_eq_band(None);
        state.sync(window);
    }
    settle();
    // Park the pointer outside every hit area so hover state is clean.
    move_to(window, 20.0, 20.0);
    settle();
}

/// Startup is checked before any reset: a reset-before-startup would hide a
/// real first-paint problem.
fn scenario_startup(window: &AppWindow, binding: &Rc<RefCell<UiBinding>>, checks: &mut Checks) {
    checks.eq("startup readout", readout(window), String::new());
    checks.eq(
        "startup version parity",
        window.get_app_version().to_string(),
        env!("CARGO_PKG_VERSION").to_string(),
    );
    checks.eq(
        "startup active band",
        binding.borrow().active_eq_band(),
        None,
    );
    checks.is(
        "startup Settings closed",
        !binding.borrow().settings_open(),
        "settings_open() is true at startup",
    );
    checks.is(
        "startup Save closed",
        !binding.borrow().save_open(),
        "save_open() is true at startup",
    );

    // Initial populated readout -> clear -> empty window.
    for (band, expected) in [
        (1, "25 Hz \u{b7} 0 dB"),
        (17, "1 kHz \u{b7} 0 dB"),
        (30, "20 kHz \u{b7} 0 dB"),
    ] {
        binding.borrow_mut().set_active_eq_band(Some(band));
        sync(window, binding);
        checks.eq(
            &format!("readout for band {band}"),
            readout(window),
            expected.to_string(),
        );
    }
    binding.borrow_mut().set_active_eq_band(None);
    sync(window, binding);
    checks.eq("readout clears", readout(window), String::new());
    checks.eq(
        "active band clears",
        binding.borrow().active_eq_band(),
        None,
    );

    // Preset/session gains are real engine values: the state, the bound
    // window model and the drawn curve keep the fraction; only the readout
    // rounds to one decimal, exactly like formatGain.
    let mut captured = [0.0f32; BAND_COUNT];
    captured[17] = -1.25;
    checks.is(
        "captured preset applies",
        binding
            .borrow_mut()
            .apply_captured_values(&[0.0; EFFECT_COUNT], &captured),
        "apply_captured_values returned false",
    );
    checks.eq(
        "captured gain keeps its fraction",
        binding.borrow().eq_gains()[17],
        -1.25f32,
    );
    sync(window, binding);
    let bound_gains = window.get_eq_gains();
    checks.eq(
        "bound EQ model keeps the fraction",
        bound_gains.row_data(17),
        Some(-1.25f32),
    );
    let gains = binding.borrow().eq_gains();
    checks.eq(
        "drawn curve uses the fractional gain",
        window.get_eq_curve().to_string(),
        eq_curve_commands(&gains, 1000.0, 200.0),
    );
    binding.borrow_mut().set_active_eq_band(Some(17));
    sync(window, binding);
    checks.eq(
        "fractional negative readout",
        readout(window),
        "1 kHz \u{b7} -1.2 dB".to_string(),
    );

    // Leave a flat baseline so the later scenarios start from the same clean
    // state as before; the fractional preset above is what this scenario
    // pins, and the old rounding check left a stale nonzero baseline here.
    checks.is(
        "flat baseline restored",
        binding
            .borrow_mut()
            .apply_captured_values(&[0.0; EFFECT_COUNT], &[0.0; BAND_COUNT]),
        "flat capture returned false",
    );
    binding.borrow_mut().set_active_eq_band(None);
    sync(window, binding);
}

fn scenario_settings_keyboard(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    checks.is(
        "Settings opens",
        binding.borrow().settings_open(),
        "settings_open() is false",
    );
    checks.eq(
        "Settings focus starts on Close",
        report(window),
        "settings:0".to_string(),
    );

    press(window, "\t");
    checks.eq(
        "Tab moves to Dark",
        report(window),
        "settings:1".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab moves to Light",
        report(window),
        "settings:2".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Backtab returns to Dark",
        report(window),
        "settings:1".to_string(),
    );

    press(window, "\t");
    press(window, "\n");
    checks.eq(
        "Enter on Light sets the Light theme",
        binding.borrow().theme(),
        ThemeMode::Light,
    );
    checks.is(
        "bound light property follows",
        window.get_light(),
        "get_light() is false",
    );

    press(window, "\u{19}");
    press(window, "\n");
    checks.eq(
        "Enter on Dark sets the Dark theme",
        binding.borrow().theme(),
        ThemeMode::Dark,
    );

    // Arrow keys move focus inside the theme group without changing the
    // theme; only Enter/Space activates the focused option.
    press(window, "\u{f703}"); // RightArrow
    checks.eq(
        "Right moves focus to Light",
        report(window),
        "settings:2".to_string(),
    );
    checks.eq(
        "Right leaves the theme unchanged",
        binding.borrow().theme(),
        ThemeMode::Dark,
    );
    press(window, "\u{f702}"); // LeftArrow
    checks.eq(
        "Left moves focus back to Dark",
        report(window),
        "settings:1".to_string(),
    );
    checks.eq(
        "Left leaves the theme unchanged",
        binding.borrow().theme(),
        ThemeMode::Dark,
    );
    press(window, "\u{f702}"); // LeftArrow wraps to Light
    checks.eq(
        "Left wraps to Light",
        report(window),
        "settings:2".to_string(),
    );
    press(window, "\u{f703}"); // RightArrow wraps to Dark
    checks.eq(
        "Right wraps to Dark",
        report(window),
        "settings:1".to_string(),
    );
    press(window, "\u{f72b}"); // End
    checks.eq(
        "End jumps to Light",
        report(window),
        "settings:2".to_string(),
    );
    checks.eq(
        "End leaves the theme unchanged",
        binding.borrow().theme(),
        ThemeMode::Dark,
    );
    press(window, "\u{f729}"); // Home
    checks.eq(
        "Home jumps to Dark",
        report(window),
        "settings:1".to_string(),
    );

    // Tab enters the accent radio group at the selected swatch, not always
    // the first one.
    press(window, "\t");
    checks.eq(
        "Tab moves to Light before the accent group",
        report(window),
        "settings:2".to_string(),
    );
    binding.borrow_mut().choose_accent(2);
    sync(window, binding);
    let accent_before = binding.borrow().accent();
    press(window, "\t");
    checks.eq(
        "Tab from Light lands on the selected accent swatch",
        report(window),
        "settings:5".to_string(),
    );

    // Right/Left wrap inside the accent group (3..8) without choosing.
    press(window, "\u{f703}"); // RightArrow -> 6
    press(window, "\u{f703}"); // RightArrow -> 7
    press(window, "\u{f703}"); // RightArrow -> 8
    press(window, "\u{f703}"); // RightArrow wraps -> 3
    checks.eq(
        "Right wraps from the last accent swatch to the first",
        report(window),
        "settings:3".to_string(),
    );
    press(window, "\u{f702}"); // LeftArrow wraps -> 8
    checks.eq(
        "Left wraps from the first accent swatch to the last",
        report(window),
        "settings:8".to_string(),
    );
    checks.eq(
        "Arrow movement leaves the accent unchanged",
        binding.borrow().accent(),
        accent_before,
    );

    // Tab leaves the accent group for the custom swatch; Backtab returns to
    // the selected swatch.
    press(window, "\t");
    checks.eq(
        "Tab from the accent group reaches the custom swatch",
        report(window),
        "settings:9".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Backtab from the custom swatch returns to the selected accent",
        report(window),
        "settings:5".to_string(),
    );

    // With a custom accent active, Tab from Light lands on the first swatch
    // and Backtab from the custom swatch also returns to the first swatch.
    binding.borrow_mut().choose_custom_accent();
    sync(window, binding);
    press(window, "\u{19}"); // Backtab from the accent group -> Light
    checks.eq(
        "Backtab from the accent group returns to Light",
        report(window),
        "settings:2".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab from Light lands on the first swatch with a custom accent",
        report(window),
        "settings:3".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab from the first swatch reaches the custom swatch",
        report(window),
        "settings:9".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Backtab from custom returns to the first swatch with a custom accent",
        report(window),
        "settings:3".to_string(),
    );

    // Restore the shipped accent so later scenarios start from the default.
    binding.borrow_mut().choose_accent(0);
    sync(window, binding);

    press(window, "\u{1b}");
    checks.is(
        "Escape closes Settings",
        !binding.borrow().settings_open(),
        "settings_open() is still true",
    );
}

fn scenario_save_success(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);

    // Open Save the way a person does: the Settings card's own button.
    click(window, 702.0, window.get_settings_save_action_y());
    settle();
    checks.is(
        "pointer Settings Save opener opens Save",
        binding.borrow().save_open(),
        "save_open() is false after the pointer opener",
    );

    binding.borrow_mut().set_save_name("");
    sync(window, binding);
    click(window, 500.0, 283.0);
    settle();
    checks.eq(
        "name field is focused",
        report(window),
        "save:input".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab from input reaches Cancel",
        report(window),
        "save:cancel".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Backtab from Cancel returns to input",
        report(window),
        "save:input".to_string(),
    );

    // Invalid name -> actual Enter -> Save remains open.
    press(window, "\u{000a}");
    checks.is(
        "invalid name must not save",
        binding.borrow().save_open(),
        "save_open() is false after Enter on an invalid name",
    );

    binding.borrow_mut().set_save_name("Evening listen");
    sync(window, binding);
    checks.is(
        "valid name is accepted",
        binding.borrow().save_valid(),
        "save_valid() is false",
    );
    press(window, "\u{000a}");
    checks.is(
        "valid Enter closes Save",
        !binding.borrow().save_open(),
        "save_open() is still true",
    );
    checks.is(
        "valid save closes Settings too",
        !binding.borrow().settings_open(),
        "settings_open() is still true",
    );
    checks.is(
        "valid save selects the new preset",
        binding.borrow().preset_name().contains("Evening listen"),
        format!("preset is {}", binding.borrow().preset_name()),
    );
}

fn scenario_save_escape(window: &AppWindow, binding: &Rc<RefCell<UiBinding>>, checks: &mut Checks) {
    reset(window, binding);
    open_settings(window, binding);
    click(window, 702.0, window.get_settings_save_action_y());
    settle();
    click(window, 500.0, 283.0);
    settle();
    press(window, "\u{1b}");
    checks.is(
        "Escape closes Save",
        !binding.borrow().save_open(),
        "save_open() is still true",
    );
    checks.is(
        "Escape keeps Settings",
        binding.borrow().settings_open(),
        "Settings was dismissed with Save",
    );
    let focus = report(window);
    checks.is(
        "Escape returns focus to Settings",
        focus.starts_with("settings:") && focus != "settings:none",
        format!("got {focus}"),
    );
}

fn scenario_click_scoping(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);

    // A blank part of the Settings card is not a control, but it must keep the
    // dialog open instead of falling through to the backdrop.
    click(window, 500.0, 320.0);
    settle();
    checks.is(
        "blank Settings card click stays open",
        binding.borrow().settings_open(),
        "Settings dismissed on an inside click",
    );

    click(window, 40.0, 480.0);
    settle();
    checks.is(
        "outside click closes Settings",
        !binding.borrow().settings_open(),
        "settings_open() is still true",
    );
    checks.eq(
        "closed Settings reports no modal focus",
        report(window),
        "none".to_string(),
    );
}

fn scenario_background_unreachable(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    let preset = binding.borrow().preset_name().to_string();
    let effects = binding.borrow().effects();
    let eq = binding.borrow().eq_gains();
    click(window, 150.0, 112.0);
    settle();
    checks.is(
        "outside click closes Settings",
        !binding.borrow().settings_open(),
        "settings_open() is still true",
    );
    checks.is(
        "outside click does not open the preset menu",
        !binding.borrow().preset_menu_open(),
        "preset_menu_open() is true",
    );
    checks.eq(
        "outside click does not change the preset",
        binding.borrow().preset_name().to_string(),
        preset,
    );
    checks.eq(
        "outside click does not change effects",
        binding.borrow().effects(),
        effects,
    );
    checks.eq(
        "outside click does not change EQ",
        binding.borrow().eq_gains(),
        eq,
    );
}

fn scenario_save_outside_click(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    open_save(window, binding);
    checks.is(
        "Save opens over Settings",
        binding.borrow().save_open() && binding.borrow().settings_open(),
        "Save/Settings did not both open",
    );

    let preset = binding.borrow().preset_name().to_string();
    let effects = binding.borrow().effects();
    let eq = binding.borrow().eq_gains();
    click(window, 40.0, 480.0);
    settle();

    checks.is(
        "outside click closes Save",
        !binding.borrow().save_open(),
        "save_open() is still true",
    );
    checks.is(
        "outside click keeps Settings",
        binding.borrow().settings_open(),
        "Settings was dismissed with Save",
    );
    let focus = report(window);
    checks.is(
        "focus returns to Settings, not settings:none",
        focus.starts_with("settings:") && focus != "settings:none",
        format!("got {focus}"),
    );
    checks.eq(
        "outside click does not change the preset",
        binding.borrow().preset_name().to_string(),
        preset,
    );
    checks.eq(
        "outside click does not change effects",
        binding.borrow().effects(),
        effects,
    );
    checks.eq(
        "outside click does not change EQ",
        binding.borrow().eq_gains(),
        eq,
    );
    checks.is(
        "outside click does not open the preset menu",
        !binding.borrow().preset_menu_open(),
        "preset_menu_open() is true",
    );
}

fn scenario_save_escape_targets(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    for target in ["save:input", "save:cancel", "save:save", "save:close"] {
        reset(window, binding);
        open_settings(window, binding);
        open_save(window, binding);
        binding.borrow_mut().set_save_name("Escape target");
        sync(window, binding);

        let mut reached = report(window) == target;
        for _ in 0..6 {
            if reached {
                break;
            }
            press(window, "\t");
            reached = report(window) == target;
        }
        checks.is(
            &format!("Save exposes {target} to the keyboard"),
            reached,
            format!("focus sequence ended at {}", report(window)),
        );
        if reached {
            press(window, "\u{1b}");
            checks.is(
                &format!("Escape closes Save from {target}"),
                !binding.borrow().save_open(),
                "save_open() is still true",
            );
            checks.is(
                &format!("Escape from {target} keeps Settings"),
                binding.borrow().settings_open(),
                "Settings was dismissed with Save",
            );
        }
    }
}

fn scenario_save_tab_wrap_disabled(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    open_save(window, binding);
    binding.borrow_mut().set_save_name("");
    sync(window, binding);
    click(window, 500.0, 283.0);
    settle();
    checks.eq(
        "name field is focused",
        report(window),
        "save:input".to_string(),
    );

    let gains_before = binding.borrow().eq_gains();

    // Reference DOM order is Close, Input, Cancel, Save. Forward from the
    // field: Cancel, Close (disabled Save skipped), back to the field.
    press(window, "\t");
    checks.eq(
        "Tab 1 from the field reaches Cancel",
        report(window),
        "save:cancel".to_string(),
    );
    checks.eq(
        "Tab 1 does not focus background EQ",
        binding.borrow().active_eq_band(),
        None,
    );
    press(window, "\t");
    checks.eq(
        "Tab 2 reaches Close and skips the disabled Save",
        report(window),
        "save:close".to_string(),
    );
    checks.eq(
        "Tab 2 does not focus background EQ",
        binding.borrow().active_eq_band(),
        None,
    );
    press(window, "\t");
    checks.eq(
        "Tab 3 wraps back to the field",
        report(window),
        "save:input".to_string(),
    );
    checks.eq(
        "Tab 3 does not focus background EQ",
        binding.borrow().active_eq_band(),
        None,
    );

    // Backward from the field: Close, Cancel (disabled Save skipped), field.
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab from the field reaches Close",
        report(window),
        "save:close".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab from Close reaches Cancel and skips the disabled Save",
        report(window),
        "save:cancel".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab wraps back to the field",
        report(window),
        "save:input".to_string(),
    );

    checks.eq(
        "keyboard trapping never changes EQ gains",
        binding.borrow().eq_gains(),
        gains_before,
    );
    checks.is(
        "keyboard trapping never opens the preset menu",
        !binding.borrow().preset_menu_open(),
        "preset_menu_open() is true",
    );
}

fn scenario_save_tab_wrap_enabled(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    open_save(window, binding);
    // A unique name: `scenario_save_success` already saved "Evening listen",
    // so reusing it here would silently exercise the disabled-Save path.
    binding.borrow_mut().set_save_name("Enabled cycle");
    sync(window, binding);
    checks.is(
        "enabled Save cycle has a valid name",
        binding.borrow().save_valid(),
        "save_valid() is false; the enabled branch is not exercised",
    );
    click(window, 500.0, 283.0);
    settle();
    checks.eq(
        "name field is focused",
        report(window),
        "save:input".to_string(),
    );

    let gains_before = binding.borrow().eq_gains();

    // Enabled Save full forward cycle: Input -> Cancel -> Save -> Close -> Input.
    press(window, "\t");
    checks.eq(
        "Tab 1 from the field reaches Cancel",
        report(window),
        "save:cancel".to_string(),
    );
    checks.eq(
        "Tab 1 does not focus background EQ",
        binding.borrow().active_eq_band(),
        None,
    );
    press(window, "\t");
    checks.eq(
        "Tab 2 reaches Save",
        report(window),
        "save:save".to_string(),
    );
    checks.eq(
        "Tab 2 does not focus background EQ",
        binding.borrow().active_eq_band(),
        None,
    );
    press(window, "\t");
    checks.eq(
        "Tab 3 reaches Close",
        report(window),
        "save:close".to_string(),
    );
    checks.eq(
        "Tab 3 does not focus background EQ",
        binding.borrow().active_eq_band(),
        None,
    );
    press(window, "\t");
    checks.eq(
        "Tab 4 wraps back to the field",
        report(window),
        "save:input".to_string(),
    );

    // Enabled Save full reverse cycle: Input -> Close -> Save -> Cancel -> Input.
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab from the field reaches Close",
        report(window),
        "save:close".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab from Close reaches Save",
        report(window),
        "save:save".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab from Save reaches Cancel",
        report(window),
        "save:cancel".to_string(),
    );
    press(window, "\u{19}");
    checks.eq(
        "Shift+Tab wraps back to the field",
        report(window),
        "save:input".to_string(),
    );

    checks.eq(
        "enabled keyboard trapping never changes EQ gains",
        binding.borrow().eq_gains(),
        gains_before,
    );
}

fn scenario_save_padding(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    open_save(window, binding);

    // Save's header/padding is not a control, but it must still block the
    // Settings backdrop underneath.
    click(window, 500.0, 210.0);
    settle();
    checks.is(
        "Save padding click keeps Save open",
        binding.borrow().save_open(),
        "save_open() is false",
    );
    checks.is(
        "Save padding click keeps Settings open",
        binding.borrow().settings_open(),
        "the click fell through to the Settings backdrop",
    );
    checks.is(
        "Save padding click does not open the preset menu",
        !binding.borrow().preset_menu_open(),
        "preset_menu_open() is true",
    );

    press(window, "\u{1b}");
    checks.is(
        "Escape after padding click closes Save",
        !binding.borrow().save_open(),
        "save_open() is still true",
    );
    checks.is(
        "Escape after padding click keeps Settings",
        binding.borrow().settings_open(),
        "Settings was dismissed with Save",
    );
}

fn scenario_settings_opener_return(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    for _ in 0..7 {
        press(window, "\t");
    }
    checks.eq(
        "Tab 7 reaches the Save opener",
        report(window),
        "settings:13".to_string(),
    );
    press(window, "\n");
    checks.is(
        "Enter on the Save opener opens Save",
        binding.borrow().save_open(),
        "save_open() is false",
    );
    press(window, "\u{1b}");
    checks.is(
        "Escape closes Save",
        !binding.borrow().save_open(),
        "save_open() is still true",
    );
    checks.is(
        "Escape keeps Settings",
        binding.borrow().settings_open(),
        "Settings was dismissed with Save",
    );
    checks.eq(
        "Escape returns focus to the Save opener",
        report(window),
        "settings:13".to_string(),
    );
    press(window, "\n");
    checks.is(
        "Enter after Escape re-opens Save",
        binding.borrow().save_open(),
        "Enter closed Settings instead of re-opening Save",
    );
}

fn scenario_settings_focus_order(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    checks.eq(
        "Settings focus starts on Close",
        report(window),
        "settings:0".to_string(),
    );

    // Source order includes the update action when enabled. Its stable ID (15)
    // leaves the existing Start (10) and Quit (14) references unchanged. The
    // theme and accent rows are radio groups, so Tab visits the selected
    // accent swatch (3 here) and then the custom swatch (9), not every swatch.
    let mut order = vec![0usize];
    for _ in 0..10 {
        press(window, "\t");
        let focus = report(window);
        let index = focus
            .strip_prefix("settings:")
            .and_then(|value| value.parse::<usize>().ok())
            .unwrap_or(999);
        order.push(index);
    }
    checks.eq(
        "Settings Tab order follows the source 0..3,9,11,12,13,10,15,14",
        order,
        vec![0, 1, 2, 3, 9, 11, 12, 13, 10, 15, 14],
    );

    // After a cancelled Save restores the Save opener (13), Tab selects Start,
    // then Update and Quit. The public IDs of Start/Quit remain unchanged.
    reset(window, binding);
    open_settings(window, binding);
    for _ in 0..7 {
        press(window, "\t");
    }
    checks.eq(
        "Tab 7 reaches the Save opener",
        report(window),
        "settings:13".to_string(),
    );
    press(window, "\n");
    checks.is(
        "Enter opens Save",
        binding.borrow().save_open(),
        "save_open() is false",
    );
    press(window, "\u{1b}");
    checks.is(
        "Escape closes Save",
        !binding.borrow().save_open(),
        "save_open() is still true",
    );
    checks.eq(
        "Escape restores the Save opener",
        report(window),
        "settings:13".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab after cancelled Save selects Start",
        report(window),
        "settings:10".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab after Start selects Update",
        report(window),
        "settings:15".to_string(),
    );
    press(window, "\t");
    checks.eq(
        "Tab after Update selects Quit",
        report(window),
        "settings:14".to_string(),
    );
}

fn scenario_update_settings(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
    update_clicks: &Rc<RefCell<usize>>,
) {
    reset(window, binding);
    binding.borrow_mut().set_update_status(UpdateStatus::Ready);
    sync(window, binding);
    window.on_update_clicked({
        let update_clicks = Rc::clone(update_clicks);
        move || *update_clicks.borrow_mut() += 1
    });
    open_settings(window, binding);
    checks.eq(
        "initial update action label",
        window.get_update_action_label().to_string(),
        "Check & update".to_string(),
    );
    checks.eq(
        "initial update status is neutral",
        window.get_update_status().to_string(),
        UpdateStatus::Ready.message(),
    );
    checks.is(
        "ready update action enabled",
        window.get_update_action_enabled(),
        "ready action is disabled",
    );

    // The action is explicit: clicking it emits the normal AppWindow callback.
    click(window, 750.0, window.get_settings_update_action_y());
    settle();
    checks.eq("update action callback", *update_clicks.borrow(), 1usize);

    binding
        .borrow_mut()
        .set_update_status(UpdateStatus::Checking);
    sync(window, binding);
    checks.eq(
        "checking action label",
        window.get_update_action_label().to_string(),
        "Working…".to_string(),
    );
    checks.is(
        "checking action disabled",
        !window.get_update_action_enabled(),
        "checking action remains enabled",
    );
    checks.is(
        "checking action busy state",
        window.get_update_busy(),
        "checking action does not expose busy state",
    );
    click(window, 750.0, window.get_settings_update_action_y());
    settle();
    checks.eq(
        "busy update action does not emit callback",
        *update_clicks.borrow(),
        1usize,
    );

    binding
        .borrow_mut()
        .set_update_status(UpdateStatus::UpToDate);
    sync(window, binding);
    checks.is(
        "up-to-date result has no false success label",
        window.get_update_action_label() != "Updated",
        "up-to-date is incorrectly presented as installed",
    );
    checks.is(
        "up-to-date action can be explicitly retried",
        window.get_update_action_enabled(),
        "up-to-date action is disabled",
    );

    binding
        .borrow_mut()
        .set_update_status(UpdateStatus::Unsupported);
    sync(window, binding);
    checks.eq(
        "unsupported status avoids package details",
        window.get_update_status().to_string(),
        "Updates for this package are managed outside SauceFX.".to_string(),
    );
    checks.is(
        "unsupported update action is disabled",
        !window.get_update_action_enabled(),
        "unsupported action remains enabled",
    );
    click(window, 750.0, window.get_settings_update_action_y());
    settle();
    checks.eq(
        "disabled unsupported action does not emit callback",
        *update_clicks.borrow(),
        1usize,
    );

    let unusable_message = "A newer SauceFX is published, but this installation's update source did not offer it. Reinstall SauceFX from its .flatpakref.";
    binding
        .borrow_mut()
        .set_update_status(UpdateStatus::SourceUnusable(unusable_message.into()));
    sync(window, binding);
    checks.eq(
        "unusable source status shows the diagnostic",
        window.get_update_status().to_string(),
        unusable_message.to_string(),
    );
    checks.is(
        "unusable source never reports up to date",
        !window
            .get_update_status()
            .to_string()
            .contains("up to date"),
        "unusable source is presented as up to date",
    );
    checks.eq(
        "unusable source action label",
        window.get_update_action_label().to_string(),
        "Try again".to_string(),
    );
    checks.is(
        "unusable source action is enabled",
        window.get_update_action_enabled(),
        "unusable source action is disabled",
    );
    checks.is(
        "unusable source busy state",
        !window.get_update_busy(),
        "unusable source is reported as busy",
    );
    click(window, 750.0, window.get_settings_update_action_y());
    settle();
    checks.eq(
        "unusable source action emits callback",
        *update_clicks.borrow(),
        2usize,
    );

    binding.borrow_mut().set_update_status(UpdateStatus::Ready);
    binding.borrow_mut().close_settings();
    sync(window, binding);
    open_settings(window, binding);
    for _ in 0..9 {
        press(window, "\t");
    }
    checks.eq(
        "enabled Update receives keyboard focus at stable action ID 15",
        report(window),
        "settings:15".to_string(),
    );
    press(window, "\n");
    checks.eq(
        "Enter activates enabled Update",
        *update_clicks.borrow(),
        3usize,
    );
}

fn scenario_eq_hit_areas(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let gains_before = binding.borrow().eq_gains();
    let pitch = EQ_CHART_WIDTH / EQ_BANDS as f32;

    // Every band centre.
    for band in 0..EQ_BANDS {
        let centre = EQ_CHART_X + (band as f32 + 0.5) * pitch;
        move_to(window, centre, EQ_Y);
        settle();
        checks.eq(
            &format!("band {band} centre x={centre:.2}"),
            binding.borrow().active_eq_band(),
            Some(band),
        );
    }

    // Every internal boundary, one pixel either side: the source band cells
    // abut, so there are no dead gaps between centres.
    for boundary in 1..EQ_BANDS {
        let x = EQ_CHART_X + boundary as f32 * pitch;
        move_to(window, x - 1.0, EQ_Y);
        settle();
        checks.eq(
            &format!("gap left of boundary {boundary} x={:.2}", x - 1.0),
            binding.borrow().active_eq_band(),
            Some(boundary - 1),
        );
        move_to(window, x + 1.0, EQ_Y);
        settle();
        checks.eq(
            &format!("gap right of boundary {boundary} x={:.2}", x + 1.0),
            binding.borrow().active_eq_band(),
            Some(boundary),
        );
    }

    // Outer edges.
    move_to(window, EQ_CHART_X + 1.0, EQ_Y);
    settle();
    checks.eq(
        "left edge is band 0",
        binding.borrow().active_eq_band(),
        Some(0),
    );
    move_to(window, EQ_CHART_X + EQ_CHART_WIDTH - 1.0, EQ_Y);
    settle();
    checks.eq(
        "right edge is band 30",
        binding.borrow().active_eq_band(),
        Some(EQ_BANDS - 1),
    );

    // Quarter-pixel probes. The coarse centre/edge samples above still pass on
    // a chart drawn at 323/657, because every internal boundary shifts by less
    // than a pixel; these pin the exact reference box instead. The panel border
    // (1px, box-sizing: border-box in the source) must inset the child, so no
    // band may be reachable in the [323,324) or [979,980) strips.
    for (x, expected, why) in [
        (323.25, None, "outer strip left of the inset chart"),
        (323.75, None, "outer strip left of the inset chart"),
        (324.25, Some(0), "first quarter-pixel inside the chart"),
        (
            978.75,
            Some(EQ_BANDS - 1),
            "last quarter-pixel inside the chart",
        ),
        (979.25, None, "outer strip right of the inset chart"),
        (979.75, None, "outer strip right of the inset chart"),
    ] {
        move_to(window, x, EQ_Y);
        settle();
        checks.eq(
            &format!("strict x={x:.2} ({why})"),
            binding.borrow().active_eq_band(),
            expected,
        );
    }

    // Internal boundaries shift by up to a pixel when the chart box is wrong:
    // 324 + 655/31 = 345.13 and 324 + 30*655/31 = 957.87, versus 344.19 and
    // 958.81 for the old 323/657 box.
    let strict_pitch = EQ_CHART_WIDTH / EQ_BANDS as f32;
    for (x, expected, why) in [
        (
            EQ_CHART_X + strict_pitch - 0.5,
            Some(0),
            "left of the band 0/1 boundary",
        ),
        (
            EQ_CHART_X + strict_pitch + 0.5,
            Some(1),
            "right of the band 0/1 boundary",
        ),
        (
            EQ_CHART_X + 30.0 * strict_pitch - 0.5,
            Some(EQ_BANDS - 2),
            "left of the band 29/30 boundary",
        ),
        (
            EQ_CHART_X + 30.0 * strict_pitch + 0.5,
            Some(EQ_BANDS - 1),
            "right of the band 29/30 boundary",
        ),
    ] {
        move_to(window, x, EQ_Y);
        settle();
        checks.eq(
            &format!("strict boundary x={x:.2} ({why})"),
            binding.borrow().active_eq_band(),
            expected,
        );
    }

    checks.eq(
        "hovering never changes EQ gains",
        binding.borrow().eq_gains(),
        gains_before,
    );
    move_to(window, 20.0, 20.0);
    settle();
    checks.eq(
        "pointer leave clears the readout",
        binding.borrow().active_eq_band(),
        None,
    );
}

fn scenario_eq_click_arrows(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let pitch = EQ_CHART_WIDTH / EQ_BANDS as f32;
    let centre17 = EQ_CHART_X + 17.5 * pitch;
    click(window, centre17, EQ_Y);
    settle();
    checks.eq(
        "click lands on band 17",
        binding.borrow().active_eq_band(),
        Some(17),
    );
    let before = binding.borrow().eq_gains();
    let mut up = before;
    up[17] = (before[17] + 1.0).min(12.0);

    press(window, "\u{f700}"); // UpArrow
    checks.eq(
        "Up steps only the clicked band",
        binding.borrow().eq_gains(),
        up,
    );
    press(window, "\u{f701}"); // DownArrow
    checks.eq(
        "Down restores the clicked band",
        binding.borrow().eq_gains(),
        before,
    );
    press(window, "\u{f703}"); // RightArrow
    checks.eq(
        "Right steps only the clicked band",
        binding.borrow().eq_gains(),
        up,
    );
    press(window, "\u{f702}"); // LeftArrow
    checks.eq(
        "Left restores the clicked band",
        binding.borrow().eq_gains(),
        before,
    );
}

/// The Equalizer panel's reset icon is "Reset equalizer" in the reference:
/// it restores the 31 gains and leaves the effect rack alone.
fn scenario_eq_reset_icon(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let baseline_eq = binding.borrow().eq_gains();
    let baseline_effects = binding.borrow().effects();
    let effect_target = if baseline_effects[0] > 5.0 { 1.0 } else { 9.0 };
    let band_target = if baseline_eq[2] > 0.0 { -5.0 } else { 7.0 };
    {
        let mut state = binding.borrow_mut();
        state.set_effect(0, effect_target);
        state.set_eq_gain(2, band_target);
    }
    sync(window, binding);
    let edited_effects = binding.borrow().effects();
    checks.is(
        "the band edit is live before the reset click",
        binding.borrow().eq_gains()[2] != baseline_eq[2],
        "band 2 did not move",
    );
    click(window, window.get_eq_reset_x(), window.get_eq_reset_y());
    settle();
    checks.eq(
        "Reset equalizer restores every band",
        binding.borrow().eq_gains(),
        baseline_eq,
    );
    checks.eq(
        "Reset equalizer leaves the effect rack edited",
        binding.borrow().effects(),
        edited_effects,
    );
    // Put the rack back so later scenarios start from the baseline.
    binding.borrow_mut().reset_effects();
}

fn scenario_eq_focus_after_leave(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let pitch = EQ_CHART_WIDTH / EQ_BANDS as f32;

    // Mouse click then leave: Equalizer.tsx:151 clears the hover readout, but
    // the arrow must still change the clicked band, proving focus survived.
    let centre17 = EQ_CHART_X + 17.5 * pitch;
    click(window, centre17, EQ_Y);
    settle();
    checks.eq(
        "click lands on band 17",
        binding.borrow().active_eq_band(),
        Some(17),
    );
    move_to(window, 20.0, 20.0);
    settle();
    checks.eq(
        "mouse leave clears the hover readout",
        binding.borrow().active_eq_band(),
        None,
    );
    checks.eq(
        "mouse leave clears the readout text",
        readout(window),
        String::new(),
    );
    let before = binding.borrow().eq_gains();
    let mut expected = before;
    expected[17] = (before[17] + 1.0).min(12.0);
    press(window, "\u{f700}"); // UpArrow
    checks.eq(
        "Up after mouse leave changes the clicked band",
        binding.borrow().eq_gains(),
        expected,
    );
    press(window, "\u{f701}"); // DownArrow
    checks.eq(
        "Down after mouse leave restores the clicked band",
        binding.borrow().eq_gains(),
        before,
    );

    // Keyboard focus: Tab into a band, hover it, then leave. The hover readout
    // clears, but the arrow must still change the focused band.
    reset(window, binding);
    let mut focused = None;
    for _ in 0..80 {
        press(window, "\t");
        if let Some(band) = binding.borrow().active_eq_band() {
            focused = Some(band);
            break;
        }
    }
    checks.is(
        "Tab reaches an EQ band",
        focused.is_some(),
        "no band was focused after 80 Tabs",
    );
    if let Some(band) = focused {
        let centre = EQ_CHART_X + (band as f32 + 0.5) * pitch;
        move_to(window, centre, EQ_Y);
        settle();
        move_to(window, 20.0, 20.0);
        settle();
        checks.eq(
            "keyboard focus leave clears the hover readout",
            binding.borrow().active_eq_band(),
            None,
        );
        checks.eq(
            "keyboard focus leave clears the readout text",
            readout(window),
            String::new(),
        );

        let before = binding.borrow().eq_gains();
        let mut expected = before;
        expected[band] = (before[band] + 1.0).min(12.0);
        press(window, "\u{f700}"); // UpArrow
        checks.eq(
            "Up after keyboard leave changes the focused band",
            binding.borrow().eq_gains(),
            expected,
        );
        press(window, "\u{f701}"); // DownArrow
        checks.eq(
            "Down after keyboard leave restores the focused band",
            binding.borrow().eq_gains(),
            before,
        );
    }
}

fn scenario_modal_containment(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    let gains = binding.borrow().eq_gains();

    // Check containment after EACH Tab/Backtab, not only at the end.
    for step in 0..20 {
        press(window, "\t");
        let focus = report(window);
        checks.is(
            &format!("Settings Tab {step} keeps focus in Settings"),
            focus.starts_with("settings:") && focus != "settings:none",
            format!("got {focus}"),
        );
        checks.eq(
            &format!("Settings Tab {step} does not focus background EQ"),
            binding.borrow().active_eq_band(),
            None,
        );
        checks.eq(
            &format!("Settings Tab {step} does not change EQ gains"),
            binding.borrow().eq_gains(),
            gains,
        );
    }
    for step in 0..20 {
        press(window, "\u{19}");
        let focus = report(window);
        checks.is(
            &format!("Settings Backtab {step} keeps focus in Settings"),
            focus.starts_with("settings:") && focus != "settings:none",
            format!("got {focus}"),
        );
        checks.eq(
            &format!("Settings Backtab {step} does not focus background EQ"),
            binding.borrow().active_eq_band(),
            None,
        );
        checks.eq(
            &format!("Settings Backtab {step} does not change EQ gains"),
            binding.borrow().eq_gains(),
            gains,
        );
    }
    for (arrow, label) in [
        ("\u{f700}", "Up"),
        ("\u{f701}", "Down"),
        ("\u{f702}", "Left"),
        ("\u{f703}", "Right"),
    ] {
        press(window, arrow);
        checks.eq(
            &format!("Settings {label} arrow does not change EQ gains"),
            binding.borrow().eq_gains(),
            gains,
        );
    }

    open_save(window, binding);
    for step in 0..20 {
        press(window, "\t");
        let focus = report(window);
        checks.is(
            &format!("Save Tab {step} keeps focus in Save"),
            focus.starts_with("save:") && focus != "save:none",
            format!("got {focus}"),
        );
        checks.eq(
            &format!("Save Tab {step} does not focus background EQ"),
            binding.borrow().active_eq_band(),
            None,
        );
        checks.eq(
            &format!("Save Tab {step} does not change EQ gains"),
            binding.borrow().eq_gains(),
            gains,
        );
    }
    for step in 0..20 {
        press(window, "\u{19}");
        let focus = report(window);
        checks.is(
            &format!("Save Backtab {step} keeps focus in Save"),
            focus.starts_with("save:") && focus != "save:none",
            format!("got {focus}"),
        );
        checks.eq(
            &format!("Save Backtab {step} does not focus background EQ"),
            binding.borrow().active_eq_band(),
            None,
        );
        checks.eq(
            &format!("Save Backtab {step} does not change EQ gains"),
            binding.borrow().eq_gains(),
            gains,
        );
    }
    for (arrow, label) in [
        ("\u{f700}", "Up"),
        ("\u{f701}", "Down"),
        ("\u{f702}", "Left"),
        ("\u{f703}", "Right"),
    ] {
        press(window, arrow);
        checks.eq(
            &format!("Save {label} arrow does not change EQ gains"),
            binding.borrow().eq_gains(),
            gains,
        );
    }
}

fn scenario_preset_menu_keyboard(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    // Home + Return selects the first selectable row (Default), whatever the
    // currently selected preset is.
    reset(window, binding);
    binding.borrow_mut().toggle_preset_menu();
    sync(window, binding);
    press(window, "\u{f729}"); // Home
    settle();
    press(window, "\u{000a}"); // Return
    settle();
    checks.eq(
        "Home + Return selects Default",
        binding.borrow().preset_name().to_string(),
        "Default".to_string(),
    );

    // ArrowDown walks the factory rows from the highlighted one: Default ->
    // General -> Music.
    reset(window, binding);
    binding.borrow_mut().toggle_preset_menu();
    sync(window, binding);
    press(window, "\u{f729}"); // Home
    settle();
    for _ in 0..2 {
        press(window, "\u{f701}"); // DownArrow
        settle();
    }
    press(window, "\u{000a}");
    settle();
    checks.eq(
        "Home + Down x2 + Return selects Music",
        binding.borrow().preset_name().to_string(),
        "Music".to_string(),
    );

    // End selects the last selectable output row (System default), like the
    // reference select jumping to the end of its list.
    reset(window, binding);
    binding.borrow_mut().toggle_output_menu();
    sync(window, binding);
    press(window, "\u{f72b}"); // End
    settle();
    press(window, "\u{000a}");
    settle();
    // End lands on the last selectable row: Direct playback in the
    // reference contract.
    checks.eq(
        "End + Return selects Direct playback",
        binding.borrow().output_name().to_string(),
        "Direct playback".to_string(),
    );

    // Escape dismisses and returns focus to the trigger.
    reset(window, binding);
    binding.borrow_mut().toggle_output_menu();
    sync(window, binding);
    press(window, "\u{1b}"); // Escape
    settle();
    checks.is(
        "Escape closes the output menu",
        !binding.borrow().output_menu_open(),
        "output_menu_open() is still true",
    );
    checks.is(
        "Escape refocuses the output trigger",
        window.get_output_selector_focused(),
        "output_selector_focused is false",
    );
}

fn scenario_power_keyboard(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    // Earlier scenarios leave focus mid-chain (31 EQ bands alone sit after
    // the header), so allow a full traversal cycle like the EQ focus test.
    let mut reached = window.get_power_focused();
    for _ in 0..60 {
        if reached {
            break;
        }
        press(window, "\t");
        settle();
        reached = window.get_power_focused();
    }
    checks.is(
        "Tab reaches the power pill",
        reached,
        "power_focused stayed false after 12 Tabs",
    );
    if reached {
        press(window, "\u{000a}"); // Return
        checks.is(
            "Enter toggles processing from the power pill",
            !binding.borrow().power(),
            "power is still on",
        );
    }
}

fn scenario_eq_range_keys(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let pitch = EQ_CHART_WIDTH / EQ_BANDS as f32;
    let centre17 = EQ_CHART_X + 17.5 * pitch;
    click(window, centre17, EQ_Y);
    settle();
    checks.eq(
        "click lands on band 17",
        binding.borrow().active_eq_band(),
        Some(17),
    );

    // Clicking a band sets its gain from the pointer (click-to-set), so the
    // range keys run from the post-click baseline. The reference range input
    // jumps: Home to -12 dB, End to +12 dB, and Page keys step 10 dB.
    press(window, "\u{f729}"); // Home
    settle();
    checks.eq(
        "EQ Home drops the band to -12 dB",
        binding.borrow().eq_gains()[17],
        -12.0,
    );
    press(window, "\u{f72b}"); // End
    settle();
    checks.eq(
        "EQ End jumps to +12 dB",
        binding.borrow().eq_gains()[17],
        12.0,
    );
    press(window, "\u{f72d}"); // PageDown
    settle();
    checks.eq(
        "EQ PageDown steps -10 dB",
        binding.borrow().eq_gains()[17],
        2.0,
    );
    press(window, "\u{f72c}"); // PageUp
    settle();
    checks.eq(
        "EQ PageUp steps +10 dB",
        binding.borrow().eq_gains()[17],
        12.0,
    );
}

fn scenario_settings_close_opener(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    press(window, "\u{1b}");
    checks.is(
        "Escape closes Settings",
        !binding.borrow().settings_open(),
        "settings_open() is still true",
    );
    checks.eq(
        "closed Settings reports no modal focus",
        report(window),
        "none".to_string(),
    );
    press(window, "\u{000a}");
    checks.is(
        "Enter on the opener reopens Settings",
        binding.borrow().settings_open(),
        "the header opener did not take focus",
    );
}

/// Reset equalizer icon: keyboard focus paints the :focus-visible ring, while
/// a click focuses programmatically and must not show it.
fn scenario_reset_focus_ring(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let mut reached = window.get_eq_reset_focus_visible();
    for _ in 0..80 {
        if reached {
            break;
        }
        press(window, "\t");
        settle();
        reached = window.get_eq_reset_focus_visible();
    }
    checks.is(
        "Tab reaches the Reset equalizer button",
        reached,
        "eq_reset_focus_visible stayed false after 80 Tabs",
    );
    if reached {
        press(window, "\t");
        settle();
        checks.is(
            "Tab away clears the reset focus ring",
            !window.get_eq_reset_focus_visible(),
            "eq_reset_focus_visible is still true after leaving",
        );
    }
    click(window, window.get_eq_reset_x(), window.get_eq_reset_y());
    settle();
    checks.is(
        "Clicking Reset does not show the keyboard focus ring",
        !window.get_eq_reset_focus_visible(),
        "eq_reset_focus_visible is true after a click",
    );
}

/// Header settings opener: Tab focus shows the :focus-visible ring, leaving
/// clears it.
fn scenario_header_focus_ring(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    let mut reached = window.get_settings_focus_visible();
    for _ in 0..80 {
        if reached {
            break;
        }
        press(window, "\t");
        settle();
        reached = window.get_settings_focus_visible();
    }
    checks.is(
        "Tab reaches the Settings opener",
        reached,
        "settings_focus_visible stayed false after 80 Tabs",
    );
    if reached {
        press(window, "\t");
        settle();
        checks.is(
            "Tab away clears the settings focus ring",
            !window.get_settings_focus_visible(),
            "settings_focus_visible is still true after leaving",
        );
    }
}

/// Start at login is a labelled, checkable switch whose checked state follows
/// the bound autostart flag.
fn scenario_autostart_switch_semantics(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    open_settings(window, binding);
    checks.eq(
        "Start at login switch exposes its accessible label",
        window.get_autostart_switch_label().to_string(),
        "Start at login".to_string(),
    );
    let initial = binding.borrow().autostart();
    checks.eq(
        "Start at login switch checked follows autostart",
        window.get_autostart_switch_checked(),
        initial,
    );
    // Tab from Close reaches Start at login at focus index 10 (8 Tabs).
    for _ in 0..8 {
        press(window, "\t");
    }
    checks.eq(
        "Tab 8 reaches Start at login",
        report(window),
        "settings:10".to_string(),
    );
    press(window, "\u{000a}"); // Return
    settle();
    checks.eq(
        "Enter toggles autostart from the switch",
        binding.borrow().autostart(),
        !initial,
    );
    checks.eq(
        "Start at login switch checked follows the toggle",
        window.get_autostart_switch_checked(),
        !initial,
    );
    checks.eq(
        "Start at login switch keeps its label after toggling",
        window.get_autostart_switch_label().to_string(),
        "Start at login".to_string(),
    );
    binding.borrow_mut().set_autostart(initial);
    sync(window, binding);
}

/// EQ band sliders expose the reference accessible name (`20 Hz band`) and
/// value text (`7 decibels`) rather than a positional "EQ band N (dB)".
fn scenario_eq_band_accessible_text(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    checks.eq(
        "EQ band 0 accessible label",
        window.invoke_eq_band_label(0).to_string(),
        "20 Hz band".to_string(),
    );
    checks.eq(
        "EQ band 20 accessible label",
        window.invoke_eq_band_label(20).to_string(),
        "2 kHz band".to_string(),
    );
    checks.eq(
        "EQ band 30 accessible label",
        window.invoke_eq_band_label(30).to_string(),
        "20 kHz band".to_string(),
    );
    checks.eq(
        "EQ band 0 accessible value text at 0 dB",
        window.invoke_eq_band_value_text(0).to_string(),
        "0 decibels".to_string(),
    );
    {
        let mut state = binding.borrow_mut();
        state.set_eq_gain(2, 7.0);
        state.set_eq_gain(5, -3.0);
    }
    sync(window, binding);
    checks.eq(
        "EQ band 2 accessible value text follows the gain",
        window.invoke_eq_band_value_text(2).to_string(),
        "7 decibels".to_string(),
    );
    checks.eq(
        "EQ band 5 accessible value text keeps the sign",
        window.invoke_eq_band_value_text(5).to_string(),
        "-3 decibels".to_string(),
    );
    checks.eq(
        "EQ band label model has 31 entries",
        window.get_eq_band_labels().row_count(),
        BAND_COUNT,
    );
    checks.eq(
        "EQ band value model has 31 entries",
        window.get_eq_band_value_texts().row_count(),
        BAND_COUNT,
    );
    checks.eq(
        "EQ band label model row 0 matches the caption",
        window
            .get_eq_band_labels()
            .row_data(0)
            .map(|v| v.to_string()),
        Some("20 Hz".to_string()),
    );
    checks.eq(
        "EQ band value model row 2 matches the gain",
        window
            .get_eq_band_value_texts()
            .row_data(2)
            .map(|v| v.to_string()),
        Some("7 decibels".to_string()),
    );
    reset(window, binding);
}

/// Toast messages are announced through a polite live region.
fn scenario_toast_live_region(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    reset(window, binding);
    checks.is(
        "Toast message is a polite live region",
        window.get_toast_polite_live(),
        "toast_polite_live is false",
    );
    binding
        .borrow_mut()
        .show_toast("Saved preset \"Evening listen\".");
    sync(window, binding);
    checks.is(
        "Toast becomes visible",
        window.get_toast_visible(),
        "toast_visible is false",
    );
    checks.eq(
        "Toast message is bound",
        window.get_toast_message().to_string(),
        "Saved preset \"Evening listen\".".to_string(),
    );
    checks.is(
        "Visible toast keeps the polite live region",
        window.get_toast_polite_live(),
        "toast_polite_live is false while showing",
    );
    binding.borrow_mut().clear_toast();
    sync(window, binding);
}

/// A scenario as a plain function pointer so it can cross threads.
type Scenario = fn(&AppWindow, &Rc<RefCell<UiBinding>>, &mut Checks);

struct Job {
    scenario: Scenario,
    reply: std::sync::mpsc::Sender<Result<(), String>>,
}

/// Run one scenario against a fresh window and report only its own failures.
///
/// Why a worker thread, and why no event loop: this harness never calls
/// `slint::run_event_loop*` or `process_events`. Scenarios only dispatch
/// logical `WindowEvent`s and call `update_timers_and_animations()`, so no
/// OS window is ever created -- the winit backend defers actual window
/// creation to `ensure_window`, which only runs from the event loop.
/// That makes sequential windows safe only on one thread, though:
/// in Slint 1.19.1 the platform context is a thread-local `OnceCell`
/// (`GLOBAL_CONTEXT` in `i-slint-core::context`), but the event-loop
/// proxy is a process-global `OnceCell` (`EVENTLOOP_PROXY` in
/// `i-slint-core::platform`). The first thread to create a window installs
/// the winit backend (building its single `winit::EventLoop`); a second
/// test thread then fails `set_platform` with `AlreadySet` and
/// `AppWindow::new()` errors. A mutex does not help -- it only serializes
/// threads, it does not give them the first thread's context.
///
/// So all 28 `#[test]` functions hand their scenario to one dedicated
/// worker thread, which creates a fresh window per scenario on its own
/// thread (where the platform was installed exactly once). Fresh-window
/// isolation is preserved; only the thread is shared.
static WORKER: std::sync::OnceLock<std::sync::mpsc::Sender<Job>> = std::sync::OnceLock::new();

fn run_one(scenario: Scenario) {
    let window = AppWindow::new().expect("create the Slint window");
    let binding = UiBinding::install(&window);
    window.show().expect("show the window");
    let mut checks = Checks::new();
    scenario(&window, &binding, &mut checks);
    checks.finish();
}

fn run_scenario(scenario: Scenario) {
    let sender = WORKER.get_or_init(|| {
        let (sender, receiver) = std::sync::mpsc::channel::<Job>();
        std::thread::spawn(move || {
            // Only this thread ever installs a platform or creates a
            // window, so the offscreen fallback (headless Linux) and the
            // winit backend are each installed at most once.
            support::use_offscreen_if_headless();
            while let Ok(job) = receiver.recv() {
                let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    run_one(job.scenario)
                }))
                .map_err(|payload| {
                    if let Some(message) = payload.downcast_ref::<&str>() {
                        (*message).to_string()
                    } else if let Some(message) = payload.downcast_ref::<String>() {
                        message.clone()
                    } else {
                        "scenario panicked".to_string()
                    }
                });
                let _ = job.reply.send(result);
            }
        });
        sender
    });
    let (reply, results) = std::sync::mpsc::channel();
    sender
        .send(Job { scenario, reply })
        .expect("send scenario to the view-test worker thread");
    if let Err(message) = results.recv().expect("worker thread reported a result") {
        panic!("{message}");
    }
}

fn scenario_update_settings_wrapper(
    window: &AppWindow,
    binding: &Rc<RefCell<UiBinding>>,
    checks: &mut Checks,
) {
    scenario_update_settings(window, binding, checks, &Rc::new(RefCell::new(0)));
}

#[test]
fn view_startup() {
    run_scenario(scenario_startup);
}

#[test]
fn view_settings_keyboard() {
    run_scenario(scenario_settings_keyboard);
}

#[test]
fn view_save_success() {
    run_scenario(scenario_save_success);
}

#[test]
fn view_save_escape() {
    run_scenario(scenario_save_escape);
}

#[test]
fn view_click_scoping() {
    run_scenario(scenario_click_scoping);
}

#[test]
fn view_background_unreachable() {
    run_scenario(scenario_background_unreachable);
}

#[test]
fn view_save_outside_click() {
    run_scenario(scenario_save_outside_click);
}

#[test]
fn view_save_escape_targets() {
    run_scenario(scenario_save_escape_targets);
}

#[test]
fn view_save_tab_wrap_disabled() {
    run_scenario(scenario_save_tab_wrap_disabled);
}

#[test]
fn view_save_tab_wrap_enabled() {
    run_scenario(scenario_save_tab_wrap_enabled);
}

#[test]
fn view_save_padding() {
    run_scenario(scenario_save_padding);
}

#[test]
fn view_settings_opener_return() {
    run_scenario(scenario_settings_opener_return);
}

#[test]
fn view_settings_focus_order() {
    run_scenario(scenario_settings_focus_order);
}

#[test]
fn view_update_settings() {
    run_scenario(scenario_update_settings_wrapper);
}

#[test]
fn view_eq_hit_areas() {
    run_scenario(scenario_eq_hit_areas);
}

#[test]
fn view_eq_click_arrows() {
    run_scenario(scenario_eq_click_arrows);
}

#[test]
fn view_eq_reset_icon() {
    run_scenario(scenario_eq_reset_icon);
}

#[test]
fn view_eq_focus_after_leave() {
    run_scenario(scenario_eq_focus_after_leave);
}

#[test]
fn view_modal_containment() {
    run_scenario(scenario_modal_containment);
}

#[test]
fn view_settings_close_opener() {
    run_scenario(scenario_settings_close_opener);
}

#[test]
fn view_preset_menu_keyboard() {
    run_scenario(scenario_preset_menu_keyboard);
}

#[test]
fn view_power_keyboard() {
    run_scenario(scenario_power_keyboard);
}

#[test]
fn view_eq_range_keys() {
    run_scenario(scenario_eq_range_keys);
}

#[test]
fn view_reset_focus_ring() {
    run_scenario(scenario_reset_focus_ring);
}

#[test]
fn view_header_focus_ring() {
    run_scenario(scenario_header_focus_ring);
}

#[test]
fn view_autostart_switch_semantics() {
    run_scenario(scenario_autostart_switch_semantics);
}

#[test]
fn view_eq_band_accessible_text() {
    run_scenario(scenario_eq_band_accessible_text);
}

#[test]
fn view_toast_live_region() {
    run_scenario(scenario_toast_live_region);
}
