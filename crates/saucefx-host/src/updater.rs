//! Explicit Flatpak self-updates. D-Bus work stays on a worker thread; the
//! UI thread polls events and keeps ownership of the audio engine.

use std::collections::HashMap;
use std::future::Future;
use std::os::fd::AsFd;
use std::os::unix::net::UnixStream;
use std::path::{Component, Path, PathBuf};
use std::sync::Arc;
use std::sync::mpsc::{self, Receiver, Sender, TryRecvError};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use futures_lite::io::AsyncReadExt;
use futures_lite::{StreamExt, future};
use saucefx_core::updates::{RESTART_WITHOUT_NETWORK, UpdateStatus};
use zbus::zvariant::{Fd, OwnedObjectPath, OwnedValue, Value};

const APP_ID: &str = "io.github.sauucee.SauceFX";
const SERVICE: &str = "org.freedesktop.portal.Flatpak";
const PATH: &str = "/org/freedesktop/portal/Flatpak";
const MONITOR: &str = "org.freedesktop.portal.Flatpak.UpdateMonitor";
const METHOD_TIMEOUT: Duration = Duration::from_secs(30);
const SPAWN_CONFIRM_TIMEOUT: Duration = Duration::from_secs(10);
// The replacement may be running before the Spawn call returns. Allow the
// entire method and confirmation budget, plus time for saving and teardown.
pub const RESTART_LOCK_WAIT: Duration = METHOD_TIMEOUT
    .saturating_add(SPAWN_CONFIRM_TIMEOUT)
    .saturating_add(Duration::from_secs(20));
pub const RESTART_READY_ENV: &str = "SAUCEFX_RESTART_READY_PATH";
const UPDATE_TIMEOUT: Duration = Duration::from_secs(15 * 60);
// The first launch of a new deployment may rebuild Flatpak's loader cache
// before the metadata reader runs. Cold sandboxes can take over a minute.
// Bound the whole query separately from the restart handshake.
const DEPLOYMENT_TIMEOUT: Duration = Duration::from_secs(75);
/// How long the restart worker waits for the compositor's activation
/// token before giving up and restarting without one (issue #41). Tokens
/// normally arrive in milliseconds, so the wait only delays the rare miss.
const TOKEN_WAIT: Duration = Duration::from_secs(2);
const METADATA_LIMIT: usize = 64 * 1024;
const METADATA_ERROR: &str = "Could not verify the installed SauceFX deployment. Try again.";
const LATEST_VERSION: u32 = 2;
const PRODUCTION_REPO_URL: &str = "https://sauucee.github.io/saucefx/flatpak/";
const PRODUCTION_KEY_FINGERPRINT: &str = "3C56D634C5251ED046E9D3915A686710F2D769FA";
const PRODUCTION_KEY: &[u8] = include_bytes!("../../../packaging/keys/saucefx-flatpak.gpg");

type Info = HashMap<String, OwnedValue>;

#[derive(Debug)]
pub enum Event {
    Status(UpdateStatus),
    RestartLaunched,
}

#[derive(Default)]
pub struct Updater {
    receiver: Option<Receiver<Event>>,
    worker: Option<JoinHandle<()>>,
    pending_terminal: Option<Event>,
    source_verifier: Option<Arc<SourceVerifier>>,
}

/// Checks that an otherwise "up to date" update source is really usable.
pub type SourceVerifier = dyn Fn() -> Result<(), String> + Send + Sync;

impl Updater {
    pub fn new() -> Self {
        Self::default()
    }

    #[allow(dead_code, reason = "only the updater probe injects a verifier")]
    pub fn with_source_verifier(mut self, source_verifier: Arc<SourceVerifier>) -> Self {
        self.source_verifier = Some(source_verifier);
        self
    }

    pub fn start(&mut self) -> bool {
        self.launch(None)
    }

    /// Restarts into the updated version, handing the replacement a Wayland
    /// activation token if one arrives in time (issue #41). The receiver is
    /// fed by the window-event handler; without a token the restart proceeds
    /// exactly as before. `ack_path` is the file the replacement writes once
    /// its window is up: the old instance keeps its window — the token's
    /// origin surface, which mutter refuses once destroyed (mutter#3811) —
    /// alive until the ack lands.
    pub fn restart_with_token(&mut self, token: Receiver<String>, ack_path: PathBuf) -> bool {
        self.launch(Some((token, ack_path)))
    }

    fn launch(&mut self, restart: Option<(Receiver<String>, PathBuf)>) -> bool {
        if self.pending_terminal.is_some()
            || self
                .worker
                .as_ref()
                .is_some_and(|worker| !worker.is_finished())
        {
            return false;
        }
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
        let (sender, receiver) = mpsc::channel();
        self.receiver = Some(receiver);
        self.pending_terminal = None;
        let source_verifier = self.source_verifier.clone();
        let worker = thread::Builder::new()
            .name("flatpak-update".into())
            .spawn(move || {
                if !supported() {
                    let _ = sender.send(Event::Status(UpdateStatus::Unsupported));
                    return;
                }
                let _ = sender.send(Event::Status(UpdateStatus::Checking));
                let result = future::block_on(async {
                    let connection = zbus::connection::Builder::session()
                        .map_err(service_error)?
                        .method_timeout(METHOD_TIMEOUT)
                        .build()
                        .await
                        .map_err(service_error)?;
                    if let Some((token, ack_path)) = restart {
                        // Wait briefly for the activation token the UI thread
                        // requested from the compositor. A missing or late token
                        // must never block the restart: once the wait ends the
                        // update proceeds exactly as before (issue #41).
                        let activation = token.recv_timeout(TOKEN_WAIT).ok();
                        restart_latest(&connection, activation.as_deref(), &ack_path).await?;
                        let _ = sender.send(Event::RestartLaunched);
                        Ok(())
                    } else {
                        let running_deployment = read_running_deployment()?;
                        update(&connection, &sender, &running_deployment, source_verifier).await
                    }
                });
                if let Err(message) = result {
                    let _ = sender.send(Event::Status(UpdateStatus::Failed(message)));
                }
            });
        match worker {
            Ok(worker) => self.worker = Some(worker),
            Err(e) => {
                self.receiver = None;
                self.pending_terminal = Some(Event::Status(UpdateStatus::Failed(format!(
                    "Could not start the update service. {e}"
                ))));
            }
        }
        true
    }

    pub fn poll(&mut self) -> Option<Event> {
        if let Some(event) = self.pending_terminal.take() {
            if self
                .worker
                .as_ref()
                .is_some_and(|worker| !worker.is_finished())
            {
                self.pending_terminal = Some(event);
                return None;
            }
            if let Some(worker) = self.worker.take()
                && worker.join().is_err()
            {
                return Some(Event::Status(UpdateStatus::Failed(
                    "The update service stopped unexpectedly. Try again.".into(),
                )));
            }
            return Some(event);
        }

        let event = match self.receiver.as_ref()?.try_recv() {
            Ok(event) => event,
            Err(TryRecvError::Empty) => return None,
            Err(TryRecvError::Disconnected) => {
                if self
                    .worker
                    .as_ref()
                    .is_some_and(|worker| !worker.is_finished())
                {
                    return None;
                }
                self.receiver = None;
                if let Some(worker) = self.worker.take()
                    && worker.join().is_err()
                {
                    return Some(Event::Status(UpdateStatus::Failed(
                        "The update service stopped unexpectedly. Try again.".into(),
                    )));
                }
                return None;
            }
        };
        if matches!(event, Event::Status(ref status) if !status.busy()) {
            self.pending_terminal = Some(event);
            return self.poll();
        }
        Some(event)
    }
}

fn supported() -> bool {
    std::env::var("FLATPAK_ID").as_deref() == Ok(APP_ID)
        && std::fs::read("/.flatpak-info")
            .ok()
            .and_then(|bytes| parse_deployment(&bytes).ok())
            .is_some_and(|deployment| deployment.app_id == APP_ID)
}

fn service_error(error: impl std::fmt::Display) -> String {
    let detail = error.to_string();
    if detail.contains("AccessDenied")
        || detail.contains("NotAllowed")
        || detail.contains("Cancelled")
    {
        "Update permission was not granted. You can try again from Settings.".into()
    } else if detail.contains("NotSupported") {
        "Flatpak cannot apply this update automatically. Check your Software application.".into()
    } else if detail.contains("RemoteNotFound")
        || detail.contains("remote not found")
        || detail.contains("No such remote")
    {
        "This installation has no update source. Install the current SauceFX .flatpakref once."
            .into()
    } else {
        format!(
            "Could not update SauceFX: {}",
            detail.chars().take(240).collect::<String>()
        )
    }
}

