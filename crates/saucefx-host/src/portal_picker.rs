//! XDG desktop file chooser used when Zenity is unavailable.
use std::collections::HashMap;
use std::os::unix::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use async_io::Timer;
use futures_lite::{StreamExt, future};
use zbus::zvariant::{OwnedObjectPath, OwnedValue, Value};
use zbus::{MatchRule, MessageStream, Proxy};

const SERVICE: &str = "org.freedesktop.portal.Desktop";
const DESKTOP: &str = "/org/freedesktop/portal/desktop";
const CHOOSER: &str = "org.freedesktop.portal.FileChooser";
const REQUEST: &str = "org.freedesktop.portal.Request";
type Response = (u32, HashMap<String, OwnedValue>);

fn local_file(uri: &str) -> Option<PathBuf> {
    // URL parsing can normalize a backslash, a control character or an
    // escaped slash into a different path from the one the chooser showed.
    if !uri.starts_with("file://")
        || uri.trim_end() != uri
        || uri.bytes().any(|b| b.is_ascii_control() || b == b'\\')
    {
        return None;
    }
    for part in uri.split('%').skip(1) {
        let digits = part.get(..2)?;
        if !digits.bytes().all(|b| b.is_ascii_hexdigit())
            || digits == "00"
            || digits.eq_ignore_ascii_case("2f")
        {
            return None;
        }
    }
    let url = url::Url::parse(uri).ok()?;
    if url.query().is_some() || url.fragment().is_some() || url.path().ends_with('/') {
        return None;
    }
    url.to_file_path().ok()
}

fn selected_paths(uris: &[impl AsRef<str>], save: bool) -> Result<Vec<PathBuf>, String> {
    if uris.is_empty() || (save && uris.len() != 1) {
        return Err("The desktop portal returned an unexpected number of files.".into());
    }
    uris.iter()
        .map(|uri| {
            local_file(uri.as_ref())
                .ok_or_else(|| "The desktop portal returned an invalid local filename.".into())
        })
        .collect()
}

async fn choose(
    start: &Path,
    save: bool,
    pending: &mut Option<Proxy<'static>>,
) -> zbus::Result<Response> {
    let bus = zbus::connection::Builder::session()?
        .method_timeout(Duration::from_secs(15))
        .build()
        .await?;
    let chooser = Proxy::new(&bus, SERVICE, DESKTOP, CHOOSER).await?;
    // Subscribe before calling. A fast backend can emit Response before the
    // method reply supplies the request path. Match that path and its owner.
    let rule = MatchRule::builder()
        .msg_type(zbus::message::Type::Signal)
        .sender(SERVICE)?
        .interface(REQUEST)?
        .member("Response")?
        .build();
    let mut responses = MessageStream::for_match_rule(rule, &bus, None).await?;
    let mut owners = chooser.receive_owner_changed().await?;
    let mut options = HashMap::new();
    let filters = vec![("Presets", vec![(0u32, "*.[fF][aA][cC]")])];
    options.insert("filters", Value::from(filters));
    let (method, title, folder) = if save {
        if let Some(name) = start.file_name().and_then(|name| name.to_str()) {
            options.insert("current_name", Value::from(name));
        }
        ("SaveFile", "Export current preset", start.parent())
    } else {
        options.insert("multiple", Value::from(true));
        ("OpenFile", "Import presets", Some(start))
    };
    if let Some(folder) = folder.filter(|dir| dir.is_absolute()) {
        let mut bytes = folder.as_os_str().as_bytes().to_vec();
        bytes.push(0);
        options.insert("current_folder", Value::from(bytes));
    }
    let reply = chooser.call_method(method, &("", title, options)).await?;
    let path: OwnedObjectPath = reply.body().deserialize()?;
    let owner = reply
        .header()
        .sender()
        .ok_or(zbus::Error::MissingField)?
        .to_owned();
    *pending = Some(Proxy::new_owned(bus, owner.clone(), path.clone(), REQUEST).await?);
    future::or(
        async {
            while let Some(message) = responses.next().await {
                let message = message?;
                let header = message.header();
                if header.sender() == Some(&owner) && header.path() == Some(&path) {
                    return message.body().deserialize();
                }
            }
            Err(zbus::Error::Failure("The desktop bus disconnected.".into()))
        },
        async {
            while let Some(Some(name)) = owners.next().await {
                if name != owner {
                    break;
                }
            }
            Err(zbus::Error::Failure(
                "The file chooser service stopped.".into(),
            ))
        },
    )
    .await
}

