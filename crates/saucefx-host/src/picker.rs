//! Native file dialogs. The DSP writer always appends `.fac`; never point it
//! at a user's directory before confirming which final file may be replaced.
use std::ffi::{OsStr, OsString};
use std::os::unix::ffi::{OsStrExt, OsStringExt};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{
    Arc,
    atomic::{AtomicBool, Ordering},
};

/// Keep only system library directories from the host's LD_LIBRARY_PATH.
/// The AppImage wrapper forwards it so zenity uses host GTK libraries, but
/// an attacker-controlled entry (e.g. a writable directory) would let a
/// chosen shared object load into the dialog process, so non-system
/// entries are dropped rather than forwarded verbatim. `..` and `.`
/// components are lexical traversal and are rejected first, as
/// confined_restart_path does, so `/usr/lib/../../tmp/evil` cannot pass
/// the starts_with prefix test.
fn sanitized_host_ld_library_path(host: &OsStr) -> Option<OsString> {
    let bytes = host.as_bytes();
    let mut kept: Vec<&[u8]> = Vec::new();
    for entry in bytes.split(|&b| b == b':') {
        if entry.is_empty() {
            continue;
        }
        let path = Path::new(OsStr::from_bytes(entry));
        if path.is_absolute()
            && !path.components().any(|c| {
                matches!(
                    c,
                    std::path::Component::ParentDir | std::path::Component::CurDir
                )
            })
            && ["/usr/lib", "/usr/local/lib", "/lib", "/usr/lib64", "/lib64"]
                .iter()
                .any(|base| path.starts_with(base))
        {
            kept.push(entry);
        }
    }
    if kept.is_empty() {
        None
    } else {
        Some(OsString::from_vec(kept.join(&b':').to_vec()))
    }
}

fn zenity() -> Command {
    let mut cmd = Command::new("zenity");
    match std::env::var_os("SAUCEFX_HOST_LD_LIBRARY_PATH")
        .and_then(|host| sanitized_host_ld_library_path(&host))
    {
        Some(safe) => {
            cmd.env("LD_LIBRARY_PATH", safe);
        }
        None => {
            cmd.env_remove("LD_LIBRARY_PATH");
        }
    }
    cmd
}

// Zenity exits 1 both when the user cancels and on some argument errors, and
// GTK/AT-SPI stacks routinely print warnings during a plain cancel. A cancel
// is therefore recognized by stderr holding only ordinary toolkit warnings;
// fatal messages (Gtk-ERROR "cannot open display" shares the warning format)
// and any other text stay failures so a broken dialog never looks like a
// cancel.
fn stderr_is_noise(stderr: &[u8]) -> bool {
    String::from_utf8_lossy(stderr).lines().all(|line| {
        let line = line.trim_start();
        !line.to_ascii_lowercase().contains("cannot open display")
            && (line.is_empty()
                || line.contains("WARNING")
                || line.contains("CRITICAL")
                || line.contains("Gtk-Message")
                || line.contains("Fontconfig")
                || line.contains("libGL error"))
    })
}

/// Only the file chooser runs on the worker. The live engine and model
/// always stay on Slint's event-loop thread.
#[derive(Default)]
pub struct Dialog {
    worker: Option<std::thread::JoinHandle<Result<Selection, String>>>,
    cancelled: Arc<AtomicBool>,
}

pub enum Selection {
    Import(Vec<PathBuf>),
    Export(SaveTarget),
    Cancelled,
}

impl Dialog {
    pub fn start(&mut self, start: PathBuf, save: bool) -> Result<(), String> {
        self.start_with(move |cancelled| choose(&start, save, cancelled))
    }