async fn update(
    connection: &zbus::Connection,
    sender: &Sender<Event>,
    running: &Deployment,
    source_verifier: Option<Arc<SourceVerifier>>,
) -> Result<(), String> {
    let portal = zbus::Proxy::new(connection, SERVICE, PATH, SERVICE)
        .await
        .map_err(service_error)?;
    let options: HashMap<&str, Value<'_>> = HashMap::new();
    let handle: OwnedObjectPath = portal
        .call("CreateUpdateMonitor", &(options,))
        .await
        .map_err(service_error)?;
    let monitor = zbus::Proxy::new(connection, SERVICE, handle.as_str(), MONITOR)
        .await
        .map_err(service_error)?;
    let result = async {
        // Subscribe before Update: even an empty transaction can emit its
        // terminal progress before the method reply arrives.
        let mut progress = monitor
            .receive_signal("Progress")
            .await
            .map_err(service_error)?;
        let options: HashMap<&str, Value<'_>> = HashMap::new();
        let (): () = monitor
            .call("Update", &("", options))
            .await
            .map_err(service_error)?;
        let transaction = async {
            while let Some(message) = progress.next().await {
                let (info,): (Info,) = message.body().deserialize().map_err(service_error)?;
                let status = progress_status(
                    &info,
                    running,
                    check_deployment(Instant::now(), sender, latest_deployment(&portal)),
                )
                .await?;
                if !status.busy() {
                    return Ok(status);
                }
                if sender.send(Event::Status(status)).is_err() {
                    return Err("The update window closed.".to_string());
                }
            }
            Err("The update service disconnected. Try again.".into())
        };
        future::or(transaction, async {
            async_io::Timer::after(UPDATE_TIMEOUT).await;
            Err("The update took too long. Check your connection and try again.".into())
        })
        .await
    }
    .await;
    let close: Result<(), _> = monitor.call("Close", &()).await;
    let status = result?;
    let _ = close;
    let status = if status == UpdateStatus::UpToDate {
        let verification = match source_verifier {
            Some(check) => check(),
            None => {
                let flatpak_info = std::fs::read_to_string("/.flatpak-info").unwrap_or_default();
                verify_update_source_blocking(&running.installation, running)
                    .map_err(|problem| source_problem_message(problem, &flatpak_info))
            }
        };
        finalize_status(status, verification)
    } else {
        status
    };
    sender
        .send(Event::Status(status))
        .map_err(|_| "The update window closed.".to_string())
}

fn finalize_status(status: UpdateStatus, verification: Result<(), String>) -> UpdateStatus {
    match (status, verification) {
        (UpdateStatus::UpToDate, Err(message)) => UpdateStatus::SourceUnusable(message),
        (status, _) => status,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum SourceProblem {
    NoRemote,
    WrongRemote,
    Untrusted,
    Unreachable,
    InvalidSummary,
    Stale,
    Unreadable,
}

impl SourceProblem {
    fn message(self) -> String {
        match self {
            Self::NoRemote => "This installation has no usable update source. Reinstall SauceFX from its .flatpakref to restore updates.".into(),
            Self::WrongRemote => "This installation updates from a different source. Reinstall SauceFX from its official .flatpakref.".into(),
            Self::Untrusted => "This installation is not signed by the official SauceFX update key. Reinstall SauceFX from its .flatpakref.".into(),
            Self::Unreachable => "Could not reach the SauceFX update source. Check your connection and try again.".into(),
            Self::InvalidSummary => "The SauceFX update source signature is missing or invalid. Reinstall SauceFX from its .flatpakref.".into(),
            Self::Stale => "A newer SauceFX is published, but this installation's update source did not offer it. Reinstall SauceFX from its .flatpakref.".into(),
            Self::Unreadable => "Could not verify the update source for this installation. Reinstall SauceFX from its .flatpakref.".into(),
        }
    }
}

/// A check that could not reach the update source after a portal restart from
/// an older, network-less version is really a one-time sandbox inheritance
/// problem: quitting and reopening the app runs it with network again.
fn source_problem_message(problem: SourceProblem, flatpak_info: &str) -> String {
    if problem == SourceProblem::Unreachable && restarted_without_network(flatpak_info) {
        RESTART_WITHOUT_NETWORK.into()
    } else {
        problem.message()
    }
}

/// Reads network from `[Context] shared=` and the portal's
/// `[Instance] extra-args=`. A normal launch has `shared=ipc;network;`; a
/// restart from an older version has no `network` in `shared=` and the portal
/// adds `--unshare=network`.
fn restarted_without_network(flatpak_info: &str) -> bool {
    let mut section = "";
    let mut shared_without_network = false;
    let mut unshares_network = false;
    for line in flatpak_info.lines().map(str::trim) {
        if line.starts_with('[') && line.ends_with(']') {
            section = &line[1..line.len() - 1];
            continue;
        }
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        match (section, key) {
            ("Context", "shared") => {
                shared_without_network = !value.split(';').any(|share| share == "network")
            }
            ("Instance", "extra-args") => {
                unshares_network = value
                    .split_whitespace()
                    .any(|arg| arg == "--unshare=network")
            }
            _ => {}
        }
    }
    shared_without_network || unshares_network
}

fn deployment_origin(installation: &Path, running: &Deployment) -> Result<String, SourceProblem> {
    let path = installation
        .join("app")
        .join(&running.app_id)
        .join(&running.arch)
        .join(&running.branch)
        .join(&running.checkout)
        .join("deploy");
    let bytes = std::fs::read(&path).map_err(|_| SourceProblem::Unreadable)?;
    let end = bytes
        .iter()
        .position(|&b| b == 0)
        .ok_or(SourceProblem::Unreadable)?;
    let origin = std::str::from_utf8(&bytes[..end]).map_err(|_| SourceProblem::Unreadable)?;
    if origin.is_empty()
        || origin.len() > 255
        || origin.bytes().any(|b| b == b'/' || b == b'\\' || b < 0x20)
    {
        return Err(SourceProblem::NoRemote);
    }
    Ok(origin.to_owned())
}

#[derive(Debug)]
struct RemoteConfig {
    url: String,
    gpg_verify: bool,
    gpg_verify_summary: bool,
}

fn remote_config(installation: &Path, origin: &str) -> Result<RemoteConfig, SourceProblem> {
    let text = std::fs::read_to_string(installation.join("repo/config"))
        .map_err(|_| SourceProblem::Unreadable)?;
    let header = format!("[remote \"{origin}\"]");
    let mut active = false;
    let mut url = None;
    let mut gpg_verify = false;
    let mut gpg_verify_summary = false;
    for line in text.lines().map(str::trim) {
        if line.starts_with('[') && line.ends_with(']') {
            active = line == header;
            continue;
        }
        if !active {
            continue;
        }
        if let Some(v) = line.strip_prefix("url=") {
            url = Some(v.to_owned());
        } else if let Some(v) = line.strip_prefix("gpg-verify=") {
            gpg_verify = v == "true";
        } else if let Some(v) = line.strip_prefix("gpg-verify-summary=") {
            gpg_verify_summary = v == "true";
        }
    }
    let url = url.ok_or(SourceProblem::NoRemote)?;
    if url.is_empty() {
        return Err(SourceProblem::NoRemote);
    }
    Ok(RemoteConfig {
        url,
        gpg_verify,
        gpg_verify_summary,
    })
}

fn normalize_repo_url(url: &str) -> &str {
    url.trim_end_matches('/')
}

fn check_remote(remote: &RemoteConfig) -> Result<(), SourceProblem> {
    if !remote.gpg_verify || !remote.gpg_verify_summary {
        return Err(SourceProblem::Untrusted);
    }
    if normalize_repo_url(&remote.url) != normalize_repo_url(PRODUCTION_REPO_URL) {
        return Err(SourceProblem::WrongRemote);
    }
    Ok(())
}

fn keyring_has_production_fingerprint(text: &str) -> bool {
    text.lines().any(|line| {
        line.starts_with("fpr:") && line.split(':').nth(9) == Some(PRODUCTION_KEY_FINGERPRINT)
    })
}

fn trusted_key_contains_production(
    installation: &Path,
    origin: &str,
) -> Result<bool, SourceProblem> {
    let path = installation
        .join("repo")
        .join(format!("{origin}.trustedkeys.gpg"));
    if std::fs::metadata(&path).is_err() {
        return Err(SourceProblem::Untrusted);
    }
    let output = std::process::Command::new("gpg")
        .args(["--batch", "--with-colons", "--show-keys"])
        .arg(&path)
        .output()
        .map_err(|_| SourceProblem::Unreadable)?;
    if !output.status.success() {
        return Ok(false);
    }
    let text = String::from_utf8_lossy(&output.stdout);
    Ok(keyring_has_production_fingerprint(&text))
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct PublishedSource {
    commit: String,
    signature_valid: bool,
}

fn check_published(source: &PublishedSource, running: &Deployment) -> Result<(), SourceProblem> {
    if !source.signature_valid {
        return Err(SourceProblem::InvalidSummary);
    }
    if source.commit != running.commit {
        return Err(SourceProblem::Stale);
    }
    Ok(())
}

/// The signed payload is one ostree commit id; anything else is unusable.
fn parse_published_commit(text: &str) -> Result<String, SourceProblem> {
    let commit = text.trim();
    if commit.len() != 64 || !commit.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Err(SourceProblem::Unreachable);
    }
    Ok(commit.to_ascii_lowercase())
}

fn fetch_published_source() -> Result<PublishedSource, SourceProblem> {
    let dir = tempfile::tempdir().map_err(|_| SourceProblem::Unreachable)?;
    let signature = dir.path().join("app-commit.txt.sig");
    let commit_file = dir.path().join("app-commit.txt");
    let key_file = dir.path().join("production.gpg");
    std::fs::write(&key_file, PRODUCTION_KEY).map_err(|_| SourceProblem::Unreachable)?;
    for (name, destination) in [
        ("app-commit.txt", &commit_file),
        ("app-commit.txt.sig", &signature),
    ] {
        let url = format!("{PRODUCTION_REPO_URL}{name}");
        let status = std::process::Command::new("curl")
            .args([
                "--fail",
                "--silent",
                "--show-error",
                "--location",
                "--proto",
                "=https",
                "--proto-redir",
                "=https",
                "--max-time",
                "10",
                "--max-filesize",
                "2097152",
                "--output",
            ])
            .arg(destination)
            .arg(&url)
            .status()
            .map_err(|_| SourceProblem::Unreachable)?;
        if !status.success() {
            return Err(SourceProblem::Unreachable);
        }
    }
    let commit = std::fs::read_to_string(&commit_file).map_err(|_| SourceProblem::Unreachable)?;
    let commit = parse_published_commit(&commit)?;
    let home = dir.path().join("gnupg");
    std::fs::create_dir_all(&home).map_err(|_| SourceProblem::Unreachable)?;
    let import = std::process::Command::new("gpg")
        .args(["--batch", "--homedir"])
        .arg(&home)
        .arg("--import")
        .arg(&key_file)
        .status()
        .map_err(|_| SourceProblem::Unreachable)?;
    if !import.success() {
        return Err(SourceProblem::InvalidSummary);
    }
    let verify = std::process::Command::new("gpg")
        .args(["--batch", "--homedir"])
        .arg(&home)
        .args(["--status-fd", "1", "--verify"])
        .arg(&signature)
        .arg(&commit_file)
        .output()
        .map_err(|_| SourceProblem::Unreachable)?;
    let status_text = String::from_utf8_lossy(&verify.stdout);
    let rejected = ["EXPKEYSIG", "EXPSIG", "REVKEYSIG", "BADSIG", "ERRSIG"]
        .iter()
        .any(|tag| status_text.contains(tag));
    let valid = status_text
        .lines()
        .any(|line| line.starts_with("[GNUPG:] VALIDSIG "));
    if !verify.status.success() || rejected || !valid {
        return Err(SourceProblem::InvalidSummary);
    }
    Ok(PublishedSource {
        commit,
        signature_valid: true,
    })
}

fn verify_update_source_blocking(
    installation: &Path,
    running: &Deployment,
) -> Result<(), SourceProblem> {
    verify_update_source_with(installation, running, fetch_published_source)
}

fn verify_update_source_with<F>(
    installation: &Path,
    running: &Deployment,
    fetch: F,
) -> Result<(), SourceProblem>
where
    F: FnOnce() -> Result<PublishedSource, SourceProblem>,
{
    let origin = deployment_origin(installation, running)?;
    let remote = remote_config(installation, &origin)?;
    check_remote(&remote)?;
    if !trusted_key_contains_production(installation, &origin)? {
        return Err(SourceProblem::Untrusted);
    }
    let published = fetch()?;
    check_published(&published, running)
}

#[derive(Debug, PartialEq, Eq)]
struct Deployment {
    app_id: String,
    arch: String,
    branch: String,
    installation: PathBuf,
    // Subpath deployments may append a suffix to the commit.
    checkout: String,
    commit: String,
}

fn read_running_deployment() -> Result<Deployment, String> {
    let bytes = std::fs::read("/.flatpak-info").map_err(|_| METADATA_ERROR.to_string())?;
    parse_deployment(&bytes).map_err(|_| METADATA_ERROR.to_string())
}

fn deployment_field<'a>(values: &HashMap<&str, &'a str>, key: &str) -> Result<&'a str, String> {
    values
        .get(key)
        .copied()
        .ok_or_else(|| METADATA_ERROR.to_string())
}

