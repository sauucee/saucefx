//! .fac library scanning, mirroring the reference `findPresets()`:
//! the factory library directory first, then the user's imported presets,
//! each sorted case-insensitively by file name.

use std::path::{Path, PathBuf};

use saucefx_core::state::{BAND_COUNT, EFFECT_COUNT};
use saucefx_ui::binding::PresetFixture;

/// The factory .fac library: launch override, source checkout, installed data.
pub fn library_dir(root: Option<&Path>, exe: Option<&Path>) -> PathBuf {
    if let Some(root) = root {
        return root.join("presets").join("Factsoft");
    }
    if let Some(exe) = exe {
        for current in exe.ancestors().skip(1) {
            let candidate = current.join("presets").join("Factsoft");
            if candidate.is_dir() {
                return candidate;
            }
        }
        // Installed layouts, including Flatpak's /app/bin and /app/share.
        for current in exe.ancestors().skip(1) {
            let candidate = current.join("share/saucefx/presets/Factsoft");
            if candidate.is_dir() {
                return candidate;
            }
        }
    }
    PathBuf::from("/usr/share/saucefx")
        .join("presets")
        .join("Factsoft")
}

/// Read a complete value and its expected field label. The native reader
/// stores integers as signed 32-bit values and reals as single precision.
fn labeled_value<T: std::str::FromStr>(
    lines: &mut std::str::Lines<'_>,
    label: &str,
) -> Result<T, &'static str> {
    let line = lines.next().ok_or("preset ends early")?;
    let (value, seen) = line.split_once(':').ok_or("missing preset field label")?;
    if seen.trim_ascii() != label {
        return Err("unexpected line in the preset structure");
    }
    value
        .trim_ascii()
        .parse()
        .map_err(|_| "invalid preset value")
}

fn bounded_int(
    lines: &mut std::str::Lines<'_>,
    label: &str,
    range: std::ops::RangeInclusive<i32>,
) -> Result<i32, &'static str> {
    let value = labeled_value(lines, label)?;
    if !range.contains(&value) {
        return Err("preset integer is out of range");
    }
    Ok(value)
}

/// Keep limits in sync with Valsfile.cpp and DfxDspPreset.cpp. Validate
/// before offering or importing a preset, including every field the engine
/// needs to decode a complete effect and EQ snapshot.
pub fn validate_fac_structure(text: &str) -> Result<(), &'static str> {
    if text
        .lines()
        .any(|line| line.len() >= 512 || line.contains(['\0', '\r']))
    {
        return Err("preset line is too long or contains an invalid character");
    }
    let mut lines = text.lines();
    if lines.next().map(str::trim_ascii) != Some("CLASS1 : Effect Type") {
        return Err("the CLASS1 header line is missing");
    }
    let version = labeled_value::<f32>(&mut lines, "Version")?;
    if !(9.0..=100.0).contains(&version) {
        return Err("unsupported preset version");
    }
    lines.next().ok_or("preset name line is missing")?;
    let double = bounded_int(&mut lines, "Double Params Flag", 0..=1)? == 1;
    let elements = bounded_int(&mut lines, "Total number of elements", 0..=8)?;
    for main in 0..6 {
        bounded_int(&mut lines, &format!("Main {main}"), 0..=127)?;
        if double {
            bounded_int(&mut lines, &format!("Main_2 {main}"), 0..=127)?;
        }
    }
    for element in 0..elements {
        bounded_int(&mut lines, "Element Number", element..=element)?;
        for param in 0..7 {
            labeled_value::<i32>(&mut lines, &format!("Param {param}"))?;
            if double {
                labeled_value::<i32>(&mut lines, &format!("Param_2 {param}"))?;
            }
        }
    }

    // The first six integers store five effect switches and headphone mode.
    let integers = bounded_int(
        &mut lines,
        "Number of Application Dependent Integers",
        6..=1024,
    )?;
    let reals = bounded_int(
        &mut lines,
        "Number of Application Dependent Reals",
        0..=1024,
    )?;
    let strings = bounded_int(
        &mut lines,
        "Number of Application Dependent Strings",
        0..=1024,
    )?;
    for integer in 0..integers {
        let value = labeled_value::<i32>(&mut lines, &format!("Integer[{integer}]"))?;
        if integer < 6 && !matches!(value, 0 | 1) {
            return Err("invalid preset switch");
        }
    }
    for real in 0..reals {
        if !labeled_value::<f32>(&mut lines, &format!("Real[{real}]"))?.is_finite() {
            return Err("invalid application real value");
        }
    }
    for string in 0..strings {
        if lines.next().ok_or("missing string header")?.trim_ascii() != format!("String[{string}]:")
        {
            return Err("unexpected string header");
        }
        lines.next().ok_or("missing string value")?;
    }

    let bands = bounded_int(&mut lines, "Number of EQ Bands", 1..=32)?;
    bounded_int(&mut lines, "On/Off Flag", 0..=1)?;
    for band in 1..=bands {
        if lines.next().ok_or("missing band header")?.trim_ascii() != format!("Band {band}") {
            return Err("band blocks do not match the declared count");
        }
        let cf = labeled_value::<f32>(&mut lines, "CF")?;
        let gain = labeled_value::<f32>(&mut lines, "Boost/Cut")?;
        if !(10.0..=21000.0).contains(&cf) || !(-12.0..=12.0).contains(&gain) {
            return Err("EQ band value is out of range");
        }
    }
    if lines.any(|line| !line.trim_ascii().is_empty()) {
        return Err("unexpected lines at the end of the preset");
    }
    Ok(())
}

