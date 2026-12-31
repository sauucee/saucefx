//! Behavioural tests for the preview binding against the protected reference
//! semantics (`frontend/src/App.tsx`, `Spectrum.tsx`, `Equalizer.tsx`).

use std::cell::RefCell;
use std::rc::Rc;

use saucefx_core::state::{BAND_COUNT, EFFECT_COUNT};
use saucefx_ui::binding::{
    ACCENT_ROSE, EditOutcome, FACTORY_PRESET_COUNT, MenuRow, PresetFixture, SPECTRUM_BANDS,
    SPECTRUM_HISTORY, SPECTRUM_SLOTS, SpectrumHistory, TOAST_DURATION_MS, UiBinding, argb_to_color,
    color_to_argb, eq_curve_commands, factory_fixtures, format_gain,
};

const BLUE: u32 = 0xff3b82f6;
const ROSE: u32 = ACCENT_ROSE;

#[test]
fn default_binding_starts_powered_with_a_clean_session() {
    let binding = UiBinding::default();
    assert!(binding.power());
    assert_eq!(binding.effects(), [0.0; EFFECT_COUNT]);
    assert_eq!(binding.eq_gains(), [0.0; BAND_COUNT]);
    assert!(!binding.edited());
    assert_eq!(binding.preset_name(), "Default");
    // The reference starts unrouted on Automatic until the user chooses.
    assert_eq!(binding.output_name(), "Automatic");
    assert!(!binding.settings_open());
    assert!(!binding.save_open());
    assert!(
        binding.autostart(),
        "start at login is on by default (owner decision 2026-11-19)"
    );
}

#[test]
fn effect_and_eq_edits_stay_pending_until_applied() {
    let mut binding = UiBinding::default();
    assert_eq!(binding.set_effect(0, 7.0), EditOutcome::Applied);
    assert_eq!(binding.effects()[0], 7.0);
    assert!(binding.edited());
    assert_eq!(binding.state().applied_effect(0), Some(0.0));

    binding.apply_current();
    assert!(!binding.edited());
    assert_eq!(binding.state().applied_effect(0), Some(7.0));
}

#[test]
fn effect_edits_are_clamped_to_the_reference_zero_to_ten_scale() {
    let mut binding = UiBinding::default();
    assert_eq!(binding.set_effect(2, 42.0), EditOutcome::Applied);
    assert_eq!(binding.effects()[2], 10.0);
    binding.set_effect(2, -3.0);
    assert_eq!(binding.effects()[2], 0.0);
    assert_eq!(binding.set_effect(5, 1.0), EditOutcome::OutOfRange);
    assert_eq!(binding.set_effect(0, f32::NAN), EditOutcome::NotFinite);
}

#[test]
fn eq_sliders_move_in_whole_decibels_like_the_reference() {
    let mut binding = UiBinding::default();
    assert_eq!(binding.set_eq_gain(4, 3.4), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[4], 3.0);
    assert_eq!(binding.set_eq_gain(4, 3.6), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[4], 4.0);
    assert_eq!(binding.set_eq_gain(4, -12.4), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[4], -12.0);
}

#[test]
fn power_off_blocks_preset_effect_eq_and_reset_but_not_output_or_settings() {
    let mut binding = UiBinding::default();
    binding.set_effect(1, 5.0);
    binding.set_eq_gain(2, 6.0);
    binding.apply_current();

    binding.toggle_power();
    assert!(!binding.power());

    assert_eq!(
        binding.set_effect(1, 2.0),
        EditOutcome::PoweredOff,
        "effect edits are disabled while processing is off"
    );
    assert_eq!(binding.set_eq_gain(2, 1.0), EditOutcome::PoweredOff);

    binding.reset_effects();
    binding.reset_eq();
    assert_eq!(
        binding.effects()[1],
        5.0,
        "the resets cannot rewrite a paused rack"
    );
    assert_eq!(binding.eq_gains()[2], 6.0);

    assert!(
        !binding.choose_preset(1),
        "preset switching is disabled while processing is off"
    );
    assert_eq!(binding.preset_name(), "Default");

    assert!(
        binding.choose_output(5),
        "output routing stays available while paused"
    );
    assert_eq!(binding.output_name(), "Direct playback");
    binding.open_settings();
    assert!(
        binding.settings_open(),
        "settings stay available while paused"
    );
    binding.close_settings();

    binding.toggle_power();
    assert_eq!(
        binding.set_effect(1, 2.0),
        EditOutcome::Applied,
        "editing resumes when processing returns"
    );
}

#[test]
fn accent_display_forces_rose_unless_a_valid_custom_hex_is_enabled() {
    let mut binding = UiBinding::default();

    binding.set_custom_accent(false);
    binding.set_accent(BLUE);
    assert_eq!(
        binding.display_accent(),
        ROSE,
        "App.tsx uses ACCENTS[0] when customAccent is false, even for a known hex"
    );
    assert_eq!(binding.accent_name(), "Rose");

    binding.set_custom_accent(true);
    assert_eq!(binding.display_accent(), BLUE);
    assert_eq!(
        binding.accent_name(),
        "Blue",
        "a known valid hex keeps its real name once custom accents are on"
    );

    binding.set_accent(0xff010203);
    assert_eq!(binding.display_accent(), 0xff010203);
    assert_eq!(binding.accent_name(), "Custom");

    binding.set_custom_accent(false);
    assert_eq!(
        binding.display_accent(),
        ROSE,
        "invalid hex falls back to Rose"
    );
}

#[test]
fn stale_accent_hex_is_not_trusted_when_the_custom_flag_is_off() {
    let mut binding = UiBinding::default();
    binding.set_accent(0xff12a8a0);
    binding.set_custom_accent(true);
    assert_eq!(binding.display_accent(), 0xff12a8a0);
    binding.set_custom_accent(false);
    assert_eq!(binding.display_accent(), ROSE);
    assert_eq!(binding.accent_name(), "Rose");
}

#[test]
fn spectrum_history_keeps_ten_slots_per_band_and_one_impulse_travels_centre_out() {
    assert_eq!(SPECTRUM_BANDS, 10);
    assert_eq!(SPECTRUM_HISTORY, 10);
    assert_eq!(SPECTRUM_SLOTS, 100);

    let mut history = SpectrumHistory::default();
    assert!(
        history.bars().iter().all(|bar| *bar == 0.0),
        "the native host starts with an empty history"
    );

    let mut values = [0.0; SPECTRUM_BANDS];
    values[3] = 1.0;
    history.push(&values, 0);
    assert_eq!(history.bars()[3 * SPECTRUM_HISTORY + 5], 1.0);
    assert_eq!(
        history.bars().iter().filter(|bar| **bar > 0.0).count(),
        1,
        "a single push fills only the middle slot"
    );

    // 5 -> 4 (and 5) -> (3,6) -> (2,7) -> (1,8) -> (0,9) -> gone
    let mut visible = vec![];
    for step in 0..6 {
        if step > 0 {
            history.push(&[0.0; SPECTRUM_BANDS], step as u64);
        }
        let row: Vec<usize> = (0..SPECTRUM_HISTORY)
            .filter(|slot| history.bars()[3 * SPECTRUM_HISTORY + slot] > 0.0)
            .collect();
        visible.push(row);
    }
    assert_eq!(
        visible,
        vec![
            vec![5],
            vec![4],
            vec![3, 6],
            vec![2, 7],
            vec![1, 8],
            vec![0, 9],
        ]
    );

    history.push(&[0.0; SPECTRUM_BANDS], 7);
    assert!(
        history.bars().iter().all(|bar| *bar == 0.0),
        "the impulse leaves the row after five further pushes"
    );
}

#[test]
fn spectrum_history_commits_band_zero_before_later_bands() {
    let mut history = SpectrumHistory::default();
    let mut values = [0.0; SPECTRUM_BANDS];
    for (band, slot) in values.iter_mut().enumerate() {
        *slot = (band + 1) as f32 / 10.0;
    }
    history.push(&values, 0);
    for (band, value) in values.iter().enumerate() {
        assert_eq!(
            history.bars()[band * SPECTRUM_HISTORY + SPECTRUM_HISTORY / 2],
            *value
        );
    }
}

#[test]
fn spectrum_bars_go_idle_after_the_reference_timeout_and_clear_when_off() {
    let mut binding = UiBinding::default();
    let mut values = [0.0; SPECTRUM_BANDS];
    values[0] = 0.8;
    binding.push_spectrum(&values, 1_000);
    assert_eq!(
        binding.spectrum_alpha(999),
        0.78,
        "a clock rollback must not keep animating"
    );
    assert_eq!(binding.spectrum_alpha(1_000), 1.0);
    assert_eq!(binding.spectrum_alpha(2_199), 1.0);
    assert_eq!(
        binding.spectrum_alpha(2_200),
        0.78,
        "bars fade to 0.78 once 1200 ms pass without a frame"
    );

    binding.toggle_power();
    assert!(
        binding.spectrum_bars().iter().all(|bar| *bar == 0.0),
        "power off clears every bar"
    );
    binding.toggle_power();
    assert!(
        binding.spectrum_bars().iter().all(|bar| *bar == 0.0),
        "returning does not resurrect stale history"
    );
}

#[test]
fn resumed_spectrum_starts_with_only_the_new_sample() {
    let mut binding = UiBinding::default();
    binding.push_spectrum(&[0.75; SPECTRUM_BANDS], 100);
    assert!(binding.spectrum_bars().contains(&0.75));
    binding.clear_spectrum();
    binding.push_spectrum(&[0.25; SPECTRUM_BANDS], 200);
    let bars = binding.spectrum_bars();
    assert!(!bars.contains(&0.75));
    assert!(bars.contains(&0.25));
}

#[test]
fn spectrum_colours_follow_the_source_gradient_maths() {
    let binding = UiBinding::default();
    let (edge, centre) = binding.spectrum_colours();
    // Pulse rose #f2486f: edge = channel * 0.82, centre = channel + (255-channel) * 0.16.
    assert_eq!(edge, 0xffc63b5b);
    assert_eq!(centre, 0xfff46586);

    let mut binding = binding;
    binding.set_custom_accent(true);
    binding.set_accent(0xff000000);
    let (edge, centre) = binding.spectrum_colours();
    assert_eq!(edge, 0xff000000);
    assert_eq!(
        centre, 0xff292929,
        "black lightens by 16% of the way to 255"
    );
}

type EqPoint = [f64; 2];

#[derive(Clone, Copy, Debug, PartialEq)]
struct EqSegment {
    from: EqPoint,
    control1: EqPoint,
    control2: EqPoint,
    to: EqPoint,
}

impl EqSegment {
    fn at(self, t: f64) -> EqPoint {
        std::array::from_fn(|axis| {
            (1.0 - t).powi(3) * self.from[axis]
                + 3.0 * (1.0 - t).powi(2) * t * self.control1[axis]
                + 3.0 * (1.0 - t) * t * t * self.control2[axis]
                + t.powi(3) * self.to[axis]
        })
    }

    fn derivative(self, t: f64) -> EqPoint {
        std::array::from_fn(|axis| {
            3.0 * (1.0 - t).powi(2) * (self.control1[axis] - self.from[axis])
                + 6.0 * (1.0 - t) * t * (self.control2[axis] - self.control1[axis])
                + 3.0 * t * t * (self.to[axis] - self.control2[axis])
        })
    }

    fn second_derivative(self, t: f64) -> EqPoint {
        std::array::from_fn(|axis| {
            6.0 * (1.0 - t) * (self.control2[axis] - 2.0 * self.control1[axis] + self.from[axis])
                + 6.0 * t * (self.to[axis] - 2.0 * self.control2[axis] + self.control1[axis])
        })
    }

    fn slope(self, t: f64) -> f64 {
        let [dx, dy] = self.derivative(t);
        assert!(dx > 0.0, "EQ must progress left to right: {self:?}");
        dy / dx
    }

    fn bend(self, t: f64) -> f64 {
        let [dx, dy] = self.derivative(t);
        let [ddx, ddy] = self.second_derivative(t);
        (ddy * dx - dy * ddx) / dx.powi(3)
    }
}

