//! XDG autostart registration, mirroring `applyAutostartSetting`,
//! `autostartFile` and the launch resolution in Main.cpp: the entry lives
//! at `<config>/autostart/saucefx.desktop` and starts SauceFX with
//! `--autostart` so login doesn't pop the window over the desktop.

use std::path::{Path, PathBuf};

/// `<config>/autostart/saucefx.desktop` (`configDir().getChildFile(...)`).
pub fn autostart_file(config_dir: &Path) -> PathBuf {
    config_dir.join("autostart").join("saucefx.desktop")
}

/// The desktop entry text for a resolved launch command and icon. Desktop
/// entries must use LF endings, not the CRLF a naive writer might produce.
pub fn autostart_entry(exec: &str, icon: &str) -> String {
    let mut text = String::new();
    text.push_str("[Desktop Entry]\n");
    text.push_str("Type=Application\n");
    text.push_str("Version=1.0\n");
    text.push_str("Name=SauceFX\n");
    text.push_str("Comment=SauceFX sound EQ and audio enhancement for Linux\n");
    let icon = icon
        .replace('\\', "\\\\")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t");
    text.push_str(&format!("Icon={icon}\n"));
    text.push_str(&format!("Exec={exec}\n"));
    text.push_str("Terminal=false\n");
    text.push_str("X-GNOME-Autostart-enabled=true\n");
    text.push_str("X-GNOME-Autostart-Delay=2\n");
    text
}

/// Resolve the Exec line and icon the way Main.cpp does: a Flatpak sandbox
/// asks Flatpak to launch the installed app; an AppImage launch points at
/// the original portable file (a mounted path disappears at exit) with the
/// icon copied beside the data; otherwise the current executable.
/// `current_exe` is the resolved executable path.
pub fn resolve_launch(
    current_exe: &Path,
    flatpak_id: Option<&str>,
    appimage: Option<&str>,
    data_dir: &Path,
) -> (String, String) {
    if let Some(flatpak_id) = flatpak_id.filter(|id| !id.is_empty()) {
        return (
            format!("flatpak run {flatpak_id} --autostart"),
            flatpak_id.to_string(),
        );
    }
    let exe = current_exe
        .to_string_lossy()
        .replace('"', "\\\"")
        .replace('%', "%%");
    let mut exec = format!("\"{exe}\" --autostart");
    let mut icon = current_exe
        .parent()
        .map(|dir| dir.join("images").join("saucefx-logo-512.png"))
        .unwrap_or_else(|| PathBuf::from("saucefx-logo-512.png"));
    if let Some(appimage) = appimage.filter(|path| !path.is_empty()) {
        let portable = PathBuf::from(appimage);
        if portable.is_file() {
            let path = portable
                .to_string_lossy()
                .replace('"', "\\\"")
                .replace('%', "%%");
            exec = format!("\"{path}\" --autostart");
            let saved_icon = data_dir.join("app-icon.png");
            if std::fs::create_dir_all(saved_icon.parent().unwrap()).is_ok()
                && std::fs::copy(icon.clone(), &saved_icon).is_ok()
            {
                icon = saved_icon;
            }
        }
    }
    let icon = icon.to_string_lossy().into_owned();
    (exec, icon)
}

/// Create/remove the XDG autostart entry. Returns false when the file
/// operation fails (the caller reverts the toggle and warns, like the
/// reference "Could not update the login item.").
pub fn apply_autostart(enabled: bool, file: &Path, entry: &str) -> bool {
    if !enabled {
        if !file.exists() {
            return true;
        }
        let ok = std::fs::remove_file(file).is_ok();
        if !ok {
            eprintln!("saucefx: could not remove {}", file.display());
        }
        return ok;
    }
    let Some(parent) = file.parent() else {
        return false;
    };
    if std::fs::create_dir_all(parent).is_err() {
        return false;
    }
    // Same durability rule as the state files in main.rs: write a sibling
    // temp file and rename it over the target, so a crash or power loss
    // mid-write leaves the old complete entry instead of a truncated one
    // the desktop would silently ignore.
    let written = tempfile::NamedTempFile::new_in(parent).and_then(|tmp| {
        use std::io::Write as _;
        tmp.as_file().write_all(entry.as_bytes())?;
        tmp.persist(file).map(|_| ()).map_err(|e| e.error)
    });
    match written {
        Ok(()) => true,
        Err(e) => {
            eprintln!("saucefx: could not write {}: {e}", file.display());
            false
        }
    }
}

