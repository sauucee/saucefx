//! Locally launched preview window for the Packet 005 screenshots.
//!
//! This binary renders the real Slint window with the real Winit/FemtoVG
//! backend. It never creates an audio handle, opens an audio server, reads a
//! user file or writes to disk: every scene is synthetic and lives in memory.
//! EQ gallery scenes include `eq-factory`, `eq-impulse`, `eq-step`, and
//! `eq-endpoints`; CI renders them with the Skia preview binary.

use std::rc::Rc;
use std::time::Duration;

use slint::ComponentHandle;

use saucefx_core::state::BAND_COUNT;
use saucefx_ui::AppWindow;
use saucefx_ui::binding::UiBinding;

const BAND_BASE: [f32; 10] = [0.3, 0.56, 0.78, 0.68, 0.48, 0.58, 0.44, 0.31, 0.22, 0.15];

fn fixture_frame(step: usize) -> [f32; 10] {
    std::array::from_fn(|band| {
        let shape = 0.55 + 0.32 * ((band + step) as f32 * 0.72).sin();
        (BAND_BASE[band] * shape).clamp(0.02, 0.9)
    })
}

fn eq_fixture(scene: &str) -> Option<[f32; BAND_COUNT]> {
    match scene {
        "eq" | "eq-factory" | "eq-light-factory" => Some([
            -6.0, -4.5, -3.0, -1.5, 0.0, 1.5, 3.0, 4.5, 6.0, 7.0, 8.0, 8.5, 9.0, 8.5, 8.0, 7.0,
            6.0, 4.5, 3.0, 1.5, 0.0, -1.5, -3.0, -4.5, -6.0, -6.5, -5.0, -3.0, -1.0, 0.5, 1.0,
        ]),
        "eq-impulse" => {
            let mut gains = [0.0; BAND_COUNT];
            gains[17] = 12.0;
            Some(gains)
        }
        "eq-step" => Some(std::array::from_fn(|band| {
            if band < BAND_COUNT / 2 { -12.0 } else { 12.0 }
        })),
        "eq-endpoints" => {
            let mut gains = [0.0; BAND_COUNT];
            gains[0] = 12.0;
            gains[30] = -12.0;
            Some(gains)
        }
        _ => None,
    }
}

fn apply_scene(binding: &mut UiBinding, scene: &str) {
    // A declared synthetic fixture: five centre-out frames, no audio involved.
    // The `empty-*` scenes stay at the host's all-zero starting history so they
    // can be compared against the React build's untouched initial state.
    if !scene.starts_with("empty") {
        for step in 0..5 {
            binding.push_spectrum(&fixture_frame(step), step as u64 * 60);
        }
    }

    if let Some(curve) = eq_fixture(scene) {
        for (band, gain) in curve.iter().enumerate() {
            binding.set_eq_gain(band, *gain);
        }
        if scene == "eq" || scene == "eq-factory" || scene == "eq-light-factory" {
            binding.set_effect(0, 6.0);
            binding.set_effect(1, 4.0);
        }
        if scene == "eq-light-factory" {
            binding.set_light(true);
        }
    }

    match scene {
        "empty-settings" => binding.open_settings(),
        "off" => binding.toggle_power(),
        "light" => {
            binding.set_light(true);
            binding.set_custom_accent(true);
            binding.set_accent(0xff12_a8a0);
        }
        "accent" => {
            binding.set_custom_accent(true);
            binding.set_accent(0xff3b_82f6);
        }
        "eq-factory" | "eq-impulse" | "eq-step" | "eq-endpoints" | "eq-light-factory" => {}
        "settings" => binding.open_settings(),
        "save" => {
            binding.open_settings();
            binding.open_save();
            binding.set_save_name("Evening listen");
        }
        _ => {}
    }
}

/// Exit delay used when `SAUCEFX_PREVIEW_EXIT_MS` is unset or unusable.
const DEFAULT_EXIT_MS: u64 = 4_000;

/// The preview's configuration, parsed from its two environment inputs.
/// Pure so the headless tests can cover it without a display: an unset
/// or empty scene means `default`, and an unset, empty, negative, or
/// otherwise unparseable exit delay falls back to [`DEFAULT_EXIT_MS`]
/// instead of failing — the preview must start cleanly on any input.
#[derive(Debug, PartialEq, Eq)]
struct PreviewConfig {
    scene: String,
    exit_ms: u64,
}

fn parse_preview_config(scene: Option<&str>, exit_ms: Option<&str>) -> PreviewConfig {
    PreviewConfig {
        scene: scene
            .filter(|value| !value.is_empty())
            .unwrap_or("default")
            .to_string(),
        exit_ms: exit_ms
            .and_then(|raw| raw.parse::<u64>().ok())
            .unwrap_or(DEFAULT_EXIT_MS),
    }
}

