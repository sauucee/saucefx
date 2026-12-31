//! Layout contract against the real .slint sources. These read the UI files, so a
//! silent redesign or a drifted constant fails the test.

use std::fs;
use std::path::Path;

fn ui(name: &str) -> String {
    let path = Path::new(env!("CARGO_MANIFEST_DIR")).join("ui").join(name);
    fs::read_to_string(&path).unwrap_or_else(|error| panic!("read {path:?}: {error}"))
}

/// Value declared for `name` in a `.slint` source, e.g. `window-width: 1040px;`
/// yields `"1040px"`. `None` when the property is not declared.
fn declared_value(source: &str, name: &str) -> Option<String> {
    let marker = format!("{name}:");
    let start = source.find(&marker)? + marker.len();
    let rest = source[start..].trim_start();
    let end = rest.find(';')?;
    Some(rest[..end].trim().to_string())
}

/// Assert that a source file contains a substring, naming the file and the
/// expected substring when it does not. Use this for genuine source-string
/// presence checks; use `assert_eq!` with `declared_value` for values.
fn assert_contains(file: &str, source: &str, needle: &str) {
    assert!(source.contains(needle), "{file} must contain `{needle}`");
}

#[test]
fn shell_uses_the_reference_dimensions_and_spacing() {
    let palette = ui("palette.slint");
    for (name, expected) in [
        ("window-width", "1040px"),
        ("window-height", "568px"),
        ("shell-radius", "14px"),
        ("header-height", "52px"),
        ("header-pad-left", "18px"),
        ("header-pad-right", "12px"),
        ("select-height", "42px"),
        ("spectrum-height", "128px"),
        ("effects-width", "276px"),
        ("workspace-gap", "13px"),
        ("workspace-pad-h", "18px"),
        ("workspace-pad-top", "14px"),
        ("workspace-pad-bottom", "16px"),
        ("panel-radius", "12px"),
        ("eq-bands", "31"),
        ("spectrum-bands", "100"),
        ("effects", "5"),
    ] {
        assert_eq!(
            declared_value(&palette, name),
            Some(expected.to_string()),
            "palette.slint must declare `{name}: {expected}`"
        );
    }

    let window = ui("app-window.slint");
    assert_contains("app-window.slint", &window, "no-frame: true");
    assert_contains("app-window.slint", &window, "width: Layout.window-width");
    assert_contains("app-window.slint", &window, "height: Layout.window-height");
    assert_contains("app-window.slint", &window, "title: root.window-caption;");
    assert_contains(
        "app-window.slint",
        &window,
        "in property <string> window-caption: \"SauceFX\";",
    );
    assert!(
        !window.contains("no audio connection"),
        "app-window.slint must not carry the preview-only `no audio connection` caption"
    );
    let preview =
        fs::read_to_string(Path::new(env!("CARGO_MANIFEST_DIR")).join("src/bin/preview.rs"))
            .expect("read preview.rs");
    assert_contains("src/bin/preview.rs", &preview, "set_window_caption(");
    assert_contains("src/bin/preview.rs", &preview, "no audio connection");

    let header = ui("header.slint");
    assert_contains("header.slint", &header, "height: Layout.header-height");
    assert_contains("header.slint", &header, "frontend/public/saucefx-mark.svg");
    for label in ["SauceFX", "AUDIO ENHANCER"] {
        assert_contains("header.slint", &header, label);
    }
    assert_contains("header.slint", &header, "width: 58px");
    assert_contains("header.slint", &header, "text: root.on ? \"ON\" : \"OFF\"");
    assert_contains("header.slint", &header, "button-width: 30px");
    let selectors = ui("selectors.slint");
    assert_contains("selectors.slint", &selectors, "padding-right: 13px");
}

#[test]
fn spectrum_draws_one_hundred_band_major_bars_that_clear_when_off() {
    let spectrum = ui("spectrum.slint");

    assert_contains("spectrum.slint", &spectrum, "in property <[float]> bars");
    assert_contains("spectrum.slint", &spectrum, "for bar[i] in root.bars");
    for constant in ["960px", "120px", "27px", "9.1px", "4px", "100px"] {
        assert_contains("spectrum.slint", &spectrum, constant);
    }
    assert_contains("spectrum.slint", &spectrum, "max(1px");
    assert_contains("spectrum.slint", &spectrum, "@linear-gradient");
    assert_contains("spectrum.slint", &spectrum, "Audio processing is off");
    assert!(
        !spectrum.contains("Processing paused"),
        "spectrum.slint must not carry the invented `Processing paused` caption"
    );
    assert_contains("spectrum.slint", &spectrum, "if !root.power");
}

