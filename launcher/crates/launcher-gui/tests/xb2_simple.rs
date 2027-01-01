// SPDX-License-Identifier: GPL-3.0-or-later
//! Xenoblade 2 frame-limit UI wiring: the Graphics rows and Play guidance follow the selected
//! title and backend, and an older `launcher.json` toggle is ignored without being rewritten.
//!
//! Every fixture lives in a fresh temporary directory and is removed by its drop guard. No
//! worker thread, process, socket or real installation is used.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use launcher_core::backend::BackendId;
use launcher_core::config::install_config::{
    LauncherConfig, GAME_XB1DE, GAME_XB2, GAME_XB3, GAME_XBXDE,
};
use launcher_core::config::launch::request_from_files;
use launcher_core::config::writer::SettingsPaths;
use launcher_gui::app::{update, App};
use launcher_gui::message::Message;
use launcher_gui::model::{
    graphics_setting_ids, launch_request_lines, play_frame_limit_guidance, setting_def, GameKind,
    InstallState,
};
use launcher_gui::nav::Tab;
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
                "xc2-xb2-simple-{}-{tag}-{nanos}-{}",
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

fn config_with(path: &Path, records: &[(&str, &Path)]) {
    let mut config = LauncherConfig::default();
    for (game, root) in records {
        config.select(root, game, "", 1);
    }
    config.save(path).unwrap();
}

fn app_at(root: &Path, config: &Path, backend: BackendId) -> App {
    let mut services = GuiServices::headless(root.to_path_buf());
    services.preferred_backend = backend;
    services.install_root_explicit = true;
    services.install_state = InstallState::Ready(root.to_path_buf());
    services.launcher_config_path = config.to_path_buf();
    App::new(services)
}

fn build_play_and_graphics(app: &mut App) {
    for tab in [Tab::Play, Tab::Graphics] {
        app.tab = tab;
        let _ = launcher_gui::view::content(app, iced::Size::new(1200.0, 800.0));
        let _ = launcher_gui::view::content(app, iced::Size::new(800.0, 640.0));
    }
}

#[test]
fn xb2_frame_limit_ui_follows_the_selected_game() {
    let root = TempDir::new("switch");
    let config = root.path().join("xb2-simple-config.json");
    config_with(
        &config,
        &[
            (GAME_XB2, root.path()),
            (GAME_XB3, root.path()),
            (GAME_XB1DE, root.path()),
            (GAME_XBXDE, root.path()),
        ],
    );
    let mut app = app_at(root.path(), &config, BackendId::NativeLinux);
    assert_eq!(app.selected_game, GameKind::Xc2);
    assert_eq!(app.selected_backend, BackendId::NativeLinux);

    for game in [
        GameKind::Xc2,
        GameKind::Xc3,
        GameKind::Xc1,
        GameKind::Xcx,
        GameKind::Xc2,
    ] {
        let _ = update(&mut app, Message::GameSelected(game));
        assert_eq!(app.selected_game, game);
        if app.selected_backend != BackendId::NativeLinux {
            let _ = update(&mut app, Message::BackendSelected(BackendId::NativeLinux));
        }
        assert_eq!(app.selected_backend, BackendId::NativeLinux);

        let ids = graphics_setting_ids(app.selected_game);
        for id in ["settings.fps", "settings.vsync_cap"] {
            assert_eq!(
                ids.contains(&id),
                matches!(game, GameKind::Xc1 | GameKind::Xcx),
                "{} {id}",
                game.label()
            );
        }
        for id in ["settings.lock_render_size", "settings.ultrawide"] {
            assert_eq!(
                ids.contains(&id),
                game == GameKind::Xc2,
                "{} {id}",
                game.label()
            );
        }
        assert!(!ids.contains(&"settings.use_launcher_fps"));

        assert_eq!(
            play_frame_limit_guidance(app.selected_game, app.selected_backend).is_some(),
            game == GameKind::Xc2,
            "{}",
            game.label()
        );
        let lines = launch_request_lines(game, &app.request);
        match game {
            GameKind::Xc2 => {
                assert_eq!(lines.len(), 1, "{lines:?}");
                assert!(lines[0].starts_with("Language request:"), "{:?}", lines[0]);
                for forbidden in ["FPS request", "Frame limit", "launch.env"] {
                    assert!(!lines[0].contains(forbidden), "{}", lines[0]);
                }
            }
            GameKind::Xc3 => assert!(lines[0].contains("F1 Display")),
            GameKind::Xc1 | GameKind::Xcx => {
                assert!(lines[0].starts_with("FPS request:"));
                assert!(lines
                    .iter()
                    .any(|line| line.starts_with("launch.env entries:")));
            }
        }
        build_play_and_graphics(&mut app);
    }
    assert!(setting_def("settings.use_launcher_fps").is_none());
}

