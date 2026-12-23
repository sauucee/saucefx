//! Pace the visualizer from drawable frames, not an always-running audio poll.
use std::cell::RefCell;
use std::rc::Rc;
use std::time::{Duration, Instant};

use saucefx_ui::AppWindow;
use saucefx_ui::binding::{SPECTRUM_BANDS, SPECTRUM_IDLE_ALPHA, SPECTRUM_SLOTS};
use slint::winit_030::{EventResult, WinitWindowAccessor, winit::event::WindowEvent};
use slint::{ComponentHandle, Timer, TimerMode};

const INTERVAL: Duration = Duration::from_millis(50);
/// Poll cadence once the spectrum is empty and the activity highlight has
/// decayed to its idle alpha: slow enough to stop waking the compositor at
/// 20 fps, quick enough to catch the next audio frame promptly.
const IDLE_INTERVAL: Duration = Duration::from_millis(500);

/// Shared sink for the Wayland activation token (issue #41). The restart path
/// installs a handler here and asks the compositor for a token; this module's
/// window-event handler forwards `ActivationTokenDone` into it. One filter,
/// chained: the frame-pacing arms below and the token arm coexist instead of
/// a second registration replacing this one (slint stores a single filter).
pub type ActivationTokenSink = Rc<RefCell<Option<Box<dyn FnMut(String) + 'static>>>>;

/// Whether the window still has something that can change on the next tick.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Cadence {
    /// Audio bands or history bars are non-zero, or the activity highlight is
    /// still inside its decay window: keep drawing at 50 ms.
    Active,
    /// Bands and bars are all zero and the highlight is at its idle floor:
    /// poll at 500 ms until something changes.
    Idle,
}

/// Decide the next redraw cadence from the frame the binding currently holds.
///
/// `last_active_ms` is only refreshed by `push_spectrum`, so the host closure
/// must not push an all-zero frame once the history has drained — otherwise
/// the alpha highlight would never expire and this could never return `Idle`.
pub fn frame_cadence(
    bands: &[f32; SPECTRUM_BANDS],
    bars: &[f32; SPECTRUM_SLOTS],
    alpha: f32,
) -> Cadence {
    let bands_live = bands.iter().any(|band| *band != 0.0);
    let bars_live = bars.iter().any(|bar| *bar != 0.0);
    if bands_live || bars_live || alpha > SPECTRUM_IDLE_ALPHA {
        Cadence::Active
    } else {
        Cadence::Idle
    }
}

fn redraw_interval(cadence: Cadence) -> Duration {
    match cadence {
        Cadence::Active => INTERVAL,
        Cadence::Idle => IDLE_INTERVAL,
    }
}

pub fn install(
    window: &AppWindow,
    mut sample: impl FnMut(&AppWindow, bool) -> Cadence + 'static,
    activation_token: ActivationTokenSink,
) {
    let weak = window.as_weak();
    let wake = Timer::default();
    let mut occluded = false;
    let mut last_frame: Option<Instant> = None;
    window.window().on_winit_window_event(move |native, event| {
        match event {
            WindowEvent::ActivationTokenDone { token, .. } => {
                // Hand the raw token to whoever asked for it (the updater, so
                // the relaunched instance can activate itself). Nobody
                // listening is normal: the sink is only armed right before a
                // restart, and late tokens after the timeout are dropped.
                if let Some(forward) = activation_token.borrow_mut().as_mut() {
                    forward(token.clone().into_raw());
                }
            }
            WindowEvent::Occluded(covered) => {
                occluded = *covered;
                if occluded {
                    wake.stop();
                    last_frame = None;
                } else if native.is_visible() {
                    native.request_redraw();
                }
            }
            WindowEvent::Destroyed => {
                // Slint may create a new native window when reopened.
                occluded = false;
                last_frame = None;
                wake.stop();
            }
            WindowEvent::RedrawRequested if !wake.running() && !occluded => {
                if !native.is_visible()
                    || native.with_winit_window(|w| w.is_minimized()).flatten() == Some(true)
                {
                    last_frame = None;
                } else if let Some(window) = weak.upgrade() {
                    let now = Instant::now();
                    let fresh = last_frame
                        .replace(now)
                        .is_none_or(|previous| now.duration_since(previous) > INTERVAL * 2);
                    let cadence = sample(&window, fresh);
                    let interval = redraw_interval(cadence);
                    let next = weak.clone();
                    // Only a delivered redraw can sample or re-arm this timer.
                    // Wayland doesn't expose is_minimized, but withholds frames
                    // for surfaces the compositor isn't drawing.
                    wake.start(TimerMode::SingleShot, interval, move || {
                        if let Some(window) = next.upgrade()
                            && window.window().is_visible()
                        {
                            window.window().request_redraw();
                        }
                    });
                }
            }
            _ => {}
        }
        EventResult::Propagate
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn silent_drained_spectrum_with_idle_alpha_polls() {
        let bands = [0.0; SPECTRUM_BANDS];
        let bars = [0.0; SPECTRUM_SLOTS];
        assert_eq!(
            frame_cadence(&bands, &bars, SPECTRUM_IDLE_ALPHA),
            Cadence::Idle
        );
        assert_eq!(redraw_interval(Cadence::Idle), IDLE_INTERVAL);
    }

    #[test]
    fn silent_spectrum_still_animates_while_highlight_decays() {
        let bands = [0.0; SPECTRUM_BANDS];
        let bars = [0.0; SPECTRUM_SLOTS];
        assert_eq!(frame_cadence(&bands, &bars, 1.0), Cadence::Active);
        assert_eq!(redraw_interval(Cadence::Active), INTERVAL);
    }

    #[test]
    fn non_zero_bands_or_draining_bars_keep_50_ms_cadence() {
        let mut bands = [0.0; SPECTRUM_BANDS];
        bands[3] = 0.25;
        let bars = [0.0; SPECTRUM_SLOTS];
        assert_eq!(
            frame_cadence(&bands, &bars, SPECTRUM_IDLE_ALPHA),
            Cadence::Active
        );

        let bands = [0.0; SPECTRUM_BANDS];
        let mut bars = [0.0; SPECTRUM_SLOTS];
        bars[SPECTRUM_SLOTS - 1] = 0.1;
        assert_eq!(
            frame_cadence(&bands, &bars, SPECTRUM_IDLE_ALPHA),
            Cadence::Active
        );
    }
}
