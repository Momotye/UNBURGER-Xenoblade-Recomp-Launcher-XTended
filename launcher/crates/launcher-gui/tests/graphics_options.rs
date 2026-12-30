// SPDX-License-Identifier: GPL-3.0-or-later
//! Graphics option coverage for the Xenoblade 3 scene-scaling and shader-fix switches.
//!
//! Every fixture lives in a fresh temporary directory and is removed by its drop guard. No worker
//! thread, process, socket or real installation is used.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use launcher_core::config::model::{SettingFile, SettingKind};
use launcher_core::config::writer::{SettingEdit, SettingsPaths};
use launcher_gui::app::{update, App};
use launcher_gui::message::Message;
use launcher_gui::model::{
    graphics_setting_ids, in_game_feature_setting_ids, setting_def, setting_matches_query,
    xb3_controls_switch_reason, xb3_graphics_save_rejection, GameKind, InstallState, StatusLevel,
};
use launcher_gui::services::GuiServices;

const XB3_OPTIONS: [(&str, SettingFile, &str, &str, &str); 4] = [
    (
        "settings.xb3_ao_grid_fix",
        SettingFile::NxrtIni,
        "nvn",
        "xb3_ao_grid_fix",
        "Fix ambient occlusion grid",
    ),
    (
        "settings.xb3_shadow_edge_fix",
        SettingFile::NxrtIni,
        "nvn",
        "xb3_shadow_edge_fix",
        "Fix jagged shadow edges",
    ),
    (
        "settings.render_above_1080p",
        SettingFile::ControlsIni,
        "display",
        "render_above_1080p",
        "Render above 1080p",
    ),
    (
        "settings.pin_scene_quality",
        SettingFile::ControlsIni,
        "display",
        "pin_scene_quality",
        "Pin scene quality",
    ),
];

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
                "xc2-graphics-options-{}-{tag}-{nanos}-{}",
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

fn app_for(root: &Path, game: GameKind) -> App {
    let mut services = GuiServices::headless(root.to_path_buf());
    services.install_root_explicit = true;
    services.install_state = InstallState::Ready(root.to_path_buf());
    services.selected_game = game;
    App::new(services)
}

fn sync_launch_env(app: &mut App, root: &Path) {
    let paths = SettingsPaths::from_install_root(root);
    app.request.launch_env = launcher_core::config::launch::request_from_files(&paths)
        .expect("fixture launch.env is readable")
        .launch_env;
}