/// Keep the validated bytes so import and export can publish that same snapshot.
pub fn read_validated_preset(path: &Path) -> Option<String> {
    use std::io::Read;
    const MAX: u64 = 1024 * 1024;
    let mut text = String::new();
    use std::os::unix::fs::OpenOptionsExt;
    use std::os::unix::io::AsRawFd;
    let file = std::fs::OpenOptions::new()
        .read(true)
        // Refuse a symlink at the final path component: a link planted in a
        // scanned or imported directory must not be followed to a
        // valid-looking .fac elsewhere and copied under the link's name.
        // O_NOFOLLOW makes the open fail (ELOOP) instead of chasing it.
        .custom_flags(libc::O_NONBLOCK | libc::O_NOFOLLOW)
        .open(path)
        .ok()?;
    // The fd is already open, so a race that swaps the path afterwards
    // cannot redirect the read. Confirm the opened inode itself is a
    // regular file (not a fifo, device or socket that slipped past the
    // metadata() check above) before reading it.
    let mut st = unsafe { std::mem::zeroed::<libc::stat>() };
    if unsafe { libc::fstat(file.as_raw_fd(), &mut st) } != 0 || !libc::S_ISREG(st.st_mode) {
        return None;
    }
    if !file.metadata().ok()?.is_file() {
        return None;
    }
    file.take(MAX + 1).read_to_string(&mut text).ok()?;
    (text.len() as u64 <= MAX && validate_fac_structure(&text).is_ok()).then_some(text)
}

/// The preset name is the third line. Use the bytes we already validated
/// for both the menu and import so neither requires a second DSP parse.
fn display_name(path: &Path, text: &str) -> String {
    let name = text.lines().nth(2).unwrap_or_default().trim();
    if name.is_empty() {
        path.file_stem()
            .unwrap_or_default()
            .to_string_lossy()
            .into_owned()
    } else {
        name.to_owned()
    }
}

fn fixture(path: &Path, factory: bool) -> Option<PresetFixture> {
    if !path.extension()?.eq_ignore_ascii_case("fac") || !path.is_file() {
        return None;
    }
    // A lossy UTF-8 conversion can select another file. A line break would
    // prevent saving every later mixer edit in the line-based session file.
    let Some(identity) = path.to_str().filter(|s| !s.contains(['\r', '\n', '\0'])) else {
        eprintln!("saucefx: cannot restore preset path {path:?}. Rename the file or import it.");
        return None;
    };
    let text = read_validated_preset(path)?;
    // The engine loads the actual effect and EQ values on selection.
    Some(PresetFixture {
        label: display_name(path, &text),
        factory,
        effects: [0.0; EFFECT_COUNT],
        eq: [0.0; BAND_COUNT],
        path: identity.to_owned(),
    })
}

fn scan_dir(dir: &Path, factory: bool) -> Vec<PresetFixture> {
    let mut out = Vec::new();
    let Ok(entries) = std::fs::read_dir(dir) else {
        return out;
    };
    out.extend(
        entries
            .flatten()
            .filter_map(|entry| fixture(&entry.path(), factory)),
    );
    out.sort_by_cached_key(|preset| {
        Path::new(&preset.path)
            .file_name()
            .unwrap_or_default()
            .to_string_lossy()
            .to_lowercase()
    });
    out
}

/// Factory library first, then the user's imported presets.
pub fn scan(factory_dir: &Path, user_dir: &Path) -> Vec<PresetFixture> {
    let mut out = scan_dir(factory_dir, true);
    out.extend(scan_dir(user_dir, false));
    out
}

/// Keep factory relocation and the selected preset's reset baseline working
/// without loading every imported preset for a background-only login.
pub fn scan_for_login(
    factory_dir: &Path,
    user_dir: &Path,
    selected: Option<&Path>,
) -> Vec<PresetFixture> {
    let mut out = scan_dir(factory_dir, true);
    if out.is_empty() {
        return scan_dir(user_dir, false);
    }
    if let Some(path) = selected
        && path.parent() == Some(user_dir)
        && let Some(row) = fixture(path, false)
    {
        out.push(row);
    }
    out
}

/// Fit the dialog's 80-character limit and the Linux filename limit,
/// reserving space for the entire suffix and the extension before trimming.
fn name_with_suffix(base: &str, suffix: &str) -> String {
    let bytes = 255 - ".fac".len() - suffix.len();
    let mut name = String::new();
    for ch in base.chars().take(80 - suffix.chars().count()) {
        if name.len() + ch.len_utf8() > bytes {
            break;
        }
        name.push(ch);
    }
    name.truncate(name.trim_end().len());
    name.push_str(suffix);
    name
}

/// Sanitize Save, Import and Export filenames. An empty result means invalid.
pub fn sanitized_preset_name(raw: &str) -> String {
    let clean: String = raw
        .trim()
        .chars()
        .map(|ch| match ch {
            '/' | '\\' | ':' | '*' | '?' | '"' | '<' | '>' | '|' => '_',
            ch if ch.is_control() => ' ',
            ch => ch,
        })
        .collect();
    let name = name_with_suffix(clean.trim(), "");
    if name == "." || name == ".." {
        return String::new();
    }
    name
}

/// The display-name-uniqueness path from `uniqueCustomPresetName` in
/// Main.cpp: neither an existing user file nor any catalog display name
/// (case-insensitive) may be shadowed, so colliding names get
/// `" (2)"`…" (999)"` suffixes and a hex timestamp as the last resort.
pub fn unique_custom_preset_name(base: &str, user_dir: &Path, display_labels: &[String]) -> String {
    let is_taken = |name: &str| -> bool {
        let lower = name.to_lowercase();
        user_dir
            .join(format!("{name}.fac"))
            .symlink_metadata()
            .is_ok()
            || display_labels
                .iter()
                .any(|label| label.trim().to_lowercase() == lower)
    };
    if !is_taken(base) {
        return base.to_string();
    }
    for n in 2..1000 {
        let candidate = name_with_suffix(base, &format!(" ({n})"));
        if !is_taken(&candidate) {
            return candidate;
        }
    }
    let stamp = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|elapsed| elapsed.as_millis() as u64)
        .unwrap_or(0);
    name_with_suffix(base, &format!(" {stamp:x}"))
}

