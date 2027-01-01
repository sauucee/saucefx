//! User paths shared with the previous host. Flatpak redirects XDG state
//! and data into its writable app directory; login entries stay on the host.

use std::ffi::OsStr;
use std::path::{Path, PathBuf};

/// Inspect the original bytes: Path::components normalizes away interior
/// and trailing `.` entries. Preserve non-UTF-8 paths and ordinary dotfiles.
pub fn has_dot_components(path: &Path) -> bool {
    use std::os::unix::ffi::OsStrExt;
    path.as_os_str()
        .as_bytes()
        .split(|&byte| byte == b'/')
        .any(|part| part == b"." || part == b"..")
}

/// App-specific XDG directory, with the normal home-relative fallback.
pub fn app_dir(home: &Path, xdg: Option<&OsStr>, fallback: &str) -> PathBuf {
    xdg.map(Path::new)
        .filter(|path| path.is_absolute())
        .map(Path::to_path_buf)
        .unwrap_or_else(|| home.join(fallback))
        .join("saucefx")
}

/// Flatpak exposes the login session's XDG_CONFIG_HOME as HOST_XDG_CONFIG_HOME.
/// Its xdg-config/autostart permission follows that host directory.
pub fn config_dir(
    home: &Path,
    xdg: Option<&OsStr>,
    host_xdg: Option<&OsStr>,
    flatpak: bool,
) -> PathBuf {
    let config = if flatpak { host_xdg } else { xdg };
    config
        .map(Path::new)
        .filter(|path| path.is_absolute())
        .map(Path::to_path_buf)
        .unwrap_or_else(|| home.join(".config"))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn flatpak_state_uses_the_writable_xdg_location() {
        let state = app_dir(
            Path::new("/home/u"),
            Some("/home/u/.var/app/io.github.sauucee.SauceFX/.local/state".as_ref()),
            ".local/state",
        );
        assert_eq!(
            state.join("settings.txt"),
            PathBuf::from(
                "/home/u/.var/app/io.github.sauucee.SauceFX/.local/state/saucefx/settings.txt"
            )
        );
    }

    #[test]
    fn custom_presets_use_the_same_xdg_data_path_as_the_previous_host() {
        let data = app_dir(
            Path::new("/home/u"),
            Some("/home/u/.var/app/io.github.sauucee.SauceFX/data".as_ref()),
            ".local/share",
        );
        assert_eq!(
            data.join("presets/My preset.fac"),
            PathBuf::from(
                "/home/u/.var/app/io.github.sauucee.SauceFX/data/saucefx/presets/My preset.fac"
            )
        );
    }

    #[test]
    fn invalid_xdg_paths_never_store_the_profile_in_the_working_directory() {
        for xdg in [
            None,
            Some("".as_ref()),
            Some("relative".as_ref()),
            Some("../profiles".as_ref()),
        ] {
            assert_eq!(
                app_dir(Path::new("/home/u"), xdg, ".local/state"),
                PathBuf::from("/home/u/.local/state/saucefx")
            );
            assert_eq!(
                app_dir(Path::new("/home/u"), xdg, ".local/share"),
                PathBuf::from("/home/u/.local/share/saucefx")
            );
        }
    }

    #[test]
    fn relative_xdg_state_data_and_config_fall_back_to_home_defaults() {
        // A relative XDG_*_HOME must never be honoured: the profile would
        // land in the caller's working directory. Each variable maps to its
        // own ~/.local/... (or ~/.config) fallback, as in main.rs.
        let home = Path::new("/home/u");
        for relative in ["relative", "../state", "state/saucefx"] {
            assert_eq!(
                app_dir(home, Some(relative.as_ref()), ".local/state"),
                PathBuf::from("/home/u/.local/state/saucefx"),
                "XDG_STATE_HOME={relative:?}"
            );
            assert_eq!(
                app_dir(home, Some(relative.as_ref()), ".local/share"),
                PathBuf::from("/home/u/.local/share/saucefx"),
                "XDG_DATA_HOME={relative:?}"
            );
            assert_eq!(
                config_dir(home, Some(relative.as_ref()), None, false),
                PathBuf::from("/home/u/.config"),
                "XDG_CONFIG_HOME={relative:?}"
            );
        }
    }

    #[test]
    fn flatpak_autostart_uses_the_host_config_path() {
        let home = Path::new("/home/u");
        let private = Some(OsStr::new("/private/config"));
        assert_eq!(
            config_dir(home, private, Some("/host/config".as_ref()), true),
            PathBuf::from("/host/config")
        );
        for host in [None, Some("".as_ref()), Some("relative".as_ref())] {
            assert_eq!(config_dir(home, private, host, true), home.join(".config"));
        }
    }

    #[test]
    fn native_autostart_honours_xdg_config_or_home_fallback() {
        let home = Path::new("/home/u");
        let host = Some(OsStr::new("/host/config"));
        assert_eq!(
            config_dir(home, Some("/custom/config".as_ref()), host, false),
            PathBuf::from("/custom/config")
        );
        for xdg in [None, Some("".as_ref()), Some("relative".as_ref())] {
            assert_eq!(config_dir(home, xdg, host, false), home.join(".config"));
        }
    }

    #[test]
    fn profile_and_autostart_preserve_non_utf8_directory_names() {
        use std::os::unix::ffi::OsStrExt;
        let home = Path::new("/home/u");
        let config = OsStr::from_bytes(b"/home/u/.config-\xff");
        assert_eq!(
            app_dir(home, Some(config), ".local/state"),
            Path::new(config).join("saucefx")
        );
        assert_eq!(
            config_dir(home, Some(config), None, false),
            Path::new(config)
        );
        assert_eq!(
            config_dir(home, None, Some(config), true),
            Path::new(config)
        );
    }
}