#[test]
fn xb3_graphics_options_are_title_scoped_and_searchable() {
    let xc3 = graphics_setting_ids(GameKind::Xc3);
    for (id, file, section, key, name) in XB3_OPTIONS {
        assert!(xc3.contains(&id), "XB3 Graphics is missing {id}");
        assert_eq!(
            xc3.iter().filter(|candidate| **candidate == id).count(),
            1,
            "{id} is listed more than once"
        );
        let def = setting_def(id).expect("every listed row has a definition");
        assert_eq!(def.file, file, "{id}");
        assert_eq!(def.section, section, "{id}");
        assert_eq!(def.key, key, "{id}");
        assert_eq!(def.name, name, "{id}");
        assert_eq!(def.kind, SettingKind::Toggle, "{id}");
        assert_eq!(def.default, "0", "{id} must default off");
        assert!(!def.toggle_checked(def.default), "{id}");
        assert!(def.restart_required, "{id}");
        assert_eq!(def.restart_scope, Some("game"), "{id}");
        assert!(!def.rebuild_required, "{id}");

        for query in [id, name, key] {
            assert!(
                setting_matches_query(id, query),
                "{id} is not searchable by {query:?}"
            );
            let matched: Vec<&str> = xc3
                .iter()
                .copied()
                .filter(|candidate| setting_matches_query(candidate, query))
                .collect();
            assert!(matched.contains(&id), "{query:?} filtered out {id}");
        }
    }

    let ao = setting_def("settings.xb3_ao_grid_fix").unwrap().tooltip;
    assert!(ao.contains("faint checkerboard"));
    assert!(ao.contains("ambient occlusion"));
    assert!(ao.contains("floor"));
    assert!(ao.contains("flat surfaces"));
    assert!(ao.contains("after scaling"));
    assert!(ao.contains("next game start"));
    assert!(!ao.contains("more"));

    let shadow = setting_def("settings.xb3_shadow_edge_fix").unwrap().tooltip;
    assert!(shadow.contains("single-pixel gaps"));
    assert!(shadow.contains("shadow outlines"));
    assert!(shadow.contains("next game start"));

    let render = setting_def("settings.render_above_1080p").unwrap().tooltip;
    assert!(render.contains("Output resolution"));
    assert!(render.contains("1440p"));
    assert!(render.contains("4K"));
    assert!(render.contains("restart the game"));
    assert!(render.contains("F1 > Graphics > Render resolution"));
    assert!(render.contains("above 1080p"));
    assert!(render.contains("Console mode"));
    assert!(render.contains("lower FPS"));
    assert!(!render.contains("Host-renders"));
    assert!(!render.contains("fixed scene"));
    assert!(!render.contains("["));

    let pin = setting_def("settings.pin_scene_quality").unwrap().tooltip;
    assert!(pin.contains("scene detail"));
    assert!(pin.contains("shadow quality"));
    assert!(pin.contains("does not change resolution"));
    assert!(pin.contains("lower FPS"));
    assert!(pin.contains("next game start"));
    assert!(pin.contains("supported Xenoblade 3 build"));
    assert!(pin.contains("compatibility check"));
    assert!(pin.contains("normal scene quality"));
    assert!(!pin.contains("hook"));
    assert!(!pin.contains("restart"));
    assert!(!pin.contains("["));

    for (id, query) in [
        ("settings.xb3_ao_grid_fix", "checkerboard"),
        ("settings.xb3_ao_grid_fix", "flat surfaces"),
        ("settings.xb3_shadow_edge_fix", "shadow outlines"),
        ("settings.render_above_1080p", "1440p"),
        ("settings.render_above_1080p", "Console mode"),
        ("settings.pin_scene_quality", "scene detail"),
    ] {
        assert!(
            setting_matches_query(id, query),
            "{id} is not searchable by {query:?}"
        );
    }

    for game in [GameKind::Xc2, GameKind::Xc1, GameKind::Xcx] {
        let ids = graphics_setting_ids(game);
        let in_game = in_game_feature_setting_ids(game);
        for (id, _, _, key, _) in XB3_OPTIONS {
            assert!(!ids.contains(&id), "{} lists {id}", game.label());
            assert!(
                !in_game.contains(&id),
                "{} features list {id}",
                game.label()
            );
            let searched: Vec<&str> = ids
                .iter()
                .copied()
                .filter(|candidate| setting_matches_query(candidate, key))
                .collect();
            assert!(
                searched.is_empty(),
                "{} search exposes {id}: {searched:?}",
                game.label()
            );
        }
    }
    for game in GameKind::ALL {
        let in_game = in_game_feature_setting_ids(game);
        for (id, _, _, _, _) in XB3_OPTIONS {
            assert!(
                !in_game.contains(&id),
                "{} features list {id}",
                game.label()
            );
        }
    }
}

#[test]
fn xc3_graphics_save_round_trips_with_default_controls_file() {
    let dir = TempDir::new("xc3-save");
    let root = dir.path();
    fs::write(
        root.join("nxrt.ini"),
        "# keep\n[nvn]\nmirror_capture = off ; keep\n[play]\ncontrols = ./controls.ini\n",
    )
    .unwrap();
    fs::write(
        root.join("controls.ini"),
        "# bindings\n[display]\nvsync = 1\nfps_limit = auto ; keep\n\n[mouse]\nstick_scale = 1.0\n",
    )
    .unwrap();
    fs::write(
        root.join("other-controls.ini"),
        "[display]\nrender_above_1080p = 0\n",
    )
    .unwrap();

    let mut app = app_for(root, GameKind::Xc3);
    assert_eq!(app.selected_game, GameKind::Xc3);
    assert_eq!(
        xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None),
        None
    );
    for (id, _, _, _, _) in XB3_OPTIONS {
        assert_eq!(app.settings.draft(id), "0", "{id}");
    }
    assert!(!app.settings.is_dirty());

    for (id, _, _, _, _) in XB3_OPTIONS {
        let _ = update(&mut app, Message::SettingChanged(id.into(), "1".into()));
    }
    assert!(app.settings.is_dirty());
    let _ = update(&mut app, Message::SettingsSave);
    assert!(app.settings.error.is_none(), "{:?}", app.settings.error);
    assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Info);
    assert!(!app.settings.is_dirty());
    for (id, _, _, _, _) in XB3_OPTIONS {
        assert_eq!(app.settings.draft(id), "1", "{id}");
        assert_eq!(
            app.settings.snapshot.value(id),
            Some("1"),
            "{id} did not reload"
        );
    }

    let nxrt = fs::read_to_string(root.join("nxrt.ini")).unwrap();
    assert!(nxrt.starts_with("# keep\n[nvn]\nmirror_capture = off ; keep\n"));
    assert!(nxrt.contains("xb3_ao_grid_fix = 1\n"));
    assert!(nxrt.contains("xb3_shadow_edge_fix = 1\n"));
    assert!(nxrt.contains("[play]\ncontrols = ./controls.ini\n"));
    assert!(!nxrt.contains("render_above_1080p"));
    assert!(!nxrt.contains("pin_scene_quality"));

    let controls = fs::read_to_string(root.join("controls.ini")).unwrap();
    assert!(controls.starts_with("# bindings\n[display]\nvsync = 1\nfps_limit = auto ; keep\n"));
    assert!(controls.contains("render_above_1080p = 1\n"));
    assert!(controls.contains("pin_scene_quality = 1\n"));
    assert!(controls.contains("[mouse]\nstick_scale = 1.0\n"));
    assert!(!controls.contains("xb3_ao_grid_fix"));
    assert!(!controls.contains("xb3_shadow_edge_fix"));
    assert_eq!(
        fs::read_to_string(root.join("other-controls.ini")).unwrap(),
        "[display]\nrender_above_1080p = 0\n"
    );
}