pub struct ImportOutcome {
    pub imported: usize,
    pub skipped: usize,
    pub failed: usize,
    pub last: Option<PathBuf>,
}

/// Mirror of `importPresets(files)` in Main.cpp: copy the selected .fac
/// files into the user preset directory, skipping case-insensitive display
/// duplicates and unreadable files.
pub fn import_preset_files(
    entries: &[PathBuf],
    user_dir: &Path,
    existing_labels: &[String],
) -> ImportOutcome {
    let mut existing: Vec<String> = existing_labels
        .iter()
        .map(|label| label.trim().to_lowercase())
        .collect();
    let mut outcome = ImportOutcome {
        imported: 0,
        skipped: 0,
        failed: 0,
        last: None,
    };
    if !entries.is_empty() && std::fs::create_dir_all(user_dir).is_err() {
        outcome.failed = entries.len();
        return outcome;
    }
    for source in entries {
        // Derive the label, check duplicates and stage the copy from a single
        // read, even when the source is replaced during an import.
        let Some(text) = read_validated_preset(source) else {
            outcome.failed += 1;
            continue;
        };
        let name = display_name(source, &text);
        if existing.contains(&name.to_lowercase()) {
            outcome.skipped += 1;
            continue;
        }
        let mut safe_name = sanitized_preset_name(&name);
        if safe_name.is_empty() {
            safe_name = "Preset".to_string();
        }
        let mut target = user_dir.join(format!("{safe_name}.fac"));
        let mut n = 2;
        // Publish exactly the bytes we validated, and never overwrite an
        // existing preset, even if another process creates it during import.
        let written = (|| -> std::io::Result<()> {
            use std::io::Write;
            let mut staged = tempfile::NamedTempFile::new_in(user_dir)?;
            staged.write_all(text.as_bytes())?;
            staged.as_file().sync_all()?;
            loop {
                match staged.persist_noclobber(&target) {
                    Ok(_) => {
                        // The file is already persisted by the rename; fsync
                        // the directory for durability, matching
                        // saved_state.rs's pattern, but a directory-fsync
                        // failure must not report a successful import as a
                        // failure.
                        let _ = crate::saved_state::fsync_parent_dir(&target);
                        return Ok(());
                    }
                    Err(error) if error.error.kind() == std::io::ErrorKind::AlreadyExists => {
                        staged = error.file;
                        let next = name_with_suffix(&safe_name, &format!(" {n}"));
                        target = user_dir.join(format!("{next}.fac"));
                        n += 1;
                    }
                    Err(error) => return Err(error.error),
                }
            }
        })();
        if written.is_err() {
            outcome.failed += 1;
            continue;
        }
        existing.push(name.to_lowercase());
        outcome.last = Some(target);
        outcome.imported += 1;
    }
    outcome
}

/// The composite import toast, mirroring `importPresets`' message assembly
/// in Main.cpp ("Imported N presets", ", skipped N duplicates",
/// ", N not readable", or "No presets imported.").
pub fn import_outcome_message(outcome: &ImportOutcome) -> String {
    let mut message = String::new();
    if outcome.imported > 0 {
        message.push_str(&format!(
            "Imported {} {}",
            outcome.imported,
            if outcome.imported == 1 {
                "preset"
            } else {
                "presets"
            }
        ));
    }
    if outcome.skipped > 0 {
        if !message.is_empty() {
            message.push_str(", ");
        }
        message.push_str(&format!(
            "skipped {} {}",
            outcome.skipped,
            if outcome.skipped == 1 {
                "duplicate"
            } else {
                "duplicates"
            }
        ));
    }
    if outcome.failed > 0 {
        if !message.is_empty() {
            message.push_str(", ");
        }
        message.push_str(&format!("{} not readable", outcome.failed));
    }
    if message.is_empty() {
        message.push_str("No presets imported.");
    }
    message
}

/// The suggested save target for the export chooser
/// (`chooseExportPreset` in Main.cpp): the selected preset's display name
/// in the home directory, "SauceFX" when the label is empty.
pub fn export_suggested_file(label: &str, home: &Path) -> PathBuf {
    let name = sanitized_preset_name(label);
    let name = if name.is_empty() { "SauceFX" } else { &name };
    home.join(format!("{name}.fac"))
}

/// The export toast (`exportCurrentPreset` in Main.cpp):
/// "Exported <file name>" on success, "Export failed: <full path>" otherwise.
pub fn export_message(target: &Path, ok: bool) -> String {
    if ok {
        let name = target
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
            .unwrap_or_default();
        format!("Exported {name}")
    } else {
        format!("Export failed: {}", target.to_string_lossy())
    }
}

#[cfg(test)]
mod tests {

