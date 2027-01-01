//! View binding: real Slint callbacks <-> real `UiState`, plus local-only
//! menu/dialog state. Nothing here creates audio, files or devices.

use std::borrow::Cow;
use std::cell::{Cell, OnceCell, RefCell};
use std::collections::HashSet;
use std::fmt::Write;
use std::path::Path;
use std::rc::Rc;

use slint::winit_030::WinitWindowAccessor;
use slint::{ComponentHandle, Model, ModelRc, SharedString, VecModel};

use saucefx_core::session::PresetSession;
use saucefx_core::settings::ThemeMode;
use saucefx_core::state::{
    BAND_COUNT, EFFECT_COUNT, EFFECT_MAX, EFFECT_MIN, EQ_FREQ_MAX, EQ_FREQ_MIN, EQ_FREQUENCIES,
    EQ_GAIN_MAX, EQ_GAIN_MIN, EditError, UiState,
};
use saucefx_core::updates::UpdateStatus;

use crate::{AppWindow, MenuEntry, Palette};

/// The reference interface bundles Figtree; without registering it here the
/// Slint text falls back to a system font and every label renders
/// differently. Registered once, before the first paint.
fn register_ui_fonts() {
    use std::sync::Once;
    static REGISTER: Once = Once::new();
    REGISTER.call_once(|| {
        const FONTS: [(&str, &[u8]); 3] = [
            (
                "Figtree-Regular.ttf",
                include_bytes!(concat!(
                    env!("CARGO_MANIFEST_DIR"),
                    "/../../frontend/src/fonts/Figtree-Regular.ttf"
                )),
            ),
            (
                "Figtree-SemiBold.ttf",
                include_bytes!(concat!(
                    env!("CARGO_MANIFEST_DIR"),
                    "/../../frontend/src/fonts/Figtree-SemiBold.ttf"
                )),
            ),
            (
                "Figtree-Bold.ttf",
                include_bytes!(concat!(
                    env!("CARGO_MANIFEST_DIR"),
                    "/../../frontend/src/fonts/Figtree-Bold.ttf"
                )),
            ),
        ];
        // Shared fontique storage: registering on the returned collection
        // applies process-wide, so "Figtree" resolves like the reference UI.
        let mut collection = slint::fontique_012::shared_collection();
        for (_file, bytes) in FONTS {
            let blob =
                slint::fontique_012::fontique::Blob::new(std::sync::Arc::new(bytes.to_vec()));
            collection.register_fonts(blob, None);
        }
    });
}

/// Literal effect labels from `frontend/src/components/EffectRack.tsx`.
pub const EFFECT_NAMES: [&str; EFFECT_COUNT] = [
    "Clarity",
    "Ambience",
    "Surround",
    "Dynamic Boost",
    "Bass Boost",
];

/// `EQ_LABEL_INDICES` from `frontend/src/data.ts:49`.
pub const EQ_LABEL_INDICES: [usize; 11] = [0, 4, 7, 10, 13, 16, 18, 21, 24, 27, 30];

/// The compact captions those indices produce (20 Hz .. 20 kHz).
/// Full unit captions for all 31 bands (frontend/src/data.ts EQ_FREQUENCIES +
/// formatFrequency). Equalizer.tsx uses these for the hover/focus readout; the
/// eleven-entry EQ_LABELS list is only the sparse axis captions.
pub const EQ_FREQUENCY_CAPTIONS: [&str; BAND_COUNT] = [
    "20 Hz", "25 Hz", "31.5 Hz", "40 Hz", "50 Hz", "63 Hz", "80 Hz", "100 Hz", "125 Hz", "160 Hz",
    "200 Hz", "250 Hz", "315 Hz", "400 Hz", "500 Hz", "630 Hz", "800 Hz", "1 kHz", "1.3 kHz",
    "1.6 kHz", "2 kHz", "2.5 kHz", "3.1 kHz", "4 kHz", "5 kHz", "6.3 kHz", "8 kHz", "10 kHz",
    "12.5 kHz", "16 kHz", "20 kHz",
];

/// frontend/src/data.ts formatGain: one decimal, '+' only for positives and
/// exactly "0" at zero.
pub fn format_gain(value: f32) -> String {
    // data.ts uses Math.round(value * 10) / 10. JS Math.round is
    // floor(x + 0.5), so negative halves (-1.25) round towards +infinity
    // (-1.2), unlike Rust's f32::round which rounds away from zero.
    //
    // Widen to f64 before the multiply: doing it in f32 double-rounds and
    // disagrees with JS at exact halves of the decimal value (1.15f32 * 10
    // becomes 11.5f32, which JS rounds down to 1.1, not up to 1.2).
    let rounded = ((f64::from(value) * 10.0) + 0.5).floor() / 10.0;
    if rounded == 0.0 {
        return "0".into();
    }
    let mut text = format!("{rounded:.1}");
    if text.ends_with(".0") {
        text.truncate(text.len() - 2);
    }
    if rounded > 0.0 {
        format!("+{text}")
    } else {
        text
    }
}

pub const EQ_LABELS: [&str; 11] = [
    "20", "50", "100", "200", "400", "800", "1.3k", "2.5k", "5k", "10k", "20k",
];

/// Normalised x positions of those captions: `(index + 0.5) / 31`.
pub const EQ_LABEL_POSITIONS: [f32; 11] = [
    0.5 / 31.0,
    4.5 / 31.0,
    7.5 / 31.0,
    10.5 / 31.0,
    13.5 / 31.0,
    16.5 / 31.0,
    18.5 / 31.0,
    21.5 / 31.0,
    24.5 / 31.0,
    27.5 / 31.0,
    30.5 / 31.0,
];

/// Spectrum bands (`Spectrum.tsx` BAND_COUNT).
pub const SPECTRUM_BANDS: usize = 10;

/// History slots kept per band (`Spectrum.tsx` HISTORY).
pub const SPECTRUM_HISTORY: usize = 10;

/// Bars drawn per frame: ten bands of ten history slots.
pub const SPECTRUM_SLOTS: usize = SPECTRUM_BANDS * SPECTRUM_HISTORY;

/// Idle bar alpha once the reference 1200 ms activity window lapses.
pub const SPECTRUM_IDLE_ALPHA: f32 = 0.78;

/// Activity window in milliseconds (`Spectrum.tsx` live check).
pub const SPECTRUM_ACTIVE_MS: u64 = 1200;

/// How long a toast stays up. `App.tsx` clears it after 2800 ms; the same
/// window here keeps the native UI's messages from outliving their action.
pub const TOAST_DURATION_MS: u64 = 2800;

/// The Rose accent App.tsx falls back to when custom accents are off/invalid.
pub const ACCENT_ROSE: u32 = 0xfff2_486f;

/// The six accents shipped by `frontend/src/data.ts`.
pub const ACCENTS: [(u32, &str); 6] = [
    (ACCENT_ROSE, "Rose"),
    (0xff3b_82f6, "Blue"),
    (0xff2f_a572, "Green"),
    (0xff12_a8a0, "Teal"),
    (0xffd4_922a, "Amber"),
    (0xff8b_7cf6, "Violet"),
];

/// Chart geometry, kept identical to `Layout` in `ui/palette.slint`; the layout
/// test compares both sides so the curve cannot drift from the drawn chart.
pub mod geometry {
    /// Width of the drawn chart, matching `Layout.eq-chart-width`.
    pub const EQ_CHART_WIDTH: f32 = 675.0;
    /// Height of the drawn chart, matching `Layout.eq-chart-height`.
    pub const EQ_CHART_HEIGHT: f32 = 186.0;
    /// Virtual coordinate space of the trace (`Equalizer.tsx` VIEW_WIDTH).
    pub const EQ_VIEW_WIDTH: f32 = 1000.0;
    /// Virtual height of the trace (`Equalizer.tsx` VIEW_HEIGHT).
    pub const EQ_VIEW_HEIGHT: f32 = 200.0;
    /// y of +12 dB (`Equalizer.tsx` TOP).
    pub const EQ_PLOT_TOP: f32 = 12.0;
    /// y of -12 dB (`Equalizer.tsx` BOTTOM).
    pub const EQ_PLOT_BOTTOM: f32 = 188.0;
}

/// Outcome of a view edit, so a disabled or invalid edit is never a silent
/// success.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EditOutcome {
    /// The requested slider position was accepted, including repeat events.
    Applied,
    /// Processing is off, so editing is disabled; the stored value is untouched.
    PoweredOff,
    /// The index is outside the bound control.
    OutOfRange,
    /// The value was NaN or infinite.
    NotFinite,
    /// The value is outside the control's range.
    Clamped,
}

impl EditOutcome {
    fn from_error(error: EditError) -> Self {
        match error {
            EditError::EffectIndex(_) | EditError::BandIndex(_) => Self::OutOfRange,
            EditError::NonFiniteEffect
            | EditError::NonFiniteGain
            | EditError::NonFiniteFrequency => Self::NotFinite,
            EditError::EffectOutOfRange
            | EditError::GainOutOfRange
            | EditError::FrequencyOutOfRange => Self::Clamped,
        }
    }
}

/// One preset fixture: the values a preset choice applies, plus the .fac
/// path for real library rows ("" for the synthetic preview fixtures).
#[derive(Clone, Debug, PartialEq)]
pub struct PresetFixture {
    /// Row label, e.g. `Default` or `Factsoft 3`.
    pub label: String,
    /// Factory library entry, as opposed to an in-memory saved preset.
    pub factory: bool,
    /// Five effect values on the 0..10 view scale.
    pub effects: [f32; EFFECT_COUNT],
    /// Thirty-one EQ gains in dB.
    pub eq: [f32; BAND_COUNT],
    /// Absolute .fac path the fixture was loaded from ("" for synthetic).
    pub path: String,
}

impl PresetFixture {
    /// Flat preset: every effect and band at zero.
    pub fn flat(label: &str, factory: bool) -> Self {
        Self {
            label: label.to_string(),
            factory,
            effects: [0.0; EFFECT_COUNT],
            eq: [0.0; BAND_COUNT],
            path: String::new(),
        }
    }
}

/// `factory_count` from `.hermes/operator/backend-baseline.json`: Default plus
/// the twelve Factsoft files.
pub const FACTORY_PRESET_COUNT: usize = 13;

/// Public factory names from line 3 of the thirteen protected `.fac` files
/// (Default, General, Music, Voice, Volume Boost, Gaming, Classic Processing,
/// Light Processing, Bass Boost, Streaming Video, Movies, TV, Transcription).
/// The effect/EQ values below are a controlled test fixture, not factory data.
pub const FACTORY_NAMES: [&str; FACTORY_PRESET_COUNT] = [
    "Default",
    "General",
    "Music",
    "Voice",
    "Volume Boost",
    "Gaming",
    "Classic Processing",
    "Light Processing",
    "Bass Boost",
    "Streaming Video",
    "Movies",
    "TV",
    "Transcription",
];

/// Synthetic values over the real public factory names. Used only to prove
/// selection/reset behaviour identically in tests and preview captures.
pub fn factory_fixtures() -> Vec<PresetFixture> {
    let mut presets = vec![PresetFixture::flat(FACTORY_NAMES[0], true)];
    for number in 1..=12u32 {
        let effects: [f32; EFFECT_COUNT] =
            std::array::from_fn(|index| ((number * (index as u32 + 2)) % 11) as f32);
        let eq: [f32; BAND_COUNT] = std::array::from_fn(|band| {
            let distance = band as f32 - 15.0;
            let curve = (number as f32 * 0.55).sin() * 6.0 * (-(distance * distance) / 90.0).exp();
            curve.round().clamp(-12.0, 12.0)
        });
        presets.push(PresetFixture {
            label: FACTORY_NAMES[number as usize].to_string(),
            factory: true,
            effects,
            eq,
            path: String::new(),
        });
    }
    presets
}

/// One local menu row (preset or output).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MenuRow {
    /// Row text.
    pub label: String,
    /// Secondary text (`""` when unused).
    pub detail: String,
    /// Group heading row.
    pub is_group: bool,
    /// Disabled row, not selectable.
    pub disabled: bool,
    /// Device name an output row routes to ("" elsewhere); passed to the
    /// engine verbatim, like the fxpw_set_output contract.
    pub output_name: String,
    /// Port an output row routes to ("" elsewhere).
    pub output_port: String,
    /// Direct playback is an action, independent of any physical sink name.
    pub direct_playback: bool,
}

impl MenuRow {
    fn entry(label: &str, detail: &str) -> Self {
        Self {
            label: label.to_string(),
            detail: detail.to_string(),
            is_group: false,
            disabled: false,
            output_name: String::new(),
            output_port: String::new(),
            direct_playback: false,
        }
    }

    /// Group heading row.
    pub fn group(label: &str) -> Self {
        Self {
            label: label.to_string(),
            detail: String::new(),
            is_group: true,
            disabled: false,
            output_name: String::new(),
            output_port: String::new(),
            direct_playback: false,
        }
    }

