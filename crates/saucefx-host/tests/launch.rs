//! Exercise the actual launcher without connecting to a display or any audio server.
use std::fs;
use std::path::Path;
use std::process::{Child, Command, Stdio};
use std::time::{Duration, Instant};

struct Primary(Child);

impl Drop for Primary {
    fn drop(&mut self) {
        if self.0.try_wait().unwrap().is_none() {
            let _ = self.0.kill();
            let _ = self.0.wait();
        }
    }
}

fn launcher(root: &Path, state: &str) -> Command {
    let mut cmd = Command::new(env!("CARGO_BIN_EXE_saucefx"));
    cmd.env_clear()
        .env("PATH", root)
        .env("HOME", root)
        .env("XDG_RUNTIME_DIR", root.join("run"))
        .env("XDG_STATE_HOME", root.join(state))
        .env("FXSOUND_REG_FILE", root.join("registry"))
        .env("PULSE_SERVER", format!("unix:{}/no-pulse", root.display()))
        .env("PIPEWIRE_RUNTIME_DIR", root.join("no-pipewire"))
        .stderr(Stdio::null());
    cmd
}

#[test]
fn another_package_can_quit_a_hidden_primary_during_startup() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    fs::create_dir(root.join("run")).unwrap();
    assert_startup_quit(root);
}

#[test]
fn a_failed_display_cannot_displace_a_headless_login() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    fs::create_dir(root.join("run")).unwrap();
    let mut primary = hidden_primary(root);
    // A regular command without a display still acts as a simple Open.
    assert!(launcher(root, "sandbox").status().unwrap().success());
    // A broken display must be detected before the working owner retires.
    let broken = launcher(root, "sandbox")
        .env("WAYLAND_DISPLAY", root.join("missing-wayland"))
        .output()
        .unwrap();
    assert_eq!(broken.status.code(), Some(1));
    assert!(primary.0.try_wait().unwrap().is_none());
    assert!(!root.join("sandbox/saucefx/settings.txt").exists());
    assert!(
        launcher(root, "native")
            .arg("--quit")
            .status()
            .unwrap()
            .success()
    );
    assert_clean_exit(&mut primary);
}

#[test]
fn a_desktop_in_another_runtime_checks_its_display_before_replacing_the_login() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    fs::create_dir(root.join("run")).unwrap();
    let mut primary = hidden_primary(root);
    let desktop = root.join("desktop");
    fs::create_dir(&desktop).unwrap();
    let broken = launcher(root, "native")
        .env("XDG_RUNTIME_DIR", &desktop)
        .env("WAYLAND_DISPLAY", root.join("missing-wayland"))
        .output()
        .unwrap();
    assert_eq!(broken.status.code(), Some(1));
    assert!(primary.0.try_wait().unwrap().is_none());
    assert!(
        launcher(root, "native")
            .env("XDG_RUNTIME_DIR", &desktop)
            .arg("--quit")
            .status()
            .unwrap()
            .success()
    );
    assert_clean_exit(&mut primary);
}

#[test]
fn restart_with_a_broken_display_never_asks_the_old_owner_to_retire() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    fs::create_dir(root.join("run")).unwrap();
    let mut primary = hidden_primary(root);
    let ready = root.join("mapped.ready");
    let ack = root.join("mapped");
    let mut child = Primary(
        launcher(root, "native")
            .arg("--restart-wait")
            .env("SAUCEFX_RESTART_READY_PATH", &ready)
            .env("SAUCEFX_RESTART_ACK_PATH", &ack)
            .env("WAYLAND_DISPLAY", root.join("missing-wayland"))
            .spawn()
            .unwrap(),
    );
    let deadline = Instant::now() + Duration::from_secs(5);
    while child.0.try_wait().unwrap().is_none() {
        assert!(!ready.exists(), "failed replacement announced readiness");
        assert!(Instant::now() < deadline, "replacement did not exit");
        std::thread::sleep(Duration::from_millis(10));
    }
    assert_eq!(child.0.wait().unwrap().code(), Some(1));
    assert!(!ready.exists());
    assert!(!ack.exists());
    assert!(primary.0.try_wait().unwrap().is_none());
    assert!(
        launcher(root, "native")
            .arg("--quit")
            .status()
            .unwrap()
            .success()
    );
    assert_clean_exit(&mut primary);
}

#[test]
fn sigterm_cancels_the_login_worker_cleanly_during_audio_startup() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    fs::create_dir(root.join("run")).unwrap();
    let log = root.join("startup.log");
    let mut primary = Primary(
        launcher(root, "native")
            .arg("--autostart")
            .stderr(fs::File::create(&log).unwrap())
            .spawn()
            .unwrap(),
    );
    let deadline = Instant::now() + Duration::from_secs(5);
    while !fs::read_to_string(&log)
        .unwrap()
        .contains("retrying the audio engine")
    {
        assert!(
            primary.0.try_wait().unwrap().is_none(),
            "login exited early"
        );
        assert!(Instant::now() < deadline, "audio startup did not begin");
        std::thread::sleep(Duration::from_millis(10));
    }
    // SAFETY: the child is still ours and has not been reaped.
    assert_eq!(
        unsafe { libc::kill(primary.0.id() as libc::pid_t, libc::SIGTERM) },
        0
    );
    assert_clean_exit(&mut primary);
}

#[test]
fn a_non_regular_settings_file_cannot_hang_startup_or_quit() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    fs::create_dir(root.join("run")).unwrap();
    fs::create_dir_all(root.join("native/saucefx")).unwrap();
    let path = root.join("native/saucefx/settings.txt");
    let fifo = std::ffi::CString::new(path.as_os_str().as_encoded_bytes()).unwrap();
    assert_eq!(unsafe { libc::mkfifo(fifo.as_ptr(), 0o600) }, 0);
    assert_startup_quit(root);
}

fn hidden_primary(root: &Path) -> Primary {
    let mut primary = Primary(launcher(root, "native").arg("--autostart").spawn().unwrap());
    let deadline = Instant::now() + Duration::from_secs(5);
    while !root.join("native/saucefx/app.lock").exists() {
        assert!(
            primary.0.try_wait().unwrap().is_none(),
            "primary exited early"
        );
        assert!(Instant::now() < deadline, "primary did not start");
        std::thread::sleep(Duration::from_millis(10));
    }
    primary
}

fn assert_startup_quit(root: &Path) {
    let mut primary = hidden_primary(root);
    assert!(
        launcher(root, "sandbox")
            .arg("--quit")
            .status()
            .unwrap()
            .success()
    );
    assert_clean_exit(&mut primary);
}

fn assert_clean_exit(primary: &mut Primary) {
    let deadline = Instant::now() + Duration::from_secs(3);
    loop {
        if let Some(status) = primary.0.try_wait().unwrap() {
            assert!(status.success(), "primary failed on Quit: {status}");
            break;
        }
        assert!(
            Instant::now() < deadline,
            "primary did not exit after the shutdown request"
        );
        std::thread::sleep(Duration::from_millis(20));
    }
}
