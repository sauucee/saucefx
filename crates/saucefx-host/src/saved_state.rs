//! Restore the exact text we last saved so an unchanged login needs no writes.
//! The mixer and background retries share one pending value for each file.
use std::io::{self, Read, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::time::{Duration, Instant};

use saucefx_core::session::{PresetSession, encode_session, parse_session};
use saucefx_core::settings::{GuiSettings, encode_settings, parse_settings};

const SETTINGS: &str = "settings.txt";
const SESSION: &str = "preset-session.txt";
const MAX_RETRY: Duration = Duration::from_secs(60);

// A pipe or device in a damaged profile must never strand Open or Quit.
pub fn read_file(path: &Path) -> io::Result<String> {
    const MAX_BYTES: u64 = 1024 * 1024;
    let file = std::fs::File::options()
        .read(true)
        .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY)
        .open(path)?;
    let metadata = file.metadata()?;
    if !metadata.is_file() || metadata.len() > MAX_BYTES {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "expected a regular file of at most 1 MiB",
        ));
    }
    let mut text = String::new();
    file.take(MAX_BYTES + 1).read_to_string(&mut text)?;
    if text.len() as u64 != metadata.len() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "file changed during read",
        ));
    }
    Ok(text)
}

fn write_state_file(path: &Path, text: &str) -> io::Result<()> {
    match path.symlink_metadata() {
        Ok(m) if !m.is_file() => {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "refusing to replace a non-regular file",
            ));
        }
        Err(e) if e.kind() != io::ErrorKind::NotFound => return Err(e),
        _ => (),
    }
    let dir = path.parent().unwrap_or_else(|| Path::new("."));
    let tmp = tempfile::NamedTempFile::new_in(dir)?;
    tmp.as_file().write_all(text.as_bytes())?;
    // Sync before the rename so a power loss never leaves a staged file
    // that becomes the new settings/session with empty or partial content.
    tmp.as_file().sync_all()?;
    let (_, saved) = tmp.persist(path).map_err(|e| e.error)?;
    // The rename is already in place; fsync the directory for durability,
    // but a directory-fsync failure must not report a successful save as
    // an error.
    let _ = fsync_parent_dir(saved.path());
    Ok(())
}

// After a staged file is renamed into place, fsync the containing
// directory so the new directory entry itself survives a power loss.
// This mirrors the main writer's durability pattern (sync_all before
// persist, then a directory fsync after, commit 3ff6029 on the round
// branch); keep every atomic writer in the host on the same pattern so
// the branches merge cleanly.
pub fn fsync_parent_dir(path: &Path) -> io::Result<()> {
    let dir = path.parent().unwrap_or_else(|| Path::new("."));
    std::fs::File::open(dir)?.sync_all()?;
    Ok(())
}

pub struct SavedState {
    settings: StateFile<GuiSettings>,
    session: StateFile<PresetSession>,
}

struct StateFile<T> {
    value: Option<T>,
    // None protects an unreadable file for this session. An absent file is
    // safe to create and starts with empty text.
    text: Option<String>,
    // Keep an incompatible session at its original path until the user
    // actually edits the fallback. Preserve these bytes before replacing it.
    backup: Option<String>,
    failure: Option<WriteFailure>,
}

struct WriteFailure {
    kind: io::ErrorKind,
    retry_at: Instant,
    delay: Duration,
}

#[derive(Clone, Copy)]
pub enum SaveMode {
    Immediate,
    Periodic(Instant),
}

impl<T: PartialEq> StateFile<T> {
    fn load(path: &Path) -> Self {
        let text = match read_file(path) {
            Ok(text) => Some(text),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Some(String::new()),
            Err(e) => {
                eprintln!("saucefx: preserving unreadable {}: {e}", path.display());
                None
            }
        };
        Self {
            value: None,
            text,
            backup: None,
            failure: None,
        }
    }

