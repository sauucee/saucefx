//! `settings.txt` codec.
//!
//! Mirrors `loadGuiSettings` / `saveGuiSettings` in `src/gui/Main.cpp:537-605`:
//! their six keys, plus the app's own `hinted=` and `accent-swatch=` markers,
//! LF-terminated, split at the first `=`. Keys are matched case-sensitively as
//! prefixes (`"theme="`), values are trimmed for theme/accent/autostart/
//! output/swatch but kept verbatim for the device and port names so a sink
//! identity is never replaced by its description.

/// Dark/light theme, stored as `dark` / `light`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ThemeMode {
    /// Dark theme (`theme=dark`, the source's mode 0 and default).
    #[default]
    Dark,
    /// Light theme (`theme=light`, source mode 1).
    Light,
}

/// The six persisted GUI settings, plus the app's own first-listen marker
/// and accent swatch (the legacy file format has no counterpart for either;
/// unknown keys are ignored by both readers).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GuiSettings {
    /// Saved theme.
    pub theme: ThemeMode,
    /// Whether `accent` is a user colour rather than the default.
    pub custom_accent: bool,
    /// Accent colour as ARGB with alpha forced to `0xff`, exactly like the
    /// source's `0xff000000u | rgb`.
    pub accent: u32,
    /// Index of the selected accent swatch (`accent-swatch=`), written only
    /// while `custom_accent` is false — a custom hex replaces the swatch.
    /// Missing, non-numeric or too-large values decode to `None`; an index
    /// beyond the shipped accent table is rejected by the UI when it is
    /// re-applied, so it never moves the selection.
    pub selected_accent: Option<usize>,
    /// Login autostart preference (`autostart=on|off`).
    pub autostart: bool,
    /// Whether the system default output is routed through SauceFX
    /// (`output=saucefx|system`).
    pub output_routed: bool,
    /// Remembered output device name, verbatim (`output-device=`).
    pub output_device: String,
    /// Remembered output port name, verbatim (`output-port=`).
    pub output_port: String,
    /// The first-listen routing guide was offered once (`hinted=on|off`).
    pub first_listen_hinted: bool,
}

impl Default for GuiSettings {
    fn default() -> Self {
        Self {
            theme: ThemeMode::Dark,
            custom_accent: false,
            // Rose — the same value as the binding's ACCENT_ROSE and the
            // first shipped swatch. This default is a sentinel: the host
            // only applies `accent` to the binding when custom_accent is
            // set, so a fresh profile draws the swatch, not this hex.
            accent: 0xfff2_486f,
            selected_accent: None,
            autostart: true,
            output_routed: false,
            output_device: String::new(),
            output_port: String::new(),
            first_listen_hinted: false,
        }
    }
}

/// Parse `settings.txt`.
///
/// One leading U+FEFF encoding marker is consumed before the first key, the way
/// JUCE's `loadFileAsString` discards a UTF-8 BOM (`Main.cpp:544`,
/// `juce_String.cpp` `createStringFromData`). It is only the first character of
/// the file: markers inside values are left alone.
pub fn parse_settings(text: &str) -> GuiSettings {
    let text = text.strip_prefix('\u{feff}').unwrap_or(text);
    let mut settings = GuiSettings::default();
    for raw in text.lines() {
        // Trim only the leading whitespace, the way `session.rs` does: the
        // writer stores device and port names verbatim, and a sink name may
        // legitimately end with a space, so the value side must survive intact.
        // A trailing `\r` is a CRLF line-ending artifact, not part of any
        // value, so it is stripped before the value is compared or stored.
        let line = raw.strip_suffix('\r').unwrap_or(raw).trim_start();
        if line.is_empty() {
            continue;
        }
        if let Some(value) = line.strip_prefix("theme=") {
            settings.theme = if value.trim().eq_ignore_ascii_case("light") {
                ThemeMode::Light
            } else {
                ThemeMode::Dark
            };
        } else if let Some(value) = line.strip_prefix("accent=") {
            apply_accent(&mut settings, value.trim());
        } else if let Some(value) = line.strip_prefix("accent-swatch=") {
            // A missing, non-numeric or out-of-`usize`-range value leaves
            // the field at its `None` default; the last valid line wins,
            // like every other key here, so an invalid line must not reset
            // an already-parsed swatch.
            if let Ok(index) = value.trim().parse() {
                settings.selected_accent = Some(index);
            }
        } else if let Some(value) = line.strip_prefix("autostart=") {
            settings.autostart = !value.trim().eq_ignore_ascii_case("off");
        } else if let Some(value) = line.strip_prefix("output=") {
            settings.output_routed = value.trim().eq_ignore_ascii_case("saucefx");
        } else if let Some(value) = line.strip_prefix("output-device=") {
            settings.output_device = value.to_string();
        } else if let Some(value) = line.strip_prefix("output-port=") {
            settings.output_port = value.to_string();
        } else if let Some(value) = line.strip_prefix("hinted=") {
            settings.first_listen_hinted = value.trim().eq_ignore_ascii_case("on");
        }
    }
    // Match fxpw_set_output and the NUL-terminated FXPWOutputState buffers.
    // A rejected identity would prevent restoring the route and can also
    // block subsequent settings saves. Keep valid unplugged devices intact.
    let device = settings.output_device.as_str();
    let port = settings.output_port.as_str();
    if matches!(device, "" | "SauceFX" | "auto_null")
        || device.starts_with("auto_null.")
        || device.len() >= 512
        || port.len() >= 256
        || !is_single_line(device)
        || !is_single_line(port)
    {
        settings.output_device.clear();
        settings.output_port.clear();
    }
    settings
}