    fn start_with(
        &mut self,
        chooser: impl FnOnce(&AtomicBool) -> Result<Selection, String> + Send + 'static,
    ) -> Result<(), String> {
        if self.worker.is_some() {
            return Err("A file dialog is already open.".into());
        }
        self.cancelled.store(false, Ordering::Release);
        let cancelled = self.cancelled.clone();
        self.worker = Some(
            std::thread::Builder::new()
                .name("preset-chooser".into())
                .spawn(move || chooser(&cancelled))
                .map_err(|e| format!("Could not start the file dialog. {e}"))?,
        );
        Ok(())
    }

    pub fn poll(&mut self) -> Option<Result<Selection, String>> {
        if !self.worker.as_ref()?.is_finished() {
            return None;
        }
        Some(
            self.worker
                .take()?
                .join()
                .unwrap_or_else(|_| Err("The file dialog stopped unexpectedly.".into())),
        )
    }

    pub fn cancel(&mut self) {
        if let Some(worker) = self.worker.take() {
            self.cancelled.store(true, Ordering::Release);
            let _ = worker.join();
        }
    }
}

impl Drop for Dialog {
    fn drop(&mut self) {
        self.cancel();
    }
}

fn run(cmd: &mut Command, cancelled: &AtomicBool) -> std::io::Result<Option<Vec<u8>>> {
    use std::io::{Read, Seek};
    if cancelled.load(Ordering::Acquire) {
        return Ok(None);
    }
    // Use anonymous files so a large selection or GTK warning stream cannot
    // block the child on a full pipe while we are waiting for cancellation.
    let mut stdout = tempfile::tempfile()?;
    let mut stderr = tempfile::tempfile()?;
    let mut child = cmd
        .stdout(stdout.try_clone()?)
        .stderr(stderr.try_clone()?)
        .spawn()?;
    let status = loop {
        if cancelled.load(Ordering::Acquire) {
            let _ = child.kill();
            let _ = child.wait();
            return Ok(None);
        }
        if let Some(status) = child.try_wait()? {
            break status;
        }
        std::thread::sleep(std::time::Duration::from_millis(40));
    };
    if status.success() {
        stdout.rewind()?;
        let mut bytes = Vec::new();
        stdout.read_to_end(&mut bytes)?;
        if bytes.last() == Some(&b'\n') {
            bytes.pop();
        }
        return Ok(Some(bytes));
    }
    stderr.rewind()?;
    let mut errors = Vec::new();
    stderr.take(64 * 1024).read_to_end(&mut errors)?;
    if status.code() == Some(1) && stderr_is_noise(&errors) {
        return Ok(None);
    }
    eprintln!(
        "saucefx: zenity {status}: {}",
        String::from_utf8_lossy(&errors)
    );
    Err(std::io::Error::other(format!(
        "Zenity exited with {status}"
    )))
}

// GTK returns absolute local paths without repeated slashes. Two adjacent
// slashes therefore distinguish files even when names contain pipes/newlines.
const SEPARATOR: &str = "\n//\n";
fn selected_paths(bytes: &[u8]) -> Result<Vec<PathBuf>, String> {
    let mut paths = Vec::new();
    let mut rest = bytes;
    loop {
        let end = rest
            .windows(SEPARATOR.len())
            .position(|s| s == SEPARATOR.as_bytes());
        let path = PathBuf::from(OsStr::from_bytes(&rest[..end.unwrap_or(rest.len())]));
        if !path.is_absolute() {
            return Err("The file picker returned an invalid path.".into());
        }
        paths.push(path);
        let Some(end) = end else {
            break;
        };
        rest = &rest[end + SEPARATOR.len()..];
    }
    Ok(paths)
}

// Zenity can itself return a document-portal URI as a local path. Only the
// granted filename is a host file. Other siblings are portal temporaries.
fn document_path(path: &Path, runtime: Option<&Path>) -> bool {
    runtime.is_some_and(|dir| dir.is_absolute() && path.starts_with(dir.join("doc")))
}

