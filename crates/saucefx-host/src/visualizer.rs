//! Pace the visualizer from drawable frames, not an always-running audio poll.
use std::cell::RefCell;
use std::rc::Rc;
use std::time::{Duration, Instant};

use saucefx_ui::AppWindow;
use slint::winit_030::{EventResult, WinitWindowAccessor, winit::event::WindowEvent};
use slint::{ComponentHandle, Timer, TimerMode};

const INTERVAL: Duration = Duration::from_millis(50);

/// Shared sink for the Wayland activation token (issue #41). The restart path
/// installs a handler here and asks the compositor for a token; this module's
/// window-event handler forwards `ActivationTokenDone` into it. One filter,
/// chained: the frame-pacing arms below and the token arm coexist instead of
/// a second registration replacing this one (slint stores a single filter).
pub type ActivationTokenSink = Rc<RefCell<Option<Box<dyn FnMut(String) + 'static>>>>;

pub fn install(
    window: &AppWindow,
    mut sample: impl FnMut(&AppWindow, bool) + 'static,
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
                    sample(&window, fresh);
                    let next = weak.clone();
                    // Only a delivered redraw can sample or re-arm this timer.
                    // Wayland doesn't expose is_minimized, but withholds frames
                    // for surfaces the compositor isn't drawing.
                    wake.start(TimerMode::SingleShot, INTERVAL, move || {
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
