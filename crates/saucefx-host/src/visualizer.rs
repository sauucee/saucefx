//! Pace the visualizer from drawable frames, not an always-running audio poll.
use std::cell::{Cell, RefCell};
use std::rc::Rc;
use std::time::{Duration, Instant};

use saucefx_ui::AppWindow;
use saucefx_ui::binding::{SPECTRUM_BANDS, SPECTRUM_IDLE_ALPHA, SPECTRUM_SLOTS, UiBinding};
use slint::winit_030::{
    EventResult, WinitWindowAccessor, winit::event::WindowEvent, winit::window::WindowId,
};
use slint::{ComponentHandle, Timer, TimerMode};

const INTERVAL: Duration = Duration::from_millis(50);
/// Poll cadence once the spectrum is empty and the activity highlight has
/// decayed to its idle alpha: slow enough to stop waking the compositor at
/// 20 fps, quick enough to catch the next audio frame promptly.
const IDLE_INTERVAL: Duration = Duration::from_millis(500);

/// `SAUCEFX_TRACE_INPUT=1` enables stderr traces of the window-level events
/// that decide whether a window accepts pointer input at all: activation
/// (Focused), occlusion, cursor entry and button presses. Collected so a user
/// report of "visible window, dead buttons" (issue #41, KDE Wayland variant)
/// shows which side never delivered the event: the compositor (no lines),
/// winit (Focused without presses) or Slint (presses, no clicks).
fn input_trace(event: &WindowEvent) -> Option<String> {
    let focus = |gained: bool| {
        Some(if gained {
            "focus-gained".into()
        } else {
            "focus-lost".into()
        })
    };
    match event {
        WindowEvent::Focused(gained) => focus(*gained),
        WindowEvent::Occluded(covered) => Some(if *covered {
            "occluded".into()
        } else {
            "exposed".into()
        }),
        WindowEvent::CursorEntered { .. } => Some("cursor-entered".into()),
        WindowEvent::CursorLeft { .. } => Some("cursor-left".into()),
        WindowEvent::MouseInput { state, button, .. } => {
            Some(format!("mouse-{state:?}-{button:?}"))
        }
        WindowEvent::ActivationTokenDone { token, .. } => {
            Some(if token.clone().into_raw().is_empty() {
                "activation-token-empty".into()
            } else {
                "activation-token-received".into()
            })
        }
        WindowEvent::Destroyed => Some("window-destroyed".into()),
        WindowEvent::CloseRequested => Some("close-requested".into()),
        _ => None,
    }
}

/// Shared sink for the Wayland activation token (issue #41). The restart path
/// installs a handler here and asks the compositor for a token; this module's
/// window-event handler forwards `ActivationTokenDone` into it. One filter,
/// chained: the frame-pacing arms below and the token arm coexist instead of
/// a second registration replacing this one (slint stores a single filter).
pub type ActivationTokenSink = Rc<RefCell<Option<Box<dyn FnMut(String) + 'static>>>>;

/// The compositor may send an initial Focused(false) even to a window
/// that never received input. Only a loss *after* activation means that
/// the user may have moved on to another window (including a file picker).
#[derive(Clone, Default)]
pub struct WindowFocus(Rc<Cell<Option<bool>>>);

impl WindowFocus {
    fn observe(&self, event: &WindowEvent) {
        if let WindowEvent::Focused(gained) = event
            && (*gained || self.0.get().is_some())
        {
            self.0.set(Some(*gained));
        }
    }

    pub fn switched_away(&self) -> bool {
        self.0.get() == Some(false)
    }

    /// Startup and the mixer share one native window. The mixer replaces
    /// this initial event filter, retaining any focus changes during boot.
    pub fn watch_boot(&self, window: &AppWindow) {
        let focus = self.clone();
        window.window().on_winit_window_event(move |_, event| {
            focus.observe(event);
            EventResult::Propagate
        });
    }
}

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
/// Only a positive, finite magnitude renews the activity highlight. Empty
/// frames drain the history before the timer switches to idle checks.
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

#[derive(Default)]
struct FrameState {
    id: Option<WindowId>,
    occluded: bool,
    checked_visible: Option<Instant>,
    last_frame: Option<Instant>,
}

impl FrameState {
    fn select_window(&mut self, id: WindowId) -> bool {
        if self.id == Some(id) {
            return false;
        }
        // Slint can unregister a hidden native window before Destroyed arrives.
        *self = Self {
            id: Some(id),
            ..Self::default()
        };
        true
    }