    /// A minimal well-formed preset in the exact line grammar the engine's
    /// writer produces (mirrors `presets/Factsoft/Default.fac`).
    fn valid_fac() -> String {
        let mut lines: Vec<String> = [
            "CLASS1 : Effect Type",
            "9: Version",
            "Default",
            "0: Double Params Flag",
            "1: Total number of elements",
            "0: Main 0",
            "0: Main 1",
            "0: Main 2",
            "0: Main 3",
            "0: Main 4",
            "0: Main 5",
            "0: Element Number",
            "   0: Param 0",
            "   0: Param 1",
            "   0: Param 2",
            "   0: Param 3",
            "   0: Param 4",
            "   0: Param 5",
            "   0: Param 6",
            "7: Number of Application Dependent Integers",
            "0: Number of Application Dependent Reals",
            "0: Number of Application Dependent Strings",
            "1: Integer[0]",
            "1: Integer[1]",
            "1: Integer[2]",
            "1: Integer[3]",
            "1: Integer[4]",
            "0: Integer[5]",
            "2: Integer[6]",
            "10: Number of EQ Bands",
            "1: On/Off Flag",
        ]
        .iter()
        .map(|line| line.to_string())
        .collect();
        for band in 1..=10 {
            lines.push(format!("Band {band}"));
            lines.push(format!("   {}: CF", band * 55));
            lines.push("   0: Boost/Cut".to_string());
        }
        let mut text = lines.join("\n");
        text.push('\n');
        text
    }

    #[test]
    fn the_menu_only_offers_paths_that_can_restore_the_same_file() {
        use std::os::unix::ffi::OsStrExt;
        let tmp = tempfile::tempdir().unwrap();
        let user = tmp.path();
        let filename = user.join("Night\nMix.fac");
        for path in [
            filename.clone(),
            user.join("Night\rMix.fac"),
            user.join(std::ffi::OsStr::from_bytes(b"Evening\xff.fac")),
        ] {
            std::fs::write(path, valid_fac().replace("Default", "Night Mix")).unwrap();
        }
        assert!(scan_dir(user, false).is_empty());
        // Import can still read these files into a usable library path.
        let imported = import_preset_files(&[filename], user, &[]);
        assert_eq!(imported.imported, 1);
        let catalog = scan_dir(user, false);
        assert_eq!(catalog.len(), 1);
        assert_eq!(Path::new(&catalog[0].path), user.join("Night Mix.fac"));
    }

    #[test]
    fn a_well_formed_preset_passes_structure_validation() {
        assert_eq!(validate_fac_structure(&valid_fac()), Ok(()));
    }

    #[test]
    fn reject_controls_the_engine_cannot_apply() {
        for (old, new) in [
            ("0: Main 3", "128: Main 3"),
            ("1: On/Off Flag\n", ""),
            ("1: On/Off Flag", "2: On/Off Flag"),
            ("1: On/Off Flag", "NaN: On/Off Flag"),
            ("1: Integer[0]", "2: Integer[0]"),
            ("0: Double Params Flag", "1: Double Params Flag"),
            ("9: Version", "101: Version"),
            ("0: Param 3", "4294967296: Param 3"),
            ("Default", "Bad\0name"),
        ] {
            assert!(
                validate_fac_structure(&valid_fac().replace(old, new)).is_err(),
                "{old:?} => {new:?}"
            );
        }
        let short = valid_fac()
            .replace(
                "7: Number of Application Dependent Integers",
                "5: Number of Application Dependent Integers",
            )
            .replace("0: Integer[5]\n2: Integer[6]\n", "");
        assert!(validate_fac_structure(&short).is_err());
        for flag in [0, 1] {
            let data = valid_fac()
                .replace("1: On/Off Flag", &format!("{flag}: On/Off Flag"))
                .replace("0: Main 3", "127: Main 3");
            // The boundary values must actually be present: a drifted
            // replace target would leave `data` equal to the unmodified
            // fixture and pass without exercising either boundary.
            assert!(
                data.contains(&format!("{flag}: On/Off Flag")),
                "On/Off Flag boundary value {flag} is in the preset"
            );
            assert!(
                data.contains("127: Main 3"),
                "the maximum Main 3 value is in the preset"
            );
            assert_eq!(validate_fac_structure(&data), Ok(()));
        }
    }

    #[test]
    fn unicode_filenames_fit_with_extensions_and_duplicate_suffixes() {
        let dir = tempfile::tempdir().unwrap();
        for raw in ["🎧".repeat(80), "音".repeat(80), "a".repeat(80)] {
            let base = sanitized_preset_name(&raw);
            assert!(raw.starts_with(&base) && !base.is_empty());
            assert!(base.len() + ".fac".len() <= 255);
            let next = unique_custom_preset_name(&base, dir.path(), std::slice::from_ref(&base));
            assert!(next.ends_with(" (2)"));
            assert!(next.chars().count() <= 80 && next.len() + ".fac".len() <= 255);
            assert_eq!(sanitized_preset_name(&next), next);
        }
    }

    #[test]
    fn optional_sections_and_long_names_follow_native_line_limits() {
        let preset = valid_fac()
            .replace("Default", &"音".repeat(170))
            .replace(
                "0: Number of Application Dependent Reals",
                "1: Number of Application Dependent Reals",
            )
            .replace(
                "0: Number of Application Dependent Strings",
                "1: Number of Application Dependent Strings",
            )
            .replace(
                "10: Number of EQ Bands",
                "5e-01: Real[0]\nString[0]:\nhello\n10: Number of EQ Bands",
            )
            .replace('\n', "\r\n");
        assert_eq!(validate_fac_structure(&preset), Ok(()));
        for invalid in [
            preset.replace("hello", &"x".repeat(512)),
            preset.replace("hello", "a\rb"),
            preset.replace("String[0]:", "String[1]:"),
            preset.replace("5e-01", "NaN"),
            preset.replace("55: CF", "99999: CF"),
            preset.replace("10: Number of EQ Bands", "33: Number of EQ Bands"),
        ] {
            assert!(validate_fac_structure(&invalid).is_err());
        }
    }

