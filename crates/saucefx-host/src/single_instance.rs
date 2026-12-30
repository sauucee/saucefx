//! Flatpak and native launches share a login session, but use different
//! XDG state directories. Keep control messages with the runtime lock and
//! retain the old state lock for upgrades from earlier versions.

use std::cell::Cell;
use std::fs::{self, File};
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

pub struct Instance {
    pub requests: PathBuf,
    markers: RequestPaths,
    legacy_markers: Option<RequestPaths>,
    session_lock: File,
    legacy_lock: Option<File>,
    active: Cell<bool>,
    retired_via_profile: Cell<bool>,
    quitting: Cell<bool>,
    window_failed: Cell<bool>,
}

// These paths are checked on every launcher tick for the owner's lifetime.
struct RequestPaths {
    show: PathBuf,
    quit: PathBuf,
}

impl RequestPaths {
    fn new(dir: &Path) -> Self {
        Self {
            show: show_request_file(dir),
            quit: quit_request_file(dir),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Request<'a> {
    Show,
    /// Older versions only provide --restart-wait. The new handshake also
    /// supplies a private path where the replacement confirms its claim.
    Restart(Option<&'a Path>),
    Quit,
    Autostart,
}

fn open_lock(dir: &Path) -> io::Result<File> {
    open_lock_path(&lock_file(dir))
}

fn open_lock_path(path: &Path) -> io::Result<File> {
    let lock = File::options()
        .read(true)
        .write(true)
        .create(true)
        .truncate(false)
        .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_NOCTTY)
        .open(path)?;
    if !lock.metadata()?.is_file() {
        return Err(io::Error::other("instance lock must be a regular file"));
    }
    Ok(lock)
}

// Linux open-file-description locks are independent of the existing flock.
// Nothing is written to the profile, and a crashed launcher cannot leave a
// stale window failure or a takeover request behind. Byte 0 is the login's
// first window (read = pending, write = failed). A prepared peer reserves
// byte 1 for takeover. A write lock asks the owner to retire. A read lock
// reserves a second path to the same profile without signalling an owner.
// An updater reserves both paths for reading: its own handshake, not the
// presence of a lock, tells the running app when to retire.
const FIRST_WINDOW: libc::off_t = 0;
const PEER_READY: libc::off_t = 1;

fn window_lock(file: &File, byte: libc::off_t, set: Option<i32>) -> io::Result<i32> {
    // SAFETY: zero is a valid initial value for all fields, including l_pid
    // as required for OFD locks. fcntl uses the pointer only during the call.
    let mut lock: libc::flock = unsafe { std::mem::zeroed() };
    lock.l_type = set.unwrap_or(libc::F_WRLCK) as _;
    lock.l_whence = libc::SEEK_SET as _;
    lock.l_start = byte;
    lock.l_len = 1;
    let op = if set.is_some() {
        libc::F_OFD_SETLK
    } else {
        libc::F_OFD_GETLK
    };
    if unsafe { libc::fcntl(file.as_raw_fd(), op, &mut lock) } == -1 {
        return Err(io::Error::last_os_error());
    }
    Ok(lock.l_type.into())
}

fn login_window_failed(file: &File) -> bool {
    let deadline = Instant::now() + Duration::from_secs(2);
    loop {
        match window_lock(file, FIRST_WINDOW, None) {
            Ok(libc::F_WRLCK) => return true,
            Ok(libc::F_RDLCK) if Instant::now() < deadline => {
                std::thread::sleep(Duration::from_millis(20));
            }
            // A working window, an old build, or an unsupported filesystem
            // needs only the ordinary Open marker.
            _ => return false,
        }
    }
}

fn peer_ready(file: &File) -> bool {
    matches!(window_lock(file, PEER_READY, None), Ok(libc::F_WRLCK))
}

fn recovery_reserved(file: &File) -> bool {
    matches!(
        window_lock(file, PEER_READY, None),
        Ok(libc::F_WRLCK | libc::F_RDLCK)
    )
}

// A desktop with a different XDG_RUNTIME_DIR can only see the profile
// lock. Honour its reservation during the gap after the login releases
// flock. GETLK ignores the querying descriptor's own OFD locks.
fn claim_owner_lock(file: &File) -> io::Result<bool> {
    if !acquire(file, Duration::ZERO)? {
        return Ok(false);
    }
    if recovery_reserved(file) {
        release(file);
        return Ok(false);
    }
    Ok(true)
}

fn lock_directory(dir: &Path) -> io::Result<File> {
    let gate = File::open(dir)?;
    if !acquire(&gate, Duration::from_secs(2))? {
        return Err(io::Error::new(
            io::ErrorKind::TimedOut,
            "another launch is busy",
        ));
    }
    Ok(gate)
}

impl Instance {
    /// Serialize claiming the lock and clearing stale requests with delivery
    /// by other launchers. Never hold this short lock while waiting for an
    /// updater handoff, or an intervening Quit could be stranded.
    pub fn claim(
        state: &Path,
        runtime: Option<&Path>,
        request: Request<'_>,
        wait: Duration,
    ) -> io::Result<Option<Self>> {
        Self::claim_inner(
            state,
            runtime,
            request,
            wait,
            None::<fn() -> io::Result<()>>,
        )
    }

    pub fn open(
        state: &Path,
        runtime: Option<&Path>,
        prepare: impl FnOnce() -> io::Result<()>,
    ) -> io::Result<Option<Self>> {
        Self::claim_inner(state, runtime, Request::Show, Duration::ZERO, Some(prepare))
    }

    fn claim_inner(
        state: &Path,
        runtime: Option<&Path>,
        request: Request<'_>,
        wait: Duration,
        mut prepare: Option<impl FnOnce() -> io::Result<()>>,
    ) -> io::Result<Option<Self>> {
        let requests = runtime
            .filter(|p| p.is_absolute())
            .map(|p| p.join("app/io.github.sauucee.SauceFX"))
            .unwrap_or_else(|| state.to_owned());
        fs::DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(&requests)?;
        let gate = File::open(&requests)?;
        let session_lock = open_lock(&requests)?;
        let handoff = open_lock_path(&requests.join("restart.lock"))?;
        // Confirm access to both locks before reporting a ready replacement.
        // Keep the legacy descriptor for the entire reservation. Normal
        // Open/Quit launches can still delegate without touching this profile.
        let mut legacy_lock = if requests != state && matches!(request, Request::Restart(_)) {
            fs::create_dir_all(state)?;
            Some(open_lock(state)?)
        } else {
            None
        };
        let mut reserved = false;
        let mut deadline = Instant::now() + wait;
        loop {
            if !acquire(&gate, Duration::from_secs(2))? {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "another launch is busy",
                ));
            }
            // Only the replacement may cross the brief interval between the
            // old owner's unlock and the new owner's claim. Keep routing
            // concurrent Open/Quit commands to the shared request files.
            let can_claim = reserved || acquire(&handoff, Duration::ZERO)?;
            if let Request::Restart(ready) = request {
                if !can_claim {
                    return Ok(None);
                }
                if !reserved {
                    // A launcher missing XDG_RUNTIME_DIR, or running with
                    // another one, only sees the profile. Reserve that path
                    // before reporting readiness, under the same gate as a
                    // desktop taking over a login. GETLK ignores our locks.
                    let _profile_gate = legacy_lock
                        .as_ref()
                        .map(|_| lock_directory(state))
                        .transpose()?;
                    if recovery_reserved(&session_lock)
                        || legacy_lock.as_ref().is_some_and(recovery_reserved)
                    {
                        return Ok(None);
                    }
                    window_lock(&session_lock, PEER_READY, Some(libc::F_RDLCK))?;
                    if let Some(file) = &legacy_lock {
                        window_lock(file, PEER_READY, Some(libc::F_RDLCK))?;
                    }
                }
                if let Some(path) = ready {
                    // The old app owns the temporary parent directory. On a
                    // cancelled or failed Spawn it removes that directory.
                    if !reserved {
                        match File::create_new(path) {
                            Ok(_) => (),
                            Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(None),
                            Err(e) => return Err(e),
                        }
                    } else if !path.is_file() {
                        return Ok(None);
                    }
                }
                reserved = true;
            }
            let mut target = requests.as_path();
            if can_claim && claim_owner_lock(&session_lock)? {
                if request == Request::Quit && requests == state {
                    return Ok(None);
                }
                fs::create_dir_all(state)?;
                if requests != state && legacy_lock.is_none() {
                    legacy_lock = Some(open_lock(state)?);
                }
                if legacy_lock
                    .as_ref()
                    .map(claim_owner_lock)
                    .transpose()?
                    .unwrap_or(true)
                {
                    if request == Request::Quit {
                        return Ok(None);
                    }
                    let owner = Self {
                        markers: RequestPaths::new(&requests),
                        legacy_markers: legacy_lock.as_ref().map(|_| RequestPaths::new(state)),
                        requests,
                        session_lock,
                        legacy_lock,
                        active: Cell::new(true),
                        retired_via_profile: Cell::new(false),
                        quitting: Cell::new(false),
                        window_failed: Cell::new(false),
                    };
                    if request == Request::Autostart {
                        let _ = window_lock(&owner.session_lock, FIRST_WINDOW, Some(libc::F_RDLCK));
                        if let Some(file) = &owner.legacy_lock {
                            let _ = window_lock(file, FIRST_WINDOW, Some(libc::F_RDLCK));
                        }
                    } else if reserved {
                        window_lock(&owner.session_lock, PEER_READY, Some(libc::F_UNLCK))?;
                        if let Some(file) = &owner.legacy_lock {
                            let _ = window_lock(file, PEER_READY, Some(libc::F_UNLCK));
                        }
                    }
                    let quit = owner.consume_quit();
                    owner.consume_show();
                    if reserved && quit {
                        return Ok(None);
                    }
                    return Ok(Some(owner));
                }
                release(&session_lock);
                target = state;
            }
            if can_claim && let Some(prepare) = prepare.take() {
                // The shared runtime normally identifies the owner. If the
                // desktop and login have different runtime environments, the
                // profile lock is the only common channel for Open and Quit.
                let via_profile = target != requests;
                let login = if via_profile {
                    legacy_lock
                        .as_ref()
                        .expect("profile lock is held by the login")
                } else {
                    &session_lock
                };
                write_show_request(target)?;
                release(&handoff);
                release(&gate);
                if !login_window_failed(login) {
                    return Ok(None);
                }
                // The old process still owns audio throughout the display
                // check. A bad DISPLAY or another pending update leaves it so.
                prepare()?;
                if !acquire(&gate, Duration::from_secs(2))? || !acquire(&handoff, Duration::ZERO)? {
                    return Ok(None);
                }
                let _profile_gate = if requests != state {
                    fs::create_dir_all(state)?;
                    Some(lock_directory(state)?)
                } else {
                    None
                };
                if window_lock(login, FIRST_WINDOW, None)? != libc::F_WRLCK
                    || recovery_reserved(login)
                {
                    return Ok(None);
                }
                let mut other_profile = None;
                if via_profile {
                    // Don't retire the login if another package claimed the
                    // desktop's runtime while we prepared its window.
                    if !claim_owner_lock(&session_lock)? {
                        return Ok(None);
                    }
                    // Until this reservation live commands went to the profile.
                    consume_quit_request(&requests);
                } else if requests != state {
                    let file = open_lock(state)?;
                    if recovery_reserved(&file) {
                        return Ok(None);
                    }
                    if claim_owner_lock(&file)? {
                        // This package's idle profile may have stale markers.
                        // A live Quit goes through the shared runtime lock.
                        consume_quit_request(state);
                    } else if window_lock(&file, FIRST_WINDOW, None)? != libc::F_WRLCK {
                        return Err(io::Error::other("another instance owns this profile"));
                    } else {
                        // A simultaneous Open via this profile must defer to
                        // our existing reservation on the shared runtime.
                        window_lock(&file, PEER_READY, Some(libc::F_RDLCK))?;
                    }
                    other_profile = Some(file);
                }
                window_lock(login, PEER_READY, Some(libc::F_WRLCK))?;
                if let Some(file) = other_profile {
                    legacy_lock = Some(file);
                }
                // The login may have consumed the original Open. Wake its
                // directory watch now that the lock confirms we're ready.
                // Its one-second timeout covers a failed notification.
                let _ = write_show_request(target);
                reserved = true;
                deadline = Instant::now() + Duration::from_secs(10);
            }
            if Instant::now() >= deadline {
                match request {
                    Request::Quit => write_quit_request(target)?,
                    Request::Show if reserved => {
                        return Err(io::Error::new(
                            io::ErrorKind::TimedOut,
                            "login did not retire",
                        ));
                    }
                    Request::Show => write_show_request(target)?,
                    Request::Restart(Some(path)) => {
                        let _ = fs::remove_file(path);
                    }
                    Request::Restart(None) | Request::Autostart => (),
                }
                return Ok(None);
            }
            release(&gate);
            std::thread::sleep(Duration::from_millis(50));
        }
    }