/// Read the actual SVG sent to Slint, including its decimal serialization.
/// Reject extra move/line commands so disjoint or flattened paths cannot pass.
fn eq_segments(commands: &str) -> Vec<EqSegment> {
    let fields: Vec<_> = commands
        .split(|ch: char| ch.is_ascii_whitespace() || ch == ',')
        .filter(|field| !field.is_empty())
        .collect();
    assert_eq!(fields.len(), 3 + (BAND_COUNT - 1) * 7);
    assert_eq!(fields[0], "M");
    let coordinate = |raw: &str| {
        let value = raw.parse::<f64>().expect("numeric EQ path coordinate");
        assert!(value.is_finite(), "non-finite EQ coordinate: {raw}");
        value
    };
    let mut from = [coordinate(fields[1]), coordinate(fields[2])];
    let (curves, remainder) = fields[3..].as_chunks::<7>();
    assert!(remainder.is_empty());
    curves
        .iter()
        .map(|fields| {
            assert_eq!(fields[0], "C", "each band pair uses one connected cubic");
            let segment = EqSegment {
                from,
                control1: [coordinate(fields[1]), coordinate(fields[2])],
                control2: [coordinate(fields[3]), coordinate(fields[4])],
                to: [coordinate(fields[5]), coordinate(fields[6])],
            };
            from = segment.to;
            segment
        })
        .collect()
}

fn eq_profiles() -> Vec<(&'static str, [f32; BAND_COUNT])> {
    let mut impulse = [0.0; BAND_COUNT];
    impulse[17] = 12.0;
    let mut valley = [0.0; BAND_COUNT];
    valley[17] = -12.0;
    let mut endpoints = [0.0; BAND_COUNT];
    endpoints[0] = 12.0;
    endpoints[BAND_COUNT - 1] = -12.0;
    vec![
        ("flat", [0.0; BAND_COUNT]),
        ("upper limit", [12.0; BAND_COUNT]),
        ("lower limit", [-12.0; BAND_COUNT]),
        ("isolated band", impulse),
        ("isolated valley", valley),
        ("endpoints", endpoints),
        (
            "ramp",
            std::array::from_fn(|band| -12.0 + 24.0 * band as f32 / (BAND_COUNT - 1) as f32),
        ),
        (
            "step",
            std::array::from_fn(|band| if band < 17 { -12.0 } else { 12.0 }),
        ),
        (
            "alternating limits",
            std::array::from_fn(|band| if band % 2 == 0 { 12.0 } else { -12.0 }),
        ),
        (
            "rounded preset",
            [
                -6.0, -5.0, -3.0, -2.0, 0.0, 2.0, 3.0, 5.0, 6.0, 7.0, 8.0, 9.0, 9.0, 9.0, 8.0, 7.0,
                6.0, 5.0, 3.0, 2.0, 0.0, -2.0, -3.0, -5.0, -6.0, -7.0, -5.0, -3.0, -1.0, 1.0, 1.0,
            ],
        ),
        (
            // Preset/session EQ gains are real engine values with fractions,
            // so the trace must interpolate fractional knots unchanged.
            "fractional preset",
            [
                0.0, 0.6, 1.2, 1.8, 2.0, 2.4, 3.0, 3.6, 4.2, 4.8, 5.4, 6.0, 5.4, 4.8, 4.2, 3.6,
                3.0, 2.4, 1.8, 1.2, 0.6, 0.0, -0.6, -1.2, -1.8, -2.4, -3.0, -3.6, -4.2, -4.8, -5.4,
            ],
        ),
    ]
}

#[test]
fn eq_curve_passes_through_every_band_without_turning_back() {
    for (name, gains) in eq_profiles() {
        for width in [480.0, 1000.0, 1600.0] {
            let segments = eq_segments(&eq_curve_commands(&gains, width, 200.0));
            for (band, segment) in segments.iter().enumerate() {
                for (index, point) in [(band, segment.from), (band + 1, segment.to)] {
                    let x = (index as f64 + 0.5) / BAND_COUNT as f64 * f64::from(width);
                    let y = 12.0 + (12.0 - f64::from(gains[index])) / 24.0 * 176.0;
                    assert!((point[0] - x).abs() < 1e-5, "{name}: band {index} x");
                    assert!((point[1] - y).abs() < 1e-5, "{name}: band {index} y");
                }
                for sample in 0..=32 {
                    let t = f64::from(sample) / 32.0;
                    assert!(segment.derivative(t)[0] > 0.0, "{name}: band {band}");
                    assert!(segment.at(t).iter().all(|value| value.is_finite()));
                }
            }
        }
    }
}

#[test]
fn eq_curve_is_a_natural_cubic_spline_through_every_handle() {
    // Coordinates are serialized to six decimals, so a parsed control
    // point is within 5e-7 of the emitted value: first-derivative jumps
    // stay below ~3e-6 and second-derivative jumps below ~1.2e-5. The
    // tolerances below sit just above those rounding bounds.
    for (name, gains) in eq_profiles() {
        for width in [480.0, 1000.0, 1600.0] {
            let segments = eq_curve_segments(&gains, width);
            assert_eq!(segments.len(), BAND_COUNT - 1, "{name}");
            // Handle alignment: every segment starts/ends exactly on its
            // band's (x, y) (same tolerance as the through-every-band test).
            for (band, segment) in segments.iter().enumerate() {
                for (index, point) in [(band, segment.from), (band + 1, segment.to)] {
                    let x = (index as f64 + 0.5) / BAND_COUNT as f64 * width;
                    let y = 12.0 + (12.0 - f64::from(gains[index])) / 24.0 * 176.0;
                    assert!((point[0] - x).abs() < 1e-5, "{name}: band {index} x");
                    assert!((point[1] - y).abs() < 1e-5, "{name}: band {index} y");
                }
            }
            // C1 and C2 at every internal join: both the derivative vector
            // and the second-derivative vector must match across the join.
            for (band, pair) in segments.windows(2).enumerate() {
                assert_eq!(pair[0].to, pair[1].from, "{name}: join {band}");
                for axis in 0..2 {
                    assert!(
                        (pair[0].derivative(1.0)[axis] - pair[1].derivative(0.0)[axis]).abs()
                            < 1e-5,
                        "{name}: first-derivative jump at band {} axis {axis} (width {width})",
                        band + 1
                    );
                    assert!(
                        (pair[0].second_derivative(1.0)[axis]
                            - pair[1].second_derivative(0.0)[axis])
                            .abs()
                            < 3e-5,
                        "{name}: second-derivative jump at band {} axis {axis} (width {width})",
                        band + 1
                    );
                }
            }
            // Natural boundary conditions: zero second derivative at the ends.
            assert!(
                segments[0]
                    .second_derivative(0.0)
                    .iter()
                    .all(|v| v.abs() < 3e-5),
                "{name}: natural start (width {width})"
            );
            assert!(
                segments
                    .last()
                    .unwrap()
                    .second_derivative(1.0)
                    .iter()
                    .all(|v| v.abs() < 3e-5),
                "{name}: natural end (width {width})"
            );
        }
    }
}

fn eq_curve_segments(gains: &[f32; BAND_COUNT], width: f64) -> Vec<EqSegment> {
    eq_segments(&eq_curve_commands(gains, width as f32, 200.0))
}

#[test]
fn eq_curve_has_matching_slopes_at_every_band() {
    // Slope (dy/dx) is the x-normalised view of the first-derivative
    // continuity checked vector-wise above; kept as its own assertion.
    for (name, gains) in eq_profiles() {
        for width in [480.0, 1000.0, 1600.0] {
            let segments = eq_segments(&eq_curve_commands(&gains, width, 200.0));
            for (band, pair) in segments.windows(2).enumerate() {
                assert_eq!(pair[0].to, pair[1].from);
                assert!(
                    (pair[0].slope(1.0) - pair[1].slope(0.0)).abs() < 2e-5,
                    "{name}: slope jump at band {} (width {width})",
                    band + 1
                );
            }
        }
    }
}

#[test]
fn eq_curve_preserves_straight_profiles() {
    for gain in [-12.0, 0.0, 12.0] {
        let expected_y = 12.0 + (12.0 - f64::from(gain)) / 24.0 * 176.0;
        let segments = eq_segments(&eq_curve_commands(&[gain; BAND_COUNT], 1000.0, 200.0));
        for segment in segments {
            for sample in 0..=16 {
                assert!((segment.at(f64::from(sample) / 16.0)[1] - expected_y).abs() < 1e-5);
            }
        }
    }
    let ramp = std::array::from_fn(|band| -12.0 + 24.0 * band as f32 / 30.0);
    for segment in eq_segments(&eq_curve_commands(&ramp, 1000.0, 200.0)) {
        assert!(
            segment.bend(0.5).abs() < 2e-5,
            "a straight ramp stays straight"
        );
    }
}

#[test]
fn eq_extreme_step_keeps_smooth_overshoot_instead_of_clipping_into_corners() {
    let gains = std::array::from_fn(|band| if band < 17 { -12.0 } else { 12.0 });
    let segments = eq_segments(&eq_curve_commands(&gains, 1000.0, 200.0));
    let mut lowest = f64::INFINITY;
    let mut highest = f64::NEG_INFINITY;
    for segment in segments {
        for sample in 0..=64 {
            let y = segment.at(f64::from(sample) / 64.0)[1];
            let gain = 12.0 - (y - 12.0) / 176.0 * 24.0;
            lowest = lowest.min(gain);
            highest = highest.max(gain);
        }
    }
    // Natural interpolation is not monotone. Preserve its smooth overshoot;
    // the input/DSP gains remain at +/-12 and the chart has visual padding.
    assert!(
        highest > 12.25 && highest < 18.0,
        "upper step overshoot: {highest}"
    );
    assert!(
        lowest < -12.25 && lowest > -18.0,
        "lower step overshoot: {lowest}"
    );
}

#[test]
fn palette_colour_round_trips_between_argb_and_slint() {
    for argb in [0xfff2486f, 0xff000000, 0xffffffff] {
        assert_eq!(color_to_argb(argb_to_color(argb)), argb);
    }
    assert_eq!(
        color_to_argb(argb_to_color(0x8012_3456)),
        0xff12_3456,
        "the preview palette always draws opaque colours"
    );
}

#[test]
fn save_command_is_not_a_reserved_preset_name() {
    for label in ["Save current mix", "Save current…"] {
        let mut binding = UiBinding::default();
        let mut fixtures = factory_fixtures();
        let mut custom = fixtures[0].clone();
        custom.label = label.into();
        custom.path = "/presets/custom.fac".into();
        custom.factory = false;
        fixtures.push(custom);
        binding.install_presets(fixtures);
        let index = binding.find_preset_by_path("/presets/custom.fac").unwrap();
        assert!(binding.choose_preset(index));
        assert_eq!(binding.selected_preset_path(), "/presets/custom.fac");
        assert!(!binding.save_open());
        assert_eq!(
            binding
                .preset_labels()
                .iter()
                .filter(|s| *s == label)
                .count(),
            1
        );
        let last = binding.preset_rows().len() - 1;
        assert!(binding.choose_preset(last));
        assert!(binding.save_open());
        binding.set_save_name(label);
        assert_eq!(
            binding.save_error(),
            Some("A preset with this name already exists.")
        );
    }
}

#[test]
fn save_dialog_validates_names_and_suggests_the_reference_title() {
    let mut binding = UiBinding::default();
    assert_eq!(binding.save_suggestion(), "Default Custom");
    binding.open_save();
    assert_eq!(binding.save_name(), "Default Custom");
    assert!(binding.save_valid());
    assert_eq!(binding.save_error(), None);

    binding.set_save_name("   ");
    assert_eq!(binding.save_error(), Some("Enter a name for this preset."));
    assert!(!binding.save_valid());
    assert!(!binding.confirm_save(), "an invalid name cannot save");

    binding.set_save_name("music");
    assert_eq!(
        binding.save_error(),
        Some("A preset with this name already exists."),
        "duplicate detection is case-insensitive like the reference"
    );
    assert!(!binding.save_valid());

    binding.set_save_name("Evening listen");
    assert!(binding.save_valid());
    assert!(binding.confirm_save());
    assert!(!binding.save_open());
}