fn choose(start: &Path, save: bool, cancelled: &AtomicBool) -> Result<Selection, String> {
    let mut cmd = zenity();
    cmd.arg("--file-selection");
    if save {
        cmd.args(["--save", "--title=Export current preset", "--filename"])
            .arg(start);
    } else {
        let mut dir = start.as_os_str().to_owned();
        dir.push("/");
        cmd.args([
            "--multiple",
            "--separator",
            SEPARATOR,
            "--title=Import presets",
            "--file-filter=Presets | *.fac *.FAC",
            "--filename",
        ])
        .arg(dir);
    }
    let dialog_error = |e| format!("Could not open the system dialog. {e}");
    let (target, portal) = match run(&mut cmd, cancelled) {
        Ok(None) => return Ok(Selection::Cancelled),
        Ok(Some(bytes)) if !save => return selected_paths(&bytes).map(Selection::Import),
        Ok(Some(bytes)) => (PathBuf::from(OsString::from_vec(bytes)), false),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            let mut paths = crate::portal_picker::pick(start, save, cancelled)?;
            if paths.is_empty() {
                return Ok(Selection::Cancelled);
            }
            if !save {
                return Ok(Selection::Import(paths));
            }
            (paths.remove(0), true)
        }
        Err(e) => return Err(dialog_error(e)),
    };
    let runtime = std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from);
    let exact_name = portal || document_path(&target, runtime.as_deref());
    let chosen = SaveTarget::prepare(target, exact_name, |path| {
        if portal {
            // SaveFile confirms the exact selection in the system dialog.
            return Ok(true);
        }
        let text = format!("Replace this preset?\n{}", path.display());
        run(
            zenity().args([
                "--question",
                "--no-markup",
                "--default-cancel",
                "--title=Replace preset?",
                "--text",
                &text,
            ]),
            cancelled,
        )
        .map(|choice| choice.is_some())
        .map_err(dialog_error)
    })?;
    Ok(chosen.map_or(Selection::Cancelled, Selection::Export))
}

pub struct SaveTarget {
    path: PathBuf,
    replace: Option<std::fs::Metadata>,
}

impl SaveTarget {
    fn prepare(
        mut target: PathBuf,
        exact_name: bool,
        confirm: impl FnOnce(&Path) -> Result<bool, String>,
    ) -> Result<Option<Self>, String> {
        if !target.is_absolute()
            || target.file_name().is_none()
            || target.as_os_str().as_bytes().ends_with(b"/")
        {
            return Err("Choose a preset filename.".into());
        }
        if !target
            .extension()
            .is_some_and(|ext| ext.eq_ignore_ascii_case("fac"))
        {
            if exact_name {
                return Err("Choose a filename ending in .fac in the system dialog.".into());
            }
            target.set_extension("fac");
        }
        let replace = match std::fs::symlink_metadata(&target) {
            Ok(meta) if meta.is_file() => {
                if !confirm(&target)? {
                    return Ok(None);
                }
                Some(meta)
            }
            Ok(_) => return Err("Choose a regular file, not a link or folder.".into()),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
            Err(e) => return Err(format!("Could not inspect {}. {e}", target.display())),
        };
        Ok(Some(Self {
            path: target,
            replace,
        }))
    }

    pub fn new_preset(path: PathBuf) -> Self {
        Self {
            path,
            replace: None,
        }
    }