    pub fn active(&self) -> bool {
        self.active.get()
    }

    pub fn quitting(&self) -> bool {
        self.quitting.get()
    }

    pub fn first_window_result(&self, opened: bool) {
        let state = if opened { libc::F_UNLCK } else { libc::F_WRLCK };
        if let Some(file) = &self.legacy_lock {
            let _ = window_lock(file, FIRST_WINDOW, Some(state));
        }
        let advertised = window_lock(&self.session_lock, FIRST_WINDOW, Some(state)).is_ok();
        self.window_failed.set(!opened && advertised);
    }

    pub fn handoff_requested(&self) -> bool {
        self.active()
            && self.waiting_for_display()
            && (peer_ready(&self.session_lock) || self.legacy_lock.as_ref().is_some_and(peer_ready))
    }

    pub fn waiting_for_display(&self) -> bool {
        self.window_failed.get()
    }

    // A replacement sharing only the profile cannot see commands delivered
    // to this runtime during shutdown. A same-runtime peer drains both.
    fn profile_handoff(&self) -> bool {
        self.legacy_lock.as_ref().is_some_and(recovery_reserved)
            && !recovery_reserved(&self.session_lock)
    }

    pub fn release(&self) {
        if self.active.replace(false) {
            // Stop can outlast the last launcher poll. Keep new commands
            // behind the runtime gate until the lock is free, and pass a
            // late Quit to a desktop that can only see the profile.
            let _gate = if self.profile_handoff()
                && let Some(profile) = &self.legacy_markers
            {
                // Keep the route for Quit on our retiring window. The new
                // owner drops its reservation as soon as it has both locks.
                self.retired_via_profile.set(true);
                let gate = lock_directory(&self.requests).ok();
                // A duplicate Open on the old runtime is satisfied by the
                // prepared desktop, which can only drain the profile. Check
                // again after waiting, while we still own this runtime.
                if gate.is_some() && self.profile_handoff() {
                    let _ = fs::remove_file(&self.markers.show);
                }
                if self.markers.quit.exists() {
                    match write_request(profile.quit.clone(), b"quit\n") {
                        Ok(()) => {
                            consume_quit_request(&self.requests);
                        }
                        Err(error) => eprintln!("saucefx: could not forward Quit: {error}"),
                    }
                }
                gate
            } else {
                None
            };
            self.first_window_result(true);
            if let Some(file) = &self.legacy_lock {
                release(file);
            }
            release(&self.session_lock);
        }
    }

