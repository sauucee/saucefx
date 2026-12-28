use saucefx_core::state::{BAND_COUNT, EFFECT_COUNT};
use saucefx_ui::binding::UiBinding;

// Same leading levels returned by the pre-Rust engine on selecting Music.
// These are preset gains, not pointer edits; only a manual edit snaps to 1 dB.
#[test]
fn pre_rust_music_keeps_the_intermediate_points_and_reset_target() {
    let mut ui = UiBinding::default();
    let mut gains = [0.0; BAND_COUNT];
    gains[..5].copy_from_slice(&[0.0, 0.6, 1.2, 1.8, 2.0]);
    assert!(ui.apply_captured_values(&[0.0; EFFECT_COUNT], &gains));
    assert_eq!(&ui.eq_gains()[..5], &gains[..5]);
    ui.set_eq_gain(1, 3.7);
    assert_eq!(ui.eq_gains()[1], 4.0);
    assert_eq!(ui.eq_gains()[2], 1.2);
    ui.reset_eq_band(1);
    assert_eq!(ui.eq_gains(), gains);
    assert!(!ui.edited());
}

use saucefx_core::session::{PresetSession, SESSION_MAX_BANDS};
use saucefx_core::state::EQ_FREQUENCIES;
use saucefx_ui::binding::PresetFixture;

fn session(path: &str) -> PresetSession {
    let mut eq_freqs = [0.0; SESSION_MAX_BANDS];
    eq_freqs[..BAND_COUNT].copy_from_slice(&EQ_FREQUENCIES);
    PresetSession {
        preset_path: path.into(),
        factory_preset: None,
        power: true,
        effects: [0.0; EFFECT_COUNT],
        eq_bands: BAND_COUNT,
        eq_freqs,
        eq_gains: [0.0; SESSION_MAX_BANDS],
    }
}

#[test]
fn legacy_session_maps_gain_by_frequency_and_ignores_unused_slots() {
    let mut ui = UiBinding::new();
    let mut old = session("");
    old.eq_bands = 3;
    old.eq_freqs[..3].copy_from_slice(&[50.0, 200.0, 800.0]);
    old.eq_gains[..4].copy_from_slice(&[-2.0, 6.0, 4.0, 11.0]);
    assert!(ui.restore_session(&old));
    let curve = ui.eq_gains();
    assert_eq!(curve[0], -2.0);
    assert_eq!(curve[4], -2.0);
    assert!(
        (curve[7] - 2.0).abs() < 0.0001,
        "100 Hz is one octave between 50 and 200 Hz"
    );
    assert_eq!(curve[10], 6.0);
    assert_eq!(curve[16], 4.0);
    assert_eq!(curve[30], 4.0);
}

#[test]
fn a_changed_or_missing_factory_layout_still_maps_to_the_current_band_centres() {
    let mut old = session("/old-app/Default.fac");
    old.factory_preset = Some("Default.fac".into());
    old.eq_freqs.swap(6, 7);
    old.eq_gains[6] = 7.5;
    old.eq_gains[7] = -2.5;
    let mut default = PresetFixture::flat("Default", true);
    default.path = "/new-app/Default.fac".into();
    for presets in [vec![], vec![default]] {
        let mut ui = UiBinding::new();
        ui.install_catalog(presets, vec![], vec![], 0);
        assert!(ui.restore_session(&old));
        assert_eq!(ui.state().eq_frequencies(), EQ_FREQUENCIES);
        assert_eq!(&ui.eq_gains()[6..8], &[-2.5, 7.5]);
    }
}

#[test]
fn deleted_preset_recovers_the_snapshot_without_relabeling_as_the_first_row() {
    let mut ui = UiBinding::new();
    let mut unrelated = PresetFixture::flat("General", true);
    unrelated.path = "/factory/General.fac".into();
    ui.install_catalog(vec![unrelated.clone()], vec![], vec![], 0);
    let mut old = session("/user/Evening.fac");
    old.effects[2] = 4.0;
    old.eq_gains[9] = 3.25;
    old.power = false;
    assert!(ui.restore_session(&old));
    assert!(!ui.power());
    assert_eq!(ui.selected_preset_path(), "/user/Evening.fac");
    assert!(ui.preset_name().contains("Evening"));
    assert!(ui.preset_name().contains("Recovered"));
    assert!(!ui.edited());
    ui.toggle_power();
    ui.set_eq_gain(9, -9.0);
    ui.reset_eq_band(9);
    assert_eq!(ui.eq_gains()[9], 3.25);
    ui.install_presets(vec![unrelated]);
    assert_eq!(ui.selected_preset_path(), "/user/Evening.fac");
    assert!(ui.choose_preset(1));
    assert_eq!(ui.selected_preset_path(), "/factory/General.fac");
}

#[test]
fn restored_midi_roundtrip_is_clean_without_losing_a_real_edit() {
    let mut custom = PresetFixture::flat("Night", false);
    custom.path = "/user/night.fac".into();
    // A setting of 5 is stored as MIDI 64. Its decoded value isn't 5.0.
    custom.effects[0] = 64.0 * 10.0 / 127.0;
    custom.eq[7] = 0.6000001;
    let mut old = session(&custom.path);
    old.effects[0] = 5.0;
    old.eq_gains[7] = 0.6;
    let mut ui = UiBinding::new();
    ui.install_catalog(vec![custom], vec![], vec![], 0);
    assert!(ui.restore_session(&old));
    assert_eq!(ui.effects()[0], 5.0);
    assert!(!ui.edited());
    old.effects[1] = 3.0;
    assert!(ui.restore_session(&old));
    assert!(ui.edited());
    ui.reset_effect(1);
    assert!(!ui.edited());
    assert_eq!(ui.effects()[0], 5.0);
}

#[test]
fn invalid_session_never_applies_the_referenced_preset_or_partial_values() {
    let mut ui = UiBinding::new();
    let mut other = PresetFixture::flat("Other", true);
    other.path = "/factory/Other.fac".into();
    let mut session = session(&other.path);
    ui.install_catalog(
        vec![PresetFixture::flat("First", true), other],
        vec![],
        vec![],
        0,
    );
    ui.set_effect(0, 7.0);
    let before = ui.state().clone();
    session.eq_gains[20] = 17.0;
    assert!(!ui.restore_session(&session));
    assert_eq!(ui.state(), &before);
    assert_eq!(ui.preset_name(), "First");
    session.eq_gains[20] = 0.0;
    session.eq_freqs[12] = 0.0;
    assert!(!ui.restore_session(&session));
    assert_eq!(ui.state(), &before);
    session.eq_bands = SESSION_MAX_BANDS + 1;
    assert!(!ui.restore_session(&session));
}

#[test]
fn an_empty_session_path_uses_default_even_if_it_is_not_first() {
    let mut ui = UiBinding::new();
    let mut default = PresetFixture::flat("Default", true);
    default.path = "/factory/Default.fac".into();
    default.eq[12] = 4.0;
    ui.install_catalog(
        vec![PresetFixture::flat("First", true), default],
        vec![],
        vec![],
        0,
    );
    assert!(ui.restore_session(&session("")));
    assert_eq!(ui.preset_name(), "Default");
    ui.reset_eq_band(12);
    assert_eq!(ui.eq_gains()[12], 4.0);
}