    /// Bypass processing without losing the saved physical output.
    pub fn direct() -> Self {
        Self {
            direct_playback: true,
            ..Self::entry("Direct playback", "Use system output without SauceFX")
        }
    }

    /// A selectable output row that routes to a concrete device/port.
    pub fn output(label: &str, detail: &str, device: &str, port: &str, available: bool) -> Self {
        Self {
            label: label.to_string(),
            detail: detail.to_string(),
            is_group: false,
            disabled: !available,
            output_name: device.to_string(),
            output_port: port.to_string(),
            direct_playback: false,
        }
    }
}

/// Connection type from a sink identity (React `outputDisplay`,
/// Selectors.tsx:129-130): USB sinks are `alsa_output.usb-*`, Bluetooth
/// sinks are `bluez_output.*`. Anything else has no inferred type.
pub fn connection_type(device: &str) -> Option<&'static str> {
    if device.starts_with("alsa_output.usb-") {
        Some("USB audio")
    } else if device.starts_with("bluez_output.") {
        Some("Bluetooth audio")
    } else {
        None
    }
}

/// Label for a saved (preferred but disconnected) device whose only
/// identity is its raw sink name (React Selectors.tsx:134-137).
pub fn saved_label(device: &str) -> &'static str {
    match connection_type(device) {
        Some("USB audio") => "Saved USB device",
        Some("Bluetooth audio") => "Saved Bluetooth device",
        _ => "Saved audio device",
    }
}

/// Strip one trailing profile suffix from a device description, matching
/// the React `deviceDisplay` regex (Selectors.tsx:96): ` Analog Stereo`,
/// ` Analog Mono`, ` Digital Stereo` (optionally ` (…)`), or
/// ` Analog|Digital Surround …`.
fn scrub_profile_suffix(device: &str) -> String {
    // Slice the original UTF-8 using offsets from this ASCII profile match.
    let lower = device.to_ascii_lowercase();
    for suffix in [" analog stereo", " analog mono"] {
        if let Some(stripped) = lower.strip_suffix(suffix) {
            return device[..stripped.len()].to_string();
        }
    }
    if let Some(stripped) = lower.strip_suffix(" digital stereo") {
        return device[..stripped.len()].to_string();
    }
    if let Some(index) = lower.find(" digital stereo (") {
        if lower.ends_with(')') {
            return device[..index].to_string();
        }
    }
    for prefix in [" analog surround ", " digital surround "] {
        if let Some(index) = lower.find(prefix) {
            return device[..index].trim_end().to_string();
        }
    }
    device.to_string()
}

/// Display rewrite for one raw producer string (`port — description`,
/// or just the description), matching React `deviceDisplay`
/// (Selectors.tsx:92-110). Returns `(label, detail)`.
pub fn device_display(raw: &str) -> (String, String) {
    let (port, device_raw) = match raw.split_once(" — ") {
        Some((port, device)) => (port, device),
        None => ("", raw),
    };
    let device = scrub_profile_suffix(device_raw);
    if device.starts_with("alsa_output.") || device.starts_with("bluez_output.") {
        let label = if device.starts_with("alsa_output.usb-") {
            "USB audio device"
        } else if device.starts_with("bluez_output.") {
            "Bluetooth audio device"
        } else {
            "Audio device"
        };
        return (label.to_string(), "Audio output".to_string());
    }
    let built_in = device.eq_ignore_ascii_case("built-in audio")
        || device.eq_ignore_ascii_case("built in audio");
    if built_in
        && (port.is_empty()
            || ["line out", "speaker", "speakers", "analog output"]
                .iter()
                .any(|name| port.eq_ignore_ascii_case(name)))
    {
        return ("Speakers".to_string(), "Built-in audio".to_string());
    }
    if built_in
        && (port.eq_ignore_ascii_case("headphone") || port.eq_ignore_ascii_case("headphones"))
    {
        return (
            "Headphones".to_string(),
            "Built-in headphone jack".to_string(),
        );
    }
    if port.to_lowercase().contains("hdmi") || port.to_lowercase().contains("displayport") {
        return (
            port.to_string(),
            if built_in {
                "Monitor or TV audio".to_string()
            } else {
                device
            },
        );
    }
    if port.is_empty()
        || ["analog output", "analog stereo output", "output"]
            .iter()
            .any(|name| port.eq_ignore_ascii_case(name))
    {
        return (device, "Audio output".to_string());
    }
    if built_in {
        (port.to_string(), "Built-in audio".to_string())
    } else {
        (format!("{device} — {port}"), "Audio output".to_string())
    }
}

/// Full output-row display rewrite (React `outputDisplay`,
/// Selectors.tsx:112-146) for a concrete device row: raw producer
/// string, sink identity, and availability. Raw sink-name labels become
/// saved-device names; unavailable rows get the not-connected detail.
pub fn output_display(raw: &str, device: &str, available: bool) -> (String, String) {
    let (mut label, mut detail) = device_display(raw);
    let connection = connection_type(device);
    if raw.starts_with("alsa_output.") || raw.starts_with("bluez_output.") {
        label = saved_label(device).to_string();
    }
    if let Some(connection) = connection {
        detail = connection.to_string();
    }
    if !available {
        detail = if label == "Headphones" {
            "Plug in wired headphones to use".to_string()
        } else {
            "Connect this device to use".to_string()
        };
    }
    (label, detail)
}

/// Automatic row caption (React Selectors.tsx:115-121). `active` is the
/// raw active-device string, or `None` when no device is active
/// ("Waiting for…" state).
pub fn automatic_detail(active: Option<&str>) -> String {
    match active {
        None | Some("") => "No audio device connected".to_string(),
        Some(raw) if raw.starts_with("Waiting for") => "No audio device connected".to_string(),
        Some("Follows connected audio devices") => {
            "Chooses a connected headset or speakers".to_string()
        }
        Some(raw) => format!("Using {} · switches automatically", device_display(raw).0),
    }
}

/// Disconnected preferred-device detail (React Selectors.tsx:138-142).
/// `fallback` is the rewritten label of the device in use, if any.
pub fn disconnected_detail(fallback: Option<&str>) -> String {
    match fallback {
        Some(label) => format!("Not connected · using {label}"),
        None => "Not connected · no other audio device available".to_string(),
    }
}

/// Rows plus the values behind each value row, aligned by index.
#[derive(Clone, Debug)]
pub struct SceneCatalog {
    /// Preset rows: FACTORY group, CUSTOM group, then the save action.
    pub presets: Vec<MenuRow>,
    /// Values for each row (`None` for groups and the save action).
    pub preset_values: Vec<Option<PresetFixture>>,
    /// Output rows, including disabled entries.
    pub outputs: Vec<MenuRow>,
}

impl SceneCatalog {
    fn build(fixtures: impl IntoIterator<Item = PresetFixture>, outputs: Vec<MenuRow>) -> Self {
        // The per-fixture flag is authoritative: the host scans factory and
        // user directories into one list, and preview saves carry
        // `factory: false`. Grouping by the flag keeps the CUSTOM group
        // correct no matter which argument a fixture arrived in.
        let (factory_items, custom_items): (Vec<_>, Vec<_>) =
            fixtures.into_iter().partition(|fixture| fixture.factory);
        let capacity = factory_items.len() + custom_items.len() + 3;
        let mut presets = Vec::with_capacity(capacity);
        let mut preset_values = Vec::with_capacity(capacity);
        presets.push(MenuRow::group("FACTORY"));
        preset_values.push(None);
        for fixture in factory_items {
            presets.push(MenuRow::entry(&fixture.label, ""));
            preset_values.push(Some(fixture));
        }
        if !custom_items.is_empty() {
            presets.push(MenuRow::group("CUSTOM"));
            preset_values.push(None);
            for fixture in custom_items {
                presets.push(MenuRow::entry(&fixture.label, "Custom"));
                preset_values.push(Some(fixture));
            }
        }
        presets.push(MenuRow::entry("Save current\u{2026}", ""));
        preset_values.push(None);

        Self {
            presets,
            preset_values,
            outputs,
        }
    }
}

impl Default for SceneCatalog {
    fn default() -> Self {
        Self::build(
            factory_fixtures(),
            vec![
                MenuRow::group("WITH SAUCEFX EFFECTS"),
                MenuRow::output("Automatic", "No audio device connected", "", "", true),
                MenuRow::output(
                    "Test speakers",
                    "Built-in audio",
                    "alsa_output.test-speakers",
                    "",
                    true,
                ),
                MenuRow::output(
                    "Test headphones",
                    "Built-in headphone jack",
                    "alsa_output.test-headphones",
                    "",
                    true,
                ),
                MenuRow::group("WITHOUT EFFECTS"),
                MenuRow::direct(),
            ],
        )
    }
}

/// Ten bands of ten history slots, updated with the exact FxVisualizer loop:
/// for each band, read `row[step + 1]` and copy it to both `row[step]` and
/// `row[9 - step]` before writing the new frame into the middle slot. The
/// read-before-write order is what makes one impulse travel outward as
/// `5 -> 4/5 -> 3/6 -> 2/7 -> 1/8 -> 0/9 -> gone`.
#[derive(Clone, Debug, PartialEq)]
pub struct SpectrumHistory {
    rows: [[f32; SPECTRUM_HISTORY]; SPECTRUM_BANDS],
    last_active_ms: Option<u64>,
}

impl Default for SpectrumHistory {
    fn default() -> Self {
        Self {
            rows: [[0.0; SPECTRUM_HISTORY]; SPECTRUM_BANDS],
            last_active_ms: None,
        }
    }
}

impl SpectrumHistory {
    /// Shift both halves outward, then place the new band values in the centre.
    pub fn push(&mut self, values: &[f32; SPECTRUM_BANDS], now_ms: u64) {
        for (band, row) in self.rows.iter_mut().enumerate() {
            for step in 0..SPECTRUM_HISTORY / 2 {
                let next = row[step + 1];
                row[step] = next;
                row[SPECTRUM_HISTORY - 1 - step] = next;
            }
            let value = values[band];
            row[SPECTRUM_HISTORY / 2] = if value.is_finite() {
                value.clamp(0.0, 1.0)
            } else {
                0.0
            };
            // Even silence advances the history, but never renews the activity timer.
            if row[SPECTRUM_HISTORY / 2] > 0.0 {
                self.last_active_ms = Some(now_ms);
            }
        }
    }

    /// Drop every slot, as power-off does.
    pub fn clear(&mut self) {
        self.rows = [[0.0; SPECTRUM_HISTORY]; SPECTRUM_BANDS];
        self.last_active_ms = None;
    }

    /// Flat band-major bar heights: `band * 10 + step`.
    pub fn bars(&self) -> [f32; SPECTRUM_SLOTS] {
        std::array::from_fn(|index| self.rows[index / SPECTRUM_HISTORY][index % SPECTRUM_HISTORY])
    }

    /// `1.0` while a frame arrived within the last 1200 ms, else `0.78`.
    pub fn alpha(&self, now_ms: u64) -> f32 {
        match self.last_active_ms {
            Some(at) if now_ms >= at && now_ms - at < SPECTRUM_ACTIVE_MS => 1.0,
            _ => SPECTRUM_IDLE_ALPHA,
        }
    }

    /// Timestamp of the last pushed frame, if any.
    pub fn last_active_ms(&self) -> Option<u64> {
        self.last_active_ms
    }
}

/// Forwarding sink for the real engine behind the binding. The preview and
/// the tests run without one; the host binary installs an implementation
/// that pushes every applied change to the DfxDsp/PipeWire engine. All calls
/// stay on the Slint event-loop thread, like the fxpw_* contract.
pub trait Engine: 'static {
    /// Power (bypass) state.
    fn apply_power(&mut self, on: bool);
    /// One effect value on the UI's 0..10 scale.
    fn apply_effect(&mut self, index: usize, value: f32);
    /// One EQ centre in Hz and its gain in dB, including recovered layouts.
    fn apply_eq_band(&mut self, index: usize, hz: f32, gain: f32);
    /// Remember the physical device/port without enabling SauceFX routing.
    fn set_output_preference(&mut self, name: &str, port: &str) -> bool;
    /// An empty name selects Automatic when routed. Direct playback uses routed=false.
    /// Return false when the engine rejected the change.
    fn apply_output(&mut self, name: &str, port: &str, routed: bool) -> bool;
    /// A successful selection can still be waiting on the desktop audio service.
    fn output_pending(&self) -> bool {
        false
    }
    /// Actual EQ centres after loading the current preset, when available.
    fn band_freqs(&self) -> &[f32] {
        &[]
    }
    /// Load a .fac file into the engine. Returns the resulting live effect
    /// and EQ values so the view state mirrors the engine exactly.
    fn load_preset(&mut self, path: &str) -> Option<([f32; EFFECT_COUNT], [f32; BAND_COUNT])>;
}

