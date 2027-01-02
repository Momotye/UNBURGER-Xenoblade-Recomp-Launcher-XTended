// SPDX-License-Identifier: GPL-3.0-or-later
//! Byte-for-byte parity between the launcher's Rust manifest writers and the shared Python
//! writer used by all four native build scripts.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use launcher_core::setup::native_artifacts::{lift_inputs_hash, MODULES};
use launcher_core::setup::native_build::{
    native_cpu_variant_for_request, write_native_manifest_after_build_in, write_native_manifest_in,
    NativeManifestOutcome, NATIVE_CPU_VARIANT_ENV,
};
use launcher_core::setup::xb1::{
    write_xb1_native_manifest_after_build_in, write_xb1_native_manifest_in,
};
use launcher_core::setup::xb3::{
    write_xb3_native_manifest_after_build_in, write_xb3_native_manifest_in,
};
use launcher_core::setup::xcx::{
    write_xcx_native_manifest_after_build_in, write_xcx_native_manifest_in, xcx_lift_inputs,
};

const MODULES_4: [&str; 4] = ["rtld", "main", "subsdk0", "sdk"];

static ENV_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

struct TempDir(PathBuf);

impl TempDir {
    fn new(tag: &str) -> Self {
        let path = std::env::temp_dir().join(format!(
            "xc2-manifest-parity-{}-{tag}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = fs::remove_dir_all(&path);
        fs::create_dir_all(&path).unwrap();
        Self(path)
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn write(path: &Path, bytes: &[u8]) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).unwrap();
    }
    fs::write(path, bytes).unwrap();
}

fn elf_with_build_id(build_id: &[u8]) -> Vec<u8> {
    let note_namesz: u32 = 4;
    let note_descsz = build_id.len() as u32;
    let note_len = 12 + note_namesz as usize + note_descsz as usize;
    let note_offset = 64_usize;
    let sh_offset = note_offset + note_len;
    let mut data = vec![0_u8; sh_offset + 64];
    data[..4].copy_from_slice(b"\x7fELF");
    data[4] = 2;
    data[5] = 1;
    data[6] = 1;
    data[16..18].copy_from_slice(&2_u16.to_le_bytes());
    data[18..20].copy_from_slice(&62_u16.to_le_bytes());
    data[20..24].copy_from_slice(&1_u32.to_le_bytes());
    data[40..48].copy_from_slice(&(sh_offset as u64).to_le_bytes());
    data[52..54].copy_from_slice(&64_u16.to_le_bytes());
    data[58..60].copy_from_slice(&64_u16.to_le_bytes());
    data[60..62].copy_from_slice(&1_u16.to_le_bytes());
    let pos = note_offset;
    data[pos..pos + 4].copy_from_slice(&note_namesz.to_le_bytes());
    data[pos + 4..pos + 8].copy_from_slice(&note_descsz.to_le_bytes());
    data[pos + 8..pos + 12].copy_from_slice(&3_u32.to_le_bytes());
    data[pos + 12..pos + 16].copy_from_slice(b"GNU\0");
    let desc = pos + 12 + note_namesz as usize;
    data[desc..desc + build_id.len()].copy_from_slice(build_id);
    let sh = sh_offset;
    data[sh + 4..sh + 8].copy_from_slice(&7_u32.to_le_bytes());
    data[sh + 24..sh + 32].copy_from_slice(&(note_offset as u64).to_le_bytes());
    data[sh + 32..sh + 40].copy_from_slice(&(note_len as u64).to_le_bytes());
    data[sh + 40..sh + 48].copy_from_slice(&1_u64.to_le_bytes());
    data
}

fn fixture(title: &str, root: &Path) -> (PathBuf, PathBuf, PathBuf, PathBuf, PathBuf) {
    let rt = root.join("runtime-native");
    let upstream = root
        .join("upstream")
        .join(if title == "xc2ns2" { "xc2" } else { "xc3" });
    let install = root.join("install");
    let build = root.join("runtime-build");
    let exefs = install.join("build/exefs-patched");
    for path in [
        rt.join("src/runtime.cpp"),
        rt.join("include/nxrt/abi.h"),
        rt.join("recomp/include/nxrecomp/ctx.h"),
        rt.join("targets/shared/native_manifest_lib.py"),
    ] {
        write(&path, b"// shared runtime\n");
    }
    write(
        &rt.join("include/nxrt/abi.h"),
        b"constexpr uint32_t kAbiVersion = 3;\n",
    );
    write(
        &rt.join("recomp/include/nxrecomp/ctx.h"),
        b"#pragma once\n#define NXRECOMP_ABI_VERSION 3\n",
    );
    for archive in [
        "libnxrt_gfx.a",
        "libnxrt.a",
        "libnxrt_imgui.a",
        "libnxrt_volk.a",
        "libnxrt_tiling.a",
        "libnxrt_astc2bc7.a",
        "libnxrt_zstd.a",
        "_deps/sdl3-build/libSDL3.a",
    ] {
        write(&build.join(archive), archive.as_bytes());
    }
    for name in [
        "build_native_boot.sh",
        "msvc_int64_compat.h",
        "windows_shim/windows.h",
    ] {
        write(
            &rt.join("targets").join(title).join("native").join(name),
            b"// target\n",
        );
    }
    let game_dir = rt.join("games").join(title);
    write(&game_dir.join("fixture.txt"), b"game\n");
    write(&game_dir.join("xc3ns2_game.h"), b"// game\n");
    write(&game_dir.join("xc3ns2_play_defaults.h"), b"// play\n");
    write(&game_dir.join("xc1de_data.cpp"), b"// data\n");
    write(&game_dir.join("xc1de_core.cpp"), b"// core\n");
    write(&game_dir.join("xc1de_game.h"), b"// game\n");
    write(&game_dir.join("xc1de_play_defaults.h"), b"// play\n");
    write(&rt.join("targets/xc1de/native/xc1_boot.cpp"), b"// boot\n");
    write(
        &rt.join("targets/xcxns2/native/lift_native.py"),
        b"# lift\n",
    );
    if title == "xc2ns2" {
        write(
            &rt.join("targets/xc2ns2/native/boot_compat.cpp"),
            b"// compat\n",
        );
        for patch in [
            "xc2_boot-frame-rate.diff",
            "xc2_nav_overlay-ui-language.diff",
            "xc2_party_switch-frame-menu.diff",
        ] {
            write(
                &rt.join("targets/xc2ns2/native/patches").join(patch),
                b"diff\n",
            );
        }
        write(
            &rt.join("games/xc2ns2/xc2_frame_policy.h"),
            b"// frame policy\n",
        );
    }
    write(&upstream.join("src/xc2_stub.cpp"), b"// stub\n");
    write(&upstream.join("src/xc2_modules.h"), b"// modules\n");
    for name in [
        "xc2_boot.cpp",
        "x2_opus301.cpp",
        "x2_audio301.cpp",
        "xc2_nav_overlay.cpp",
        "xc2_nav_mesh.cpp",
        "xc2_party_overlay.cpp",
        "xc2_party_switch.cpp",
        "xc2_prompts.cpp",
        "xc2_game_state.cpp",
        "xc2_gfx_enhance.cpp",
        "xc2_toon_grad.cpp",
        "xc2_wardrobe.cpp",
        "voice/xc2_voice_db.cpp",
        "voice/xc2_voice_director.cpp",
        "voice/xc2_voice_hooks.cpp",
        "voice/xc2_voice_overlay.cpp",
        "voice/xc2_voice_renderer.cpp",
        "xc3_boot.cpp",
        "xc3_fixes.cpp",
    ] {
        write(&upstream.join("src").join(name), b"// upstream\n");
    }
    write(
        &install.join("app/tools/python/Lib/site-packages/nxrecomp/program.py"),
        b"# lifter\n",
    );
    let modules: &[&str] = if title == "xcxns2" {
        &MODULES_4
    } else {
        &MODULES
    };
    let sites_root = install
        .join("app")
        .join(match title {
            "xc1de" => "xc1",
            "xc2ns2" => "xc2",
            "xc3ns2" => "xc3",
            _ => "xcx",
        })
        .join("sites");
    write(&sites_root.join("sites-main.txt"), b"main sites\n");
    for module in modules {
        write(&sites_root.join(format!("sites-{module}.txt")), b"site\n");
        write(&exefs.join(module), format!("module-{module}").as_bytes());
        write(
            &install.join("exefs").join(module),
            format!("module-{module}").as_bytes(),
        );
    }
    write(&exefs.join("m3_state.json"), br#"{"active":true}"#);
    let exe = install.join(match title {
        "xc1de" => "xc1_boot",
        "xc2ns2" => "xc2_boot",
        "xc3ns2" => "xc3_boot",
        _ => "xcx_boot",
    });
    write(&exe, &elf_with_build_id(b"parity-build-id"));
    (rt, upstream, install, build, exefs)
}

fn staged_python_fixture(
    root: &Path,
    title: &str,
) -> (PathBuf, PathBuf, PathBuf, PathBuf, PathBuf) {
    let (rt, upstream, install, build, exefs) = fixture(title, root);
    let repo_root = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../..");
    let repo_rt = root.join("repo-runtime-native");
    fs::create_dir_all(repo_rt.join("targets/shared")).unwrap();
    fs::copy(
        repo_root.join("runtime-native/targets/shared/native_manifest_lib.py"),
        repo_rt.join("targets/shared/native_manifest_lib.py"),
    )
    .unwrap();
    let writer_dir = repo_rt.join("targets").join(title).join("native");
    fs::create_dir_all(&writer_dir).unwrap();
    fs::copy(
        repo_root.join(format!(
            "runtime-native/targets/{title}/native/write_native_manifest.py"
        )),
        writer_dir.join("write_native_manifest.py"),
    )
    .unwrap();
    let app = install.join("app");
    let sites = install
        .join("app")
        .join(match title {
            "xc1de" => "xc1",
            "xc2ns2" => "xc2",
            "xc3ns2" => "xc3",
            _ => "xcx",
        })
        .join("sites");
    let lift = if title == "xcxns2" {
        xcx_lift_inputs(&app, &exefs, &sites)
    } else {
        lift_inputs_hash(&app, &exefs, &sites)
    };
    if title == "xc2ns2" || title == "xc3ns2" {
        let manifest = serde_json::json!({"version": 1, "lift": lift});
        write(
            &install.join("build/install-manifest.json"),
            serde_json::to_string(&manifest).unwrap().as_bytes(),
        );
    } else {
        let records = serde_json::json!({
            "lifter": "lifter-v1",
            "modules": lift.modules.iter().map(|(name, input)| {
                (name.clone(), serde_json::json!({"input": input}))
            }).collect::<serde_json::Map<_, _>>(),
        });
        write(
            &install.join("work/native/logs/lift-records.json"),
            serde_json::to_string(&records).unwrap().as_bytes(),
        );
    }
    (rt, upstream, install, build, exefs)
}

fn write_fake_compiler(fake_cxx: &Path) {
    write(
        fake_cxx,
        b"#!/bin/sh\ncase \"$1\" in\n  --version) printf 'fixture-clang 23.1.7\\n' ;;\n  -dumpmachine) printf 'x86_64-fixture-linux-gnu\\n' ;;\n  -dM) printf '#define __x86_64__ 1\\n#define __LP64__ 1\\n' ;;\n  *) exit 0 ;;\nesac\n",
    );
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mut permissions = fs::metadata(fake_cxx).unwrap().permissions();
        permissions.set_mode(0o755);
        fs::set_permissions(fake_cxx, permissions).unwrap();
    }
}

fn after_build_writer(
    title: &str,
    install: &Path,
    rt: &Path,
    upstream: &Path,
    build: &Path,
) -> Result<NativeManifestOutcome, String> {
    match title {
        "xc1de" => write_xb1_native_manifest_after_build_in(install, rt, upstream, Some(build)),
        "xc2ns2" => write_native_manifest_after_build_in(install, rt, upstream, Some(build)),
        "xc3ns2" => write_xb3_native_manifest_after_build_in(install, rt, upstream, Some(build)),
        _ => write_xcx_native_manifest_after_build_in(install, rt, upstream, Some(build)),
    }
}

fn expect_after_build_rejected(
    title: &str,
    label: &str,
    install: &Path,
    exe: &Path,
    expected_manifest: Option<&[u8]>,
    expected_exe: &[u8],
    result: Result<NativeManifestOutcome, String>,
) {
    let manifest = install.join("build/native/install-manifest.json");
    let error = match result {
        Ok(_) => panic!("{title} {label}: after-build accepted an invalid script manifest"),
        Err(error) => error,
    };
    assert!(
        error.contains("Native link verification failed"),
        "{title} {label}: {error}"
    );
    assert_eq!(
        fs::read(manifest).ok().as_deref(),
        expected_manifest,
        "{title} {label}: the script manifest input must be preserved"
    );
    assert_eq!(
        fs::read(exe).unwrap(),
        expected_exe,
        "{title} {label}: the executable input must be preserved"
    );
    assert!(
        !install.join("build/lift-state.json").exists(),
        "{title} {label}: a rejected manifest must not write lift state"
    );
}

#[allow(clippy::too_many_arguments)]
fn python_writer(
    root: &Path,
    title: &str,
    install: &Path,
    exefs: &Path,
    rt: &Path,
    upstream: &Path,
    build: &Path,
    compiler: &Path,
) -> Vec<u8> {
    let writer = root
        .join("repo-runtime-native")
        .join("targets")
        .join(title)
        .join("native")
        .join("write_native_manifest.py");
    let output = Command::new("python3")
        .arg("-B")
        .arg(&writer)
        .arg("--install")
        .arg(install)
        .arg("--exefs")
        .arg(exefs)
        .arg("--runtime-native")
        .arg(rt)
        .arg("--upstream")
        .arg(upstream)
        .arg("--runtime-build")
        .arg(build)
        .arg("--compiler")
        .arg(compiler)
        .args(if title == "xc2ns2" {
            let mut args = Vec::new();
            for patch in [
                "xc2_boot-frame-rate.diff",
                "xc2_nav_overlay-ui-language.diff",
                "xc2_party_switch-frame-menu.diff",
            ] {
                args.push("--upstream-patch".to_string());
                args.push(
                    rt.join("targets/xc2ns2/native/patches")
                        .join(patch)
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            args
        } else {
            Vec::new()
        })
        .output()
        .expect("python writer runs");
    assert!(
        output.status.success(),
        "python writer failed: {}\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
    fs::read(install.join("build/native/install-manifest.json")).unwrap()
}

#[test]
fn rust_and_python_manifest_writers_are_byte_identical_for_all_four_titles() {
    let _env = ENV_LOCK
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    let work = TempDir::new("all");
    let fake_cxx = work.0.join("fake-cxx");
    write_fake_compiler(&fake_cxx);
    std::env::set_var("CXX", &fake_cxx);
    for (variant_label, cpu_request) in [("baseline", None), ("fma", Some("x86_64+cx16+fma"))] {
        match cpu_request {
            Some(cpu) => std::env::set_var(NATIVE_CPU_VARIANT_ENV, cpu),
            None => std::env::remove_var(NATIVE_CPU_VARIANT_ENV),
        }
        let expected_cpu = native_cpu_variant_for_request(cpu_request).to_string();
        for title in ["xc1de", "xc2ns2", "xc3ns2", "xcxns2"] {
            let root = work.0.join(format!("{title}-{variant_label}"));
            let (rt, upstream, install, build, _exefs) = staged_python_fixture(&root, title);
            let result = match title {
                "xc1de" => write_xb1_native_manifest_in(&install, &rt, &upstream, Some(&build)),
                "xc2ns2" => write_native_manifest_in(&install, &rt, &upstream, Some(&build)),
                "xc3ns2" => write_xb3_native_manifest_in(&install, &rt, &upstream, Some(&build)),
                _ => write_xcx_native_manifest_in(&install, &rt, &upstream, Some(&build)),
            };
            let _ = result.unwrap_or_else(|error| panic!("{title} rust writer failed: {error}"));
            let rust_bytes = fs::read(install.join("build/native/install-manifest.json")).unwrap();
            let rust_document: serde_json::Value = serde_json::from_slice(&rust_bytes).unwrap();
            assert_eq!(
                rust_document["cpu"].as_str(),
                Some(expected_cpu.as_str()),
                "{title} {variant_label} manifest CPU variant"
            );
            let python_bytes = python_writer(
                &root,
                title,
                &install,
                &install.join("build/exefs-patched"),
                &rt,
                &upstream,
                &build,
                &fake_cxx,
            );
            assert_eq!(
                String::from_utf8_lossy(&rust_bytes),
                String::from_utf8_lossy(&python_bytes),
                "{title} {variant_label} Rust and Python manifests differ"
            );
            let accepted = after_build_writer(title, &install, &rt, &upstream, &build);
            let accepted = accepted.unwrap_or_else(|error| {
                panic!("{title} {variant_label} after-build failed: {error}")
            });
            assert_eq!(
                accepted.manifest,
                install.join("build/native/install-manifest.json"),
                "{title} {variant_label} after-build manifest path"
            );
            assert_eq!(
                fs::read(install.join("build/native/install-manifest.json")).unwrap(),
                python_bytes,
                "{title} {variant_label} after-build must keep the script manifest bytes"
            );
            if cpu_request.is_none() {
                // A build script that falls back to the baseline writes a baseline manifest even
                // when the launcher selected FMA; the Rust writer must accept that actual build
                // without failing Setup or relabelling it.
                std::env::set_var(NATIVE_CPU_VARIANT_ENV, "x86_64+cx16+fma");
                let fallback_after = after_build_writer(title, &install, &rt, &upstream, &build);
                let _ = fallback_after.unwrap_or_else(|error| {
                    panic!("{title} after-build baseline fallback failed: {error}")
                });
                let fallback_after_bytes =
                    fs::read(install.join("build/native/install-manifest.json")).unwrap();
                assert_eq!(
                    fallback_after_bytes, rust_bytes,
                    "{title} after-build baseline fallback must keep the baseline manifest"
                );
                let fallback = match title {
                    "xc1de" => write_xb1_native_manifest_in(&install, &rt, &upstream, Some(&build)),
                    "xc2ns2" => write_native_manifest_in(&install, &rt, &upstream, Some(&build)),
                    "xc3ns2" => {
                        write_xb3_native_manifest_in(&install, &rt, &upstream, Some(&build))
                    }
                    _ => write_xcx_native_manifest_in(&install, &rt, &upstream, Some(&build)),
                };
                let _ = fallback
                    .unwrap_or_else(|error| panic!("{title} Rust fallback writer failed: {error}"));
                let fallback_bytes =
                    fs::read(install.join("build/native/install-manifest.json")).unwrap();
                assert_eq!(
                    fallback_bytes, rust_bytes,
                    "{title} baseline fallback must keep the baseline manifest"
                );
                let fallback_document: serde_json::Value =
                    serde_json::from_slice(&fallback_bytes).unwrap();
                assert_eq!(
                    fallback_document["cpu"].as_str(),
                    Some("x86_64+cx16"),
                    "{title} baseline fallback cpu"
                );
                std::env::remove_var(NATIVE_CPU_VARIANT_ENV);
            }
        }
    }
    std::env::remove_var(NATIVE_CPU_VARIANT_ENV);
}

#[test]
fn after_build_rejects_missing_corrupt_or_stale_script_manifests_for_all_titles() {
    let _env = ENV_LOCK
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    let work = TempDir::new("after-build-reject");
    let fake_cxx = work.0.join("fake-cxx");
    write_fake_compiler(&fake_cxx);
    std::env::set_var("CXX", &fake_cxx);
    std::env::remove_var(NATIVE_CPU_VARIANT_ENV);
    for title in ["xc1de", "xc2ns2", "xc3ns2", "xcxns2"] {
        let root = work.0.join(format!("{title}-after-build"));
        let (rt, upstream, install, build, _exefs) = staged_python_fixture(&root, title);
        let manifest = install.join("build/native/install-manifest.json");
        let exe = install.join(match title {
            "xc1de" => "xc1_boot",
            "xc2ns2" => "xc2_boot",
            "xc3ns2" => "xc3_boot",
            _ => "xcx_boot",
        });
        let _ = python_writer(
            &root,
            title,
            &install,
            &install.join("build/exefs-patched"),
            &rt,
            &upstream,
            &build,
            &fake_cxx,
        );
        let valid_manifest = fs::read(&manifest).unwrap();
        let valid_exe = fs::read(&exe).unwrap();
        let reset = || {
            fs::write(&manifest, &valid_manifest).unwrap();
            fs::write(&exe, &valid_exe).unwrap();
        };
        let write_mutated = |update: &dyn Fn(&mut serde_json::Value)| {
            reset();
            let mut document: serde_json::Value =
                serde_json::from_slice(&fs::read(&manifest).unwrap()).unwrap();
            update(&mut document);
            let mut bytes = serde_json::to_string_pretty(&document).unwrap();
            bytes.push('\n');
            fs::write(&manifest, bytes).unwrap();
        };

        reset();
        fs::remove_file(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(title, "missing", &install, &exe, None, &valid_exe, result);

        reset();
        fs::write(&manifest, b"{broken").unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "corrupt",
            &install,
            &exe,
            Some(&b"{broken"[..]),
            &valid_exe,
            result,
        );

        reset();
        fs::write(&manifest, b"[]").unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "non-object",
            &install,
            &exe,
            Some(&b"[]"[..]),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            document.as_object_mut().unwrap().remove("version");
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "missing-version",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            document["artifact"] = serde_json::json!([]);
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "malformed-artifact",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            let size = document["artifact"]["size"].as_u64().unwrap();
            document["artifact"]["size"] = serde_json::json!(size + 1);
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "wrong-artifact-size",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            document["artifact"]["sha256"] = serde_json::json!("0".repeat(64));
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "wrong-artifact-sha",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        reset();
        let replaced = elf_with_build_id(b"replaced-build!");
        fs::write(&exe, &replaced).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "replaced-elf-sha",
            &install,
            &exe,
            Some(valid_manifest.as_slice()),
            &replaced,
            result,
        );

        reset();
        let mut extended = valid_exe.clone();
        extended.push(b'x');
        fs::write(&exe, &extended).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "replaced-elf-size",
            &install,
            &exe,
            Some(valid_manifest.as_slice()),
            &extended,
            result,
        );

        write_mutated(&|document| {
            document.as_object_mut().unwrap().remove("cpu");
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "missing-cpu",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            document["cpu"] = serde_json::json!(7);
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "malformed-cpu",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            document["cpu"] = serde_json::json!("x86_64+unknown");
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "unknown-cpu",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        write_mutated(&|document| {
            document["cpu"] = serde_json::json!("x86_64+cx16+fma");
        });
        let mutated = fs::read(&manifest).unwrap();
        let result = after_build_writer(title, &install, &rt, &upstream, &build);
        expect_after_build_rejected(
            title,
            "wrong-cpu-variant",
            &install,
            &exe,
            Some(mutated.as_slice()),
            &valid_exe,
            result,
        );

        // A baseline manifest written by a script that selected portable code is accepted even
        // when the launcher requested FMA; the writer records the actual baseline.
        reset();
        std::env::set_var(NATIVE_CPU_VARIANT_ENV, "x86_64+cx16+fma");
        let selected = launcher_core::setup::native_build::native_cpu_variant();
        let fallback = after_build_writer(title, &install, &rt, &upstream, &build);
        let _ = fallback.unwrap_or_else(|error| {
            panic!("{title} after-build baseline fallback failed (selected {selected}): {error}")
        });
        assert_eq!(
            fs::read(&manifest).unwrap(),
            valid_manifest,
            "{title} after-build baseline fallback must keep the baseline manifest"
        );
        let document: serde_json::Value =
            serde_json::from_slice(&fs::read(&manifest).unwrap()).unwrap();
        assert_eq!(
            document["cpu"].as_str(),
            Some("x86_64+cx16"),
            "{title} after-build baseline fallback cpu"
        );
        std::env::remove_var(NATIVE_CPU_VARIANT_ENV);

        reset();
        let accepted = after_build_writer(title, &install, &rt, &upstream, &build);
        let accepted = accepted.unwrap_or_else(|error| {
            panic!("{title} after-build matching manifest failed: {error}")
        });
        assert_eq!(
            accepted.manifest,
            install.join("build/native/install-manifest.json"),
            "{title} after-build manifest path"
        );
        assert_eq!(
            fs::read(&manifest).unwrap(),
            valid_manifest,
            "{title} after-build matching success must keep the script manifest bytes"
        );
    }
    std::env::remove_var(NATIVE_CPU_VARIANT_ENV);
}
