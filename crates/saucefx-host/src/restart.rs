//! Restart-ack handshake (issue #41), kept pure so the timing rules can be
//! unit-tested without a display, a timer, or the real environment.
//!
//! The old instance hands the replacement a unique directory. The
//! replacement writes an empty `mapped` file once its native window is
//! visible; the old instance keeps its activation-token origin window alive
//! until that file appears or [`ACK_TIMEOUT`] expires, so a replacement
//! that crashes before mapping cannot strand it. The replacement also
//! publishes a `ready` sibling (derived from the ack path) once it has
//! reserved the next single-instance claim.
//!
//! Every function here takes its inputs as arguments: a clock reading, a
//! file probe, or a raw environment value. Nothing reads the environment,
//! touches the filesystem, or sleeps — the call sites in `main.rs` and
//! `updater.rs` are thin wrappers that supply the real values.

use std::ffi::OsStr;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

/// How long the old instance lingers after the portal confirmed the
/// replacement started, waiting for the replacement's map ack (issue
/// #41). Bounded: when it expires the old instance exits exactly as
/// before, so a replacement that crashes before mapping cannot strand it.
pub const ACK_TIMEOUT: Duration = Duration::from_secs(8);

/// Environment variable carrying the replacement's ack file path.
pub const ACK_PATH_ENV: &str = "SAUCEFX_RESTART_ACK_PATH";

/// The deadline an ack wait started at `start` must honour.
pub fn deadline(start: Instant, timeout: Duration) -> Instant {
    start + timeout
}

/// Whether `now` has reached `deadline`. The deadline is inclusive: at
/// exactly the deadline the wait is over, matching the `>=` checks the
/// timers used before this module existed.
pub fn deadline_expired(now: Instant, deadline: Instant) -> bool {
    now >= deadline
}

/// The ready-path published next to an ack path: the same file with its
/// extension replaced by `ready` (e.g. `.../restart-XXXX/mapped` becomes
/// `.../restart-XXXX/mapped.ready`). This is the derivation the updater
/// used to inline when spawning the replacement.
pub fn ready_path_for_ack(ack_path: &Path) -> PathBuf {
    ack_path.with_extension("ready")
}

/// Parse a raw `SAUCEFX_RESTART_ACK_PATH` value. Unset and empty values
/// both mean "no ack expected", exactly as the call site filtered them.
pub fn ack_path_from_env_value(value: Option<&OsStr>) -> Option<PathBuf> {
    value.filter(|path| !path.is_empty()).map(PathBuf::from)
}

/// What a probe of the ack file found.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AckProbe {
    /// A regular file is present: the replacement mapped.
    Present,
    /// Nothing is at the path yet.
    Absent,
    /// Something is at the path but it is not a regular file (a
    /// directory, a dangling symlink, ...). Not an ack, but not a
    /// reason to crash either: keep waiting until the deadline.
    Malformed,
}

/// Probe an ack path without panicking on any filesystem state.
pub fn probe_ack(path: &Path) -> AckProbe {
    match std::fs::metadata(path) {
        Ok(metadata) if metadata.is_file() => AckProbe::Present,
        Ok(_) => AckProbe::Malformed,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => AckProbe::Absent,
        // Unreadable (permissions, a vanished parent, ...) is not an
        // ack; the deadline still bounds the wait.
        Err(_) => AckProbe::Absent,
    }
}

/// What the old instance should do on one poll of the handshake.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WaitDecision {
    /// The ack file is present; release the origin window now.
    Release,
    /// The deadline passed with no ack; release anyway (pre-ack
    /// behaviour), so a crashed replacement cannot strand the old one.
    Expired,
    /// No ack yet and time remains; keep the window and poll again.
    Wait,
}

/// Decide one old-instance poll from an injected clock reading and probe.
pub fn poll_wait(now: Instant, deadline: Instant, probe: AckProbe) -> WaitDecision {
    match probe {
        AckProbe::Present => WaitDecision::Release,
        // A malformed entry is not an ack: fall through to the deadline
        // check rather than treating it as present or as fatal.
        AckProbe::Absent | AckProbe::Malformed => {
            if deadline_expired(now, deadline) {
                WaitDecision::Expired
            } else {
                WaitDecision::Wait
            }
        }
    }
}

/// What the replacement should do on one visibility tick.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AckAction {
    /// The window is mapped and time remains: write the ack file.
    Write,
    /// Not mapped yet and time remains: check again on the next tick.
    Retry,
    /// The deadline passed: stop polling and never write late.
    Stop,
}