    #[test]
    fn concurrent_imports_publish_only_complete_files_and_keep_existing_entries() {
        let dir = tempfile::tempdir().unwrap();
        let user = dir.path().join("user");
        std::fs::create_dir(&user).unwrap();
        let raw = "🎧".repeat(80);
        let base = sanitized_preset_name(&raw);
        let taken = user.join(format!("{base}.fac"));
        let missing = dir.path().join("missing.fac");
        std::os::unix::fs::symlink(&missing, &taken).unwrap();
        assert!(unique_custom_preset_name(&base, &user, &[]).ends_with(" (2)"));
        let source = dir.path().join("source.fac");
        let expected = valid_fac().replace("Default", &raw);
        std::fs::write(&source, &expected).unwrap();
        let barrier = std::sync::Barrier::new(4);
        let mut published = std::thread::scope(|scope| {
            let runs: Vec<_> = (0..4)
                .map(|_| {
                    scope.spawn(|| {
                        barrier.wait();
                        let result = import_preset_files(std::slice::from_ref(&source), &user, &[]);
                        assert_eq!((result.imported, result.failed), (1, 0));
                        result.last.unwrap()
                    })
                })
                .collect();
            runs.into_iter()
                .map(|run| run.join().unwrap())
                .collect::<Vec<_>>()
        });
        published.sort();
        published.dedup();
        assert_eq!(published.len(), 4);
        for file in published {
            assert_eq!(read_validated_preset(&file).unwrap(), expected);
        }
        assert!(taken.is_symlink() && !missing.exists());
        assert_eq!(std::fs::read_dir(&user).unwrap().count(), 5);
    }

    /// Regression lock for the O_NOFOLLOW + fstat guard in
    /// `read_validated_preset`. A symlink planted in a scanned or imported
    /// directory points at a valid `.fac` elsewhere; the final-component
    /// O_NOFOLLOW must make the open fail (ELOOP) so the outside file is
    /// never read, offered, or copied under the link's name. Without the
    /// guard the open would chase the link and the assertions below would
    /// see the outside contents, so this test fails on the unguarded code.
    ///
    /// Residual risk (deliberately NOT fixed here): O_NOFOLLOW only covers
    /// the final path component. A symlinked intermediate directory in the
    /// path (e.g. a user preset dir that is itself a link) is still followed
    /// by the kernel during resolution.
    #[test]
    fn a_symlink_pointing_outside_is_never_read_or_imported() {
        let dir = tempfile::tempdir().unwrap();
        let user = dir.path().join("user");
        let outside = dir.path().join("outside");
        std::fs::create_dir(&user).unwrap();
        std::fs::create_dir(&outside).unwrap();

        // A valid preset with a distinctive name that lives OUTSIDE the user
        // directory. The link below points at it.
        let real = outside.join("Real.fac");
        let secret = valid_fac().replace("Default", "SecretOutside");
        std::fs::write(&real, &secret).unwrap();

        // Plant a symlink in the scanned user directory whose final component
        // resolves to the outside file.
        let link = user.join("Planted.fac");
        std::os::unix::fs::symlink(&real, &link).unwrap();

        // Direct read: O_NOFOLLOW must refuse the link, not chase it.
        assert_eq!(
            read_validated_preset(&link),
            None,
            "a final-component symlink must not be followed to the outside file"
        );

        // Scan: the planted link must not appear as a menu entry, so the
        // outside file's contents are never offered under the link's name.
        let scanned = scan(&outside, &user);
        assert!(
            !scanned.iter().any(|p| p.path == link.to_string_lossy()),
            "the planted symlink must not be offered as a preset"
        );
        assert!(
            !scanned.iter().any(|p| p.label == "SecretOutside"),
            "the outside file's contents must not leak through the link"
        );

        // Import: feeding the symlink as a source must count as a failure and
        // copy nothing, so the outside file is never published into the library.
        let outcome = import_preset_files(std::slice::from_ref(&link), &user, &[]);
        assert_eq!(outcome.imported, 0, "a symlinked source must not import");
        assert_eq!(outcome.failed, 1, "the refused link counts as failed");
        assert_eq!(outcome.last, None);
        assert!(
            std::fs::read_dir(&user).unwrap().next().is_none(),
            "nothing is copied for a refused symlink"
        );

        // The guard must not break ordinary files: a regular .fac still reads.
        let plain = user.join("Plain.fac");
        std::fs::write(&plain, valid_fac()).unwrap();
        assert_eq!(read_validated_preset(&plain).unwrap(), valid_fac());
    }

    #[test]
    fn saved_fractional_gains_remain_selectable() {
        let text = valid_fac().replacen("0: Boost/Cut", "0.6: Boost/Cut", 1);
        assert_ne!(text, valid_fac());
        assert_eq!(validate_fac_structure(&text), Ok(()));
        for invalid in ["NaN", "inf", "13"] {
            assert!(
                validate_fac_structure(
                    &text.replace("0.6: Boost/Cut", &format!("{invalid}: Boost/Cut"))
                )
                .is_err()
            );
        }
    }

    #[test]
    fn a_shifted_band_block_is_rejected_as_malformed() {
        // The corruption demonstrated on 2026-11-21: duplicated CF/Boost-Cut
        // lines inside one band block shift every later line; the legacy
        // parser accepted the file and applied a wild +21 dB gain.
        let malformed =
            valid_fac().replacen("Band 5\n", "   416.5: CF\n   0: Boost/Cut\nBand 5\n", 1);
        assert_eq!(malformed.lines().count(), valid_fac().lines().count() + 2);
        assert!(validate_fac_structure(&malformed).is_err());
    }

    #[test]
    fn an_element_count_beyond_the_format_is_rejected() {
        let malformed = valid_fac().replace(
            "1: Total number of elements",
            "1000: Total number of elements",
        );
        assert!(validate_fac_structure(&malformed).is_err());
    }