    /// If Quit is consumed just before the owner releases the lock, the
    /// waiting process must see it too. A normal Quit leaves no marker.
    /// Return true only on the first request. The owner still holds the
    /// audio lock while stopping, but must never consume its own forwarded
    /// Quit when the directory watch wakes before the event loop exits.
    pub fn cancel_restart(&self) -> bool {
        if self.quitting.replace(true) {
            return false;
        }
        if let Err(error) = self.forward_quit() {
            eprintln!("saucefx: could not forward Quit during restart: {error}");
        }
        true
    }

    fn forward_quit(&self) -> io::Result<()> {
        if self.active() {
            // Serialize cancellation with the final readiness check. A plain
            // Open/Quit launcher also briefly takes restart.lock under this
            // gate, and must not be mistaken for a reserved replacement.
            let gate = File::open(&self.requests)?;
            if !acquire(&gate, Duration::from_secs(2))? {
                return write_quit_request(&self.requests);
            }
            // A launcher in a different runtime cannot see our restart.lock.
            // Serialize its last readiness check with clearing FIRST_WINDOW,
            // and forward a consumed Quit on the profile it actually watches.
            let profile = self
                .legacy_markers
                .as_ref()
                .filter(|_| self.window_failed.get() || self.profile_handoff())
                .and_then(|paths| paths.quit.parent());
            let _profile_gate = profile.map(lock_directory).transpose()?;
            self.first_window_result(true);
            self.consume_show();
            if let Some(state) = profile
                && self.profile_handoff()
            {
                write_quit_request(state)?;
            }
            let handoff = open_lock_path(&self.requests.join("restart.lock"))?;
            if !recovery_reserved(&self.session_lock) && acquire(&handoff, Duration::ZERO)? {
                return Ok(());
            }
        } else if self.retired_via_profile.get()
            && let Some(profile) = &self.legacy_markers
        {
            return write_request(profile.quit.clone(), b"quit\n");
        }
        write_quit_request(&self.requests)
    }