#[test]
fn save_dialog_refreshes_the_suggestion_from_both_entry_points() {
    let mut binding = UiBinding::default();
    // Settings → Save preset opens with the reference suggestion.
    binding.open_save();
    assert_eq!(binding.save_name(), "Default Custom");

    // Cancelling drops the unfinished name instead of keeping it for the
    // next open: the reference resets `name` to `suggestion` on every open.
    binding.set_save_name("oldname");
    binding.close_save();
    assert_eq!(binding.save_name(), "", "cancel drops the unfinished name");

    // Switch to General, then open the preset menu's "Save current…" row.
    assert!(binding.choose_preset(2));
    assert_eq!(binding.preset_name(), "General");
    let last = binding.preset_rows().len() - 1;
    assert!(binding.choose_preset(last));
    assert!(binding.save_open());
    assert_eq!(
        binding.save_name(),
        "General Custom",
        "the menu path suggests the selected preset, not the cancelled name"
    );
    assert!(binding.save_valid(), "a suggestion is always a valid name");
    assert!(
        !binding.preset_menu_open(),
        "picking the action row closes the preset menu"
    );
}

#[test]
fn catalog_groups_by_fixture_flag_when_handed_a_combined_scan_list() {
    let mut binding = UiBinding::default();
    let factory = PresetFixture::flat("Default", true);
    let mut user = PresetFixture::flat("Evening listen", false);
    user.path = "/home/u/.local/share/saucefx/presets/Evening listen.fac".into();

    // The host scans factory and user directories into one list with a flag
    // per fixture; the catalog must group by that flag, not by argument.
    binding.install_catalog(vec![factory, user], Vec::new(), Vec::new(), 1);

    let rows = binding.preset_rows();
    let factory_i = rows.iter().position(|row| row.label == "Default").unwrap();
    let custom_i = rows
        .iter()
        .position(|row| row.is_group && row.label == "CUSTOM")
        .unwrap();
    let user_i = rows
        .iter()
        .position(|row| row.label == "Evening listen")
        .unwrap();
    assert!(factory_i < custom_i && custom_i < user_i);
    assert_eq!(rows[factory_i].detail, "");
    assert_eq!(rows[user_i].detail, "Custom");
    assert!(rows.last().unwrap().label.starts_with("Save current"));
    assert!(binding.choose_preset(user_i));
    assert_eq!(binding.preset_name(), "Evening listen");
}

#[test]
fn apply_saved_preset_installs_selects_and_closes_the_layers() {
    let mut binding = UiBinding::default();
    binding.open_save();
    binding.set_save_name("Evening listen");

    // The host rescans the library after the engine writes the file; the
    // scanned fixtures carry the real path and the CUSTOM group.
    let scanned = vec![PresetFixture {
        label: "Evening listen".into(),
        factory: false,
        effects: [0.0; EFFECT_COUNT],
        eq: [0.0; BAND_COUNT],
        path: "/home/u/.local/share/saucefx/presets/Evening listen.fac".into(),
    }];
    let saved_path = scanned[0].path.clone();
    binding.apply_saved_preset("Evening listen", &saved_path, scanned);

    assert!(!binding.save_open(), "the save layer closes");
    assert!(
        !binding.settings_open(),
        "an in-settings save closes both layers"
    );
    assert_eq!(
        binding.selected_preset_path(),
        "/home/u/.local/share/saucefx/presets/Evening listen.fac",
        "the saved preset becomes the selection"
    );
    let labels = binding.preset_labels();
    assert!(
        labels.iter().any(|label| label == "Evening listen"),
        "the saved preset joins the catalog: {labels:?}"
    );
    match binding.toast_message() {
        Some(message) => assert!(message.contains("Evening listen"), "{message}"),
        None => panic!("the save announces itself in a toast"),
    }
}

#[test]
fn preset_selection_by_path_selects_without_touching_the_engine() {
    let mut binding = UiBinding::default();
    let fixture = PresetFixture {
        label: "Imported".into(),
        factory: false,
        effects: [1.0; EFFECT_COUNT],
        eq: [2.0; BAND_COUNT],
        path: "/x/Imported.fac".into(),
    };
    let refreshed_fixture = fixture.clone();
    let saved_path = fixture.path.clone();
    binding.apply_saved_preset("Imported", &saved_path, vec![fixture]);

    // The host refreshes the preset rows after an import; the outputs and
    // the current selection row stay intact across the reinstall.
    let refreshed = vec![
        PresetFixture {
            label: "Factory".into(),
            factory: true,
            effects: [0.0; EFFECT_COUNT],
            eq: [0.0; BAND_COUNT],
            path: "/fac/Factory.fac".into(),
        },
        refreshed_fixture,
    ];
    binding.install_presets(refreshed);
    assert!(binding.preset_labels().contains(&"Factory".to_string()));
    assert_eq!(binding.selected_preset_path(), "/x/Imported.fac");
    assert!(binding.select_preset_by_path("/x/Imported.fac"));
    assert_eq!(binding.selected_preset_path(), "/x/Imported.fac");
    assert_eq!(binding.selected_preset_label(), "Imported");
    assert!(
        !binding.select_preset_by_path("/x/absent.fac"),
        "an unknown path keeps the current selection"
    );
    assert_eq!(binding.selected_preset_path(), "/x/Imported.fac");
}

#[test]
fn save_and_import_rebuilds_keep_user_presets_in_the_custom_group() {
    let mut binding = UiBinding::default();
    binding.apply_saved_preset(
        "Imported",
        "/x/Imported.fac",
        vec![PresetFixture {
            label: "Imported".into(),
            factory: false,
            effects: [0.0; EFFECT_COUNT],
            eq: [0.0; BAND_COUNT],
            path: "/x/Imported.fac".into(),
        }],
    );

    // The Save/Import rescans rebuild the catalog from the full scanned list
    // (factory + user files in one vector); the rebuild must not relist the
    // user's presets under the FACTORY heading.
    binding.install_presets(vec![
        PresetFixture {
            label: "Factory".into(),
            factory: true,
            effects: [0.0; EFFECT_COUNT],
            eq: [0.0; BAND_COUNT],
            path: "/fac/Factory.fac".into(),
        },
        PresetFixture {
            label: "Imported".into(),
            factory: false,
            effects: [0.0; EFFECT_COUNT],
            eq: [0.0; BAND_COUNT],
            path: "/x/Imported.fac".into(),
        },
    ]);
    let rows = binding.preset_rows();
    let factory = rows.iter().position(|row| row.label == "Factory").unwrap();
    let imported = rows.iter().position(|row| row.label == "Imported").unwrap();
    assert!(rows[..factory].iter().any(|row| row.label == "FACTORY"));
    assert!(
        !rows[..factory].iter().any(|row| row.label == "CUSTOM"),
        "the factory group closes before the user preset"
    );
    assert!(
        rows[factory..imported]
            .iter()
            .any(|row| row.label == "CUSTOM"),
        "the user preset sits under the CUSTOM group after a rebuild"
    );
    assert_eq!(
        rows[imported].detail, "Custom",
        "the rebuilt user row keeps its Custom detail"
    );
}

#[test]
fn settings_actions_explain_themselves_without_touching_files() {
    let mut binding = UiBinding::default();
    binding.open_settings();
    binding.import_presets();
    assert_eq!(
        binding.toast(),
        Some("Preview only: preset import is not wired.")
    );
    binding.export_presets();
    assert_eq!(
        binding.toast(),
        Some("Preview only: preset export is not wired.")
    );
    binding.quit_requested();
    assert!(!binding.settings_open());
    assert_eq!(
        binding.toast(),
        Some("Preview only: the real app quits from here.")
    );
}

#[test]
fn accent_swatches_select_shipped_colours_and_custom_mode_is_separate() {
    let mut binding = UiBinding::default();
    assert_eq!(binding.accent_index(), 0, "Rose is selected by default");
    assert_eq!(binding.accent_label(), "Rose");
    binding.choose_accent(3);
    assert_eq!(binding.accent_label(), "Teal");
    assert_eq!(binding.accent_index(), 3);
    assert_eq!(binding.display_accent(), 0xff12a8a0);

    binding.choose_custom_accent();
    assert!(binding.custom_accent());
    assert_eq!(
        binding.accent_index(),
        3,
        "a custom mode with a shipped hex still names that swatch"
    );
    binding.set_accent(0xff0a0b0c);
    assert_eq!(binding.accent_index(), -1);
    assert_eq!(binding.accent_label(), "Custom");
}

#[test]
fn the_selected_swatch_index_is_readable_and_stale_picks_are_rejected() {
    let mut binding = UiBinding::default();
    assert_eq!(binding.selected_accent(), 0, "Rose is the default swatch");

    binding.choose_accent(3);
    assert_eq!(binding.selected_accent(), 3);
    assert!(
        !binding.custom_accent(),
        "a swatch pick turns custom mode off"
    );

    // The host restore replays the persisted index through choose_accent;
    // an index beyond the shipped table must not move the selection.
    binding.choose_accent(99);
    assert_eq!(binding.selected_accent(), 3);
    assert_eq!(binding.display_accent(), 0xff12a8a0);

    // Custom mode does not move the swatch index; the host restores it only
    // when the saved state is a default accent.
    binding.choose_custom_accent();
    assert_eq!(binding.selected_accent(), 3);
}

#[test]
fn choosing_a_factory_preset_applies_its_values_and_moves_the_baseline() {
    let mut binding = UiBinding::default();
    let factory = factory_fixtures();
    assert_eq!(factory.len(), FACTORY_PRESET_COUNT);

    // Row 1 is Default; each later row is the next public factory name.
    assert!(binding.choose_preset(3), "Music is selectable");
    let chosen = &factory[2];
    assert_eq!(binding.preset_name(), "Music");
    assert_eq!(binding.effects(), chosen.effects);
    assert_eq!(binding.eq_gains(), chosen.eq);
    assert!(
        !binding.edited(),
        "a chosen preset is the new clean baseline"
    );
    assert_eq!(
        binding.state().applied_effect(0),
        Some(chosen.effects[0]),
        "the baseline was captured"
    );

    binding.set_effect(0, 9.5); // the view's 1.0 step rounds to 10
    binding.set_eq_gain(4, 7.0);
    let edited_rack = binding.effects();
    assert_ne!(edited_rack[0], chosen.effects[0]);
    assert!(binding.edited());
    // The Equalizer panel's reset icon ("Reset equalizer" in the reference)
    // restores the bands only; the effect rack keeps its edit.
    binding.reset_eq();
    assert_eq!(
        binding.eq_gains(),
        chosen.eq,
        "Reset equalizer restores the preset's bands"
    );
    assert_eq!(
        binding.effects(),
        edited_rack,
        "the effect rack is not part of Reset equalizer"
    );
    assert!(
        binding.edited(),
        "the effect edit still marks the sound edited"
    );
    assert_eq!(binding.reset_effect(0), EditOutcome::Applied);
    assert_eq!(
        binding.effects(),
        chosen.effects,
        "resetting the effect restores the rack"
    );
    assert!(!binding.edited(), "and it is not called Flat");
}

#[test]
fn saved_presets_are_added_and_become_the_selected_baseline() {
    let mut binding = UiBinding::default();
    binding.set_effect(2, 7.5); // the view's 1.0 step rounds to 8
    binding.set_eq_gain(9, -4.0);
    binding.open_settings();
    binding.open_save();
    assert!(
        binding.settings_open(),
        "settings stays behind the save dialog"
    );
    assert_eq!(binding.save_suggestion(), "Default Custom");
    binding.set_save_name("Evening listen");
    assert!(binding.confirm_save());

    assert!(
        binding
            .existing_preset_names()
            .iter()
            .any(|name| name == "Evening listen"),
        "a successful save really adds the preset"
    );
    assert_eq!(binding.preset_name(), "Evening listen");
    assert_eq!(binding.effects()[2], 8.0);
    assert_eq!(binding.eq_gains()[9], -4.0);
    assert!(!binding.edited());

    // Duplicate rejection now covers the new preset too.
    binding.open_save();
    binding.set_save_name("evening LISTEN");
    assert_eq!(
        binding.save_error(),
        Some("A preset with this name already exists.")
    );
    assert!(!binding.confirm_save());
}

