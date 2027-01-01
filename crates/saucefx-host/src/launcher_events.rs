//! A headless login sleeps on the two launcher directories and the termination
//! event. Once a window exists the same descriptors can wake Slint directly.
//! The marker files and lock still decide who should handle each command.
use std::cell::RefCell;
use std::io;
use std::mem::MaybeUninit;
use std::ops::ControlFlow;
use std::os::fd::OwnedFd;
use std::path::Path;
use std::rc::Rc;
use std::sync::OnceLock;
use std::time::Duration;

use async_io::Async;
use rustix::event::{EventfdFlags, PollFd, PollFlags, Timespec, eventfd, poll};
use rustix::fs::inotify::{self, CreateFlags, ReadFlags, WatchFlags};
use slint::{Timer, TimerMode};

pub const FALLBACK: Duration = Duration::from_millis(200);
static SHUTDOWN: OnceLock<OwnedFd> = OnceLock::new();

pub fn prepare_shutdown() {
    if let Ok(fd) = eventfd(0, EventfdFlags::CLOEXEC | EventfdFlags::NONBLOCK) {
        let _ = SHUTDOWN.set(fd);
    }
}

/// Called in a signal handler. The descriptor has process lifetime. A full
/// eventfd is already readable, and the atomic shutdown flag stays set.
pub fn signal_shutdown() {
    if let Some(fd) = SHUTDOWN.get() {
        let _ = rustix::io::write(fd, &1u64.to_ne_bytes());
    }
}

pub struct LauncherEvents {
    markers: OwnedFd,
    shutdown: &'static OwnedFd,
    local: bool,
}

// Inotify cannot report changes made by another client of a network mount.
// Prefer fast polling on unknown filesystems, even if add_watch succeeded.
fn local_directory(path: &Path) -> bool {
    rustix::fs::statfs(path).is_ok_and(|fs| {
        matches!(
            fs.f_type,
            libc::TMPFS_MAGIC
                | libc::EXT4_SUPER_MAGIC
                | libc::BTRFS_SUPER_MAGIC
                | libc::XFS_SUPER_MAGIC
                | libc::F2FS_SUPER_MAGIC
        )
    })
}

fn watch(requests: &Path, state: &Path) -> io::Result<OwnedFd> {
    let fd = inotify::init(CreateFlags::NONBLOCK | CreateFlags::CLOEXEC)?;
    // Older launchers create a file. Current launchers rename one in place.
    let flags = WatchFlags::CREATE | WatchFlags::MOVED_TO | WatchFlags::MOVE_SELF;
    inotify::add_watch(&fd, requests, flags)?;
    if requests != state {
        inotify::add_watch(&fd, state, flags)?;
    }
    Ok(fd)
}

/// Consume a single batch. Ignore temporary files and our own autosaves.
/// An overflow needs a full marker check, a lost watch needs polling.
fn read_batch(fd: &OwnedFd) -> io::Result<bool> {
    let mut buf = [MaybeUninit::uninit(); 4096];
    let mut reader = inotify::Reader::new(fd, &mut buf);
    let mut requested = false;
    loop {
        let event = reader.next()?;
        if event
            .events()
            .intersects(ReadFlags::IGNORED | ReadFlags::MOVE_SELF | ReadFlags::UNMOUNT)
        {
            return Err(io::Error::other("launcher directory changed"));
        }
        requested |= event.events().contains(ReadFlags::QUEUE_OVERFLOW)
            || event
                .file_name()
                .is_some_and(|name| matches!(name.to_bytes(), b"show.request" | b"quit.request"));
        if reader.is_buffer_empty() {
            return Ok(requested);
        }
    }
}

impl LauncherEvents {
    pub fn new(requests: &Path, state: &Path) -> Option<Self> {
        Some(Self {
            markers: watch(requests, state).ok()?,
            shutdown: SHUTDOWN.get()?,
            local: local_directory(requests) && (requests == state || local_directory(state)),
        })
    }