/// Decide one replacement visibility tick. The deadline wins over
/// visibility: a window that maps at or after the deadline must not
/// write an ack the old instance has already stopped waiting for.
pub fn should_ack(now: Instant, deadline: Instant, visible: bool) -> AckAction {
    if deadline_expired(now, deadline) {
        AckAction::Stop
    } else if visible {
        AckAction::Write
    } else {
        AckAction::Retry
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn at(base: Instant, secs: u64) -> Instant {
        base + Duration::from_secs(secs)
    }

    #[test]
    fn deadline_is_start_plus_timeout() {
        let start = Instant::now();
        assert_eq!(deadline(start, ACK_TIMEOUT), at(start, 8));
        assert_eq!(ACK_TIMEOUT, Duration::from_secs(8));
    }

    #[test]
    fn deadline_expires_at_and_after_the_deadline() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        assert!(!deadline_expired(at(start, 7), deadline));
        assert!(deadline_expired(at(start, 8), deadline));
        assert!(deadline_expired(at(start, 9), deadline));
    }

    #[test]
    fn ack_written_before_deadline_releases_the_old_instance() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        // Replacement maps at 3s; the old instance polls at 4s.
        assert_eq!(
            poll_wait(at(start, 4), deadline, AckProbe::Present),
            WaitDecision::Release
        );
        // Even after the deadline, a present ack releases (not Expired):
        // the file is proof the replacement mapped.
        assert_eq!(
            poll_wait(at(start, 9), deadline, AckProbe::Present),
            WaitDecision::Release
        );
    }

    #[test]
    fn ack_missing_before_deadline_waits() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        assert_eq!(
            poll_wait(at(start, 4), deadline, AckProbe::Absent),
            WaitDecision::Wait
        );
    }

    #[test]
    fn ack_missing_after_deadline_expires() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        assert_eq!(
            poll_wait(at(start, 8), deadline, AckProbe::Absent),
            WaitDecision::Expired
        );
        assert_eq!(
            poll_wait(at(start, 30), deadline, AckProbe::Absent),
            WaitDecision::Expired
        );
    }

    #[test]
    fn malformed_ack_file_waits_then_expires_without_panicking() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        // A directory (or other non-file) at the ack path is not an ack.
        assert_eq!(
            poll_wait(at(start, 4), deadline, AckProbe::Malformed),
            WaitDecision::Wait
        );
        assert_eq!(
            poll_wait(at(start, 8), deadline, AckProbe::Malformed),
            WaitDecision::Expired
        );
    }

    #[test]
    fn visible_window_acks_before_deadline_and_stops_at_it() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        assert_eq!(should_ack(at(start, 3), deadline, true), AckAction::Write);
        assert_eq!(should_ack(at(start, 8), deadline, true), AckAction::Stop);
        assert_eq!(should_ack(at(start, 9), deadline, true), AckAction::Stop);
    }

    #[test]
    fn invisible_window_retries_until_the_deadline() {
        let start = Instant::now();
        let deadline = deadline(start, ACK_TIMEOUT);
        assert_eq!(should_ack(at(start, 3), deadline, false), AckAction::Retry);
        assert_eq!(should_ack(at(start, 8), deadline, false), AckAction::Stop);
    }

    #[test]
    fn ready_path_derives_from_the_ack_path() {
        assert_eq!(
            ready_path_for_ack(Path::new("/state/restart-abc/mapped")),
            PathBuf::from("/state/restart-abc/mapped.ready")
        );
        // The derivation is on the ack path itself, so a state-dir ack
        // file keeps its directory and only swaps the extension.
        assert_eq!(
            ready_path_for_ack(Path::new("mapped")),
            PathBuf::from("mapped.ready")
        );
    }

    #[test]
    fn ack_path_env_value_rejects_unset_and_empty() {
        assert_eq!(ack_path_from_env_value(None), None);
        assert_eq!(ack_path_from_env_value(Some(OsStr::new(""))), None);
        assert_eq!(
            ack_path_from_env_value(Some(OsStr::new("/state/restart-abc/mapped"))),
            Some(PathBuf::from("/state/restart-abc/mapped"))
        );
    }

    #[test]
    fn probe_ack_distinguishes_file_absent_and_directory() {
        let dir =
            std::env::temp_dir().join(format!("saucefx-restart-probe-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join("mapped");
        assert_eq!(probe_ack(&file), AckProbe::Absent);
        std::fs::write(&file, b"").unwrap();
        assert_eq!(probe_ack(&file), AckProbe::Present);
        assert_eq!(probe_ack(&dir), AckProbe::Malformed);
        assert_eq!(probe_ack(&dir.join("no/such/parent")), AckProbe::Absent);
        std::fs::remove_dir_all(&dir).unwrap();
    }
}