    // Compare typed values before formatting all 31 EQ bands. Different
    // edits can also round to the same six decimal places on disk.
    fn save<E>(
        &mut self,
        current: T,
        dir: &Path,
        filename: &str,
        encode: impl FnOnce(&T) -> Result<String, E>,
        mode: SaveMode,
    ) -> Option<String> {
        let previous = self.text.as_mut()?;
        let mut changed = false;
        if self.value.as_ref() != Some(&current) {
            let Ok(text) = encode(&current) else {
                self.value = None;
                // A value that cannot be encoded (e.g. a device name with a
                // line break) would otherwise fail silently forever. Route
                // it through the same backoff machinery as write failures so
                // retries keep running and the error gets logged once per
                // failure kind; the last successfully encoded text stays
                // pending, as with write failures.
                let now = match mode {
                    SaveMode::Immediate => Instant::now(),
                    SaveMode::Periodic(now) => now,
                };
                let delay = match &self.failure {
                    Some(previous) => (previous.delay * 2).min(MAX_RETRY),
                    _ => crate::SAVE_INTERVAL,
                };
                let kind = io::ErrorKind::InvalidData;
                let previous = self.failure.replace(WriteFailure {
                    kind,
                    retry_at: now + delay,
                    delay,
                });
                if previous.is_some_and(|old| old.kind == kind) {
                    return None;
                }
                return Some(format!(
                    "could not encode {filename}: the value is not representable"
                ));
            };
            changed = *previous != text;
            if changed {
                *previous = text;
            }
            self.value = Some(current);
        }
        self.flush(dir, filename, mode, changed)
    }

    fn flush(
        &mut self,
        dir: &Path,
        filename: &str,
        mode: SaveMode,
        changed: bool,
    ) -> Option<String> {
        if !changed {
            let pending = self.failure.as_ref()?;
            if matches!(mode, SaveMode::Periodic(now) if now < pending.retry_at) {
                return None;
            }
        }
        let path = dir.join(filename);
        let text = self.text.as_deref()?;
        let result = (|| {
            if let Some(original) = &self.backup {
                let mut backup = tempfile::Builder::new()
                    .prefix(&format!("{filename}.backup-"))
                    .tempfile_in(dir)?;
                backup.write_all(original.as_bytes())?;
                backup.as_file().sync_all()?;
                let (_, saved) = backup.keep().map_err(|e| e.error)?;
                // The backup is already persisted by the rename; fsync the
                // directory for durability, matching write_state_file's
                // pattern on the round branch, but a directory-fsync failure
                // must not report a successful backup as an error.
                let _ = fsync_parent_dir(&saved);
                self.backup = None;
                eprintln!("saucefx: saved the previous session in {}", saved.display());
            }
            write_state_file(&path, text)
        })();
        let Err(error) = result else {
            self.failure = None;
            return None;
        };
        let now = match mode {
            SaveMode::Immediate => Instant::now(),
            SaveMode::Periodic(now) => now,
        };
        let delay = match &self.failure {
            Some(previous) if !changed => (previous.delay * 2).min(MAX_RETRY),
            _ => crate::SAVE_INTERVAL,
        };
        let kind = error.kind();
        let previous = self.failure.replace(WriteFailure {
            kind,
            retry_at: now + delay,
            delay,
        });
        // tempfile includes a different random file name on each failure.
        if previous.is_some_and(|old| old.kind == kind) {
            return None;
        }
        Some(format!("could not write {}: {error}", path.display()))
    }
}

impl SavedState {
    pub fn load(dir: &Path) -> Self {
        let mut profile = Self {
            settings: StateFile::load(&dir.join(SETTINGS)),
            session: StateFile::load(&dir.join(SESSION)),
        };
        if let Some(text) = profile.session.text.as_deref().filter(|t| !t.is_empty()) {
            match parse_session(text) {
                Ok(session) => profile.session.value = Some(session),
                Err(error) => {
                    eprintln!("saucefx: could not restore {SESSION}: {error:?}");
                    profile.reject_session();
                }
            }
        }
        profile
    }