#[test]
fn power_off_blocks_the_preset_menu_and_flat_reset_visibly() {
    let mut binding = UiBinding::default();
    binding.toggle_power();
    binding.toggle_preset_menu();
    assert!(
        !binding.preset_menu_open(),
        "the preset menu cannot open while off"
    );
    binding.toggle_output_menu();
    assert!(binding.output_menu_open(), "the output menu still opens");

    let mut binding = UiBinding::default();
    binding.choose_preset(4);
    let baseline = binding.effects();
    let eq_baseline = binding.eq_gains();
    binding.set_effect(1, 8.0);
    binding.set_eq_gain(1, 6.0);
    binding.toggle_power();
    binding.reset_effects();
    binding.reset_eq();
    assert_eq!(
        binding.effects()[1],
        8.0,
        "effect reset is disabled while processing is off, so the edit stays"
    );
    assert_eq!(
        binding.eq_gains()[1],
        6.0,
        "the Equalizer reset icon is disabled while processing is off too"
    );
    binding.toggle_power();
    binding.reset_effects();
    binding.reset_eq();
    assert_eq!(binding.effects(), baseline);
    assert_eq!(binding.eq_gains(), eq_baseline);
}

#[test]
fn per_effect_and_per_band_resets_restore_only_that_control() {
    let mut binding = UiBinding::default();
    binding.choose_preset(5);
    let effects = binding.effects();
    let eq = binding.eq_gains();

    binding.set_effect(0, 10.0);
    binding.set_eq_gain(2, 11.0);
    assert_eq!(binding.reset_effect(0), EditOutcome::Applied);
    assert_eq!(binding.effects()[0], effects[0]);
    assert_eq!(binding.eq_gains()[2], 11.0, "the band edit is untouched");
    assert_eq!(binding.reset_eq_band(2), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[2], eq[2]);
    assert_eq!(binding.reset_effect(EFFECT_COUNT), EditOutcome::OutOfRange);
    assert_eq!(binding.reset_eq_band(BAND_COUNT), EditOutcome::OutOfRange);
}

#[test]
fn format_gain_matches_the_javascript_half_rounding_rule() {
    // JS Math.round(x) is floor(x + 0.5), so negative halves round towards +inf:
    // -1.25 -> -1.2 (not -1.3) and -0.25 -> -0.2 (not -0.3).
    assert_eq!(format_gain(-1.25), "-1.2");
    assert_eq!(format_gain(-0.25), "-0.2");
    assert_eq!(format_gain(0.25), "+0.3");
    assert_eq!(format_gain(1.25), "+1.3");
    assert_eq!(format_gain(-0.0), "0");
    assert_eq!(format_gain(0.0), "0");

    // More exact halves. Rust's f32::round would move -0.75/-2.25/-3.75 away
    // from zero; the reference moves them towards +infinity.
    assert_eq!(format_gain(-0.75), "-0.7");
    assert_eq!(format_gain(-2.25), "-2.2");
    assert_eq!(format_gain(-3.75), "-3.7");
    assert_eq!(format_gain(0.75), "+0.8");
    assert_eq!(format_gain(2.25), "+2.3");
    assert_eq!(format_gain(3.75), "+3.8");

    // Zero/sign handling, one-decimal precision and the no-suffix contract.
    assert_eq!(format_gain(0.04), "0");
    assert_eq!(format_gain(-0.04), "0");
    assert_eq!(format_gain(0.06), "+0.1");
    assert_eq!(format_gain(-0.06), "-0.1");
    assert_eq!(format_gain(1.2), "+1.2");
    assert_eq!(format_gain(-1.2), "-1.2");
    assert_eq!(format_gain(12.0), "+12");
    assert_eq!(format_gain(-12.0), "-12");
}

#[test]
fn format_gain_does_not_double_round_through_f32() {
    // 1.15f32 is 1.149999976158142. Multiplying in f32 rounds that to 11.5,
    // which would format as +1.2; the reference (and f64 arithmetic on the
    // same value) rounds 11.4999997... down to 1.1.
    assert_eq!(format_gain(1.15), "+1.1");
    assert_eq!(format_gain(-1.15), "-1.1");
}

#[test]
fn format_gain_never_mutates_preset_or_session_state() {
    let mut binding = UiBinding::default();
    let mut captured = [0.0f32; BAND_COUNT];
    captured[17] = -1.25;
    captured[4] = 1.15;
    assert!(binding.apply_captured_values(&[0.0; EFFECT_COUNT], &captured));
    let before = binding.eq_gains();
    assert_eq!(before[17], -1.25, "loaded EQ keeps its real engine value");
    assert_eq!(before[4], 1.15);

    binding.set_active_eq_band(Some(17));
    assert_eq!(binding.eq_readout(), "1 kHz \u{b7} -1.2 dB");
    binding.set_active_eq_band(Some(4));
    assert_eq!(binding.eq_readout(), "50 Hz \u{b7} +1.1 dB");
    binding.set_active_eq_band(None);
    assert_eq!(binding.eq_readout(), "");

    // Formatting is read-only: neither the live gains nor the applied
    // baseline moved.
    assert_eq!(binding.eq_gains(), before);
    assert_eq!(binding.state().applied_eq_gain(17), Some(-1.25));
    assert_eq!(binding.state().applied_eq_gain(4), Some(1.15));
}

#[test]
fn eq_readout_uses_the_31_frequency_band_not_the_compact_caption_list() {
    // frontend/src/data.ts:41-65 — 31 frequencies, full unit captions, and
    // formatGain's one-decimal precision with '+' only for positives.
    let mut binding = UiBinding::default();
    assert_eq!(
        binding.active_eq_band(),
        None,
        "no band is active at startup"
    );
    assert_eq!(binding.eq_readout(), "");

    binding.set_active_eq_band(Some(1));
    assert_eq!(binding.eq_readout(), "25 Hz \u{b7} 0 dB");
    binding.set_active_eq_band(Some(17));
    assert_eq!(binding.eq_readout(), "1 kHz \u{b7} 0 dB");
    binding.set_active_eq_band(Some(30));
    assert_eq!(binding.eq_readout(), "20 kHz \u{b7} 0 dB");

    // Loaded presets keep their real gain; only the one-decimal readout
    // rounds, exactly like formatGain.
    let mut music = UiBinding::default();
    let mut captured = [0.0f32; BAND_COUNT];
    captured[17] = 1.2;
    assert!(music.apply_captured_values(&[0.0; EFFECT_COUNT], &captured));
    assert_eq!(music.eq_gains()[17], 1.2);
    music.set_active_eq_band(Some(17));
    assert_eq!(music.eq_readout(), "1 kHz \u{b7} +1.2 dB");

    music.set_active_eq_band(None);
    assert_eq!(music.eq_readout(), "");
}

#[test]
fn custom_hex_applies_valid_input_and_keeps_the_accent_on_invalid_text() {
    let mut binding = UiBinding::default();
    assert!(binding.set_custom_hex("#3B82F6"));
    assert!(binding.custom_accent(), "a valid hex enables custom mode");
    assert_eq!(binding.display_accent(), 0xff3b_82f6);
    assert_eq!(binding.custom_hex(), "#3b82f6", "field text is canonical");

    // Invalid or unfinished text is refused without touching the colour.
    assert!(!binding.set_custom_hex("#12zz45"));
    assert!(!binding.set_custom_hex("12345"));
    assert!(!binding.set_custom_hex("#1234567"));
    assert_eq!(binding.display_accent(), 0xff3b_82f6);
    assert_eq!(binding.custom_hex(), "#3b82f6");

    assert!(binding.set_custom_hex("0a0b0c"), "the # prefix is optional");
    assert_eq!(binding.display_accent(), 0xff0a_0b0c);
}

/// Records every forwarded change, standing in for the real engine.
#[derive(Default)]
struct MockEngine {
    power: Vec<bool>,
    effects: Vec<(usize, f32)>,
    eq: Vec<(usize, f32)>,
    outputs: Vec<(String, String)>,
    preferences: Vec<(String, String)>,
    loaded: Vec<String>,
    reject_load: bool,
    reject_output: bool,
    pending_output: bool,
    routed: Vec<bool>,
    freqs: Vec<f32>,
}

impl saucefx_ui::binding::Engine for MockEngine {
    fn apply_power(&mut self, on: bool) {
        self.power.push(on);
    }
    fn apply_effect(&mut self, index: usize, value: f32) {
        self.effects.push((index, value));
    }
    fn apply_eq_band(&mut self, index: usize, hz: f32, gain: f32) {
        if let Some(center) = self.freqs.get_mut(index) {
            *center = hz;
        }
        self.eq.push((index, gain));
    }
    fn set_output_preference(&mut self, name: &str, port: &str) -> bool {
        self.preferences.push((name.to_string(), port.to_string()));
        !self.reject_output
    }
    fn apply_output(&mut self, name: &str, port: &str, routed: bool) -> bool {
        self.outputs.push((name.to_string(), port.to_string()));
        self.routed.push(routed);
        !self.reject_output
    }
    fn output_pending(&self) -> bool {
        self.pending_output
    }
    fn band_freqs(&self) -> &[f32] {
        &self.freqs
    }
    fn load_preset(&mut self, path: &str) -> Option<([f32; EFFECT_COUNT], [f32; BAND_COUNT])> {
        self.loaded.push(path.to_string());
        if self.reject_load {
            return None;
        }
        let mut effects = [0.0; EFFECT_COUNT];
        effects[0] = 7.5;
        let mut eq = [0.0; BAND_COUNT];
        eq[17] = -4.25;
        Some((effects, eq))
    }
}

#[test]
fn repeated_slider_positions_only_forward_changes_to_the_engine() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(engine.clone());

    for value in [0.0, 4.6, 5.0, 5.2, 10.0, 11.0, 10.0, 4.9] {
        assert_eq!(binding.set_effect(1, value), EditOutcome::Applied);
    }
    for gain in [0.0, -2.6, -3.0, -3.2, -12.0, -13.0, -12.0, -2.9] {
        assert_eq!(binding.set_eq_gain(17, gain), EditOutcome::Applied);
    }
    assert_eq!(engine.borrow().effects, [(1, 5.0), (1, 10.0), (1, 5.0)]);
    assert_eq!(engine.borrow().eq, [(17, -3.0), (17, -12.0), (17, -3.0)]);
}

#[test]
fn engine_sink_forwards_applied_changes_and_real_preset_paths() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);

    // Effects, EQ, power and output changes all reach the engine.
    assert_eq!(binding.set_effect(1, 4.5), EditOutcome::Applied);
    assert_eq!(binding.set_eq_gain(17, -3.0), EditOutcome::Applied);
    binding.toggle_power();
    binding.choose_output(2);
    // The forwarded value is the applied one: the view rounds to its 1.0 step.
    assert_eq!(engine.borrow().effects, vec![(1, 5.0)]);
    assert_eq!(engine.borrow().eq, vec![(17, -3.0)]);
    assert_eq!(engine.borrow().power, vec![false]);
    assert_eq!(
        engine.borrow().outputs,
        vec![("alsa_output.test-speakers".to_string(), "".to_string())]
    );

    // Power off blocks edits without forwarding anything.
    let before = engine.borrow().effects.len();
    assert_eq!(binding.set_effect(2, 1.0), EditOutcome::PoweredOff);
    assert_eq!(engine.borrow().effects.len(), before);

    // A catalog row with a real .fac path loads through the engine instead
    // of applying synthetic fixture values, and mirrors the live result.
    binding.toggle_power();
    let mut real = PresetFixture::flat("Factsoft 1", true);
    real.path = "/library/Factsoft 1.fac".to_string();
    binding.install_catalog(vec![real], Vec::new(), Vec::new(), 1);
    assert!(binding.choose_preset(1), "the real row loads");
    assert_eq!(
        engine.borrow().loaded,
        vec!["/library/Factsoft 1.fac".to_string()]
    );
    assert_eq!(binding.preset_name(), "Factsoft 1");
    assert_eq!(binding.effects()[0], 7.5, "engine values mirror the view");
    assert_eq!(
        binding.eq_gains()[17],
        -4.25,
        "the fractional engine gain is not snapped"
    );
    // Loading the preset forwards a whole 31-band batch in index order after
    // the earlier manual write, not just the band that changed. Check the
    // batch itself (band 17 in particular) instead of the last element.
    let forwarded = engine.borrow().eq.clone();
    assert_eq!(
        forwarded.len(),
        1 + BAND_COUNT,
        "one manual write plus the full preset batch"
    );
    assert_eq!(forwarded[0], (17, -3.0), "the manual write is preserved");
    let batch = &forwarded[1..];
    let expected: Vec<(usize, f32)> = (0..BAND_COUNT)
        .map(|band| (band, if band == 17 { -4.25 } else { 0.0 }))
        .collect();
    assert_eq!(
        batch,
        expected.as_slice(),
        "all 31 bands are forwarded in order"
    );
    assert_eq!(batch[17], (17, -4.25), "band 17 keeps the fractional gain");
    assert!(!binding.edited(), "the loaded preset is the new baseline");

    // Synthetic rows (no path) keep applying their fixture values.
    let synthetic = PresetFixture::flat("Music", true);
    binding.install_catalog(vec![synthetic], Vec::new(), Vec::new(), 1);
    assert!(binding.choose_preset(1));
    assert_eq!(
        binding.effects()[0],
        0.0,
        "fixture values, not engine reads"
    );
    assert_eq!(engine.borrow().loaded.len(), 1, "no second engine load");
}