    fn drawable(&mut self, now: Instant, minimized: impl FnOnce() -> bool) -> bool {
        if self.occluded {
            return false;
        }
        // X11 can still report focus after minimization. Bound the lifetime of
        // a positive check without asking the server on every 50 ms frame.
        if self
            .checked_visible
            .is_none_or(|last| now.duration_since(last) >= IDLE_INTERVAL)
        {
            if minimized() {
                self.checked_visible = None;
                return false;
            }
            self.checked_visible = Some(now);
        }
        true
    }
}

fn minimized(window: &slint::Window) -> bool {
    window.with_winit_window(|w| w.is_minimized()).flatten() == Some(true)
}

pub fn install(
    window: &AppWindow,
    playback_active: impl Fn() -> bool + 'static,
    mut sample: impl FnMut(&AppWindow, bool) -> Cadence + 'static,
    activation_token: ActivationTokenSink,
    focus: WindowFocus,
) {
    let weak = window.as_weak();
    let wake = Rc::new(Timer::default());
    // Wayland gives the client no "am I shown" answer (winit returns None),
    // so a wake decision that depends on it silently stalls there. Trace the
    // inputs to that decision whenever the existing spectrum trace is on:
    // without these lines a Wayland stall is indistinguishable from a
    // compositor that never delivers a frame. Rate-limited to a decision
    // change or one line per second, so it cannot flood the log while
    // sampling at 20 Hz.
    let trace = std::env::var_os("SAUCEFX_TRACE_SPECTRUM").is_some();
    let traced: Rc<Cell<Option<(u8, Instant)>>> = Rc::new(Cell::new(None));
    // Install the callback once. Redraws only change its deadline, and the
    // callback never keeps its timer or the native window alive.
    {
        let timer = Rc::downgrade(&wake);
        let next = weak.clone();
        wake.start(TimerMode::SingleShot, INTERVAL, move || {
            let (Some(window), Some(timer)) = (next.upgrade(), timer.upgrade()) else {
                if trace {
                    eprintln!("saucefx: wake skipped, window or timer gone");
                }
                return;
            };
            let handle = window.window();
            if !handle.is_visible() {
                if trace {
                    eprintln!("saucefx: wake skipped, window not visible");
                }
                return;
            }
            // Idle checks read atomics without an X11 query or a draw. Only a
            // compositor-delivered frame may sample the spectrum, so a hidden
            // Wayland surface also stops the analyzer when playback starts.
            let idling = timer.interval() == IDLE_INTERVAL && !playback_active();
            if trace {
                let kind = u8::from(!idling);
                let now = Instant::now();
                let changed = traced.get().is_none_or(|(last, _)| last != kind);
                if changed
                    || traced
                        .get()
                        .is_none_or(|(_, at)| now.duration_since(at).as_secs() >= 1)
                {
                    eprintln!(
                        "saucefx: wake {} interval={:?} active={} visible={:?}",
                        if idling { "idle" } else { "redraw" },
                        timer.interval(),
                        playback_active(),
                        handle.with_winit_window(|w| w.is_visible()).flatten()
                    );
                    traced.set(Some((kind, now)));
                }
            }
            if idling {
                timer.restart();
            } else {
                handle.request_redraw();
            }
        });
        wake.stop();
    }
    let mut frames = FrameState::default();
    let trace_input = std::env::var_os("SAUCEFX_TRACE_INPUT").is_some();
    if trace_input {
        eprintln!("saucefx: input trace ready");
    }
    window.window().on_winit_window_event(move |native, event| {
        focus.observe(event);
        if trace_input && let Some(line) = input_trace(event) {
            eprintln!("saucefx: input {line}");
        }
        if matches!(
            event,
            WindowEvent::RedrawRequested | WindowEvent::Focused(_) | WindowEvent::Occluded(_)
        ) && native.with_winit_window(|w| frames.select_window(w.id())) == Some(true)
        {
            wake.stop();
        }
        match event {
            WindowEvent::ScaleFactorChanged { .. } => {
                // Slint applies the new factor after this filter returns.
                // prepare_visible_window runs on the next event-loop turn.
                if let Some(window) = weak.upgrade() {
                    crate::prepare_visible_window(&window, false);
                }
            }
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
                frames.occluded = *covered;
                frames.checked_visible = None;
                if *covered {
                    wake.stop();
                    frames.last_frame = None;
                } else if native.is_visible() {
                    native.request_redraw();
                }
            }
            WindowEvent::Focused(gained) => {
                // Some X11 window managers report a spurious focus gain on
                // minimize. Let Slint handle the event and the WM settle before
                // stopping the text cursor, even if no more frames arrive.
                if *gained {
                    let weak = weak.clone();
                    Timer::single_shot(INTERVAL, move || {
                        if let Some(window) = weak.upgrade()
                            && window.window().is_visible()
                            && minimized(window.window())
                        {
                            UiBinding::prepare_to_hide(&window);
                        }
                    });
                }
                // Include idle windows: a polling timer alone never requests
                // a frame while playback is silent.
                frames.checked_visible = None;
                wake.stop();
                if native.is_visible() && !frames.occluded {
                    native.request_redraw();
                }
            }
            WindowEvent::Destroyed => {
                frames = FrameState::default();
                wake.stop();
            }
            WindowEvent::RedrawRequested if !wake.running() => {
                let now = Instant::now();
                if !native.is_visible() || !frames.drawable(now, || minimized(native)) {
                    frames.last_frame = None;
                } else if let Some(window) = weak.upgrade() {
                    // The first read after an unmapped or hidden window wakes
                    // the analyzer. Give it one block before choosing idle pace.
                    let resumed = frames
                        .last_frame
                        .is_none_or(|last| now.duration_since(last) >= IDLE_INTERVAL * 2);
                    let fresh = frames
                        .last_frame
                        .replace(now)
                        .is_none_or(|previous| now.duration_since(previous) > INTERVAL * 2);
                    let cadence = sample(&window, fresh);
                    let interval = if resumed {
                        INTERVAL
                    } else {
                        redraw_interval(cadence)
                    };
                    wake.set_interval(interval);
                    wake.restart();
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
    fn a_positive_visibility_check_expires_even_when_focus_is_stale() {
        let mut state = FrameState::default();
        let start = Instant::now();
        assert!(state.drawable(start, || false));
        assert!(state.drawable(start + INTERVAL, || panic!("queried X11 on every frame")));
        assert!(!state.drawable(start + IDLE_INTERVAL, || true));
        assert!(state.drawable(start + IDLE_INTERVAL + INTERVAL, || false));
    }

    #[test]
    fn a_new_native_window_does_not_inherit_paused_or_recent_frames() {
        let mut state = FrameState::default();
        let now = Instant::now();
        assert!(state.select_window(WindowId::from(1)));
        assert!(state.drawable(now, || false));
        state.last_frame = Some(now);
        state.occluded = true;
        assert!(!state.select_window(WindowId::from(1)));
        assert!(!state.drawable(now, || false));

        // Slint can unregister the first ID before Destroyed is delivered.
        assert!(state.select_window(WindowId::from(2)));
        assert!(state.last_frame.is_none());
        assert!(!state.drawable(now, || true));
        assert!(state.drawable(now, || false));
    }

    #[test]
    fn restart_recovers_a_never_focused_window_without_interrupting_another_app() {
        let boot = WindowFocus::default();
        boot.observe(&WindowEvent::Focused(false));
        assert!(!boot.switched_away());
        boot.observe(&WindowEvent::Focused(true));
        let mixer = boot.clone();
        assert!(!mixer.switched_away());
        mixer.observe(&WindowEvent::Focused(false));
        mixer.observe(&WindowEvent::RedrawRequested);
        assert!(boot.switched_away());
        mixer.observe(&WindowEvent::Focused(true));
        assert!(!boot.switched_away());
    }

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

    // The trace classifier is the evidence contract for the KDE Wayland
    // dead-input report (issue #41 follow-up): each event class that decides
    // whether a window can receive clicks must map to exactly one line, and
    // unknown events must stay silent so the log stays readable. Only the
    // events constructible without a live event loop are covered here:
    // winit's DeviceId (cursor/mouse events) and ActivationTokenDone's
    // opaque token/serial cannot be built in a unit test.
    #[test]
    fn input_trace_covers_the_click_path_event_classes() {
        assert_eq!(
            input_trace(&WindowEvent::Focused(true)).as_deref(),
            Some("focus-gained")
        );
        assert_eq!(
            input_trace(&WindowEvent::Focused(false)).as_deref(),
            Some("focus-lost")
        );
        assert_eq!(
            input_trace(&WindowEvent::Occluded(true)).as_deref(),
            Some("occluded")
        );
        assert_eq!(
            input_trace(&WindowEvent::Occluded(false)).as_deref(),
            Some("exposed")
        );
        assert_eq!(
            input_trace(&WindowEvent::Destroyed).as_deref(),
            Some("window-destroyed"),
            "a destroyed native window must be visible in the trace: Slint recreates \
             it on the next show(), and that recreation is the observed cure for the \
             dead restart window"
        );
        assert_eq!(
            input_trace(&WindowEvent::RedrawRequested).as_deref(),
            None,
            "per-frame events must not flood the trace"
        );
    }
}