/// Print `message` and exit with code 1 instead of panicking. A missing
/// display (no `AppWindow`, no event loop) is a clean failure, not a
/// crash, so the preview stays usable as a headless smoke probe.
fn fail(message: impl std::fmt::Display) -> ! {
    eprintln!("preview: {message}");
    std::process::exit(1);
}

fn main() {
    let PreviewConfig { scene, exit_ms } = parse_preview_config(
        std::env::var("SAUCEFX_PREVIEW_SCENE").ok().as_deref(),
        std::env::var("SAUCEFX_PREVIEW_EXIT_MS").ok().as_deref(),
    );

    let window = match AppWindow::new() {
        Ok(window) => window,
        Err(error) => fail(format!("create the Slint window: {error}")),
    };
    window.set_window_caption("SauceFX Rust UI Preview — no audio connection".into());
    let binding = UiBinding::install(&window);
    apply_scene(&mut binding.borrow_mut(), &scene);
    binding.borrow().sync(&window);

    // The preview keeps the binding's placeholder toast for everything except
    // Quit: here the real app contract applies and the process exits, like
    // Settings -> Quit SauceFX in the reference host.
    window.on_quit_clicked(|| {
        let _ = slint::quit_event_loop();
    });

    if let Err(error) = window.show() {
        fail(format!("show the preview window: {error}"));
    }

    if std::env::var("SAUCEFX_PREVIEW_GEOMETRY").is_ok() {
        let position = window.window().position();
        println!(
            "GEOMETRY x={} y={} scale={}",
            position.x,
            position.y,
            window.window().scale_factor()
        );
    }

    // Kept alive for the whole event loop; a dropped Timer stops ticking.
    let tracer = slint::Timer::default();
    if std::env::var("SAUCEFX_PREVIEW_TRACE").is_ok() {
        let traced = Rc::clone(&binding);
        let traced_window = window.as_weak();
        let mut last = String::new();
        tracer.start(
            slint::TimerMode::Repeated,
            Duration::from_millis(200),
            move || {
                let state = traced.borrow();
                let Some(view) = traced_window.upgrade() else {
                    return;
                };
                let line = format!(
                    "TRACE preset={} edited={} power={} effects={:?} eq0={:?} eq17={:?} band={:?} save_name={:?} menu={} save={} settings={} theme={:?} autostart={} accent={} focus={} readout={}",
                    state.preset_name(),
                    state.edited(),
                    state.power(),
                    state.effects(),
                    state.eq_gains()[0],
                    state.eq_gains()[17],
                    state.active_eq_band(),
                    state.save_name(),
                    state.preset_menu_open(),
                    state.save_open(),
                    state.settings_open(),
                    state.theme(),
                    state.autostart(),
                    state.accent_name(),
                    view.get_focus_report(),
                    view.get_eq_readout(),
                );
                if line != last {
                    println!("{line}");
                    last = line.clone();
                }
                let _ = std::io::Write::flush(&mut std::io::stdout());
            },
        );
    }

    let timer = slint::Timer::default();
    timer.start(
        slint::TimerMode::SingleShot,
        Duration::from_millis(exit_ms),
        || {
            let _ = slint::quit_event_loop();
        },
    );

    // `run_event_loop_until_quit` instead of `run_event_loop`: closing the
    // window hides it to a running background (the reference close-to-tray
    // behaviour) instead of ending the process. Only Quit ends the loop.
    if let Err(error) = slint::run_event_loop_until_quit() {
        fail(format!("run the Slint event loop: {error}"));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn unset_inputs_use_the_default_scene_and_delay() {
        assert_eq!(
            parse_preview_config(None, None),
            PreviewConfig {
                scene: "default".into(),
                exit_ms: DEFAULT_EXIT_MS,
            }
        );
    }

    #[test]
    fn empty_scene_falls_back_to_default() {
        assert_eq!(parse_preview_config(Some(""), Some("250")).scene, "default");
    }

    #[test]
    fn named_scene_and_valid_delay_are_used_verbatim() {
        assert_eq!(
            parse_preview_config(Some("eq-impulse"), Some("0")),
            PreviewConfig {
                scene: "eq-impulse".into(),
                exit_ms: 0,
            }
        );
    }

    #[test]
    fn bad_exit_delay_falls_back_instead_of_failing() {
        for raw in ["", "-1", "soon", "4.5"] {
            assert_eq!(
                parse_preview_config(Some("eq"), Some(raw)).exit_ms,
                DEFAULT_EXIT_MS,
                "exit_ms={raw:?} should fall back"
            );
        }
    }
}