    fn consume(&self, take: impl Fn(&RequestPaths) -> bool) -> bool {
        // Drain both locations even when both launchers requested the same action.
        self.active() && (take(&self.markers) | self.legacy_markers.as_ref().is_some_and(take))
    }

    pub fn consume_quit(&self) -> bool {
        !self.quitting.get() && self.consume(|files| fs::remove_file(&files.quit).is_ok())
    }

    pub fn consume_show(&self) -> bool {
        self.consume(|files| files.show.exists() && fs::remove_file(&files.show).is_ok())
            && !self.window_failed.get()
    }
}

impl Drop for Instance {
    fn drop(&mut self) {
        self.release();
    }
}

/// Try the process lock, optionally waiting for the previous version to exit.
/// Restarted processes do not start an audio engine until this succeeds.
pub fn acquire(file: &std::fs::File, wait: Duration) -> std::io::Result<bool> {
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
/// bounded lock wait covers it.
pub fn release(file: &std::fs::File) {
    unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_UN) };
}

/// Quit is a separate command: closing the in-app X still hides the window.
pub fn quit_request_file(state_dir: &Path) -> PathBuf {
    state_dir.join("quit.request")
}

fn write_request(path: PathBuf, bytes: &[u8]) -> io::Result<()> {
    use std::io::Write as _;
    // Publish the marker in one step, without opening a stale pipe or link.
    let mut temp = tempfile::NamedTempFile::new_in(path.parent().unwrap_or(Path::new(".")))?;
    temp.write_all(bytes)?;
    temp.persist(path).map(|_| ()).map_err(|e| e.error)
}

pub fn write_quit_request(state_dir: &Path) -> std::io::Result<()> {
    write_request(quit_request_file(state_dir), b"quit\n")
}

pub fn consume_quit_request(state_dir: &Path) -> bool {
    std::fs::remove_file(quit_request_file(state_dir)).is_ok()
}

/// The second-launch marker (`show.request`).
pub fn show_request_file(state_dir: &Path) -> PathBuf {
    state_dir.join("show.request")
}

/// A second launch asks the hidden first instance to come back.
pub fn write_show_request(state_dir: &Path) -> io::Result<()> {
    write_request(show_request_file(state_dir), b"show\n")
}

#[cfg(test)]
mod tests {
    use super::*;

    fn until(mut ready: impl FnMut() -> bool) {
        let deadline = Instant::now() + Duration::from_secs(3);
        while !ready() {
            assert_eq!(Instant::now() < deadline, true, "launcher did not respond");
            std::thread::sleep(Duration::from_millis(5));
        }
    }

    fn open_with_display(
        path: &Path,
        prepare: impl FnOnce() -> io::Result<()> + Send + 'static,
    ) -> std::thread::JoinHandle<io::Result<Option<Instance>>> {
        let path = path.to_owned();
        std::thread::spawn(move || Instance::open(&path, Some(&path), prepare))
    }

    #[test]
    fn desktop_can_recover_a_login_through_the_shared_profile() {
        for (login, desktop) in [
            (None, Some("desktop")),
            (Some("login"), None),
            (Some("login"), Some("desktop")),
        ] {
            let tmp = tempfile::tempdir().unwrap();
            let state = tmp.path().join("state");
            let login = login.map(|name| tmp.path().join(name));
            let desktop = desktop.map(|name| tmp.path().join(name));
            if let Some(dir) = &desktop {
                // The desktop's unused runtime may contain a stale Quit.
                let requests = dir.join("app/io.github.sauucee.SauceFX");
                fs::create_dir_all(&requests).unwrap();
                write_quit_request(&requests).unwrap();
            }
            let start = |runtime: Option<&Path>| {
                Instance::claim(&state, runtime, Request::Autostart, Duration::ZERO).unwrap()
            };
            let first = start(login.as_deref()).unwrap();
            let path = state.clone();
            let runtime = desktop.clone();
            let peer =
                std::thread::spawn(move || Instance::open(&path, runtime.as_deref(), || Ok(())));
            until(|| first.consume_show());
            first.first_window_result(false);
            until(|| first.handoff_requested() || peer.is_finished());
            assert_eq!(
                first.handoff_requested(),
                true,
                "desktop missed the failed login"
            );
            assert_eq!(peer.is_finished(), false);
            assert_eq!(start(desktop.as_deref()).is_none(), true);
            first.release();
            // A launch using the old environment must not win the unlock gap.
            assert_eq!(start(login.as_deref()).is_none(), true);
            let owner = peer.join().unwrap().unwrap().expect("desktop owns audio");
            assert_eq!(owner.consume_show(), false);
            assert_eq!(owner.consume_quit(), false);
            for runtime in [login.as_deref(), desktop.as_deref(), None] {
                assert_eq!(start(runtime).is_none(), true);
                assert!(
                    Instance::claim(&state, runtime, Request::Show, Duration::ZERO)
                        .unwrap()
                        .is_none()
                );
                assert_eq!(owner.consume_show(), true);
            }
        }
    }