#[test]
fn equalizer_uses_the_source_virtual_geometry_and_cubic_curve() {
    let equalizer = ui("equalizer.slint");

    for constant in ["1000", "200"] {
        assert_contains("equalizer.slint", &equalizer, constant);
    }
    assert_contains("equalizer.slint", &equalizer, "viewbox-width: 1000");
    assert_contains("equalizer.slint", &equalizer, "viewbox-height: 200");
    assert_contains("equalizer.slint", &equalizer, "fill:");

    let binding = fs::read_to_string(
        Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("src")
            .join("binding.rs"),
    )
    .expect("read binding.rs");
    assert_contains("src/binding.rs", &binding, "EQ_VIEW_WIDTH: f32 = 1000.0");
    assert_contains("src/binding.rs", &binding, "EQ_VIEW_HEIGHT: f32 = 200.0");
    assert_contains("src/binding.rs", &binding, "EQ_PLOT_TOP: f32 = 12.0");
    assert_contains("src/binding.rs", &binding, "EQ_PLOT_BOTTOM: f32 = 188.0");
}

#[test]
fn every_effect_label_and_eq_caption_is_the_reference_string() {
    let binding = fs::read_to_string(
        Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("src")
            .join("binding.rs"),
    )
    .expect("read binding.rs");
    for name in [
        "Clarity",
        "Ambience",
        "Surround",
        "Dynamic Boost",
        "Bass Boost",
    ] {
        assert_contains("src/binding.rs", &binding, name);
    }
    for caption in [
        "20", "50", "100", "200", "400", "800", "1.3k", "2.5k", "5k", "10k", "20k",
    ] {
        assert_contains("src/binding.rs", &binding, &format!("\"{caption}\""));
    }
    assert_contains(
        "src/binding.rs",
        &binding,
        "EQ_LABEL_INDICES: [usize; 11] = [0, 4, 7, 10, 13, 16, 18, 21, 24, 27, 30]",
    );
}

#[test]
fn dialogs_carry_the_full_reference_controls() {
    let settings = ui("settings.slint");
    for needle in [
        "Settings",
        "Appearance, presets, and startup behavior.",
        "APPEARANCE",
        "PRESETS",
        "Theme",
        "Soft light or low-contrast dark surfaces.",
        "Accent",
        "Used for controls and the live spectrum.",
        "Dark",
        "Light",
        "Import",
        "Export",
        "Save preset",
        "Start at login",
        "Keep the engine ready in the background.",
        "Quit SauceFX",
        "AGPL-3.0",
    ] {
        assert_contains("settings.slint", &settings, needle);
    }
    assert_contains("settings.slint", &settings, "width: 604px");

    let save = ui("save-preset.slint");
    for needle in [
        "Save preset",
        "Creates a new custom preset. Factory presets are never overwritten.",
        // The reference label text is "Preset name" uppercased by CSS
        // (.field-label text-transform); Slint has no text-transform, so the
        // source carries the already-uppercased string.
        "PRESET NAME",
        "letter-spacing: 1.1px",
        "Cancel",
        "root.error",
    ] {
        assert_contains("save-preset.slint", &save, needle);
    }
    assert_contains("save-preset.slint", &save, "width: 424px");
    // styles.css .text-input:focus: accent border plus the 3px accent-wash
    // box-shadow ring; the dialog auto-focuses the field on open.
    assert_contains(
        "save-preset.slint",
        &save,
        "field.has-focus ? Palette.accent-border",
    );
    assert_contains("save-preset.slint", &save, "Palette.accent-wash");
}

#[test]
fn header_icons_keep_the_measured_boxes() {
    let palette = ui("palette.slint");
    let header = ui("header.slint");

    // measure/default.json `logo`: 15.1x29 at x18 y12. The mark sits on the
    // 18px titlebar padding edge and is centred in the 52px bar, so
    // (52 - 29) / 2 = 11.5, which the reference reports as 12.
    assert_contains("palette.slint", &palette, "brand-mark-width: 15px;");
    assert_contains("palette.slint", &palette, "brand-mark-height: 29px;");
    assert_contains("palette.slint", &palette, "header-pad-left: 18px;");
    assert_contains("header.slint", &header, "x: Layout.header-pad-left - 1px;");
    assert_contains("header.slint", &header, "width: Layout.brand-mark-width;");
    assert_contains("header.slint", &header, "height: Layout.brand-mark-height;");
    assert_contains(
        "header.slint",
        &header,
        "y: (parent.height - 1px - Layout.brand-mark-height) / 2;",
    );

    // measure/default.json `power`: a 58x30 pill at x857 y11.5, i.e.
    // 1040 - 171 - 12 = 857 and (52 - 30) / 2 = 11 centred in the bar;
    // measure/icons.json `lucide-power`: a 13x13 glyph centred in the pill.
    assert_contains("header.slint", &header, "width: 58px;");
    assert_contains(
        "header.slint",
        &header,
        "height: Layout.power-control-height;",
    );
    assert_contains("header.slint", &header, "width: 13px;");
    assert_contains("header.slint", &header, "height: 13px;");
    assert_contains("header.slint", &header, "y: (parent.height - 13px) / 2");
    assert_contains(
        "header.slint",
        &header,
        "x: parent.width - self.width - (Layout.header-pad-right - 1px);",
    );
    assert_contains("header.slint", &header, "width: 171px;");
    assert_contains(
        "header.slint",
        &header,
        "y: (Layout.header-height - Layout.power-control-height) / 2 - 0.5px;",
    );
}