    pub fn write(self, save: impl FnOnce(&str, &Path) -> bool) -> Result<PathBuf, String> {
        use std::io::Write;
        use std::os::unix::fs::{MetadataExt, PermissionsExt};
        let target = self.path;
        let name = target
            .file_stem()
            .and_then(OsStr::to_str)
            .filter(|s| !s.trim().is_empty() && !s.contains(['\r', '\n']))
            .ok_or("Unsupported preset filename.")?;
        let dir = target.parent().ok_or("Choose a preset folder.")?;
        let fail = |e: std::io::Error| format!("Could not save {}. {e}", target.display());
        // A document grant permits temporary sibling files and an atomic
        // rename onto the selected name. It does not permit subdirectories.
        let stage = tempfile::Builder::new()
            .permissions(std::fs::Permissions::from_mode(0o700))
            .tempdir()
            .map_err(fail)?;
        if !save(name, stage.path()) {
            return Err("Could not write the preset.".into());
        }
        let staged = stage.path().join(format!("{name}.fac"));
        let text = crate::presets::read_validated_preset(&staged)
            .filter(|text| text.lines().nth(2).map(str::trim) == Some(name.trim()))
            .ok_or("The preset writer produced an incomplete or invalid file.")?;
        let mut pending = tempfile::NamedTempFile::new_in(dir).map_err(fail)?;
        pending.write_all(text.as_bytes()).map_err(fail)?;
        pending.as_file().sync_all().map_err(fail)?;
        if let Some(previous) = self.replace {
            let current = std::fs::symlink_metadata(&target).map_err(fail)?;
            let identity =
                |m: &std::fs::Metadata| (m.dev(), m.ino(), m.len(), m.ctime(), m.ctime_nsec());
            if !current.is_file() || identity(&current) != identity(&previous) {
                return Err("The destination changed. Choose the file again.".into());
            }
            pending.persist(&target).map_err(|e| fail(e.error))?;
        } else {
            pending
                .persist_noclobber(&target)
                .map_err(|e| fail(e.error))?;
        }
        // The file is already persisted by the rename above; fsync the
        // directory for durability, matching saved_state.rs's pattern, but
        // a directory-fsync failure must not report a successful save as
        // an error.
        let _ = crate::saved_state::fsync_parent_dir(&target);
        Ok(target)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ffi::OsStr;

    #[test]
    fn host_ld_library_path_keeps_only_system_dirs() {
        assert_eq!(
            sanitized_host_ld_library_path(OsStr::new(
                "/usr/lib/x86_64-linux-gnu:/home/user/evil:/tmp/evil:lib"
            )),
            Some(OsString::from("/usr/lib/x86_64-linux-gnu"))
        );
        assert_eq!(
            sanitized_host_ld_library_path(OsStr::new("/tmp/evil")),
            None
        );
        assert_eq!(sanitized_host_ld_library_path(OsStr::new("")), None);
    }

    #[test]
    fn host_ld_library_path_rejects_lexical_traversal_entries() {
        // `/usr/lib/../../tmp/evil` lexically starts with /usr/lib but
        // resolves outside the system roots; the dot components reject it.
        assert_eq!(
            sanitized_host_ld_library_path(OsStr::new("/usr/lib/../../tmp/evil")),
            None
        );
        assert_eq!(
            sanitized_host_ld_library_path(OsStr::new("/usr/lib/./evil")),
            None
        );
        assert_eq!(
            sanitized_host_ld_library_path(OsStr::new(
                "/usr/lib/../../tmp/evil:/usr/lib/x86_64-linux-gnu"
            )),
            Some(OsString::from("/usr/lib/x86_64-linux-gnu"))
        );
        assert_eq!(
            sanitized_host_ld_library_path(OsStr::new("/usr/lib/x86_64-linux-gnu")),
            Some(OsString::from("/usr/lib/x86_64-linux-gnu"))
        );
    }

    fn run(cmd: &mut Command) -> std::io::Result<Option<Vec<u8>>> {
        super::run(cmd, &AtomicBool::new(false))
    }
    fn export_to(
        target: PathBuf,
        confirm: impl FnOnce(&Path) -> Result<bool, String>,
        save: impl FnOnce(&str, &Path) -> bool,
    ) -> Result<Option<PathBuf>, String> {
        SaveTarget::prepare(target, false, confirm)?
            .map(|dest| dest.write(save))
            .transpose()
    }
    fn valid(name: &str) -> String {
        include_str!("../../../presets/Factsoft/Default.fac").replacen("Default", name, 1)
    }

    fn save_valid(name: &str, dir: &Path) -> bool {
        std::fs::write(dir.join(format!("{name}.fac")), valid(name)).is_ok()
    }

    #[test]
    fn already_cancelled_dialog_never_launches_a_process() {
        let mut missing = Command::new("/nonexistent/saucefx-cancelled-chooser");
        assert_eq!(
            super::run(&mut missing, &AtomicBool::new(true)).unwrap(),
            None
        );
    }

    #[test]
    fn one_dialog_at_a_time_and_cancel_reaps_the_chooser() {
        use std::time::{Duration, Instant};
        let mut dialog = Dialog::default();
        let dir = tempfile::tempdir().unwrap();
        let marker = dir.path().join("started");
        let started = marker.clone();
        dialog
            .start_with(move |cancelled| {
                let mut cmd = Command::new("sh");
                cmd.args(["-c", "echo $$ > \"$1\"; exec sleep 15", "chooser"])
                    .arg(started);
                let result = super::run(&mut cmd, cancelled).map_err(|e| e.to_string())?;
                assert!(result.is_none());
                Ok(Selection::Cancelled)
            })
            .unwrap();
        let deadline = Instant::now() + Duration::from_secs(5);
        let pid = loop {
            if let Some(pid) = std::fs::read_to_string(&marker)
                .ok()
                .and_then(|s| s.trim().parse::<u32>().ok())
            {
                break pid;
            }
            assert!(Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(5));
        };
        assert!(dialog.start_with(|_| panic!("second worker")).is_err());
        assert!(dialog.poll().is_none());
        dialog.cancel();
        assert!(!Path::new("/proc").join(pid.to_string()).exists());
        assert!(dialog.poll().is_none());
        dialog
            .start_with(|cancelled| {
                assert!(!cancelled.load(Ordering::Acquire));
                Ok(Selection::Cancelled)
            })
            .unwrap();
        while !dialog.worker.as_ref().unwrap().is_finished() {
            assert!(Instant::now() < deadline);
            std::thread::sleep(Duration::from_millis(5));
        }
        assert!(matches!(dialog.poll(), Some(Ok(Selection::Cancelled))));
        assert!(dialog.poll().is_none());
    }

    #[test]
    fn zenity_document_paths_also_need_the_exact_name() {
        let runtime = Some(Path::new("/run/user/1000"));
        assert!(document_path(
            Path::new("/run/user/1000/doc/1c4f/Evening"),
            runtime
        ));
        assert!(!document_path(
            Path::new("/run/user/1000/documents/Evening"),
            runtime
        ));
        assert!(!document_path(Path::new("/tmp/doc/1c4f/Evening"), runtime));
        assert!(!document_path(Path::new("/tmp/Evening"), None));
    }

    #[test]
    fn a_portal_grant_requires_the_exact_fac_filename() {
        let dir = tempfile::tempdir().unwrap();
        let existing = dir.path().join("Evening.fac");
        for typed in ["Evening", "Evening.txt", "other"] {
            let target = dir.path().join(typed);
            assert!(SaveTarget::prepare(target, true, |_| panic!("wrong name")).is_err());
        }
        std::fs::write(&existing, "previous").unwrap();
        assert!(
            SaveTarget::prepare(dir.path().join("Evening"), true, |_| panic!("wrong name"))
                .is_err()
        );
        assert_eq!(std::fs::read_to_string(&existing).unwrap(), "previous");
    }

    #[test]
    fn a_document_export_needs_only_a_temporary_sibling_file() {
        use std::os::unix::fs::PermissionsExt;
        let grant = tempfile::tempdir().unwrap();
        let target = grant.path().join("Mélange.FaC");
        for exists in [false, true] {
            let chosen = SaveTarget::prepare(target.clone(), true, |path| {
                assert!(exists);
                assert_eq!(path, target);
                Ok(true)
            })
            .unwrap()
            .unwrap();
            let saved = chosen
                .write(|name, dir| {
                    assert!(
                        !dir.starts_with(grant.path()),
                        "a file grant cannot create directories"
                    );
                    assert_eq!(name, "Mélange");
                    assert_eq!(dir.metadata().unwrap().permissions().mode() & 0o077, 0);
                    save_valid(name, dir)
                })
                .unwrap();
            assert_eq!(saved, target);
            assert_eq!(std::fs::read_to_string(&target).unwrap(), valid("Mélange"));
            assert_eq!(std::fs::read_dir(grant.path()).unwrap().count(), 1);
        }
    }

    #[test]
    fn reject_invalid_destinations_before_asking_to_replace_them() {
        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("Dangling.fac");
        std::os::unix::fs::symlink("missing", &target).unwrap();
        let folder = dir.path().join("Folder.fac");
        std::fs::create_dir(&folder).unwrap();
        for path in [
            target,
            folder,
            PathBuf::from("relative.fac"),
            dir.path().join("name/"),
        ] {
            assert!(SaveTarget::prepare(path, false, |_| panic!("invalid destination")).is_err());
        }
    }

    #[test]
    fn destination_changes_after_confirmation_are_never_overwritten() {
        for change in ["edit", "replace", "unlink", "symlink"] {
            let dir = tempfile::tempdir().unwrap();
            let target = dir.path().join("Evening.fac");
            std::fs::write(&target, "original").unwrap();
            let chosen = SaveTarget::prepare(target.clone(), false, |_| Ok(true))
                .unwrap()
                .unwrap();
            let replacement = dir.path().join("other");
            let result = chosen.write(|name, stage| {
                match change {
                    "edit" => std::fs::write(&target, "edited").unwrap(),
                    "replace" => {
                        std::fs::write(&replacement, "new owner").unwrap();
                        std::fs::rename(&replacement, &target).unwrap();
                    }
                    "unlink" => std::fs::remove_file(&target).unwrap(),
                    "symlink" => {
                        std::fs::remove_file(&target).unwrap();
                        std::os::unix::fs::symlink(&replacement, &target).unwrap();
                    }
                    _ => unreachable!(),
                }
                save_valid(name, stage)
            });
            assert!(result.is_err(), "{change}");
            match change {
                "edit" => assert_eq!(std::fs::read_to_string(&target).unwrap(), "edited"),
                "replace" => assert_eq!(std::fs::read_to_string(&target).unwrap(), "new owner"),
                "unlink" => assert!(!target.exists()),
                "symlink" => assert!(target.is_symlink() && !replacement.exists()),
                _ => unreachable!(),
            }
            assert_eq!(
                std::fs::read_dir(dir.path()).unwrap().count(),
                usize::from(change != "unlink")
            );
        }
    }

    #[test]
    fn a_newly_appeared_file_survives_both_save_and_export() {
        for export in [false, true] {
            let dir = tempfile::tempdir().unwrap();
            let target = dir.path().join("Evening.fac");
            let chosen = if export {
                SaveTarget::prepare(target.clone(), false, |_| panic!("absent"))
                    .unwrap()
                    .unwrap()
            } else {
                SaveTarget::new_preset(target.clone())
            };
            let result = chosen.write(|name, stage| {
                std::fs::write(&target, "created elsewhere").unwrap();
                save_valid(name, stage)
            });
            assert!(result.is_err());
            assert_eq!(
                std::fs::read_to_string(&target).unwrap(),
                "created elsewhere"
            );
            assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 1);
        }
    }