    #[test]
    fn competing_desktops_respect_the_same_profile_reservation() {
        for cross_runtime_first in [false, true] {
            let tmp = tempfile::tempdir().unwrap();
            let state = tmp.path().join("state");
            let login = tmp.path().join("login");
            let other = tmp.path().join("desktop");
            let first = Instance::claim(&state, Some(&login), Request::Autostart, Duration::ZERO)
                .unwrap()
                .unwrap();
            first.first_window_result(false);
            let open = |runtime: &Path| {
                let runtime = runtime.to_owned();
                let state = state.clone();
                std::thread::spawn(move || Instance::open(&state, Some(&runtime), || Ok(())))
            };
            let peer = open(if cross_runtime_first { &other } else { &login });
            until(|| first.handoff_requested());
            let duplicate = open(if cross_runtime_first { &login } else { &other });
            until(|| duplicate.is_finished());
            assert_eq!(duplicate.join().unwrap().unwrap().is_none(), true);
            assert_eq!(peer.is_finished(), false);
            first.release();
            let owner = peer
                .join()
                .unwrap()
                .unwrap()
                .expect("first reservation wins");
            assert_eq!(show_request_file(&first.requests).exists(), false);
            assert_eq!(show_request_file(&state).exists(), false);

            // The retired handle may outlive another owner of its directory.
            drop(owner);
            let launch =
                || Instance::claim(&state, Some(&login), Request::Show, Duration::ZERO).unwrap();
            let next = launch().unwrap();
            assert_eq!(launch().is_none(), true);
            drop(first);
            assert_eq!(next.consume_show(), true);
        }
    }

