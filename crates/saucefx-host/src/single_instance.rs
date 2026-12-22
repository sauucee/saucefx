//! Single-instance coordination, mirroring Main.cpp: the first instance
//! holds an flock on `<state>/app.lock` for its lifetime; a second launch
//! drops a `show.request` marker (so the hidden first instance brings its
//! window back) and exits without starting a second engine — silently when
//! launched via --autostart.

use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

/// Try the process lock, optionally waiting for the previous version to exit.
/// Restarted processes do not start an audio engine until this succeeds.
pub fn acquire(file: &std::fs::File, wait: Duration) -> std::io::Result<bool> {
    use std::os::fd::AsRawFd;
    let deadline = Instant::now() + wait;
    loop {
        if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } == 0 {
            return Ok(true);
        }
        let error = std::io::Error::last_os_error();
        if error.kind() != std::io::ErrorKind::WouldBlock {
            return Err(error);
        }
        if Instant::now() >= deadline {
            return Ok(false);
        }
        std::thread::sleep(Duration::from_millis(50));
    }
}

/// The process lock (`app.lock` in the state directory).
pub fn lock_file(state_dir: &Path) -> PathBuf {
    state_dir.join("app.lock")
}

/// Release the process lock while keeping the file handle open, so a
/// restarting instance can let its replacement start without exiting
/// (issue #41). flock lives on the open file description: unlocking the
/// same descriptor frees the lock for the next acquirer. Unlocking never
/// blocks; a failure here is not recoverable, and the replacement's
/// bounded lock wait (15 s) covers it.
pub fn release(file: &std::fs::File) {
    use std::os::fd::AsRawFd;
    unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_UN) };
}

/// Quit is a separate command: closing the in-app X still hides the window.
pub fn quit_request_file(state_dir: &Path) -> PathBuf {
    state_dir.join("quit.request")
}

pub fn write_quit_request(state_dir: &Path) -> std::io::Result<()> {
    std::fs::write(quit_request_file(state_dir), b"quit\n")
}

pub fn consume_quit_request(state_dir: &Path) -> bool {
    std::fs::remove_file(quit_request_file(state_dir)).is_ok()
}

/// The second-launch marker (`show.request`).
pub fn show_request_file(state_dir: &Path) -> PathBuf {
    state_dir.join("show.request")
}

/// A second launch asks the hidden first instance to come back.
pub fn write_show_request(state_dir: &Path) -> bool {
    std::fs::write(show_request_file(state_dir), "show\n").is_ok()
}

/// The first instance consumes a pending marker: true when one existed
/// (and was deleted), false otherwise.
pub fn consume_show_request(state_dir: &Path) -> bool {
    let file = show_request_file(state_dir);
    if !file.exists() {
        return false;
    }
    std::fs::remove_file(file).is_ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lock_file_lives_in_the_state_dir() {
        assert_eq!(lock_file(Path::new("/s")), PathBuf::from("/s/app.lock"));
    }

    #[test]
    fn show_request_file_lives_in_the_state_dir() {
        assert_eq!(
            show_request_file(Path::new("/s")),
            PathBuf::from("/s/show.request")
        );
    }

    #[test]
    fn write_show_request_drops_the_marker() {
        let dir = std::env::temp_dir().join("saucefx-si-write");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        assert!(write_show_request(&dir), "the marker is written");
        let text = std::fs::read_to_string(show_request_file(&dir)).unwrap();
        assert_eq!(text, "show\n", "the marker carries the show request");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn consume_show_request_deletes_and_reports() {
        let dir = std::env::temp_dir().join("saucefx-si-consume");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        assert!(
            !consume_show_request(&dir),
            "an absent marker consumes to false"
        );
        assert!(write_show_request(&dir));
        assert!(
            consume_show_request(&dir),
            "a present marker consumes to true"
        );
        assert!(
            !show_request_file(&dir).exists(),
            "the marker is deleted after consuming"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn release_frees_the_lock_for_the_next_descriptor() {
        // The restart handshake (issue #41): the old instance releases the
        // lock while staying alive, and the replacement — a fresh descriptor
        // to the same path — acquires it immediately afterwards.
        let dir = std::env::temp_dir().join("saucefx-si-release");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let open = || {
            std::fs::OpenOptions::new()
                .read(true)
                .write(true)
                .create(true)
                .truncate(false)
                .open(lock_file(&dir))
                .unwrap()
        };
        let old = open();
        assert!(
            acquire(&old, Duration::ZERO).unwrap(),
            "the old instance holds it"
        );
        release(&old);
        let replacement = open();
        assert!(
            acquire(&replacement, Duration::ZERO).unwrap(),
            "release frees the lock for the replacement's descriptor"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }
}