#[test]
fn xc3_graphics_controls_missing_disables_and_writes_nothing() {
    let dir = TempDir::new("xc3-missing-controls");
    let root = dir.path();
    let mut app = app_for(root, GameKind::Xc3);
    assert!(!app.settings.controls_enabled());
    let reason = xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None)
        .expect("missing controls is disabled");
    assert!(reason.contains("controls.ini"));
    assert!(reason.contains("F1"));
    for (id, file, _, _, _) in XB3_OPTIONS {
        if file == SettingFile::ControlsIni {
            assert_eq!(app.settings.draft(id), "0", "{id}");
        }
    }

    let _ = update(
        &mut app,
        Message::SettingChanged("settings.render_above_1080p".into(), "1".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Error);
    let error = app.settings.error.as_deref().unwrap_or_default();
    assert!(error.contains("controls.ini does not exist yet"));
    assert!(error.contains("F1"));
    assert!(!root.join("controls.ini").exists());
    assert!(!root.join("nxrt.ini").exists());
    assert!(app.settings.is_dirty());

    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    app.settings.reload(&SettingsPaths::from_install_root(root));
    assert!(app.settings.controls_enabled());
    assert_eq!(
        xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None),
        None
    );
    let _ = update(
        &mut app,
        Message::SettingChanged("settings.pin_scene_quality".into(), "1".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert!(app.settings.error.is_none(), "{:?}", app.settings.error);
    assert!(
        !root.join("nxrt.ini").exists(),
        "a controls-only save must not create nxrt.ini"
    );
    assert_eq!(
        fs::read_to_string(root.join("controls.ini")).unwrap(),
        "[display]\nvsync = 1\npin_scene_quality = 1\n"
    );
}

#[test]
fn xc3_graphics_custom_controls_path_disables_and_rejects_switches() {
    let dir = TempDir::new("xc3-custom-controls");
    let root = dir.path();
    fs::write(
        root.join("nxrt.ini"),
        "[play]\ncontrols = chosen-controls.ini\n",
    )
    .unwrap();
    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    fs::write(
        root.join("chosen-controls.ini"),
        "[display]\nrender_above_1080p = 0\n",
    )
    .unwrap();
    let nxrt_before = fs::read(root.join("nxrt.ini")).unwrap();
    let controls_before = fs::read(root.join("controls.ini")).unwrap();
    let chosen_before = fs::read(root.join("chosen-controls.ini")).unwrap();

    let mut app = app_for(root, GameKind::Xc3);
    let reason = xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None)
        .expect("custom selection is disabled");
    assert!(reason.contains("custom path"));
    assert!(reason.contains("F1"));

    for id in ["settings.render_above_1080p", "settings.pin_scene_quality"] {
        app.settings.reload(&SettingsPaths::from_install_root(root));
        let _ = update(&mut app, Message::SettingChanged(id.into(), "1".into()));
        let _ = update(&mut app, Message::SettingsSave);
        assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Error);
        let error = app.settings.error.as_deref().unwrap_or_default();
        assert!(error.contains("custom path"));
        assert!(error.contains("F1"));
        assert_eq!(fs::read(root.join("nxrt.ini")).unwrap(), nxrt_before);
        assert_eq!(
            fs::read(root.join("controls.ini")).unwrap(),
            controls_before
        );
        assert_eq!(
            fs::read(root.join("chosen-controls.ini")).unwrap(),
            chosen_before
        );
    }

    // Existing HDR behavior and unrelated nxrt saves are unchanged under a custom selection.
    app.settings.reload(&SettingsPaths::from_install_root(root));
    let _ = update(
        &mut app,
        Message::SettingChanged("settings.hdr_mode".into(), "on".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert!(app.settings.error.is_none(), "{:?}", app.settings.error);
    assert!(fs::read_to_string(root.join("controls.ini"))
        .unwrap()
        .contains("[hdr]\nmode = on\n"));
    assert_eq!(
        fs::read(root.join("chosen-controls.ini")).unwrap(),
        chosen_before
    );

    let _ = update(
        &mut app,
        Message::SettingChanged("settings.xb3_ao_grid_fix".into(), "1".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert!(app.settings.error.is_none(), "{:?}", app.settings.error);
    let nxrt = fs::read_to_string(root.join("nxrt.ini")).unwrap();
    assert!(nxrt.contains("xb3_ao_grid_fix = 1"));
    assert!(nxrt.contains("[play]\ncontrols = chosen-controls.ini\n"));
    assert!(!nxrt.contains("render_above_1080p"));
    assert!(!nxrt.contains("pin_scene_quality"));
    assert_eq!(
        fs::read(root.join("chosen-controls.ini")).unwrap(),
        chosen_before
    );
}

#[test]
fn xc3_graphics_pending_custom_controls_edit_blocks_switches_transactionally() {
    let dir = TempDir::new("xc3-pending-custom");
    let root = dir.path();
    fs::write(root.join("nxrt.ini"), "[play]\ncontrols = controls.ini\n").unwrap();
    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    let nxrt_before = fs::read(root.join("nxrt.ini")).unwrap();
    let controls_before = fs::read(root.join("controls.ini")).unwrap();
    let mut app = app_for(root, GameKind::Xc3);
    assert_eq!(
        xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None),
        None
    );

    let _ = update(
        &mut app,
        Message::SettingChanged("settings.controls".into(), "custom-pending.ini".into()),
    );
    let _ = update(
        &mut app,
        Message::SettingChanged("settings.render_above_1080p".into(), "1".into()),
    );
    let reason = xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None)
        .expect("pending custom path disables");
    assert!(reason.contains("custom path"));
    let _ = update(&mut app, Message::SettingsSave);
    assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Error);
    let error = app.settings.error.as_deref().unwrap_or_default();
    assert!(error.contains("custom path"));
    assert!(error.contains("F1"));
    assert_eq!(fs::read(root.join("nxrt.ini")).unwrap(), nxrt_before);
    assert_eq!(
        fs::read(root.join("controls.ini")).unwrap(),
        controls_before
    );
    assert!(!root.join("custom-pending.ini").exists());
    assert!(app.settings.is_dirty());

    // A non-standard on-disk selection stays rejected even when the draft resets to default.
    let custom_dir = TempDir::new("xc3-custom-reset");
    let custom_root = custom_dir.path();
    fs::write(
        custom_root.join("nxrt.ini"),
        "[play]\ncontrols = custom-on-disk.ini\n",
    )
    .unwrap();
    fs::write(custom_root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    fs::write(
        custom_root.join("custom-on-disk.ini"),
        "[display]\nvsync = 0\n",
    )
    .unwrap();
    let custom_nxrt_before = fs::read(custom_root.join("nxrt.ini")).unwrap();
    let custom_controls_before = fs::read(custom_root.join("controls.ini")).unwrap();
    let custom_file_before = fs::read(custom_root.join("custom-on-disk.ini")).unwrap();
    let mut custom_app = app_for(custom_root, GameKind::Xc3);
    let _ = update(
        &mut custom_app,
        Message::SettingChanged("settings.controls".into(), "controls.ini".into()),
    );
    let _ = update(
        &mut custom_app,
        Message::SettingChanged("settings.pin_scene_quality".into(), "1".into()),
    );
    let _ = update(&mut custom_app, Message::SettingsSave);
    assert_eq!(
        custom_app.status.as_ref().unwrap().level,
        StatusLevel::Error
    );
    assert!(custom_app
        .settings
        .error
        .as_deref()
        .unwrap_or_default()
        .contains("F1"));
    assert_eq!(
        fs::read(custom_root.join("nxrt.ini")).unwrap(),
        custom_nxrt_before
    );
    assert_eq!(
        fs::read(custom_root.join("controls.ini")).unwrap(),
        custom_controls_before
    );
    assert_eq!(
        fs::read(custom_root.join("custom-on-disk.ini")).unwrap(),
        custom_file_before
    );
}

#[test]
fn xc3_graphics_custom_launch_env_disables_before_missing_and_rejects() {
    let dir = TempDir::new("xc3-custom-env-missing");
    let root = dir.path();
    fs::write(
        root.join("launch.env"),
        "NXRT_PLAY_CONTROLS = custom-env.ini\n",
    )
    .unwrap();
    let launch_before = fs::read(root.join("launch.env")).unwrap();
    let mut app = app_for(root, GameKind::Xc3);
    sync_launch_env(&mut app, root);
    assert_eq!(
        app.request
            .launch_env
            .get("NXRT_PLAY_CONTROLS")
            .map(String::as_str),
        Some("custom-env.ini")
    );
    let reason = xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None)
        .expect("launch.env override disables controls switches");
    assert!(reason.contains("custom path"));
    assert!(reason.contains("environment override"));
    assert!(reason.contains("F1 > Display"));
    assert!(!reason.contains("does not exist yet"));

    let _ = update(
        &mut app,
        Message::SettingChanged("settings.render_above_1080p".into(), "1".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Error);
    let error = app.settings.error.as_deref().unwrap_or_default();
    assert!(error.contains("custom path"));
    assert!(error.contains("F1 > Display"));
    assert!(!error.contains("does not exist yet"));
    assert!(!root.join("controls.ini").exists());
    assert!(!root.join("nxrt.ini").exists());
    assert!(!root.join("custom-env.ini").exists());
    assert_eq!(fs::read(root.join("launch.env")).unwrap(), launch_before);

    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    fs::write(
        root.join("custom-env.ini"),
        "[display]\nrender_above_1080p = 0\n",
    )
    .unwrap();
    let controls_before = fs::read(root.join("controls.ini")).unwrap();
    let custom_before = fs::read(root.join("custom-env.ini")).unwrap();
    app.settings.reload(&SettingsPaths::from_install_root(root));
    let _ = update(
        &mut app,
        Message::SettingChanged("settings.pin_scene_quality".into(), "1".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Error);
    assert!(app
        .settings
        .error
        .as_deref()
        .unwrap_or_default()
        .contains("custom path"));
    assert_eq!(
        fs::read(root.join("controls.ini")).unwrap(),
        controls_before
    );
    assert_eq!(
        fs::read(root.join("custom-env.ini")).unwrap(),
        custom_before
    );
    assert_eq!(fs::read(root.join("launch.env")).unwrap(), launch_before);
    assert!(!root.join("nxrt.ini").exists());
}

#[test]
fn xc3_graphics_standard_launch_env_overrides_custom_ini_selection() {
    let dir = TempDir::new("xc3-standard-env");
    let root = dir.path();
    fs::write(root.join("nxrt.ini"), "[play]\ncontrols = custom-ini.ini\n").unwrap();
    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    fs::write(root.join("custom-ini.ini"), "[display]\nvsync = 0\n").unwrap();
    fs::write(
        root.join("launch.env"),
        "NXRT_PLAY_CONTROLS = ./controls.ini\n",
    )
    .unwrap();
    let nxrt_before = fs::read(root.join("nxrt.ini")).unwrap();
    let custom_before = fs::read(root.join("custom-ini.ini")).unwrap();
    let launch_before = fs::read(root.join("launch.env")).unwrap();

    let mut app = app_for(root, GameKind::Xc3);
    sync_launch_env(&mut app, root);
    assert_eq!(
        xb3_controls_switch_reason(&app.settings, &app.request.launch_env, None),
        None
    );
    let _ = update(
        &mut app,
        Message::SettingChanged("settings.render_above_1080p".into(), "1".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert!(app.settings.error.is_none(), "{:?}", app.settings.error);
    assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Info);
    assert!(fs::read_to_string(root.join("controls.ini"))
        .unwrap()
        .contains("render_above_1080p = 1"));
    assert_eq!(fs::read(root.join("nxrt.ini")).unwrap(), nxrt_before);
    assert_eq!(
        fs::read(root.join("custom-ini.ini")).unwrap(),
        custom_before
    );
    assert_eq!(fs::read(root.join("launch.env")).unwrap(), launch_before);
}

#[test]
fn xc3_graphics_process_controls_override_uses_safe_helper_without_global_env() {
    let dir = TempDir::new("xc3-process-env");
    let root = dir.path();
    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    let app = app_for(root, GameKind::Xc3);
    let empty = BTreeMap::new();

    let reason = xb3_controls_switch_reason(&app.settings, &empty, Some("custom-process.ini"))
        .expect("process override disables controls switches");
    assert!(reason.contains("custom path"));
    assert!(reason.contains("environment override"));
    assert!(reason.contains("F1 > Display"));
    assert_eq!(
        xb3_controls_switch_reason(&app.settings, &empty, Some("./controls.ini")),
        None
    );

    let edits = [SettingEdit::new("settings.render_above_1080p", "1")];
    let rejected = xb3_graphics_save_rejection(
        GameKind::Xc3,
        &app.settings,
        &empty,
        Some("custom-process.ini"),
        &edits,
    )
    .expect("process override rejects the save");
    assert!(rejected.contains("custom path"));
    assert!(rejected.contains("F1 > Display"));
    assert!(xb3_graphics_save_rejection(
        GameKind::Xc3,
        &app.settings,
        &empty,
        Some("controls.ini"),
        &edits
    )
    .is_none());

    let launch_env = BTreeMap::from([(
        "NXRT_PLAY_CONTROLS".to_string(),
        "custom-launch.ini".to_string(),
    )]);
    let launch_reason =
        xb3_controls_switch_reason(&app.settings, &launch_env, Some("controls.ini"))
            .expect("launch.env overrides the process environment");
    assert!(launch_reason.contains("custom path"));
}

#[test]
fn other_title_graphics_save_does_not_write_xb3_keys() {
    let dir = TempDir::new("xc2-save");
    let root = dir.path();
    fs::write(root.join("nxrt.ini"), "[nvn]\nmirror_capture = off\n").unwrap();
    fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
    let mut app = app_for(root, GameKind::Xc2);
    assert_eq!(app.selected_game, GameKind::Xc2);
    for (id, _, _, _, _) in XB3_OPTIONS {
        assert!(!graphics_setting_ids(app.selected_game).contains(&id));
    }
    let _ = update(
        &mut app,
        Message::SettingChanged("settings.prep_mode".into(), "smooth".into()),
    );
    let _ = update(&mut app, Message::SettingsSave);
    assert!(app.settings.error.is_none(), "{:?}", app.settings.error);
    let nxrt = fs::read_to_string(root.join("nxrt.ini")).unwrap();
    assert!(nxrt.contains("prep_mode = smooth"));
    assert!(nxrt.contains("mirror_capture = off"));
    for (_, _, _, key, _) in XB3_OPTIONS {
        assert!(!nxrt.contains(key), "{key} entered XB2's nxrt.ini");
    }
    assert_eq!(
        fs::read_to_string(root.join("controls.ini")).unwrap(),
        "[display]\nvsync = 1\n"
    );
}

#[test]
fn other_title_manual_xb3_edits_are_rejected_without_writes() {
    for game in [GameKind::Xc2, GameKind::Xc1, GameKind::Xcx] {
        let dir = TempDir::new("other-title-guard");
        let root = dir.path();
        fs::write(root.join("nxrt.ini"), "[nvn]\nmirror_capture = off\n").unwrap();
        fs::write(root.join("controls.ini"), "[display]\nvsync = 1\n").unwrap();
        let nxrt_before = fs::read(root.join("nxrt.ini")).unwrap();
        let controls_before = fs::read(root.join("controls.ini")).unwrap();
        let mut app = app_for(root, game);
        for (id, _, _, _, _) in XB3_OPTIONS {
            let _ = update(&mut app, Message::SettingChanged(id.into(), "1".into()));
        }
        let _ = update(&mut app, Message::SettingsSave);
        assert_eq!(app.status.as_ref().unwrap().level, StatusLevel::Error);
        assert!(app
            .settings
            .error
            .as_deref()
            .unwrap_or_default()
            .contains("Xenoblade 3"));
        assert_eq!(fs::read(root.join("nxrt.ini")).unwrap(), nxrt_before);
        assert_eq!(
            fs::read(root.join("controls.ini")).unwrap(),
            controls_before
        );
        assert!(app.settings.is_dirty());
    }
}
