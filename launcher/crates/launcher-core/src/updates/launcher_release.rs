// SPDX-License-Identifier: GPL-3.0-or-later
//! Launcher-release updates for a managed AppImage.
//!
//! This module is deliberately separate from the installed payload. A launcher release replaces
//! *this launcher*: one executable file, verified before it is allowed to run, with the previous
//! image retained until the new one has passed verification.
//!
//! The rules the module encodes:
//!
//! * only a managed `.AppImage` is replaced; a development binary, an extracted image and an
//!   unmanaged file return instructions instead of writing anything;
//! * release discovery reads the official GitHub Releases API by default. A local JSON file or an
//!   HTTPS index URL selected with `XC2_LAUNCHER_RELEASE_INDEX` remains an explicit development
//!   override; a release without a valid SHA-256 digest is never offered for installation;
//! * the download is verified against the release's SHA-256 before any file next to the executable
//!   is touched, and the candidate image is verified as an AppImage that contains the launcher;
//! * the previous image is copied aside before the atomic rename and kept for one-click rollback;
//! * state, downloads, backups and pending records belong to one normalized absolute executable
//!   path and record the target image's SHA-256, so portable images do not share installed version
//!   or rollback history; backups are direct regular files in the instance previous directory;
//! * an update check is read-only for images and state files; a pending replacement is resolved
//!   only before an explicitly consented install or rollback, so an interrupted install converges
//!   while an unrecognized existing target is preserved for manual restoration;
//! * a running game blocks a replacement, and no game, save, configuration or UNBURGER file is
//!   read or written.
//!
//! The GUI never downloads or spawns a process itself. It polls a [`LauncherReleaseSession`] and
//! asks the core to install, roll back or restart.

use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Seek, Write};
use std::path::{Component, Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

use crate::platform::process::quiet_command;
use crate::proton_manager::{DownloadControl, DownloadProgress, HttpTransport, UreqTransport};
use crate::updates::{is_newer, parse_version, UpdateConsent};

/// Product version of the launcher this build represents:
/// `<upstream major>.<upstream minor>.<upstream patch>.<launcher revision>`. The installed version
/// from a state record bound to the executable path and current image hash takes precedence after a
/// managed replacement.
pub const LAUNCHER_VERSION: &str = crate::version::LAUNCHER_PRODUCT_VERSION;

/// Environment variable holding the release-index location. A local path is accepted for
/// offline testing; a network location must be HTTPS.
pub const RELEASE_INDEX_ENV: &str = "XC2_LAUNCHER_RELEASE_INDEX";

/// Highest accepted release-index schema.
pub const RELEASE_INDEX_SCHEMA: u32 = 1;

const STATE_SCHEMA: u32 = 1;
const MIN_FREE_SPACE: u64 = 64 * 1024 * 1024;
const VERIFY_TIMEOUT: Duration = Duration::from_secs(60);

fn io_error(path: impl Into<PathBuf>, source: io::Error) -> LauncherReleaseError {
    LauncherReleaseError::Io {
        path: path.into(),
        source,
    }
}

fn sha256_file(path: &Path) -> Result<String, LauncherReleaseError> {
    let mut file = File::open(path).map_err(|error| io_error(path, error))?;
    let mut hasher = Sha256::new();
    let mut buffer = vec![0_u8; 64 * 1024];
    loop {
        let read = file
            .read(&mut buffer)
            .map_err(|error| io_error(path, error))?;
        if read == 0 {
            break;
        }
        hasher.update(&buffer[..read]);
    }
    Ok(format!("{:x}", hasher.finalize()))
}

fn is_sha256(value: &str) -> bool {
    value.len() == 64 && value.bytes().all(|byte| byte.is_ascii_hexdigit())
}

fn path_is_safe_relative(path: &Path) -> bool {
    !path.as_os_str().is_empty()
        && path
            .components()
            .all(|component| matches!(component, Component::Normal(_)))
}

fn normalized_absolute_path(path: &Path) -> PathBuf {
    let absolute = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir()
            .map(|cwd| cwd.join(path))
            .unwrap_or_else(|_| path.to_path_buf())
    };
    let mut normalized = PathBuf::new();
    for component in absolute.components() {
        match component {
            Component::CurDir => {}
            Component::ParentDir => {
                if normalized.file_name().is_some() {
                    normalized.pop();
                }
            }
            other => normalized.push(other.as_os_str()),
        }
    }
    normalized
}

fn regular_file_hash(path: &Path) -> Result<String, LauncherReleaseError> {
    let metadata = fs::symlink_metadata(path).map_err(|error| io_error(path, error))?;
    if metadata.file_type().is_symlink() || !metadata.file_type().is_file() {
        return Err(LauncherReleaseError::Refused(format!(
            "{} is not a regular file",
            path.display()
        )));
    }
    sha256_file(path)
}

/// Available bytes on the filesystem that contains `path`. The path itself may not exist yet; the
/// nearest existing ancestor is used so a download directory can be checked before it is created.
fn available_space(path: &Path) -> Result<u64, LauncherReleaseError> {
    let mut existing = path;
    while !existing.exists() {
        match existing.parent() {
            Some(parent) => existing = parent,
            None => break,
        }
    }
    #[cfg(unix)]
    {
        use std::os::unix::ffi::OsStrExt;
        let c_path = std::ffi::CString::new(existing.as_os_str().as_bytes())
            .map_err(|_| LauncherReleaseError::Refused("path contains a NUL byte".into()))?;
        let mut stat: libc::statvfs = unsafe { std::mem::zeroed() };
        let result = unsafe { libc::statvfs(c_path.as_ptr(), &mut stat) };
        if result != 0 {
            return Err(io_error(existing, io::Error::last_os_error()));
        }
        #[allow(clippy::unnecessary_cast)]
        Ok(stat.f_bavail.saturating_mul(stat.f_frsize) as u64)
    }
    #[cfg(not(unix))]
    {
        let _ = path;
        Ok(u64::MAX)
    }
}

fn sync_parent(path: &Path) -> Result<(), LauncherReleaseError> {
    let parent = path.parent().ok_or_else(|| {
        LauncherReleaseError::Refused(format!("{} has no parent", path.display()))
    })?;
    let directory = File::open(parent).map_err(|error| io_error(parent, error))?;
    directory
        .sync_all()
        .map_err(|error| io_error(parent, error))
}

fn unique_suffix() -> String {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_nanos())
        .unwrap_or(0);
    format!("{}-{nanos}", std::process::id())
}

#[derive(Debug)]
pub enum LauncherReleaseError {
    NotConfigured(String),
    InvalidMetadata(String),
    NoUpdate,
    ManualUpdateRequired(String),
    Refused(String),
    Io { path: PathBuf, source: io::Error },
    Http(String),
    Cancelled,
    ChecksumMismatch { expected: String, actual: String },
    Verification(String),
    InsufficientSpace { needed: u64, available: u64 },
    GameRunning,
}

impl std::fmt::Display for LauncherReleaseError {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            LauncherReleaseError::NotConfigured(detail) => {
                write!(formatter, "launcher updates are not configured: {detail}")
            }
            LauncherReleaseError::InvalidMetadata(detail) => {
                write!(formatter, "the release index is invalid: {detail}")
            }
            LauncherReleaseError::NoUpdate => write!(formatter, "no newer launcher release exists"),
            LauncherReleaseError::ManualUpdateRequired(detail) => {
                write!(
                    formatter,
                    "this launcher cannot be replaced automatically: {detail}"
                )
            }
            LauncherReleaseError::Refused(detail) => write!(formatter, "{detail}"),
            LauncherReleaseError::Io { path, source } => {
                write!(formatter, "{}: {source}", path.display())
            }
            LauncherReleaseError::Http(detail) => write!(formatter, "download failed: {detail}"),
            LauncherReleaseError::Cancelled => write!(formatter, "the download was cancelled"),
            LauncherReleaseError::ChecksumMismatch { expected, actual } => write!(
                formatter,
                "the downloaded image failed its SHA-256 check (expected {expected}, got {actual})"
            ),
            LauncherReleaseError::Verification(detail) => {
                write!(
                    formatter,
                    "the downloaded image failed verification: {detail}"
                )
            }
            LauncherReleaseError::InsufficientSpace { needed, available } => write!(
                formatter,
                "not enough free space for the update: need {needed} bytes, {available} available"
            ),
            LauncherReleaseError::GameRunning => {
                write!(
                    formatter,
                    "a launcher update is blocked while a game is running"
                )
            }
        }
    }
}

impl std::error::Error for LauncherReleaseError {}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct LauncherAsset {
    pub name: String,
    pub url: String,
    pub sha256: String,
    #[serde(default)]
    pub size: Option<u64>,
}

impl LauncherAsset {
    pub fn validate(&self) -> Result<(), LauncherReleaseError> {
        if !path_is_safe_relative(Path::new(&self.name)) {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "asset name {:?} is not a plain file name",
                self.name
            )));
        }
        if !self.name.ends_with(".AppImage") {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "asset {:?} is not an AppImage",
                self.name
            )));
        }
        if !self.url.starts_with("https://") {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "asset {:?} does not use HTTPS",
                self.name
            )));
        }
        if !is_sha256(&self.sha256) {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "asset {:?} has no valid SHA-256",
                self.name
            )));
        }
        Ok(())
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct LauncherRelease {
    pub version: String,
    #[serde(default)]
    pub tag: Option<String>,
    #[serde(default)]
    pub channel: Option<String>,
    #[serde(default)]
    pub published_at: Option<String>,
    #[serde(default)]
    pub notes: String,
    /// Release page for release notes and, on an unmanaged build, the official download entry
    /// point. `None` for an index that does not supply one.
    #[serde(default)]
    pub page_url: Option<String>,
    pub appimage: LauncherAsset,
}

impl LauncherRelease {
    pub fn is_stable(&self) -> bool {
        matches!(
            self.channel.as_deref(),
            None | Some("stable") | Some("latest")
        )
    }

    pub fn validate(&self) -> Result<(), LauncherReleaseError> {
        if parse_version(&self.version).is_none() {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "version {:?} is not numeric",
                self.version
            )));
        }
        if let Some(url) = &self.page_url {
            if !url.starts_with("https://")
                || url
                    .chars()
                    .any(|character| character.is_whitespace() || character.is_control())
            {
                return Err(LauncherReleaseError::InvalidMetadata(format!(
                    "release page {url:?} is not a usable HTTPS address"
                )));
            }
        }
        self.appimage.validate()
    }
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ReleaseIndex {
    #[serde(default = "default_schema")]
    pub schema: u32,
    #[serde(default)]
    pub channel: Option<String>,
    #[serde(default)]
    pub releases: Vec<LauncherRelease>,
}

fn default_schema() -> u32 {
    RELEASE_INDEX_SCHEMA
}

impl ReleaseIndex {
    pub fn validate(&self) -> Result<(), LauncherReleaseError> {
        if self.schema != RELEASE_INDEX_SCHEMA {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "schema {} is not supported (expected {RELEASE_INDEX_SCHEMA})",
                self.schema
            )));
        }
        for release in &self.releases {
            release.validate()?;
        }
        Ok(())
    }

    /// The newest stable release newer than `current`.
    pub fn latest_after(&self, current: &str) -> Option<&LauncherRelease> {
        self.releases
            .iter()
            .filter(|release| release.is_stable() && is_newer(current, &release.version))
            .max_by(|left, right| parse_version(&left.version).cmp(&parse_version(&right.version)))
    }

    pub fn release(&self, version: &str) -> Option<&LauncherRelease> {
        self.releases
            .iter()
            .find(|release| release.version == version)
    }
}

/// Where release metadata is read from. The production default is the official GitHub Releases
/// API; a local JSON file or an HTTPS index is an explicit development override.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ReleaseSourceConfig {
    /// Production discovery through the repository's public GitHub Releases API.
    GitHub,
    /// Explicit local index used for offline development and tests.
    File(PathBuf),
    /// Explicit HTTPS index.
    Https(String),
    /// No source. Kept for a deliberately disabled updater and for tests.
    Unconfigured,
}

impl ReleaseSourceConfig {
    pub fn from_env() -> Self {
        Self::from_value(std::env::var_os(RELEASE_INDEX_ENV))
    }

    /// Pure mapping used by [`Self::from_env`] and by tests. An absent or empty override selects
    /// the official API; an insecure HTTP override is ignored in favour of that default.
    pub fn from_value(value: Option<std::ffi::OsString>) -> Self {
        match value {
            None => Self::GitHub,
            Some(value) if value.is_empty() => Self::GitHub,
            Some(value) => {
                let text = value.to_string_lossy().into_owned();
                if text.starts_with("https://") {
                    Self::Https(text)
                } else if text.starts_with("http://") {
                    Self::GitHub
                } else {
                    Self::File(PathBuf::from(value))
                }
            }
        }
    }

    pub fn is_configured(&self) -> bool {
        !matches!(self, Self::Unconfigured)
    }
}

pub trait ReleaseSource: Send + Sync {
    fn index(&self) -> Result<ReleaseIndex, LauncherReleaseError>;
}

pub struct FileReleaseSource {
    path: PathBuf,
}

impl FileReleaseSource {
    pub fn new(path: impl Into<PathBuf>) -> Self {
        Self { path: path.into() }
    }
}

impl ReleaseSource for FileReleaseSource {
    fn index(&self) -> Result<ReleaseIndex, LauncherReleaseError> {
        let text = fs::read_to_string(&self.path).map_err(|error| io_error(&self.path, error))?;
        let index: ReleaseIndex = serde_json::from_str(&text)
            .map_err(|error| LauncherReleaseError::InvalidMetadata(error.to_string()))?;
        index.validate()?;
        Ok(index)
    }
}

pub struct HttpReleaseSource {
    url: String,
    transport: Box<dyn HttpTransport>,
}

impl HttpReleaseSource {
    pub fn new(url: impl Into<String>) -> Self {
        Self {
            url: url.into(),
            transport: Box::new(UreqTransport),
        }
    }

    pub fn with_transport(url: impl Into<String>, transport: Box<dyn HttpTransport>) -> Self {
        Self {
            url: url.into(),
            transport,
        }
    }
}

impl ReleaseSource for HttpReleaseSource {
    fn index(&self) -> Result<ReleaseIndex, LauncherReleaseError> {
        let text = self
            .transport
            .get_text(&self.url)
            .map_err(LauncherReleaseError::Http)?;
        let index: ReleaseIndex = serde_json::from_str(&text)
            .map_err(|error| LauncherReleaseError::InvalidMetadata(error.to_string()))?;
        index.validate()?;
        Ok(index)
    }
}

pub fn source_from_config(config: &ReleaseSourceConfig) -> Box<dyn ReleaseSource> {
    match config {
        ReleaseSourceConfig::GitHub => Box::new(crate::updates::github::GitHubReleaseSource::new()),
        ReleaseSourceConfig::Unconfigured => Box::new(UnconfiguredReleaseSource),
        ReleaseSourceConfig::File(path) => Box::new(FileReleaseSource::new(path.clone())),
        ReleaseSourceConfig::Https(url) => Box::new(HttpReleaseSource::new(url.clone())),
    }
}

