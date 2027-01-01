//! Safe FFI for the fxpw C API (`src/pwbridge/fxpw.h`). The handle
//! stays on the event-loop thread after startup. Only a newly initialized,
//! exclusively owned engine may move from the startup worker to that thread.

use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char, c_int, c_longlong, c_ulonglong, c_void};
use std::path::Path;
use std::rc::Rc;
use std::sync::{
    Arc,
    atomic::{AtomicBool, Ordering},
};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

/// Linux `wchar_t` is 32-bit UTF-32. fxpw is a Linux-only bridge, so the
/// type is defined here instead of pulling in libc.
#[allow(non_camel_case_types)]
type c_wchar_t = i32;

use saucefx_core::state::{BAND_COUNT, EFFECT_COUNT};
use saucefx_ui::binding::Engine;

/// Spectrum band count the view consumes (10 bands x 10 history slots).
const SPECTRUM_BANDS: usize = 10;
const OUTPUT_NAME_LEN: usize = 512;
const OUTPUT_PORT_LEN: usize = 256;
const START_ERROR_LEN: usize = 512;

/// Login may precede the audio server. Share one retry budget across a
/// headless login and a subsequent Open while startup is still pending.
pub const ENGINE_START_MAX_ATTEMPTS: u32 = 30;
pub const ENGINE_START_RETRY_DELAY: Duration = Duration::from_secs(2);

/// Runs `attempt` up to `max_attempts` times, waiting
/// `ENGINE_START_RETRY_DELAY` after every failed attempt, and returns the
/// first success. None ends the budget: either every attempt failed, or the
/// injected delay was interrupted by shutdown.
pub fn start_with_retry<T>(
    mut attempt: impl FnMut() -> Result<T, String>,
    max_attempts: u32,
    sleep: &mut impl FnMut(Duration) -> bool,
) -> Option<T> {
    for index in 0..max_attempts {
        match attempt() {
            Ok(engine) => return Some(engine),
            Err(_) if index + 1 < max_attempts => {
                if sleep(ENGINE_START_RETRY_DELAY) {
                    return None;
                }
            }
            Err(_) => {}
        }
    }
    None
}

/// The outputs the menu should list: every real device, available or
/// not. Unplugged ports and PipeWire's automatic fallback
/// Unavailable devices are kept (flagged via `available`) so the menu
/// can list them as disabled "Not connected" rows, matching the React
/// reference; only `auto_null` fallback sinks are excluded.
pub fn listable_outputs(entries: &[OutputEntry]) -> Vec<OutputEntry> {
    entries
        .iter()
        .filter(|entry| entry.device != "auto_null" && !entry.device.starts_with("auto_null."))
        .cloned()
        .collect()
}

/// One physical output as fxpw reports it (device + port tuple).
#[derive(Clone, Debug)]
pub struct OutputEntry {
    pub device: String,
    pub description: String,
    pub port: String,
    pub port_description: String,
    pub available: bool,
}

#[repr(C)]
struct FxpwOutputRaw {
    name: [c_char; OUTPUT_NAME_LEN],
    description: [c_char; OUTPUT_NAME_LEN],
    port: [c_char; OUTPUT_PORT_LEN],
    port_description: [c_char; OUTPUT_NAME_LEN],
    available: c_int,
}

#[repr(C)]
struct FxpwOutputStateRaw {
    preferred_name: [c_char; OUTPUT_NAME_LEN],
    preferred_port: [c_char; OUTPUT_PORT_LEN],
    active_name: [c_char; OUTPUT_NAME_LEN],
    active_port: [c_char; OUTPUT_PORT_LEN],
    routed: c_int,
}