/// Whether an existing desktop entry is enabled. The desktop's own Startup
/// Applications dialog edits this same file and turns an entry off by writing
/// `Hidden=true` and `X-GNOME-Autostart-enabled=false`; per the XDG desktop
/// entry spec an entry without `Hidden=true` is enabled. Returns `None` when
/// the text has no `[Desktop Entry]` group, so a damaged file keeps the saved
/// preference instead of guessing.
pub fn entry_enabled(text: &str) -> Option<bool> {
    let mut in_entry = false;
    let mut saw_entry = false;
    let mut hidden = None;
    let mut gnome_enabled = None;
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        if line.starts_with('[') && line.ends_with(']') {
            in_entry = line == "[Desktop Entry]";
            saw_entry |= in_entry;
            continue;
        }
        if !in_entry {
            continue;
        }
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        match key.trim() {
            "Hidden" => hidden = parse_bool(value.trim()),
            "X-GNOME-Autostart-enabled" => gnome_enabled = parse_bool(value.trim()),
            _ => {}
        }
    }
    if !saw_entry {
        return None;
    }
    // Hidden=true overrides the GNOME key (XDG spec), and GNOME writes
    // X-GNOME-Autostart-enabled=false alongside it; either one disables.
    Some(!(hidden == Some(true) || gnome_enabled == Some(false)))
}

fn parse_bool(value: &str) -> Option<bool> {
    if value.eq_ignore_ascii_case("true") || value == "1" {
        Some(true)
    } else if value.eq_ignore_ascii_case("false") || value == "0" {
        Some(false)
    } else {
        None
    }
}