/// The whole preview state: applied audio settings plus view-only selection,
/// dialog and synthetic spectrum data.
#[derive(Clone)]
pub struct UiBinding {
    state: UiState,
    catalog: SceneCatalog,
    saved_presets: Vec<PresetFixture>,
    selected_preset: Option<usize>,
    recovered_preset: Option<(String, String)>,
    selected_output: usize,
    theme: ThemeMode,
    accent: u32,
    custom_accent: bool,
    selected_accent: usize,
    autostart: bool,
    first_listen_hinted: bool,
    update_status: UpdateStatus,
    history: SpectrumHistory,
    preset_open: bool,
    output_open: bool,
    settings_open: bool,
    save_open: bool,
    save_name: String,
    /// Built once for a Save dialog, then dropped when it closes.
    save_names: OnceCell<HashSet<String>>,
    active_eq_band: Option<usize>,
    /// Host-reported audio link state: false while the engine rebuilds its
    /// session after an audio-server restart (fxpw_is_connected).
    audio_connected: bool,
    toast: Option<String>,
    /// When the showing toast was posted (0 = nothing showing). Used to expire
    /// it after [`TOAST_DURATION_MS`], like the reference's 2800 ms timer.
    toast_since_ms: u64,
    /// The one-shot timer that expires the toast. Held here because Slint
    /// stops a timer whose handle is dropped. `Rc` keeps `UiBinding: Clone`.
    toast_timer: RefCell<Option<Rc<slint::Timer>>>,
    /// Real engine sink, when the host installed one.
    engine: Option<Rc<RefCell<dyn Engine>>>,
    /// Outer None means the library changed or a new window attached.
    /// Inner None means the current model has no selected preset.
    synced_preset: Cell<Option<Option<usize>>>,
    /// Keep output identities to restore the highlight across hotplug.
    menu_cache_output: RefCell<(Vec<MenuRow>, usize)>,
}

/// The host's rescans return factory and user files in one list with a
/// `factory` flag per fixture; `SceneCatalog::build` groups by that flag.
impl Default for UiBinding {
    fn default() -> Self {
        Self::new()
    }
}

impl UiBinding {
    /// A fresh preview: power on, flat EQ, `Default` preset, `Test speakers`.
    pub fn new() -> Self {
        Self {
            state: UiState::new(),
            catalog: SceneCatalog::default(),
            saved_presets: Vec::new(),
            selected_preset: Some(1),
            recovered_preset: None,
            selected_output: 1,
            theme: ThemeMode::Dark,
            accent: ACCENT_ROSE,
            custom_accent: false,
            selected_accent: 0,
            autostart: true,
            first_listen_hinted: false,
            update_status: UpdateStatus::Ready,
            history: SpectrumHistory::default(),
            preset_open: false,
            output_open: false,
            settings_open: false,
            save_open: false,
            save_name: String::new(),
            save_names: OnceCell::new(),
            active_eq_band: None,
            audio_connected: true,
            toast: None,
            toast_since_ms: 0,
            toast_timer: RefCell::new(None),
            engine: None,
            synced_preset: Cell::new(None),
            menu_cache_output: RefCell::new((Vec::new(), 0)),
        }
    }

    /// Install the real engine sink. After this, every applied power/effect/
    /// EQ/output/preset change is forwarded to the engine as well.
    pub fn set_engine(&mut self, engine: Rc<RefCell<dyn Engine>>) {
        self.engine = Some(engine);
    }

    /// Replace the synthetic catalog with real preset/output rows. `fixtures`
    /// carries every scanned .fac fixture; each fixture's `factory` flag picks
    /// FACTORY vs CUSTOM. `saved` carries preview-only in-memory saves.
    pub fn install_catalog(
        &mut self,
        fixtures: Vec<PresetFixture>,
        saved: Vec<PresetFixture>,
        outputs: Vec<MenuRow>,
        selected_output: usize,
    ) {
        self.replace_catalog(SceneCatalog::build(
            fixtures.into_iter().chain(saved),
            outputs,
        ));
        self.selected_preset = self.catalog.preset_values.iter().position(Option::is_some);
        self.recovered_preset = None;
        self.selected_output = selected_output;
    }

    fn replace_catalog(&mut self, catalog: SceneCatalog) {
        self.catalog = catalog;
        self.synced_preset.set(None);
        self.save_names.take();
    }

    /// Restore the saved output identity, even when the device is disconnected.
    pub fn restore_output(&mut self, name: &str, port: &str, routed: bool) {
        self.state.set_output_preference(name, port);
        self.state.set_active_output("", "", routed);
        self.refresh_outputs(self.catalog.outputs.clone(), None);
        if let Some(engine) = &self.engine {
            let mut engine = engine.borrow_mut();
            let accepted = if routed {
                engine.apply_output(name, port, true)
            } else {
                let remembered = engine.set_output_preference(name, port);
                engine.apply_output("", "", false) && remembered
            };
            let pending = accepted && engine.output_pending();
            drop(engine);
            self.report_output_result(accepted, pending);
        }
    }

    fn report_output_result(&mut self, accepted: bool, pending: bool) {
        if !accepted {
            self.show_toast("Could not switch the audio output. Check your device and try again.");
        } else if pending {
            self.show_toast("Audio is reconnecting. SauceFX will retry the output switch.");
        }
    }

    /// Refresh device rows without applying routing or changing audio edits.
    /// `active` is the engine's active output (name, port), if any; it names the
    /// device actually carrying audio in disconnected fallback details.
    pub fn refresh_outputs(
        &mut self,
        mut outputs: Vec<MenuRow>,
        active: Option<&(String, String)>,
    ) -> bool {
        let preference = self.state.output();
        let name = preference.preferred_name.as_str();
        let matches = |row: &MenuRow| {
            if !preference.routed {
                return row.direct_playback;
            }
            !row.is_group
                && !row.direct_playback
                && row.output_name == name
                && (name.is_empty()
                    || preference.preferred_port.is_empty()
                    || row.output_port.is_empty()
                    || row.output_port == preference.preferred_port)
        };
        let selected = outputs.iter().position(matches).unwrap_or_else(|| {
            if preference.routed && !name.is_empty() {
                let mut missing = self
                    .catalog
                    .outputs
                    .iter()
                    .find(|row| matches(row))
                    .cloned()
                    .unwrap_or_else(|| {
                        MenuRow::output(name, "", name, &preference.preferred_port, false)
                    });
                missing.disabled = true;
                let index = outputs
                    .iter()
                    .position(|row| row.is_group && row.label == "WITHOUT EFFECTS")
                    .unwrap_or(outputs.len());
                outputs.insert(index, missing);
                index
            } else {
                outputs
                    .iter()
                    .position(|row| !row.is_group && !row.disabled)
                    .unwrap_or(0)
            }
        });
        // A preferred device that is present but unavailable keeps its
        // rewritten label; its detail names the fallback in use
        // (React Selectors.tsx:138-142), overriding the generic
        // not-connected detail.
        if preference.routed && !name.is_empty() {
            // Match the live port when known. An empty device means no
            // active output, not the Automatic menu row.
            let fallback = active.and_then(|(device, port)| {
                outputs
                    .iter()
                    .find(|row| {
                        !device.is_empty()
                            && !row.is_group
                            && !row.direct_playback
                            && !row.disabled
                            && row.output_name == *device
                            && (port.is_empty() || row.output_port == *port)
                    })
                    .map(|row| row.label.clone())
            });
            if let Some(row) = outputs.get_mut(selected) {
                if row.disabled && row.output_name == name {
                    if row.label == name
                        && (name.starts_with("alsa_output.") || name.starts_with("bluez_output."))
                    {
                        row.label = saved_label(name).to_string();
                    }
                    row.detail = disconnected_detail(fallback.as_deref());
                }
            }
        }
        if self.catalog.outputs == outputs && self.selected_output == selected {
            return false;
        }
        self.catalog.outputs = outputs;
        self.selected_output = selected;
        true
    }

    /// Path of the selected preset fixture ("" for synthetic rows).
    pub fn selected_preset_path(&self) -> &str {
        if let Some((path, _)) = &self.recovered_preset {
            return path;
        }
        self.selected_fixture()
            .map_or("", |fixture| fixture.path.as_str())
    }

    fn selected_fixture(&self) -> Option<&PresetFixture> {
        self.catalog
            .preset_values
            .get(self.selected_preset?)?
            .as_ref()
    }

    /// Index of the currently selected output row.
    pub fn selected_output(&self) -> usize {
        self.selected_output
    }

    /// Catalog index of the preset fixture with this exact .fac path.
    pub fn find_preset_by_path(&self, path: &str) -> Option<usize> {
        if path.is_empty() {
            return None;
        }
        self.catalog
            .preset_values
            .iter()
            .position(|value| value.as_ref().is_some_and(|fixture| fixture.path == path))
    }

    /// Catalog index of the preset whose .fac file name matches `basename`,
    /// for the session's factory relocation rule.
    pub fn find_preset_by_basename(&self, basename: &str) -> Option<usize> {
        if basename.is_empty() {
            return None;
        }
        self.catalog.preset_values.iter().position(|value| {
            value.as_ref().is_some_and(|fixture| {
                fixture.factory
                    && Path::new(&fixture.path)
                        .file_name()
                        .is_some_and(|name| name.eq_ignore_ascii_case(basename))
            })
        })
    }

    fn forward_power(&self) {
        if let Some(engine) = &self.engine {
            engine.borrow_mut().apply_power(self.state.power());
        }
    }

    fn forward_effect(&self, index: usize) {
        if let Some(engine) = &self.engine
            && let Some(value) = self.state.effect(index)
        {
            engine.borrow_mut().apply_effect(index, value);
        }
    }

    fn forward_eq_gain(&self, index: usize) {
        if let Some(engine) = &self.engine
            && let Some(hz) = self.state.eq_frequency(index)
            && let Some(gain) = self.state.eq_gain(index)
        {
            engine.borrow_mut().apply_eq_band(index, hz, gain);
        }
    }

    /// The bounded state behind the view.
    pub fn state(&self) -> &UiState {
        &self.state
    }

    /// Processing enabled?
    pub fn power(&self) -> bool {
        self.state.power()
    }

    /// All five effect values on the view's 0..10 scale.
    pub fn effects(&self) -> [f32; EFFECT_COUNT] {
        std::array::from_fn(|index| self.state.effect(index).unwrap_or(0.0))
    }

    /// All 31 EQ gains in dB.
    pub fn eq_gains(&self) -> [f32; BAND_COUNT] {
        std::array::from_fn(|index| self.state.eq_gain(index).unwrap_or(0.0))
    }

    pub fn active_eq_band(&self) -> Option<usize> {
        self.active_eq_band
    }

    /// Hover/focus target for the EQ caption. `None` restores the default
    /// subtitle, exactly like `Equalizer.tsx` clearing `activeBand`.
    pub fn set_active_eq_band(&mut self, band: Option<usize>) {
        self.active_eq_band = band.filter(|index| *index < BAND_COUNT);
    }

    pub fn eq_readout(&self) -> String {
        let Some(band) = self.active_eq_band else {
            return String::new();
        };
        format!(
            "{} · {} dB",
            self.frequency_label(band, false),
            format_gain(self.state.eq_gain(band).unwrap_or(0.0))
        )
    }