#[test]
fn equalizer_reset_forwards_bands_only_and_the_rack_keeps_its_own_reset() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    assert_eq!(binding.set_effect(0, 9.0), EditOutcome::Applied);
    assert_eq!(binding.set_eq_gain(2, 7.0), EditOutcome::Applied);
    engine.borrow_mut().effects.clear();
    engine.borrow_mut().eq.clear();

    // The Equalizer panel's reset icon re-sends only the bands that left the
    // baseline, and never effect changes (reference App.tsx handleEqResetAll).
    binding.reset_eq();
    assert!(
        engine.borrow().effects.is_empty(),
        "Reset equalizer must not touch the effect rack"
    );
    let batch = engine.borrow().eq.clone();
    assert_eq!(
        batch.len(),
        1,
        "only the band that left the baseline is re-sent"
    );
    assert_eq!(
        batch[0],
        (2, 0.0),
        "the edited band returns to its baseline"
    );
    assert_eq!(binding.effects()[0], 9.0, "the rack keeps its edit");
    assert_eq!(binding.eq_gains()[2], 0.0);

    // The rack reset is its own path and never sends band values; it re-sends
    // only the effects that left the baseline.
    engine.borrow_mut().effects.clear();
    engine.borrow_mut().eq.clear();
    binding.reset_effects();
    assert!(
        engine.borrow().eq.is_empty(),
        "the rack reset must not send band changes"
    );
    assert_eq!(
        engine.borrow().effects.len(),
        1,
        "only the effect that left the baseline is re-sent"
    );
    assert_eq!(engine.borrow().effects[0], (0, 0.0));
    assert_eq!(binding.effects()[0], 0.0);
}

#[test]
fn preset_rescans_never_replace_live_output_devices() {
    let mut ui = UiBinding::new();
    let rows = vec![
        MenuRow::group("WITH SAUCEFX EFFECTS"),
        MenuRow::output("Automatic", "", "", "", true),
        MenuRow::output("Headset", "", "usb.live", "headphones", true),
    ];
    let mut preset = PresetFixture::flat("Library", true);
    preset.path = "/factory/library.fac".into();
    ui.install_catalog(vec![preset.clone()], vec![], rows.clone(), 1);
    assert!(ui.choose_output(2));
    let mut custom = PresetFixture::flat("Night", false);
    custom.path = "/user/night.fac".into();
    ui.install_presets(vec![preset.clone(), custom.clone()]);
    assert_eq!(ui.output_rows(), rows);
    assert_eq!(ui.output_name(), "Headset");
    ui.apply_saved_preset("Night", "/user/night.fac", vec![preset, custom]);
    assert_eq!(ui.output_rows(), rows);
    assert_eq!(ui.output_name(), "Headset");
}

#[test]
fn no_factory_presets_never_selects_the_save_action_or_custom_heading() {
    let mut ui = UiBinding::new();
    ui.install_catalog(vec![], vec![], vec![], 0);
    assert!(!ui.load_selected_preset());
    assert!(!ui.save_open());
    assert!(!ui.preset_name().starts_with("Save"));
    let custom = PresetFixture::flat("Only custom", false);
    ui.install_catalog(vec![custom], vec![], vec![], 0);
    assert!(ui.load_selected_preset());
    assert_eq!(ui.preset_name(), "Only custom");
}

#[test]
fn factory_relocation_ignores_matching_custom_filenames() {
    let mut ui = UiBinding::new();
    let mut custom = PresetFixture::flat("Unrelated", false);
    custom.path = "/user/Default.fac".into();
    ui.install_catalog(vec![custom], vec![], vec![], 0);
    assert_eq!(ui.find_preset_by_basename("Default.fac"), None);
}

#[test]
fn rejected_preset_keeps_current_sound_and_explains_the_failure() {
    let mut ui = UiBinding::new();
    let mut broken = PresetFixture::flat("Unreadable", false);
    broken.path = "/user/broken.fac".into();
    ui.install_catalog(
        vec![PresetFixture::flat("Test", true), broken],
        vec![],
        vec![],
        0,
    );
    ui.set_engine(Rc::new(RefCell::new(MockEngine {
        reject_load: true,
        ..Default::default()
    })));
    ui.set_effect(0, 2.0);
    let before = ui.state().clone();
    assert!(!ui.choose_preset(3));
    assert_eq!(ui.state(), &before);
    assert_eq!(ui.preset_name(), "Test");
    assert!(
        ui.toast_message()
            .is_some_and(|text| text.contains("Unreadable"))
    );
}

#[test]
fn save_suggestion_is_available_under_the_same_rules_as_save_validation() {
    let mut ui = UiBinding::new();
    ui.install_catalog(
        vec![
            PresetFixture::flat("Night", true),
            PresetFixture::flat("Night CUSTOM", false),
            PresetFixture::flat("night Custom 2 ", false),
        ],
        vec![],
        vec![],
        0,
    );
    ui.open_save();
    assert_eq!(ui.save_name(), "Night Custom 3");
    assert!(ui.save_valid());
}

#[test]
fn save_validation_handles_large_numbered_libraries_and_replaced_names() {
    let mut ui = UiBinding::new();
    let mut selected = PresetFixture::flat("Étage", true);
    selected.path = "/factory/etage.fac".into();
    let mut fixtures = vec![
        selected.clone(),
        PresetFixture::flat(" étage CUSTOM ", false),
    ];
    fixtures.extend((2..=2048).map(|n| PresetFixture::flat(&format!("Étage Custom {n}"), false)));
    ui.install_catalog(fixtures, vec![], vec![], 0);
    ui.open_save();
    assert_eq!(ui.save_name(), "Étage Custom 2049");
    assert!(ui.save_valid());
    ui.set_save_name("  ÉTAGE custom 2048 ");
    assert!(!ui.save_valid());

    ui.install_presets(vec![selected, PresetFixture::flat("New Room", false)]);
    assert_eq!(ui.save_name(), "Étage Custom");
    assert!(ui.save_valid());
    ui.set_save_name(" new room ");
    assert!(!ui.save_valid());
}

#[test]
fn rejected_output_keeps_the_last_selection_while_queued_output_explains_the_delay() {
    let mut ui = UiBinding::new();
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    ui.set_engine(engine.clone());
    assert!(ui.choose_output(2));
    engine.borrow_mut().reject_output = true;
    assert!(!ui.choose_output(3));
    assert_eq!(ui.output_name(), "Test speakers");
    assert_eq!(
        ui.state().output().preferred_name,
        "alsa_output.test-speakers"
    );
    assert!(ui.toast_message().is_some());
    ui.clear_toast();
    engine.borrow_mut().reject_output = false;
    engine.borrow_mut().pending_output = true;
    assert!(ui.choose_output(3));
    assert_eq!(ui.output_name(), "Test headphones");
    assert!(
        ui.toast_message()
            .is_some_and(|text| text.contains("retry"))
    );
}

#[test]
fn a_sink_named_direct_is_a_routed_device() {
    let mut ui = UiBinding::new();
    let mut outputs = ui.output_rows().to_vec();
    outputs.insert(2, MenuRow::output("Studio", "", "direct", "front", true));
    ui.refresh_outputs(outputs.clone(), None);
    assert!(ui.choose_output(2));
    assert!(ui.state().output().routed);
    assert_eq!(ui.state().output().preferred_name, "direct");
    ui.restore_output("direct", "front", false);
    ui.refresh_outputs(outputs, None);
    assert_eq!(ui.output_name(), "Direct playback");
    assert!(!ui.state().output().routed);
}

#[test]
fn remembered_port_on_now_portless_device_does_not_create_a_duplicate() {
    let mut ui = UiBinding::new();
    ui.restore_output("alsa_output.test-speakers", "jack", true);
    assert_eq!(ui.output_name(), "Test speakers");
    assert!(!ui.output_rows()[ui.selected_output()].disabled);
    assert_eq!(
        ui.output_rows()
            .iter()
            .filter(|row| row.output_name == "alsa_output.test-speakers")
            .count(),
        1
    );
    assert_eq!(ui.state().output().preferred_port, "jack");
}

#[test]
fn output_refresh_tracks_devices_without_reapplying_audio() {
    use saucefx_ui::binding::MenuRow;

    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    assert!(binding.choose_output(2));
    binding.set_effect(1, 4.0);
    binding.set_eq_gain(3, -2.0);
    binding.toggle_output_menu();
    let state = binding.state().clone();
    let preset = binding.preset_name().to_string();
    let presets = binding.preset_rows().to_vec();
    let calls = engine.borrow().outputs.clone();

    let mut outputs = binding.output_rows().to_vec();
    outputs.insert(
        2,
        MenuRow::output("USB DAC", "USB audio", "usb.dac", "", true),
    );
    assert!(binding.refresh_outputs(outputs.clone(), None));
    assert_eq!(binding.output_rows(), outputs);
    assert_eq!(
        binding.selected_output(),
        3,
        "selection follows device identity"
    );
    assert_eq!(binding.output_name(), "Test speakers");
    assert_eq!(binding.state(), &state);
    assert_eq!(binding.preset_name(), preset);
    assert_eq!(binding.preset_rows(), presets);
    assert!(binding.output_menu_open());
    assert_eq!(
        engine.borrow().outputs,
        calls,
        "refresh does not reroute audio"
    );
    assert!(
        !binding.refresh_outputs(outputs, None),
        "unchanged rows need no update"
    );

    let mut disconnected = binding.output_rows().to_vec();
    disconnected.retain(|row| row.output_name != "alsa_output.test-speakers");
    assert!(binding.refresh_outputs(disconnected, None));
    assert_eq!(binding.output_name(), "Test speakers");
    assert!(binding.output_rows()[binding.selected_output()].disabled);
    assert_eq!(
        binding.state(),
        &state,
        "unplugging preserves the preferred output"
    );

    let mut reconnected = binding.output_rows().to_vec();
    reconnected.retain(|row| row.output_name != "alsa_output.test-speakers");
    reconnected.insert(
        2,
        MenuRow::output(
            "Test speakers",
            "Built-in audio",
            "alsa_output.test-speakers",
            "",
            true,
        ),
    );
    assert!(binding.refresh_outputs(reconnected, None));
    assert_eq!(binding.output_name(), "Test speakers");
    assert!(!binding.output_rows()[binding.selected_output()].disabled);
    assert_eq!(binding.state(), &state);
    assert_eq!(engine.borrow().outputs, calls);
}