/// The autostart state a launch should apply and whether the entry file needs
/// writing, as `(enabled, write)`. When the file exists its state wins,
/// because the desktop's Startup Applications dialog may have changed it
/// since SauceFX last ran; a disabled entry is left untouched so the user's
/// desktop choice sticks. Without a usable file the saved preference stands,
/// and an enabled preference (re)writes the entry so a moved executable's
/// Exec path heals.
pub fn startup_plan(saved: bool, entry: Option<&str>) -> (bool, bool) {
    match entry.and_then(entry_enabled) {
        Some(enabled) => (enabled, enabled),
        None => (saved, saved),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn autostart_file_is_the_xdg_entry_under_the_config_dir() {
        assert_eq!(
            autostart_file(Path::new("/home/u/.config")),
            PathBuf::from("/home/u/.config/autostart/saucefx.desktop")
        );
    }

    #[test]
    fn entry_text_carries_the_reference_fields_with_lf_endings() {
        let text = autostart_entry("\"/opt/bin/SauceFX\" --autostart", "/img/logo.png");
        for needle in [
            "[Desktop Entry]\n",
            "Type=Application\n",
            "Version=1.0\n",
            "Name=SauceFX\n",
            "Comment=SauceFX sound EQ and audio enhancement for Linux\n",
            "Icon=/img/logo.png\n",
            "Exec=\"/opt/bin/SauceFX\" --autostart\n",
            "Terminal=false\n",
            "X-GNOME-Autostart-enabled=true\n",
            "X-GNOME-Autostart-Delay=2\n",
        ] {
            assert!(text.contains(needle), "missing {needle:?} in {text:?}");
        }
        assert!(!text.contains("\r"), "desktop entries use LF only");
    }

    #[test]
    fn flatpak_launch_uses_the_installed_app() {
        let (exec, icon) = resolve_launch(
            Path::new("/app/bin/SauceFX"),
            Some("org.saucefx.SauceFX"),
            None,
            Path::new("/d"),
        );
        assert_eq!(exec, "flatpak run org.saucefx.SauceFX --autostart");
        assert_eq!(icon, "org.saucefx.SauceFX");
    }

    #[test]
    fn plain_launch_escapes_the_executable_and_quotes_it() {
        let (exec, icon) = resolve_launch(
            Path::new("/opt/my dir/SauceFX"),
            None,
            None,
            Path::new("/d"),
        );
        assert_eq!(exec, "\"/opt/my dir/SauceFX\" --autostart");
        assert_eq!(icon, "/opt/my dir/images/saucefx-logo-512.png");
    }

    #[test]
    fn appimage_launch_points_at_the_portable_file() {
        let dir = std::env::temp_dir().join("saucefx-autostart-appimage");
        let _ = std::fs::remove_dir_all(&dir);
        // The icon source lives next to the (mounted) executable, exactly
        // where resolve_launch looks for it.
        let mount = dir.join(".mount_SauceFX");
        std::fs::create_dir_all(mount.join("images")).unwrap();
        std::fs::write(mount.join("images").join("saucefx-logo-512.png"), "png").unwrap();
        std::fs::write(dir.join("SauceFX.AppImage"), "app").unwrap();
        std::fs::write(mount.join("SauceFX"), "bin").unwrap();
        let appimage = dir.join("SauceFX.AppImage");
        let (exec, icon) = resolve_launch(
            &mount.join("SauceFX"),
            None,
            Some(&appimage.to_string_lossy()),
            &dir,
        );
        assert_eq!(exec, format!("\"{}\" --autostart", appimage.display()));
        assert_eq!(icon, dir.join("app-icon.png").to_string_lossy());
        assert!(
            dir.join("app-icon.png").is_file(),
            "the icon is saved to the data dir: {}",
            dir.join("app-icon.png").display()
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn desktop_entry_state_follows_hidden_and_the_gnome_key() {
        // Our own writer produces an enabled entry.
        assert_eq!(
            entry_enabled(&autostart_entry(
                "\"/opt/bin/SauceFX\" --autostart",
                "saucefx"
            )),
            Some(true)
        );
        // GNOME Startup Applications turns an entry off with both keys.
        let off = autostart_entry("\"/opt/bin/SauceFX\" --autostart", "saucefx").replace(
            "X-GNOME-Autostart-enabled=true",
            "X-GNOME-Autostart-enabled=false",
        ) + "Hidden=true\n";
        assert_eq!(entry_enabled(&off), Some(false));
        // Either key alone marks it disabled.
        assert_eq!(entry_enabled("[Desktop Entry]\nHidden=true\n"), Some(false));
        assert_eq!(
            entry_enabled("[Desktop Entry]\nX-GNOME-Autostart-enabled=false\n"),
            Some(false)
        );
        assert_eq!(
            entry_enabled("[Desktop Entry]\nX-GNOME-Autostart-enabled=true\n"),
            Some(true)
        );
        // Hidden=true wins even if the GNOME key still says true (XDG spec).
        assert_eq!(
            entry_enabled("[Desktop Entry]\nHidden=true\nX-GNOME-Autostart-enabled=true\n"),
            Some(false)
        );
        // Keys outside [Desktop Entry] do not count, and a file without the
        // group is unreadable; an entry with no state keys is enabled.
        assert_eq!(entry_enabled("[Desktop Action other]\nHidden=true\n"), None);
        assert_eq!(entry_enabled("not a desktop entry\n"), None);
        assert_eq!(entry_enabled("[Desktop Entry]\nName=SauceFX\n"), Some(true));
    }

    #[test]
    fn startup_plan_adopts_the_desktop_state_and_only_writes_when_enabled() {
        let disabled = "[Desktop Entry]\nHidden=true\nX-GNOME-Autostart-enabled=false\n";
        let enabled = "[Desktop Entry]\nX-GNOME-Autostart-enabled=true\n";
        // The desktop turned the entry off while SauceFX's saved preference
        // is on: adopt off and leave the desktop's file alone.
        assert_eq!(startup_plan(true, Some(disabled)), (false, false));
        // The desktop re-enabled it while the saved preference is off:
        // adopt on and refresh the entry.
        assert_eq!(startup_plan(false, Some(enabled)), (true, true));
        // A normal enabled entry is refreshed so a moved executable's Exec
        // path heals.
        assert_eq!(startup_plan(true, Some(enabled)), (true, true));
        // Missing or damaged files keep the saved preference.
        assert_eq!(startup_plan(true, None), (true, true));
        assert_eq!(startup_plan(false, None), (false, false));
        assert_eq!(startup_plan(true, Some("garbage")), (true, true));
        assert_eq!(startup_plan(false, Some("garbage")), (false, false));
        assert_eq!(startup_plan(false, Some(disabled)), (false, false));
    }

    #[test]
    fn apply_writes_and_removes_the_entry() {
        let dir = std::env::temp_dir().join("saucefx-autostart-apply");
        let _ = std::fs::remove_dir_all(&dir);
        let file = autostart_file(&dir);
        assert!(
            apply_autostart(false, &file, ""),
            "removing an absent entry is fine"
        );
        assert!(apply_autostart(true, &file, "[Desktop Entry]\n"));
        assert!(file.is_file(), "the entry is written");
        assert!(apply_autostart(false, &file, ""));
        assert!(!file.exists(), "the entry is removed");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn apply_writes_atomically_leaving_no_stray_files() {
        // The entry is written through a sibling temp file and renamed over
        // the target, so a reader never sees a half-written file. After a
        // successful write the directory must hold exactly the entry and
        // nothing else — no leaked temp file from the rename.
        let dir = std::env::temp_dir().join("saucefx-autostart-atomic");
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let file = autostart_file(&dir);
        let entry = "[Desktop Entry]\nName=SauceFX\nX-GNOME-Autostart-enabled=true\n";
        assert!(apply_autostart(true, &file, entry));
        assert_eq!(
            std::fs::read_to_string(&file).unwrap(),
            entry,
            "the entry is written verbatim"
        );
        let leftovers: Vec<_> = std::fs::read_dir(file.parent().unwrap())
            .unwrap()
            .map(|e| e.unwrap().file_name())
            .collect();
        assert_eq!(
            leftovers,
            vec![std::ffi::OsString::from("saucefx.desktop")],
            "the atomic rename leaves no stray temp file behind"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }
}