fn parse_deployment(bytes: &[u8]) -> Result<Deployment, String> {
    if bytes.len() > METADATA_LIMIT {
        return Err(METADATA_ERROR.into());
    }
    let text = std::str::from_utf8(bytes).map_err(|_| METADATA_ERROR)?;
    let mut section = "";
    let mut application = HashMap::new();
    let mut instance = HashMap::new();
    for line in text.lines() {
        let line = line.trim_end_matches('\r');
        if line.starts_with('[') && line.ends_with(']') {
            section = &line[1..line.len() - 1];
            continue;
        }
        let Some((key, raw_value)) = line.split_once('=') else {
            continue;
        };
        let target = match section {
            "Application" => &mut application,
            "Instance" => &mut instance,
            _ => continue,
        };
        if target.contains_key(key) {
            return Err(METADATA_ERROR.into());
        }
        target.insert(key, raw_value);
    }

    let app_id = deployment_field(&application, "name")?.to_string();
    let arch = deployment_field(&instance, "arch")?.to_string();
    let branch = deployment_field(&instance, "branch")?.to_string();
    let commit = deployment_field(&instance, "app-commit")?.to_string();
    let deployment_path = instance
        .get("original-app-path")
        .or_else(|| instance.get("app-path"))
        .ok_or_else(|| METADATA_ERROR.to_string())?;
    let deployment_path = decode_keyfile_path(deployment_path)?;
    if app_id != APP_ID || arch.is_empty() || branch.is_empty() {
        return Err(METADATA_ERROR.into());
    }
    let (installation, checkout) =
        deployment_installation(&deployment_path, &app_id, &arch, &branch, &commit)?;

    Ok(Deployment {
        app_id,
        arch,
        branch,
        installation,
        checkout,
        commit,
    })
}

fn deployment_installation(
    app_path: &Path,
    app_id: &str,
    arch: &str,
    branch: &str,
    app_commit: &str,
) -> Result<(PathBuf, String), String> {
    if !app_path.is_absolute()
        || app_commit.len() != 64
        || !app_commit
            .bytes()
            .all(|byte| matches!(byte, b'0'..=b'9' | b'a'..=b'f'))
    {
        return Err(METADATA_ERROR.into());
    }
    let components: Vec<_> = app_path.components().collect();
    if components.len() < 7 {
        return Err(METADATA_ERROR.into());
    }
    let suffix = &components[components.len() - 6..];
    if !matches!(suffix[0], Component::Normal(name) if name == "app")
        || !matches!(suffix[1], Component::Normal(name) if name.to_str() == Some(app_id))
        || !matches!(suffix[2], Component::Normal(name) if name.to_str() == Some(arch))
        || !matches!(suffix[3], Component::Normal(name) if name.to_str() == Some(branch))
        || !matches!(suffix[5], Component::Normal(name) if name == "files")
        || crate::paths::has_dot_components(app_path)
    {
        return Err(METADATA_ERROR.into());
    }
    let checkout = match suffix[4] {
        Component::Normal(name) => name.to_str().ok_or(METADATA_ERROR)?,
        _ => return Err(METADATA_ERROR.into()),
    };
    if checkout != app_commit
        && !checkout.strip_prefix(app_commit).is_some_and(|subpath| {
            subpath.starts_with('-') && subpath.len() > 1 && subpath.len() <= 256
        })
    {
        return Err(METADATA_ERROR.into());
    }
    app_path
        .ancestors()
        .nth(6)
        .map(|dir| (dir.to_path_buf(), checkout.to_owned()))
        .ok_or_else(|| METADATA_ERROR.into())
}