    pub fn settings(&self) -> Option<GuiSettings> {
        self.settings.text.as_deref().map(parse_settings)
    }

    pub fn session(&self) -> Option<PresetSession> {
        self.session.value.clone()
    }

    // The mixer also checks the physical control ranges after parsing.
    pub fn reject_session(&mut self) {
        if let Some(text) = self.session.text.as_mut().filter(|text| !text.is_empty()) {
            self.session.backup = Some(std::mem::take(text));
            self.session.value = None;
        }
    }

    pub fn session_rejected(&self) -> bool {
        self.session.backup.is_some()
    }

    pub fn settings_saved(&self) -> bool {
        self.settings.value.is_some() && self.settings.failure.is_none()
    }

    pub fn read_failed(&self) -> bool {
        self.settings.text.is_none() || self.session.text.is_none()
    }

    pub fn save(
        &mut self,
        dir: &Path,
        settings: GuiSettings,
        mut session: PresetSession,
        mode: SaveMode,
    ) {
        if let Some(error) = self
            .settings
            .save(settings, dir, SETTINGS, encode_settings, mode)
        {
            eprintln!("saucefx: {error}");
        }
        if self.session_rejected() && self.session.value.is_none() {
            // The host snapshots the restored defaults before any UI edits.
            self.session.value = Some(session);
            return;
        }
        if session.factory_preset.is_none()
            && let Some(previous) = &self.session.value
            && !session.preset_path.is_empty()
            && session.preset_path == previous.preset_path
            && let Some(name) = previous.factory_preset_basename()
            && Path::new(&session.preset_path)
                .file_name()
                .is_some_and(|file| file.eq_ignore_ascii_case(name))
        {
            session.factory_preset = Some(name.to_owned());
        }
        if let Some(error) = self
            .session
            .save(session, dir, SESSION, encode_session, mode)
        {
            eprintln!("saucefx: {error}");
        }
    }

    // Before Open there are no UI edits. Retry only the pending files,
    // without recreating labels or copying controls in the launcher loop.
    // Keep the short launcher timeout until both files have been saved.
    pub fn retry_pending(&mut self, dir: &Path, mode: SaveMode) -> bool {
        if let Some(error) = self.settings.flush(dir, SETTINGS, mode, false) {
            eprintln!("saucefx: {error}");
        }
        if let Some(error) = self.session.flush(dir, SESSION, mode, false) {
            eprintln!("saucefx: {error}");
        }
        self.settings.failure.is_some() || self.session.failure.is_some()
    }
}

#[cfg(test)]
mod saved_state_tests {
    use super::*;
    use saucefx_core::{session::SESSION_MAX_BANDS, settings::ThemeMode};
    use std::fs;
    use std::os::unix::fs::MetadataExt;

    fn session() -> PresetSession {
        PresetSession {
            preset_path: "/presets/Default.fac".into(),
            factory_preset: Some("Default.fac".into()),
            power: true,
            effects: [0.0; 5],
            eq_bands: 1,
            eq_freqs: [100.0; SESSION_MAX_BANDS],
            eq_gains: [0.0; SESSION_MAX_BANDS],
        }
    }

