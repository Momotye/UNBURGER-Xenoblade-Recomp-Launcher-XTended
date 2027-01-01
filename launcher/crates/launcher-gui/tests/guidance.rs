// SPDX-License-Identifier: GPL-3.0-or-later
//! Guidance wording tests for Play, existing-install preview and the XC3 launch request.
//!
//! Every fixture lives in a fresh temporary directory and is removed by its drop guard. No worker
//! thread, process, socket or real installation is used.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use launcher_core::backend::{BackendId, LaunchRequest};
use launcher_core::runtime::BuildTarget;
use launcher_gui::app::{update, App};
use launcher_gui::message::Message;
use launcher_gui::model::{
    existing_install_heading, existing_install_next_step_label, existing_install_view,
    launch_request_lines, linux_native_play_guidance, play_frame_limit_guidance,
    ExistingInstallView, GameKind,
};
use launcher_gui::services::GuiServices;

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        static NEXT: AtomicU64 = AtomicU64::new(0);
        loop {
            let nanos = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos();
            let path = std::env::temp_dir().join(format!(
                "xc2-guidance-{}-{tag}-{nanos}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            match fs::create_dir(&path) {
                Ok(()) => return Self(path),
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(error) => panic!("could not create {}: {error}", path.display()),
            }
        }
    }

    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

#[test]
fn linux_native_play_guidance_covers_an_existing_native_executable() {
    let guidance = linux_native_play_guidance(true, BackendId::NativeLinux, true)
        .expect("Linux native with an existing executable shows guidance");
    assert_eq!(
        guidance,
        "Play uses the installed executable. After updating the launcher, select Start / resume in Setup to rebuild it if needed."
    );

    assert!(linux_native_play_guidance(true, BackendId::Proton, true).is_none());
    assert!(linux_native_play_guidance(false, BackendId::NativeWindows, true).is_none());
    assert!(linux_native_play_guidance(true, BackendId::NativeLinux, false).is_none());
}

#[test]
fn xc3_launch_request_separates_f1_frame_limit_from_legacy_fps() {
    let request = LaunchRequest {
        fps: Some(120),
        language: Some("Japanese".into()),
        launch_env: BTreeMap::from([("X".into(), "1".into())]),
        ..LaunchRequest::default()
    };
    let lines = launch_request_lines(GameKind::Xc3, &request);
    assert_eq!(
        lines[0],
        "Frame limit: F1 Display → Frame limit in controls.ini"
    );
    assert_eq!(
        lines[1],
        "Legacy [xc2] fps request (not used for the Xenoblade 3 frame limit): 120"
    );
    assert_eq!(lines[2], "Language request: Japanese");
    assert_eq!(lines[3], "launch.env entries: 1");

    let unset = LaunchRequest::default();
    assert_eq!(
        launch_request_lines(GameKind::Xc3, &unset)[1],
        "Legacy [xc2] fps request (not used for the Xenoblade 3 frame limit): 60/60 default"
    );
    for game in [GameKind::Xc1, GameKind::Xcx] {
        let lines = launch_request_lines(game, &request);
        assert_eq!(lines[0], "FPS request: 120");
        assert_eq!(lines[1], "Language request: Japanese");
        assert_eq!(lines[2], "launch.env entries: 1");
    }
}

#[test]
fn xb2_launch_request_and_play_guidance_show_one_native_f1_hint_only() {
    let request = LaunchRequest {
        fps: Some(165),
        language: Some("Japanese".into()),
        launch_env: BTreeMap::from([("X".into(), "1".into())]),
        ..LaunchRequest::default()
    };
    let lines = launch_request_lines(GameKind::Xc2, &request);
    assert_eq!(lines, ["Language request: Japanese"]);
    let joined = lines.join("\n");
    for forbidden in [
        "FPS request",
        "NXRT_",
        "165",
        "60",
        "[xc2]",
        "warning",
        "Warning",
        "Frame limit",
        "launch.env",
    ] {
        assert!(!joined.contains(forbidden), "{joined}");
    }

    let unset = LaunchRequest::default();
    assert_eq!(
        launch_request_lines(GameKind::Xc2, &unset),
        ["Language request: not set"]
    );
    assert_eq!(
        play_frame_limit_guidance(GameKind::Xc2, BackendId::NativeLinux),
        Some("Frame limit: F1 > Display > Frame limit")
    );
    assert_eq!(
        play_frame_limit_guidance(GameKind::Xc2, BackendId::NativeWindows),
        Some("Frame limit: F1 > Display > Frame limit")
    );
    assert_eq!(
        play_frame_limit_guidance(GameKind::Xc2, BackendId::Proton),
        None
    );
    for game in [GameKind::Xc3, GameKind::Xc1, GameKind::Xcx] {
        for backend in [
            BackendId::Proton,
            BackendId::NativeLinux,
            BackendId::NativeWindows,
        ] {
            assert_eq!(
                play_frame_limit_guidance(game, backend),
                None,
                "{} {backend:?}",
                game.label()
            );
        }
    }
}