// The full fxpw surface is declared up front; save/stats get wired into the
// save dialog and a status readout later.
#[allow(dead_code)]
unsafe extern "C" {
    fn regShimBeginWriteBatch();
    fn regShimEndWriteBatch();
    fn fxpw_start(
        sink_name: *const c_char,
        preset_path: *const c_wchar_t,
        out_name: *const c_char,
        make_default: c_int,
        bypass: c_int,
        stats: c_int,
        quiet: c_int,
        err: *mut c_char,
        errsz: usize,
    ) -> *mut c_void;
    fn fxpw_start_cancellable(
        sink_name: *const c_char,
        preset_path: *const c_wchar_t,
        out_name: *const c_char,
        make_default: c_int,
        bypass: c_int,
        stats: c_int,
        quiet: c_int,
        err: *mut c_char,
        errsz: usize,
        cancel: Option<extern "C" fn(*mut c_void) -> c_int>,
        ctx: *mut c_void,
    ) -> *mut c_void;
    fn fxpw_stop(handle: *mut c_void);
    fn fxpw_load_preset(handle: *mut c_void, path: *const c_wchar_t) -> c_int;
    fn fxpw_set_power(handle: *mut c_void, on: c_int);
    fn fxpw_set_effect_value(handle: *mut c_void, effect: c_int, value: f32);
    fn fxpw_get_effect_value(handle: *mut c_void, effect: c_int) -> f32;
    fn fxpw_get_num_eq_bands(handle: *mut c_void) -> c_int;
    fn fxpw_get_eq_band_freq(handle: *mut c_void, band: c_int) -> f32;
    fn fxpw_get_eq_band_boostcut(handle: *mut c_void, band: c_int) -> f32;
    fn fxpw_set_eq_band(handle: *mut c_void, band: c_int, freq: f32, gain: f32);
    fn fxpw_save_preset(
        handle: *mut c_void,
        name: *const c_wchar_t,
        dir: *const c_wchar_t,
    ) -> c_int;
    fn fxpw_set_output(handle: *mut c_void, name: *const c_char, port: *const c_char) -> c_int;
    fn fxpw_route_default(handle: *mut c_void, on: c_int) -> c_int;
    fn fxpw_output_pending(handle: *mut c_void) -> c_int;
    fn fxpw_is_routed_default(handle: *mut c_void) -> c_int;
    fn fxpw_is_connected(handle: *mut c_void) -> c_int;
    fn fxpw_take_outputs_changed(handle: *mut c_void) -> c_int;
    fn fxpw_get_outputs(handle: *mut c_void, outputs: *mut FxpwOutputRaw, capacity: usize)
    -> usize;
    fn fxpw_get_output_state(handle: *mut c_void, state: *mut FxpwOutputStateRaw);
    fn fxpw_spectrum_active(handle: *mut c_void) -> c_int;
    fn fxpw_get_spectrum(handle: *mut c_void, bands: *mut f32, count: c_int);
    fn fxpw_get_stats(
        handle: *mut c_void,
        frames: *mut c_longlong,
        dropped: *mut c_longlong,
        underruns: *mut c_longlong,
        rate: *mut c_int,
        channels: *mut c_int,
        state: *mut c_int,
        ring_frames: *mut c_int,
    );
    fn fxpw_get_gap_stats(
        handle: *mut c_void,
        underrun_max_shortfall: *mut c_ulonglong,
        underrun_last_capture_age_frames: *mut c_ulonglong,
        underrun_max_capture_age_frames: *mut c_ulonglong,
        underrun_last_capture_age_ms: *mut c_ulonglong,
        underrun_max_capture_age_ms: *mut c_ulonglong,
        invalid_empty: *mut c_ulonglong,
        invalid_corrupted: *mut c_ulonglong,
        discard_stale_events: *mut c_ulonglong,
        discard_stale_frames: *mut c_ulonglong,
        trim_backlog_events: *mut c_ulonglong,
        trim_backlog_frames: *mut c_ulonglong,
        discard_before_events: *mut c_ulonglong,
        discard_before_frames: *mut c_ulonglong,
        ring_flush_events: *mut c_ulonglong,
        ring_flush_frames: *mut c_ulonglong,
        invalidate_events: *mut c_ulonglong,
        consuming_skips: *mut c_ulonglong,
    );
}

/// Gap diagnostics from the bridge's audio-thread counters. An underrun
/// with a large `underrun_*_capture_age_*` points at a capture stall;
/// discard counters point at render-side loss; `consuming_skips` counts
/// render blocks dropped while capture held the ring.
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct GapStats {
    pub running: bool,
    pub frames: i64,
    pub dropped: i64,
    pub underruns: i64,
    pub rate: i32,
    pub channels: i32,
    pub state: i32,
    pub ring_frames: i32,
    pub underrun_max_shortfall: u64,
    pub underrun_last_capture_age_frames: u64,
    pub underrun_max_capture_age_frames: u64,
    pub underrun_last_capture_age_ms: u64,
    pub underrun_max_capture_age_ms: u64,
    pub invalid_empty: u64,
    pub invalid_corrupted: u64,
    pub discard_stale_events: u64,
    pub discard_stale_frames: u64,
    pub trim_backlog_events: u64,
    pub trim_backlog_frames: u64,
    pub discard_before_events: u64,
    pub discard_before_frames: u64,
    pub ring_flush_events: u64,
    pub ring_flush_frames: u64,
    pub invalidate_events: u64,
    pub consuming_skips: u64,
}