fn decode_keyfile_path(value: &str) -> Result<PathBuf, String> {
    let mut path = String::with_capacity(value.len());
    let mut chars = value.chars();
    while let Some(ch) = chars.next() {
        if ch == '\\' {
            match chars.next() {
                Some('s') => path.push(' '),
                Some('t') => path.push('\t'),
                Some('n') => path.push('\n'),
                Some('r') => path.push('\r'),
                Some('\\') => path.push('\\'),
                _ => return Err(METADATA_ERROR.into()),
            }
        } else {
            path.push(ch);
        }
    }
    if !path.starts_with('/') {
        return Err(METADATA_ERROR.into());
    }
    Ok(PathBuf::from(path))
}

async fn check_deployment(
    started: Instant,
    sender: &Sender<Event>,
    query: impl Future<Output = Result<Deployment, String>>,
) -> Result<Deployment, String> {
    // The transaction has finished. Don't leave Settings at 99% while the
    // new sandbox starts and we check which deployment is actually active.
    sender
        .send(Event::Status(UpdateStatus::Checking))
        .map_err(|_| "The update window closed.".to_string())?;
    future::or(query, async {
        async_io::Timer::at(started + DEPLOYMENT_TIMEOUT).await;
        Err("Flatpak timed out while checking the installed version. Try again.".into())
    })
    .await
}

async fn latest_deployment(portal: &zbus::Proxy<'_>) -> Result<Deployment, String> {
    let mut exited = portal
        .receive_signal("SpawnExited")
        .await
        .map_err(service_error)?;
    let (reader, writer) = UnixStream::pair().map_err(|_| METADATA_ERROR.to_string())?;
    reader
        .set_nonblocking(true)
        .map_err(|_| METADATA_ERROR.to_string())?;
    let cwd = b"/app\0".to_vec();
    let argv = vec![b"/usr/bin/cat\0".to_vec(), b"/.flatpak-info\0".to_vec()];
    let envs = HashMap::<String, String>::new();
    let fds = HashMap::from([(1u32, Fd::from(writer.as_fd()))]);
    let options: HashMap<&str, Value<'_>> = HashMap::new();
    let pid = portal
        .call("Spawn", &(cwd, argv, fds, envs, LATEST_VERSION, options))
        .await
        .map_err(service_error)?;
    if pid == 0 {
        return Err(METADATA_ERROR.into());
    }
    drop(writer);

    let capture = async {
        let mut reader = async_io::Async::new(reader).map_err(|_| METADATA_ERROR.to_string())?;
        let mut output = Vec::with_capacity(1024);
        let mut buffer = [0u8; 2048];
        loop {
            let count = reader
                .read(&mut buffer)
                .await
                .map_err(|_| METADATA_ERROR.to_string())?;
            if count == 0 {
                return Ok(output);
            }
            if output.len() + count > METADATA_LIMIT {
                return Err(METADATA_ERROR.to_string());
            }
            output.extend_from_slice(&buffer[..count]);
        }
    };
    let process_exit = async {
        while let Some(message) = exited.next().await {
            let (candidate, status): (u32, u32) =
                message.body().deserialize().map_err(service_error)?;
            if message
                .header()
                .path()
                .is_some_and(|path| path == portal.path())
                && candidate == pid
            {
                let wait_status = status as i32;
                if !libc::WIFEXITED(wait_status) || libc::WEXITSTATUS(wait_status) != 0 {
                    return Err(METADATA_ERROR.to_string());
                }
                return Ok(());
            }
        }
        Err(METADATA_ERROR.to_string())
    };
    let (bytes, ()) = future::try_zip(capture, process_exit).await?;
    parse_deployment(&bytes).map_err(|_| METADATA_ERROR.to_string())
}

fn number(info: &Info, key: &str) -> Result<Option<u32>, String> {
    info.get(key)
        .map(|value| {
            u32::try_from(value)
                .map_err(|_| format!("The update service sent an invalid {key} value."))
        })
        .transpose()
}

fn classify_terminal(
    code: u32,
    running: &Deployment,
    deployed: &Deployment,
) -> Result<UpdateStatus, String> {
    if !matches!(code, 1 | 2) {
        return Err(METADATA_ERROR.into());
    }
    if running.app_id != deployed.app_id
        || running.arch != deployed.arch
        || running.branch != deployed.branch
        || running.installation != deployed.installation
    {
        return Err(METADATA_ERROR.into());
    }
    Ok(if running.commit == deployed.commit {
        UpdateStatus::UpToDate
    } else {
        UpdateStatus::RestartRequired
    })
}

async fn progress_status<F>(
    info: &Info,
    running: &Deployment,
    deployment: F,
) -> Result<UpdateStatus, String>
where
    F: Future<Output = Result<Deployment, String>>,
{
    let status = number(info, "status")?.ok_or("The update service omitted its status.")?;
    match status {
        0 => {
            let progress = number(info, "progress")?.unwrap_or(0);
            let operations = number(info, "n_ops")?.unwrap_or(1).max(1);
            let operation = number(info, "op")?.unwrap_or(0).min(operations - 1);
            let percent =
                (u64::from(operation) * 100 + u64::from(progress.min(100))) / u64::from(operations);
            Ok(UpdateStatus::Installing((percent as u32).min(99)))
        }
        1 | 2 => classify_terminal(status, running, &deployment.await?),
        3 => {
            let detail = info
                .get("error_message")
                .and_then(|value| <&str>::try_from(value).ok())
                .unwrap_or("The update could not be installed. Try again.");
            Ok(classify_failure(detail))
        }
        _ => Err("The update service returned an unknown status.".into()),
    }
}

/// Fatal portal errors that name a source problem must not look like a local
/// failure the user can simply retry.
fn classify_failure(detail: &str) -> UpdateStatus {
    let lower = detail.to_ascii_lowercase();
    if lower.contains("requires new permissions") || lower.contains("self update not supported") {
        return UpdateStatus::SourceUnusable(
            "This SauceFX update needs permissions Flatpak cannot grant in-app. Update SauceFX from your Software application.".into(),
        );
    }
    let mentions = |terms: &[&str]| terms.iter().any(|term| lower.contains(term));
    if mentions(&[
        "remote not found",
        "no such remote",
        "remotenotfound",
        "no such ref",
    ]) {
        return UpdateStatus::SourceUnusable(SourceProblem::NoRemote.message());
    }
    // The portal often wraps network errors in a message about fetching a
    // remote's signature. Only an actual verification failure warrants the
    // signing-key recovery instructions.
    if mentions(&[
        "timed out",
        "timeout",
        "network is unreachable",
        "could not resolve",
        "connection refused",
        "connection reset",
        "temporarily unavailable",
        "certificate",
        "service unavailable",
        "tls handshake",
    ]) {
        return UpdateStatus::Failed(SourceProblem::Unreachable.message());
    }
    if mentions(&["not trusted", "untrusted", "keyring", "gpg", "signature"])
        && !mentions(&["failed to fetch", "failed to download"])
    {
        return UpdateStatus::SourceUnusable(SourceProblem::InvalidSummary.message());
    }
    UpdateStatus::Failed(service_error(detail))
}