    /// No async executor or display thread is needed for a background login.
    pub fn wait(&self, pending: bool) -> io::Result<()> {
        let mut fds = [
            PollFd::new(&self.markers, PollFlags::IN),
            PollFd::new(self.shutdown, PollFlags::IN),
        ];
        // A healthy login has no edits or device list to refresh. Leave a
        // slow safety check while Open, Quit and signals wake poll directly.
        let timeout = Timespec {
            tv_sec: if self.local && !pending { 60 } else { 1 },
            tv_nsec: 0,
        };
        match poll(&mut fds, Some(&timeout)) {
            Ok(0) | Err(rustix::io::Errno::INTR) => Ok(()),
            Ok(_) if fds[1].revents().contains(PollFlags::IN) => Ok(()),
            Ok(_) => read_batch(&self.markers).map(|_| ()),
            Err(error) => Err(error.into()),
        }
    }

    /// Fall back to the original short interval if watches, the reactor or
    /// event-loop integration are unavailable. Retain a slow periodic tick
    /// for device refresh, autosave and filesystems that miss notifications.
    pub fn start_timer(
        events: Option<Self>,
        tick: impl FnMut() -> ControlFlow<()> + 'static,
    ) -> Rc<Timer> {
        let timer = Rc::new(Timer::default());
        let tick = Rc::new(RefCell::new(tick));
        let on_event = Rc::downgrade(&tick);
        let weak = Rc::downgrade(&timer);
        timer.start(TimerMode::Repeated, FALLBACK, move || {
            if tick.borrow_mut()().is_break()
                && let Some(timer) = weak.upgrade()
            {
                timer.stop();
            }
        });
        let Some(events) = events else { return timer };
        // async-io 2.6 can panic while creating its first poller or helper
        // thread. Keep the polling timer if those resources are exhausted.
        let Ok(Ok((markers, shutdown))) = std::panic::catch_unwind(|| -> io::Result<_> {
            Ok((Async::new(events.markers)?, Async::new(events.shutdown)?))
        }) else {
            return timer;
        };
        let weak = Rc::downgrade(&timer);
        if slint::spawn_local(async move {
            // A launcher can publish a request during the preset scan before
            // watch registration. Check once as soon as the event loop runs.
            // Quitting any earlier would miss a headless login's first loop.
            let mut requested = true;
            loop {
                if requested {
                    let Some(tick) = on_event.upgrade() else {
                        break;
                    };
                    if tick.borrow_mut()().is_break() {
                        if let Some(timer) = weak.upgrade() {
                            timer.stop();
                        }
                        break;
                    }
                }
                let event = futures_lite::future::or(
                    async { shutdown.readable().await.map(|()| true) },
                    markers.read_with(read_batch),
                )
                .await;
                match event {
                    Ok(command) => requested = command,
                    Err(_) => {
                        if let Some(timer) = weak.upgrade() {
                            timer.set_interval(FALLBACK);
                        }
                        break;
                    }
                }
            }
        })
        .is_ok()
        {
            timer.set_interval(crate::OUTPUT_INTERVAL);
        }
        timer
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::single_instance::{show_request_file, write_show_request};

    #[test]
    fn events_cover_both_marker_locations_and_lost_watches_fall_back() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path().join("state");
        std::fs::create_dir(&state).unwrap();
        let fd = watch(tmp.path(), &state).unwrap();
        for dir in [tmp.path(), state.as_path()] {
            assert_eq!(
                read_batch(&fd).unwrap_err().kind(),
                io::ErrorKind::WouldBlock
            );
            std::fs::write(dir.join("settings.txt"), b"test").unwrap();
            assert!(!read_batch(&fd).unwrap());
            write_show_request(dir).unwrap();
            assert!(read_batch(&fd).unwrap());
            assert!(show_request_file(dir).exists());
            std::fs::remove_file(show_request_file(dir)).unwrap();
            std::fs::write(dir.join("quit.request"), b"quit").unwrap();
            assert!(read_batch(&fd).unwrap());
        }
        std::fs::rename(&state, tmp.path().join("moved")).unwrap();
        assert_eq!(read_batch(&fd).unwrap_err().kind(), io::ErrorKind::Other);
        assert!(watch(tmp.path(), &state).is_err());
    }

    #[test]
    fn removing_a_watched_directory_requires_the_polling_fallback() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path().join("state");
        std::fs::create_dir(&state).unwrap();
        let fd = watch(&state, &state).unwrap();
        std::fs::remove_dir(&state).unwrap();
        assert_eq!(read_batch(&fd).unwrap_err().kind(), io::ErrorKind::Other);
    }
}