/// Restore the preset and all unsaved edits as one registry write. This
/// synchronously runs on the host thread, never on the audio callback.
pub fn with_control_batch<T>(apply: impl FnOnce() -> T) -> T {
    struct Batch;
    impl Drop for Batch {
        fn drop(&mut self) {
            // SAFETY: the guard cannot escape this synchronous scope.
            unsafe { regShimEndWriteBatch() };
        }
    }
    // SAFETY: the matching end runs on this thread even during unwinding.
    unsafe { regShimBeginWriteBatch() };
    let _batch = Batch;
    apply()
}

/// Linux `wchar_t` is 32-bit UTF-32, so a Rust string converts code unit by
/// code unit with a trailing NUL.
fn wide(text: &str) -> Vec<c_wchar_t> {
    text.chars()
        .map(|c| c as u32 as c_wchar_t)
        .chain(std::iter::once(0))
        .collect()
}

fn narrow(raw: &[c_char]) -> String {
    let bytes: Vec<u8> = raw
        .iter()
        .take_while(|byte| **byte != 0)
        .map(|byte| *byte as u8)
        .collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

/// The live engine behind the UI binding. Shared as `Rc<RefCell<_>>` with
/// the binding's Engine sink; every caller stays on the main thread.
pub struct FxpwEngine {
    handle: *mut c_void,
    /// Active band centres can change when a preset is loaded.
    band_freqs: Vec<f32>,
    /// The bridge accepted the last request but needs to retry it after an outage.
    output_pending: bool,
    /// Delay feedback until Pulse has had time to confirm a submitted change.
    check_output_after: Option<Instant>,
}

/// Only constructed on the startup worker, handed off once via join().
struct FreshEngine(FxpwEngine);

// SAFETY: fxpw's native worker owns its loop. The control handle has no
// thread affinity but may only have one caller at a time. There are no
// other references before join(), and Rc/RefCell are created only afterwards.
unsafe impl Send for FreshEngine {}

pub struct Startup {
    cancelled: Arc<AtomicBool>,
    worker: Option<JoinHandle<Result<FreshEngine, String>>>,
    spawn_error: Option<String>,
}

impl Startup {
    pub fn new() -> Self {
        let cancelled = Arc::new(AtomicBool::new(false));
        let stop = cancelled.clone();
        let worker = thread::Builder::new()
            .name("audio-startup".into())
            .spawn(move || {
                let mut last_error = String::new();
                start_with_retry(
                    || {
                        FxpwEngine::start_inner(&stop)
                            .map(FreshEngine)
                            .inspect_err(|err| {
                                if !stop.load(Ordering::Acquire) {
                                    eprintln!("saucefx: {err}; retrying the audio engine");
                                }
                                last_error.clone_from(err);
                            })
                    },
                    ENGINE_START_MAX_ATTEMPTS,
                    &mut |delay| {
                        let deadline = Instant::now() + delay;
                        while !stop.load(Ordering::Acquire) {
                            let Some(remaining) = deadline.checked_duration_since(Instant::now())
                            else {
                                return false;
                            };
                            thread::park_timeout(remaining);
                        }
                        true
                    },
                )
                .ok_or(last_error)
            });
        match worker {
            Ok(worker) => Self {
                cancelled,
                worker: Some(worker),
                spawn_error: None,
            },
            Err(e) => Self {
                cancelled,
                worker: None,
                spawn_error: Some(format!("Could not start the audio worker. {e}")),
            },
        }
    }

    /// Poll without blocking the window or the desktop's Open/Quit actions.
    pub fn poll(&mut self) -> Option<Result<Rc<RefCell<FxpwEngine>>, String>> {
        if let Some(error) = self.spawn_error.take() {
            return Some(Err(error));
        }
        if !self.worker.as_ref()?.is_finished() {
            return None;
        }
        let result = self
            .worker
            .take()?
            .join()
            .unwrap_or_else(|_| Err("The audio worker stopped unexpectedly.".into()));
        Some(result.map(|engine| Rc::new(RefCell::new(engine.0))))
    }
}

impl Drop for Startup {
    fn drop(&mut self) {
        if let Some(worker) = self.worker.take() {
            self.cancelled.store(true, Ordering::Release);
            worker.thread().unpark();
            // If the engine won the race with close, dropping it here stops
            // the worker and removes its sink before releasing the app lock.
            let _ = worker.join();
        }
    }
}

extern "C" fn startup_cancelled(ctx: *mut c_void) -> c_int {
    // fxpw checks the flag synchronously and never retains the context.
    let stop = unsafe { &*ctx.cast::<AtomicBool>() };
    stop.load(Ordering::Acquire) as c_int
}

impl FxpwEngine {
    #[cfg(test)]
    fn start() -> Result<Rc<RefCell<Self>>, String> {
        Self::start_inner(&AtomicBool::new(false)).map(|engine| Rc::new(RefCell::new(engine)))
    }

    fn start_inner(stop: &AtomicBool) -> Result<Self, String> {
        let mut err = vec![0 as c_char; START_ERROR_LEN];
        let handle = unsafe {
            fxpw_start_cancellable(
                c"SauceFX".as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                0,
                0,
                0,
                1,
                err.as_mut_ptr(),
                err.len(),
                Some(startup_cancelled),
                std::ptr::from_ref(stop).cast_mut().cast(),
            )
        };
        if handle.is_null() {
            let message = unsafe { CStr::from_ptr(err.as_ptr()) }
                .to_string_lossy()
                .into_owned();
            return Err(if message.trim().is_empty() {
                "the audio pipeline failed to start".to_string()
            } else {
                message.trim().to_string()
            });
        }
        let mut engine = Self {
            handle,
            band_freqs: Vec::new(),
            output_pending: false,
            check_output_after: None,
        };
        engine.refresh_band_freqs();
        Ok(engine)
    }

    fn refresh_band_freqs(&mut self) {
        let bands = unsafe { fxpw_get_num_eq_bands(self.handle) };
        self.band_freqs = (0..bands)
            .map(|band| unsafe { fxpw_get_eq_band_freq(self.handle, band) })
            .collect();
    }

    /// Clean shutdown; joining the worker and unloading the sink module.
    pub fn stop(&mut self) {
        if !self.handle.is_null() {
            unsafe { fxpw_stop(self.handle) };
            self.handle = std::ptr::null_mut();
        }
    }

    /// Check for playback without requesting samples or restarting the analyzer.
    pub fn spectrum_active(&self) -> bool {
        !self.handle.is_null() && unsafe { fxpw_spectrum_active(self.handle) != 0 }
    }

    /// Linear spectrum magnitudes for the view's ten bands.
    pub fn spectrum(&self) -> [f32; SPECTRUM_BANDS] {
        let mut bands = [0.0; SPECTRUM_BANDS];
        if !self.handle.is_null() {
            unsafe { fxpw_get_spectrum(self.handle, bands.as_mut_ptr(), SPECTRUM_BANDS as c_int) };
        }
        bands
    }

    /// Notify once if the latest request still has no confirmation. An
    /// immediate rejection at submission was already reported by the binding.
    pub fn output_delayed(&mut self) -> bool {
        if self.handle.is_null() || self.check_output_after.is_none_or(|at| Instant::now() < at) {
            return false;
        }
        self.check_output_after = None;
        unsafe { fxpw_output_pending(self.handle) != 0 }
    }

    /// Only the menu consumes the change flag. Take it before reading the
    /// snapshot so a hotplug mid-read still schedules the next refresh.
    pub fn take_outputs_changed(&self) -> bool {
        !self.handle.is_null() && unsafe { fxpw_take_outputs_changed(self.handle) != 0 }
    }

    /// Physical outputs currently visible to the engine.
    pub fn outputs(&self) -> Vec<OutputEntry> {
        if self.handle.is_null() {
            return Vec::new();
        }
        let capacity = unsafe { fxpw_get_outputs(self.handle, std::ptr::null_mut(), 0) };
        // The count crosses the C boundary; clamp it so a corrupt or
        // pathological snapshot cannot drive an unbounded allocation. A real
        // system exposes at most a few dozen ports.
        const MAX_OUTPUTS: usize = 512;
        if capacity > MAX_OUTPUTS {
            // Never expected: a real system exposes at most a few dozen
            // ports. Loud, because a silent truncate would hide a bridge
            // bug behind a menu that simply looks short.
            eprintln!(
                "saucefx: output snapshot claims {capacity} ports; clipping to {MAX_OUTPUTS}"
            );
        }
        let mut buffer: Vec<FxpwOutputRaw> = Vec::new();
        buffer.resize_with(capacity.min(MAX_OUTPUTS), || unsafe { std::mem::zeroed() });
        let count = unsafe { fxpw_get_outputs(self.handle, buffer.as_mut_ptr(), buffer.len()) };
        buffer
            .into_iter()
            .take(count)
            .map(|raw| OutputEntry {
                device: narrow(&raw.name),
                description: narrow(&raw.description),
                port: narrow(&raw.port),
                port_description: narrow(&raw.port_description),
                available: raw.available != 0,
            })
            .collect()
    }

    /// Current preferred/active output and routing state. Wired into the
    /// status readout later.
    #[allow(dead_code)]
    pub fn output_state(&self) -> (String, String, bool) {
        let mut state: FxpwOutputStateRaw = unsafe { std::mem::zeroed() };
        if self.handle.is_null() {
            return (String::new(), String::new(), false);
        }
        unsafe { fxpw_get_output_state(self.handle, &mut state) };
        (
            narrow(&state.preferred_name),
            narrow(&state.preferred_port),
            state.routed != 0,
        )
    }

    /// The device currently carrying audio (name, port), or empty
    /// strings when no device is active. Drives the Automatic row
    /// caption; distinct from the saved preference in `output_state`.
    pub fn active_output(&self) -> (String, String) {
        let mut state: FxpwOutputStateRaw = unsafe { std::mem::zeroed() };
        if self.handle.is_null() {
            return (String::new(), String::new());
        }
        unsafe { fxpw_get_output_state(self.handle, &mut state) };
        (narrow(&state.active_name), narrow(&state.active_port))
    }

    /// Write the live engine state as `<name>.fac` into `dir`.
    pub fn save_preset(&self, name: &str, dir: &Path) -> bool {
        if self.handle.is_null() {
            return false;
        }
        let name = wide(name);
        let dir = wide(&dir.to_string_lossy());
        let saved = unsafe { fxpw_save_preset(self.handle, name.as_ptr(), dir.as_ptr()) };
        saved == 0
    }

    /// The current EQ band frequencies (one per band, hertz).
    pub fn band_freqs(&self) -> &[f32] {
        &self.band_freqs
    }

    /// True while the capture stream is attached to the virtual sink.
    /// False while the worker is rebuilding after an audio-server restart.
    pub fn connected(&self) -> bool {
        !self.handle.is_null() && unsafe { fxpw_is_connected(self.handle) != 0 }
    }

    /// Pipeline state plus gap diagnostics for status displays.
    #[allow(dead_code)]
    pub fn stats(&self) -> GapStats {
        if self.handle.is_null() {
            return GapStats::default();
        }
        let mut stats = GapStats::default();
        let mut dropped = 0 as c_longlong;
        unsafe {
            fxpw_get_stats(
                self.handle,
                &mut stats.frames,
                &mut dropped,
                &mut stats.underruns,
                &mut stats.rate,
                &mut stats.channels,
                &mut stats.state,
                &mut stats.ring_frames,
            );
            fxpw_get_gap_stats(
                self.handle,
                &mut stats.underrun_max_shortfall,
                &mut stats.underrun_last_capture_age_frames,
                &mut stats.underrun_max_capture_age_frames,
                &mut stats.underrun_last_capture_age_ms,
                &mut stats.underrun_max_capture_age_ms,
                &mut stats.invalid_empty,
                &mut stats.invalid_corrupted,
                &mut stats.discard_stale_events,
                &mut stats.discard_stale_frames,
                &mut stats.trim_backlog_events,
                &mut stats.trim_backlog_frames,
                &mut stats.discard_before_events,
                &mut stats.discard_before_frames,
                &mut stats.ring_flush_events,
                &mut stats.ring_flush_frames,
                &mut stats.invalidate_events,
                &mut stats.consuming_skips,
            );
        }
        stats.dropped = dropped;
        stats.running = stats.state == 4; // FXPW_STATE_RUN
        stats
    }
}

impl Drop for FxpwEngine {
    fn drop(&mut self) {
        self.stop();
    }
}

impl Engine for FxpwEngine {
    fn apply_power(&mut self, on: bool) {
        if !self.handle.is_null() {
            unsafe { fxpw_set_power(self.handle, on as c_int) };
        }
    }

    fn apply_effect(&mut self, index: usize, value: f32) {
        if !self.handle.is_null() {
            unsafe { fxpw_set_effect_value(self.handle, index as c_int, value) };
        }
    }

    fn apply_eq_band(&mut self, index: usize, hz: f32, gain: f32) {
        if !self.handle.is_null()
            && let Some(freq) = self.band_freqs.get_mut(index)
        {
            unsafe { fxpw_set_eq_band(self.handle, index as c_int, hz, gain) };
            *freq = hz;
        }
    }

    fn set_output_preference(&mut self, name: &str, port: &str) -> bool {
        if self.handle.is_null() {
            return false;
        }
        let (Ok(name), Ok(port)) = (CString::new(name), CString::new(port)) else {
            return false;
        };
        unsafe { fxpw_set_output(self.handle, name.as_ptr(), port.as_ptr()) == 0 }
    }

    fn apply_output(&mut self, name: &str, port: &str, routed: bool) -> bool {
        if self.handle.is_null() || (routed && !self.set_output_preference(name, port)) {
            return false;
        }
        // Direct keeps the remembered physical output. Once the preference is
        // accepted the worker retries a failed default switch on reconnect.
        self.output_pending = unsafe { fxpw_route_default(self.handle, routed as c_int) != 0 };
        self.check_output_after =
            (!self.output_pending).then(|| Instant::now() + Duration::from_millis(750));
        true
    }

    fn output_pending(&self) -> bool {
        self.output_pending
    }

    fn band_freqs(&self) -> &[f32] {
        &self.band_freqs
    }

    fn load_preset(&mut self, path: &str) -> Option<([f32; EFFECT_COUNT], [f32; BAND_COUNT])> {
        if self.handle.is_null() {
            return None;
        }
        let wide = wide(path);
        if unsafe { fxpw_load_preset(self.handle, wide.as_ptr()) } != 0 {
            return None;
        }
        self.refresh_band_freqs();
        let mut effects = [0.0; EFFECT_COUNT];
        for (index, value) in effects.iter_mut().enumerate() {
            *value = unsafe { fxpw_get_effect_value(self.handle, index as c_int) };
        }
        let mut eq = [0.0; BAND_COUNT];
        for (index, gain) in eq.iter_mut().enumerate() {
            *gain = unsafe { fxpw_get_eq_band_boostcut(self.handle, index as c_int) };
        }
        Some((effects, eq))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use saucefx_ui::binding::UiBinding;

    #[test]
    fn native_startup_observes_cancellation_before_connecting() {
        let stop = AtomicBool::new(true);
        assert_eq!(
            FxpwEngine::start_inner(&stop).err().as_deref(),
            Some("startup cancelled")
        );
    }

    #[test]
    fn engine_start_retries_until_the_audio_stack_is_ready() {
        // The boot race: at login the audio stack lags the app and the
        // first attempts fail. The retry keeps trying within its budget
        // instead of leaving a windowless process behind.
        let attempts = RefCell::new(0u32);
        let mut sleeps: Vec<Duration> = Vec::new();
        let started = start_with_retry(
            || {
                let count = *attempts.borrow();
                *attempts.borrow_mut() = count + 1;
                if count < 2 {
                    Err("audio stack not ready".to_string())
                } else {
                    Ok(count)
                }
            },
            ENGINE_START_MAX_ATTEMPTS,
            &mut |delay| {
                sleeps.push(delay);
                false
            },
        );
        assert_eq!(*attempts.borrow(), 3, "two failures then a success");
        assert_eq!(started, Some(2));
        assert_eq!(sleeps.len(), 2, "one wait after each failed attempt");
        assert!(
            sleeps
                .iter()
                .all(|delay| *delay == ENGINE_START_RETRY_DELAY)
        );
    }

    #[test]
    fn engine_start_retry_gives_up_after_the_budget() {
        let mut attempts = 0u32;
        let mut sleeps: Vec<Duration> = Vec::new();
        let started = start_with_retry(
            || {
                attempts += 1;
                Err::<u32, String>("still down".to_string())
            },
            4,
            &mut |delay| {
                sleeps.push(delay);
                false
            },
        );
        assert!(started.is_none());
        assert_eq!(attempts, 4, "the budget caps the attempts");
        assert_eq!(
            sleeps.len(),
            3,
            "a wait between attempts, none after the final failure"
        );
    }

    #[test]
    fn engine_start_retry_aborts_when_the_wait_says_to() {
        // Quit interrupts the delay without another startup attempt.
        let attempts = std::cell::Cell::new(0u32);
        let started = start_with_retry(
            || {
                attempts.set(attempts.get() + 1);
                Err::<u32, String>("audio stack not ready".to_string())
            },
            ENGINE_START_MAX_ATTEMPTS,
            &mut |_| attempts.get() == 1,
        );
        assert!(started.is_none());
        assert_eq!(
            attempts.get(),
            1,
            "the abort fires between attempts, before the next one"
        );
    }

    fn output_entry(device: &str, description: &str, available: bool) -> OutputEntry {
        OutputEntry {
            device: device.to_string(),
            description: description.to_string(),
            port: String::new(),
            port_description: String::new(),
            available,
        }
    }

    #[test]
    fn menu_lists_only_currently_available_outputs() {
        let entries = vec![
            output_entry("alsa_output.pci-1.analog-stereo", "Built-in Audio", true),
            output_entry("alsa_output.pci-1.hdmi-stereo", "HDMI Audio", false),
            output_entry("auto_null", "Dummy Output", true),
            output_entry("auto_null.2", "Dummy Output", true),
            output_entry("auto_null_custom", "User-defined output", true),
            output_entry("bluez_output.a1_b2_c3", "Headphones", true),
        ];
        let listed = listable_outputs(&entries);
        let devices: Vec<&str> = listed.iter().map(|e| e.device.as_str()).collect();
        assert!(
            devices.contains(&"alsa_output.pci-1.analog-stereo"),
            "the connected analog output is listed: {devices:?}"
        );
        assert!(
            devices.contains(&"bluez_output.a1_b2_c3"),
            "the connected headset is listed: {devices:?}"
        );
        assert!(
            listed
                .iter()
                .find(|e| e.device == "alsa_output.pci-1.hdmi-stereo")
                .is_some_and(|e| !e.available),
            "an unplugged port is listed but flagged unavailable: {devices:?}"
        );
        assert!(
            devices.contains(&"auto_null_custom"),
            "a similarly named user sink must be selectable"
        );
        assert!(
            !devices.contains(&"auto_null.2") && !devices.contains(&"auto_null"),
            "PipeWire fallback sinks are not listed: {devices:?}"
        );
    }
    use std::process::Command;
    use std::thread;
    use std::time::{Duration, Instant};

    /// Run `attempt` until it succeeds or `timeout` elapses, returning the
    /// last result and the number of attempts made. Split out from `pactl` so
    /// the bounded retry can be tested without a live audio server.
    fn retry_on_failure<T, E>(
        timeout: Duration,
        mut attempt: impl FnMut() -> Result<T, E>,
    ) -> (Result<T, E>, usize) {
        let deadline = Instant::now() + timeout;
        let mut attempts = 0;
        loop {
            attempts += 1;
            let result = attempt();
            if result.is_ok() || Instant::now() >= deadline {
                return (result, attempts);
            }
            thread::sleep(Duration::from_millis(100));
        }
    }

    /// Run pactl against the private test server, retrying a non-zero exit.
    ///
    /// pipewire-pulse answers SET_DEFAULT_SINK with `Failure: Not supported`
    /// (PA_ERR_NOTSUPPORTED) while a fresh pactl client's metadata object has
    /// not been discovered yet, so the call races the manager registry sync.
    /// Retrying lets it land once the manager is synced, and the bounded
    /// deadline keeps a genuinely broken pactl failing the test quickly.
    fn pactl(args: &[&str]) -> String {
        let (result, attempts) = retry_on_failure(Duration::from_secs(8), || {
            let output = Command::new("pactl")
                .env("PULSE_PROP", "media.category=Manager")
                .args(args)
                .output()
                .expect("run pactl on the private test server");
            if output.status.success() {
                Ok(output.stdout)
            } else {
                Err(String::from_utf8_lossy(&output.stderr).into_owned())
            }
        });
        match result {
            Ok(stdout) => String::from_utf8(stdout).unwrap().trim().to_string(),
            Err(stderr) => {
                panic!("pactl {args:?} failed after {attempts} attempts: {stderr}");
            }
        }
    }

    #[test]
    fn retry_on_failure_stops_on_success_or_deadline() {
        let mut attempts = 0;
        let (result, count) = retry_on_failure(Duration::from_secs(1), || {
            attempts += 1;
            if attempts < 3 {
                Err("not supported")
            } else {
                Ok("ok")
            }
        });
        assert_eq!(
            (result, count),
            (Ok("ok"), 3),
            "a transient failure is retried until it succeeds"
        );

        let (result, count) =
            retry_on_failure(Duration::from_millis(0), || Err::<(), _>("still broken"));
        assert_eq!(
            (result, count),
            (Err("still broken"), 1),
            "a zero deadline stops after the first failed attempt"
        );
    }

    fn wait_for_default(expected: &str) {
        let (seen, _) = retry_on_failure(Duration::from_secs(8), || {
            let name = pactl(&["get-default-sink"]);
            if name == expected { Ok(()) } else { Err(name) }
        });
        assert_eq!(seen, Ok(()), "default did not settle on {expected}");
    }

    struct TestSink {
        module: Option<String>,
    }

    impl TestSink {
        fn create(name: &str, priority: &str) -> Self {
            let module = pactl(&[
                "load-module",
                "module-null-sink",
                &format!("sink_name={name}"),
                &format!("sink_properties=device.description={name} priority.session={priority}"),
            ]);
            Self {
                module: Some(module),
            }
        }
    }

    impl Drop for TestSink {
        fn drop(&mut self) {
            let Some(module) = &self.module else { return };
            let _ = Command::new("pactl")
                .env("PULSE_PROP", "media.category=Manager")
                .args(["unload-module", module])
                .status();
        }
    }

    #[test]
    #[ignore = "requires a private PipeWire session (packaging/native harnesses run it with --ignored)"]
    fn direct_playback_startup_restores_the_saved_engine_output() {
        assert_eq!(std::env::var("SAUCEFX_TEST_ISOLATED").as_deref(), Ok("1"));
        let _saved = TestSink::create("RestoreSavedOutput", "1000");
        let _other = TestSink::create("RestoreOtherOutput", "3000");
        pactl(&["set-default-sink", "RestoreOtherOutput"]);
        let engine = FxpwEngine::start().expect("start the engine on the private server");
        let deadline = Instant::now() + Duration::from_secs(8);
        while !engine
            .borrow()
            .outputs()
            .iter()
            .any(|output| output.device == "RestoreSavedOutput")
        {
            assert!(
                Instant::now() < deadline,
                "saved fixture output was never discovered"
            );
            thread::sleep(Duration::from_millis(50));
        }
        let mut binding = UiBinding::default();
        binding.set_engine(Rc::clone(&engine) as Rc<RefCell<dyn Engine>>);
        binding.restore_output("RestoreSavedOutput", "", false);
        let restored = engine.borrow().output_state();
        wait_for_default("RestoreSavedOutput");
        engine.borrow_mut().stop();
        assert_eq!(
            restored,
            ("RestoreSavedOutput".to_string(), String::new(), false)
        );
        wait_for_default("RestoreSavedOutput");
    }

    #[test]
    #[ignore = "requires a private PipeWire session (packaging/native harnesses run it with --ignored)"]
    fn engine_reconnects_after_pulse_restart() {
        assert_eq!(std::env::var("SAUCEFX_TEST_ISOLATED").as_deref(), Ok("1"));
        let mut original = TestSink::create("RestartPhysicalOutput", "3000");
        let engine = FxpwEngine::start().expect("start engine");
        // Route the default through SauceFX (the same call the UI makes).
        assert!(engine.borrow_mut().apply_output("", "", true));
        wait_for_default("SauceFX");

        // Restart only the pulse server (helper written by the harness).
        let restart = std::env::var("SAUCEFX_TEST_RESTART_PULSE")
            .expect("harness sets SAUCEFX_TEST_RESTART_PULSE");
        // Module IDs belong to one Pulse server. The replacement can reuse
        // this ID for a different sink, even if the helper fails partway.
        original.module = None;
        let status = std::process::Command::new("sh")
            .arg("-c")
            .arg(&restart)
            .status()
            .expect("restart pipewire-pulse");
        assert!(status.success());

        // The restart drops every pulse module, including the test's own
        // physical sink; recreate it so the engine has a real output to list
        // again (the SauceFX sink is the engine's own to respawn).
        let _saved = TestSink::create("RestartPhysicalOutput", "3000");

        let deadline = Instant::now() + Duration::from_secs(30);
        loop {
            let connected = engine.borrow().connected();
            let modules = pactl(&["list", "short", "modules"]);
            let sinks = modules
                .lines()
                .filter(|l| l.contains("module-null-sink") && l.contains("sink_name=SauceFX "))
                .count();
            let default_sink = pactl(&["get-default-sink"]);
            let outputs = engine.borrow().outputs();
            if connected
                && sinks == 1
                && default_sink == "SauceFX"
                && outputs.iter().any(|o| o.device == "RestartPhysicalOutput")
            {
                break;
            }
            assert!(
                Instant::now() < deadline,
                "no recovery after pulse restart: connected={connected} sinks={sinks} default={default_sink} routed={:?} outputs={:?}",
                engine.borrow().output_state().2,
                outputs
                    .iter()
                    .map(|o| (o.device.clone(), o.available))
                    .collect::<Vec<_>>()
            );
            thread::sleep(Duration::from_millis(200));
        }
        engine.borrow_mut().stop();
        assert_eq!(
            pactl(&["get-default-sink"]),
            "RestartPhysicalOutput",
            "stop restores the saved physical device"
        );
    }

    #[test]
    fn stats_without_a_handle_reports_zero_gap_counters() {
        let engine = FxpwEngine {
            handle: std::ptr::null_mut(),
            band_freqs: Vec::new(),
            output_pending: false,
            check_output_after: None,
        };
        let stats = engine.stats();
        assert!(!stats.running);
        assert_eq!(stats, GapStats::default());
    }
}