#[test]
fn xb2_proton_omits_the_f1_hint_but_keeps_graphics_rows_hidden() {
    let root = TempDir::new("proton");
    let config = root.path().join("xb2-simple-config.json");
    config_with(&config, &[(GAME_XB2, root.path())]);
    let mut app = app_at(root.path(), &config, BackendId::Proton);
    assert_eq!(app.selected_game, GameKind::Xc2);
    assert_eq!(app.selected_backend, BackendId::Proton);
    assert_eq!(
        play_frame_limit_guidance(app.selected_game, app.selected_backend),
        None
    );
    let ids = graphics_setting_ids(app.selected_game);
    for id in ["settings.fps", "settings.vsync_cap"] {
        assert!(!ids.contains(&id), "{id}");
    }
    let lines = launch_request_lines(GameKind::Xc2, &app.request);
    assert_eq!(lines.len(), 1, "{lines:?}");
    assert!(lines[0].starts_with("Language request:"));
    assert!(!lines[0].contains("Frame limit"));
    build_play_and_graphics(&mut app);
}

#[test]
fn old_launcher_json_toggle_is_ignored_and_left_unchanged() {
    let root = TempDir::new("launcher-json");
    let launcher_json = b"{\n  \"use_launcher_fps\": true,\n  \"keep\": 7\n}\n";
    let nxrt_ini = b"# keep\n[xc2]\nfps = 120\n; keep\n";
    fs::write(root.path().join("launcher.json"), launcher_json).unwrap();
    fs::write(root.path().join("nxrt.ini"), nxrt_ini).unwrap();
    fs::write(
        root.path().join("launch.env"),
        "NXRT_XC2_FPS=165\nNXRT_NVN_PRESENT_INTERVAL_HZ=120\nNXRT_MEMORY_LIMIT_GB=8\n",
    )
    .unwrap();
    let paths = SettingsPaths::from_install_root(root.path());
    let request = request_from_files(&paths).unwrap();
    assert_eq!(request.fps, Some(120));
    assert_eq!(
        request.launch_env.get("NXRT_XC2_FPS").map(String::as_str),
        Some("165")
    );
    assert_eq!(fs::read(&paths.launcher_json).unwrap(), launcher_json);
    assert_eq!(fs::read(&paths.nxrt_ini).unwrap(), nxrt_ini);

    let config = root.path().join("xb2-simple-config.json");
    config_with(&config, &[(GAME_XB2, root.path()), (GAME_XB3, root.path())]);
    let mut app = app_at(root.path(), &config, BackendId::NativeLinux);
    assert_eq!(app.selected_game, GameKind::Xc2);
    assert_eq!(app.selected_backend, BackendId::NativeLinux);
    assert!(app.settings.snapshot.launcher_exists);
    assert_eq!(
        app.settings.snapshot.value("settings.use_launcher_fps"),
        None
    );
    assert_eq!(
        app.settings.snapshot.raw_value("settings.use_launcher_fps"),
        None
    );
    assert_eq!(
        fs::read(&paths.launcher_json).unwrap(),
        launcher_json,
        "opening the launcher leaves launcher.json byte-identical"
    );
    assert_eq!(
        fs::read(&paths.nxrt_ini).unwrap(),
        nxrt_ini,
        "opening the launcher does not rewrite nxrt.ini"
    );
    assert_eq!(
        play_frame_limit_guidance(app.selected_game, app.selected_backend),
        Some("Frame limit: F1 > Display > Frame limit")
    );
    build_play_and_graphics(&mut app);

    let _ = update(&mut app, Message::GameSelected(GameKind::Xc3));
    assert_eq!(app.selected_game, GameKind::Xc3);
    assert_eq!(
        play_frame_limit_guidance(app.selected_game, app.selected_backend),
        None
    );
    build_play_and_graphics(&mut app);
    let _ = update(&mut app, Message::GameSelected(GameKind::Xc2));
    assert_eq!(app.selected_game, GameKind::Xc2);
    assert_eq!(
        play_frame_limit_guidance(app.selected_game, app.selected_backend),
        Some("Frame limit: F1 > Display > Frame limit")
    );
    build_play_and_graphics(&mut app);

    assert_eq!(
        fs::read(&paths.launcher_json).unwrap(),
        launcher_json,
        "switching games leaves launcher.json byte-identical"
    );
}