/// `accent=` handling: `default`/empty clears the custom flag (the previously
/// parsed colour is kept, as in the source), otherwise a `#`-prefixed
/// six-character hex colour is parsed with the alpha forced opaque.
fn apply_accent(settings: &mut GuiSettings, value: &str) {
    if value.is_empty() || value.eq_ignore_ascii_case("default") {
        settings.custom_accent = false;
        return;
    }
    let digits = value.strip_prefix('#').unwrap_or(value);
    if digits.chars().count() != 6 {
        return;
    }
    settings.accent = 0xff00_0000 | (hex_digits(digits) & 0x00ff_ffff);
    settings.custom_accent = true;
}

/// Every hex digit in `value`, in order, zero when there are none.
///
/// This is the behaviour of JUCE's `CharacterFunctions::HexParser`, which
/// ignores non-hex characters rather than terminating the parse; the source
/// calls it through `String::getHexValue32()` (`Main.cpp:551-563`).
fn hex_digits(value: &str) -> u32 {
    let mut parsed = 0u32;
    for digit in value.chars() {
        if let Some(nibble) = digit.to_digit(16) {
            parsed = (parsed << 4) | nibble;
        }
    }
    parsed
}

/// Why a settings text cannot be written. Names are stored verbatim, so a name
/// containing a line break or NUL would forge a key line or break the C string
/// the native side reads; such a name is refused instead of escaped, truncated
/// or rewritten.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SettingsError {
    /// `output_device` contains CR, LF or NUL.
    UnrepresentableDeviceName,
    /// `output_port` contains CR, LF or NUL.
    UnrepresentablePortName,
}

/// Whether `name` can be written into a single `key=value` line.
fn is_single_line(name: &str) -> bool {
    !name.contains(['\r', '\n', '\0'])
}

/// Render `settings.txt`, LF-terminated, ending with a final newline.
///
/// Returns an error when a stored identity string cannot be represented as one
/// line; every other setting is still written exactly as before.
pub fn encode_settings(settings: &GuiSettings) -> Result<String, SettingsError> {
    if !is_single_line(&settings.output_device) {
        return Err(SettingsError::UnrepresentableDeviceName);
    }
    if !is_single_line(&settings.output_port) {
        return Err(SettingsError::UnrepresentablePortName);
    }
    let theme = match settings.theme {
        ThemeMode::Light => "light",
        ThemeMode::Dark => "dark",
    };
    let accent = if settings.custom_accent {
        format!("#{:06x}", settings.accent & 0x00ff_ffff)
    } else {
        "default".to_string()
    };
    // The swatch belongs to the default accent only: a custom hex replaces
    // it, so the key is written when and only when custom mode is off. An
    // empty swatch line keeps the legacy six-key byte layout untouched.
    let swatch = match settings.selected_accent {
        Some(index) if !settings.custom_accent => format!("accent-swatch={index}\n"),
        _ => String::new(),
    };
    Ok(format!(
        "theme={theme}\n\
         accent={accent}\n\
         {swatch}\
         autostart={}\n\
         output={}\n\
         output-device={}\n\
         output-port={}\n\
         hinted={}\n",
        if settings.autostart { "on" } else { "off" },
        if settings.output_routed {
            "saucefx"
        } else {
            "system"
        },
        settings.output_device,
        settings.output_port,
        if settings.first_listen_hinted {
            "on"
        } else {
            "off"
        }
    ))
}