    #[test]
    fn a_missing_class1_header_is_rejected() {
        let malformed = valid_fac().replacen("CLASS1 : Effect Type\n", "", 1);
        assert!(validate_fac_structure(&malformed).is_err());
    }

    #[test]
    fn a_missing_version_line_is_rejected() {
        let malformed = valid_fac().replacen("9: Version\n", "", 1);
        assert!(validate_fac_structure(&malformed).is_err());
    }

    #[test]
    fn a_shifted_element_section_is_rejected() {
        // One extra Param line after the element header shifts every later
        // Param line: the same corruption class as the shifted band block.
        let malformed = valid_fac().replacen(
            "0: Element Number\n",
            "0: Element Number\n   0: Param 0\n",
            1,
        );
        assert!(validate_fac_structure(&malformed).is_err());
    }

    #[test]
    fn a_missing_integer_value_is_rejected() {
        // The declared integer count no longer matches the value lines that
        // follow, which is how lost or duplicated lines announce themselves.
        let malformed = valid_fac().replacen("0: Integer[5]\n", "", 1);
        assert!(validate_fac_structure(&malformed).is_err());
    }

    #[test]
    fn every_factory_preset_passes_structure_validation() {
        // Regression lock over the real shipped library: the validator must
        // accept every factory file, so strictness cannot break the catalog.
        let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../presets/Factsoft");
        let mut checked = 0;
        for entry in std::fs::read_dir(&dir).expect("factory preset library exists") {
            let path = entry.expect("readable factory entry").path();
            if path
                .extension()
                .is_some_and(|ext| ext.eq_ignore_ascii_case("fac"))
            {
                let text = std::fs::read_to_string(&path).expect("factory preset is text");
                assert_eq!(
                    validate_fac_structure(&text),
                    Ok(()),
                    "factory preset {} must stay structurally valid",
                    path.display()
                );
                checked += 1;
            }
        }
        assert!(
            checked >= 13,
            "expected the 13 factory presets, found {checked}"
        );
    }