async fn restart_latest(
    connection: &zbus::Connection,
    activation_token: Option<&str>,
    ack_path: &Path,
) -> Result<(), String> {
    let portal = zbus::Proxy::new(connection, SERVICE, PATH, SERVICE)
        .await
        .map_err(service_error)?;
    let cwd = b"/app\0".to_vec();
    let argv = vec![b"/app/bin/SauceFX\0".to_vec(), b"--restart-wait\0".to_vec()];
    // Inherit the normal stdout/stderr so a failed replacement startup is
    // diagnosable, just like launching the application normally.
    use std::os::fd::AsFd;
    let stdout = std::io::stdout();
    let stderr = std::io::stderr();
    let fds: HashMap<u32, Fd<'_>> =
        HashMap::from([(1, Fd::from(stdout.as_fd())), (2, Fd::from(stderr.as_fd()))]);
    // Preserve only the app's data paths. Older portal versions do not
    // retain XDG_STATE_HOME when creating the replacement sandbox. The
    // portal replaces the environment wholesale from this map, so anything
    // diagnostic we want the replacement to keep (the input trace) must be
    // forwarded here explicitly — a traced old instance otherwise spawns a
    // silent replacement (issue #41 follow-up).
    let mut envs: HashMap<String, String> = [
        "XDG_STATE_HOME",
        "XDG_DATA_HOME",
        "XDG_CONFIG_HOME",
        "XDG_CACHE_HOME",
        "SAUCEFX_TRACE_INPUT",
    ]
    .into_iter()
    .filter_map(|name| {
        std::env::var(name)
            .ok()
            .filter(|value| !value.is_empty())
            .map(|value| (name.to_string(), value))
    })
    .collect();
    if let Some(token) = activation_token {
        // Hand the replacement instance a Wayland activation token so the
        // compositor focuses its window instead of mapping it unactivated
        // (issue #41). Slint >= 1.19 consumes XDG_ACTIVATION_TOKEN at window creation;
        // runtimes that do not know the variable simply ignore it.
        envs.insert("XDG_ACTIVATION_TOKEN".to_string(), token.to_string());
    }
    // The new instance confirms its reservation first, then acknowledges
    // the mapped window so its activation token stays valid (issue #41).
    let ready_path = crate::restart::ready_path_for_ack(ack_path);
    envs.insert(
        RESTART_READY_ENV.to_string(),
        ready_path.to_string_lossy().into_owned(),
    );
    envs.insert(
        "SAUCEFX_RESTART_ACK_PATH".to_string(),
        ack_path.to_string_lossy().into_owned(),
    );
    let options: HashMap<&str, Value<'_>> = HashMap::new();
    let mut started = portal
        .receive_signal("SpawnStarted")
        .await
        .map_err(service_error)?;
    let mut exited = portal
        .receive_signal("SpawnExited")
        .await
        .map_err(service_error)?;
    // LATEST_VERSION=2 uses the new deployment; NOTIFY_START=64 confirms it
    // started before the running application saves, stops audio and exits.
    let pid: u32 = portal
        .call("Spawn", &(cwd, argv, fds, envs, 66u32, options))
        .await
        .map_err(service_error)?;
    if pid == 0 {
        return Err("Flatpak could not start the updated version. Try again.".into());
    }
    let ready = async {
        while let Some(message) = started.next().await {
            let (candidate, _relative): (u32, u32) =
                message.body().deserialize().map_err(service_error)?;
            if candidate == pid {
                // SpawnStarted alone can precede an immediate exit. Keep the
                // current session running until the new executable has also
                // reserved the handoff in the same login session.
                while !ready_path.is_file() {
                    async_io::Timer::after(Duration::from_millis(50)).await;
                }
                return Ok(());
            }
        }
        Err("Flatpak disconnected before starting the update. Try again.".into())
    };
    let failed = async {
        while let Some(message) = exited.next().await {
            let (candidate, _status): (u32, u32) =
                message.body().deserialize().map_err(service_error)?;
            if candidate == pid {
                return Err("The updated application could not start. Try again.".into());
            }
        }
        Err("Flatpak disconnected before starting the update. Try again.".into())
    };
    future::or(future::or(ready, failed), async {
        async_io::Timer::after(SPAWN_CONFIRM_TIMEOUT).await;
        Err("Flatpak did not confirm the restart. Try again.".into())
    })
    .await
}

#[cfg(test)]
mod tests {
    use super::*;

    const RUNNING_COMMIT: &str = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const UPDATED_COMMIT: &str = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

    fn metadata(root: &str, name: &str, arch: &str, branch: &str, commit: &str) -> String {
        format!(
            "[Application]\nname={name}\n\
             [Instance]\narch={arch}\nbranch={branch}\napp-commit={commit}\n\
             app-path={root}/app/{name}/{arch}/{branch}/{commit}/files\n"
        )
    }

    fn deployment(commit: &str) -> Deployment {
        parse_deployment(
            metadata("/var/lib/flatpak", APP_ID, "x86_64", "master", commit).as_bytes(),
        )
        .unwrap()
    }

    fn terminal_status(
        code: u32,
        deployed: Result<Deployment, String>,
    ) -> Result<UpdateStatus, String> {
        future::block_on(progress_status(
            &HashMap::from([("status".into(), code.into())]),
            &deployment(RUNNING_COMMIT),
            future::ready(deployed),
        ))
    }

    #[test]
    fn rejects_dot_components_in_deployment_root() {
        for root in [
            "/var/./lib/flatpak",
            "/var/lib/flatpak/.",
            "/var/lib/flatpak/..",
        ] {
            let data = metadata(root, APP_ID, "x86_64", "master", RUNNING_COMMIT);
            assert!(parse_deployment(data.as_bytes()).is_err(), "{root}");
        }
    }

    #[test]
    fn validates_running_application_identity() {
        // A wrong app id, a duplicate key, or a missing instance field is
        // rejected by the strict parser that `supported()` now uses.
        assert!(parse_deployment(
            "[Application]\nname=wrong\n[Instance]\narch=x86_64\nbranch=master\napp-commit=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\napp-path=/var/lib/flatpak/app/io.github.sauucee.SauceFX/x86_64/master/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/files\n"
                .as_bytes()
        )
        .is_err());
        assert!(
            parse_deployment(
                "[Application]\nname=io.github.sauucee.SauceFX\nname=io.github.sauucee.SauceFX\n"
                    .as_bytes()
            )
            .is_err()
        );
        assert_eq!(
            parse_deployment(
                metadata(
                    "/var/lib/flatpak",
                    APP_ID,
                    "x86_64",
                    "master",
                    RUNNING_COMMIT
                )
                .as_bytes()
            )
            .unwrap()
            .commit,
            RUNNING_COMMIT
        );
    }

    #[test]
    fn terminal_status_is_not_delivered_until_the_worker_can_accept_restart() {
        let timeout = Duration::from_secs(5);
        let (sender, receiver) = mpsc::channel();
        let (ready_tx, ready_rx) = mpsc::channel();
        let (release_tx, release_rx) = mpsc::channel();
        let worker = thread::spawn(move || {
            sender
                .send(Event::Status(UpdateStatus::RestartRequired))
                .unwrap();
            ready_tx.send(()).unwrap();
            let _ = release_rx.recv();
        });
        ready_rx
            .recv_timeout(timeout)
            .expect("worker sent terminal event before poll");
        let mut updater = Updater {
            receiver: Some(receiver),
            worker: Some(worker),
            ..Updater::default()
        };
        // A synchronous join regression must fail the test, not hang it.
        let (polled_tx, polled_rx) = mpsc::channel();
        let poller = thread::spawn(move || {
            let _ = polled_tx.send(updater.poll());
            updater
        });
        let first_poll = polled_rx
            .recv_timeout(timeout)
            .expect("poll must return while the worker is blocked");
        assert!(first_poll.is_none());
        let mut updater = poller.join().unwrap();
        assert!(updater.pending_terminal.is_some());
        release_tx.send(()).unwrap();
        let deadline = std::time::Instant::now() + timeout;
        while !updater.worker.as_ref().is_some_and(JoinHandle::is_finished) {
            assert!(
                std::time::Instant::now() < deadline,
                "worker did not finish after release"
            );
            thread::sleep(Duration::from_millis(1));
        }
        assert!(matches!(
            updater.poll(),
            Some(Event::Status(UpdateStatus::RestartRequired))
        ));
    }

    #[test]
    fn receiver_only_updater_returns_stashed_terminal_event() {
        let (sender, receiver) = mpsc::channel();
        let mut updater = Updater {
            receiver: Some(receiver),
            ..Updater::default()
        };
        sender
            .send(Event::Status(UpdateStatus::RestartRequired))
            .unwrap();
        assert!(matches!(
            updater.poll(),
            Some(Event::Status(UpdateStatus::RestartRequired))
        ));
    }

    #[test]
    fn empty_recheck_keeps_an_installed_update_pending_restart() {
        let (sender, receiver) = mpsc::channel();
        let mut updater = Updater {
            receiver: Some(receiver),
            ..Updater::default()
        };
        for code in [2, 1] {
            sender
                .send(Event::Status(
                    terminal_status(code, Ok(deployment(UPDATED_COMMIT))).unwrap(),
                ))
                .unwrap();
            assert!(matches!(
                updater.poll(),
                Some(Event::Status(UpdateStatus::RestartRequired))
            ));
        }
    }

    #[test]
    fn a_fresh_current_deployment_can_clear_a_previous_restart_result() {
        let (sender, receiver) = mpsc::channel();
        let mut updater = Updater {
            receiver: Some(receiver),
            ..Updater::default()
        };
        for (commit, expected) in [
            (UPDATED_COMMIT, UpdateStatus::RestartRequired),
            (RUNNING_COMMIT, UpdateStatus::UpToDate),
        ] {
            sender
                .send(Event::Status(
                    terminal_status(2, Ok(deployment(commit))).unwrap(),
                ))
                .unwrap();
            assert!(matches!(updater.poll(), Some(Event::Status(status)) if status == expected));
        }
    }