struct UnconfiguredReleaseSource;

impl ReleaseSource for UnconfiguredReleaseSource {
    fn index(&self) -> Result<ReleaseIndex, LauncherReleaseError> {
        Err(LauncherReleaseError::NotConfigured(format!(
            "no launcher update source is configured; set {RELEASE_INDEX_ENV} to an HTTPS index URL or a local JSON file"
        )))
    }
}

/// How the running launcher can be updated.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum LauncherMode {
    /// The executable is an AppImage whose file can be replaced.
    ManagedAppImage,
    /// A development binary under `target/`, an extracted image or another unmanaged file.
    Unmanaged(String),
}

impl LauncherMode {
    pub fn is_managed(&self) -> bool {
        matches!(self, Self::ManagedAppImage)
    }

    pub fn label(&self) -> &'static str {
        match self {
            Self::ManagedAppImage => "managed AppImage",
            Self::Unmanaged(_) => "unmanaged binary",
        }
    }

    pub fn manual_instructions(&self) -> Option<&str> {
        match self {
            Self::ManagedAppImage => None,
            Self::Unmanaged(reason) => Some(reason),
        }
    }
}

/// Files the launcher writes for its own release state. No game, save, configuration or UNBURGER
/// path is ever part of this struct.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LauncherPaths {
    /// The image a managed update replaces (the `APPIMAGE` target, not the mount point).
    pub executable: PathBuf,
    pub state_root: PathBuf,
}

impl LauncherPaths {
    pub fn discover() -> Result<Self, LauncherReleaseError> {
        let executable = std::env::var_os("APPIMAGE")
            .map(PathBuf::from)
            .filter(|path| path.is_file())
            .map(Ok)
            .unwrap_or_else(|| {
                std::env::current_exe().map_err(|error| io_error("<current executable>", error))
            })?;
        let data_home = std::env::var_os("XDG_DATA_HOME")
            .map(PathBuf::from)
            .or_else(|| {
                std::env::var_os("HOME")
                    .map(|home| PathBuf::from(home).join(".local").join("share"))
            })
            .unwrap_or_else(|| PathBuf::from("."));
        Ok(Self::new(executable, data_home.join("xenoblade-launcher")))
    }

    pub fn new(executable: impl Into<PathBuf>, data_root: impl Into<PathBuf>) -> Self {
        let executable = executable.into();
        let normalized = normalized_absolute_path(&executable);
        let namespace =
            crate::updates::checksum::sha256_hex(normalized.to_string_lossy().as_bytes());
        Self {
            executable,
            state_root: data_root
                .into()
                .join("launcher-release")
                .join("instances")
                .join(namespace),
        }
    }

    fn normalized_executable(&self) -> PathBuf {
        normalized_absolute_path(&self.executable)
    }

    pub fn state_file(&self) -> PathBuf {
        self.state_root.join("state.json")
    }

    pub fn downloads(&self) -> PathBuf {
        self.state_root.join("downloads")
    }

    pub fn previous_dir(&self) -> PathBuf {
        self.state_root.join("previous")
    }

    pub fn scratch(&self) -> PathBuf {
        self.state_root.join("scratch")
    }