/// Run on the picker worker. Cancellation also interrupts connection setup
/// and the initial method call, even if the desktop portal is unresponsive.
pub fn pick(start: &Path, save: bool, cancelled: &AtomicBool) -> Result<Vec<PathBuf>, String> {
    future::block_on(async {
        let mut request = None;
        let result = future::or(
            async {
                while !cancelled.load(Ordering::Acquire) {
                    Timer::after(Duration::from_millis(25)).await;
                }
                None
            },
            async { Some(choose(start, save, &mut request).await) },
        )
        .await;
        let Some(result) = result.filter(|_| !cancelled.load(Ordering::Acquire)) else {
            if let Some(request) = request {
                // Send Close without waiting on the portal or a stalled bus.
                future::or(
                    async {
                        let _ = request.call_noreply("Close", &()).await;
                    },
                    async {
                        Timer::after(Duration::from_millis(75)).await;
                    },
                )
                .await;
            }
            return Ok(Vec::new());
        };
        let (code, mut fields) =
            result.map_err(|error| format!("Desktop file chooser failed. {error}"))?;
        match code {
            0 => {
                let uris = fields
                    .remove("uris")
                    .and_then(|value| Vec::<String>::try_from(value).ok())
                    .ok_or("The desktop portal omitted the selected files.")?;
                selected_paths(&uris, save)
            }
            1 => Ok(Vec::new()),
            _ => Err(format!(
                "The desktop file chooser failed (response {code})."
            )),
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn import_preserves_local_filename_bytes_and_order() {
        let uris = [
            "file:///tmp/My%20Mix%7C%0A%23.fac",
            "file://localhost/tmp/%FF.FAC",
        ];
        let paths = selected_paths(&uris, false).unwrap();
        assert_eq!(paths[0], Path::new("/tmp/My Mix|\n#.fac"));
        assert_eq!(paths[1].as_os_str().as_bytes(), b"/tmp/\xff.FAC");
        assert!(selected_paths(&uris, true).is_err());
    }

    #[test]
    fn export_preserves_the_exact_choice_and_rejects_ambiguous_uris() {
        assert_eq!(
            selected_paths(&["file:///tmp/Mix"], true).unwrap(),
            [PathBuf::from("/tmp/Mix")]
        );
        for uri in [
            "file://server/share/test.fac",
            "https://host/test.fac",
            "/tmp/test.fac",
            "file:///tmp/f%00.fac",
            "file:///tmp/Mix?arg",
            "file:///tmp/Mix#fragment",
            "file:///tmp/Mix%2Fname.fac",
            "file:///tmp/also%2fname.fac",
            "file:///tmp/a%XX.fac",
            "file:///tmp/a%.fac",
            "file:///tmp/a%1",
            "file:///tmp/a\nb.fac",
            "file:///tmp/a\\b.fac",
            "file:///tmp/choice/",
            "file:///",
        ] {
            assert!(selected_paths(&[uri], true).is_err(), "{uri}");
        }
        assert!(selected_paths(&[] as &[&str], false).is_err());
    }

    #[test]
    fn shutdown_before_opening_requires_no_desktop_bus() {
        assert_eq!(
            pick(Path::new("/tmp"), false, &AtomicBool::new(true)),
            Ok(vec![])
        );
    }
}