    #[test]
    fn newest_deployment_path_is_authoritative_over_the_previous_mount() {
        let metadata = format!(
            "[Application]\nname={APP_ID}\n[Instance]\narch=x86_64\nbranch=master\napp-commit={UPDATED_COMMIT}\napp-path=/var/lib/flatpak/app/{APP_ID}/x86_64/master/{RUNNING_COMMIT}/files\noriginal-app-path=/var/lib/flatpak/app/{APP_ID}/x86_64/master/{UPDATED_COMMIT}/files\n"
        );
        let updated = parse_deployment(metadata.as_bytes()).unwrap();
        assert_eq!(updated.commit, UPDATED_COMMIT);
        assert_eq!(
            classify_terminal(2, &deployment(RUNNING_COMMIT), &updated).unwrap(),
            UpdateStatus::RestartRequired
        );

        let missing_app_mount = format!(
            "[Application]\nname={APP_ID}\n[Instance]\narch=x86_64\nbranch=master\napp-commit={UPDATED_COMMIT}\napp-path=\noriginal-app-path=/var/lib/flatpak/app/{APP_ID}/x86_64/master/{UPDATED_COMMIT}/files\n"
        );
        assert_eq!(
            parse_deployment(missing_app_mount.as_bytes())
                .unwrap()
                .commit,
            UPDATED_COMMIT
        );
    }

    #[test]
    fn current_app_never_requires_restart_after_empty_or_completed_transaction() {
        for code in [1, 2] {
            assert_eq!(
                terminal_status(code, Ok(deployment(RUNNING_COMMIT))).unwrap(),
                UpdateStatus::UpToDate
            );
        }
    }

    #[test]
    fn runtime_only_change_does_not_report_an_app_update() {
        let running = metadata(
            "/var/lib/flatpak",
            APP_ID,
            "x86_64",
            "master",
            RUNNING_COMMIT,
        );
        let deployed = format!("{running}runtime-commit={UPDATED_COMMIT}\n");
        assert_eq!(
            terminal_status(2, parse_deployment(deployed.as_bytes())).unwrap(),
            UpdateStatus::UpToDate
        );
    }

    #[test]
    fn runtime_only_change_on_an_empty_transaction_does_not_report_an_app_update() {
        let running = metadata(
            "/var/lib/flatpak",
            APP_ID,
            "x86_64",
            "master",
            RUNNING_COMMIT,
        );
        let deployed = format!("{running}runtime-commit={UPDATED_COMMIT}\n");
        assert_eq!(
            terminal_status(1, parse_deployment(deployed.as_bytes())).unwrap(),
            UpdateStatus::UpToDate
        );
    }

    #[test]
    fn malformed_deployed_metadata_never_reports_success() {
        let malformed = metadata(
            "/var/lib/flatpak",
            APP_ID,
            "x86_64",
            "master",
            UPDATED_COMMIT,
        )
        .replace(&format!("app-commit={UPDATED_COMMIT}\n"), "");
        for code in [1, 2] {
            assert!(terminal_status(code, parse_deployment(malformed.as_bytes())).is_err());
        }
    }

    #[test]
    fn subpath_checkout_is_compared_by_commit_not_directory_name() {
        let with_suffix = |commit: &str| {
            metadata("/var/lib/flatpak", APP_ID, "x86_64", "master", commit)
                .replace(&format!("/{commit}/files"), &format!("/{commit}-en/files"))
        };
        assert_eq!(
            terminal_status(2, parse_deployment(with_suffix(RUNNING_COMMIT).as_bytes())).unwrap(),
            UpdateStatus::UpToDate
        );
        assert_eq!(
            terminal_status(2, parse_deployment(with_suffix(UPDATED_COMMIT).as_bytes())).unwrap(),
            UpdateStatus::RestartRequired
        );
    }

    #[test]
    fn changed_app_commit_requires_restart_even_with_the_same_version() {
        assert_eq!(
            terminal_status(2, Ok(deployment(UPDATED_COMMIT))).unwrap(),
            UpdateStatus::RestartRequired
        );
    }

    #[test]
    fn empty_transaction_detects_an_update_already_installed_outside_the_process() {
        assert_eq!(
            terminal_status(1, Ok(deployment(UPDATED_COMMIT))).unwrap(),
            UpdateStatus::RestartRequired
        );
    }

    #[test]
    fn deployment_query_failure_never_reports_success() {
        for code in [1, 2] {
            assert_eq!(
                terminal_status(code, Err("Deployment query failed.".into())),
                Err("Deployment query failed.".into())
            );
        }
    }

    #[test]
    fn a_cold_deployment_can_finish_verifying_after_a_minute() {
        let (sender, receiver) = mpsc::channel();
        let started = Instant::now() - Duration::from_secs(65);
        let result = future::block_on(check_deployment(started, &sender, async {
            future::yield_now().await;
            Ok(deployment(UPDATED_COMMIT))
        }));
        assert_eq!(result, Ok(deployment(UPDATED_COMMIT)));
        assert!(matches!(
            receiver.try_recv(),
            Ok(Event::Status(UpdateStatus::Checking))
        ));
        assert_eq!(
            terminal_status(2, result),
            Ok(UpdateStatus::RestartRequired)
        );
    }

    #[test]
    fn a_stalled_deployment_check_has_a_retryable_timeout() {
        let (sender, _receiver) = mpsc::channel();
        let started = Instant::now() - DEPLOYMENT_TIMEOUT;
        let err =
            future::block_on(check_deployment(started, &sender, future::pending())).unwrap_err();
        assert!(err.contains("timed out"), "{err}");
        let status = UpdateStatus::Failed(err);
        assert_eq!(status.action_label(), "Try again");
        assert!(status.action_enabled());
    }

    #[test]
    fn deployment_identity_must_match_before_commits_are_compared() {
        for text in [
            metadata(
                "/home/test/.local/share/flatpak",
                APP_ID,
                "x86_64",
                "master",
                UPDATED_COMMIT,
            ),
            metadata(
                "/var/lib/flatpak",
                APP_ID,
                "aarch64",
                "master",
                UPDATED_COMMIT,
            ),
            metadata("/var/lib/flatpak", APP_ID, "x86_64", "beta", UPDATED_COMMIT),
            metadata(
                "/var/lib/flatpak",
                "io.github.example.Other",
                "x86_64",
                "master",
                UPDATED_COMMIT,
            ),
            format!(
                "[Application]\nname={APP_ID}\n[Instance]\narch=x86_64\nbranch=master\napp-commit={UPDATED_COMMIT}\napp-path=/var/lib/flatpak/app/{APP_ID}/x86_64/master/{RUNNING_COMMIT}/files\noriginal-app-path=/home/test/.local/share/flatpak/app/{APP_ID}/x86_64/master/{UPDATED_COMMIT}/files\n"
            ),
        ] {
            for code in [1, 2] {
                assert!(terminal_status(code, parse_deployment(text.as_bytes())).is_err());
            }
        }
    }

    #[test]
    fn deployment_metadata_requires_unambiguous_instance_fields_and_a_valid_layout() {
        let valid = metadata(
            "/var/lib/flatpak",
            APP_ID,
            "x86_64",
            "master",
            RUNNING_COMMIT,
        );
        for invalid in [
            valid.replace("[Instance]", "[Other]"),
            valid.replace("arch=x86_64\n", ""),
            valid.replace("branch=master\n", ""),
            valid.replace(&format!("app-commit={RUNNING_COMMIT}\n"), ""),
            valid.replace(RUNNING_COMMIT, "not-a-commit"),
            valid.replace("app-commit=", "app-commit=ABC"),
            valid.replace("app-path=/var/lib", "app-path=var/lib"),
            valid.replace(
                "/app/io.github.sauucee.SauceFX/",
                "/app/io.github.example.Other/",
            ),
            valid.replace("/x86_64/master/", "/aarch64/master/"),
            valid.replace("/master/", "/beta/"),
            valid.replace("/files\n", "/../files\n"),
            format!("{valid}app-commit={UPDATED_COMMIT}\n"),
            format!("{valid}[Application]\nname=io.github.example.Other\n"),
            format!("{valid}\n[Instance]\noriginal-app-path=relative\n"),
        ] {
            assert!(
                parse_deployment(invalid.as_bytes()).is_err(),
                "accepted {invalid}"
            );
        }
        assert!(parse_deployment(b"\xff").is_err());
        assert!(parse_deployment(&vec![b' '; METADATA_LIMIT + 1]).is_err());
    }