#[test]
fn saved_output_restores_the_exact_port() {
    use saucefx_ui::binding::MenuRow;

    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    let mut outputs = binding.output_rows().to_vec();
    outputs.insert(
        2,
        MenuRow::output(
            "Speakers",
            "Built-in audio",
            "alsa_output.shared",
            "analog-output-speaker",
            true,
        ),
    );
    outputs.insert(
        3,
        MenuRow::output(
            "Headphones",
            "Built-in audio",
            "alsa_output.shared",
            "analog-output-headphones",
            true,
        ),
    );
    binding.install_catalog(factory_fixtures(), Vec::new(), outputs.clone(), 1);

    binding.restore_output("alsa_output.shared", "analog-output-headphones", true);
    assert_eq!(binding.selected_output(), 3);
    assert_eq!(binding.output_name(), "Headphones");
    assert_eq!(
        binding.state().output().preferred_name,
        "alsa_output.shared"
    );
    assert_eq!(
        binding.state().output().preferred_port,
        "analog-output-headphones"
    );
    let expected = vec![(
        "alsa_output.shared".to_string(),
        "analog-output-headphones".to_string(),
    )];
    assert_eq!(engine.borrow().outputs, expected);

    outputs.swap(2, 3);
    assert!(binding.refresh_outputs(outputs, None));
    assert_eq!(binding.selected_output(), 2);
    assert_eq!(binding.output_name(), "Headphones");
    assert_eq!(engine.borrow().outputs, expected);
}

#[test]
fn disconnected_saved_output_preserves_its_device_and_port() {
    use saucefx_ui::binding::MenuRow;

    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    binding.restore_output("usb.saved", "headphones", true);
    let saved = binding.state().output().clone();
    assert!(saved.routed);
    assert_eq!(saved.preferred_name, "usb.saved");
    assert_eq!(saved.preferred_port, "headphones");
    let row = &binding.output_rows()[binding.selected_output()];
    assert!(row.disabled);
    assert_eq!(row.output_name, "usb.saved");
    assert_eq!(row.output_port, "headphones");
    assert_eq!(
        engine.borrow().outputs,
        vec![("usb.saved".to_string(), "headphones".to_string())]
    );

    let mut connected = binding.output_rows().to_vec();
    connected.retain(|row| row.output_name != "usb.saved");
    connected.insert(
        2,
        MenuRow::output(
            "USB headphones",
            "USB audio",
            "usb.saved",
            "headphones",
            true,
        ),
    );
    assert!(binding.refresh_outputs(connected, None));
    assert_eq!(binding.output_name(), "USB headphones");
    assert!(!binding.output_rows()[binding.selected_output()].disabled);
    assert_eq!(binding.state().output(), &saved);
    assert_eq!(engine.borrow().outputs.len(), 1);
}

#[test]
fn direct_playback_restore_keeps_the_saved_device_preference() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    binding.restore_output("usb.saved", "headphones", false);
    assert_eq!(binding.output_name(), "Direct playback");
    assert!(!binding.state().output().routed);
    assert_eq!(binding.state().output().preferred_name, "usb.saved");
    assert_eq!(binding.state().output().preferred_port, "headphones");
    assert_eq!(
        engine.borrow().preferences,
        vec![("usb.saved".to_string(), "headphones".to_string())]
    );
    assert_eq!(
        engine.borrow().outputs,
        vec![(String::new(), String::new())]
    );
    assert_eq!(engine.borrow().routed, vec![false]);
    let rows = binding.output_rows().to_vec();
    assert!(!binding.refresh_outputs(rows, None));
    assert_eq!(binding.output_name(), "Direct playback");
    assert_eq!(engine.borrow().outputs.len(), 1);
}

#[test]
fn captured_eq_gains_keep_fractional_decibels_before_becoming_baseline() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    // The original v0.2.4 frontend applied real engine values verbatim: a
    // fractional preset/session gain is never snapped to the 1 dB slider step.
    let gains = [
        -12.0, -11.6, -11.5, -11.4, -10.2, -9.9, -8.7, -7.5, -6.4, -5.5, -4.49, -3.51, -2.5, -1.2,
        -0.6, -0.5, -0.49, 0.0, 0.49, 0.5, 0.6, 1.2, 1.5, 2.5, 3.49, 4.51, 5.5, 7.2, 8.8, 11.6,
        12.0,
    ];
    let effects = [0.25, 1.2, 2.5, 3.75, 10.0];
    assert!(binding.apply_captured_values(&effects, &gains));
    assert_eq!(binding.eq_gains(), gains, "preset/session gains are exact");
    assert_eq!(binding.effects(), effects, "effects are exact too");
    assert!(!binding.edited());
    assert_eq!(
        engine.borrow().eq,
        gains.into_iter().enumerate().collect::<Vec<_>>()
    );

    // The applied baseline is the fractional values, so a manual edit and a
    // per-band reset round-trip to the exact original gain.
    for (band, gain) in gains.into_iter().enumerate() {
        assert_eq!(binding.state().applied_eq_gain(band), Some(gain));
        assert_eq!(
            binding.set_eq_gain(band, if gain > 0.0 { -12.0 } else { 12.0 }),
            EditOutcome::Applied
        );
        assert_eq!(binding.reset_eq_band(band), EditOutcome::Applied);
        assert_eq!(binding.eq_gains()[band], gain, "band {band}");
        assert!(!binding.edited(), "reset restores the exact baseline");
    }

    // Reset equalizer restores the same fractional values.
    binding.set_eq_gain(0, 9.0);
    binding.set_eq_gain(30, -9.0);
    assert!(binding.edited());
    binding.reset_eq();
    assert_eq!(binding.eq_gains(), gains);
    assert!(!binding.edited());

    // Manual slider edits still quantise to whole decibels, and forwarding
    // carries the applied value.
    assert_eq!(binding.set_eq_gain(1, 2.4), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[1], 2.0);
    assert!(binding.edited());
    assert_eq!(engine.borrow().eq.last().copied(), Some((1, 2.0)));
}

#[test]
fn choosing_a_preset_with_fractional_gains_does_not_snap_them() {
    // The CI red case: selecting Music applied [0, 0.6, 1.2, 1.8, 2] as
    // [0, 1, 1, 2, 2]. The view keeps the engine's real values.
    let mut binding = UiBinding::default();
    let mut music = PresetFixture::flat("Music", true);
    music.eq[0] = 0.0;
    music.eq[1] = 0.6;
    music.eq[2] = 1.2;
    music.eq[3] = 1.8;
    music.eq[4] = 2.0;
    music.effects[0] = 4.5;
    binding.install_catalog(
        vec![PresetFixture::flat("Default", true), music],
        Vec::new(),
        Vec::new(),
        1,
    );
    assert!(binding.choose_preset(2));
    let expected: [f32; BAND_COUNT] = std::array::from_fn(|band| match band {
        1 => 0.6,
        2 => 1.2,
        3 => 1.8,
        4 => 2.0,
        _ => 0.0,
    });
    assert_eq!(binding.eq_gains(), expected, "Music keeps its real values");
    assert_eq!(
        binding.state().applied_eq_gain(2),
        Some(1.2),
        "the baseline captures the fractional gain"
    );
    assert_eq!(binding.effects()[0], 4.5);
    assert!(!binding.edited());

    binding.set_active_eq_band(Some(2));
    assert_eq!(binding.eq_readout(), "31.5 Hz \u{b7} +1.2 dB");
    binding.set_active_eq_band(None);

    // A right-click reset returns the exact preset gain, not its rounding.
    binding.set_eq_gain(2, -7.0);
    assert!(binding.edited());
    assert_eq!(binding.reset_eq_band(2), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[2], 1.2);
    assert!(!binding.edited());

    // Reset equalizer keeps the fractional preset as the baseline.
    binding.set_eq_gain(3, 5.0);
    binding.reset_eq();
    assert_eq!(binding.eq_gains(), expected);
    assert!(!binding.edited());
}

#[test]
fn session_capture_rejects_invalid_gains_and_keeps_fractional_ones() {
    let mut binding = UiBinding::default();
    let mut captured = [0.0f32; BAND_COUNT];
    captured[3] = 0.75;

    // A NaN or out-of-range band rejects the whole capture and never becomes
    // the applied baseline.
    captured[9] = f32::NAN;
    assert!(!binding.apply_captured_values(&[0.0; EFFECT_COUNT], &captured));
    captured[9] = 12.5;
    assert!(!binding.apply_captured_values(&[0.0; EFFECT_COUNT], &captured));
    assert_eq!(binding.state().applied_eq_gain(3), Some(0.0));
    assert_eq!(binding.state().applied_eq_gain(9), Some(0.0));
    assert_eq!(binding.eq_gains(), [0.0; BAND_COUNT]);
    assert!(!binding.edited());

    // A finite in-range fractional session is accepted verbatim.
    captured[9] = 0.75;
    assert!(binding.apply_captured_values(&[0.0; EFFECT_COUNT], &captured));
    assert_eq!(binding.eq_gains()[3], 0.75);
    assert_eq!(binding.eq_gains()[9], 0.75);
    assert!(!binding.edited());
}

#[test]
fn session_restore_replays_values_without_moving_the_reset_baseline() {
    let mut binding = UiBinding::default();
    // The host restore_session picks the saved preset first, so the reset
    // baseline is the preset's values; the session replay then lands on top.
    assert!(binding.choose_preset(3), "Music is selectable");
    let factory = factory_fixtures();
    let chosen = &factory[2];
    assert_eq!(binding.preset_name(), "Music");
    let baseline_eq = binding.eq_gains();
    let baseline_effects = binding.effects();
    assert!(!binding.edited(), "the chosen preset is the clean baseline");

    // A saved session stores the real engine values of the unsaved tweaks,
    // fractional gains included: restore never snaps to the 1 dB step.
    let mut session_eq = [0.0f32; BAND_COUNT];
    session_eq[4] = 6.5;
    session_eq[17] = -3.25;
    let mut session_effects = [0.0f32; EFFECT_COUNT];
    session_effects[0] = 8.0;
    session_effects[2] = 2.5;
    assert_ne!(session_eq[4], baseline_eq[4], "the session edits band 4");
    assert_ne!(session_eq[17], baseline_eq[17], "the session edits band 17");
    assert_ne!(
        session_effects[0], baseline_effects[0],
        "the session edits the rack"
    );

    // The replay applies the session values verbatim...
    assert!(binding.restore_live_values(&session_effects, &session_eq));
    assert_eq!(binding.eq_gains()[4], 6.5, "the session gain is applied");
    assert_eq!(
        binding.eq_gains()[17],
        -3.25,
        "fractional session gains are exact"
    );
    assert_eq!(binding.effects()[0], 8.0);
    assert_eq!(binding.effects()[2], 2.5);
    assert!(
        binding.edited(),
        "the replayed tweaks differ from the baseline"
    );

    // ...but mark_applied is NOT called: the baseline still holds the preset.
    assert_eq!(binding.state().applied_eq_gain(4), Some(chosen.eq[4]));
    assert_eq!(binding.state().applied_eq_gain(17), Some(chosen.eq[17]));
    assert_eq!(binding.state().applied_effect(0), Some(chosen.effects[0]));

    // Right-click/band Reset therefore restores the PRESET value, not the
    // restored session value.
    assert_eq!(binding.reset_eq_band(4), EditOutcome::Applied);
    assert_eq!(
        binding.eq_gains()[4],
        chosen.eq[4],
        "band Reset restores the preset"
    );
    assert_eq!(binding.reset_eq_band(17), EditOutcome::Applied);
    assert_eq!(binding.eq_gains()[17], chosen.eq[17]);
    assert_eq!(binding.reset_effect(0), EditOutcome::Applied);
    assert_eq!(
        binding.effects()[0],
        chosen.effects[0],
        "the rack reset restores the preset"
    );

    // The Equalizer panel's reset icon and the rack reset likewise return
    // everything to the preset baseline.
    binding.reset_eq();
    assert_eq!(
        binding.eq_gains(),
        baseline_eq,
        "Reset equalizer restores the preset's bands"
    );
    binding.reset_effects();
    assert_eq!(
        binding.effects(),
        baseline_effects,
        "the rack reset restores the preset"
    );
    assert!(
        !binding.edited(),
        "the binding is clean against the preset baseline"
    );
}