    #[test]
    fn scan_skips_malformed_presets() {
        let dir = std::env::temp_dir().join("saucefx-scan-guard");
        let _ = std::fs::remove_dir_all(&dir);
        let factory = dir.join("factory");
        std::fs::create_dir_all(&factory).unwrap();
        std::fs::write(factory.join("Good.fac"), valid_fac()).unwrap();
        let shifted =
            valid_fac().replacen("Band 5\n", "   416.5: CF\n   0: Boost/Cut\nBand 5\n", 1);
        std::fs::write(factory.join("Broken.fac"), shifted).unwrap();

        let scanned = scan(&factory, &dir.join("user"));

        assert_eq!(scanned.len(), 1, "only the well-formed preset is offered");
        assert!(scanned[0].path.ends_with("Good.fac"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn menu_uses_the_validated_name_and_falls_back_to_the_stem() {
        let dir = tempfile::tempdir().unwrap();
        let named = dir.path().join("a.fac");
        std::fs::write(
            &named,
            valid_fac()
                .replace("Default", "  Καλημέρα 🎧  ")
                .replace('\n', "\r\n"),
        )
        .unwrap();
        std::fs::write(
            dir.path().join("Backup.FAC"),
            valid_fac().replace("Default", "  "),
        )
        .unwrap();
        let menu = scan(dir.path(), &dir.path().join("user"));
        assert_eq!(menu.len(), 2);
        assert_eq!(menu[0].label, "Καλημέρα 🎧");
        assert_eq!(menu[1].label, "Backup");
    }

    #[test]
    fn login_reads_only_selected_custom_file_and_keeps_factory_fallbacks() {
        let dir = tempfile::tempdir().unwrap();
        let factory = dir.path().join("factory");
        let user = dir.path().join("user");
        std::fs::create_dir(&factory).unwrap();
        std::fs::create_dir(&user).unwrap();
        let selected = user.join("Saved.FAC");
        let unrelated = user.join("Other.fac");
        let outside = dir.path().join("Outside.fac");
        for path in [
            factory.join("Default.fac"),
            factory.join("5.fac"),
            selected.clone(),
            unrelated,
            outside.clone(),
        ] {
            std::fs::write(path, valid_fac()).unwrap();
        }
        for path in [
            None,
            Some(outside.as_path()),
            Some(user.join("missing.fac").as_path()),
        ] {
            let rows = scan_for_login(&factory, &user, path);
            assert_eq!(rows.len(), 2);
            assert!(rows.iter().all(|row| row.factory));
        }
        let rows = scan_for_login(&factory, &user, Some(&selected));
        assert_eq!(rows.len(), 3);
        assert_eq!(rows[2].path, selected.to_str().unwrap());
        assert!(!rows[2].factory);
        let full = scan(&factory, &user);
        assert_eq!(full.len(), 4);
        assert_eq!(full[3].path, rows[2].path);
        std::fs::write(&selected, "damaged").unwrap();
        assert_eq!(scan_for_login(&factory, &user, Some(&selected)).len(), 2);
        // If the factory library is missing, startup still falls back to
        // the first usable custom preset, just like the full catalog.
        let missing = dir.path().join("missing");
        let fallback = scan_for_login(&missing, &user, None);
        assert_eq!(fallback.len(), 1);
        assert!(fallback[0].path.ends_with("Other.fac"));
    }

    #[test]
    fn scan_tags_factory_and_user_files_and_keeps_factory_first() {
        let dir = std::env::temp_dir().join(format!("saucefx-scan-flags-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let factory = dir.join("factory");
        let user = dir.join("user");
        std::fs::create_dir_all(&factory).unwrap();
        std::fs::create_dir_all(&user).unwrap();
        // Zeta sorts after Alpha, but factory files must still come first.
        std::fs::write(factory.join("Zeta.fac"), valid_fac()).unwrap();
        std::fs::write(user.join("Alpha.fac"), valid_fac()).unwrap();

        let scanned = scan(&factory, &user);

        assert_eq!(scanned.len(), 2);
        assert!(scanned[0].path.ends_with("Zeta.fac") && scanned[0].factory);
        assert!(scanned[1].path.ends_with("Alpha.fac") && !scanned[1].factory);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn importing_a_malformed_preset_counts_as_failed() {
        let dir = std::env::temp_dir().join("saucefx-import-guard");
        let _ = std::fs::remove_dir_all(&dir);
        let staged = dir.join("staged");
        std::fs::create_dir_all(&staged).unwrap();
        let shifted =
            valid_fac().replacen("Band 5\n", "   416.5: CF\n   0: Boost/Cut\nBand 5\n", 1);
        let source = staged.join("Broken.fac");
        std::fs::write(&source, shifted).unwrap();
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();

        let entries = vec![source];
        let outcome = import_preset_files(&entries, &user, &[]);

        assert_eq!(
            outcome.imported, 0,
            "a malformed file must not reach the library"
        );
        assert_eq!(
            outcome.failed, 1,
            "the malformed file counts as not readable"
        );
        assert_eq!(outcome.last, None);
        assert!(
            std::fs::read_dir(&user).unwrap().next().is_none(),
            "nothing is copied"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn installed_flatpak_discovers_factory_default() {
        let dir =
            std::env::temp_dir().join(format!("saucefx-flatpak-library-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let exe = dir.join("app/bin/SauceFX");
        let factory = dir.join("app/share/saucefx/presets/Factsoft");
        std::fs::create_dir_all(&factory).unwrap();
        let default = factory.join("Default.fac");
        std::fs::write(&default, valid_fac()).unwrap();

        let resolved = library_dir(None, Some(&exe));
        let scanned = scan(&resolved, &dir.join("user"));
        let found = scanned
            .iter()
            .any(|preset| Path::new(&preset.path) == default && preset.factory);
        std::fs::remove_dir_all(&dir).unwrap();

        assert!(
            found,
            "factory Default must be discovered beside the installed prefix; resolved {}",
            resolved.display()
        );
        assert_eq!(resolved, factory);
        assert_eq!(scanned.len(), 1);
    }

    #[test]
    fn importing_a_readable_preset_copies_it_and_reports_one_import() {
        let dir = std::env::temp_dir().join("saucefx-import-happy");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let source = dir.join("staged").join("Evening.fac");
        std::fs::create_dir_all(source.parent().unwrap()).unwrap();
        std::fs::write(&source, valid_fac().replace("Default", "Evening listen")).unwrap();
        let user = dir.join("user");
        assert!(!user.exists(), "fresh profiles have no preset directory");

        let entries = vec![source];
        let outcome = import_preset_files(&entries, &user, &[]);

        assert_eq!(outcome.imported, 1, "the readable file imports");
        assert_eq!(outcome.skipped, 0);
        assert_eq!(outcome.failed, 0);
        let target = user.join("Evening listen.fac");
        assert!(
            target.is_file() && std::fs::read_to_string(&target).unwrap().contains("CLASS1"),
            "the .fac content is copied to the user directory"
        );
        assert_eq!(outcome.last, Some(target));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn importing_skips_case_insensitive_duplicates_and_in_batch_names() {
        let dir = std::env::temp_dir().join("saucefx-import-dup");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();
        let make = |name: &str| {
            let source = dir.join(format!("{name}.fac"));
            std::fs::write(&source, valid_fac().replace("Default", name)).unwrap();
            source
        };

        let entries = vec![
            make("Evening"),
            make("evening"), // case-insensitive duplicate of the first
            make("Late"),    // collides only after "Late" imports earlier in the batch
            make("Late"),
        ];
        // "Late" vs the existing label "evening listen" is a different name;
        // the batch-internal collision is what the last entry tests.
        let outcome = import_preset_files(&entries, &user, &["Evening Listen".into()]);

        assert_eq!(outcome.imported, 2, "Evening and the first Late import");
        assert_eq!(outcome.skipped, 2, "both duplicates are skipped");
        assert_eq!(outcome.failed, 0);
        let _ = std::fs::remove_dir_all(&dir);
    }

    // Regression locks for the C++-ported semantics that were implemented in
    // the first GREEN cycle (these pass immediately by design; they pin the
    // behavior so it cannot drift).
    #[test]
    fn unreadable_files_count_as_failed_and_copy_nothing() {
        let dir = std::env::temp_dir().join("saucefx-import-failed");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();
        let entries = vec![dir.join("gone.fac")];
        let outcome = import_preset_files(&entries, &user, &[]);
        assert_eq!(
            (outcome.imported, outcome.skipped, outcome.failed),
            (0, 0, 1)
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn import_rejects_special_files_and_can_retry_after_permission_recovery() {
        use std::os::unix::fs::PermissionsExt;
        let root = tempfile::tempdir().unwrap();
        let user = root.path().join("user");
        std::fs::create_dir(&user).unwrap();
        let source = root.path().join("new\n|.fac");
        let fifo = root.path().join("fifo.fac");
        let bytes = valid_fac().replace("Default", "Other/Listen");
        std::fs::write(&source, &bytes).unwrap();
        let pipe = std::ffi::CString::new(fifo.as_os_str().as_encoded_bytes()).unwrap();
        // No writer is present, so an ordinary blocking open would hang.
        assert_eq!(unsafe { libc::mkfifo(pipe.as_ptr(), 0o600) }, 0);
        let failed = import_preset_files(&[fifo, root.path().to_owned()], &user, &[]);
        assert_eq!((failed.imported, failed.failed), (0, 2));
        assert_eq!(std::fs::read_dir(&user).unwrap().count(), 0);
        if unsafe { libc::geteuid() } != 0 {
            for (file, mode) in [(&source, 0o000), (&user, 0o500)] {
                let old = std::fs::metadata(file).unwrap().permissions();
                std::fs::set_permissions(file, std::fs::Permissions::from_mode(mode)).unwrap();
                let result = import_preset_files(std::slice::from_ref(&source), &user, &[]);
                std::fs::set_permissions(file, old).unwrap();
                assert_eq!((result.imported, result.failed, result.last), (0, 1, None));
                assert_eq!(std::fs::read_dir(&user).unwrap().count(), 0);
            }
        }
        let result = import_preset_files(&[source], &user, &[]);
        let target = user.join("Other_Listen.fac");
        assert_eq!(result.last.as_ref(), Some(&target));
        assert_eq!(std::fs::read_to_string(target).unwrap(), bytes);
    }

    #[test]
    fn target_collisions_get_numeric_suffixes() {
        let dir = std::env::temp_dir().join("saucefx-import-suffix");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let user = dir.join("user");
        std::fs::create_dir_all(&user).unwrap();
        // A bare file on disk (no catalog label): the target exists, so the
        // copy gets the numeric suffix instead of overwriting. The existing
        // file is only consulted for existence; the staged file must be
        // structurally valid to pass the import guard.
        std::fs::write(user.join("Preset.fac"), "old").unwrap();
        let source = dir.join("new.fac");
        let staged = valid_fac().replace("Default", "Preset");
        std::fs::write(&source, &staged).unwrap();
        let entries = vec![source];
        let outcome = import_preset_files(&entries, &user, &[]);
        assert_eq!(outcome.imported, 1);
        let second = user.join("Preset 2.fac");
        assert!(second.is_file(), "the suffix chain avoids the collision");
        assert_eq!(std::fs::read_to_string(&second).unwrap(), staged);
        assert_eq!(
            std::fs::read_to_string(user.join("Preset.fac")).unwrap(),
            "old"
        );
        assert_eq!(outcome.last, Some(second));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn import_messages_follow_the_reference_wording() {
        let message = |imported: usize, skipped: usize, failed: usize| {
            import_outcome_message(&ImportOutcome {
                imported,
                skipped,
                failed,
                last: None,
            })
        };
        assert_eq!(message(1, 0, 0), "Imported 1 preset");
        assert_eq!(message(3, 0, 0), "Imported 3 presets");
        assert_eq!(message(2, 1, 0), "Imported 2 presets, skipped 1 duplicate");
        assert_eq!(message(2, 2, 0), "Imported 2 presets, skipped 2 duplicates");
        assert_eq!(message(1, 0, 2), "Imported 1 preset, 2 not readable");
        assert_eq!(message(0, 0, 0), "No presets imported.");
        assert_eq!(message(0, 1, 1), "skipped 1 duplicate, 1 not readable");
    }

    #[test]
    fn export_suggestion_falls_back_to_saucefx_in_the_home_directory() {
        let home = std::path::Path::new("/home/u");
        assert_eq!(
            export_suggested_file("Evening listen", home),
            home.join("Evening listen.fac"),
            "the selected preset's display name suggests the file"
        );
        assert_eq!(
            export_suggested_file("", home),
            home.join("SauceFX.fac"),
            "an empty label falls back to SauceFX"
        );
        assert_eq!(
            export_suggested_file("/tmp/Mix", home),
            home.join("_tmp_Mix.fac")
        );
    }

    #[test]
    fn export_messages_follow_the_reference_wording() {
        assert_eq!(
            export_message(std::path::Path::new("/x/Evening.fac"), true),
            "Exported Evening.fac"
        );
        assert_eq!(
            export_message(std::path::Path::new("/x/Evening.fac"), false),
            "Export failed: /x/Evening.fac"
        );
    }

    use super::*;

    #[test]
    fn sanitization_trims_and_replaces_unsafe_characters() {
        assert_eq!(sanitized_preset_name("  Evening  "), "Evening");
        assert_eq!(sanitized_preset_name("a/b:c*d"), "a_b_c_d");
        assert_eq!(sanitized_preset_name("tab\tname"), "tab name");
        assert_eq!(sanitized_preset_name("q\"x<y>|z"), "q_x_y__z");
    }

    #[test]
    fn sanitization_rejects_invalid_names() {
        assert_eq!(sanitized_preset_name("   "), "");
        assert_eq!(sanitized_preset_name("."), "");
        assert_eq!(sanitized_preset_name(".."), "");
    }

    #[test]
    fn sanitization_caps_at_eighty_characters() {
        let long = "x".repeat(100);
        assert_eq!(sanitized_preset_name(&long).chars().count(), 80);
    }

    #[test]
    fn unique_names_pass_through_when_free() {
        let dir = std::env::temp_dir().join("saucefx-unique-free");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        assert_eq!(unique_custom_preset_name("Evening", &dir, &[]), "Evening");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn unique_names_suffix_existing_files_then_labels() {
        let dir = std::env::temp_dir().join("saucefx-unique-taken");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("Evening.fac"), "x").unwrap();
        // A file collision gets the (2) suffix.
        assert_eq!(
            unique_custom_preset_name("Evening", &dir, &[]),
            "Evening (2)"
        );
        // A display-name collision (case-insensitive) suffixes too.
        assert_eq!(
            unique_custom_preset_name("evening", &dir, &["Evening".into()]),
            "evening (2)"
        );
        std::fs::write(dir.join("Evening (2).fac"), "x").unwrap();
        assert_eq!(
            unique_custom_preset_name("Evening", &dir, &[]),
            "Evening (3)"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }
}