#[test]
fn native_existing_install_preview_keeps_applicable_notes_without_windows_conclusions() {
    let root = TempDir::new("native-preview");
    fs::create_dir_all(root.path().join("build")).unwrap();
    fs::write(
        root.path().join("build/install-manifest.json"),
        b"{not json",
    )
    .unwrap();
    fs::create_dir_all(root.path().join("app")).unwrap();
    fs::write(root.path().join("app/.migrating"), b"{}").unwrap();

    let view = existing_install_view(root.path(), false, BuildTarget::LinuxGnu, GameKind::Xc2);
    assert!(view.available);
    assert!(view.native_runtime_unchecked);
    assert!(view.needs_migration);
    let joined = view.lines.join("\n");
    assert_eq!(
        joined.matches("install-manifest.json is invalid").count(),
        1
    );
    assert_eq!(joined.matches("migration was interrupted").count(), 1);
    assert!(!joined.contains("xc2_boot.exe"));
    assert!(!joined.contains("no recompile"));
    assert!(!joined.contains("done"));
    assert!(!joined.contains("Setup Start / resume"));
    assert_eq!(
        existing_install_heading(&view),
        "Existing installation found. Setup will check whether the installed runtime needs rebuilding."
    );
}

#[test]
fn native_preview_does_not_show_done_before_runtime_check() {
    let native = ExistingInstallView {
        available: true,
        importable_without_rebuild: true,
        next_step: "done",
        needs_migration: false,
        native_runtime_unchecked: true,
        verified_steps: Vec::new(),
        lines: Vec::new(),
    };
    assert_eq!(existing_install_next_step_label(&native), "runtime check");
    assert!(!existing_install_next_step_label(&native).contains("done"));

    let nonnative = ExistingInstallView {
        native_runtime_unchecked: false,
        ..native
    };
    assert_eq!(existing_install_next_step_label(&nonnative), "done");
    assert_eq!(
        existing_install_heading(&nonnative),
        "An existing install can be imported without recompiling; Start resumes at the missing step."
    );
}

#[test]
fn native_import_summary_and_acceptance_use_the_runtime_check_wording() {
    let root = TempDir::new("native-import");
    fs::create_dir_all(root.path().join("build")).unwrap();
    fs::create_dir_all(root.path().join("app/tools/setup")).unwrap();
    fs::write(
        root.path().join("build/install-manifest.json"),
        br#"{"lift":{"main":"h"}}"#,
    )
    .unwrap();
    fs::write(
        root.path().join("app/tools/setup/xc2_setup.py"),
        b"# fixture",
    )
    .unwrap();

    let mut services = GuiServices::headless(root.path().to_path_buf());
    services.preferred_backend = BackendId::NativeLinux;
    services.install_root_explicit = true;
    let mut app = App::new(services);
    app.apply_install_root(root.path().to_path_buf(), true, true)
        .expect("the fixture root is accepted");
    let summary = app
        .onboarding_import_summary
        .as_deref()
        .expect("import produces a summary");
    assert!(summary.contains("Existing installation found at"));
    assert!(summary.contains("Setup will check whether the installed runtime needs rebuilding"));
    assert!(!summary.contains("verified steps"));
    assert!(!summary.contains("Start / resume"));

    app.import_accepted = false;
    let _ = update(&mut app, Message::SetupImport);
    let status = app.status.as_ref().expect("import reports a status");
    assert_eq!(
        status.text,
        "Existing installation accepted. No file was moved or rewritten by the import."
    );
}