#[test]
fn apply_captured_values_moves_the_baseline_unlike_session_restore() {
    let mut binding = UiBinding::default();
    assert!(binding.choose_preset(3), "Music is selectable");
    let factory = factory_fixtures();
    let chosen = &factory[2];

    // The sibling path used for preset selection DOES mark the values as
    // applied: the captured values become the new reset baseline.
    let mut captured_eq = [0.0f32; BAND_COUNT];
    captured_eq[4] = 6.5;
    captured_eq[17] = -3.25;
    let mut captured_effects = [0.0f32; EFFECT_COUNT];
    captured_effects[0] = 8.0;
    assert!(binding.apply_captured_values(&captured_effects, &captured_eq));
    assert_eq!(binding.state().applied_eq_gain(4), Some(6.5));
    assert_eq!(binding.state().applied_eq_gain(17), Some(-3.25));
    assert_eq!(binding.state().applied_effect(0), Some(8.0));
    assert!(
        !binding.edited(),
        "the captured values are the new clean baseline"
    );

    // So a band reset now restores the captured value, not the preset's.
    assert_eq!(binding.reset_eq_band(4), EditOutcome::Applied);
    assert_eq!(
        binding.eq_gains()[4],
        6.5,
        "the captured value is the baseline"
    );
    assert_ne!(
        binding.eq_gains()[4],
        chosen.eq[4],
        "the preset baseline moved"
    );
    binding.set_eq_gain(17, 9.0);
    assert_eq!(binding.reset_eq_band(17), EditOutcome::Applied);
    assert_eq!(
        binding.eq_gains()[17],
        -3.25,
        "the fractional capture is restored exactly"
    );
    assert_eq!(binding.reset_effect(0), EditOutcome::Applied);
    assert_eq!(binding.effects()[0], 8.0);
}

#[test]
fn install_catalog_resets_selection_and_reports_paths() {
    let mut binding = UiBinding::default();
    let mut real = PresetFixture::flat("Library 1", true);
    real.path = "/library/1.fac".to_string();
    binding.install_catalog(vec![real], Vec::new(), Vec::new(), 1);
    assert_eq!(binding.preset_name(), "Library 1");
    assert_eq!(binding.selected_preset_path(), "/library/1.fac");
    assert_eq!(binding.selected_output(), 1);
    assert!(binding.find_preset_by_path("/library/1.fac").is_some());
    assert!(binding.find_preset_by_path("").is_none());
    assert_eq!(binding.find_preset_by_basename("1.FAC"), Some(1));
    assert!(binding.find_preset_by_basename("missing.fac").is_none());
}

#[test]
fn first_launch_loads_the_selected_preset_into_the_engine() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    let mut default = PresetFixture::flat("Default", true);
    default.path = "/library/Factsoft/Default.fac".to_string();
    binding.install_catalog(vec![default], Vec::new(), Vec::new(), 1);

    // Selecting the row alone does not load it (install_catalog semantics).
    assert!(engine.borrow().loaded.is_empty());

    // The host's first-launch fallback loads the selected preset and mirrors
    // the live engine values, exactly like a user selection — the reference
    // applies Default for new users instead of running preset-less.
    assert!(binding.load_selected_preset());
    assert_eq!(
        engine.borrow().loaded,
        vec!["/library/Factsoft/Default.fac".to_string()]
    );
    assert_eq!(binding.effects()[0], 7.5, "engine values mirror the view");
    assert_eq!(binding.eq_gains()[17], -4.25);
    assert!(!binding.edited(), "the loaded preset is the new baseline");

    // Power off blocks the fallback without forwarding anything.
    binding.toggle_power();
    assert!(!binding.load_selected_preset());
    assert_eq!(engine.borrow().loaded.len(), 1, "no second engine load");
}

#[test]
fn toast_disappears_after_the_reference_2800ms_window() {
    // App.tsx clears a toast 2800 ms after it appears. The native UI used to
    // keep it forever, so an old "Saved preset" pill sat on screen until the
    // next action replaced it.
    let mut binding = UiBinding::default();
    binding.show_toast_at("Saved preset \"Evening listen\".", 1_000);
    assert_eq!(
        binding.toast(),
        Some("Saved preset \"Evening listen\"."),
        "the toast shows immediately"
    );

    // Still up just before the window ends.
    assert!(
        !binding.expire_toast(1_000 + TOAST_DURATION_MS - 1),
        "the toast is still showing before 2800 ms"
    );
    assert!(binding.toast().is_some());

    // Gone exactly at the boundary, and the second check is a no-op.
    assert!(
        binding.expire_toast(1_000 + TOAST_DURATION_MS),
        "the toast expires at 2800 ms"
    );
    assert_eq!(binding.toast(), None);
    assert!(
        !binding.expire_toast(1_000 + TOAST_DURATION_MS + 5_000),
        "an expired toast reports nothing to redraw"
    );
}

#[test]
fn a_newer_toast_restarts_the_window_instead_of_inheriting_the_old_deadline() {
    let mut binding = UiBinding::default();
    binding.show_toast_at("Could not update the login item.", 1_000);
    // A later action posts a new message 2 s in.
    binding.show_toast_at("Imported 2 presets", 3_000);
    assert!(
        !binding.expire_toast(1_000 + TOAST_DURATION_MS),
        "the new toast outlives the old deadline"
    );
    assert_eq!(binding.toast(), Some("Imported 2 presets"));
    assert!(binding.expire_toast(3_000 + TOAST_DURATION_MS));
    assert_eq!(binding.toast(), None);
}

#[test]
fn every_preview_toast_gets_a_deadline() {
    // The placeholder actions used to assign the field directly, which would
    // leave a toast with no timestamp and never expire it.
    let cases: [fn(&mut UiBinding); 3] = [
        UiBinding::import_presets,
        UiBinding::export_presets,
        UiBinding::quit_requested,
    ];
    for action in cases {
        let mut binding = UiBinding::default();
        action(&mut binding);
        let message = binding.toast().map(str::to_owned).expect("a toast");
        assert!(
            binding.expire_toast(u64::MAX),
            "the toast from {message:?} must be expirable"
        );
        assert_eq!(binding.toast(), None);
    }
}

#[test]
fn clearing_a_toast_leaves_no_stale_deadline() {
    let mut binding = UiBinding::default();
    binding.show_toast_at("Could not save preset \"X\".", 500);
    binding.clear_toast();
    assert!(!binding.expire_toast(u64::MAX), "nothing left to expire");
    assert_eq!(binding.toast(), None);

    // A toast posted after a clear starts a fresh window.
    binding.show_toast_at("Saved preset \"Y\".", 10_000);
    assert!(!binding.expire_toast(10_000 + TOAST_DURATION_MS - 1));
    assert_eq!(binding.toast(), Some("Saved preset \"Y\"."));
}

#[test]
fn audio_connected_false_shows_reconnecting_detail() {
    let mut binding = UiBinding::default();
    assert!(binding.audio_connected());
    assert_eq!(
        binding.output_detail(),
        "No audio device connected",
        "the caption shows the selected row's own detail like the reference"
    );

    binding.set_audio_connected(false);
    assert!(!binding.audio_connected());
    assert_eq!(
        binding.output_detail(),
        "Reconnecting to audio…",
        "an audio-server restart is a visible state, not a silent gap"
    );

    binding.set_audio_connected(true);
    assert_eq!(binding.output_detail(), "No audio device connected");

    assert!(binding.choose_output(5));
    assert_eq!(binding.output_name(), "Direct playback");
    assert_eq!(
        binding.output_detail(),
        "Use system output without SauceFX",
        "direct playback uses the reference copy, not a hardcoded hint"
    );
    binding.set_audio_connected(false);
    assert_eq!(
        binding.output_detail(),
        "Reconnecting to audio…",
        "the reconnect note outranks the direct-playback detail"
    );
}

#[test]
fn refresh_with_no_outputs_keeps_preferred_choice() {
    // While the audio server is away the host reports no available outputs.
    // The user's chosen device must survive as a disabled row instead of
    // collapsing the menu back to a placeholder.
    let mut binding = UiBinding::default();
    binding.restore_output("bluez_output.x", "headset-port", true);
    assert!(binding.refresh_outputs(Vec::new(), None));

    let selected = binding.selected_output();
    let row = &binding.output_rows()[selected];
    assert_eq!(binding.output_name(), "Saved Bluetooth device");
    assert_eq!(row.output_name, "bluez_output.x");
    assert_eq!(row.output_port, "headset-port");
    assert!(row.disabled, "the unreachable device is shown disabled");
    assert_eq!(
        row.detail,
        "Not connected · no other audio device available"
    );
    assert_eq!(
        binding.state().output().preferred_name,
        "bluez_output.x",
        "the preference itself is untouched"
    );
}

#[test]
fn settings_import_while_bypassed_loads_the_new_baseline_and_leaves_power_off() {
    let mut ui = UiBinding::new();
    let mut custom = PresetFixture::flat("Downloaded", false);
    custom.eq[10] = 2.25;
    ui.install_catalog(vec![custom], vec![], vec![], 0);
    ui.toggle_power();
    assert!(ui.load_imported_preset(2));
    assert!(!ui.power());
    assert_eq!(ui.state().applied_eq_gain(10), Some(2.25));
    assert!(!ui.load_imported_preset(3));
    assert!(!ui.save_open());
}

#[test]
fn custom_band_centres_reach_the_live_readout_and_the_reset_baseline() {
    let mut ui = UiBinding::new();
    let mut freqs = saucefx_core::state::EQ_FREQUENCIES.to_vec();
    freqs[7] = 108.0;
    let engine = Rc::new(RefCell::new(MockEngine {
        freqs,
        ..Default::default()
    }));
    let mut preset = PresetFixture::flat("Studio", false);
    preset.path = "/custom/Studio.fac".into();
    ui.install_catalog(vec![preset], vec![], vec![], 0);
    ui.set_engine(engine);
    assert!(ui.choose_preset(2));
    ui.set_active_eq_band(Some(7));
    assert_eq!(ui.eq_readout(), "108 Hz · 0 dB");
    assert_eq!(ui.state().applied_eq_frequency(7), Some(108.0));
    assert!(!ui.edited());
}

#[test]
fn silent_frames_decay_without_extending_activity_and_bypass_ignores_samples() {
    let mut binding = UiBinding::default();
    binding.push_spectrum(&[0.4; SPECTRUM_BANDS], 1000);
    for at in (1100..=2200).step_by(100) {
        binding.push_spectrum(&[0.0; SPECTRUM_BANDS], at);
    }
    assert_eq!(binding.spectrum_bars(), [0.0; SPECTRUM_SLOTS]);
    assert_eq!(binding.spectrum_alpha(2200), 0.78);
    binding.toggle_power();
    binding.push_spectrum(&[1.0; SPECTRUM_BANDS], 2300);
    binding.toggle_power();
    assert_eq!(binding.spectrum_bars(), [0.0; SPECTRUM_SLOTS]);
    assert_eq!(binding.spectrum_alpha(2300), 0.78);
}

#[test]
fn invalid_magnitudes_never_reach_the_drawn_bars() {
    let mut binding = UiBinding::default();
    let mut values = [0.0; SPECTRUM_BANDS];
    values[..4].copy_from_slice(&[f32::NAN, f32::INFINITY, -0.4, 0.75]);
    binding.push_spectrum(&values, 100);
    let bars = binding.spectrum_bars();
    assert!(bars.iter().all(|v| v.is_finite() && *v >= 0.0));
    assert_eq!(bars[35], 0.75);
}

#[test]
fn valid_fac_centres_can_extend_beyond_the_default_iso_bands() {
    let mut freqs = saucefx_core::state::EQ_FREQUENCIES.to_vec();
    freqs[0] = 10.0;
    freqs[BAND_COUNT - 1] = 21000.0;
    let mut ui = UiBinding::default();
    let mut preset = PresetFixture::flat("Extended", false);
    preset.path = "/custom/Extended.fac".into();
    ui.install_catalog(vec![preset], vec![], vec![], 0);
    ui.set_engine(Rc::new(RefCell::new(MockEngine {
        freqs,
        ..Default::default()
    })));
    assert!(ui.load_selected_preset());
    assert_eq!(ui.state().applied_eq_frequency(0), Some(10.0));
    assert_eq!(
        ui.state().applied_eq_frequency(BAND_COUNT - 1),
        Some(21000.0)
    );
    assert!(!ui.edited());
}