    fn frequency_label(&self, band: usize, compact: bool) -> Cow<'static, str> {
        let hz = self
            .state
            .eq_frequency(band)
            .unwrap_or(EQ_FREQUENCIES[band]);
        if hz == EQ_FREQUENCIES[band] {
            if compact && let Some(i) = EQ_LABEL_INDICES.iter().position(|&i| i == band) {
                return EQ_LABELS[i].into();
            }
            return EQ_FREQUENCY_CAPTIONS[band].into();
        }
        match (hz >= 1000.0, compact) {
            (true, true) => format!("{}k", (hz / 100.0).round() / 10.0),
            (true, false) => format!("{} kHz", hz / 1000.0),
            (false, true) => format!("{}", (hz * 10.0).round() / 10.0),
            (false, false) => format!("{hz} Hz"),
        }
        .into()
    }

    /// Load preset/session values verbatim, exactly as the v0.2.4 frontend
    /// did. Preset and session EQ gains are real engine values, not slider
    /// steps, so a finite in-range fractional gain is never snapped: the
    /// view, the applied baseline, the DSP forward and every reset keep the
    /// original value. Only manual slider edits quantise to whole dB.
    pub fn apply_captured_values(&mut self, effects: &[f32], eq: &[f32]) -> bool {
        if !self.restore_live_values(effects, eq) {
            return false;
        }
        self.state.mark_applied();
        true
    }

    /// Restore the selected preset, unsaved session values and bypass switch.
    pub fn restore_session(&mut self, session: &PresetSession) -> bool {
        // Validate the entire snapshot before any preset can alter the live engine.
        let Some(freqs) = session.eq_freqs.get(..session.eq_bands) else {
            return false;
        };
        let gains = &session.eq_gains[..session.eq_bands];
        if freqs.is_empty()
            || freqs
                .iter()
                .any(|hz| !(EQ_FREQ_MIN..=EQ_FREQ_MAX).contains(hz))
            || gains
                .iter()
                .any(|gain| !(EQ_GAIN_MIN..=EQ_GAIN_MAX).contains(gain))
            || session
                .effects
                .iter()
                .any(|value| !(EFFECT_MIN..=EFFECT_MAX).contains(value))
        {
            return false;
        }
        let basename = session
            .factory_preset_basename()
            .or_else(|| session.preset_path.is_empty().then_some("Default.fac"));
        let index = self
            .find_preset_by_path(&session.preset_path)
            .or_else(|| basename.and_then(|name| self.find_preset_by_basename(name)));
        let loaded = index.is_some_and(|i| self.load_preset_row(i));
        let mut centers = self.state.eq_frequencies();
        if !loaded && basename.is_none() && freqs.len() == BAND_COUNT {
            // A moved custom file can leave the session as the only copy of
            // its frequency layout. Keep every band, even coincident ones.
            centers.copy_from_slice(freqs);
        }
        let eq = if freqs == centers {
            // FAC allows reordered and even coincident centres. Matching
            // layouts carry independent gains for those physical bands.
            std::array::from_fn(|i| gains[i])
        } else {
            let mut curve: Vec<_> = freqs.iter().copied().zip(gains.iter().copied()).collect();
            curve.sort_by(|a, b| a.0.total_cmp(&b.0));
            centers.map(|hz| interpolate_gain(&curve, hz))
        };
        if loaded {
            // FAC stores 7-bit MIDI controls while session files keep six
            // decimal digits. Reconcile each matching control separately so a
            // real unsaved edit elsewhere still has its original reset target.
            for (i, value) in session.effects.iter().copied().enumerate() {
                let midi = (value / 10.0 * 127.0).round() * 10.0 / 127.0;
                if self.state.effect(i).is_some_and(|base| {
                    (base - midi).abs() < 0.00001 || (base - value).abs() < 0.000001
                }) {
                    let _ = self.state.set_effect(i, value);
                }
            }
            for (i, gain) in eq.iter().copied().enumerate() {
                if self
                    .state
                    .eq_gain(i)
                    .is_some_and(|base| (base - gain).abs() < 0.000001)
                {
                    let _ = self.state.set_eq_gain(i, gain);
                }
            }
            self.state.mark_applied();
        }
        if !self.restore_values(&session.effects, &eq, centers) {
            return false;
        }
        if !loaded {
            // The snapshot is the only available reset baseline. Preserve the
            // missing file's identity across rescans and future autosaves.
            self.state.mark_applied();
            if session.preset_path.is_empty() {
                self.selected_preset = None;
                self.recovered_preset = None;
            } else {
                self.recover_preset(&session.preset_path);
            }
        }
        if session.power != self.power() {
            self.toggle_power();
        }
        true
    }

    /// Replay unsaved session edits without changing what Reset restores.
    pub fn restore_live_values(&mut self, effects: &[f32], eq: &[f32]) -> bool {
        let centers = self
            .engine
            .as_ref()
            .and_then(|engine| engine.borrow().band_freqs().try_into().ok())
            .unwrap_or_else(|| self.state.eq_frequencies());
        self.restore_values(effects, eq, centers)
    }

    fn restore_values(&mut self, effects: &[f32], eq: &[f32], centers: [f32; BAND_COUNT]) -> bool {
        let mut state = self.state.clone();
        for (band, &hz) in centers.iter().enumerate() {
            if state.set_eq_frequency(band, hz).is_err() {
                return false;
            }
        }
        for (band, gain) in eq.iter().take(BAND_COUNT).enumerate() {
            if state.set_eq_gain(band, *gain).is_err() {
                return false;
            }
        }
        for (effect, value) in effects.iter().take(EFFECT_COUNT).enumerate() {
            if state.set_effect(effect, *value).is_err() {
                return false;
            }
        }
        self.state = state;
        if let Some(engine) = &self.engine {
            let mut sink = engine.borrow_mut();
            for index in 0..EFFECT_COUNT {
                if let Some(value) = self.state.effect(index) {
                    sink.apply_effect(index, value);
                }
            }
            for (index, hz) in centers.into_iter().enumerate() {
                if let Some(gain) = self.state.eq_gain(index) {
                    sink.apply_eq_band(index, hz, gain);
                }
            }
        }
        true
    }

    /// Save dialog open?
    pub fn save_open(&self) -> bool {
        self.save_open
    }

    /// Preset menu open?
    pub fn preset_menu_open(&self) -> bool {
        self.preset_open
    }

    /// Output menu open?
    pub fn output_menu_open(&self) -> bool {
        self.output_open
    }

    /// Toggle processing.
    pub fn toggle_power(&mut self) {
        self.state.set_power(!self.state.power());
        if !self.state.power() {
            self.preset_open = false;
            self.output_open = false;
            self.history.clear();
        }
        self.forward_power();
    }

    /// Change one effect on the UI's 0..10 scale.
    pub fn set_effect(&mut self, index: usize, value: f32) -> EditOutcome {
        if !self.state.power() {
            return EditOutcome::PoweredOff;
        }
        if !value.is_finite() {
            return EditOutcome::NotFinite;
        }
        // The reference slider clamps at its ends instead of refusing the drag.
        let value = value.round().clamp(0.0, 10.0);
        // A pointer move within one slider step needs no engine write.
        if self.state.effect(index) == Some(value) {
            return EditOutcome::Applied;
        }
        match self.state.set_effect(index, value) {
            Ok(()) => {
                self.forward_effect(index);
                EditOutcome::Applied
            }
            Err(error) => EditOutcome::from_error(error),
        }
    }

    /// Change one EQ gain in dB.
    pub fn set_eq_gain(&mut self, index: usize, gain: f32) -> EditOutcome {
        if !self.state.power() {
            return EditOutcome::PoweredOff;
        }
        if !gain.is_finite() {
            return EditOutcome::NotFinite;
        }
        // The reference slider uses step=1, so the view only ever sends whole
        // dB, and like set_effect it clamps at its ends (Home/End jumps of
        // ±24 dB must land on the limits, not be refused).
        let gain = gain.round().clamp(-12.0, 12.0);
        if self.state.eq_gain(index) == Some(gain) {
            return EditOutcome::Applied;
        }
        match self.state.set_eq_gain(index, gain) {
            Ok(()) => {
                self.forward_eq_gain(index);
                EditOutcome::Applied
            }
            Err(error) => EditOutcome::from_error(error),
        }
    }

    // Pointer moves and keyboard repeats can both land on the current step.
    // Refresh the view only when the rounded, clamped position changed.
    fn edit_effect_control(
        &mut self,
        window: &AppWindow,
        index: usize,
        edit: impl FnOnce(f32) -> f32,
    ) {
        if let Some(current) = self.state.effect(index) {
            self.set_effect(index, edit(current));
            if self.state.effect(index) != Some(current) {
                self.sync_effects(window);
                window.set_edited(self.edited());
            }
        }
    }

    fn edit_eq_control(&mut self, window: &AppWindow, index: usize, edit: impl FnOnce(f32) -> f32) {
        if let Some(current) = self.state.eq_gain(index) {
            self.set_eq_gain(index, edit(current));
            if self.state.eq_gain(index) != Some(current) {
                self.sync_eq_gains(window);
                window.set_edited(self.edited());
            }
        }
    }

    /// Restore every effect to the applied baseline.
    pub fn reset_effects(&mut self) {
        if !self.state.power() {
            return;
        }
        for index in 0..EFFECT_COUNT {
            // An effect already at the baseline needs no engine re-write.
            if let Some(value) = self.state.applied_effect(index)
                && self.state.effect(index) != Some(value)
                && self.state.set_effect(index, value).is_ok()
            {
                self.forward_effect(index);
            }
        }
    }

    /// Restore every EQ band to the applied baseline. This is the Equalizer
    /// panel's reset icon ("Reset equalizer" in the reference); the effect
    /// rack is a separate control and keeps its edits.
    pub fn reset_eq(&mut self) {
        if !self.state.power() {
            return;
        }
        for index in 0..BAND_COUNT {
            // A band already at the baseline needs no engine re-write.
            if let Some(gain) = self.state.applied_eq_gain(index)
                && self.state.eq_gain(index) != Some(gain)
                && self.state.set_eq_gain(index, gain).is_ok()
            {
                self.forward_eq_gain(index);
            }
        }
    }

    /// Treat the current values as the new applied baseline.
    pub fn apply_current(&mut self) {
        self.state.mark_applied();
    }

    /// `true` when effects or EQ differ from the applied baseline.
    pub fn edited(&self) -> bool {
        self.state.edited()
    }

    /// Currently selected preset caption.
    pub fn preset_name(&self) -> &str {
        if let Some((_, label)) = &self.recovered_preset {
            return label;
        }
        self.selected_fixture()
            .map_or("No preset", |fixture| fixture.label.as_str())
    }

    /// Per-effect reset to the applied baseline (double-click in the source).
    pub fn reset_effect(&mut self, index: usize) -> EditOutcome {
        if !self.state.power() {
            return EditOutcome::PoweredOff;
        }
        let Some(value) = self.state.applied_effect(index) else {
            return EditOutcome::OutOfRange;
        };
        // Already at the baseline: a no-op reset must not re-write the engine.
        if self.state.effect(index) == Some(value) {
            return EditOutcome::Applied;
        }
        match self.state.set_effect(index, value) {
            Ok(()) => {
                self.forward_effect(index);
                EditOutcome::Applied
            }
            Err(error) => EditOutcome::from_error(error),
        }
    }

    /// Per-band reset to the applied baseline (right-click in the source).
    pub fn reset_eq_band(&mut self, index: usize) -> EditOutcome {
        if !self.state.power() {
            return EditOutcome::PoweredOff;
        }
        let Some(gain) = self.state.applied_eq_gain(index) else {
            return EditOutcome::OutOfRange;
        };
        // The baseline may hold a fractional preset/session gain; restore it
        // exactly rather than snapping it to the manual slider's 1 dB step.
        // Already at the baseline: a no-op reset must not re-write the engine.
        if self.state.eq_gain(index) == Some(gain) {
            return EditOutcome::Applied;
        }
        match self.state.set_eq_gain(index, gain) {
            Ok(()) => {
                self.forward_eq_gain(index);
                EditOutcome::Applied
            }
            Err(error) => EditOutcome::from_error(error),
        }
    }

    /// Currently selected output caption.
    pub fn output_name(&self) -> &str {
        self.catalog
            .outputs
            .get(self.selected_output)
            .map_or("No output", |row| row.label.as_str())
    }

    /// Host-reported link state: false while the engine reconnects after an
    /// audio-server restart. The chosen device is never dropped; only the
    /// caption changes until the engine is back.
    pub fn set_audio_connected(&mut self, connected: bool) {
        self.audio_connected = connected;
    }

    /// True while the engine is attached to its virtual sink.
    pub fn audio_connected(&self) -> bool {
        self.audio_connected
    }

    /// Detail line under the output caption: the selected row's own detail
    /// (reference `outputDisplay`), or the reconnect notice while the engine
    /// rebuilds its session after an audio-server restart.
    pub fn output_detail(&self) -> String {
        if !self.audio_connected {
            return "Reconnecting to audio…".to_string();
        }
        self.catalog
            .outputs
            .get(self.selected_output)
            .map(|row| row.detail.clone())
            .filter(|detail| !detail.is_empty())
            .unwrap_or_else(|| "Audio output".to_string())
    }

    /// Open a dropdown, closing the other one.
    pub fn toggle_preset_menu(&mut self) {
        if !self.state.power() {
            return;
        }
        self.output_open = false;
        self.preset_open = !self.preset_open;
    }

    /// Open the output dropdown, closing the other one.
    pub fn toggle_output_menu(&mut self) {
        self.preset_open = false;
        self.output_open = !self.output_open;
    }

    /// Dismiss any open dropdown.
    pub fn dismiss_menu(&mut self) {
        self.preset_open = false;
        self.output_open = false;
    }

    /// First-launch fallback: load the currently selected preset into the
    /// engine. `install_catalog` only selects the row; the reference applies
    /// the Default preset for new users, so a host without a saved session
    /// calls this once at startup instead of running preset-less.
    pub fn load_selected_preset(&mut self) -> bool {
        self.selected_preset
            .is_some_and(|index| self.choose_preset(index))
    }

    /// Pick a preset row. Group and disabled rows keep the current selection.
    /// Real library rows (with a .fac path) load through the engine and
    /// mirror the resulting live values; synthetic rows apply their fixture.
    pub fn choose_preset(&mut self, index: usize) -> bool {
        if !self.state.power() {
            return false;
        }
        let Some(row) = self.catalog.presets.get(index) else {
            return false;
        };
        if row.is_group || row.disabled {
            return false;
        }
        // Group and disabled rows are already rejected. The sole action row
        // has no fixture; neither its caption nor a user's label is an ID.
        // The action row opens the save layer through the same path as the
        // Settings button: `open_save` refreshes the suggested name from the
        // currently selected preset, so a name typed and cancelled earlier
        // cannot leak back in.
        if matches!(self.catalog.preset_values.get(index), Some(None)) {
            self.preset_open = false;
            self.open_save();
            return true;
        }
        self.load_preset_row(index)
    }

    /// Import is available in Settings even while the master switch is off.
    /// Load only a preset, never a menu action, and leave bypass unchanged.
    pub fn load_imported_preset(&mut self, index: usize) -> bool {
        self.load_preset_row(index)
    }

    fn load_preset_row(&mut self, index: usize) -> bool {
        let Some(Some(fixture)) = self.catalog.preset_values.get(index) else {
            return false;
        };
        let values = match &self.engine {
            Some(engine) if !fixture.path.is_empty() => {
                engine.borrow_mut().load_preset(&fixture.path)
            }
            _ => Some((fixture.effects, fixture.eq)),
        };
        if !values.is_some_and(|(effects, eq)| self.apply_captured_values(&effects, &eq)) {
            let label = &self.catalog.presets[index].label;
            self.show_toast(&format!("Could not load preset “{label}”."));
            return false;
        }
        self.selected_preset = Some(index);
        self.recovered_preset = None;
        self.preset_open = false;
        self.refresh_save_name_if_open();
        true
    }

    /// Pick an output row. Group and disabled rows keep the current selection.
    pub fn choose_output(&mut self, index: usize) -> bool {
        let Some(row) = self.catalog.outputs.get(index) else {
            return false;
        };
        if row.is_group || row.disabled {
            return false;
        }
        let routed = !row.direct_playback;
        let mut pending = false;
        if let Some(engine) = &self.engine {
            let mut engine = engine.borrow_mut();
            if !engine.apply_output(&row.output_name, &row.output_port, routed) {
                drop(engine);
                self.report_output_result(false, false);
                return false;
            }
            pending = engine.output_pending();
        }
        self.selected_output = index;
        self.output_open = false;
        if routed {
            self.state
                .set_output_preference(&row.output_name, &row.output_port);
        }
        self.state
            .set_active_output(&row.output_name, &row.output_port, routed);
        self.report_output_result(true, pending);
        true
    }

    /// Open the settings dialog.
    pub fn open_settings(&mut self) {
        self.settings_open = true;
        self.preset_open = false;
        self.output_open = false;
    }

    /// Close the settings dialog.
    pub fn close_settings(&mut self) {
        self.settings_open = false;
    }

    /// Settings dialog open?
    pub fn settings_open(&self) -> bool {
        self.settings_open
    }

    /// Saved theme.
    pub fn theme(&self) -> ThemeMode {
        self.theme
    }

    /// Switch theme, as the settings dialog does.
    pub fn set_light(&mut self, light: bool) {
        self.theme = if light {
            ThemeMode::Light
        } else {
            ThemeMode::Dark
        };
    }

    /// Stored accent as opaque ARGB (may differ from what is drawn).
    pub fn accent(&self) -> u32 {
        self.accent
    }

    /// Pick an accent colour (ARGB, alpha forced opaque).
    pub fn set_accent(&mut self, accent: u32) {
        self.accent = 0xff00_0000 | (accent & 0x00ff_ffff);
    }

    /// Whether a custom accent hex is enabled (`App.tsx` customAccent).
    pub fn custom_accent(&self) -> bool {
        self.custom_accent
    }

    /// Enable or disable custom accent hexes.
    pub fn set_custom_accent(&mut self, custom: bool) {
        self.custom_accent = custom;
    }

    /// Index of the selected accent swatch, as the swatches set it. Always a
    /// valid `ACCENTS` index; the custom hex is tracked separately and does
    /// not move this. The host persists it so the pick survives a restart.
    pub fn selected_accent(&self) -> usize {
        self.selected_accent
    }

    /// The accent actually drawn: `App.tsx` uses the Rose fallback unless the
    /// custom flag is on *and* the stored hex is valid.
    pub fn display_accent(&self) -> u32 {
        if self.custom_accent && self.accent != 0 {
            self.accent
        } else {
            ACCENTS[self.selected_accent.min(ACCENTS.len() - 1)].0
        }
    }

    /// Caption for the drawn accent: a shipped name, or `Custom`.
    pub fn accent_name(&self) -> &'static str {
        let drawn = self.display_accent();
        ACCENTS
            .iter()
            .find(|(argb, _)| *argb == drawn)
            .map(|(_, name)| *name)
            .unwrap_or("Custom")
    }

    /// Autostart switch, preview only.
    pub fn autostart(&self) -> bool {
        self.autostart
    }

    /// Flip the preview autostart switch; nothing is registered.
    pub fn set_autostart(&mut self, autostart: bool) {
        self.autostart = autostart;
    }

    /// Whether the first-listen routing guide has been offered already.
    pub fn first_listen_hinted(&self) -> bool {
        self.first_listen_hinted
    }

    /// Mark the first-listen routing guide as offered (accepted or declined);
    /// it never returns within this profile.
    pub fn set_first_listen_hinted(&mut self, first_listen_hinted: bool) {
        self.first_listen_hinted = first_listen_hinted;
    }

    /// Set the updater status supplied by the host.
    pub fn set_update_status(&mut self, status: UpdateStatus) {
        self.update_status = status;
    }

    /// Current updater status.
    pub fn update_status(&self) -> &UpdateStatus {
        &self.update_status
    }

    /// Open the save dialog pre-filled with the reference suggestion
    /// (`<preset> Custom`, numbered when taken).
    pub fn open_save(&mut self) {
        self.save_open = true;
        self.save_name = self.save_suggestion();
    }

    /// The name `SavePresetDialog` suggests when it opens.
    pub fn save_suggestion(&self) -> String {
        let preset = self.preset_name().trim();
        let base = if preset.is_empty() {
            "Custom".to_string()
        } else {
            format!("{preset} Custom")
        };
        let names = self.normalized_save_names();
        let key = base.to_lowercase();
        if !names.contains(&key) {
            return base;
        }
        let mut counter = 2;
        while names.contains(&format!("{key} {counter}")) {
            counter += 1;
        }
        format!("{base} {counter}")
    }

    /// Keep an open Save dialog in step with the selected preset, like the
    /// reference's `useEffect([open, suggestion])`.
    fn refresh_save_name_if_open(&mut self) {
        if self.save_open {
            self.save_name = self.save_suggestion();
        }
    }

    /// Every preset name the save dialog treats as taken.
    pub fn existing_preset_names(&self) -> Vec<String> {
        self.preset_labels()
    }

    fn normalized_save_names(&self) -> &HashSet<String> {
        self.save_names.get_or_init(|| {
            self.catalog
                .preset_values
                .iter()
                .flatten()
                .map(|preset| preset.label.trim().to_lowercase())
                .collect()
        })
    }

    /// The exact validation text the reference shows under the name field.
    pub fn save_error(&self) -> Option<&'static str> {
        let normalized = self.save_name.trim();
        if normalized.is_empty() {
            return Some("Enter a name for this preset.");
        }
        if self
            .normalized_save_names()
            .contains(&normalized.to_lowercase())
        {
            return Some("A preset with this name already exists.");
        }
        None
    }

    /// Close the save dialog without saving.
    pub fn close_save(&mut self) {
        self.save_open = false;
        self.save_names.take();
        // Drop the unfinished name: both entry points re-derive it on open
        // (`SavePresetDialog`'s `useEffect(() => setName(suggestion), [open,
        // suggestion])`), so a cancelled edit must not resurface later.
        self.save_name.clear();
    }

    /// Current save-dialog name.
    pub fn save_name(&self) -> &str {
        &self.save_name
    }

    /// Update the save-dialog name.
    pub fn set_save_name(&mut self, name: &str) {
        self.save_name = name.to_string();
    }

    /// Save is allowed only when a name is present and not already taken.
    pub fn save_valid(&self) -> bool {
        self.save_error().is_none()
    }

    /// Confirm the save: closes the dialog and shows a local toast. No file is
    /// written in the preview.
    pub fn confirm_save(&mut self) -> bool {
        if !self.save_valid() {
            return false;
        }
        let name = self.save_name.trim().to_string();
        let effects = self.effects();
        let eq = self.eq_gains();
        // The saved values become the applied baseline, so the view is clean.
        self.state.mark_applied();
        self.saved_presets.push(PresetFixture {
            label: name.clone(),
            factory: false,
            effects,
            eq,
            path: String::new(),
        });
        self.rebuild_presets(factory_fixtures());
        // The new custom preset becomes the current selection, as in the source.
        if let Some(index) = self
            .catalog
            .presets
            .iter()
            .position(|row| !row.is_group && row.label == name)
        {
            self.selected_preset = Some(index);
            self.recovered_preset = None;
        }
        self.close_save();
        // Opened from settings, a successful save closes both layers.
        self.settings_open = false;
        self.show_toast(&format!(
            "Preset \u{201c}{name}\u{201d} saved (preview only)"
        ));
        true
    }

    /// Install a refreshed preset list (the host's post-import rescan),
    /// keeping the outputs untouched and the current selection when its
    /// path still exists.
    pub fn install_presets(&mut self, fixtures: Vec<PresetFixture>) {
        let path = self.selected_preset_path().to_string();
        self.rebuild_presets(fixtures);
        self.selected_preset = self.find_preset_by_path(&path);
        if self.selected_preset.is_none() && !path.is_empty() {
            self.recover_preset(&path);
        } else {
            self.recovered_preset = None;
        }
        self.refresh_save_name_if_open();
    }

    fn rebuild_presets(&mut self, fixtures: Vec<PresetFixture>) {
        let outputs = std::mem::take(&mut self.catalog.outputs);
        let fixtures = fixtures
            .into_iter()
            .chain(self.saved_presets.iter().cloned());
        self.replace_catalog(SceneCatalog::build(fixtures, outputs));
    }

    fn recover_preset(&mut self, path: &str) {
        let stem = Path::new(path)
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("Session");
        self.selected_preset = None;
        self.recovered_preset = Some((path.into(), format!("Recovered — {stem}")));
    }

    /// Select a preset row by its file path without loading it through the
    /// engine (the import flow selects the last imported file; loading is
    /// the caller's choice, and the power gate does not apply).
    pub fn select_preset_by_path(&mut self, path: &str) -> bool {
        if let Some(index) = self.find_preset_by_path(path) {
            self.selected_preset = Some(index);
            self.recovered_preset = None;
            return true;
        }
        false
    }

    /// Display label of the selected preset row ("" for synthetic rows).
    pub fn selected_preset_label(&self) -> String {
        self.preset_name().to_string()
    }

    /// Display labels of the selectable preset rows, for the host's
    /// unique-name check (the reference compares against the preset box).
    pub fn preset_labels(&self) -> Vec<String> {
        self.catalog
            .preset_values
            .iter()
            .flatten()
            .map(|preset| preset.label.clone())
            .collect()
    }

    /// Apply a REAL save: the host has already written `path` through the
    /// engine and rescanned the library, so `factory` is the fresh fixture
    /// list (factory + user files). Mirrors the tail of the preview's
    /// confirm_save — values become the applied baseline, the saved preset
    /// is selected, both layers close and the reference toast shows —
    /// without re-loading the file (the engine state IS the saved state).
    pub fn apply_saved_preset(&mut self, name: &str, path: &str, fixtures: Vec<PresetFixture>) {
        self.state.mark_applied();
        self.rebuild_presets(fixtures);
        self.recovered_preset = None;
        self.selected_preset = self.find_preset_by_path(path);
        if self.selected_preset.is_none() {
            self.recover_preset(path);
        }
        self.close_save();
        self.settings_open = false;
        self.show_toast(&format!("Saved preset \"{name}\"."));
    }

    /// Push a toast from the host (save errors, status messages).
    pub fn show_toast(&mut self, message: &str) {
        self.show_toast_at(message, now_ms());
    }

    /// Post a toast as if the clock read `now`. `show_toast` is the real entry
    /// point; this exists so tests can drive expiry without sleeping.
    pub fn show_toast_at(&mut self, message: &str, now: u64) {
        self.toast = Some(message.to_string());
        self.toast_since_ms = now;
        if let Some(timer) = self.toast_timer.borrow().as_ref() {
            timer.restart();
        }
    }

    /// Expire a toast in a model without an attached window or Slint timer.
    /// Returns true when the message was cleared.
    pub fn expire_toast(&mut self, now: u64) -> bool {
        if self.toast.is_none() {
            return false;
        }
        if now.saturating_sub(self.toast_since_ms) < TOAST_DURATION_MS {
            return false;
        }
        self.clear_toast();
        true
    }

    /// The current toast message, when one is showing.
    pub fn toast_message(&self) -> Option<&str> {
        self.toast.as_deref()
    }

    /// Import is not wired in the preview: it explains itself in a toast.
    pub fn import_presets(&mut self) {
        self.show_toast("Preview only: preset import is not wired.");
    }

    /// Export is not wired in the preview: it explains itself in a toast.
    pub fn export_presets(&mut self) {
        self.show_toast("Preview only: preset export is not wired.");
    }

    /// The reference quits the app. The preview shows an explanatory toast and
    /// keeps running; the real host binary overrides the callback and calls
    /// `slint::quit_event_loop()` instead.
    pub fn quit_requested(&mut self) {
        self.settings_open = false;
        self.show_toast("Preview only: the real app quits from here.");
    }

    /// Index of the drawn accent in `ACCENTS`, or -1 for a custom colour.
    pub fn accent_index(&self) -> i32 {
        if !self.custom_accent {
            return self.selected_accent as i32;
        }
        let drawn = self.display_accent();
        ACCENTS
            .iter()
            .position(|(argb, _)| *argb == drawn)
            .map(|index| index as i32)
            .unwrap_or(-1)
    }

    /// Caption shown next to "Appearance".
    pub fn accent_label(&self) -> &'static str {
        self.accent_name()
    }

    /// Pick a shipped accent and turn custom mode off, as the swatches do.
    pub fn choose_accent(&mut self, index: usize) {
        if let Some((argb, _)) = ACCENTS.get(index) {
            self.accent = *argb;
            self.custom_accent = false;
            self.selected_accent = index;
        }
    }

    /// The custom colour button: enables custom mode with the stored hex.
    pub fn choose_custom_accent(&mut self) {
        self.custom_accent = true;
    }

    /// Apply a hex colour typed into the custom accent field, mirroring the
    /// reference `<input type="color">` (`#rrggbb` or `rrggbb`). Invalid or
    /// unfinished text is rejected without touching the stored colour.
    pub fn set_custom_hex(&mut self, hex: &str) -> bool {
        let digits = hex.trim().strip_prefix('#').unwrap_or(hex.trim());
        if digits.len() != 6 || !digits.chars().all(|c| c.is_ascii_hexdigit()) {
            return false;
        }
        let Ok(rgb) = u32::from_str_radix(digits, 16) else {
            return false;
        };
        self.accent = 0xff00_0000 | rgb;
        self.custom_accent = true;
        true
    }

    /// The current accent as the canonical `#rrggbb` field text.
    pub fn custom_hex(&self) -> String {
        let [_, red, green, blue] = self.display_accent().to_be_bytes();
        format!("#{red:02x}{green:02x}{blue:02x}")
    }

    /// The reference version line in the settings footer. The Rust workspace
    /// tracks the shipped application version for parity.
    pub const APP_VERSION: &'static str = env!("CARGO_PKG_VERSION");

    /// Dismiss the toast.
    pub fn clear_toast(&mut self) {
        self.toast = None;
        self.toast_since_ms = 0;
        if let Some(timer) = self.toast_timer.borrow().as_ref() {
            timer.stop();
        }
    }

    /// Current toast text, if any.
    pub fn toast(&self) -> Option<&str> {
        self.toast.as_deref()
    }

    /// Push one declared synthetic frame; the history shifts as in the source.
    pub fn push_spectrum(&mut self, values: &[f32; SPECTRUM_BANDS], now_ms: u64) {
        if self.power() {
            self.history.push(values, now_ms);
        }
    }

    /// Forget samples recorded before the window went into the background.
    pub fn clear_spectrum(&mut self) {
        self.history.clear();
    }

    /// Flat band-major bar heights for the drawn frame.
    pub fn spectrum_bars(&self) -> [f32; SPECTRUM_SLOTS] {
        self.history.bars()
    }

    /// Bar alpha for the supplied clock.
    pub fn spectrum_alpha(&self, now_ms: u64) -> f32 {
        self.history.alpha(now_ms)
    }

    /// Gradient edge and centre colours for the drawn accent.
    pub fn spectrum_colours(&self) -> (u32, u32) {
        let [_, red, green, blue] = self.display_accent().to_be_bytes();
        let edge = (0xff << 24)
            | ((red as u32 * 82 / 100) << 16)
            | ((green as u32 * 82 / 100) << 8)
            | (blue as u32 * 82 / 100);
        let lighten = |channel: u8| -> u32 {
            (channel as f32 + (255.0 - channel as f32) * 0.16).round() as u32
        };
        let centre = (0xff << 24) | (lighten(red) << 16) | (lighten(green) << 8) | lighten(blue);
        (edge, centre)
    }

    /// Menu rows for the preset selector.
    pub fn preset_rows(&self) -> &[MenuRow] {
        &self.catalog.presets
    }

    /// Menu rows for the output selector.
    pub fn output_rows(&self) -> &[MenuRow] {
        &self.catalog.outputs
    }

    /// Text for the effect value labels (one decimal, no trailing `.0`).
    pub fn effect_labels(&self) -> Vec<String> {
        self.effects().into_iter().map(Self::effect_label).collect()
    }

    fn effect_label(value: f32) -> String {
        if (value - value.round()).abs() < 0.05 {
            format!("{}", value.round() as i32)
        } else {
            format!("{value:.1}")
        }
    }

    fn menu_entries(rows: &[MenuRow], selected: Option<usize>) -> ModelRc<MenuEntry> {
        let entries = rows
            .iter()
            .enumerate()
            .map(|(index, row)| MenuEntry {
                label: row.label.as_str().into(),
                detail: row.detail.as_str().into(),
                is_group: row.is_group,
                disabled: row.disabled,
                selected: Some(index) == selected && !row.is_group,
            })
            .collect::<VecModel<_>>();
        ModelRc::new(entries)
    }

    /// Content y of every menu row in px, for the popup's keyboard scroll.
    /// selectors.slint draws group rows 22px, entry rows 32px, with 1px
    /// spacing between rows; Slint pure functions cannot scan, so the host
    /// supplies the running offset.
    fn menu_offsets(rows: &[MenuRow]) -> ModelRc<f32> {
        let mut offsets = Vec::with_capacity(rows.len());
        let mut y = 0.0f32;
        for row in rows {
            offsets.push(y);
            y += if row.is_group { 23.0 } else { 33.0 };
        }
        ModelRc::new(VecModel::from(offsets))
    }

    /// First and last selectable row index, or -1 when nothing is selectable.
    /// Feeds the popup's Home/End handling, which cannot loop in Slint.
    fn menu_enabled_bounds(rows: &[MenuRow]) -> (i32, i32) {
        let first = rows
            .iter()
            .position(|row| !row.is_group && !row.disabled)
            .map_or(-1, |index| index as i32);
        let last = rows
            .iter()
            .rposition(|row| !row.is_group && !row.disabled)
            .map_or(-1, |index| index as i32);
        (first, last)
    }

    fn menu_selectable(row: &MenuRow) -> bool {
        !row.is_group && !row.disabled
    }

    /// Per-row keyboard step tables for the popup, mirroring the arrow/page
    /// semantics: `(next, prev, page-next, page-prev)`.
    ///
    /// - `next`/`prev`: the next selectable row in that direction, wrapping
    ///   past the ends; -1 when no row in the list is selectable.
    /// - `page-next`/`page-prev`: five selectable rows in that direction,
    ///   clamping at the first/last selectable row instead of wrapping.
    ///
    /// Slint 1.19.1 has no loops and reports a self-referencing pure function
    /// as a binding loop, so the host computes these once per row change and
    /// the popup only looks the target up.
    fn menu_step_tables(
        rows: &[MenuRow],
    ) -> (ModelRc<i32>, ModelRc<i32>, ModelRc<i32>, ModelRc<i32>) {
        let count = rows.len();
        let selectable: Vec<usize> = rows
            .iter()
            .enumerate()
            .filter(|(_, row)| Self::menu_selectable(row))
            .map(|(index, _)| index)
            .collect();
        let mut next = vec![-1i32; count];
        let mut prev = vec![-1i32; count];
        let mut page_next = vec![-1i32; count];
        let mut page_prev = vec![-1i32; count];
        if selectable.is_empty() {
            return (
                ModelRc::new(VecModel::from(next)),
                ModelRc::new(VecModel::from(prev)),
                ModelRc::new(VecModel::from(page_next)),
                ModelRc::new(VecModel::from(page_prev)),
            );
        }
        let last_selectable = selectable.len() - 1;
        for index in 0..count {
            // Arrow targets: nearest selectable row in each direction, wrapping
            // to the far end of the selectable list.
            next[index] = selectable
                .iter()
                .copied()
                .find(|&row| row > index)
                .unwrap_or(selectable[0]) as i32;
            prev[index] = selectable
                .iter()
                .rev()
                .copied()
                .find(|&row| row < index)
                .unwrap_or(selectable[last_selectable]) as i32;
            // Page targets: five selectable rows from this row's place in the
            // selectable list, clamped to its ends. A non-selectable row anchors
            // on the next selectable row (or the last one).
            let through = selectable.partition_point(|&row| row <= index);
            let position = if Self::menu_selectable(&rows[index]) {
                through - 1
            } else {
                through.min(last_selectable)
            };
            page_next[index] = selectable[(position + 5).min(last_selectable)] as i32;
            page_prev[index] = selectable[position.saturating_sub(5)] as i32;
        }
        (
            ModelRc::new(VecModel::from(next)),
            ModelRc::new(VecModel::from(prev)),
            ModelRc::new(VecModel::from(page_next)),
            ModelRc::new(VecModel::from(page_prev)),
        )
    }

    /// Typeahead: the next selectable row after `from` whose label starts with
    /// `prefix` (case-insensitive), searching forward with wrap over the whole
    /// list. `None` when nothing matches, so the caller keeps the highlight.
    fn typeahead_target(rows: &[MenuRow], from: i32, prefix: &str) -> Option<i32> {
        let needle = prefix.to_lowercase();
        if needle.is_empty() || rows.is_empty() {
            return None;
        }
        let count = rows.len();
        let start = usize::try_from(from).unwrap_or(count - 1);
        for step in 1..=count {
            let index = (start + step) % count;
            let row = &rows[index];
            if Self::menu_selectable(row) && row.label.to_lowercase().starts_with(&needle) {
                return Some(index as i32);
            }
        }
        None
    }

    fn sync_preset_menu(&self, window: &AppWindow) {
        let rows = &self.catalog.presets;
        let entries = window.get_preset_entries();
        if let Some(previous) = self.synced_preset.get()
            && entries.row_count() == rows.len()
        {
            if previous == self.selected_preset {
                return;
            }
            // Selection affects only the check marks. Keep the row handles
            // and the keyboard's scroll geometry stable for large libraries.
            for index in [previous, self.selected_preset].into_iter().flatten() {
                if let Some(mut entry) = entries.row_data(index) {
                    entry.selected = self.selected_preset == Some(index);
                    entries.set_row_data(index, entry);
                }
            }
        } else {
            window.set_preset_entries(Self::menu_entries(rows, self.selected_preset));
            window.set_preset_entry_offsets(Self::menu_offsets(rows));
            let (first, last) = Self::menu_enabled_bounds(rows);
            window.set_preset_first_enabled(first);
            window.set_preset_last_enabled(last);
            let (next, prev, page_next, page_prev) = Self::menu_step_tables(rows);
            window.set_preset_selectable_next(next);
            window.set_preset_selectable_prev(prev);
            window.set_preset_page_next(page_next);
            window.set_preset_page_prev(page_prev);
        }
        window.set_preset_initial_highlight(
            self.selected_preset
                .map_or_else(|| window.get_preset_first_enabled(), |i| i as i32),
        );
        self.synced_preset.set(Some(self.selected_preset));
    }

    /// Hand effect or spectrum values to the window without replacing its model.
    ///
    /// `ModelRc::from(&[f32])` allocates a fresh `VecModel` on every call, and
    /// Slint's `Repeater` rebuilds every instantiated row whenever the model
    /// instance it observes changes (`ModelRc::eq` compares the model pointers).
    /// That rebuild destroyed the row that was holding the pointer grab, the
    /// double-click pair and the keyboard focus, so a drag stopped after its
    /// first step. Updating only the rows that actually changed notifies
    /// `row_changed` and leaves the instances alive.
    ///
    /// The model lives on the window, never on `UiBinding`, so cloned bindings
    /// and separate windows keep independent models instead of sharing one
    /// mutable view model.
    fn push_values(
        current: slint::ModelRc<f32>,
        values: &[f32],
        install: impl FnOnce(slint::ModelRc<f32>),
    ) {
        if let Some(model) = current.as_any().downcast_ref::<slint::VecModel<f32>>()
            && model.row_count() == values.len()
        {
            for (index, value) in values.iter().enumerate() {
                if model.row_data(index) != Some(*value) {
                    model.set_row_data(index, *value);
                }
            }
            return;
        }
        install(values.into());
    }

    /// Playback only changes bar heights and the activity highlight. Leave
    /// the EQ paths, slider labels and all open dialogs untouched on a frame.
    pub fn sync_spectrum(&self, window: &AppWindow, now: u64) {
        Self::push_values(window.get_spectrum_bars(), &self.spectrum_bars(), |bars| {
            window.set_spectrum_bars(bars);
        });
        window.set_spectrum_alpha(self.history.alpha(now));
    }

    // Each window already holds the last displayed values. Format a value's
    // accessible text only on the first sync or when that row changes.
    fn sync_slider_rows(
        values: &[f32],
        current: ModelRc<f32>,
        labels: ModelRc<SharedString>,
        format_label: impl Fn(f32) -> String,
        install: impl FnOnce(ModelRc<f32>, ModelRc<SharedString>),
    ) -> bool {
        if let Some(rows) = current.as_any().downcast_ref::<VecModel<f32>>()
            && let Some(texts) = labels.as_any().downcast_ref::<VecModel<SharedString>>()
            && rows.row_count() == values.len()
            && texts.row_count() == values.len()
        {
            let mut changed = false;
            for (index, &value) in values.iter().enumerate() {
                if rows.row_data(index) != Some(value) {
                    rows.set_row_data(index, value);
                    texts.set_row_data(index, format_label(value).into());
                    changed = true;
                }
            }
            return changed;
        }
        let labels = values
            .iter()
            .map(|&value| format_label(value).into())
            .collect::<VecModel<_>>();
        install(values.into(), ModelRc::new(labels));
        true
    }

    fn sync_effects(&self, window: &AppWindow) {
        Self::sync_slider_rows(
            &self.effects(),
            window.get_effect_values(),
            window.get_effect_labels(),
            Self::effect_label,
            |values, labels| {
                window.set_effect_values(values);
                window.set_effect_labels(labels);
            },
        );
    }

    fn sync_eq_gains(&self, window: &AppWindow) {
        let gains = self.eq_gains();
        let changed = Self::sync_slider_rows(
            &gains,
            window.get_eq_gains(),
            window.get_eq_band_value_texts(),
            |gain| {
                // JavaScript's accessible value for negative zero is "0 decibels".
                let gain = if gain == 0.0 { 0.0 } else { gain };
                format!("{gain} decibels")
            },
            |values, labels| {
                window.set_eq_gains(values);
                window.set_eq_band_value_texts(labels);
            },
        );
        if changed {
            let width = geometry::EQ_VIEW_WIDTH;
            let path = eq_path(&gains, width);
            window.set_eq_curve(path.as_str().into());
        }
        window.set_eq_readout(self.eq_readout().into());
    }

    fn sync_labels(
        current: ModelRc<SharedString>,
        count: usize,
        label: impl Fn(usize) -> Cow<'static, str>,
        install: impl FnOnce(ModelRc<SharedString>),
    ) {
        if let Some(labels) = current.as_any().downcast_ref::<VecModel<SharedString>>()
            && labels.row_count() == count
        {
            for index in 0..count {
                let text = label(index);
                if labels.row_data(index).as_deref() != Some(text.as_ref()) {
                    labels.set_row_data(index, text.as_ref().into());
                }
            }
            return;
        }
        let labels = (0..count)
            .map(|i| label(i).as_ref().into())
            .collect::<VecModel<_>>();
        install(ModelRc::new(labels));
    }

    /// Push the whole bound state into the real Slint window.
    pub fn sync(&self, window: &AppWindow) {
        window.set_power(self.state.power());
        Self::sync_labels(
            window.get_effect_names(),
            EFFECT_COUNT,
            |i| EFFECT_NAMES[i].into(),
            |names| window.set_effect_names(names),
        );
        Self::push_values(
            window.get_eq_label_positions(),
            &EQ_LABEL_POSITIONS,
            |positions| {
                window.set_eq_label_positions(positions);
            },
        );
        self.sync_effects(window);
        window.set_edited(self.edited());
        self.sync_eq_gains(window);
        // Preset frequency changes are independent of gain changes.
        Self::sync_labels(
            window.get_eq_band_labels(),
            BAND_COUNT,
            |i| self.frequency_label(i, false),
            |labels| window.set_eq_band_labels(labels),
        );
        Self::sync_labels(
            window.get_eq_labels(),
            EQ_LABEL_INDICES.len(),
            |i| self.frequency_label(EQ_LABEL_INDICES[i], true),
            |labels| window.set_eq_labels(labels),
        );
        self.sync_spectrum(window, now_ms());
        let (edge, centre) = self.spectrum_colours();
        window.set_spectrum_edge(argb_to_color(edge));
        window.set_spectrum_centre(argb_to_color(centre));
        window.set_preset_name(self.preset_name().into());
        window.set_preset_detail(if self.recovered_preset.is_some() {
            "Original preset unavailable".into()
        } else if self.selected_preset.is_none() {
            "No preset loaded".into()
        } else if self.selected_fixture().is_some_and(|preset| preset.factory) {
            "Factory preset".into()
        } else {
            "Custom preset".into()
        });
        window.set_output_name(self.output_name().into());
        window.set_output_detail(self.output_detail().into());
        // Menu models are pushed only when their content or selection
        // changed. Replacing the instance resets open dropdown rows.
        self.sync_preset_menu(window);
        let mut output_cache = self.menu_cache_output.borrow_mut();
        if output_cache.0 != self.catalog.outputs
            || output_cache.1 != self.selected_output
            || window.get_output_entries().row_count() != self.catalog.outputs.len()
        {
            // A live hotplug can move a row while the menu is open. Preserve
            // its device and port, never the position now occupied by a neighbor.
            if self.output_open && window.get_output_open() {
                let highlighted = usize::try_from(window.get_output_highlight())
                    .ok()
                    .and_then(|i| output_cache.0.get(i));
                let next = highlighted.and_then(|old| {
                    self.catalog.outputs.iter().position(|row| {
                        !row.is_group
                            && !row.disabled
                            && row.direct_playback == old.direct_playback
                            && row.output_name == old.output_name
                            && row.output_port == old.output_port
                    })
                });
                window.set_output_highlight(next.map_or(-1, |i| i as i32));
            }
            window.set_output_entries(Self::menu_entries(
                &self.catalog.outputs,
                Some(self.selected_output),
            ));
            window.set_output_entry_offsets(Self::menu_offsets(&self.catalog.outputs));
            let (first, last) = Self::menu_enabled_bounds(&self.catalog.outputs);
            window.set_output_first_enabled(first);
            window.set_output_last_enabled(last);
            let (next, prev, page_next, page_prev) = Self::menu_step_tables(&self.catalog.outputs);
            window.set_output_selectable_next(next);
            window.set_output_selectable_prev(prev);
            window.set_output_page_next(page_next);
            window.set_output_page_prev(page_prev);
            window.set_output_initial_highlight(self.selected_output as i32);
            *output_cache = (self.catalog.outputs.clone(), self.selected_output);
        }
        drop(output_cache);
        window.set_preset_open(self.preset_open);
        window.set_output_open(self.output_open);
        window.set_settings_open(self.settings_open);
        window.set_save_open(self.save_open);
        window.set_save_name(self.save_name.clone().into());
        let save_error = self.save_error();
        window.set_save_valid(save_error.is_none());
        window.set_custom_accent(self.custom_accent);
        window.set_custom_hex_text(self.custom_hex().into());
        window.set_accent_index(self.accent_index());
        window.set_accent_label(self.accent_label().into());
        window.set_save_error(save_error.unwrap_or_default().into());
        window.set_save_help(if save_error.is_some() {
            "".into()
        } else {
            "The current effect and EQ values will be saved with this name.".into()
        });
        window.set_app_version(Self::APP_VERSION.into());
        window.set_light(self.theme == ThemeMode::Light);
        window.set_autostart(self.autostart);
        // first-listen-hint is deliberately NOT driven here: the guide is a
        // one-shot host decision for a real, unrouted profile, and pushing it
        // from every model sync would also cover test and preview windows.
        // The host sets it once at startup; the accept/decline handlers below
        // dismiss it.
        window.set_update_status(self.update_status.message().into());
        window.set_update_action_label(self.update_status.action_label().into());
        window.set_update_action_enabled(
            self.update_status.action_enabled() && !self.update_status.busy(),
        );
        window.set_update_busy(self.update_status.busy());
        window.set_toast_visible(self.toast.is_some());
        window.set_toast_message(self.toast.clone().unwrap_or_default().into());

        let palette = window.global::<Palette>();
        palette.set_light(self.theme == ThemeMode::Light);
        palette.set_accent(argb_to_color(self.display_accent()));
    }

    /// A hidden native window can miss the release of a held slider and the
    /// focus loss that stops a text cursor from blinking in the background.
    pub fn prepare_to_hide(window: &AppWindow) {
        use slint::platform::WindowEvent;

        let handle = window.window();
        handle.dispatch_event(WindowEvent::PointerExited);
        // A hidden window might not draw another frame for hours. Reset the
        // open dropdown model so Slint releases its repeated items now,
        // without closing Save, Settings or the host's file picker.
        let entries = if window.get_preset_open() {
            Some(window.get_preset_entries())
        } else if window.get_output_open() {
            Some(window.get_output_entries())
        } else {
            None
        };
        if let Some(entries) = entries {
            window.invoke_menu_dismissed();
            if let Some(model) = entries.as_any().downcast_ref::<VecModel<MenuEntry>>() {
                model.set_vec(Vec::new());
            }
        }
        handle.dispatch_event(WindowEvent::WindowActiveChanged(false));
    }

    /// Install every real callback of the window, then sync once.
    pub fn install(window: &AppWindow) -> Rc<RefCell<Self>> {
        Self::attach(window, Rc::new(RefCell::new(Self::new())))
    }

    /// Attach the actual window to the same state the background engine restored.
    pub fn attach(window: &AppWindow, binding: Rc<RefCell<Self>>) -> Rc<RefCell<Self>> {
        register_ui_fonts();
        // A new window has no menu models, even when the same background
        // binding already synced a previous (possibly failed) window.
        binding.borrow().synced_preset.set(None);
        binding.borrow().menu_cache_output.take();
        macro_rules! wire {
            ($setter:ident, $body:expr) => {{
                let cell = Rc::clone(&binding);
                let weak = window.as_weak();
                let run: fn(&mut Self) = $body;
                window.$setter(move || {
                    if let Some(window) = weak.upgrade() {
                        let mut state = cell.borrow_mut();
                        run(&mut state);
                        state.sync(&window);
                    }
                });
            }};
        }

        // Host-owned callbacks, deliberately NOT wired here: `update-clicked`,
        // `boot-retry-clicked` and `boot-quit-clicked` (app-window.slint). The
        // host binary registers handlers for them outside `attach`: after it
        // returns (update), or before it (boot-retry/boot-quit, in
        // run_boot_phase). They act while the engine is down (the boot-failed
        // dialog's Retry/Quit) and the Settings update action. A crate-side
        // handler would shadow the host's, so they stay unwired. See
        // crates/saucefx-host/src/main.rs.
        wire!(on_power_toggled, |s: &mut Self| s.toggle_power());
        wire!(on_settings_clicked, |s: &mut Self| s.open_settings());
        wire!(on_settings_closed, |s: &mut Self| s.close_settings());
        wire!(on_eq_reset, |s: &mut Self| s.reset_eq());
        wire!(on_preset_toggle, |s: &mut Self| s.toggle_preset_menu());
        wire!(on_output_toggle, |s: &mut Self| s.toggle_output_menu());
        wire!(on_menu_dismissed, |s: &mut Self| s.dismiss_menu());
        wire!(on_save_opened, |s: &mut Self| s.open_save());
        wire!(on_save_closed, |s: &mut Self| s.close_save());
        wire!(on_save_confirmed, |s: &mut Self| {
            s.confirm_save();
        });
        wire!(on_import_clicked, |s: &mut Self| s.import_presets());
        wire!(on_export_clicked, |s: &mut Self| s.export_presets());
        wire!(on_quit_clicked, |s: &mut Self| s.quit_requested());
        wire!(on_custom_accent_clicked, |s: &mut Self| {
            s.choose_custom_accent()
        });

        // Custom accent text: apply valid `#rrggbb` input, otherwise leave the
        // stored colour alone (the sync re-pushes the canonical field text).
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_custom_accent_text_changed(move |text| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.set_custom_hex(&text);
                    state.sync(&window);
                }
            });
        }

        // Window controls. The reference X hides to a running background
        // (Main.cpp close path), the minus minimizes and the title bar starts
        // a native drag; all three act on the real window, not on view state.
        // The preview binary runs `run_event_loop_until_quit`, so a hidden
        // window keeps the process alive exactly like the reference app.
        {
            let weak = window.as_weak();
            let cell = Rc::clone(&binding);
            window.on_minimize_clicked(move || {
                if let Some(window) = weak.upgrade() {
                    cell.borrow_mut().clear_spectrum();
                    window.window().set_minimized(true);
                }
            });
        }
        {
            let weak = window.as_weak();
            window.on_drag_requested(move || {
                if let Some(window) = weak.upgrade() {
                    window.window().with_winit_window(|native| {
                        let _ = native.drag_window();
                    });
                }
            });
        }
        {
            let weak = window.as_weak();
            let cell = Rc::clone(&binding);
            window.on_close_clicked(move || {
                if let Some(window) = weak.upgrade() {
                    Self::prepare_to_hide(&window);
                    cell.borrow_mut().clear_spectrum();
                    let _ = window.hide();
                }
            });
        }

        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_effect_reset(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.reset_effect(index.max(0) as usize);
                    state.sync(&window);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_eq_band_reset(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.reset_eq_band(index.max(0) as usize);
                    state.sync(&window);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_effect_changed(move |index, value| {
                if let Some(window) = weak.upgrade() {
                    cell.borrow_mut()
                        .edit_effect_control(&window, index as usize, |_| value);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_eq_band_stepped(move |index, delta| {
                if let Some(window) = weak.upgrade() {
                    cell.borrow_mut()
                        .edit_eq_control(&window, index as usize, |current| current + delta as f32);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_effect_stepped(move |index, delta| {
                if let Some(window) = weak.upgrade() {
                    cell.borrow_mut()
                        .edit_effect_control(&window, index as usize, |current| {
                            current + delta as f32
                        });
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_eq_band_hovered(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    let index = index as usize;
                    if index < BAND_COUNT && state.active_eq_band() != Some(index) {
                        state.set_active_eq_band(Some(index));
                        window.set_eq_readout(state.eq_readout().into());
                    }
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_eq_band_blurred(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    // The next cell may have claimed the readout before this exit.
                    if state.active_eq_band() == Some(index as usize) {
                        state.set_active_eq_band(None);
                        window.set_eq_readout(Default::default());
                    }
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_eq_band_changed(move |index, gain| {
                if let Some(window) = weak.upgrade() {
                    cell.borrow_mut()
                        .edit_eq_control(&window, index as usize, |_| gain);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_preset_chosen(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.choose_preset(index.max(0) as usize);
                    state.sync(&window);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_output_chosen(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.choose_output(index.max(0) as usize);
                    state.sync(&window);
                }
            });
        }
        // Typeahead: the popup cannot scan labels, so the host resolves the
        // next selectable match (forward, wrapping) and writes it back into the
        // highlight the popup is bound to. No match leaves the row alone.
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_output_typeahead_requested(move |prefix, from| {
                if let Some(window) = weak.upgrade() {
                    let state = cell.borrow();
                    if let Some(index) =
                        Self::typeahead_target(&state.catalog.outputs, from, &prefix)
                    {
                        window.set_output_highlight(index);
                    }
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_preset_typeahead_requested(move |prefix, from| {
                if let Some(window) = weak.upgrade() {
                    let state = cell.borrow();
                    if let Some(index) =
                        Self::typeahead_target(&state.catalog.presets, from, &prefix)
                    {
                        window.set_preset_highlight(index);
                    }
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_first_listen_accept(move || {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.set_first_listen_hinted(true);
                    // Opt-in routing takes the exact Output -> Automatic path,
                    // so the card can never route anything the menu would not.
                    let automatic = state.output_rows().iter().position(|row| {
                        !row.is_group && !row.direct_playback && row.output_name.is_empty()
                    });
                    if automatic.is_some_and(|i| state.choose_output(i)) && !state.power() {
                        state.toggle_power();
                    }
                    state.sync(&window);
                    window.set_first_listen_hint(false);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_first_listen_decline(move || {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.set_first_listen_hinted(true);
                    state.sync(&window);
                    window.set_first_listen_hint(false);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_theme_changed(move |light| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.set_light(light);
                    state.sync(&window);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_accent_chosen(move |index| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.choose_accent(index.max(0) as usize);
                    state.sync(&window);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_autostart_changed(move |autostart| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.set_autostart(autostart);
                    state.sync(&window);
                }
            });
        }
        {
            let cell = Rc::clone(&binding);
            let weak = window.as_weak();
            window.on_save_name_changed(move |name| {
                if let Some(window) = weak.upgrade() {
                    let mut state = cell.borrow_mut();
                    state.set_save_name(name.as_str());
                    state.sync(&window);
                }
            });
        }

        // The toast is a transient acknowledgement: it must leave the screen
        // on its own after TOAST_DURATION_MS, like the reference's
        // `setTimeout(() => setToast(null), 2800)`. Owned here so every window
        // (host session, preview, capture) shares the one behaviour. The timer
        // lives in the binding (not a local) because Slint stops a timer whose
        // handle drops at the end of this function.
        {
            // Weak on purpose: the binding *owns* the timer, so a strong Rc
            // captured here would form a cycle that never frees.
            let cell = Rc::downgrade(&binding);
            let weak = window.as_weak();
            let timer = slint::Timer::default();
            timer.start(
                slint::TimerMode::SingleShot,
                std::time::Duration::from_millis(TOAST_DURATION_MS),
                move || {
                    let Some(window) = weak.upgrade() else {
                        return;
                    };
                    let Some(cell) = cell.upgrade() else {
                        return;
                    };
                    cell.borrow_mut().clear_toast();
                    cell.borrow().sync(&window);
                },
            );
            // A startup error can already be waiting when a login first
            // opens its UI. Otherwise stay asleep until the first message.
            if binding.borrow().toast.is_none() {
                timer.stop();
            }
            *binding.borrow().toast_timer.borrow_mut() = Some(Rc::new(timer));
        }

        binding.borrow().sync(window);
        binding
    }
}

/// Rebuild the session on the engine's current band centres. Interpolate
/// linearly in dB per octave, keeping exact matches and endpoint gains.
fn interpolate_gain(curve: &[(f32, f32)], hz: f32) -> f32 {
    let upper = curve.partition_point(|&(freq, _)| freq < hz);
    if upper == curve.len() {
        return curve[upper - 1].1;
    }
    let (hi, high_gain) = curve[upper];
    if upper == 0 || hi == hz {
        return high_gain;
    }
    let (lo, low_gain) = curve[upper - 1];
    let octaves = |freq| (f64::from(freq) / f64::from(lo)).log2();
    let fraction = octaves(hz) / octaves(hi);
    (f64::from(low_gain) + (f64::from(high_gain) - f64::from(low_gain)) * fraction) as f32
}

/// One monotonic time base for live meter frames, full UI syncs and toasts.
pub fn now_ms() -> u64 {
    use std::time::Instant;
    static START: std::sync::LazyLock<Instant> = std::sync::LazyLock::new(Instant::now);
    START.elapsed().as_millis() as u64
}

/// Equal-index positions and dB->y mapping from `Equalizer.tsx`:
/// x = (index + 0.5) / 31 * 1000, y = TOP + (12 - gain) / 24 * (BOTTOM - TOP).
fn eq_points(gains: &[f32; BAND_COUNT], width: f32) -> [(f64, f64); BAND_COUNT] {
    let top = f64::from(geometry::EQ_PLOT_TOP);
    let bottom = f64::from(geometry::EQ_PLOT_BOTTOM);
    std::array::from_fn(|index| {
        let x = (index as f64 + 0.5) / BAND_COUNT as f64 * f64::from(width);
        let gain = f64::from(gains[index].clamp(-12.0, 12.0));
        let y = top + (12.0 - gain) / 24.0 * (bottom - top);
        (x, y)
    })
}

/// Second derivatives ("moments") of the natural cubic spline through
/// `points`, with zero second derivative at both ends. Solves the symmetric
/// tridiagonal system for the interior knots with the Thomas algorithm.
fn natural_spline_moments(points: &[(f64, f64)]) -> Vec<f64> {
    let n = points.len();
    let mut moments = vec![0.0; n];
    if n < 3 {
        return moments;
    }
    let h = |i: usize| points[i + 1].0 - points[i].0;
    // Interior unknowns moments[1..n-1]; row i (1-based knot) is
    // h[i-1]*m[i-1] + 2*(h[i-1]+h[i])*m[i] + h[i]*m[i+1] = rhs.
    let m = n - 2;
    let mut lower = vec![0.0; m];
    let mut diag = vec![0.0; m];
    let mut upper = vec![0.0; m];
    let mut rhs = vec![0.0; m];
    for k in 0..m {
        let i = k + 1;
        lower[k] = h(i - 1);
        diag[k] = 2.0 * (h(i - 1) + h(i));
        upper[k] = h(i);
        rhs[k] = 6.0
            * ((points[i + 1].1 - points[i].1) / h(i) - (points[i].1 - points[i - 1].1) / h(i - 1));
    }
    // Forward elimination (diagonally dominant: diag > |lower| + |upper|).
    for k in 1..m {
        let factor = lower[k] / diag[k - 1];
        diag[k] -= factor * upper[k - 1];
        rhs[k] -= factor * rhs[k - 1];
    }
    let mut interior = vec![0.0; m];
    for k in (0..m).rev() {
        let above = if k + 1 < m {
            upper[k] * interior[k + 1]
        } else {
            0.0
        };
        interior[k] = (rhs[k] - above) / diag[k];
    }
    moments[1..n - 1].copy_from_slice(&interior);
    moments
}

/// dy/dx of the natural cubic spline at each knot.
fn natural_spline_slopes(points: &[(f64, f64)], moments: &[f64]) -> Vec<f64> {
    let n = points.len();
    let mut slopes = vec![0.0; n];
    for i in 0..n - 1 {
        let h = points[i + 1].0 - points[i].0;
        if h == 0.0 {
            continue;
        }
        let secant = (points[i + 1].1 - points[i].1) / h;
        slopes[i] = secant - h * (2.0 * moments[i] + moments[i + 1]) / 6.0;
    }
    if n >= 2 {
        let h = points[n - 1].0 - points[n - 2].0;
        if h != 0.0 {
            slopes[n - 1] = (points[n - 1].1 - points[n - 2].1) / h
                + h * (moments[n - 2] + 2.0 * moments[n - 1]) / 6.0;
        }
    }
    slopes
}

/// Natural cubic spline through every band handle: continuous first AND
/// second derivative at every internal join, passing exactly through each
/// band's (x, y). Each spline segment is emitted as a cubic Bézier whose
/// parameter maps linearly onto the segment's x-range, so the Bézier
/// control points sit one third of the way along the spline's endpoint
/// tangents; that makes the emitted path's first and second derivatives
/// match the spline's at the joins. The stroke is this one path; no fill.
/// Band positions, gains, presets and audio are untouched — only drawing.
fn eq_path(gains: &[f32; BAND_COUNT], width: f32) -> String {
    let points = eq_points(gains, width);
    let moments = natural_spline_moments(&points);
    let slopes = natural_spline_slopes(&points, &moments);

    // Six decimals keep serialized control points continuous well below a
    // pixel. The stroke uses this path.
    let mut path = String::with_capacity(72 * BAND_COUNT);
    let _ = write!(path, "M {:.6} {:.6}", points[0].0, points[0].1);
    for index in 0..points.len() - 1 {
        let (current, next) = (points[index], points[index + 1]);
        let h = next.0 - current.0;
        let _ = write!(
            path,
            " C {:.6} {:.6}, {:.6} {:.6}, {:.6} {:.6}",
            current.0 + h / 3.0,
            current.1 + slopes[index] * h / 3.0,
            next.0 - h / 3.0,
            next.1 - slopes[index + 1] * h / 3.0,
            next.0,
            next.1
        );
    }
    path
}

/// Build the EQ trace as the source's cubic path in its 1000x200 virtual space.
/// `_height` is unused on purpose: Slint's `fit: fill` stretches this fixed
/// 1000x200 viewBox to the chart box, so the trace scales with the panel
/// height without regenerating points (see equalizer.slint curve Paths).
pub fn eq_curve_commands(gains: &[f32; BAND_COUNT], width: f32, _height: f32) -> String {
    eq_path(gains, width)
}

/// ARGB word -> Slint colour.
pub fn argb_to_color(argb: u32) -> slint::Color {
    slint::Color::from_argb_encoded(argb)
}

/// Slint colour -> ARGB word with opaque alpha.
pub fn color_to_argb(color: slint::Color) -> u32 {
    0xff00_0000 | color.as_argb_encoded() & 0x00ff_ffff
}
