//! XDG autostart registration, mirroring `applyAutostartSetting`,
//! `autostartFile` and the launch resolution in Main.cpp: the entry lives
//! at `<config>/autostart/saucefx.desktop` and starts SauceFX with
//! `--autostart` so login doesn't pop the window over the desktop.

use std::fs::File;
use std::io::{self, Read, Seek};
use std::os::unix::fs::OpenOptionsExt as _;
use std::path::{Path, PathBuf};

fn desktop_string(value: &str) -> String {
    value
        .replace('\\', "\\\\")
        .replace('\n', "\\n")
        .replace('\r', "\\r")
        .replace('\t', "\\t")
}

fn quote_exec_argument(argument: &str) -> String {
    // Quote one argument, then encode that argument as a desktop-file
    // string. Launchers undo the two layers in reverse order.
    let mut quoted = String::new();
    for ch in argument.chars() {
        match ch {
            '"' | '\\' | '$' | '`' => quoted.push('\\'),
            '%' => quoted.push('%'),
            _ => (),
        }
        quoted.push(ch);
    }
    format!("\"{}\"", desktop_string(&quoted))
}

fn login_command(path: &Path, extract: bool) -> String {
    let path = path.to_string_lossy();
    let mut command = String::new();
    // GIO checks the executable before expanding %% to %. The desktop
    // specification also reserves '=' in the executable name. For those
    // paths pass all arguments separately to a fixed forwarding command.
    if path.contains(['%', '=']) {
        command = format!("sh -c {} sh ", quote_exec_argument(r#"exec "$@""#));
    }
    command.push_str(&quote_exec_argument(&path));
    if extract {
        command.push_str(" --appimage-extract-and-run");
    }
    command.push_str(" --autostart");
    command
}

fn extracted_appimage(appdir: Option<&Path>, requested: Option<&str>) -> bool {
    // The runtime also accepts --appimage-extract-and-run. In that case
    // it sets APPDIR to its temporary extraction, without setting the flag.
    requested.is_some_and(|value| !value.is_empty() && value != "0")
        || appdir
            .and_then(Path::file_name)
            .and_then(|name| name.to_str())
            .and_then(|name| name.strip_prefix("appimage_extracted_"))
            .is_some_and(|id| id.len() == 32 && id.bytes().all(|ch| ch.is_ascii_hexdigit()))
}

pub fn resolve_current_launch(data_dir: &Path) -> (String, String) {
    let appdir = std::env::var_os("APPDIR").map(PathBuf::from);
    resolve_launch(
        &std::env::current_exe().unwrap_or_else(|_| PathBuf::from("saucefx")),
        std::env::var("FLATPAK_ID").ok().as_deref(),
        std::env::var("APPIMAGE").ok().as_deref(),
        extracted_appimage(
            appdir.as_deref(),
            std::env::var("APPIMAGE_EXTRACT_AND_RUN").ok().as_deref(),
        ),
        data_dir,
    )
}

/// `<config>/autostart/saucefx.desktop` (`configDir().getChildFile(...)`).
pub fn autostart_file(config_dir: &Path) -> PathBuf {
    config_dir.join("autostart").join("saucefx.desktop")
}

/// The desktop entry text for a resolved launch command and icon. Desktop
/// entries must use LF endings, not the CRLF a naive writer might produce.
fn autostart_entry(exec: &str, icon: &str, enabled: bool) -> String {
    let mut text = String::new();
    text.push_str("[Desktop Entry]\n");
    text.push_str("Type=Application\n");
    text.push_str("Version=1.0\n");
    text.push_str("Name=SauceFX\n");
    text.push_str("Comment=SauceFX sound EQ and audio enhancement for Linux\n");
    let icon = desktop_string(icon);
    text.push_str(&format!("Icon={icon}\n"));
    text.push_str(&format!("Exec={exec}\n"));
    text.push_str("Terminal=false\n");
    if !enabled {
        text.push_str("Hidden=true\n");
    }
    text.push_str(&format!("X-GNOME-Autostart-enabled={enabled}\n"));
    text.push_str("X-GNOME-Autostart-Delay=2\n");
    text
}

/// Resolve the installed launcher or portable file and an icon that will
/// still be available at login after the AppImage mount has gone away.
fn resolve_launch(
    current_exe: &Path,
    flatpak_id: Option<&str>,
    appimage: Option<&str>,
    extract: bool,
    data_dir: &Path,
) -> (String, String) {
    if let Some(flatpak_id) = flatpak_id.filter(|id| !id.is_empty()) {
        return (
            format!("flatpak run {flatpak_id} --autostart"),
            flatpak_id.to_string(),
        );
    }
    let mut exec = login_command(current_exe, false);
    let mut icon = if current_exe == Path::new("/usr/bin/SauceFX") {
        // DEB, RPM and Arch packages install the icon in the hicolor theme.
        PathBuf::from("io.github.sauucee.SauceFX")
    } else {
        current_exe
            .parent()
            .map(|dir| dir.join("images").join("saucefx-logo-512.png"))
            .unwrap_or_else(|| PathBuf::from("saucefx-logo-512.png"))
    };
    if let Some(appimage) = appimage.filter(|path| !path.is_empty()) {
        let portable = PathBuf::from(appimage);
        if portable.is_file() {
            exec = login_command(&portable, extract);
            let saved_icon = data_dir.join("app-icon.png");
            if save_icon(&icon, &saved_icon).is_ok() {
                icon = saved_icon;
            }
        }
    }
    let icon = icon.to_string_lossy().into_owned();
    (exec, icon)
}

// Missing paths are safe to create. Check the link itself first so even a
// dangling symlink is preserved. A concurrent replacement with a pipe or a
// symlink must not block startup or follow a different file when we open it.
fn regular_destination(path: &Path) -> io::Result<Option<File>> {
    match path.symlink_metadata() {
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(e),
        Ok(metadata) if !metadata.is_file() => return Err(io::Error::other("not a regular file")),
        Ok(_) => (),
    }
    let file = File::options()
        .read(true)
        .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY | libc::O_NOFOLLOW)
        .open(path)?;
    if !file.metadata()?.is_file() {
        return Err(io::Error::other("not a regular file"));
    }
    Ok(Some(file))
}

// Compare in bounded chunks so the size of an existing desktop file or
// icon can't dictate how much memory the login process allocates.
fn same_contents(mut current: File, source: &mut impl Read) -> io::Result<bool> {
    let mut actual = [0; 4096];
    let mut expected = [0; 4096];
    loop {
        let n = source.read(&mut expected)?;
        if n == 0 {
            return Ok(current.read(&mut actual[..1])? == 0);
        }
        if let Err(e) = current.read_exact(&mut actual[..n]) {
            if e.kind() == io::ErrorKind::UnexpectedEof {
                return Ok(false);
            }
            return Err(e);
        }
        if actual[..n] != expected[..n] {
            return Ok(false);
        }
    }
}

// Use a sibling temporary file for both the login entry and the AppImage
// icon. The previous file remains intact if writing its replacement fails.
fn write_regular(path: &Path, mut source: impl Read + Seek) -> io::Result<()> {
    if let Some(current) = regular_destination(path)? {
        if same_contents(current, &mut source)? {
            return Ok(());
        }
        source.rewind()?;
    }
    let parent = path
        .parent()
        .ok_or_else(|| io::Error::other("missing directory"))?;
    std::fs::create_dir_all(parent)?;
    let mut tmp = tempfile::NamedTempFile::new_in(parent)?;
    io::copy(&mut source, tmp.as_file_mut())?;
    // Sync the staged bytes, then fsync the directory after the rename so
    // the login entry and icon survive a power loss, matching the backup
    // writer's pattern in saved_state.rs.
    tmp.as_file().sync_all()?;
    let result = if regular_destination(path)?.is_some() {
        tmp.persist(path)
    } else {
        tmp.persist_noclobber(path)
    };
    result.map(|_| ()).map_err(|e| e.error)?;
    // The file is already persisted by the rename; fsync the directory for
    // durability, matching saved_state.rs's pattern, but a directory-fsync
    // failure must not report a successful write as an error.
    let _ = crate::saved_state::fsync_parent_dir(path);
    Ok(())
}

fn save_icon(source: &Path, destination: &Path) -> io::Result<()> {
    let input = File::options()
        .read(true)
        .custom_flags(libc::O_NONBLOCK | libc::O_NOCTTY)
        .open(source)?;
    if !input.metadata()?.is_file() {
        return Err(io::Error::other("not a regular icon file"));
    }
    write_regular(destination, input)
}

/// Register a login item pointing to the current installation. A disabled
/// entry is only needed when settings.txt cannot record the switch to Off.
pub fn write_current(enabled: bool, file: &Path, data_dir: &Path) -> bool {
    let (exec, icon) = resolve_current_launch(data_dir);
    apply_autostart(true, file, &autostart_entry(&exec, &icon, enabled))
}

/// An existing desktop entry takes precedence over settings.txt on launch.
/// Never remove the last record of the user's choice before saving Off.
pub fn toggle(
    enabled: bool,
    file: &Path,
    data_dir: &Path,
    mut persist: impl FnMut(bool) -> bool,
) -> bool {
    if enabled {
        if !write_current(true, file, data_dir) {
            return false;
        }
        persist(true);
        return true;
    }
    let updated = if persist(false) {
        apply_autostart(false, file, "")
    } else {
        write_current(false, file, data_dir)
    };
    if !updated {
        // Revert both the switch and any queued retry of settings.txt.
        persist(true);
    }
    updated
}

/// Create/remove the XDG autostart entry. Returns false when the file
/// operation fails (the caller reverts the toggle and warns, like the
/// reference "Could not update the login item.").
fn apply_autostart(register: bool, file: &Path, entry: &str) -> bool {
    let result = if register {
        write_regular(file, io::Cursor::new(entry.as_bytes()))
    } else {
        regular_destination(file).and_then(|current| {
            if current.is_some() {
                std::fs::remove_file(file)
            } else {
                Ok(())
            }
        })
    };
    match result {
        Ok(()) => true,
        Err(e) => {
            eprintln!("saucefx: could not update {}: {e}", file.display());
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

/// Adopt the desktop's choice when the entry exists. Only a missing file
/// allows startup to recreate it from the saved preference.
pub fn startup_enabled(saved: bool, entry: io::Result<String>) -> io::Result<bool> {
    match entry {
        Ok(text) => entry_enabled(&text)
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "missing [Desktop Entry]")),
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(saved),
        Err(e) => Err(e),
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
        let text = autostart_entry("\"/opt/bin/SauceFX\" --autostart", "/img/logo.png", true);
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
            true,
            Path::new("/d"),
        );
        assert_eq!(exec, "flatpak run org.saucefx.SauceFX --autostart");
        assert_eq!(icon, "org.saucefx.SauceFX");
    }

    #[test]
    fn native_packages_use_the_installed_icon_theme_entry() {
        let (exec, icon) = resolve_launch(
            Path::new("/usr/bin/SauceFX"),
            None,
            None,
            false,
            Path::new("/d"),
        );
        assert_eq!(exec, "\"/usr/bin/SauceFX\" --autostart");
        assert_eq!(icon, "io.github.sauucee.SauceFX");
    }

    #[test]
    fn plain_launch_escapes_the_executable_and_quotes_it() {
        let (exec, icon) = resolve_launch(
            Path::new("/opt/my dir/SauceFX"),
            None,
            None,
            true,
            Path::new("/d"),
        );
        assert_eq!(exec, "\"/opt/my dir/SauceFX\" --autostart");
        assert_eq!(icon, "/opt/my dir/images/saucefx-logo-512.png");
    }

    #[test]
    fn executable_escapes_both_desktop_string_and_argument_syntax() {
        let (exec, icon) = resolve_launch(
            Path::new("/opt/$USER `test` \"quoted\" \\ \t\r\n/SauceFX"),
            None,
            None,
            false,
            Path::new("/d"),
        );
        assert_eq!(
            exec,
            r#""/opt/\\$USER \\`test\\` \\"quoted\\" \\\\ \t\r\n/SauceFX" --autostart"#
        );
        let entry = autostart_entry(&exec, &icon, true);
        assert_eq!(entry.lines().count(), 10);
        assert!(entry.contains(&format!("\nExec={exec}\n")));
    }

    #[test]
    fn reserved_executable_characters_are_forwarded_as_literal_arguments() {
        for (path, escaped) in [
            ("/opt/100% %f/SauceFX", "/opt/100%% %%f/SauceFX"),
            ("/opt/version=3/SauceFX", "/opt/version=3/SauceFX"),
            ("/opt/name=50%/SauceFX", "/opt/name=50%%/SauceFX"),
        ] {
            let exec = login_command(Path::new(path), false);
            assert_eq!(
                exec,
                format!(r#"sh -c "exec \\"\\$@\\"" sh "{escaped}" --autostart"#)
            );
        }
    }

    #[test]
    fn gio_launches_an_extracted_image_with_literal_filename_and_flags() {
        use std::os::unix::fs::PermissionsExt;
        use std::process::Command;
        use std::time::Duration;

        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let image = dir.join(r#"$HOME `name` "quoted" \ 50%= %f.AppImage"#);
        // This local stand-in records argv. No display or audio service is used.
        std::fs::write(
            &image,
            "#!/bin/sh\nprintf '%s\\n' \"$0\" \"$@\" >\"$HOME/arguments\"\n",
        )
        .unwrap();
        std::fs::set_permissions(&image, std::fs::Permissions::from_mode(0o700)).unwrap();
        let file = autostart_file(dir);
        let entry = autostart_entry(&login_command(&image, true), "saucefx", true);
        assert!(apply_autostart(true, &file, &entry));
        let result = Command::new("gio")
            .arg("launch")
            .arg(file)
            .env_clear()
            .env("PATH", "/usr/bin:/bin")
            .env("HOME", dir)
            .env("XDG_RUNTIME_DIR", dir)
            .env("GIO_USE_VFS", "local")
            .env("DBUS_SESSION_BUS_ADDRESS", "disabled:")
            .output();
        if matches!(&result, Err(e) if e.kind() == std::io::ErrorKind::NotFound) {
            return; // Minimal builders may lack the optional GIO launcher.
        }
        let output = result.unwrap();
        assert!(output.status.success(), "{output:?}");
        let expected = format!(
            "{}\n--appimage-extract-and-run\n--autostart\n",
            image.display()
        );
        for _ in 0..100 {
            if std::fs::read_to_string(dir.join("arguments")).is_ok_and(|args| args == expected) {
                return;
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        panic!("GIO did not launch {expected:?} from {entry:?}");
    }

    #[test]
    fn appimage_launch_points_at_the_portable_file() {
        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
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
            false,
            dir,
        );
        assert_eq!(exec, format!("\"{}\" --autostart", appimage.display()));
        assert_eq!(icon, dir.join("app-icon.png").to_string_lossy());
        assert!(
            dir.join("app-icon.png").is_file(),
            "the icon is saved to the data dir: {}",
            dir.join("app-icon.png").display()
        );
    }

    #[test]
    fn repeated_logins_preserve_existing_files_and_repair_a_moved_image_and_changed_icon() {
        use std::os::unix::fs::MetadataExt as _;

        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let image = dir.join("SauceFX.AppImage");
        let moved = dir.join("Updated.AppImage");
        let source = dir.join("images/saucefx-logo-512.png");
        let saved = dir.join("app-icon.png");
        let file = autostart_file(dir);
        std::fs::create_dir(dir.join("images")).unwrap();
        std::fs::write(&image, "app").unwrap();
        let mut pixels = vec![0xaa; 20_000];
        std::fs::write(&source, &pixels).unwrap();
        let register = |path: &Path| {
            let (exec, icon) =
                resolve_launch(&dir.join("SauceFX"), None, path.to_str(), false, dir);
            assert_eq!(icon, saved.to_string_lossy());
            assert!(apply_autostart(
                true,
                &file,
                &autostart_entry(&exec, &icon, true)
            ));
        };

        register(&image);
        let inode = |path: &Path| std::fs::metadata(path).unwrap().ino();
        let entry_inode = inode(&file);
        let icon_inode = inode(&saved);
        register(&image);
        assert_eq!(inode(&file), entry_inode);
        assert_eq!(inode(&saved), icon_inode);

        std::fs::rename(&image, &moved).unwrap();
        register(&moved);
        assert!(
            std::fs::read_to_string(&file)
                .unwrap()
                .contains("Updated.AppImage")
        );
        assert_eq!(inode(&saved), icon_inode);
        let updated_entry = inode(&file);
        pixels[19_999] ^= 1;
        std::fs::write(&source, &pixels).unwrap();
        register(&moved);
        assert_eq!(std::fs::read(&saved).unwrap(), pixels);
        assert_eq!(inode(&file), updated_entry);
        std::fs::remove_file(&saved).unwrap();
        register(&moved);
        assert_eq!(std::fs::read(&saved).unwrap(), pixels);
    }

    #[test]
    fn matching_prefixes_are_not_mistaken_for_identical_login_entries() {
        let fixture = tempfile::tempdir().unwrap();
        let file = autostart_file(fixture.path());
        let prefix = "[Desktop Entry]\n";
        let full = "[Desktop Entry]\nName=SauceFX\n";
        for entry in [prefix, full, prefix] {
            assert!(apply_autostart(true, &file, entry));
            assert_eq!(std::fs::read_to_string(&file).unwrap(), entry);
        }
        let link = fixture.path().join("link");
        std::os::unix::fs::symlink(&file, &link).unwrap();
        assert!(!apply_autostart(true, &link, prefix));
        assert!(link.is_symlink());
    }

    #[test]
    fn no_fuse_launch_preserves_both_extraction_modes_on_next_login() {
        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let appimage = dir.join("Portable SauceFX.AppImage");
        std::fs::write(&appimage, "app").unwrap();
        let appdir = dir.join("appimage_extracted_7af2cc1a976220ba0662429c83b23fe5");
        let exe = appdir.join("usr/bin/SauceFX");
        std::fs::create_dir_all(appdir.join("usr/bin/images")).unwrap();
        std::fs::write(appdir.join("usr/bin/images/saucefx-logo-512.png"), "png").unwrap();
        for extract in [
            extracted_appimage(Some(&appdir), None),
            extracted_appimage(None, Some("1")),
        ] {
            let (exec, icon) = resolve_launch(&exe, None, appimage.to_str(), extract, dir);
            assert_eq!(
                exec,
                format!(
                    "\"{}\" --appimage-extract-and-run --autostart",
                    appimage.display()
                )
            );
            assert_eq!(icon, dir.join("app-icon.png").to_string_lossy());
        }
    }

    #[test]
    fn mounts_and_unrelated_directories_do_not_enable_extraction() {
        for appdir in [
            "/tmp/.mount_SauceFXabc123",
            "/tmp/squashfs-root",
            "/tmp/appimage_extracted_invalid",
            "/tmp/appimage_extracted_0123456789abcdef0123456789abcdeg",
        ] {
            assert!(!extracted_appimage(Some(Path::new(appdir)), None));
        }
        assert!(!extracted_appimage(None, None));
        assert!(!extracted_appimage(None, Some("0")));
        assert!(!extracted_appimage(None, Some("")));
    }

    #[test]
    fn desktop_entry_state_follows_hidden_and_the_gnome_key() {
        // Our own writer produces an enabled entry.
        assert_eq!(
            entry_enabled(&autostart_entry(
                "\"/opt/bin/SauceFX\" --autostart",
                "saucefx",
                true
            )),
            Some(true)
        );
        // GNOME Startup Applications turns an entry off with both keys.
        let off = autostart_entry("\"/opt/bin/SauceFX\" --autostart", "saucefx", false);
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
    fn startup_adopts_the_desktop_state_and_uses_settings_only_for_missing_entries() {
        let disabled = "[Desktop Entry]\nHidden=true\nX-GNOME-Autostart-enabled=false\n";
        let enabled = "[Desktop Entry]\nX-GNOME-Autostart-enabled=true\n";
        for saved in [true, false] {
            assert!(!startup_enabled(saved, Ok(disabled.into())).unwrap());
            assert!(startup_enabled(saved, Ok(enabled.into())).unwrap());
            let missing = Err(io::ErrorKind::NotFound.into());
            assert_eq!(startup_enabled(saved, missing).unwrap(), saved);
        }
    }

    #[test]
    fn startup_does_not_refresh_an_unreadable_or_malformed_desktop_entry() {
        let fixture = tempfile::tempdir().unwrap();
        let file = fixture.path().join("saucefx.desktop");
        let invalid = b"[Desktop Entry]\nHidden=true\n# \xff\n";
        std::fs::write(&file, invalid).unwrap();
        for saved in [true, false] {
            assert!(startup_enabled(saved, std::fs::read_to_string(&file)).is_err());
            assert!(startup_enabled(saved, Err(io::ErrorKind::PermissionDenied.into())).is_err());
            assert!(startup_enabled(saved, Ok("garbage".into())).is_err());
        }
    }

    #[test]
    fn switching_off_persists_the_preference_before_removing_the_entry() {
        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let file = autostart_file(dir);
        let settings = dir.join("settings.txt");
        assert!(apply_autostart(true, &file, "[Desktop Entry]\n"));
        std::fs::write(&settings, "autostart=on\n").unwrap();
        assert!(toggle(false, &file, dir, |enabled| {
            assert!(file.exists());
            let value = if enabled { "on" } else { "off" };
            std::fs::write(&settings, format!("autostart={value}\n")).is_ok()
        }));
        assert_eq!(
            std::fs::read_to_string(settings).unwrap(),
            "autostart=off\n"
        );
        assert!(!file.exists());
    }

    #[test]
    fn switching_off_survives_an_unwritable_settings_file_and_a_restart() {
        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let file = autostart_file(dir);
        assert!(apply_autostart(true, &file, "[Desktop Entry]\n"));
        assert!(toggle(false, &file, dir, |_| false));
        // A failed settings write leaves the previous preference set to On.
        assert!(!startup_enabled(true, std::fs::read_to_string(&file)).unwrap());
        let text = std::fs::read_to_string(&file).unwrap();
        assert!(text.lines().any(|line| line == "Hidden=true"));
        assert!(
            text.lines()
                .any(|line| line == "X-GNOME-Autostart-enabled=false")
        );
        // Re-enabling must replace both keys, even with a read-only profile.
        assert!(toggle(true, &file, dir, |_| false));
        assert!(startup_enabled(false, std::fs::read_to_string(&file)).unwrap());
    }

    #[test]
    fn a_failed_login_change_restores_the_preference_and_pending_settings() {
        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let file = autostart_file(dir);
        std::fs::create_dir_all(&file).unwrap();
        for saved in [true, false] {
            let mut preference = true;
            assert!(!toggle(false, &file, dir, |enabled| {
                preference = enabled;
                saved
            }));
            assert!(preference);
            assert!(file.is_dir());
        }
    }

    #[test]
    fn updates_leave_special_login_entries_intact() {
        use std::os::unix::fs::{MetadataExt, symlink};

        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let other = dir.join("unrelated");
        std::fs::write(&other, "keep").unwrap();
        symlink(&other, dir.join("link")).unwrap();
        symlink(dir.join("missing"), dir.join("dangling")).unwrap();
        std::fs::create_dir(dir.join("directory")).unwrap();
        let pipe = std::ffi::CString::new(dir.join("fifo").as_os_str().as_encoded_bytes()).unwrap();
        // SAFETY: pipe holds a valid, NUL-terminated path in this temporary directory.
        assert_eq!(unsafe { libc::mkfifo(pipe.as_ptr(), 0o600) }, 0);
        assert!(save_icon(&dir.join("fifo"), &other).is_err());
        assert!(save_icon(&other, &dir.join("fifo")).is_err());
        for name in ["fifo", "link", "dangling", "directory"] {
            let file = dir.join(name);
            let original = file.symlink_metadata().unwrap();
            for enabled in [true, false] {
                assert!(!apply_autostart(enabled, &file, "new"), "{name} {enabled}");
                let current = file.symlink_metadata().unwrap();
                assert_eq!(current.ino(), original.ino());
                assert_eq!(current.file_type(), original.file_type());
            }
        }
        assert_eq!(std::fs::read_to_string(other).unwrap(), "keep");
    }

    #[test]
    fn icon_refresh_does_not_follow_an_existing_symlink() {
        let fixture = tempfile::tempdir().unwrap();
        let dir = fixture.path();
        let image = dir.join("SauceFX.AppImage");
        std::fs::write(&image, "app").unwrap();
        std::fs::create_dir(dir.join("images")).unwrap();
        let icon = dir.join("images/saucefx-logo-512.png");
        std::fs::write(&icon, "png").unwrap();
        let saved = dir.join("app-icon.png");
        std::os::unix::fs::symlink(&image, &saved).unwrap();
        let (_, actual) = resolve_launch(&dir.join("SauceFX"), None, image.to_str(), false, dir);
        assert!(saved.is_symlink());
        assert_eq!(std::fs::read_to_string(&image).unwrap(), "app");
        assert_eq!(actual, icon.to_string_lossy());
    }

    #[test]
    fn updates_preserve_an_unreadable_entry() {
        use std::os::unix::fs::PermissionsExt as _;

        let fixture = tempfile::tempdir().unwrap();
        let file = fixture.path().join("saucefx.desktop");
        std::fs::write(&file, "previous").unwrap();
        std::fs::set_permissions(&file, std::fs::Permissions::from_mode(0o000)).unwrap();
        if File::open(&file).is_ok() {
            return; // Privileged builders may still read mode 000.
        }
        assert!(!apply_autostart(true, &file, "new"));
        assert!(!apply_autostart(false, &file, ""));
        std::fs::set_permissions(&file, std::fs::Permissions::from_mode(0o600)).unwrap();
        assert_eq!(std::fs::read_to_string(&file).unwrap(), "previous");
    }

    #[test]
    fn apply_writes_and_removes_the_entry() {
        let fixture = tempfile::tempdir().unwrap();
        let file = autostart_file(fixture.path());
        assert!(
            apply_autostart(false, &file, ""),
            "removing an absent entry is fine"
        );
        assert!(apply_autostart(true, &file, "[Desktop Entry]\n"));
        assert!(file.is_file(), "the entry is written");
        assert!(apply_autostart(false, &file, ""));
        assert!(!file.exists(), "the entry is removed");
    }

    #[test]
    fn apply_writes_atomically_leaving_no_stray_files() {
        // The entry is written through a sibling temp file and renamed over
        // the target, so a reader never sees a half-written file. After a
        // successful write the directory must hold exactly the entry and
        // nothing else — no leaked temp file from the rename.
        let fixture = tempfile::tempdir().unwrap();
        let file = autostart_file(fixture.path());
        let entry = "[Desktop Entry]\nName=SauceFX\nX-GNOME-Autostart-enabled=true\n";
        assert!(apply_autostart(true, &file, "previous"));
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
    }
}