#[test]
fn infinite_eq_edits_leave_the_previous_gain_alone() {
    let mut ui = UiBinding::default();
    assert_eq!(ui.set_eq_gain(5, 4.0), EditOutcome::Applied);
    for gain in [f32::INFINITY, f32::NEG_INFINITY] {
        assert_eq!(ui.set_eq_gain(5, gain), EditOutcome::NotFinite);
        assert_eq!(ui.eq_gains()[5], 4.0);
    }
}

#[test]
fn identical_custom_frequency_layout_restores_each_physical_band_by_index() {
    use saucefx_core::session::{PresetSession, SESSION_MAX_BANDS};
    let mut freqs = saucefx_core::state::EQ_FREQUENCIES;
    freqs.swap(5, 6);
    freqs[18] = freqs[17];
    let mut preset = PresetFixture::flat("Studio", false);
    preset.path = "/custom/Studio.fac".into();
    let mut session = PresetSession {
        preset_path: preset.path.clone(),
        factory_preset: None,
        power: false,
        effects: [0.0; EFFECT_COUNT],
        eq_bands: BAND_COUNT,
        eq_freqs: [0.0; SESSION_MAX_BANDS],
        eq_gains: [0.0; SESSION_MAX_BANDS],
    };
    session.eq_freqs[..BAND_COUNT].copy_from_slice(&freqs);
    session.eq_gains[5] = 2.0;
    session.eq_gains[17] = -3.0;
    session.eq_gains[18] = 1.5;
    let mut ui = UiBinding::new();
    ui.install_catalog(vec![preset], vec![], vec![], 0);
    ui.set_engine(Rc::new(RefCell::new(MockEngine {
        freqs: freqs.to_vec(),
        ..Default::default()
    })));
    assert!(ui.restore_session(&session));
    assert!(!ui.power());
    assert_eq!(ui.eq_gains(), session.eq_gains[..BAND_COUNT]);
}

#[test]
fn a_missing_custom_preset_keeps_its_complete_eq_layout_in_the_engine_and_ui() {
    use saucefx_core::session::{PresetSession, SESSION_MAX_BANDS, encode_session, parse_session};
    use saucefx_core::state::EQ_FREQUENCIES;

    let mut saved = PresetSession {
        preset_path: "/custom/Moved.fac".into(),
        factory_preset: None,
        power: true,
        effects: [0.0; EFFECT_COUNT],
        eq_bands: BAND_COUNT,
        eq_freqs: [0.0; SESSION_MAX_BANDS],
        eq_gains: [0.0; SESSION_MAX_BANDS],
    };
    saved.eq_freqs[..BAND_COUNT].copy_from_slice(&EQ_FREQUENCIES);
    saved.eq_freqs[0] = 10.012345;
    saved.eq_freqs[7] = 117.375;
    saved.eq_freqs[18] = saved.eq_freqs[17];
    saved.eq_gains[0] = 2.375;
    saved.eq_gains[7] = -5.125;
    saved.eq_gains[17] = -2.0;
    saved.eq_gains[18] = 3.0;
    let session = parse_session(&encode_session(&saved).unwrap()).unwrap();
    assert_eq!(session, saved);

    let engine = Rc::new(RefCell::new(MockEngine {
        freqs: EQ_FREQUENCIES.to_vec(),
        ..Default::default()
    }));
    let mut ui = UiBinding::new();
    ui.set_engine(engine.clone());
    assert!(ui.restore_session(&session));
    assert_eq!(ui.state().eq_frequencies(), saved.eq_freqs[..BAND_COUNT]);
    assert_eq!(ui.eq_gains(), saved.eq_gains[..BAND_COUNT]);
    assert!(!ui.edited());
    ui.set_eq_gain(7, 4.0);
    ui.reset_eq_band(7);
    assert_eq!(ui.eq_gains()[7], -5.125);
    assert_eq!(engine.borrow().freqs, saved.eq_freqs[..BAND_COUNT]);
    assert_eq!(engine.borrow().eq.last(), Some(&(7, -5.125)));
}

#[test]
fn output_display_rewrites_raw_sink_strings_like_the_reference() {
    use saucefx_ui::binding::{automatic_detail, device_display, output_display};
    // Suffix scrub + built-in mapping (Selectors.tsx:92-110).
    assert_eq!(
        device_display("Headphones — Built-in Audio Analog Stereo"),
        (
            "Headphones".to_string(),
            "Built-in headphone jack".to_string()
        )
    );
    assert_eq!(
        device_display("Built-in Audio Analog Stereo"),
        ("Speakers".to_string(), "Built-in audio".to_string())
    );
    // Space variant: "Built in Audio" also matches (React regex ^built[- ]in audio$).
    assert_eq!(
        device_display("Built in Audio Analog Stereo"),
        ("Speakers".to_string(), "Built-in audio".to_string())
    );
    // Raw sink names become friendly device labels.
    assert_eq!(
        device_display("alsa_output.usb-DAC.analog-stereo"),
        ("USB audio device".to_string(), "Audio output".to_string())
    );
    assert_eq!(
        device_display("bluez_output.AA_BB_CC.1"),
        (
            "Bluetooth audio device".to_string(),
            "Audio output".to_string()
        )
    );
    assert_eq!(
        device_display("alsa_output.pci-0000.analog-stereo"),
        ("Audio device".to_string(), "Audio output".to_string())
    );
    // Connection inference overrides the detail; raw labels become
    // saved-device names (Selectors.tsx:129-137).
    assert_eq!(
        output_display(
            "Analog Output — USB DAC Analog Stereo",
            "alsa_output.usb-DAC.analog-stereo",
            true
        ),
        ("USB DAC".to_string(), "USB audio".to_string())
    );
    assert_eq!(
        output_display(
            "alsa_output.usb-DAC.analog-stereo",
            "alsa_output.usb-DAC.analog-stereo",
            true
        ),
        ("Saved USB device".to_string(), "USB audio".to_string())
    );
    assert_eq!(
        output_display("bluez_output.AA_BB_CC.1", "bluez_output.AA_BB_CC.1", true),
        (
            "Saved Bluetooth device".to_string(),
            "Bluetooth audio".to_string()
        )
    );
    // Unavailable rows get the not-connected detail.
    assert_eq!(
        output_display(
            "Headphones — Built-in Audio Analog Stereo",
            "alsa_output.pci.analog-stereo",
            false
        ),
        (
            "Headphones".to_string(),
            "Plug in wired headphones to use".to_string()
        )
    );
    assert_eq!(
        output_display(
            "HDMI — Display Audio Digital Stereo",
            "alsa_output.pci.hdmi-stereo",
            false
        ),
        ("HDMI".to_string(), "Connect this device to use".to_string())
    );
    // Automatic caption: active vs waiting (Selectors.tsx:115-121).
    assert_eq!(
        automatic_detail(Some("Headphones — Built-in Audio Analog Stereo")),
        "Using Headphones · switches automatically"
    );
    assert_eq!(automatic_detail(None), "No audio device connected");
    assert_eq!(
        automatic_detail(Some("Waiting for an audio device")),
        "No audio device connected"
    );
}

#[test]
fn output_profiles_preserve_unicode_names() {
    use saucefx_ui::binding::device_display;
    assert_eq!(device_display("K Analog Stereo").0, "K");
    assert_eq!(device_display("İ DİGİTAL Analog Mono").0, "İ DİGİTAL");
    assert_eq!(device_display("K DIGITAL STEREO (IEC958)").0, "K");
    assert_eq!(device_display("K Digital Surround 5.1").0, "K");
}

#[test]
fn disconnected_details_follow_the_active_port_not_automatic() {
    let mut binding = UiBinding::default();
    binding.restore_output("missing", "line", true);
    for present in [false, true] {
        let mut rows = vec![
            MenuRow::output("Automatic", "", "", "", true),
            MenuRow::output("Speakers", "", "card", "front", true),
            MenuRow::output("Headphones", "", "card", "jack", true),
        ];
        if present {
            rows.push(MenuRow::output("Saved", "", "missing", "line", false));
        }
        for (name, port, expected) in [
            ("card", "jack", "Not connected · using Headphones"),
            ("card", "", "Not connected · using Speakers"),
            ("", "", "Not connected · no other audio device available"),
            (
                "card",
                "other",
                "Not connected · no other audio device available",
            ),
        ] {
            let active = (name.to_string(), port.to_string());
            binding.refresh_outputs(rows.clone(), Some(&active));
            let saved = &binding.output_rows()[binding.selected_output()];
            assert!(saved.disabled);
            assert_eq!(saved.output_name, "missing");
            assert_eq!(
                saved.detail, expected,
                "present={present} active={active:?}"
            );
        }
    }
}

#[test]
fn disconnected_saved_device_names_the_fallback_in_use() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    // Choose a USB device, then refresh without it: the inserted row is
    // a disabled saved-device row naming the active fallback (Test headphones).
    let mut rows = binding.output_rows().to_vec();
    rows.insert(
        2,
        MenuRow::output(
            "alsa_output.usb-DAC.analog-stereo",
            "USB audio",
            "alsa_output.usb-DAC.analog-stereo",
            "analog-stereo",
            true,
        ),
    );
    assert!(binding.refresh_outputs(rows, None));
    assert!(binding.choose_output(2));
    let mut gone = binding.output_rows().to_vec();
    gone.retain(|row| row.output_name != "alsa_output.usb-DAC.analog-stereo");
    // Pass Test headphones as the active device
    let active = Some(("alsa_output.test-headphones".to_string(), "".to_string()));
    assert!(binding.refresh_outputs(gone, active.as_ref()));
    let selected = &binding.output_rows()[binding.selected_output()];
    assert_eq!(selected.label, "Saved USB device");
    assert_eq!(selected.detail, "Not connected · using Test headphones");
    assert!(selected.disabled);
    assert_eq!(binding.output_name(), "Saved USB device");
}

#[test]
fn disconnected_saved_device_without_fallback_reports_no_other_device() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    let mut rows = binding.output_rows().to_vec();
    rows.insert(
        2,
        MenuRow::output(
            "alsa_output.usb-DAC.analog-stereo",
            "USB audio",
            "alsa_output.usb-DAC.analog-stereo",
            "analog-stereo",
            true,
        ),
    );
    assert!(binding.refresh_outputs(rows, None));
    assert!(binding.choose_output(2));
    // Only Automatic + direct playback remain: no fallback device.
    let only = vec![
        MenuRow::group("WITH SAUCEFX EFFECTS"),
        MenuRow::output("Automatic", "No audio device connected", "", "", true),
        MenuRow::group("WITHOUT EFFECTS"),
        MenuRow::direct(),
    ];
    assert!(binding.refresh_outputs(only, None));
    let selected = &binding.output_rows()[binding.selected_output()];
    assert_eq!(
        selected.detail,
        "Not connected · no other audio device available"
    );
}

#[test]
fn unavailable_preferred_row_is_disabled_and_refuses_selection() {
    let engine = Rc::new(RefCell::new(MockEngine::default()));
    let mut binding = UiBinding::default();
    binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn saucefx_ui::binding::Engine>>);
    assert!(binding.choose_output(2)); // Test speakers
    let calls = engine.borrow().outputs.len();
    // The preferred device comes back flagged unavailable.
    let mut rows = binding.output_rows().to_vec();
    for row in rows.iter_mut() {
        if row.output_name == "alsa_output.test-speakers" {
            row.disabled = true;
            row.detail = "Connect this device to use".to_string();
        }
    }
    // Pass Test headphones as the active device
    let active = Some(("alsa_output.test-headphones".to_string(), "".to_string()));
    assert!(binding.refresh_outputs(rows, active.as_ref()));
    let index = binding
        .output_rows()
        .iter()
        .position(|row| row.output_name == "alsa_output.test-speakers")
        .unwrap();
    assert_eq!(
        binding.output_rows()[index].detail,
        "Not connected · using Test headphones"
    );
    assert!(
        !binding.choose_output(index),
        "disabled rows refuse selection"
    );
    assert_eq!(
        engine.borrow().outputs.len(),
        calls,
        "refused selection forwards nothing"
    );
}