    #[test]
    fn escaped_installation_paths_compare_as_keyfile_strings() {
        let escaped = metadata(
            "/home/test/Flatpak\\sApps",
            APP_ID,
            "x86_64",
            "master",
            RUNNING_COMMIT,
        );
        let plain = metadata(
            "/home/test/Flatpak Apps",
            APP_ID,
            "x86_64",
            "master",
            RUNNING_COMMIT,
        );
        assert_eq!(
            parse_deployment(escaped.as_bytes()).unwrap(),
            parse_deployment(plain.as_bytes()).unwrap()
        );
    }

    #[test]
    fn failed_transactions_do_not_query_or_report_a_deployment() {
        for (info, source_unusable) in [
            (HashMap::from([("status".into(), 3u32.into())]), false),
            (
                HashMap::from([
                    ("status".into(), 3u32.into()),
                    (
                        "error_message".into(),
                        OwnedValue::from(zbus::zvariant::Str::from("signature rejected")),
                    ),
                ]),
                true,
            ),
        ] {
            let result =
                future::block_on(progress_status(&info, &deployment(RUNNING_COMMIT), async {
                    panic!("failed transactions must not query a deployment")
                }))
                .unwrap();
            match (result, source_unusable) {
                (UpdateStatus::Failed(_), false) | (UpdateStatus::SourceUnusable(_), true) => {}
                (other, _) => panic!("unexpected failure classification: {other:?}"),
            }
        }
    }

    #[test]
    fn malformed_progress_never_reports_success() {
        for info in [
            HashMap::new(),
            HashMap::from([("status".into(), 9u32.into())]),
            HashMap::from([("status".into(), true.into())]),
        ] {
            assert!(
                future::block_on(progress_status(&info, &deployment(RUNNING_COMMIT), async {
                    panic!("malformed progress must not query a deployment")
                },))
                .is_err()
            );
        }
    }

    #[test]
    fn progress_accounts_for_multiple_operations_and_waits_for_done() {
        for (info, expected) in [
            (
                HashMap::from([
                    ("status".into(), 0u32.into()),
                    ("n_ops".into(), 2u32.into()),
                    ("op".into(), 1u32.into()),
                    ("progress".into(), 50u32.into()),
                ]),
                UpdateStatus::Installing(75),
            ),
            (
                HashMap::from([
                    ("status".into(), 0u32.into()),
                    ("progress".into(), 100u32.into()),
                ]),
                UpdateStatus::Installing(99),
            ),
        ] {
            assert_eq!(
                future::block_on(progress_status(&info, &deployment(RUNNING_COMMIT), async {
                    panic!("progress must not query a deployment before completion")
                },))
                .unwrap(),
                expected
            );
        }
    }

    fn deployment_in(installation: &Path) -> Deployment {
        Deployment {
            app_id: APP_ID.into(),
            arch: "x86_64".into(),
            branch: "master".into(),
            installation: installation.to_path_buf(),
            checkout: RUNNING_COMMIT.into(),
            commit: RUNNING_COMMIT.into(),
        }
    }

    fn deploy_path(installation: &Path) -> PathBuf {
        installation
            .join("app")
            .join(APP_ID)
            .join("x86_64")
            .join("master")
            .join(RUNNING_COMMIT)
            .join("deploy")
    }

    fn write_remote_config(installation: &Path, text: &str) {
        std::fs::create_dir_all(installation.join("repo")).unwrap();
        std::fs::write(installation.join("repo/config"), text).unwrap();
    }

    fn colon_line(fields: &[&str]) -> String {
        format!("{}\n", fields.join(":"))
    }

    #[test]
    fn deployment_origin_uses_the_actual_checkout_directory() {
        let dir = tempfile::tempdir().unwrap();
        let checkout = format!("{RUNNING_COMMIT}-en");
        let info = metadata(
            dir.path().to_str().unwrap(),
            APP_ID,
            "x86_64",
            "master",
            RUNNING_COMMIT,
        )
        .replace(
            &format!("/{RUNNING_COMMIT}/files"),
            &format!("/{checkout}/files"),
        );
        let running = parse_deployment(info.as_bytes()).unwrap();
        let path = deploy_path(dir.path())
            .parent()
            .unwrap()
            .with_file_name(checkout)
            .join("deploy");
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(&path, b"fixture-remote\0").unwrap();
        assert_eq!(
            deployment_origin(dir.path(), &running),
            Ok("fixture-remote".into())
        );
    }

    #[test]
    fn transient_fetch_failures_do_not_recommend_reinstalling() {
        for reason in [
            "Unable to load summary from remote saucefx: Timeout was reached",
            "Failed to fetch signature: Could not resolve host",
            "Can't pull from remote: Network is unreachable",
            "Failed to fetch: 503 Service Unavailable",
            "TLS certificate expired",
        ] {
            let status = classify_failure(reason);
            assert!(
                matches!(status, UpdateStatus::Failed(_)),
                "{reason}: {status:?}"
            );
            assert!(!status.message().contains("Reinstall"));
        }
        let signature = classify_failure("Invalid GPG signature from remote saucefx");
        assert!(signature.message().contains("signature"));
    }

    #[test]
    fn deployment_origin_reads_first_nul_string() {
        let dir = tempfile::tempdir().unwrap();
        let running = deployment_in(dir.path());
        let path = deploy_path(dir.path());
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();

        std::fs::write(&path, format!("prod-remote\0{RUNNING_COMMIT}\0extra\0")).unwrap();
        assert_eq!(
            deployment_origin(dir.path(), &running),
            Ok("prod-remote".into())
        );

        for invalid in ["", "trailing/", "nested/name", "control\u{1}"] {
            std::fs::write(&path, format!("{invalid}\0")).unwrap();
            assert_eq!(
                deployment_origin(dir.path(), &running),
                Err(SourceProblem::NoRemote),
                "accepted origin {invalid:?}"
            );
        }

        std::fs::write(&path, b"\xff\xfe\0").unwrap();
        assert_eq!(
            deployment_origin(dir.path(), &running),
            Err(SourceProblem::Unreadable)
        );

        std::fs::write(&path, b"prod-remote").unwrap();
        assert_eq!(
            deployment_origin(dir.path(), &running),
            Err(SourceProblem::Unreadable)
        );

        std::fs::remove_file(&path).unwrap();
        assert_eq!(
            deployment_origin(dir.path(), &running),
            Err(SourceProblem::Unreadable)
        );
    }

    #[test]
    fn remote_config_requires_production_url_and_verification() {
        let dir = tempfile::tempdir().unwrap();
        let installation = dir.path();
        let config = |url_line: &str, verify: &str, verify_summary: &str| {
            format!(
                "[core]\nrepo_version=1\n\n[remote \"prod\"]\nurl={url_line}\ngpg-verify={verify}\ngpg-verify-summary={verify_summary}\n\n[remote \"other\"]\nurl=https://example.invalid/repo/\n"
            )
        };

        write_remote_config(
            installation,
            &config("https://sauucee.github.io/saucefx/flatpak/", "true", "true"),
        );
        let remote = remote_config(installation, "prod").unwrap();
        assert_eq!(remote.url, "https://sauucee.github.io/saucefx/flatpak/");
        assert!(remote.gpg_verify && remote.gpg_verify_summary);
        assert_eq!(check_remote(&remote), Ok(()));

        write_remote_config(
            installation,
            &config("https://sauucee.github.io/saucefx/flatpak", "true", "true"),
        );
        assert_eq!(
            check_remote(&remote_config(installation, "prod").unwrap()),
            Ok(()),
            "a trailing slash must not look like a different remote"
        );

        assert_eq!(
            remote_config(installation, "missing").unwrap_err(),
            SourceProblem::NoRemote,
            "another remote's URL must not be used"
        );

        write_remote_config(installation, &config("", "true", "true"));
        assert_eq!(
            remote_config(installation, "prod").unwrap_err(),
            SourceProblem::NoRemote
        );

        write_remote_config(
            installation,
            &config(
                "https://sauucee.github.io/saucefx/flatpak/",
                "false",
                "true",
            ),
        );
        assert_eq!(
            check_remote(&remote_config(installation, "prod").unwrap()),
            Err(SourceProblem::Untrusted)
        );

        write_remote_config(
            installation,
            &config(
                "https://sauucee.github.io/saucefx/flatpak/",
                "true",
                "false",
            ),
        );
        assert_eq!(
            check_remote(&remote_config(installation, "prod").unwrap()),
            Err(SourceProblem::Untrusted)
        );

        write_remote_config(
            installation,
            &config("https://example.invalid/saucefx/flatpak/", "true", "true"),
        );
        assert_eq!(
            check_remote(&remote_config(installation, "prod").unwrap()),
            Err(SourceProblem::WrongRemote)
        );

        std::fs::remove_file(installation.join("repo/config")).unwrap();
        assert_eq!(
            remote_config(installation, "prod").unwrap_err(),
            SourceProblem::Unreadable
        );
    }