    pub fn mode(&self) -> LauncherMode {
        let name = self
            .executable
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
            .unwrap_or_default();
        if name.ends_with(".AppImage") && self.executable.is_file() {
            return LauncherMode::ManagedAppImage;
        }
        if name == "xenoblade-launcher" {
            let parent = self
                .executable
                .parent()
                .map(|path| path.to_string_lossy().into_owned())
                .unwrap_or_default();
            if parent.contains("/target/debug") || parent.contains("/target/release") {
                return LauncherMode::Unmanaged(
                    "this is a development build; rebuild and reinstall the launcher instead. \
                     Updates only replace a managed .AppImage."
                        .into(),
                );
            }
            return LauncherMode::Unmanaged(
                "this executable is not an AppImage. Install or download a release image, then \
                 open it and use its Updates page."
                    .into(),
            );
        }
        LauncherMode::Unmanaged(format!(
            "{} is not a managed .AppImage; replace it with a release image to enable updates.",
            self.executable.display()
        ))
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct InstalledImage {
    pub version: String,
    pub path: PathBuf,
    pub sha256: String,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PendingReplace {
    pub version: String,
    pub sha256: String,
    pub backup: PathBuf,
    pub previous: InstalledImage,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct LauncherState {
    #[serde(default = "default_state_schema")]
    pub schema: u32,
    /// Normalized absolute path of the managed image this record describes.
    #[serde(default)]
    pub executable: Option<PathBuf>,
    /// The installed release version. Missing for an image installed before this module existed.
    #[serde(default)]
    pub version: Option<String>,
    /// SHA-256 of the installed image when it has been recorded.
    #[serde(default)]
    pub image_sha256: Option<String>,
    #[serde(default)]
    pub previous: Option<InstalledImage>,
    #[serde(default)]
    pub pending: Option<PendingReplace>,
}

fn default_state_schema() -> u32 {
    STATE_SCHEMA
}

impl Default for LauncherState {
    fn default() -> Self {
        Self {
            schema: STATE_SCHEMA,
            executable: None,
            version: None,
            image_sha256: None,
            previous: None,
            pending: None,
        }
    }
}

impl LauncherState {
    pub fn installed_version(&self) -> String {
        self.version
            .clone()
            .unwrap_or_else(|| LAUNCHER_VERSION.to_string())
    }
}

/// Verify the candidate image before it is allowed to replace a working launcher.
pub trait ImageVerifier: Send + Sync {
    fn verify(
        &self,
        image: &Path,
        expected_version: &str,
        scratch: &Path,
    ) -> Result<(), LauncherReleaseError>;
}

/// Structural check used by hermetic tests and as the first production gate.
pub struct StructuralVerifier {
    require_squashfs: bool,
}

impl StructuralVerifier {
    pub fn new() -> Self {
        Self {
            require_squashfs: true,
        }
    }

    pub fn permissive() -> Self {
        Self {
            require_squashfs: false,
        }
    }
}

impl Default for StructuralVerifier {
    fn default() -> Self {
        Self::new()
    }
}

impl ImageVerifier for StructuralVerifier {
    fn verify(
        &self,
        image: &Path,
        _expected_version: &str,
        _scratch: &Path,
    ) -> Result<(), LauncherReleaseError> {
        let mut file = File::open(image).map_err(|error| io_error(image, error))?;
        let mut header = [0_u8; 16];
        file.read_exact(&mut header)
            .map_err(|error| io_error(image, error))?;
        if &header[..4] != b"\x7fELF" {
            return Err(LauncherReleaseError::Verification(format!(
                "{} is not an ELF image",
                image.display()
            )));
        }
        if self.require_squashfs {
            let mut buffer = [0_u8; 64 * 1024];
            let mut found = false;
            file.rewind().map_err(|error| io_error(image, error))?;
            loop {
                let read = file
                    .read(&mut buffer)
                    .map_err(|error| io_error(image, error))?;
                if read == 0 {
                    break;
                }
                if buffer[..read].windows(4).any(|window| window == b"hsqs") {
                    found = true;
                    break;
                }
            }
            if !found {
                return Err(LauncherReleaseError::Verification(format!(
                    "{} has no squashfs payload",
                    image.display()
                )));
            }
        }
        Ok(())
    }
}

/// Production verification: extract the AppImage into a temporary extraction directory, require the
/// packaged manifest and launcher, and check that no private workspace is present. The child is
/// bounded and reaped on every path.
pub struct AppImageVerifier;

impl ImageVerifier for AppImageVerifier {
    fn verify(
        &self,
        image: &Path,
        expected_version: &str,
        scratch: &Path,
    ) -> Result<(), LauncherReleaseError> {
        StructuralVerifier::new().verify(image, expected_version, scratch)?;
        if !image.is_file() {
            return Err(LauncherReleaseError::Verification(format!(
                "{} does not exist",
                image.display()
            )));
        }
        let dir = scratch.join(format!("verify-{}", unique_suffix()));
        fs::create_dir_all(&dir).map_err(|error| io_error(&dir, error))?;
        let result = (|| {
            let mut command = Command::new(image);
            command
                .arg("--appimage-extract")
                .current_dir(&dir)
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null());
            let mut child = quiet_command(&mut command)
                .spawn()
                .map_err(|error| io_error(image, error))?;
            let started = Instant::now();
            loop {
                match child.try_wait() {
                    Ok(Some(status)) => {
                        if !status.success() {
                            return Err(LauncherReleaseError::Verification(format!(
                                "the image could not be extracted (status {status})"
                            )));
                        }
                        break;
                    }
                    Ok(None) if started.elapsed() < VERIFY_TIMEOUT => {
                        thread::sleep(Duration::from_millis(50));
                    }
                    Ok(None) => {
                        let _ = child.kill();
                        let _ = child.wait();
                        return Err(LauncherReleaseError::Verification(
                            "the image extraction did not finish before the timeout".into(),
                        ));
                    }
                    Err(error) => {
                        let _ = child.kill();
                        let _ = child.wait();
                        return Err(io_error(image, error));
                    }
                }
            }
            let root = dir.join("squashfs-root");
            let manifest = root.join("usr/share/xenoblade-launcher/manifest.json");
            let text = fs::read_to_string(&manifest).map_err(|error| io_error(&manifest, error))?;
            let value: serde_json::Value = serde_json::from_str(&text)
                .map_err(|error| LauncherReleaseError::Verification(error.to_string()))?;
            let version = value
                .get("version")
                .and_then(|value| value.as_str())
                .unwrap_or_default();
            if version != expected_version {
                return Err(LauncherReleaseError::Verification(format!(
                    "the image carries version {version:?}, expected {expected_version:?}"
                )));
            }
            let launcher = root.join("usr/bin/xenoblade-launcher");
            if !launcher.is_file() {
                return Err(LauncherReleaseError::Verification(
                    "the image does not contain the launcher".into(),
                ));
            }
            if root.join(".local").exists() {
                return Err(LauncherReleaseError::Verification(
                    "the image contains a private workspace".into(),
                ));
            }
            Ok(())
        })();
        let _ = fs::remove_dir_all(&dir);
        result
    }
}

pub struct LauncherInstaller {
    paths: LauncherPaths,
    transport: Box<dyn HttpTransport>,
    verifier: Box<dyn ImageVerifier>,
}

impl LauncherInstaller {
    pub fn new(paths: LauncherPaths) -> Self {
        Self {
            paths,
            transport: Box::new(UreqTransport),
            verifier: Box::new(AppImageVerifier),
        }
    }

    pub fn with_parts(
        paths: LauncherPaths,
        transport: Box<dyn HttpTransport>,
        verifier: Box<dyn ImageVerifier>,
    ) -> Self {
        Self {
            paths,
            transport,
            verifier,
        }
    }

    pub fn paths(&self) -> &LauncherPaths {
        &self.paths
    }

    pub fn load_state(&self) -> Result<LauncherState, LauncherReleaseError> {
        let current_hash = regular_file_hash(&self.paths.executable).ok();
        self.load_state_with_hash(current_hash.as_deref())
    }

    fn load_state_with_hash(
        &self,
        current_hash: Option<&str>,
    ) -> Result<LauncherState, LauncherReleaseError> {
        let Some(state) = self.read_persisted_state()? else {
            return Ok(self.current_state(current_hash));
        };
        if !self.state_matches_target(&state, current_hash) {
            return Ok(self.current_state(current_hash));
        }
        let mut state = state;
        if let Some(previous) = state.previous.clone() {
            if self.verify_previous_backup(&previous, false).is_err() {
                state.previous = None;
            }
        }
        Ok(state)
    }

    fn state_layout(&self) -> Result<(PathBuf, PathBuf, PathBuf), LauncherReleaseError> {
        let instances = self.paths.state_root.parent().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "launcher state root {} has no parent directory",
                self.paths.state_root.display()
            ))
        })?;
        let base = instances.parent().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "launcher state root {} has no launcher-release directory",
                self.paths.state_root.display()
            ))
        })?;
        if instances.file_name() != Some(std::ffi::OsStr::new("instances"))
            || self.paths.state_root.file_name().is_none()
        {
            return Err(LauncherReleaseError::Refused(format!(
                "launcher state root {} is not inside the launcher-release instances directory",
                self.paths.state_root.display()
            )));
        }
        Ok((
            base.to_path_buf(),
            instances.to_path_buf(),
            self.paths.state_root.clone(),
        ))
    }

    fn require_real_directory(path: &Path) -> Result<(), LauncherReleaseError> {
        let metadata = fs::symlink_metadata(path).map_err(|error| io_error(path, error))?;
        if metadata.file_type().is_symlink() || !metadata.is_dir() {
            return Err(LauncherReleaseError::Refused(format!(
                "{} is not a real directory",
                path.display()
            )));
        }
        Ok(())
    }

    fn ensure_real_directory(path: &Path) -> Result<(), LauncherReleaseError> {
        match fs::create_dir(path) {
            Ok(()) => {}
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {}
            Err(error) => return Err(io_error(path, error)),
        }
        Self::require_real_directory(path)
    }

    fn verify_instance_directories(
        &self,
    ) -> Result<(PathBuf, PathBuf, PathBuf), LauncherReleaseError> {
        let (base, instances, state_root) = self.state_layout()?;
        Self::require_real_directory(&base)?;
        Self::require_real_directory(&instances)?;
        Self::require_real_directory(&state_root)?;
        let canonical_base = fs::canonicalize(&base).map_err(|error| io_error(&base, error))?;
        let expected_instances = canonical_base.join("instances");
        if fs::canonicalize(&instances).map_err(|error| io_error(&instances, error))?
            != expected_instances
        {
            return Err(LauncherReleaseError::Refused(format!(
                "launcher state directory {} is outside the expected instances path",
                instances.display()
            )));
        }
        let key = state_root.file_name().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "launcher state root {} has no instance name",
                state_root.display()
            ))
        })?;
        let expected_state = expected_instances.join(key);
        if fs::canonicalize(&state_root).map_err(|error| io_error(&state_root, error))?
            != expected_state
        {
            return Err(LauncherReleaseError::Refused(format!(
                "launcher state directory {} is not a real instance directory",
                state_root.display()
            )));
        }
        Ok((base, instances, state_root))
    }

    fn ensure_instance_directories(
        &self,
    ) -> Result<(PathBuf, PathBuf, PathBuf), LauncherReleaseError> {
        let (base, instances, state_root) = self.state_layout()?;
        fs::create_dir_all(&base).map_err(|error| io_error(&base, error))?;
        Self::require_real_directory(&base)?;
        Self::ensure_real_directory(&instances)?;
        Self::ensure_real_directory(&state_root)?;
        self.verify_instance_directories()
    }

    fn verify_managed_child_directory(&self, dir: &Path) -> Result<PathBuf, LauncherReleaseError> {
        let (base, _, state_root) = self.verify_instance_directories()?;
        if dir.parent() != Some(state_root.as_path()) {
            return Err(LauncherReleaseError::Refused(format!(
                "{} is not inside the launcher instance directory",
                dir.display()
            )));
        }
        let name = dir.file_name().ok_or_else(|| {
            LauncherReleaseError::Refused(format!("{} has no directory name", dir.display()))
        })?;
        if !path_is_safe_relative(Path::new(name)) {
            return Err(LauncherReleaseError::Refused(format!(
                "{} is not a plain directory name",
                dir.display()
            )));
        }
        Self::require_real_directory(dir)?;
        let canonical_base = fs::canonicalize(&base).map_err(|error| io_error(&base, error))?;
        let key = state_root.file_name().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "launcher state root {} has no instance name",
                state_root.display()
            ))
        })?;
        let expected = canonical_base.join("instances").join(key).join(name);
        if fs::canonicalize(dir).map_err(|error| io_error(dir, error))? != expected {
            return Err(LauncherReleaseError::Refused(format!(
                "{} is not a real directory inside the launcher instance",
                dir.display()
            )));
        }
        Ok(dir.to_path_buf())
    }

    fn ensure_managed_child_directory(&self, dir: &Path) -> Result<PathBuf, LauncherReleaseError> {
        self.ensure_instance_directories()?;
        Self::ensure_real_directory(dir)?;
        self.verify_managed_child_directory(dir)
    }

    fn verify_previous_directory(&self) -> Result<PathBuf, LauncherReleaseError> {
        self.verify_managed_child_directory(&self.paths.previous_dir())
    }

    fn ensure_previous_directory(&self) -> Result<PathBuf, LauncherReleaseError> {
        self.ensure_managed_child_directory(&self.paths.previous_dir())
    }

    fn ensure_scratch_directory(&self) -> Result<PathBuf, LauncherReleaseError> {
        self.ensure_managed_child_directory(&self.paths.scratch())
    }

    fn read_persisted_state(&self) -> Result<Option<LauncherState>, LauncherReleaseError> {
        match fs::symlink_metadata(&self.paths.state_root) {
            Ok(_) => {
                self.verify_instance_directories()?;
            }
            Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
            Err(error) => return Err(io_error(&self.paths.state_root, error)),
        }
        let path = self.paths.state_file();
        let metadata = match fs::symlink_metadata(&path) {
            Ok(metadata) => metadata,
            Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
            Err(error) => return Err(io_error(&path, error)),
        };
        if metadata.file_type().is_symlink() || !metadata.file_type().is_file() {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "launcher state {} is not a regular file",
                path.display()
            )));
        }
        let text = fs::read_to_string(&path).map_err(|error| io_error(&path, error))?;
        let state: LauncherState = serde_json::from_str(&text)
            .map_err(|error| LauncherReleaseError::InvalidMetadata(error.to_string()))?;
        if state.schema != STATE_SCHEMA {
            return Err(LauncherReleaseError::InvalidMetadata(format!(
                "launcher state schema {} is not supported",
                state.schema
            )));
        }
        Ok(Some(state))
    }

    fn current_state(&self, current_hash: Option<&str>) -> LauncherState {
        LauncherState {
            executable: Some(self.paths.normalized_executable()),
            version: Some(LAUNCHER_VERSION.to_string()),
            image_sha256: current_hash.map(str::to_string),
            ..LauncherState::default()
        }
    }

    fn state_matches_target(&self, state: &LauncherState, current_hash: Option<&str>) -> bool {
        let Some(version) = state.version.as_deref() else {
            return false;
        };
        if parse_version(version).is_none() {
            return false;
        }
        let Some(recorded_hash) = state.image_sha256.as_deref() else {
            return false;
        };
        let Some(current_hash) = current_hash else {
            return false;
        };
        is_sha256(recorded_hash)
            && recorded_hash.eq_ignore_ascii_case(current_hash)
            && state.executable.as_deref() == Some(self.paths.normalized_executable().as_path())
    }

    fn save_state(&self, state: &LauncherState) -> Result<(), LauncherReleaseError> {
        let normalized = self.paths.normalized_executable();
        if let Some(recorded) = state.executable.as_deref() {
            if recorded != normalized.as_path() {
                return Err(LauncherReleaseError::Refused(
                    "launcher state does not describe the current executable".into(),
                ));
            }
        }
        let mut persisted = state.clone();
        persisted.executable = Some(normalized);
        self.ensure_instance_directories()?;
        let path = self.paths.state_file();
        match fs::symlink_metadata(&path) {
            Ok(metadata)
                if metadata.file_type().is_symlink() || !metadata.file_type().is_file() =>
            {
                return Err(LauncherReleaseError::Refused(format!(
                    "launcher state {} is not a regular file",
                    path.display()
                )));
            }
            Ok(_) => {}
            Err(error) if error.kind() == io::ErrorKind::NotFound => {}
            Err(error) => return Err(io_error(&path, error)),
        }
        let temp = path.with_file_name(format!(".state-{}.json", unique_suffix()));
        let text = serde_json::to_string_pretty(&persisted)
            .map_err(|error| LauncherReleaseError::InvalidMetadata(error.to_string()))?;
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&temp)
            .map_err(|error| io_error(&temp, error))?;
        file.write_all(text.as_bytes())
            .map_err(|error| io_error(&temp, error))?;
        file.sync_all().map_err(|error| io_error(&temp, error))?;
        drop(file);
        fs::rename(&temp, &path).map_err(|error| io_error(&path, error))?;
        sync_parent(&path)
    }

    fn validate_backup_path(&self, path: &Path) -> Result<PathBuf, LauncherReleaseError> {
        if !path.is_absolute() {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image path {} is not absolute",
                path.display()
            )));
        }
        let normalized = normalized_absolute_path(path);
        if normalized != path {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image path {} is not normalized",
                path.display()
            )));
        }
        let previous = self.verify_previous_directory()?;
        let previous_normalized = normalized_absolute_path(&previous);
        if normalized.parent() != Some(previous_normalized.as_path()) {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} is not a direct child of {}",
                normalized.display(),
                previous.display()
            )));
        }
        let name = normalized.file_name().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "the retained image {} has no file name",
                normalized.display()
            ))
        })?;
        if !path_is_safe_relative(Path::new(name)) {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} does not have a plain file name",
                normalized.display()
            )));
        }
        let metadata =
            fs::symlink_metadata(&normalized).map_err(|error| io_error(&normalized, error))?;
        if metadata.file_type().is_symlink() || !metadata.file_type().is_file() {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} is not a regular file",
                normalized.display()
            )));
        }
        let canonical_previous =
            fs::canonicalize(&previous).map_err(|error| io_error(&previous, error))?;
        let canonical_path =
            fs::canonicalize(&normalized).map_err(|error| io_error(&normalized, error))?;
        if canonical_path != canonical_previous.join(name) {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} resolves outside the instance previous directory",
                normalized.display()
            )));
        }
        Ok(normalized)
    }

    fn prepare_backup_path(&self, path: &Path) -> Result<PathBuf, LauncherReleaseError> {
        if !path.is_absolute() {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image path {} is not absolute",
                path.display()
            )));
        }
        let normalized = normalized_absolute_path(path);
        if normalized != path {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image path {} is not normalized",
                path.display()
            )));
        }
        let previous = self.ensure_previous_directory()?;
        let previous_normalized = normalized_absolute_path(&previous);
        if normalized.parent() != Some(previous_normalized.as_path()) {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} is not a direct child of {}",
                normalized.display(),
                previous.display()
            )));
        }
        let name = normalized.file_name().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "the retained image {} has no file name",
                normalized.display()
            ))
        })?;
        if !path_is_safe_relative(Path::new(name)) {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} does not have a plain file name",
                normalized.display()
            )));
        }
        match fs::symlink_metadata(&normalized) {
            Ok(metadata) => {
                if metadata.file_type().is_symlink() || !metadata.file_type().is_file() {
                    return Err(LauncherReleaseError::Refused(format!(
                        "the retained backup path {} is not a regular file",
                        normalized.display()
                    )));
                }
                let canonical_previous =
                    fs::canonicalize(&previous).map_err(|error| io_error(&previous, error))?;
                let canonical_path =
                    fs::canonicalize(&normalized).map_err(|error| io_error(&normalized, error))?;
                if canonical_path != canonical_previous.join(name) {
                    return Err(LauncherReleaseError::Refused(format!(
                        "the retained backup path {} resolves outside the instance previous directory",
                        normalized.display()
                    )));
                }
            }
            Err(error) if error.kind() == io::ErrorKind::NotFound => {}
            Err(error) => return Err(io_error(&normalized, error)),
        }
        Ok(normalized)
    }

    fn verify_previous_backup(
        &self,
        previous: &InstalledImage,
        verify_image: bool,
    ) -> Result<PathBuf, LauncherReleaseError> {
        if !is_sha256(&previous.sha256) || parse_version(&previous.version).is_none() {
            return Err(LauncherReleaseError::Refused(format!(
                "the retained image {} has invalid metadata",
                previous.path.display()
            )));
        }
        let backup = self.validate_backup_path(&previous.path)?;
        let actual = sha256_file(&backup)?;
        if !actual.eq_ignore_ascii_case(&previous.sha256) {
            return Err(LauncherReleaseError::Verification(
                "the retained image does not match its recorded checksum".into(),
            ));
        }
        if verify_image {
            let scratch = self.ensure_scratch_directory()?;
            self.verifier.verify(&backup, &previous.version, &scratch)?;
        }
        Ok(backup)
    }

    fn write_backup(
        &self,
        source: &Path,
        backup: &Path,
        expected_sha256: &str,
    ) -> Result<bool, LauncherReleaseError> {
        let backup = self.prepare_backup_path(backup)?;
        match fs::symlink_metadata(&backup) {
            Ok(_) => {
                let actual = sha256_file(&backup)?;
                if actual.eq_ignore_ascii_case(expected_sha256) {
                    return Ok(false);
                }
                return Err(LauncherReleaseError::Refused(format!(
                    "the retained backup path {} already exists with different contents",
                    backup.display()
                )));
            }
            Err(error) if error.kind() == io::ErrorKind::NotFound => {}
            Err(error) => return Err(io_error(&backup, error)),
        }
        let source_metadata =
            fs::symlink_metadata(source).map_err(|error| io_error(source, error))?;
        if source_metadata.file_type().is_symlink() || !source_metadata.file_type().is_file() {
            return Err(LauncherReleaseError::Refused(format!(
                "{} is not a regular file",
                source.display()
            )));
        }
        let parent = backup.parent().ok_or_else(|| {
            LauncherReleaseError::Refused(format!(
                "the retained backup {} has no parent directory",
                backup.display()
            ))
        })?;
        let temp = parent.join(format!(".backup-{}.tmp", unique_suffix()));
        let mut reader = File::open(source).map_err(|error| io_error(source, error))?;
        let mut writer = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&temp)
            .map_err(|error| io_error(&temp, error))?;
        if let Err(error) = io::copy(&mut reader, &mut writer) {
            let _ = fs::remove_file(&temp);
            return Err(io_error(&temp, error));
        }
        if let Err(error) = writer.sync_all() {
            let _ = fs::remove_file(&temp);
            return Err(io_error(&temp, error));
        }
        drop(writer);
        let actual = sha256_file(&temp)?;
        if !actual.eq_ignore_ascii_case(expected_sha256) {
            let _ = fs::remove_file(&temp);
            return Err(LauncherReleaseError::Verification(
                "the retained backup does not match the installed image".into(),
            ));
        }
        match fs::hard_link(&temp, &backup) {
            Ok(()) => {
                let _ = fs::remove_file(&temp);
                sync_parent(&backup)?;
                Ok(true)
            }
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
                let _ = fs::remove_file(&temp);
                self.validate_backup_path(&backup)?;
                let existing = sha256_file(&backup)?;
                if existing.eq_ignore_ascii_case(expected_sha256) {
                    Ok(false)
                } else {
                    Err(LauncherReleaseError::Refused(format!(
                        "the retained backup path {} collides with a different file",
                        backup.display()
                    )))
                }
            }
            Err(error) => {
                let _ = fs::remove_file(&temp);
                Err(io_error(&backup, error))
            }
        }
    }

    /// Resolve a replacement that was interrupted for this executable. Recovery is called before
    /// an explicitly consented install or rollback; an update check is read-only. A crash before
    /// the rename clears pending without replacing the current image, a crash after the rename
    /// verifies and finalizes the new image with its verified backup, a missing executable is
    /// restored from a verified backup, and an unrecognized existing file is preserved for manual
    /// restoration.
    pub fn recover(&self) -> Result<Option<LauncherState>, LauncherReleaseError> {
        let Some(mut state) = self.read_persisted_state()? else {
            return Ok(None);
        };
        let Some(pending) = state.pending.clone() else {
            return Ok(None);
        };
        if !self.pending_matches_target(&state, &pending) {
            return Err(LauncherReleaseError::Verification(format!(
                "the pending launcher update for {} does not match the current executable or its backup paths",
                self.paths.executable.display()
            )));
        }
        let backup = self.verify_previous_backup(&pending.previous, true)?;
        let current = match fs::symlink_metadata(&self.paths.executable) {
            Ok(metadata)
                if metadata.file_type().is_symlink() || !metadata.file_type().is_file() =>
            {
                return Err(LauncherReleaseError::Verification(format!(
                    "the launcher path {} is not a regular file; restore the launcher manually",
                    self.paths.executable.display()
                )));
            }
            Ok(_) => Some(regular_file_hash(&self.paths.executable)?),
            Err(error) if error.kind() == io::ErrorKind::NotFound => None,
            Err(error) => return Err(io_error(&self.paths.executable, error)),
        };
        if current
            .as_deref()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&pending.sha256))
        {
            let scratch = self.ensure_scratch_directory()?;
            self.verifier
                .verify(&self.paths.executable, &pending.version, &scratch)?;
            if !regular_file_hash(&self.paths.executable)?.eq_ignore_ascii_case(&pending.sha256) {
                return Err(LauncherReleaseError::Verification(format!(
                    "the launcher image {} changed during recovery; restore the launcher manually",
                    self.paths.executable.display()
                )));
            }
            state.version = Some(pending.version);
            state.image_sha256 = Some(pending.sha256);
            state.previous = Some(pending.previous);
            state.pending = None;
            self.save_state(&state)?;
            return Ok(Some(state));
        }
        if current
            .as_deref()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&pending.previous.sha256))
        {
            state.version = Some(pending.previous.version);
            state.image_sha256 = Some(pending.previous.sha256);
            state.pending = None;
            self.save_state(&state)?;
            return Ok(Some(state));
        }
        if current.is_none() {
            let staged = self.stage_copy(&backup)?;
            if !regular_file_hash(&staged)
                .ok()
                .is_some_and(|hash| hash.eq_ignore_ascii_case(&pending.previous.sha256))
            {
                let _ = fs::remove_file(&staged);
                return Err(LauncherReleaseError::Verification(
                    "the restored launcher image does not match its recorded checksum".into(),
                ));
            }
            match fs::symlink_metadata(&self.paths.executable) {
                Ok(_) => {
                    let _ = fs::remove_file(&staged);
                    return Err(LauncherReleaseError::Verification(format!(
                        "the launcher path {} changed during recovery; restore the launcher manually",
                        self.paths.executable.display()
                    )));
                }
                Err(error) if error.kind() == io::ErrorKind::NotFound => {}
                Err(error) => {
                    let _ = fs::remove_file(&staged);
                    return Err(io_error(&self.paths.executable, error));
                }
            }
            fs::rename(&staged, &self.paths.executable)
                .map_err(|error| io_error(&self.paths.executable, error))?;
            sync_parent(&self.paths.executable)?;
            state.version = Some(pending.previous.version);
            state.image_sha256 = Some(pending.previous.sha256);
            state.pending = None;
            self.save_state(&state)?;
            return Ok(Some(state));
        }
        Err(LauncherReleaseError::Verification(format!(
            "the current launcher image {} does not match the interrupted update; restore the launcher manually",
            self.paths.executable.display()
        )))
    }

    fn pending_matches_target(&self, state: &LauncherState, pending: &PendingReplace) -> bool {
        let normalized = self.paths.normalized_executable();
        let Some(version) = state.version.as_deref() else {
            return false;
        };
        let Some(image_sha256) = state.image_sha256.as_deref() else {
            return false;
        };
        state.executable.as_deref() == Some(normalized.as_path())
            && parse_version(version).is_some()
            && parse_version(&pending.version).is_some()
            && parse_version(&pending.previous.version).is_some()
            && version == pending.previous.version
            && is_sha256(image_sha256)
            && image_sha256.eq_ignore_ascii_case(&pending.previous.sha256)
            && is_sha256(&pending.sha256)
            && is_sha256(&pending.previous.sha256)
            && normalized_absolute_path(&pending.backup)
                == normalized_absolute_path(&pending.previous.path)
            && self.validate_backup_path(&pending.backup).is_ok()
            && self.validate_backup_path(&pending.previous.path).is_ok()
    }

    pub fn plan(&self) -> Result<InstallPlan, LauncherReleaseError> {
        let mode = self.paths.mode();
        let state = self.load_state()?;
        let available = available_space(&self.paths.state_root).unwrap_or(0);
        Ok(InstallPlan {
            mode,
            installed_version: state.installed_version(),
            previous_version: state.previous.as_ref().map(|image| image.version.clone()),
            state: self.paths.state_file(),
            available_bytes: available,
        })
    }

    /// Start the installed image after a successful replacement. The caller owns the returned
    /// child and must reap it; the GUI never constructs a subprocess itself.
    pub fn restart(&self) -> Result<std::process::Child, LauncherReleaseError> {
        if let LauncherMode::Unmanaged(reason) = self.paths.mode() {
            return Err(LauncherReleaseError::ManualUpdateRequired(reason));
        }
        let mut command = Command::new(&self.paths.executable);
        command
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null());
        quiet_command(&mut command)
            .spawn()
            .map_err(|error| io_error(&self.paths.executable, error))
    }

    pub fn install(
        &self,
        release: &LauncherRelease,
        consent: UpdateConsent,
        progress: &mut dyn FnMut(DownloadProgress) -> DownloadControl,
    ) -> Result<LauncherInstallOutcome, LauncherReleaseError> {
        if consent.game_running {
            return Err(LauncherReleaseError::GameRunning);
        }
        if !consent.is_granted() {
            return Err(LauncherReleaseError::Refused(
                "installing a launcher release requires explicit consent".into(),
            ));
        }
        release.validate()?;
        if let LauncherMode::Unmanaged(reason) = self.paths.mode() {
            return Err(LauncherReleaseError::ManualUpdateRequired(reason));
        }
        let _ = self.recover()?;
        let current_hash = regular_file_hash(&self.paths.executable)?;
        let mut state = self.load_state_with_hash(Some(&current_hash))?;
        let installed = state.installed_version();
        if !is_newer(&installed, &release.version) {
            return Err(LauncherReleaseError::NoUpdate);
        }
        self.ensure_writable(&self.paths.executable)?;

        self.ensure_managed_child_directory(&self.paths.downloads())?;
        let download = self.download_path(release);
        if let Some(parent) = download.parent() {
            fs::create_dir_all(parent).map_err(|error| io_error(parent, error))?;
        }
        // The download and the retained backup live under the state root; the staged copy lives
        // next to the image. Both filesystems must have room before the transfer begins, so a
        // full disk cannot leave a half-copied launcher behind.
        let size = release.appimage.size.unwrap_or(0);
        self.ensure_space(
            &download,
            size.saturating_mul(2).saturating_add(MIN_FREE_SPACE),
        )?;
        self.ensure_space(&self.paths.executable, size.saturating_add(MIN_FREE_SPACE))?;
        self.download(release, &download, progress)?;
        let actual = sha256_file(&download)?;
        if actual != release.appimage.sha256 {
            let _ = fs::remove_file(&download);
            return Err(LauncherReleaseError::ChecksumMismatch {
                expected: release.appimage.sha256.clone(),
                actual,
            });
        }
        let staged = self.stage_copy(&download)?;
        let scratch = self.ensure_scratch_directory()?;
        if !regular_file_hash(&staged)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&release.appimage.sha256))
        {
            let _ = fs::remove_file(&staged);
            return Err(LauncherReleaseError::Verification(
                "the staged image does not match the release checksum".into(),
            ));
        }
        if let Err(error) = self.verifier.verify(&staged, &release.version, &scratch) {
            let _ = fs::remove_file(&staged);
            return Err(error);
        }
        if !regular_file_hash(&staged)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&release.appimage.sha256))
        {
            let _ = fs::remove_file(&staged);
            return Err(LauncherReleaseError::Verification(
                "the staged image changed during verification".into(),
            ));
        }

        let previous_target = InstalledImage {
            version: installed.clone(),
            path: self.paths.executable.clone(),
            sha256: current_hash,
        };
        let backup = self.backup_path(&previous_target);
        let backup_created =
            match self.write_backup(&self.paths.executable, &backup, &previous_target.sha256) {
                Ok(created) => created,
                Err(error) => {
                    let _ = fs::remove_file(&staged);
                    return Err(error);
                }
            };
        if !regular_file_hash(&self.paths.executable)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&previous_target.sha256))
        {
            let _ = fs::remove_file(&staged);
            if backup_created {
                let _ = fs::remove_file(&backup);
            }
            return Err(LauncherReleaseError::Verification(
                "the installed image changed while the update was prepared".into(),
            ));
        }

        let retained = InstalledImage {
            version: previous_target.version.clone(),
            path: backup.clone(),
            sha256: previous_target.sha256.clone(),
        };
        state.pending = Some(PendingReplace {
            version: release.version.clone(),
            sha256: release.appimage.sha256.clone(),
            backup: backup.clone(),
            previous: retained.clone(),
        });
        self.save_state(&state)?;

        let target_unchanged = regular_file_hash(&self.paths.executable)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&previous_target.sha256));
        let staged_unchanged = regular_file_hash(&staged)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&release.appimage.sha256));
        if !target_unchanged || !staged_unchanged {
            let _ = fs::remove_file(&staged);
            state.pending = None;
            let cleared = self.save_state(&state).is_ok();
            if cleared && backup_created {
                let _ = fs::remove_file(&backup);
            }
            return Err(LauncherReleaseError::Verification(
                "the target or staged image changed before replacement".into(),
            ));
        }

        if let Err(error) = fs::rename(&staged, &self.paths.executable) {
            let _ = fs::remove_file(&staged);
            state.pending = None;
            let cleared = self.save_state(&state).is_ok();
            if cleared && backup_created {
                let _ = fs::remove_file(&backup);
            }
            return Err(io_error(&self.paths.executable, error));
        }
        sync_parent(&self.paths.executable)?;

        if let Err(error) = self
            .verifier
            .verify(&self.paths.executable, &release.version, &scratch)
        {
            let target_is_replaced = regular_file_hash(&self.paths.executable)
                .ok()
                .is_some_and(|hash| hash.eq_ignore_ascii_case(&release.appimage.sha256));
            if target_is_replaced {
                if let Ok(restore) = self.stage_copy(&backup) {
                    let restore_matches = regular_file_hash(&restore)
                        .ok()
                        .is_some_and(|hash| hash.eq_ignore_ascii_case(&previous_target.sha256));
                    let target_still_replaced = regular_file_hash(&self.paths.executable)
                        .ok()
                        .is_some_and(|hash| hash.eq_ignore_ascii_case(&release.appimage.sha256));
                    if restore_matches
                        && target_still_replaced
                        && fs::rename(&restore, &self.paths.executable).is_ok()
                    {
                        let _ = sync_parent(&self.paths.executable);
                        let _ = fs::remove_file(&backup);
                        state.pending = None;
                        let _ = self.save_state(&state);
                    } else {
                        let _ = fs::remove_file(&restore);
                    }
                }
            }
            return Err(error);
        }

        state.version = Some(release.version.clone());
        state.image_sha256 = Some(release.appimage.sha256.clone());
        state.previous = Some(retained);
        state.pending = None;
        self.save_state(&state)?;
        Ok(LauncherInstallOutcome {
            version: release.version.clone(),
            previous_version: Some(previous_target.version),
            restart_required: true,
            rolled_back: false,
        })
    }

    pub fn rollback(
        &self,
        consent: UpdateConsent,
    ) -> Result<LauncherInstallOutcome, LauncherReleaseError> {
        if consent.game_running {
            return Err(LauncherReleaseError::GameRunning);
        }
        if !consent.is_granted() {
            return Err(LauncherReleaseError::Refused(
                "rolling back a launcher release requires explicit consent".into(),
            ));
        }
        if let LauncherMode::Unmanaged(reason) = self.paths.mode() {
            return Err(LauncherReleaseError::ManualUpdateRequired(reason));
        }
        let _ = self.recover()?;
        let current_hash = regular_file_hash(&self.paths.executable)?;
        let mut state = self.load_state_with_hash(Some(&current_hash))?;
        let previous = state.previous.clone().ok_or(LauncherReleaseError::Refused(
            "no previous launcher image is retained".into(),
        ))?;
        let backup = self.verify_previous_backup(&previous, true)?;
        self.ensure_writable(&self.paths.executable)?;
        if !regular_file_hash(&self.paths.executable)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&current_hash))
        {
            return Err(LauncherReleaseError::Verification(
                "the installed image changed while the rollback was prepared".into(),
            ));
        }
        let staged = self.stage_copy(&backup)?;
        if !regular_file_hash(&staged)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&previous.sha256))
        {
            let _ = fs::remove_file(&staged);
            return Err(LauncherReleaseError::Verification(
                "the staged rollback image does not match the retained image".into(),
            ));
        }
        if !regular_file_hash(&self.paths.executable)
            .ok()
            .is_some_and(|hash| hash.eq_ignore_ascii_case(&current_hash))
        {
            let _ = fs::remove_file(&staged);
            return Err(LauncherReleaseError::Verification(
                "the installed image changed while the rollback was prepared".into(),
            ));
        }
        fs::rename(&staged, &self.paths.executable)
            .map_err(|error| io_error(&self.paths.executable, error))?;
        sync_parent(&self.paths.executable)?;
        state.version = Some(previous.version.clone());
        state.image_sha256 = Some(previous.sha256.clone());
        state.previous = None;
        state.pending = None;
        self.save_state(&state)?;
        Ok(LauncherInstallOutcome {
            version: previous.version,
            previous_version: None,
            restart_required: true,
            rolled_back: true,
        })
    }

    fn download_path(&self, release: &LauncherRelease) -> PathBuf {
        self.paths
            .downloads()
            .join(&release.version)
            .join(&release.appimage.name)
    }

    fn backup_path(&self, previous: &InstalledImage) -> PathBuf {
        self.paths.previous_dir().join(format!(
            "{}-{}-{}",
            previous.version,
            &previous.sha256[..12.min(previous.sha256.len())],
            self.paths
                .executable
                .file_name()
                .map(|name| name.to_string_lossy().into_owned())
                .unwrap_or_else(|| "launcher.AppImage".into())
        ))
    }

    fn ensure_space(&self, path: &Path, needed: u64) -> Result<(), LauncherReleaseError> {
        let available = available_space(path)?;
        if available < needed {
            return Err(LauncherReleaseError::InsufficientSpace { needed, available });
        }
        Ok(())
    }

    fn ensure_writable(&self, path: &Path) -> Result<(), LauncherReleaseError> {
        let parent = path.parent().ok_or_else(|| {
            LauncherReleaseError::Refused(format!("{} has no parent directory", path.display()))
        })?;
        let probe = parent.join(format!(".launcher-update-probe-{}", unique_suffix()));
        match OpenOptions::new().write(true).create_new(true).open(&probe) {
            Ok(file) => {
                let _ = file.sync_all();
                let _ = fs::remove_file(&probe);
                Ok(())
            }
            Err(error) => Err(LauncherReleaseError::Refused(format!(
                "{} is not writable: {error}",
                parent.display()
            ))),
        }
    }

    fn download(
        &self,
        release: &LauncherRelease,
        destination: &Path,
        progress: &mut dyn FnMut(DownloadProgress) -> DownloadControl,
    ) -> Result<(), LauncherReleaseError> {
        if destination.is_file()
            && sha256_file(destination).ok().as_deref() == Some(release.appimage.sha256.as_str())
        {
            return Ok(());
        }
        let resume_from = destination.metadata().map(|meta| meta.len()).unwrap_or(0);
        match self
            .transport
            .download(&release.appimage.url, resume_from, destination, progress)
            .map_err(LauncherReleaseError::Http)?
        {
            crate::proton_manager::DownloadOutcome::Complete(_) => Ok(()),
            crate::proton_manager::DownloadOutcome::Cancelled(_) => {
                Err(LauncherReleaseError::Cancelled)
            }
        }
    }

    fn stage_copy(&self, source: &Path) -> Result<PathBuf, LauncherReleaseError> {
        let parent = self.paths.executable.parent().ok_or_else(|| {
            LauncherReleaseError::Refused("the launcher has no parent directory".into())
        })?;
        let name = self
            .paths
            .executable
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
            .unwrap_or_else(|| "launcher.AppImage".into());
        let staged = parent.join(format!(".{name}.staged-{}", unique_suffix()));
        let source_metadata =
            fs::symlink_metadata(source).map_err(|error| io_error(source, error))?;
        if source_metadata.file_type().is_symlink() || !source_metadata.file_type().is_file() {
            return Err(LauncherReleaseError::Refused(format!(
                "{} is not a regular file",
                source.display()
            )));
        }
        let mut reader = File::open(source).map_err(|error| io_error(source, error))?;
        let mut writer = OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&staged)
            .map_err(|error| io_error(&staged, error))?;
        if let Err(error) = io::copy(&mut reader, &mut writer) {
            let _ = fs::remove_file(&staged);
            return Err(io_error(&staged, error));
        }
        if let Err(error) = writer.sync_all() {
            let _ = fs::remove_file(&staged);
            return Err(io_error(&staged, error));
        }
        drop(writer);
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            if let Err(error) = fs::set_permissions(&staged, fs::Permissions::from_mode(0o755)) {
                let _ = fs::remove_file(&staged);
                return Err(io_error(&staged, error));
            }
        }
        let file = File::open(&staged).map_err(|error| io_error(&staged, error))?;
        if let Err(error) = file.sync_all() {
            let _ = fs::remove_file(&staged);
            return Err(io_error(&staged, error));
        }
        Ok(staged)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InstallPlan {
    pub mode: LauncherMode,
    pub installed_version: String,
    pub previous_version: Option<String>,
    pub state: PathBuf,
    pub available_bytes: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LauncherInstallOutcome {
    pub version: String,
    pub previous_version: Option<String>,
    pub restart_required: bool,
    pub rolled_back: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LauncherReleaseRunState {
    Idle,
    Checking,
    Downloading,
    Verifying,
    Installing,
    Done,
    Failed,
    Cancelled,
}

impl LauncherReleaseRunState {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Idle => "idle",
            Self::Checking => "checking",
            Self::Downloading => "downloading",
            Self::Verifying => "verifying",
            Self::Installing => "installing",
            Self::Done => "done",
            Self::Failed => "failed",
            Self::Cancelled => "cancelled",
        }
    }

    pub fn is_busy(self) -> bool {
        matches!(
            self,
            Self::Checking | Self::Downloading | Self::Verifying | Self::Installing
        )
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LauncherReleaseSnapshot {
    pub running: bool,
    pub state: LauncherReleaseRunState,
    pub message: String,
    pub downloaded: u64,
    pub total: Option<u64>,
    pub installed_version: String,
    pub mode: LauncherMode,
    pub releases: Vec<LauncherRelease>,
    pub selected_version: Option<String>,
    pub outcome: Option<LauncherInstallOutcome>,
    pub error: Option<String>,
    pub endpoint_configured: bool,
}

impl LauncherReleaseSnapshot {
    /// Initial state that does not read the state file or hash the running image. The first check
    /// fills in the effective installed version for this executable, so constructing a session
    /// stays cheap at startup.
    pub fn new(installer: &LauncherInstaller, configured: bool) -> Self {
        Self {
            running: false,
            state: LauncherReleaseRunState::Idle,
            message: if configured {
                "No launcher update check has run in this session.".into()
            } else {
                format!(
                    "No launcher update source is configured. Set {RELEASE_INDEX_ENV} to an HTTPS \
                     index or a local JSON file."
                )
            },
            downloaded: 0,
            total: None,
            installed_version: LAUNCHER_VERSION.to_string(),
            mode: installer.paths().mode(),
            releases: Vec::new(),
            selected_version: None,
            outcome: None,
            error: None,
            endpoint_configured: configured,
        }
    }

    pub fn fraction(&self) -> f32 {
        match self.total {
            Some(total) if total > 0 => {
                (self.downloaded.min(total) as f32 / total as f32).clamp(0.0, 1.0)
            }
            _ => 0.0,
        }
    }

    pub fn latest(&self) -> Option<&LauncherRelease> {
        self.releases
            .iter()
            .filter(|release| release.is_stable())
            .max_by(|left, right| parse_version(&left.version).cmp(&parse_version(&right.version)))
    }

    pub fn available_version(&self) -> Option<&str> {
        self.latest()
            .filter(|release| is_newer(&self.installed_version, &release.version))
            .map(|release| release.version.as_str())
    }

    pub fn selected_release(&self) -> Option<&LauncherRelease> {
        if let Some(selected) = self.selected_version.as_deref() {
            if let Some(release) = self
                .releases
                .iter()
                .find(|release| release.version == selected)
            {
                return Some(release);
            }
        }
        self.available_version()
            .and_then(|version| {
                self.releases
                    .iter()
                    .find(|release| release.version == version)
            })
            .or_else(|| self.releases.first())
    }

    pub fn is_running(&self) -> bool {
        self.running
    }
}

struct SessionInner {
    snapshot: Mutex<LauncherReleaseSnapshot>,
    cancel: Arc<AtomicBool>,
}

impl SessionInner {
    fn lock(&self) -> MutexGuard<'_, LauncherReleaseSnapshot> {
        self.snapshot
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }
}

enum Task {
    Check,
    Install(Box<LauncherRelease>),
    Rollback,
}

pub struct LauncherReleaseSession {
    installer: Arc<LauncherInstaller>,
    source: Arc<dyn ReleaseSource>,
    inner: Arc<SessionInner>,
    handle: Mutex<Option<JoinHandle<()>>>,
}

impl LauncherReleaseSession {
    pub fn from_env() -> Result<Self, LauncherReleaseError> {
        let config = ReleaseSourceConfig::from_env();
        let paths = LauncherPaths::discover()?;
        Ok(Self::new(
            LauncherInstaller::new(paths),
            source_from_config(&config),
            config.is_configured(),
        ))
    }

    pub fn new(
        installer: LauncherInstaller,
        source: Box<dyn ReleaseSource>,
        configured: bool,
    ) -> Self {
        let snapshot = LauncherReleaseSnapshot::new(&installer, configured);
        Self {
            installer: Arc::new(installer),
            source: Arc::from(source),
            inner: Arc::new(SessionInner {
                snapshot: Mutex::new(snapshot),
                cancel: Arc::new(AtomicBool::new(false)),
            }),
            handle: Mutex::new(None),
        }
    }

    pub fn snapshot(&self) -> LauncherReleaseSnapshot {
        self.inner.lock().clone()
    }

    pub fn is_running(&self) -> bool {
        self.inner.lock().running
    }

    pub fn cancel(&self) {
        self.inner.cancel.store(true, Ordering::SeqCst);
        let mut snapshot = self.inner.lock();
        if snapshot.running {
            snapshot.message = "cancel requested; the partial download is kept for resume".into();
        }
    }

    pub fn check(&mut self) -> bool {
        self.spawn(Task::Check)
    }

    pub fn install_version(&mut self, version: &str, consent: UpdateConsent) -> bool {
        let release = self
            .inner
            .lock()
            .releases
            .iter()
            .find(|release| release.version == version)
            .cloned();
        match release {
            Some(release) => self.install_release(release, consent),
            None => {
                let mut snapshot = self.inner.lock();
                snapshot.state = LauncherReleaseRunState::Failed;
                snapshot.error = Some(format!("release {version} is not in the checked index"));
                false
            }
        }
    }

    pub fn install_release(&mut self, release: LauncherRelease, consent: UpdateConsent) -> bool {
        if !consent.is_granted() || consent.game_running {
            let mut snapshot = self.inner.lock();
            snapshot.state = LauncherReleaseRunState::Failed;
            snapshot.error = Some(if consent.game_running {
                LauncherReleaseError::GameRunning.to_string()
            } else {
                "installing a launcher release requires explicit consent".into()
            });
            return false;
        }
        self.spawn(Task::Install(Box::new(release)))
    }

    pub fn rollback(&mut self, consent: UpdateConsent) -> bool {
        if !consent.is_granted() || consent.game_running {
            let mut snapshot = self.inner.lock();
            snapshot.state = LauncherReleaseRunState::Failed;
            snapshot.error = Some(if consent.game_running {
                LauncherReleaseError::GameRunning.to_string()
            } else {
                "rolling back a launcher release requires explicit consent".into()
            });
            return false;
        }
        self.spawn(Task::Rollback)
    }

    fn spawn(&mut self, task: Task) -> bool {
        if self.is_running() {
            return false;
        }
        if let Some(handle) = self
            .handle
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
            .take()
        {
            let _ = handle.join();
        }
        self.inner.cancel.store(false, Ordering::SeqCst);
        {
            let mut snapshot = self.inner.lock();
            snapshot.running = true;
            snapshot.error = None;
            snapshot.outcome = None;
            snapshot.downloaded = 0;
            snapshot.total = None;
            snapshot.state = match &task {
                Task::Check => LauncherReleaseRunState::Checking,
                Task::Install(_) => LauncherReleaseRunState::Downloading,
                Task::Rollback => LauncherReleaseRunState::Installing,
            };
            snapshot.message = match &task {
                Task::Check => "Checking the launcher release source".into(),
                Task::Install(release) => {
                    format!("Downloading launcher {}", release.version)
                }
                Task::Rollback => "Restoring the previous launcher image".into(),
            };
        }
        let installer = Arc::clone(&self.installer);
        let source = Arc::clone(&self.source);
        let inner = Arc::clone(&self.inner);
        let worker = thread::Builder::new()
            .name("xc2-launcher-release".into())
            .spawn(move || run_task(inner, installer, source, task));
        match worker {
            Ok(handle) => {
                *self
                    .handle
                    .lock()
                    .unwrap_or_else(|poisoned| poisoned.into_inner()) = Some(handle);
                true
            }
            Err(error) => {
                let mut snapshot = self.inner.lock();
                snapshot.running = false;
                snapshot.state = LauncherReleaseRunState::Failed;
                snapshot.error = Some(format!("could not start the update worker: {error}"));
                false
            }
        }
    }

    pub fn wait(&self) -> LauncherReleaseSnapshot {
        loop {
            let snapshot = self.snapshot();
            if !snapshot.running {
                return snapshot;
            }
            thread::sleep(Duration::from_millis(5));
        }
    }
}

fn run_task(
    inner: Arc<SessionInner>,
    installer: Arc<LauncherInstaller>,
    source: Arc<dyn ReleaseSource>,
    task: Task,
) {
    match task {
        Task::Check => {
            let state_result = installer.load_state();
            match source.index() {
                Ok(index) => {
                    let state_error = state_result.as_ref().err().map(|error| error.to_string());
                    let state = state_result.unwrap_or_default();
                    let mut snapshot = inner.lock();
                    snapshot.installed_version = state.installed_version();
                    snapshot.mode = installer.paths().mode();
                    snapshot.releases = index.releases;
                    snapshot.selected_version = None;
                    snapshot.state = LauncherReleaseRunState::Done;
                    snapshot.running = false;
                    snapshot.error = state_error;
                    let message = match snapshot.available_version() {
                        Some(version) => format!("Launcher {version} is available."),
                        None => "The installed launcher is current.".into(),
                    };
                    snapshot.message = message;
                }
                Err(error) => finish_error(&inner, error),
            }
        }
        Task::Install(release) => {
            let progress_inner = Arc::clone(&inner);
            let cancel = Arc::clone(&inner.cancel);
            let mut progress = move |update: DownloadProgress| -> DownloadControl {
                let mut snapshot = progress_inner.lock();
                snapshot.state = LauncherReleaseRunState::Downloading;
                snapshot.downloaded = update.downloaded;
                snapshot.total = update.total;
                snapshot.message = match update.total {
                    Some(total) => format!("Downloading {} of {} bytes", update.downloaded, total),
                    None => format!("Downloading {} bytes", update.downloaded),
                };
                if cancel.load(Ordering::SeqCst) {
                    DownloadControl::Cancel
                } else {
                    DownloadControl::Continue
                }
            };
            match installer.install(&release, UpdateConsent::granted(), &mut progress) {
                Ok(outcome) => {
                    let state = installer.load_state().unwrap_or_default();
                    let mut snapshot = inner.lock();
                    snapshot.installed_version = state.installed_version();
                    snapshot.selected_version = Some(outcome.version.clone());
                    snapshot.message = format!(
                        "Launcher {} is installed. Restart to use it.",
                        outcome.version
                    );
                    snapshot.state = LauncherReleaseRunState::Done;
                    snapshot.running = false;
                    snapshot.outcome = Some(outcome);
                }
                Err(LauncherReleaseError::Cancelled) => {
                    let mut snapshot = inner.lock();
                    snapshot.state = LauncherReleaseRunState::Cancelled;
                    snapshot.running = false;
                    snapshot.message =
                        "Update cancelled. The installed launcher was not changed.".into();
                }
                Err(error) => finish_error(&inner, error),
            }
        }
        Task::Rollback => match installer.rollback(UpdateConsent::granted()) {
            Ok(outcome) => {
                let state = installer.load_state().unwrap_or_default();
                let mut snapshot = inner.lock();
                snapshot.installed_version = state.installed_version();
                snapshot.message = format!(
                    "Launcher {} is restored. Restart to use it.",
                    outcome.version
                );
                snapshot.state = LauncherReleaseRunState::Done;
                snapshot.running = false;
                snapshot.outcome = Some(outcome);
            }
            Err(error) => finish_error(&inner, error),
        },
    }
}

fn finish_error(inner: &SessionInner, error: LauncherReleaseError) {
    let mut snapshot = inner.lock();
    snapshot.state = LauncherReleaseRunState::Failed;
    snapshot.running = false;
    snapshot.error = Some(error.to_string());
    snapshot.message = format!("Launcher update failed: {error}");
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proton_manager::{DownloadOutcome, DownloadReport};

    struct TempDir(PathBuf);

    impl TempDir {
        fn new(tag: &str) -> Self {
            let path = std::env::temp_dir().join(format!(
                "xc2-launcher-release-{tag}-{}-{}",
                std::process::id(),
                std::time::SystemTime::now()
                    .duration_since(std::time::UNIX_EPOCH)
                    .unwrap()
                    .as_nanos()
            ));
            fs::create_dir_all(&path).unwrap();
            Self(path)
        }
    }

    impl Drop for TempDir {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn image(tag: &str) -> Vec<u8> {
        let mut bytes = b"\x7fELF\x02\x01\x01\x00".to_vec();
        bytes.extend_from_slice(tag.as_bytes());
        bytes.extend_from_slice(&[0_u8; 128]);
        bytes.extend_from_slice(b"hsqs");
        bytes
    }

    fn release(version: &str, body: &[u8]) -> LauncherRelease {
        LauncherRelease {
            version: version.into(),
            tag: Some(format!("v{version}")),
            channel: Some("stable".into()),
            published_at: Some("2026-12-11T00:00:00Z".into()),
            notes: format!("Launcher {version} notes."),
            page_url: Some(format!("https://example.invalid/releases/v{version}")),
            appimage: LauncherAsset {
                name: format!("Xenoblade-Recomp-Launcher-{version}-x86_64.AppImage"),
                url: format!("https://example.invalid/launcher-{version}.AppImage"),
                sha256: crate::updates::checksum::sha256_hex(body),
                size: Some(body.len() as u64),
            },
        }
    }

    struct FakeHttp {
        body: Vec<u8>,
        chunk: usize,
        cancel_at: Option<u64>,
    }

    impl FakeHttp {
        fn new(body: Vec<u8>) -> Self {
            Self {
                body,
                chunk: 32,
                cancel_at: None,
            }
        }

        fn cancelling_at(body: Vec<u8>, at: u64) -> Self {
            Self {
                body,
                chunk: 16,
                cancel_at: Some(at),
            }
        }
    }

    impl HttpTransport for FakeHttp {
        fn get_text(&self, _url: &str) -> Result<String, String> {
            Err("no index over this transport".into())
        }

        fn download(
            &self,
            _url: &str,
            resume_from: u64,
            destination: &Path,
            progress: &mut dyn FnMut(DownloadProgress) -> DownloadControl,
        ) -> Result<DownloadOutcome, String> {
            let mut options = OpenOptions::new();
            options.create(true).write(true);
            if resume_from == 0 {
                options.truncate(true);
            }
            let mut file = options
                .open(destination)
                .map_err(|error| error.to_string())?;
            let mut written = 0_u64;
            let source = &self.body[resume_from.min(self.body.len() as u64) as usize..];
            for chunk in source.chunks(self.chunk) {
                file.write_all(chunk).map_err(|error| error.to_string())?;
                written += chunk.len() as u64;
                let downloaded = resume_from + written;
                let control = progress(DownloadProgress {
                    downloaded,
                    total: Some(self.body.len() as u64),
                    resumed: resume_from > 0,
                });
                if control == DownloadControl::Cancel
                    || self.cancel_at.is_some_and(|at| downloaded >= at)
                {
                    file.flush().map_err(|error| error.to_string())?;
                    return Ok(DownloadOutcome::Cancelled(DownloadReport {
                        bytes_written: written,
                        total: Some(self.body.len() as u64),
                        resumed: resume_from > 0,
                    }));
                }
            }
            file.flush().map_err(|error| error.to_string())?;
            Ok(DownloadOutcome::Complete(DownloadReport {
                bytes_written: written,
                total: Some(self.body.len() as u64),
                resumed: resume_from > 0,
            }))
        }
    }

    fn bound_state(executable: &Path, version: &str, bytes: &[u8]) -> LauncherState {
        LauncherState {
            executable: Some(normalized_absolute_path(executable)),
            version: Some(version.into()),
            image_sha256: Some(crate::updates::checksum::sha256_hex(bytes)),
            ..LauncherState::default()
        }
    }

    fn write_index(path: &Path, releases: Vec<LauncherRelease>) {
        let index = ReleaseIndex {
            schema: RELEASE_INDEX_SCHEMA,
            channel: Some("stable".into()),
            releases,
        };
        fs::write(path, serde_json::to_string(&index).unwrap()).unwrap();
    }

    struct MutateStagedVerifier {
        target: PathBuf,
    }

    impl ImageVerifier for MutateStagedVerifier {
        fn verify(
            &self,
            image: &Path,
            expected_version: &str,
            scratch: &Path,
        ) -> Result<(), LauncherReleaseError> {
            StructuralVerifier::new().verify(image, expected_version, scratch)?;
            if image != self.target.as_path() {
                let mut bytes = fs::read(image).map_err(|error| io_error(image, error))?;
                bytes.push(0);
                fs::write(image, bytes).map_err(|error| io_error(image, error))?;
            }
            Ok(())
        }
    }

    struct TargetChangingVerifier {
        target: PathBuf,
        replacement: Vec<u8>,
    }

    impl ImageVerifier for TargetChangingVerifier {
        fn verify(
            &self,
            image: &Path,
            expected_version: &str,
            scratch: &Path,
        ) -> Result<(), LauncherReleaseError> {
            StructuralVerifier::new().verify(image, expected_version, scratch)?;
            if image != self.target.as_path() {
                fs::write(&self.target, &self.replacement)
                    .map_err(|error| io_error(&self.target, error))?;
            }
            Ok(())
        }
    }

    struct PostRenameFailureVerifier {
        target: PathBuf,
        replacement: Vec<u8>,
    }

    impl ImageVerifier for PostRenameFailureVerifier {
        fn verify(
            &self,
            image: &Path,
            expected_version: &str,
            scratch: &Path,
        ) -> Result<(), LauncherReleaseError> {
            if image == self.target.as_path() {
                fs::write(&self.target, &self.replacement)
                    .map_err(|error| io_error(&self.target, error))?;
                return Err(LauncherReleaseError::Verification(
                    "simulated post-rename verification failure".into(),
                ));
            }
            StructuralVerifier::new().verify(image, expected_version, scratch)
        }
    }

    struct Fixture {
        root: TempDir,
        executable: PathBuf,
        paths: LauncherPaths,
    }

    impl Fixture {
        fn new(tag: &str, installed: &[u8]) -> Self {
            let root = TempDir::new(tag);
            let executable = root
                .0
                .join("Xenoblade-Recomp-Launcher-0.3.6-x86_64.AppImage");
            fs::write(&executable, installed).unwrap();
            let paths = LauncherPaths::new(&executable, root.0.join("data"));
            fs::create_dir_all(&paths.state_root).unwrap();
            let state = bound_state(&executable, "0.3.6", installed);
            fs::write(
                paths.state_file(),
                serde_json::to_string_pretty(&state).unwrap(),
            )
            .unwrap();
            Self {
                root,
                executable,
                paths,
            }
        }

        fn installer(&self, body: Vec<u8>) -> LauncherInstaller {
            LauncherInstaller::with_parts(
                self.paths.clone(),
                Box::new(FakeHttp::new(body)),
                Box::new(StructuralVerifier::new()),
            )
        }

        fn read(&self) -> Vec<u8> {
            fs::read(&self.executable).unwrap()
        }

        fn sentinels(&self) -> Vec<(PathBuf, Vec<u8>)> {
            let mut result = Vec::new();
            for (name, bytes) in [
                ("mods/mod.json", b"mods".as_slice()),
                ("save/slot1", b"save".as_slice()),
                ("nxrt.ini", b"config".as_slice()),
                ("voice_subtitles/file", b"voice".as_slice()),
                ("unburger/data", b"unburger".as_slice()),
                ("game/content", b"game".as_slice()),
                ("install/work/native/obj/object.o", b"object".as_slice()),
                ("install/build/lift/lift.bin", b"lift".as_slice()),
                ("install/shader_cache/results.tsv", b"shader".as_slice()),
            ] {
                let path = self.root.0.join(name);
                fs::create_dir_all(path.parent().unwrap()).unwrap();
                fs::write(&path, bytes).unwrap();
                result.push((path, bytes.to_vec()));
            }
            result
        }
    }

    fn granted() -> UpdateConsent {
        UpdateConsent::granted()
    }

    #[test]
    fn an_unconfigured_source_reports_that_nothing_is_configured() {
        let error = source_from_config(&ReleaseSourceConfig::Unconfigured)
            .index()
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::NotConfigured(_)));
        assert!(error.to_string().contains(RELEASE_INDEX_ENV));
    }

    #[test]
    fn the_default_source_is_the_official_github_api() {
        assert_eq!(
            ReleaseSourceConfig::from_value(None),
            ReleaseSourceConfig::GitHub
        );
        assert_eq!(
            ReleaseSourceConfig::from_value(Some(std::ffi::OsString::new())),
            ReleaseSourceConfig::GitHub
        );
        assert_eq!(
            ReleaseSourceConfig::from_value(Some("http://example.invalid".into())),
            ReleaseSourceConfig::GitHub
        );
        assert_eq!(
            ReleaseSourceConfig::from_value(Some("https://example.invalid/index.json".into())),
            ReleaseSourceConfig::Https("https://example.invalid/index.json".into())
        );
        assert_eq!(
            ReleaseSourceConfig::from_value(Some("/tmp/index.json".into())),
            ReleaseSourceConfig::File(PathBuf::from("/tmp/index.json"))
        );
        assert!(ReleaseSourceConfig::GitHub.is_configured());
        let source = source_from_config(&ReleaseSourceConfig::GitHub);
        // The default source is constructible without touching the network.
        let _ = source;
    }

    #[test]
    fn a_file_index_is_loaded_and_validated() {
        let dir = TempDir::new("index");
        let body = image("0.3.7");
        let index = ReleaseIndex {
            schema: RELEASE_INDEX_SCHEMA,
            channel: Some("stable".into()),
            releases: vec![release("0.3.7", &body)],
        };
        let path = dir.0.join("index.json");
        fs::write(&path, serde_json::to_string(&index).unwrap()).unwrap();
        let loaded = FileReleaseSource::new(&path).index().unwrap();
        assert_eq!(loaded.latest_after("0.3.6").unwrap().version, "0.3.7");
        assert!(loaded.latest_after("0.3.7").is_none());
        assert_eq!(
            loaded.release("0.3.7").unwrap().notes,
            "Launcher 0.3.7 notes."
        );
    }

    #[test]
    fn a_four_component_release_compares_by_the_launcher_revision() {
        let body = image("0.4.0.2");
        let index = ReleaseIndex {
            schema: RELEASE_INDEX_SCHEMA,
            channel: Some("stable".into()),
            releases: vec![release("0.4.0.2", &body)],
        };
        assert_eq!(index.latest_after("0.4.0.1").unwrap().version, "0.4.0.2");
        assert!(index.latest_after("0.4.0.2").is_none());
        assert!(index.latest_after("0.4.0.3").is_none());
    }

    #[test]
    fn invalid_release_metadata_is_refused() {
        let body = image("x");
        for bad_version in [
            "0.4.0.2junk",
            "0.4.0.2/invalid",
            "0.4.0.2.3",
            " 0.4.0.2",
            "0.4.0.2 ",
            "0.4.bad.2",
        ] {
            let bad = release(bad_version, &body);
            assert!(
                matches!(
                    bad.validate(),
                    Err(LauncherReleaseError::InvalidMetadata(_))
                ),
                "{bad_version:?} must be rejected"
            );
        }
        let mut bad_url = release("0.3.7", &body);
        bad_url.appimage.url = "http://example.invalid/x.AppImage".into();
        assert!(matches!(
            bad_url.validate(),
            Err(LauncherReleaseError::InvalidMetadata(_))
        ));

        let mut bad_hash = release("0.3.7", &body);
        bad_hash.appimage.sha256 = "abc".into();
        assert!(bad_hash.validate().is_err());

        let mut bad_page = release("0.3.7", &body);
        bad_page.page_url = Some("http://example.invalid/releases/v0.3.7".into());
        assert!(matches!(
            bad_page.validate(),
            Err(LauncherReleaseError::InvalidMetadata(_))
        ));

        let mut bad_name = release("0.3.7", &body);
        bad_name.appimage.name = "../escape.AppImage".into();
        assert!(bad_name.validate().is_err());

        let mut bad_version = release("0.3.7", &body);
        bad_version.version = "latest".into();
        assert!(bad_version.validate().is_err());

        let unsupported = ReleaseIndex {
            schema: 99,
            ..ReleaseIndex::default()
        };
        assert!(unsupported.validate().is_err());
    }

    #[test]
    fn a_missing_digest_blocks_installation_before_a_download_starts() {
        let fixture = Fixture::new("missing-digest", &image("old"));
        let body = image("new");
        let mut candidate = release("0.4.0.3", &body);
        candidate.appimage.sha256.clear();
        let result = fixture
            .installer(body)
            .install(&candidate, granted(), &mut |_| DownloadControl::Continue);
        assert!(matches!(
            result,
            Err(LauncherReleaseError::InvalidMetadata(_))
        ));
        assert_eq!(fixture.read(), image("old"));
        assert!(!fixture.paths.downloads().exists());
    }

    #[test]
    fn the_newest_stable_release_is_selected() {
        let index = ReleaseIndex {
            schema: RELEASE_INDEX_SCHEMA,
            channel: None,
            releases: vec![
                release("0.3.7", &image("a")),
                release("0.4.0", &image("b")),
                LauncherRelease {
                    channel: Some("beta".into()),
                    ..release("0.5.0", &image("c"))
                },
            ],
        };
        assert_eq!(index.latest_after("0.3.6").unwrap().version, "0.4.0");
        assert_eq!(index.latest_after("0.4.0"), None);
    }

    #[test]
    fn a_managed_install_replaces_the_image_and_keeps_the_previous_one() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("install", &old);
        let sentinels = fixture.sentinels();
        let installer = fixture.installer(new.clone());
        let mut progress = Vec::new();
        let outcome = installer
            .install(&release("0.3.7", &new), granted(), &mut |update| {
                progress.push(update.downloaded);
                DownloadControl::Continue
            })
            .unwrap();
        assert_eq!(outcome.version, "0.3.7");
        assert_eq!(outcome.previous_version.as_deref(), Some("0.3.6"));
        assert!(outcome.restart_required);
        assert_eq!(fixture.read(), new);
        let state = installer.load_state().unwrap();
        assert_eq!(state.version.as_deref(), Some("0.3.7"));
        assert_eq!(
            state.image_sha256.as_deref(),
            Some(release("0.3.7", &new).appimage.sha256.as_str())
        );
        let previous = state.previous.unwrap();
        assert_eq!(previous.version, "0.3.6");
        assert_eq!(fs::read(&previous.path).unwrap(), old);
        assert!(!progress.is_empty());
        for (path, bytes) in sentinels {
            assert_eq!(
                fs::read(&path).unwrap(),
                bytes,
                "{} changed",
                path.display()
            );
        }
    }

    #[test]
    fn a_checksum_mismatch_leaves_the_installed_image_untouched() {
        let old = image("old");
        let fixture = Fixture::new("checksum", &old);
        let release = release("0.3.7", &image("new"));
        // The transport serves different bytes than the release declares.
        let installer = fixture.installer(image("other"));
        let error = installer
            .install(&release, granted(), &mut |_| DownloadControl::Continue)
            .unwrap_err();
        assert!(matches!(
            error,
            LauncherReleaseError::ChecksumMismatch { .. }
        ));
        assert_eq!(fixture.read(), old);
        assert!(installer.load_state().unwrap().pending.is_none());
    }

    #[test]
    fn a_cancelled_download_leaves_the_installed_image_untouched() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("cancel", &old);
        let release = release("0.3.7", &new);
        let installer = LauncherInstaller::with_parts(
            fixture.paths.clone(),
            Box::new(FakeHttp::cancelling_at(new.clone(), 16)),
            Box::new(StructuralVerifier::new()),
        );
        let error = installer
            .install(&release, granted(), &mut |_| DownloadControl::Continue)
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Cancelled));
        assert_eq!(fixture.read(), old);
    }

    #[test]
    fn a_running_game_blocks_the_replacement() {
        let old = image("old");
        let fixture = Fixture::new("game", &old);
        let installer = fixture.installer(image("new"));
        let error = installer
            .install(
                &release("0.3.7", &image("new")),
                UpdateConsent::during_game(),
                &mut |_| DownloadControl::Continue,
            )
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::GameRunning));
        assert_eq!(fixture.read(), old);
    }

    #[test]
    fn a_development_binary_is_refused_with_manual_instructions() {
        let root = TempDir::new("dev");
        let executable = root.0.join("target/release/xenoblade-launcher");
        fs::create_dir_all(executable.parent().unwrap()).unwrap();
        fs::write(&executable, image("dev")).unwrap();
        let paths = LauncherPaths::new(&executable, root.0.join("data"));
        assert!(matches!(paths.mode(), LauncherMode::Unmanaged(_)));
        let installer = LauncherInstaller::with_parts(
            paths,
            Box::new(FakeHttp::new(image("new"))),
            Box::new(StructuralVerifier::new()),
        );
        let error = installer
            .install(&release("0.3.7", &image("new")), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(
            error,
            LauncherReleaseError::ManualUpdateRequired(_)
        ));
        assert_eq!(fs::read(&executable).unwrap(), image("dev"));
    }

    #[test]
    fn an_invalid_version_is_refused_before_a_download_starts() {
        let fixture = Fixture::new("invalid-version", &image("old"));
        let body = image("new");
        let result = fixture.installer(body.clone()).install(
            &release("0.4.0.2/invalid", &body),
            granted(),
            &mut |_| DownloadControl::Continue,
        );
        assert!(matches!(
            result,
            Err(LauncherReleaseError::InvalidMetadata(_))
        ));
        assert!(!fixture.paths.downloads().exists());
    }

    #[cfg(unix)]
    #[test]
    fn a_read_only_directory_is_refused_before_the_replace() {
        use std::os::unix::fs::PermissionsExt;
        let root = TempDir::new("readonly");
        let directory = root.0.join("bin");
        fs::create_dir_all(&directory).unwrap();
        let executable = directory.join("Xenoblade-Recomp-Launcher-0.3.6-x86_64.AppImage");
        fs::write(&executable, image("old")).unwrap();
        fs::set_permissions(&directory, fs::Permissions::from_mode(0o555)).unwrap();
        let paths = LauncherPaths::new(&executable, root.0.join("data"));
        // The installed version is recorded explicitly, as in every other install fixture. A
        // missing state file reports the current product version, so when the fixture release
        // matches it the install would return "no update" before the writability check runs.
        fs::create_dir_all(&paths.state_root).unwrap();
        let state = bound_state(&executable, "0.3.6", &image("old"));
        fs::write(
            paths.state_file(),
            serde_json::to_string_pretty(&state).unwrap(),
        )
        .unwrap();
        let installer = LauncherInstaller::with_parts(
            paths,
            Box::new(FakeHttp::new(image("new"))),
            Box::new(StructuralVerifier::new()),
        );
        let result = installer.install(&release("0.4.0.2", &image("new")), granted(), &mut |_| {
            DownloadControl::Continue
        });
        fs::set_permissions(&directory, fs::Permissions::from_mode(0o755)).unwrap();
        let error = result.unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Refused(_)));
        assert_eq!(fs::read(&executable).unwrap(), image("old"));
    }

    #[test]
    fn an_extracted_or_renamed_binary_is_unmanaged() {
        let root = TempDir::new("unmanaged");
        let executable = root.0.join("xenoblade-launcher");
        fs::write(&executable, image("x")).unwrap();
        let paths = LauncherPaths::new(&executable, root.0.join("data"));
        assert!(paths.mode().manual_instructions().is_some());
    }

    #[test]
    fn a_rollback_restores_the_retained_image() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("rollback", &old);
        let installer = fixture.installer(new.clone());
        installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap();
        let outcome = installer.rollback(granted()).unwrap();
        assert_eq!(outcome.version, "0.3.6");
        assert!(outcome.rolled_back);
        assert_eq!(fixture.read(), old);
        let state = installer.load_state().unwrap();
        assert_eq!(state.version.as_deref(), Some("0.3.6"));
        assert!(state.previous.is_none());
    }

    #[test]
    fn an_interrupted_replacement_converges_on_recovery() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("recover", &old);
        let installer = fixture.installer(new.clone());
        let release = release("0.3.7", &new);
        let mut state = installer.load_state().unwrap();
        let backup = fixture.paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        state.pending = Some(PendingReplace {
            version: release.version.clone(),
            sha256: release.appimage.sha256.clone(),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::write(&fixture.executable, &new).unwrap();
        installer.save_state(&state).unwrap();
        let recovered = installer.recover().unwrap().unwrap();
        assert_eq!(recovered.version.as_deref(), Some("0.3.7"));
        assert!(recovered.pending.is_none());
        assert_eq!(recovered.previous.unwrap().path, backup);
        assert_eq!(fixture.read(), new);
    }

    #[test]
    fn an_unrecognized_interrupted_image_is_preserved_for_manual_restore() {
        let old = image("old");
        let fixture = Fixture::new("recover-manual", &old);
        let installer = fixture.installer(image("new"));
        let backup = fixture.paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: "0.3.7".into(),
            sha256: crate::updates::checksum::sha256_hex(&image("new")),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        let unknown = b"owner replacement bytes".to_vec();
        fs::write(&fixture.executable, &unknown).unwrap();
        installer.save_state(&state).unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), unknown);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        assert_eq!(fs::read(&backup).unwrap(), old);
    }

    #[test]
    fn a_missing_interrupted_image_is_restored_from_the_backup() {
        let old = image("old");
        let fixture = Fixture::new("recover-missing", &old);
        let installer = fixture.installer(image("new"));
        let backup = fixture.paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: "0.3.7".into(),
            sha256: crate::updates::checksum::sha256_hex(&image("new")),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup,
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        installer.save_state(&state).unwrap();
        fs::remove_file(&fixture.executable).unwrap();
        let recovered = installer.recover().unwrap().unwrap();
        assert_eq!(recovered.version.as_deref(), Some("0.3.6"));
        assert!(recovered.pending.is_none());
        assert_eq!(fixture.read(), old);
    }

    #[test]
    fn an_image_without_a_squashfs_payload_is_refused() {
        let old = image("old");
        let fixture = Fixture::new("verify", &old);
        let mut body = b"\x7fELF\x02\x01\x01\x00".to_vec();
        body.extend_from_slice(b"not-an-appimage");
        let release = release("0.3.7", &body);
        let installer = fixture.installer(body);
        let error = installer
            .install(&release, granted(), &mut |_| DownloadControl::Continue)
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), old);
    }

    #[test]
    fn an_oversized_download_is_refused_before_it_starts() {
        let old = image("old");
        let fixture = Fixture::new("space", &old);
        let mut release = release("0.3.7", &image("new"));
        release.appimage.size = Some(u64::MAX / 2);
        let installer = fixture.installer(image("new"));
        let error = installer
            .install(&release, granted(), &mut |_| DownloadControl::Continue)
            .unwrap_err();
        assert!(matches!(
            error,
            LauncherReleaseError::InsufficientSpace { .. }
        ));
        assert_eq!(fixture.read(), old);
    }

    #[test]
    fn a_newer_check_and_install_run_through_the_session() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("session", &old);
        let body = new.clone();
        let index = ReleaseIndex {
            schema: RELEASE_INDEX_SCHEMA,
            channel: Some("stable".into()),
            releases: vec![release("0.3.7", &new)],
        };
        let index_path = fixture.root.0.join("index.json");
        fs::write(&index_path, serde_json::to_string(&index).unwrap()).unwrap();
        let installer = LauncherInstaller::with_parts(
            fixture.paths.clone(),
            Box::new(FakeHttp::new(body)),
            Box::new(StructuralVerifier::new()),
        );
        let mut session = LauncherReleaseSession::new(
            installer,
            Box::new(FileReleaseSource::new(index_path)),
            true,
        );
        assert!(session.check());
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Done);
        assert_eq!(snapshot.available_version(), Some("0.3.7"));
        assert_eq!(snapshot.installed_version, "0.3.6");
        assert!(session.install_version("0.3.7", granted()));
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Done);
        assert_eq!(snapshot.outcome.as_ref().unwrap().version, "0.3.7");
        assert_eq!(snapshot.installed_version, "0.3.7");
        assert_eq!(fixture.read(), new);
        assert!(session.rollback(granted()));
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Done);
        assert_eq!(snapshot.installed_version, "0.3.6");
        assert!(snapshot.outcome.as_ref().unwrap().rolled_back);
        assert_eq!(fixture.read(), old);
    }

    #[test]
    fn two_images_with_the_same_file_name_use_separate_state_namespaces() {
        let root = TempDir::new("namespaces");
        let first_dir = root.0.join("first");
        let second_dir = root.0.join("second");
        fs::create_dir_all(&first_dir).unwrap();
        fs::create_dir_all(&second_dir).unwrap();
        let name = "Xenoblade-Recomp-Launcher-0.3.6-x86_64.AppImage";
        let first = first_dir.join(name);
        let second = second_dir.join(name);
        fs::write(&first, image("first")).unwrap();
        fs::write(&second, image("second")).unwrap();
        let first_paths = LauncherPaths::new(&first, root.0.join("data"));
        let second_paths = LauncherPaths::new(&second, root.0.join("data"));
        assert_ne!(first_paths.state_file(), second_paths.state_file());
        assert_ne!(first_paths.previous_dir(), second_paths.previous_dir());
        let dotted = first_dir.join(".").join(name);
        let dotted_paths = LauncherPaths::new(&dotted, root.0.join("data"));
        assert_eq!(first_paths.state_file(), dotted_paths.state_file());
    }

    #[test]
    fn a_legacy_shared_state_does_not_offer_an_older_release_or_allow_downgrade() {
        let root = TempDir::new("legacy-shared");
        let executable = root
            .0
            .join("Xenoblade-Recomp-Launcher-0.3.6-x86_64.AppImage");
        let current = image("current-0.4.0.12");
        let older = image("older-0.4.0.11");
        fs::write(&executable, &current).unwrap();
        let paths = LauncherPaths::new(&executable, root.0.join("data"));
        let legacy_root = root.0.join("data/launcher-release");
        fs::create_dir_all(&legacy_root).unwrap();
        let legacy_state = legacy_root.join("state.json");
        let legacy_bytes = br#"{"schema":1,"version":"0.4.0.6"}"#;
        fs::write(&legacy_state, legacy_bytes).unwrap();
        let installer = LauncherInstaller::with_parts(
            paths.clone(),
            Box::new(FakeHttp::new(older.clone())),
            Box::new(StructuralVerifier::new()),
        );
        let state = installer.load_state().unwrap();
        assert_eq!(state.version.as_deref(), Some(LAUNCHER_VERSION));
        assert_eq!(
            state.executable.as_deref(),
            Some(normalized_absolute_path(&executable).as_path())
        );
        let plan = installer.plan().unwrap();
        assert_eq!(plan.installed_version, LAUNCHER_VERSION);
        assert!(plan.previous_version.is_none());
        let index_path = root.0.join("index.json");
        write_index(
            &index_path,
            vec![
                release("0.4.0.6", &image("older-0.4.0.6")),
                release("0.4.0.11", &older),
            ],
        );
        let session_installer = LauncherInstaller::with_parts(
            paths.clone(),
            Box::new(FakeHttp::new(older.clone())),
            Box::new(StructuralVerifier::new()),
        );
        let mut session = LauncherReleaseSession::new(
            session_installer,
            Box::new(FileReleaseSource::new(index_path)),
            true,
        );
        assert!(session.check());
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Done);
        assert_eq!(snapshot.installed_version, LAUNCHER_VERSION);
        assert!(snapshot.available_version().is_none());
        assert_eq!(snapshot.message, "The installed launcher is current.");
        assert_eq!(fs::read(&executable).unwrap(), current);
        assert_eq!(fs::read(&legacy_state).unwrap(), legacy_bytes.as_slice());
        assert!(!paths.state_file().exists());
        assert!(!paths.downloads().exists());
        let error = installer
            .install(&release("0.4.0.11", &older), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::NoUpdate));
        assert_eq!(fs::read(&executable).unwrap(), current);
        assert_eq!(fs::read(&legacy_state).unwrap(), legacy_bytes.as_slice());
        assert!(!paths.downloads().exists());
    }

    #[test]
    fn missing_hash_corrupt_and_foreign_state_are_not_trusted() {
        let root = TempDir::new("untrusted-state");
        let executable = root
            .0
            .join("Xenoblade-Recomp-Launcher-0.3.6-x86_64.AppImage");
        let bytes = image("current-0.4.0.12");
        let older = image("older-0.4.0.11");
        fs::write(&executable, &bytes).unwrap();
        let paths = LauncherPaths::new(&executable, root.0.join("data"));
        fs::create_dir_all(&paths.state_root).unwrap();
        let installer = LauncherInstaller::with_parts(
            paths.clone(),
            Box::new(FakeHttp::new(older.clone())),
            Box::new(StructuralVerifier::new()),
        );

        let version_only = br#"{"schema":1,"version":"0.4.0.6"}"#;
        fs::write(paths.state_file(), version_only).unwrap();
        assert_eq!(
            installer.load_state().unwrap().installed_version(),
            LAUNCHER_VERSION
        );
        assert_eq!(
            installer.plan().unwrap().installed_version,
            LAUNCHER_VERSION
        );
        let error = installer
            .install(&release("0.4.0.11", &older), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::NoUpdate));
        assert_eq!(
            fs::read(paths.state_file()).unwrap(),
            version_only.as_slice()
        );
        assert_eq!(fs::read(&executable).unwrap(), bytes);

        let foreign = bound_state(&executable, "0.4.0.6", &image("other"));
        let foreign_bytes = serde_json::to_string_pretty(&foreign).unwrap();
        fs::write(paths.state_file(), &foreign_bytes).unwrap();
        assert_eq!(
            installer.load_state().unwrap().installed_version(),
            LAUNCHER_VERSION
        );
        assert!(installer.plan().unwrap().previous_version.is_none());
        assert_eq!(
            fs::read(paths.state_file()).unwrap(),
            foreign_bytes.as_bytes()
        );

        let other_executable = root.0.join("other.AppImage");
        let wrong_path = bound_state(&other_executable, "0.4.0.6", &bytes);
        let wrong_path_bytes = serde_json::to_string_pretty(&wrong_path).unwrap();
        fs::write(paths.state_file(), &wrong_path_bytes).unwrap();
        assert_eq!(
            installer.load_state().unwrap().installed_version(),
            LAUNCHER_VERSION
        );

        fs::write(paths.state_file(), b"{not json").unwrap();
        let index_path = root.0.join("index.json");
        write_index(&index_path, vec![release("0.4.0.11", &older)]);
        let session_installer = LauncherInstaller::with_parts(
            paths.clone(),
            Box::new(FakeHttp::new(older.clone())),
            Box::new(StructuralVerifier::new()),
        );
        let mut session = LauncherReleaseSession::new(
            session_installer,
            Box::new(FileReleaseSource::new(index_path)),
            true,
        );
        assert!(session.check());
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Done);
        assert_eq!(snapshot.installed_version, LAUNCHER_VERSION);
        assert!(snapshot.available_version().is_none());
        assert!(snapshot.error.is_some());
        assert_eq!(fs::read(paths.state_file()).unwrap(), b"{not json");
        let error = installer
            .install(&release("0.4.0.11", &older), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::InvalidMetadata(_)));
        assert_eq!(fs::read(&executable).unwrap(), bytes);
    }

    #[test]
    fn foreign_pending_records_do_not_replace_another_image() {
        let root = TempDir::new("foreign-pending");
        let first_dir = root.0.join("first");
        let second_dir = root.0.join("second");
        fs::create_dir_all(&first_dir).unwrap();
        fs::create_dir_all(&second_dir).unwrap();
        let name = "Xenoblade-Recomp-Launcher-0.3.6-x86_64.AppImage";
        let first = first_dir.join(name);
        let second = second_dir.join(name);
        let old = image("old");
        let new = image("new");
        let current = image("current-0.4.0.12");
        fs::write(&first, &old).unwrap();
        fs::write(&second, &current).unwrap();
        let first_paths = LauncherPaths::new(&first, root.0.join("data"));
        let second_paths = LauncherPaths::new(&second, root.0.join("data"));
        let backup = first_paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        let mut first_state = bound_state(&first, "0.3.6", &old);
        first_state.pending = Some(PendingReplace {
            version: "0.3.7".into(),
            sha256: crate::updates::checksum::sha256_hex(&new),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::create_dir_all(&first_paths.state_root).unwrap();
        let first_state_bytes = serde_json::to_string_pretty(&first_state).unwrap();
        fs::write(first_paths.state_file(), &first_state_bytes).unwrap();
        let legacy_root = root.0.join("data/launcher-release");
        fs::create_dir_all(&legacy_root).unwrap();
        let legacy_state = legacy_root.join("state.json");
        fs::write(&legacy_state, &first_state_bytes).unwrap();
        let second_installer = LauncherInstaller::with_parts(
            second_paths.clone(),
            Box::new(FakeHttp::new(new.clone())),
            Box::new(StructuralVerifier::new()),
        );
        assert_eq!(
            second_installer.load_state().unwrap().installed_version(),
            LAUNCHER_VERSION
        );
        assert!(second_installer.recover().unwrap().is_none());
        assert_eq!(fs::read(&second).unwrap(), current);
        assert_eq!(
            fs::read(&legacy_state).unwrap(),
            first_state_bytes.as_bytes()
        );
        assert!(!second_paths.state_file().exists());
        fs::create_dir_all(&second_paths.state_root).unwrap();
        fs::write(second_paths.state_file(), &first_state_bytes).unwrap();
        let error = second_installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fs::read(&second).unwrap(), current);
        assert_eq!(
            fs::read(second_paths.state_file()).unwrap(),
            first_state_bytes.as_bytes()
        );
        let error = second_installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fs::read(&second).unwrap(), current);
        assert_eq!(
            fs::read(first_paths.state_file()).unwrap(),
            first_state_bytes.as_bytes()
        );
        assert_eq!(fs::read(&backup).unwrap(), old);
    }

    #[test]
    fn an_update_check_is_read_only_with_pending_state_and_offline_source() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("check-readonly", &old);
        let installer = fixture.installer(new.clone());
        let release_new = release("0.3.7", &new);
        let backup = fixture.paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: release_new.version.clone(),
            sha256: release_new.appimage.sha256.clone(),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::write(&fixture.executable, &new).unwrap();
        installer.save_state(&state).unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let target_before = fixture.read();
        let missing_index = fixture.root.0.join("missing-index.json");
        let session_installer = fixture.installer(new.clone());
        let mut session = LauncherReleaseSession::new(
            session_installer,
            Box::new(FileReleaseSource::new(missing_index)),
            true,
        );
        assert!(session.check());
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Failed);
        assert_eq!(fixture.read(), target_before);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        assert!(!fixture.paths.downloads().exists());
        assert!(!fixture.paths.scratch().exists());
        let index_path = fixture.root.0.join("index.json");
        let (major, minor, patch, revision) =
            parse_version(LAUNCHER_VERSION).expect("the product version is numeric");
        let newer = format!("{major}.{minor}.{patch}.{}", revision + 1);
        write_index(
            &index_path,
            vec![release(&newer, &image(&format!("newer-{newer}")))],
        );
        let session_installer = fixture.installer(new.clone());
        let mut session = LauncherReleaseSession::new(
            session_installer,
            Box::new(FileReleaseSource::new(index_path)),
            true,
        );
        assert!(session.check());
        let snapshot = session.wait();
        assert_eq!(snapshot.state, LauncherReleaseRunState::Done);
        assert_eq!(snapshot.installed_version, LAUNCHER_VERSION);
        assert_eq!(snapshot.available_version(), Some(newer.as_str()));
        assert_eq!(fixture.read(), target_before);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        assert!(!fixture.paths.downloads().exists());
        assert!(!fixture.paths.scratch().exists());
    }

    #[test]
    fn a_pending_update_before_the_rename_clears_without_replacing_the_current_image() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("recover-before", &old);
        let installer = fixture.installer(new.clone());
        let release_new = release("0.3.7", &new);
        let mut state = installer.load_state().unwrap();
        let backup = fixture.paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        state.pending = Some(PendingReplace {
            version: release_new.version.clone(),
            sha256: release_new.appimage.sha256.clone(),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        installer.save_state(&state).unwrap();
        let recovered = installer.recover().unwrap().unwrap();
        assert_eq!(recovered.version.as_deref(), Some("0.3.6"));
        assert!(recovered.pending.is_none());
        assert_eq!(fixture.read(), old);
        assert!(backup.is_file());
    }

    #[test]
    fn recovery_refuses_an_unknown_current_image_and_unsafe_backup_paths() {
        let old = image("old");
        let new = image("new");
        let newer = image("newer-0.4.0.12");
        let fixture = Fixture::new("recover-unknown", &old);
        let installer = fixture.installer(new.clone());
        let backup = fixture.paths.previous_dir().join("backup.AppImage");
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, &old).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: "0.3.7".into(),
            sha256: crate::updates::checksum::sha256_hex(&new),
            backup: backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::write(&fixture.executable, &newer).unwrap();
        installer.save_state(&state).unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), newer);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        assert_eq!(fs::read(&backup).unwrap(), old);
        let outside = fixture.root.0.join("outside-backup.AppImage");
        fs::write(&outside, &old).unwrap();
        let mut unsafe_state = state.clone();
        unsafe_state.pending = Some(PendingReplace {
            version: "0.3.7".into(),
            sha256: crate::updates::checksum::sha256_hex(&new),
            backup: outside.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: outside.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        let unsafe_bytes = serde_json::to_string_pretty(&unsafe_state).unwrap();
        fs::write(fixture.paths.state_file(), &unsafe_bytes).unwrap();
        fs::write(&fixture.executable, &old).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), old);
        assert_eq!(
            fs::read(fixture.paths.state_file()).unwrap(),
            unsafe_bytes.as_bytes()
        );
        assert_eq!(fs::read(&outside).unwrap(), old);
    }

    #[test]
    fn a_replaced_target_reports_new_version_and_supports_rollback_before_restart() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("replaced-version", &old);
        let installer = fixture.installer(new.clone());
        let release_new = release("0.3.7", &new);
        let outcome = installer
            .install(&release_new, granted(), &mut |_| DownloadControl::Continue)
            .unwrap();
        assert_eq!(outcome.version, "0.3.7");
        let state = installer.load_state().unwrap();
        assert_eq!(state.version.as_deref(), Some("0.3.7"));
        assert_eq!(
            state.executable.as_deref(),
            Some(normalized_absolute_path(&fixture.executable).as_path())
        );
        let plan = installer.plan().unwrap();
        assert_eq!(plan.installed_version, "0.3.7");
        assert_eq!(plan.previous_version.as_deref(), Some("0.3.6"));
        assert_eq!(plan.state, fixture.paths.state_file());
        let index_path = fixture.root.0.join("index.json");
        write_index(
            &index_path,
            vec![release_new.clone(), release("0.3.6", &old)],
        );
        let session_installer = fixture.installer(new.clone());
        let mut session = LauncherReleaseSession::new(
            session_installer,
            Box::new(FileReleaseSource::new(index_path)),
            true,
        );
        assert!(session.check());
        let snapshot = session.wait();
        assert_eq!(snapshot.installed_version, "0.3.7");
        assert!(snapshot.available_version().is_none());
        let rollback = installer.rollback(granted()).unwrap();
        assert_eq!(rollback.version, "0.3.6");
        assert_eq!(fixture.read(), old);
        let state = installer.load_state().unwrap();
        assert_eq!(state.version.as_deref(), Some("0.3.6"));
        assert!(state.previous.is_none());
    }

    #[test]
    fn recovery_requires_pending_backup_and_previous_path_to_agree() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("pending-mismatch", &old);
        let installer = fixture.installer(new.clone());
        let release_new = release("0.3.7", &new);
        let backup_a = fixture.paths.previous_dir().join("backup-a.AppImage");
        let backup_b = fixture.paths.previous_dir().join("backup-b.AppImage");
        fs::create_dir_all(backup_a.parent().unwrap()).unwrap();
        fs::write(&backup_a, &old).unwrap();
        fs::write(&backup_b, &old).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: release_new.version.clone(),
            sha256: release_new.appimage.sha256.clone(),
            backup: backup_a.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup_b.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::write(&fixture.executable, &new).unwrap();
        installer.save_state(&state).unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), new);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        let corrupt = PendingReplace {
            version: release_new.version.clone(),
            sha256: release_new.appimage.sha256.clone(),
            backup: backup_a.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: backup_a.clone(),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        };
        state.pending = Some(corrupt);
        installer.save_state(&state).unwrap();
        fs::write(&backup_a, b"not the old image").unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), new);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
    }

    #[cfg(unix)]
    #[test]
    fn recovery_rejects_symlinked_backup_and_previous_directory_paths() {
        use std::os::unix::fs::symlink;
        let old = image("old");
        let new = image("new");
        let release_new = release("0.3.7", &new);
        let fixture = Fixture::new("recover-symlink", &old);
        let installer = fixture.installer(new.clone());
        let previous_dir = fixture.paths.previous_dir();
        fs::create_dir_all(&previous_dir).unwrap();
        let outside = fixture.root.0.join("outside-old.AppImage");
        fs::write(&outside, &old).unwrap();
        let link_backup = previous_dir.join("backup-link.AppImage");
        symlink(&outside, &link_backup).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: release_new.version.clone(),
            sha256: release_new.appimage.sha256.clone(),
            backup: link_backup.clone(),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: link_backup,
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::write(&fixture.executable, &new).unwrap();
        installer.save_state(&state).unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), new);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        assert_eq!(fs::read(&outside).unwrap(), old);

        let fixture = Fixture::new("recover-symlink-dir", &old);
        let installer = fixture.installer(new.clone());
        let previous_dir = fixture.paths.previous_dir();
        let outside_dir = fixture.root.0.join("outside-previous");
        fs::create_dir_all(&outside_dir).unwrap();
        let outside_backup = outside_dir.join("backup.AppImage");
        fs::write(&outside_backup, &old).unwrap();
        symlink(&outside_dir, &previous_dir).unwrap();
        let mut state = installer.load_state().unwrap();
        state.pending = Some(PendingReplace {
            version: release_new.version,
            sha256: release_new.appimage.sha256,
            backup: previous_dir.join("backup.AppImage"),
            previous: InstalledImage {
                version: "0.3.6".into(),
                path: previous_dir.join("backup.AppImage"),
                sha256: crate::updates::checksum::sha256_hex(&old),
            },
        });
        fs::write(&fixture.executable, &new).unwrap();
        installer.save_state(&state).unwrap();
        let state_before = fs::read(fixture.paths.state_file()).unwrap();
        let error = installer.recover().unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), new);
        assert_eq!(fs::read(fixture.paths.state_file()).unwrap(), state_before);
        assert_eq!(fs::read(&outside_backup).unwrap(), old);
    }

    #[cfg(unix)]
    #[test]
    fn install_refuses_symlinked_or_colliding_backup_path_before_writing() {
        use std::os::unix::fs::symlink;
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("backup-collision-link", &old);
        let installer = fixture.installer(new.clone());
        let backup = installer.backup_path(&InstalledImage {
            version: "0.3.6".into(),
            path: fixture.executable.clone(),
            sha256: crate::updates::checksum::sha256_hex(&old),
        });
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        let outside = fixture.root.0.join("outside-backup-target");
        fs::write(&outside, b"keep me").unwrap();
        symlink(&outside, &backup).unwrap();
        let error = installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Refused(_)));
        assert_eq!(fixture.read(), old);
        assert_eq!(fs::read(&outside).unwrap(), b"keep me");
        assert!(installer.load_state().unwrap().pending.is_none());

        let fixture = Fixture::new("backup-collision-file", &old);
        let installer = fixture.installer(new.clone());
        let backup = installer.backup_path(&InstalledImage {
            version: "0.3.6".into(),
            path: fixture.executable.clone(),
            sha256: crate::updates::checksum::sha256_hex(&old),
        });
        fs::create_dir_all(backup.parent().unwrap()).unwrap();
        fs::write(&backup, b"collision").unwrap();
        let error = installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Refused(_)));
        assert_eq!(fixture.read(), old);
        assert_eq!(fs::read(&backup).unwrap(), b"collision");
        assert!(installer.load_state().unwrap().pending.is_none());
    }

    #[test]
    fn install_rechecks_staged_identity_after_verification() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("staged-identity", &old);
        let installer = LauncherInstaller::with_parts(
            fixture.paths.clone(),
            Box::new(FakeHttp::new(new.clone())),
            Box::new(MutateStagedVerifier {
                target: fixture.executable.clone(),
            }),
        );
        let error = installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), old);
        assert!(installer.load_state().unwrap().pending.is_none());
    }

    #[test]
    fn install_preserves_an_executor_changed_during_staging() {
        let old = image("old");
        let new = image("new");
        let replacement = b"owner replacement during staging".to_vec();
        let fixture = Fixture::new("target-change-staging", &old);
        let installer = LauncherInstaller::with_parts(
            fixture.paths.clone(),
            Box::new(FakeHttp::new(new.clone())),
            Box::new(TargetChangingVerifier {
                target: fixture.executable.clone(),
                replacement: replacement.clone(),
            }),
        );
        let error = installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), replacement);
        assert!(installer.load_state().unwrap().pending.is_none());
    }

    #[test]
    fn install_does_not_overwrite_an_executor_changed_during_verification_failure() {
        let old = image("old");
        let new = image("new");
        let replacement = b"owner replacement after rename".to_vec();
        let fixture = Fixture::new("target-change-failure", &old);
        let installer = LauncherInstaller::with_parts(
            fixture.paths.clone(),
            Box::new(FakeHttp::new(new.clone())),
            Box::new(PostRenameFailureVerifier {
                target: fixture.executable.clone(),
                replacement: replacement.clone(),
            }),
        );
        let error = installer
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), replacement);
        let raw: LauncherState =
            serde_json::from_str(&fs::read_to_string(fixture.paths.state_file()).unwrap()).unwrap();
        let pending = raw.pending.expect("pending transaction retained");
        assert_eq!(fs::read(&pending.backup).unwrap(), old);
        assert!(installer.paths().previous_dir().is_dir());
    }

    #[test]
    fn rollback_preserves_an_executor_changed_during_verification() {
        let old = image("old");
        let new = image("new");
        let fixture = Fixture::new("rollback-change", &old);
        fixture
            .installer(new.clone())
            .install(&release("0.3.7", &new), granted(), &mut |_| {
                DownloadControl::Continue
            })
            .unwrap();
        let replacement = b"owner replacement during rollback".to_vec();
        let installer = LauncherInstaller::with_parts(
            fixture.paths.clone(),
            Box::new(FakeHttp::new(new.clone())),
            Box::new(TargetChangingVerifier {
                target: fixture.executable.clone(),
                replacement: replacement.clone(),
            }),
        );
        let error = installer.rollback(granted()).unwrap_err();
        assert!(matches!(error, LauncherReleaseError::Verification(_)));
        assert_eq!(fixture.read(), replacement);
    }
}