    #[test]
    fn failed_profile_recovery_preserves_a_pending_runtime_open() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path().join("state");
        let login = tmp.path().join("login");
        let desktop = tmp.path().join("desktop");
        let launch =
            |request| Instance::claim(&state, Some(&login), request, Duration::ZERO).unwrap();
        let first = launch(Request::Autostart).unwrap();
        first.first_window_result(false);
        assert_eq!(launch(Request::Show).is_none(), true);
        let failed = Instance::open(&state, Some(&desktop), || {
            Err(io::Error::other("invalid display"))
        });
        assert_eq!(failed.is_err(), true);
        assert_eq!(first.handoff_requested(), false);
        assert_eq!(show_request_file(&first.requests).exists(), true);
        first.release();
        assert_eq!(show_request_file(&first.requests).exists(), true);
    }

    #[test]
    fn quit_on_the_login_runtime_cancels_a_profile_handoff() {
        check_profile_handoff_quit(Some("login"), true);
        check_profile_handoff_quit(None, true);
    }

    #[test]
    fn quit_arriving_while_the_headless_engine_stops_reaches_the_profile_handoff() {
        check_profile_handoff_quit(Some("login"), false);
    }

    fn check_profile_handoff_quit(login: Option<&str>, consume: bool) {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path().join("state");
        let login = login.map(|name| tmp.path().join(name));
        let desktop = tmp.path().join("desktop");
        let start =
            |request| Instance::claim(&state, login.as_deref(), request, Duration::ZERO).unwrap();
        let first = start(Request::Autostart).unwrap();
        let requests = first.requests.clone();
        first.first_window_result(false);
        let path = state.clone();
        let peer = std::thread::spawn(move || Instance::open(&path, Some(&desktop), || Ok(())));
        until(|| first.handoff_requested() || peer.is_finished());
        assert_eq!(first.handoff_requested(), true);
        assert_eq!(start(Request::Quit).is_none(), true);
        if consume {
            assert_eq!(first.consume_quit(), true);
            first.cancel_restart();
        }
        drop(first);
        assert_eq!(peer.join().unwrap().unwrap().is_none(), true);
        assert_eq!(quit_request_file(&state).exists(), false);
        assert_eq!(quit_request_file(&requests).exists(), false);
        assert_eq!(start(Request::Autostart).is_some(), true);
    }

    #[test]
    fn a_healthy_login_or_windowed_owner_handles_open_itself() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let first = Instance::claim(root, Some(root), Request::Autostart, Duration::ZERO)
            .unwrap()
            .unwrap();
        let peer = open_with_display(root, || panic!("healthy login owns the display"));
        until(|| first.consume_show());
        first.first_window_result(true);
        assert_eq!(peer.join().unwrap().unwrap().is_none(), true);
        let peer = open_with_display(root, || panic!("already has a window"));
        assert_eq!(peer.join().unwrap().unwrap().is_none(), true);
        assert_eq!(first.consume_show(), true);
        assert_eq!(first.handoff_requested(), false);
    }

    #[test]
    fn failed_login_retires_only_for_a_prepared_peer() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let launch = |request| Instance::claim(root, Some(root), request, Duration::ZERO).unwrap();
        let first = launch(Request::Autostart).unwrap();
        let peer = open_with_display(root, || Err(io::Error::other("invalid display")));
        until(|| first.consume_show());
        first.first_window_result(false);
        assert_eq!(peer.join().unwrap().is_err(), true);
        assert_eq!(first.handoff_requested(), false);
        assert_eq!(show_request_file(&first.requests).exists(), false);
        assert_eq!(launch(Request::Show).is_none(), true);
        assert_eq!(first.handoff_requested(), false);
        let peer = open_with_display(root, || Ok(()));
        until(|| first.handoff_requested());
        assert_eq!(launch(Request::Autostart).is_none(), true);
        assert_eq!(launch(Request::Restart(None)).is_none(), true);
        assert!(
            open_with_display(root, || panic!("reserved"))
                .join()
                .unwrap()
                .unwrap()
                .is_none()
        );
        first.release();
        let owner = peer.join().unwrap().unwrap().expect("new owner");
        assert_eq!(owner.consume_show(), false);
        assert_eq!(owner.consume_quit(), false);
        assert_eq!(owner.handoff_requested(), false);
        assert!(
            open_with_display(root, || panic!("stale failure"))
                .join()
                .unwrap()
                .unwrap()
                .is_none()
        );
        assert_eq!(owner.consume_show(), true);
    }

    #[test]
    fn a_prepared_peer_wakes_the_login_after_the_original_open_was_consumed() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let first = Instance::claim(root, Some(root), Request::Autostart, Duration::ZERO)
            .unwrap()
            .unwrap();
        let peer = open_with_display(root, || Ok(()));
        until(|| first.consume_show());
        first.first_window_result(false);

        // The login can already be asleep on its directory watch here.
        let show = show_request_file(&first.requests);
        until(|| show.is_file());
        assert_eq!(first.handoff_requested(), true);
        first.release();
        let _owner = peer.join().unwrap().unwrap().expect("new owner");
        assert_eq!(show.exists(), false);
    }

    #[test]
    fn quit_and_update_win_over_a_login_window_recovery() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let launch = |request| Instance::claim(root, Some(root), request, Duration::ZERO).unwrap();
        let first = launch(Request::Autostart).unwrap();
        first.first_window_result(false);
        let ready = root.join("mapped.ready");
        let update = waiting_replacement(root, &ready);
        assert!(
            open_with_display(root, || panic!("update in progress"))
                .join()
                .unwrap()
                .unwrap()
                .is_none()
        );
        assert_eq!(first.handoff_requested(), false);
        fs::remove_file(ready).unwrap();
        assert_eq!(update.join().unwrap().is_none(), true);
        let peer = open_with_display(root, || Ok(()));
        until(|| first.handoff_requested());
        assert_eq!(launch(Request::Quit).is_none(), true);
        assert_eq!(first.consume_quit(), true);
        first.cancel_restart();
        first.release();
        assert_eq!(peer.join().unwrap().unwrap().is_none(), true);
        assert_eq!(show_request_file(&first.requests).exists(), false);
        assert_eq!(quit_request_file(&first.requests).exists(), false);
        assert_eq!(launch(Request::Autostart).is_some(), true);
    }

    #[test]
    fn quit_during_a_window_probe_cannot_resurrect_the_login_or_leave_a_show_marker() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let launch = |request| Instance::claim(root, Some(root), request, Duration::ZERO).unwrap();
        let first = launch(Request::Autostart).unwrap();
        first.first_window_result(false);
        let (started, received) = std::sync::mpsc::channel();
        let (resume, resumed) = std::sync::mpsc::channel();
        let peer = open_with_display(root, move || {
            started.send(()).unwrap();
            resumed.recv_timeout(Duration::from_secs(3)).unwrap();
            Ok(())
        });
        received.recv_timeout(Duration::from_secs(3)).unwrap();
        assert_eq!(launch(Request::Quit).is_none(), true);
        assert_eq!(first.consume_quit(), true);
        first.cancel_restart();
        resume.send(()).unwrap();
        assert_eq!(peer.join().unwrap().unwrap().is_none(), true);
        assert_eq!(first.handoff_requested(), false);
        assert_eq!(show_request_file(&first.requests).exists(), false);
        assert_eq!(quit_request_file(&first.requests).exists(), false);
    }

    #[test]
    fn failed_peer_profile_does_not_displace_the_login() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let login = Instance::claim(root, Some(root), Request::Autostart, Duration::ZERO)
            .unwrap()
            .unwrap();
        login.first_window_result(false);
        let peer = root.join("other");
        fs::create_dir_all(lock_file(&peer)).unwrap();
        assert_eq!(Instance::open(&peer, Some(root), || Ok(())).is_err(), true);
        assert_eq!(login.handoff_requested(), false);
    }

    #[test]
    fn unrelated_legacy_quit_cannot_cancel_a_new_profile_takeover() {
        let tmp = tempfile::tempdir().unwrap();
        let root = tmp.path();
        let login = Instance::claim(root, Some(root), Request::Autostart, Duration::ZERO)
            .unwrap()
            .unwrap();
        login.first_window_result(false);
        let peer = root.join("other");
        fs::create_dir_all(&peer).unwrap();
        write_quit_request(&peer).unwrap();
        let runtime = root.to_owned();
        let ready = std::thread::spawn(move || Instance::open(&peer, Some(&runtime), || Ok(())));
        until(|| login.handoff_requested());
        login.release();
        let owner = ready.join().unwrap().unwrap().expect("new owner");
        assert_eq!(owner.consume_quit(), false);
        assert_eq!(owner.consume_show(), false);
    }

    #[test]
    fn package_launchers_delegate_and_retired_instances_ignore_requests() {
        let tmp = tempfile::tempdir().unwrap();
        let launch = |dir, request| {
            Instance::claim(
                &tmp.path().join(dir),
                Some(tmp.path()),
                request,
                Duration::ZERO,
            )
            .unwrap()
        };
        let first = launch("flatpak", Request::Autostart).unwrap();
        assert_eq!(launch("native", Request::Autostart).is_none(), true);
        assert_eq!(first.consume_show(), false);
        assert_eq!(launch("native", Request::Show).is_none(), true);
        assert_eq!(first.consume_show(), true);
        first.release();
        let next = launch("native", Request::Show).unwrap();
        assert_eq!(launch("flatpak", Request::Quit).is_none(), true);
        assert_eq!(first.consume_quit(), false);
        assert_eq!(next.consume_quit(), true);
        assert_eq!(next.consume_quit(), false);
    }

    #[test]
    fn quit_in_the_restart_gap_prevents_a_new_engine() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let old = Instance::claim(state, None, Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        // The launch helper has acknowledged Quit, but the old owner's
        // update timer retires it before the restore timer reads the marker.
        assert!(
            Instance::claim(state, None, Request::Quit, Duration::ZERO)
                .unwrap()
                .is_none()
        );
        old.release();
        let replacement =
            Instance::claim(state, None, Request::Restart(None), Duration::from_secs(2)).unwrap();
        assert!(
            replacement.is_none(),
            "Quit must win over a pending replacement"
        );
        assert_eq!(quit_request_file(state).exists(), false);
    }

    fn waiting_replacement(
        state: &Path,
        ready: &Path,
    ) -> std::thread::JoinHandle<Option<Instance>> {
        let path = state.to_owned();
        let signal = ready.to_owned();
        let child = std::thread::spawn(move || {
            Instance::claim(
                &path,
                Some(&path),
                Request::Restart(Some(&signal)),
                Duration::from_secs(5),
            )
            .unwrap()
        });
        let deadline = Instant::now() + Duration::from_secs(3);
        while !ready.exists() {
            assert!(
                Instant::now() < deadline && !child.is_finished(),
                "replacement never reserved the handoff"
            );
            std::thread::sleep(Duration::from_millis(5));
        }
        child
    }

    #[test]
    fn only_the_reserved_replacement_can_take_over_after_unlock() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let launch =
            |request| Instance::claim(state, Some(state), request, Duration::ZERO).unwrap();
        let old = launch(Request::Show).unwrap();
        let ready = state.join("mapped.ready");
        let child = waiting_replacement(state, &ready);
        let duplicate = state.join("duplicate.ready");
        assert_eq!(launch(Request::Restart(Some(&duplicate))).is_none(), true);
        assert_eq!(duplicate.exists(), false);
        old.release();
        assert_eq!(launch(Request::Autostart).is_none(), true);
        assert_eq!(launch(Request::Show).is_none(), true);
        let new = child.join().unwrap().expect("reserved replacement");
        old.cancel_restart();
        assert_eq!(old.consume_quit(), false);
        assert!(
            new.consume_quit(),
            "Quit on the retiring window must reach the new one"
        );
        assert_eq!(new.consume_quit(), false);
    }

    #[test]
    fn a_launcher_without_the_runtime_cannot_take_the_profile_during_restart() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let old = Instance::claim(state, Some(state), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        let child = waiting_replacement(state, &state.join("mapped.ready"));
        // Hold only the runtime gate so the replacement cannot finish claiming
        // before an unrelated login launcher inspects the shared profile.
        let gate = lock_directory(&old.requests).unwrap();
        old.release();
        let login = Instance::claim(state, None, Request::Autostart, Duration::ZERO).unwrap();
        drop(gate);
        assert_eq!(login.is_none(), true, "autostart displaced the replacement");
        let owner = child.join().unwrap().expect("reserved replacement");
        assert_eq!(owner.consume_show(), false);
    }

    #[test]
    fn quit_via_the_profile_in_the_restart_gap_prevents_a_new_engine() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let old = Instance::claim(state, Some(state), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        let child = waiting_replacement(state, &state.join("mapped.ready"));
        let gate = lock_directory(&old.requests).unwrap();
        old.release();
        assert!(
            Instance::claim(state, None, Request::Quit, Duration::ZERO)
                .unwrap()
                .is_none()
        );
        drop(gate);
        assert_eq!(
            child.join().unwrap().is_none(),
            true,
            "replacement missed Quit"
        );
        assert_eq!(quit_request_file(state).exists(), false);
    }

    #[test]
    fn a_replacement_using_another_runtime_observes_a_consumed_quit() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        for runtime in [None, Some(state.join("login"))] {
            let old = Instance::claim(state, runtime.as_deref(), Request::Show, Duration::ZERO)
                .unwrap()
                .unwrap();
            let ack = tempfile::tempdir_in(state).unwrap();
            let child = waiting_replacement(state, &ack.path().join("mapped.ready"));
            assert!(
                Instance::claim(state, runtime.as_deref(), Request::Quit, Duration::ZERO)
                    .unwrap()
                    .is_none()
            );
            assert_eq!(old.consume_quit(), true);
            assert_eq!(old.cancel_restart(), true);
            old.release();
            assert_eq!(
                child.join().unwrap().is_none(),
                true,
                "replacement missed Quit"
            );
            assert_eq!(quit_request_file(state).exists(), false);
            assert_eq!(quit_request_file(&old.requests).exists(), false);
        }
    }

    #[test]
    fn a_replacement_using_another_runtime_observes_a_late_quit() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let login = state.join("login");
        let old = Instance::claim(state, Some(&login), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        let child = waiting_replacement(state, &state.join("mapped.ready"));
        assert!(
            Instance::claim(state, Some(&login), Request::Quit, Duration::ZERO)
                .unwrap()
                .is_none()
        );
        old.release();
        assert_eq!(
            child.join().unwrap().is_none(),
            true,
            "replacement missed Quit"
        );
        assert_eq!(quit_request_file(state).exists(), false);
        assert_eq!(quit_request_file(&old.requests).exists(), false);
    }

    #[test]
    fn quit_on_the_retiring_window_reaches_a_replacement_in_another_runtime() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let login = state.join("login");
        let old = Instance::claim(state, Some(&login), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        let child = waiting_replacement(state, &state.join("mapped.ready"));
        old.release();
        let new = child.join().unwrap().expect("reserved replacement");
        assert_eq!(old.cancel_restart(), true);
        assert!(
            new.consume_quit(),
            "replacement missed retiring window Quit"
        );
        assert_eq!(quit_request_file(&old.requests).exists(), false);
    }

    #[test]
    fn owner_consuming_quit_cancels_reserved_replacement() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let launch =
            |request| Instance::claim(state, Some(state), request, Duration::ZERO).unwrap();
        let old = launch(Request::Show).unwrap();
        let child = waiting_replacement(state, &state.join("mapped.ready"));
        assert_eq!(launch(Request::Quit).is_none(), true);
        assert_eq!(old.consume_quit(), true);
        assert_eq!(old.cancel_restart(), true);
        // Publishing the forwarded Quit wakes the old owner's directory
        // watch before the event loop has necessarily returned. It must
        // leave that marker for the reserved peer and keep the lock until
        // the old engine is stopped.
        assert!(
            !old.consume_quit(),
            "retiring owner stole the forwarded Quit"
        );
        assert_eq!(old.cancel_restart(), false);
        assert_eq!(quit_request_file(&old.requests).exists(), true);
        assert_eq!(old.active(), true);
        assert_eq!(child.is_finished(), false);
        old.release();
        assert_eq!(child.join().unwrap().is_none(), true);
        assert_eq!(quit_request_file(&old.requests).exists(), false);
        assert_eq!(launch(Request::Show).is_some(), true);
    }

    #[test]
    fn failed_portal_spawn_revokes_even_a_delayed_replacement() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let old = Instance::claim(state, Some(state), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        let ack = tempfile::tempdir_in(state).unwrap();
        let ready = ack.path().join("mapped.ready");
        let child = waiting_replacement(state, &ready);
        drop(ack);
        assert_eq!(child.join().unwrap().is_none(), true);
        old.release();
        assert!(
            Instance::claim(
                state,
                Some(state),
                Request::Restart(Some(&ready)),
                Duration::from_secs(1)
            )
            .unwrap()
            .is_none()
        );
        assert!(
            Instance::claim(state, Some(state), Request::Show, Duration::ZERO)
                .unwrap()
                .is_some()
        );
    }

    #[test]
    fn reservation_cannot_outlive_timeout_or_an_unusable_profile() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let ready = state.join("mapped.ready");
        let old = Instance::claim(state, Some(state), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        let request = Request::Restart(Some(&ready));
        assert!(
            Instance::claim(state, Some(state), request, Duration::from_millis(60))
                .unwrap()
                .is_none()
        );
        assert_eq!(ready.exists(), false);
        old.cancel_restart();
        assert_eq!(old.consume_quit(), false);
        let broken = state.join("broken");
        fs::create_dir_all(lock_file(&broken)).unwrap();
        assert_eq!(
            Instance::claim(&broken, Some(state), request, Duration::ZERO).is_err(),
            true
        );
        assert_eq!(ready.exists(), false);
    }

    #[test]
    fn delegates_to_an_older_instance_during_upgrade() {
        let tmp = tempfile::tempdir().unwrap();
        let old = open_lock(tmp.path()).unwrap();
        assert_eq!(acquire(&old, Duration::ZERO).unwrap(), true);
        assert!(
            Instance::open(tmp.path(), Some(tmp.path()), || {
                panic!("an older owner has not reported a display failure")
            })
            .unwrap()
            .is_none()
        );
        assert_eq!(show_request_file(tmp.path()).is_file(), true);
        assert!(
            Instance::claim(tmp.path(), Some(tmp.path()), Request::Quit, Duration::ZERO)
                .unwrap()
                .is_none()
        );
        assert_eq!(consume_quit_request(tmp.path()), true);
    }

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
        write_show_request(&dir).unwrap();
        let text = std::fs::read_to_string(show_request_file(&dir)).unwrap();
        assert_eq!(text, "show\n", "the marker carries the show request");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn each_poll_drains_both_runtime_and_legacy_markers_once() {
        let tmp = tempfile::tempdir().unwrap();
        let state = tmp.path();
        let owner = Instance::claim(state, Some(state), Request::Show, Duration::ZERO)
            .unwrap()
            .unwrap();
        for _ in 0..2 {
            assert_eq!(owner.consume_show(), false);
            assert_eq!(owner.consume_quit(), false);
            for dir in [state, owner.requests.as_path()] {
                write_show_request(dir).unwrap();
                write_quit_request(dir).unwrap();
            }
            assert_eq!(owner.consume_show(), true);
            assert_eq!(owner.consume_quit(), true);
            for dir in [state, owner.requests.as_path()] {
                assert_eq!(show_request_file(dir).exists(), false);
                assert_eq!(quit_request_file(dir).exists(), false);
            }
        }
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