    #[test]
    fn unsigned_published_source_is_invalid() {
        // An unsigned source is unusable no matter which commit it names.
        for commit in [RUNNING_COMMIT, UPDATED_COMMIT] {
            assert_eq!(
                check_published(
                    &PublishedSource {
                        commit: commit.into(),
                        signature_valid: false,
                    },
                    &deployment(RUNNING_COMMIT)
                ),
                Err(SourceProblem::InvalidSummary)
            );
        }
    }

    #[test]
    fn signed_published_commit_must_match_the_running_deployment() {
        let running = deployment(RUNNING_COMMIT);
        let published = |commit: &str| PublishedSource {
            commit: commit.into(),
            signature_valid: true,
        };
        assert_eq!(
            check_published(&published(UPDATED_COMMIT), &running),
            Err(SourceProblem::Stale)
        );
        assert_eq!(
            check_published(&published(RUNNING_COMMIT), &running),
            Ok(())
        );
    }

    #[test]
    fn published_commit_payload_must_be_one_full_commit_id() {
        assert_eq!(
            parse_published_commit(&format!("\n{RUNNING_COMMIT}\n")),
            Ok(RUNNING_COMMIT.into())
        );
        assert_eq!(
            parse_published_commit(&RUNNING_COMMIT.to_ascii_uppercase()),
            Ok(RUNNING_COMMIT.into())
        );
        let short = &RUNNING_COMMIT[..63];
        let long = format!("{RUNNING_COMMIT}0");
        let non_hex = format!("{}z", &RUNNING_COMMIT[..63]);
        for payload in ["", "not-a-commit", short, long.as_str(), non_hex.as_str()] {
            assert_eq!(
                parse_published_commit(payload),
                Err(SourceProblem::Unreachable),
                "accepted payload {payload:?}"
            );
        }
    }

    #[test]
    fn invalid_summary_message_points_at_the_signature() {
        let message = SourceProblem::InvalidSummary.message();
        assert!(message.contains("signature is missing or invalid"));
        assert!(!message.contains("expired"));
    }

    #[test]
    fn unverifiable_source_never_reports_up_to_date() {
        let status = finalize_status(UpdateStatus::UpToDate, Err(SourceProblem::Stale.message()));
        assert!(matches!(status, UpdateStatus::SourceUnusable(_)));
        assert_eq!(status.message(), SourceProblem::Stale.message());
        assert_ne!(status.message(), UpdateStatus::UpToDate.message());
        assert!(!status.message().contains("up to date"));
        assert_eq!(status.action_label(), "Try again");
        assert!(status.action_enabled());
        assert!(!status.busy());
    }

    #[test]
    fn source_verification_is_skipped_for_restart_and_failure() {
        for status in [
            UpdateStatus::RestartRequired,
            UpdateStatus::Failed("disk full".into()),
        ] {
            let expected = status.clone();
            assert_eq!(
                finalize_status(status, Err(SourceProblem::Stale.message())),
                expected
            );
        }
    }

    #[test]
    fn fatal_source_errors_are_classified_distinctly() {
        for (detail, source_unusable) in [
            ("signature rejected", true),
            ("No such remote \"saucefx\"", true),
            (
                "Self update not supported, new version requires new permissions",
                true,
            ),
            ("disk full", false),
        ] {
            let info = HashMap::from([
                ("status".into(), 3u32.into()),
                (
                    "error_message".into(),
                    OwnedValue::from(zbus::zvariant::Str::from(detail)),
                ),
            ]);
            let status =
                future::block_on(progress_status(&info, &deployment(RUNNING_COMMIT), async {
                    panic!("failed transactions must not query a deployment")
                }))
                .unwrap();
            assert_eq!(
                matches!(status, UpdateStatus::SourceUnusable(_)),
                source_unusable,
                "{detail}: {status:?}"
            );
            assert!(!status.message().contains("up to date"));
        }
    }

    #[test]
    fn trusted_keys_parser() {
        let production = colon_line(&[
            "pub",
            "-",
            "2048",
            "1",
            "5A686710F2D769FA",
            "1700000000",
            "::",
            "-",
            ":::",
            "scSC",
            "::::::",
            "23",
            "::",
            "0",
        ]) + &colon_line(&[
            "fpr",
            "",
            "",
            "",
            "",
            "",
            "",
            "",
            "",
            PRODUCTION_KEY_FINGERPRINT,
        ]);
        let ci = colon_line(&[
            "fpr",
            "",
            "",
            "",
            "",
            "",
            "",
            "",
            "",
            "1111111111111111111111111111111111111111",
        ]);

        assert!(keyring_has_production_fingerprint(&production));
        assert!(!keyring_has_production_fingerprint(&ci));
        assert!(
            keyring_has_production_fingerprint(&format!("{ci}{production}")),
            "an expired CI key must not hide the production key"
        );
        assert!(!keyring_has_production_fingerprint(""));
        assert!(!keyring_has_production_fingerprint(&colon_line(&[
            "fpr",
            "",
            "",
            "",
            "",
            "",
            "",
            "",
            "",
            &PRODUCTION_KEY_FINGERPRINT.to_ascii_lowercase(),
        ])));
    }

    #[test]
    fn source_verification_checks_provenance_before_the_network() {
        let dir = tempfile::tempdir().unwrap();
        let installation = dir.path();
        let running = deployment_in(installation);
        let path = deploy_path(installation);
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(&path, format!("prod\0{RUNNING_COMMIT}\0")).unwrap();
        let no_network = || -> Result<PublishedSource, SourceProblem> {
            panic!("a broken provenance must not reach the network")
        };

        write_remote_config(
            installation,
            "[remote \"prod\"]\nurl=https://example.invalid/saucefx/flatpak/\ngpg-verify=true\ngpg-verify-summary=true\n",
        );
        assert_eq!(
            verify_update_source_with(installation, &running, no_network),
            Err(SourceProblem::WrongRemote)
        );

        write_remote_config(
            installation,
            "[remote \"prod\"]\nurl=https://sauucee.github.io/saucefx/flatpak/\ngpg-verify=true\ngpg-verify-summary=true\n",
        );
        assert_eq!(
            verify_update_source_with(installation, &running, no_network),
            Err(SourceProblem::Untrusted),
            "a missing trusted-key file must not be trusted"
        );
    }

    const NORMAL_FLATPAK_INFO: &str = "[Application]\nname=io.github.sauucee.SauceFX\n[Context]\nshared=ipc;network;\n[Instance]\nextra-args=\n";
    const PORTAL_RESTART_FLATPAK_INFO: &str = "[Application]\nname=io.github.sauucee.SauceFX\n[Context]\nshared=ipc;\n[Instance]\nextra-args=--unshare=network\n";

    #[test]
    fn restarted_without_network_reads_context_and_extra_args() {
        assert!(!restarted_without_network(NORMAL_FLATPAK_INFO));
        assert!(restarted_without_network(PORTAL_RESTART_FLATPAK_INFO));
        // Either signal alone is enough.
        assert!(restarted_without_network(
            "[Context]\nshared=ipc;\n[Instance]\nextra-args=\n"
        ));
        assert!(restarted_without_network(
            "[Context]\nshared=ipc;network;\n[Instance]\nextra-args=--restart-wait --unshare=network\n"
        ));
        // Unknown or empty metadata must not claim a restart.
        assert!(!restarted_without_network(""));
        assert!(!restarted_without_network(
            "[Application]\nname=io.github.sauucee.SauceFX\n"
        ));
    }

    #[test]
    fn unreachable_after_restart_without_network_explains_the_restart() {
        assert_eq!(
            source_problem_message(SourceProblem::Unreachable, PORTAL_RESTART_FLATPAK_INFO),
            RESTART_WITHOUT_NETWORK
        );
        assert_eq!(
            source_problem_message(SourceProblem::Unreachable, NORMAL_FLATPAK_INFO),
            SourceProblem::Unreachable.message()
        );
        assert_eq!(
            SourceProblem::Unreachable.message(),
            "Could not reach the SauceFX update source. Check your connection and try again."
        );
    }

    #[test]
    fn restart_without_network_does_not_hide_other_source_problems() {
        for problem in [
            SourceProblem::NoRemote,
            SourceProblem::WrongRemote,
            SourceProblem::Untrusted,
            SourceProblem::InvalidSummary,
            SourceProblem::Stale,
            SourceProblem::Unreadable,
        ] {
            assert_eq!(
                source_problem_message(problem, PORTAL_RESTART_FLATPAK_INFO),
                problem.message(),
                "{problem:?}"
            );
        }
    }
}