    #[test]
    fn background_retries_back_off_and_new_edits_or_quit_bypass_the_delay() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join(SETTINGS);
        let mut state = SavedState::load(dir.path());
        let mut settings = GuiSettings::default();
        fs::create_dir(&path).unwrap();
        let mut now = Instant::now();
        state.save(
            dir.path(),
            settings.clone(),
            session(),
            SaveMode::Periodic(now),
        );
        assert!(dir.path().join(SESSION).is_file());
        for seconds in [2, 4, 8, 16, 32, 60, 60] {
            let due = now + Duration::from_secs(seconds);
            assert_eq!(state.settings.failure.as_ref().unwrap().retry_at, due);
            assert!(state.retry_pending(
                dir.path(),
                SaveMode::Periodic(due - Duration::from_millis(1)),
            ));
            assert_eq!(state.settings.failure.as_ref().unwrap().retry_at, due);
            state.retry_pending(dir.path(), SaveMode::Periodic(due));
            now = due;
        }
        fs::remove_dir(&path).unwrap();
        settings.theme = ThemeMode::Light;
        state.save(
            dir.path(),
            settings.clone(),
            session(),
            SaveMode::Periodic(now),
        );
        assert!(state.settings.failure.is_none());
        assert_eq!(
            fs::read_to_string(&path).unwrap(),
            encode_settings(&settings).unwrap()
        );
        fs::remove_file(&path).unwrap();
        fs::create_dir(&path).unwrap();
        settings.autostart = false;
        state.save(
            dir.path(),
            settings.clone(),
            session(),
            SaveMode::Periodic(now),
        );
        assert_eq!(
            state.settings.failure.as_ref().unwrap().retry_at,
            now + crate::SAVE_INTERVAL
        );
        fs::remove_dir(&path).unwrap();
        assert!(!state.retry_pending(dir.path(), SaveMode::Immediate));
        assert_eq!(
            fs::read_to_string(&path).unwrap(),
            encode_settings(&settings).unwrap()
        );
    }

    #[test]
    fn a_pending_session_write_keeps_background_retries_running() {
        let dir = tempfile::tempdir().unwrap();
        let mut state = SavedState::load(dir.path());
        let path = dir.path().join(SESSION);
        fs::create_dir(&path).unwrap();
        let now = Instant::now();
        state.save(
            dir.path(),
            GuiSettings::default(),
            session(),
            SaveMode::Periodic(now),
        );
        assert!(state.settings_saved());
        assert!(state.retry_pending(dir.path(), SaveMode::Periodic(now)));
        fs::remove_dir(&path).unwrap();
        assert!(!state.retry_pending(dir.path(), SaveMode::Periodic(now + crate::SAVE_INTERVAL)));
        assert!(path.is_file());
    }

    #[test]
    fn rejected_sessions_stay_intact_on_login_and_quit_until_the_first_edit() {
        for original in ["version=2\nfuture=controls\n", "version=1\neffect0=5\n"] {
            let dir = tempfile::tempdir().unwrap();
            let path = dir.path().join(SESSION);
            fs::write(&path, original).unwrap();
            let mut state = SavedState::load(dir.path());
            let mut mixer = session();
            assert!(state.session().is_none());
            for mode in [
                SaveMode::Immediate,
                SaveMode::Periodic(Instant::now()),
                SaveMode::Immediate,
            ] {
                state.save(dir.path(), GuiSettings::default(), mixer.clone(), mode);
                assert_eq!(fs::read_to_string(&path).unwrap(), original);
            }
            assert!(dir.path().join(SETTINGS).is_file());
            assert_eq!(fs::read_dir(dir.path()).unwrap().count(), 2);
            mixer.power = false;
            for gain in [3.25, -2.5] {
                mixer.eq_gains[0] = gain;
                state.save(
                    dir.path(),
                    GuiSettings::default(),
                    mixer.clone(),
                    SaveMode::Immediate,
                );
                assert_eq!(
                    fs::read_to_string(&path).unwrap(),
                    encode_session(&mixer).unwrap()
                );
            }
            let backups: Vec<_> = fs::read_dir(dir.path())
                .unwrap()
                .flatten()
                .filter(|e| {
                    e.file_name()
                        .to_string_lossy()
                        .starts_with("preset-session.txt.backup-")
                })
                .collect();
            assert_eq!(backups.len(), 1);
            assert_eq!(fs::read_to_string(backups[0].path()).unwrap(), original);
        }
    }

    #[test]
    fn a_missing_factory_preset_can_relocate_again_after_a_later_launch() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join(SESSION);
        let mut mixer = session();
        fs::write(&path, encode_session(&mixer).unwrap()).unwrap();
        let mut state = SavedState::load(dir.path());
        assert!(state.session().is_some());
        mixer.factory_preset = None;
        mixer.eq_gains[0] = 3.25;
        state.save(
            dir.path(),
            GuiSettings::default(),
            mixer.clone(),
            SaveMode::Immediate,
        );
        let restored = SavedState::load(dir.path()).session().unwrap();
        assert_eq!(restored.factory_preset_basename(), Some("Default.fac"));
        assert_eq!(restored.eq_gains[0], 3.25);
        mixer.preset_path = "/custom/Default.fac".to_string();
        state.save(
            dir.path(),
            GuiSettings::default(),
            mixer,
            SaveMode::Immediate,
        );
        assert_eq!(
            SavedState::load(dir.path())
                .session()
                .unwrap()
                .factory_preset,
            None
        );
    }

    #[test]
    fn unreadable_profile_data_survives_autosave_and_quit() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("settings.txt");
        let original = b"theme=light\noutput-device=\xff\n";
        fs::write(&path, original).unwrap();
        let mut last = SavedState::load(dir.path());
        last.save(
            dir.path(),
            GuiSettings::default(),
            session(),
            SaveMode::Immediate,
        );
        let settings = GuiSettings {
            autostart: false,
            ..GuiSettings::default()
        };
        last.save(dir.path(), settings, session(), SaveMode::Immediate);
        assert_eq!(fs::read(path).unwrap(), original);
        assert!(dir.path().join("preset-session.txt").is_file());
    }

    #[test]
    fn restoring_unchanged_files_preserves_both_inodes() {
        let dir = tempfile::tempdir().unwrap();
        let saved = GuiSettings::default();
        let settings_path = dir.path().join("settings.txt");
        let session_path = dir.path().join("preset-session.txt");
        fs::write(&settings_path, encode_settings(&saved).unwrap()).unwrap();
        fs::write(&session_path, encode_session(&session()).unwrap()).unwrap();
        let settings_id = fs::metadata(&settings_path).unwrap().ino();
        let session_id = fs::metadata(&session_path).unwrap().ino();
        let mut last = SavedState::load(dir.path());
        last.save(dir.path(), saved.clone(), session(), SaveMode::Immediate);
        assert_eq!(fs::metadata(&settings_path).unwrap().ino(), settings_id);
        assert_eq!(fs::metadata(&session_path).unwrap().ino(), session_id);

        let mut preset = session();
        preset.eq_gains[0] = -3.5;
        last.save(dir.path(), saved, preset.clone(), SaveMode::Immediate);
        assert_eq!(fs::metadata(&settings_path).unwrap().ino(), settings_id);
        assert_eq!(
            fs::read_to_string(session_path).unwrap(),
            encode_session(&preset).unwrap()
        );
    }

    #[test]
    fn unchanged_values_skip_encoding_and_equivalent_text_skips_replacement() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("preset-session.txt");
        let mut last = SavedState::load(dir.path());
        let mut preset = session();
        last.save(
            dir.path(),
            GuiSettings::default(),
            preset.clone(),
            SaveMode::Immediate,
        );
        let original = fs::metadata(&path).unwrap().ino();
        preset.effects[0] = f32::EPSILON;
        last.save(
            dir.path(),
            GuiSettings::default(),
            preset.clone(),
            SaveMode::Immediate,
        );
        assert_eq!(fs::metadata(&path).unwrap().ino(), original);
        last.session.save(
            preset,
            dir.path(),
            "preset-session.txt",
            |_| -> Result<String, ()> { panic!("re-encoded unchanged EQ") },
            SaveMode::Periodic(Instant::now()),
        );
    }

    #[test]
    fn missing_parent_logs_once_despite_random_temporary_names() {
        let dir = tempfile::tempdir().unwrap();
        let missing = dir.path().join("missing");
        let mut file = StateFile::load(&missing.join(SETTINGS));
        let mut save = || {
            file.save(
                GuiSettings::default(),
                &missing,
                "settings.txt",
                encode_settings,
                SaveMode::Immediate,
            )
            .is_some()
        };
        assert!(save());
        assert!(!save());
        fs::create_dir(&missing).unwrap();
        assert!(!save());
        assert!(missing.join("settings.txt").is_file());
    }

    #[test]
    fn persistent_failures_retry_and_log_once_until_recovery() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("settings.txt");
        let mut file = StateFile::load(&path);
        fs::create_dir(&path).unwrap();
        let mut save = |settings| {
            file.save(
                settings,
                dir.path(),
                "settings.txt",
                encode_settings,
                SaveMode::Immediate,
            )
            .is_some()
        };
        let mut settings = GuiSettings::default();
        assert!(save(settings.clone()));
        assert!(!save(settings.clone()));
        settings.autostart = false;
        assert!(!save(settings.clone()));
        fs::remove_dir(&path).unwrap();
        assert!(!save(settings.clone()));
        assert_eq!(
            fs::read_to_string(&path).unwrap(),
            encode_settings(&settings).unwrap()
        );
        fs::remove_file(&path).unwrap();
        fs::create_dir(&path).unwrap();
        assert!(save(GuiSettings::default()));
    }

    #[test]
    fn reverting_an_edit_after_a_failed_write_restores_a_missing_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("settings.txt");
        let mut last = SavedState::load(dir.path());
        let mut settings = GuiSettings::default();
        last.save(dir.path(), settings.clone(), session(), SaveMode::Immediate);
        fs::remove_file(&path).unwrap();
        fs::create_dir(&path).unwrap();
        settings.theme = ThemeMode::Light;
        last.save(dir.path(), settings.clone(), session(), SaveMode::Immediate);
        fs::remove_dir(&path).unwrap();
        settings.theme = ThemeMode::Dark;
        last.save(dir.path(), settings.clone(), session(), SaveMode::Immediate);
        assert_eq!(
            fs::read_to_string(path).unwrap(),
            encode_settings(&settings).unwrap()
        );
    }

    #[test]
    fn settings_and_session_recover_independently_after_write_and_encoding_failures() {
        let dir = tempfile::tempdir().unwrap();
        let settings_path = dir.path().join("settings.txt");
        let session_path = dir.path().join("preset-session.txt");
        let mut last = SavedState::load(dir.path());
        let mut settings = GuiSettings::default();
        let mut preset = session();
        last.save(
            dir.path(),
            settings.clone(),
            preset.clone(),
            SaveMode::Immediate,
        );
        let previous = fs::read_to_string(&session_path).unwrap();

        fs::remove_file(&settings_path).unwrap();
        fs::create_dir(&settings_path).unwrap();
        settings.theme = ThemeMode::Light;
        preset.eq_gains[0] = 3.25;
        last.save(
            dir.path(),
            settings.clone(),
            preset.clone(),
            SaveMode::Immediate,
        );
        let updated = fs::read_to_string(&session_path).unwrap();
        assert_ne!(updated, previous);
        assert_eq!(updated, encode_session(&preset).unwrap());

        fs::remove_dir(&settings_path).unwrap();
        preset.preset_path.push('\n');
        last.save(
            dir.path(),
            settings.clone(),
            preset.clone(),
            SaveMode::Immediate,
        );
        assert_eq!(fs::read_to_string(&session_path).unwrap(), updated);
        assert_eq!(
            fs::read_to_string(&settings_path).unwrap(),
            encode_settings(&settings).unwrap()
        );

        preset.preset_path.pop();
        preset.power = false;
        last.save(dir.path(), settings, preset.clone(), SaveMode::Immediate);
        assert_eq!(
            fs::read_to_string(&session_path).unwrap(),
            encode_session(&preset).unwrap()
        );
    }
}