    #[test]
    fn unwritable_destination_leaves_the_confirmed_file_untouched() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("Evening.fac");
        std::fs::write(&target, "original").unwrap();
        let chosen = SaveTarget::prepare(target.clone(), false, |_| Ok(true))
            .unwrap()
            .unwrap();
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o500)).unwrap();
        let can_write = tempfile::NamedTempFile::new_in(dir.path()).is_ok();
        if !can_write {
            assert!(chosen.write(save_valid).is_err());
            assert_eq!(std::fs::read_to_string(&target).unwrap(), "original");
            assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 1);
        }
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o700)).unwrap();
    }
    #[test]
    fn cancellation_and_dialog_errors_are_distinct() {
        assert_eq!(run(&mut Command::new("false")).unwrap(), None);
        assert!(
            run(Command::new("sh").args(["-c", "echo 'dialog could not start' >&2; exit 1"]))
                .is_err()
        );
        assert_eq!(
            run(Command::new("sh").args([
                "-c",
                "echo '(zenity:7): Gtk-WARNING **: theme module' >&2; echo 'dbind-WARNING: no bus' >&2; exit 1"
            ]))
            .unwrap(),
            None,
            "toolkit noise accompanies plain cancels"
        );
        assert!(
            run(Command::new("sh").args([
                "-c",
                "echo '(zenity:7): Gtk-WARNING' >&2; echo 'Unknown option --separator' >&2; exit 1"
            ]))
            .is_err(),
            "an option error is not a cancel"
        );
        assert!(
            run(Command::new("sh").args([
                "-c",
                "echo '(zenity:7): Gtk-ERROR **: cannot open display' >&2; exit 1"
            ]))
            .is_err(),
            "a fatal GTK error is not a cancel"
        );
    }

    #[test]
    fn multi_select_preserves_whitespace_pipes_and_newlines() {
        assert_eq!(
            selected_paths(format!("/d/a|b.fac{SEPARATOR}/d/ c\nd.fac").as_bytes()).unwrap(),
            [PathBuf::from("/d/a|b.fac"), PathBuf::from("/d/ c\nd.fac")]
        );
    }
    #[test]
    fn a_partial_write_never_replaces_the_users_preset() {
        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("Evening.fac");
        std::fs::write(&target, "previous").unwrap();
        let result = export_to(
            target.clone(),
            |_| Ok(true),
            |name, dir| {
                std::fs::write(
                    dir.join(format!("{name}.fac")),
                    "CLASS1 : Effect Type\n9: Version\nEvening\n",
                )
                .is_ok()
            },
        );
        assert!(result.is_err());
        assert_eq!(std::fs::read_to_string(&target).unwrap(), "previous");
    }

    #[test]
    fn export_only_replaces_the_exact_confirmed_name() {
        let d = tempfile::tempdir().unwrap();
        for (typed, actual) in [
            ("evening", "evening.fac"),
            ("evening.txt", "evening.fac"),
            ("evening.fac", "evening.fac"),
            ("evening.FAC", "evening.FAC"),
            ("evening.FaC", "evening.FaC"),
        ] {
            let target = d.path().join(actual);
            std::fs::write(&target, b"original").unwrap();
            assert_eq!(
                export_to(
                    d.path().join(typed),
                    |p| {
                        assert_eq!(p, target);
                        Ok(false)
                    },
                    |_, _| panic!("cancelled")
                )
                .unwrap(),
                None
            );
            assert_eq!(std::fs::read(&target).unwrap(), b"original");
            export_to(
                d.path().join(typed),
                |p| {
                    assert_eq!(p, target);
                    Ok(true)
                },
                |n, dir| std::fs::write(dir.join(format!("{n}.fac")), valid(n)).is_ok(),
            )
            .unwrap();
            assert_eq!(std::fs::read_to_string(&target).unwrap(), valid("evening"));
            std::fs::remove_file(&target).unwrap();
            assert_eq!(
                export_to(
                    d.path().join(typed),
                    |_| panic!("absent"),
                    |n, dir| std::fs::write(dir.join(format!("{n}.fac")), valid(n)).is_ok()
                )
                .unwrap(),
                Some(target.clone())
            );
            std::fs::remove_file(target).unwrap();
        }
    }
}
