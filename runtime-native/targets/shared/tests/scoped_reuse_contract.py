#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Scoped lift-object reuse contract for XB2 and XB3 and the non-scoped titles.

Drives the production builders with the hermetic fixture and the real build-identity tool. The
contract verifies that a proved XB2 boot-input change and an XB3 per-module site change reuse
unrelated lift objects and archives, while a changed module input, a generic extra file, a
stale primary marker, tampered markers, objects, dependencies, archives, provenance or state,
and the other two titles rebuild the expected lift objects without unsafe reuse.
"""
from __future__ import annotations

import json
import os
import pathlib
import sys

sys.dont_write_bytecode = True
HERE = pathlib.Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import fixture_builder as F


def assert_eq(label: str, got, wanted) -> None:
    if got != wanted:
        raise AssertionError(f"{label}: got {got!r}, wanted {wanted!r}")


def assert_true(label: str, value) -> None:
    if not value:
        raise AssertionError(label)


def expect_counts(label: str, result: dict, boot: int, lift: int, archives: int,
                  lift_calls: int | None = None) -> None:
    assert_eq(f"{label} boot compiles", len(result["boot_compiles"]), boot)
    assert_eq(f"{label} lift compiles", len(result["lift_compiles"]), lift)
    assert_eq(f"{label} archive builds", len(result["ar_calls"]), archives)
    if lift_calls is not None:
        assert_eq(f"{label} lifter calls", len(result["lift_calls"]), lift_calls)


def boot_names(result: dict) -> list[str]:
    return sorted(pathlib.Path(path).name for path in result["boot_compiles"])


def append_text(path: pathlib.Path, text: str) -> None:
    with path.open("a", encoding="utf-8") as handle:
        handle.write(text)


def lift_payload(fx: F.Fixture) -> dict[str, str]:
    payload = {}
    for root in (fx.install / "work/native/obj/lift", fx.install / "build/native/lift"):
        for path in sorted(root.rglob("*")):
            if path.is_file() and (path.suffix in (".o", ".d", ".a")):
                payload[str(path.relative_to(fx.install))] = F.sha256_file(path)
    return payload


def settle(fx: F.Fixture, label: str) -> None:
    result = fx.run()
    expect_counts(label, result, 0, 0, 0, 1 if fx.cfg["lift_driver"] else 0)
    assert_eq(f"{label} lifter action regenerated",
              fx.build_identity()["lifter_action"].get("regenerated"), "false")


def unchanged(fx: F.Fixture, label: str) -> dict:
    cfg = fx.cfg
    paths = [
        fx.install / "work/native/obj/lift",
        fx.install / "work/native/obj/boot",
        fx.install / "build/native/lift",
        fx.install / "build/lift",
        fx.install / cfg["exe"],
        fx.install / "work/native/build-identity.json",
        fx.install / "work/native/obj/state.json",
        fx.install / "work/native/obj/lift.flags",
        fx.install / "work/native/logs/lift-provenance.json",
        fx.install / f"build/native/{cfg['exe']}.map",
    ]
    if cfg.get("manifest"):
        paths.append(fx.install / "build/native/install-manifest.json")
    if cfg.get("lift_state"):
        paths.append(fx.install / "build/lift-state.json")
    before = fx.snapshot_tree(paths)
    result = fx.run()
    expect_counts(label, result, 0, 0, 0, 1 if cfg["lift_driver"] else 0)
    after = fx.snapshot_tree(paths)
    for key, value in before.items():
        assert_true(f"{label} output present {key}", key in after)
        assert_eq(f"{label} content {key}", after[key][0], value[0])
        assert_eq(f"{label} mtime {key}", after[key][1], value[1])
    assert_eq(f"{label} lifter action regenerated",
              fx.build_identity()["lifter_action"].get("regenerated"), "false")
    return result


def test_xc2() -> int:
    fx = F.Fixture("xc2ns2")
    checks = 0
    try:
        cfg = fx.cfg
        modules = cfg["modules"]
        module_count = len(modules)
        lift_objects = module_count * 2
        boot_count = len(cfg["boot_relative"])
        native = fx.native

        r = fx.run()
        expect_counts("xc2 first", r, boot_count, lift_objects, module_count, 0)
        unchanged(fx, "xc2 unchanged cycle 1")
        unchanged(fx, "xc2 unchanged cycle 2")
        base_primary = (fx.install / "work/native/obj/lift.flags").read_text(encoding="utf-8").strip()
        checks += 5

        allowed = [
            ("boot patch", native / "patches/xc2_boot-frame-rate.diff",
             "// changed boot patch\n", ["xc2_boot.cpp"]),
            ("nav patch", native / "patches/xc2_nav_overlay-ui-language.diff",
             "// changed nav patch\n", ["xc2_nav_overlay.cpp"]),
            ("party patch", native / "patches/xc2_party_switch-frame-menu.diff",
             "// changed party patch\n", ["xc2_party_switch.cpp"]),
            ("frame policy", fx.rt / "games/xc2ns2/xc2_frame_policy.h",
             "// changed frame policy\n",
             ["xc2_boot.cpp", "xc2_nav_overlay.cpp", "xc2_party_switch.cpp"]),
            ("patch helper", native / "apply_upstream_patch.py",
             "# changed patch helper\n",
             ["xc2_boot.cpp", "xc2_nav_overlay.cpp", "xc2_party_switch.cpp"]),
        ]
        for index, (label, path, change, expected_boot) in enumerate(allowed):
            old_doc = fx.build_identity()
            old_state = fx.state()
            old_payload = lift_payload(fx)
            old_primary = (fx.install / "work/native/obj/lift.flags").read_text(encoding="utf-8").strip()
            append_text(path, change)
            if index == 0:
                diag = fx.diagnostic("--check-codegen-signature")
                assert_eq("xc2 scoped diagnostic exit", diag.returncode, 0)
                assert_true("xc2 scoped diagnostic fresh",
                            "verdict: fresh (generated-source provenance verified)" in diag.stdout)
            r = fx.run()
            expect_counts(f"xc2 {label}", r, len(expected_boot), 0, 0, 0)
            assert_eq(f"xc2 {label} boot sources", boot_names(r), sorted(expected_boot))
            assert_eq(f"xc2 {label} lift payload preserved", lift_payload(fx), old_payload)
            new_doc = fx.build_identity()
            new_state = fx.state()
            assert_true(f"xc2 {label} lift action changed",
                        new_doc["compile_actions"]["lift"]["signature"]
                        != old_doc["compile_actions"]["lift"]["signature"])
            new_primary = (fx.install / "work/native/obj/lift.flags").read_text(encoding="utf-8").strip()
            assert_true(f"xc2 {label} primary replaced", new_primary != old_primary and len(new_primary) == 64)
            for module in modules:
                marker = fx.module_marker(module)
                assert_eq(f"xc2 {label} marker action {module}",
                          marker["compile_action"], new_doc["compile_actions"]["lift"]["signature"])
                assert_eq(f"xc2 {label} marker module identity {module}",
                          marker["module_identity"], new_doc["modules"][module]["compile_action"]["identity"])
                for obj, marker_sha in new_state["modules"][module]["lift_object_markers"].items():
                    assert_true(f"xc2 {label} object marker restamped {module}/{obj}",
                                marker_sha != old_state["modules"][module]["lift_object_markers"][obj])
            checks += 14
        unchanged(fx, "xc2 after allowed extras")
        checks += 1

        # A changed module lifter input invalidates only that module under an allowed extra change.
        exefs_main = fx.exefs / "main"
        exefs_main.write_text("changed exefs main\n", encoding="utf-8")
        manifest_path = fx.install / "build/install-manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        new_lift = F.NM.lift_inputs_hash(
            fx.install / "app", fx.exefs, fx.install / cfg["app_sites"], modules
        )
        manifest["lift"] = new_lift
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        before_input_doc = fx.build_identity()
        append_text(native / "patches/xc2_boot-frame-rate.diff", "// module input change\n")
        diag = fx.diagnostic("--check-codegen-signature")
        assert_eq("xc2 module input diagnostic exit", diag.returncode, 1)
        assert_true("xc2 module input diagnostic main stale",
                    "module main: stale (" in diag.stdout
                    and "lifter module input changed for main" in diag.stdout)
        assert_true("xc2 module input diagnostic sdk fresh", "module sdk: stale" not in diag.stdout)
        r = fx.run()
        expect_counts("xc2 module input change", r, 1, 2, 1, 0)
        after_input_doc = fx.build_identity()
        assert_eq("xc2 module input main recorded",
                  after_input_doc["lifter_inputs"]["modules"]["main"]["input"],
                  new_lift["modules"]["main"])
        assert_eq("xc2 module input sdk unchanged",
                  after_input_doc["lifter_inputs"]["modules"]["sdk"]["input"],
                  before_input_doc["lifter_inputs"]["modules"]["sdk"]["input"])
        checks += 4

        # Tampered lift evidence under an allowed XB2 extra change.
        def tamper_step(label: str, tamper, expected_module: str, check_reason: str | None = None) -> None:
            append_text(native / "patches/xc2_boot-frame-rate.diff", f"// {label}\n")
            tamper()
            if check_reason:
                diag = fx.diagnostic("--check-codegen-signature")
                assert_eq(f"xc2 {label} diagnostic exit", diag.returncode, 1)
                assert_true(f"xc2 {label} diagnostic module reason",
                            f"module {expected_module}: stale (" in diag.stdout
                            and check_reason in diag.stdout)
            r = fx.run()
            expect_counts(f"xc2 {label}", r, 1, 2, 1, 0)
            assert_eq(f"xc2 {label} boot sources", boot_names(r), ["xc2_boot.cpp"])
            unchanged(fx, f"xc2 {label} followed by unchanged")
            return None

        def tamper_object() -> None:
            obj = fx.install / "work/native/obj/lift/main/c_0000.o"
            obj.write_bytes(obj.read_bytes() + b"tampered object\n")

        tamper_step(
            "tampered object", tamper_object, "main",
            "lift object bytes differ from the published object for main/c_0000.o",
        )
        def tamper_dep() -> None:
            (fx.install / "work/native/obj/lift/sdk/c_0001.o.d").unlink()
        tamper_step("missing dependency file", tamper_dep, "sdk")
        def tamper_object_marker() -> None:
            marker = fx.install / "work/native/obj/lift/rtld/c_0000.o.identity.json"
            append_text(marker, " ")
        tamper_step(
            "tampered object marker", tamper_object_marker, "rtld",
            "lift object marker hash differs",
        )
        def tamper_module_marker() -> None:
            marker = fx.install / "work/native/obj/lift/subsdk0/.generated-source"
            append_text(marker, " ")
        tamper_step(
            "tampered module marker", tamper_module_marker, "subsdk0",
            "lift module marker hash differs",
        )
        def tamper_archive() -> None:
            archive = fx.install / "build/native/lift/libxc2_subsdk1.a"
            archive.write_bytes(archive.read_bytes() + b"tampered archive\n")
        tamper_step(
            "tampered archive", tamper_archive, "subsdk1",
            "lift archive hash differs",
        )
        checks += 18

        generated = fx.install / "build/lift/subsdk2/c_0000.cpp"
        original_generated = generated.read_bytes()
        append_text(native / "patches/xc2_boot-frame-rate.diff", "// generated source change\n")
        generated.write_text("// tampered generated source\n", encoding="utf-8")
        fx.write_provenance("complete")
        r = fx.run()
        expect_counts("xc2 generated source change", r, 1, 2, 1, 0)
        generated.write_bytes(original_generated)
        fx.write_provenance("complete")
        r = fx.run()
        expect_counts("xc2 generated source restored", r, 0, 1, 1, 0)
        unchanged(fx, "xc2 after generated source restore")
        checks += 4

        # Missing and conflicting primary markers never receive scoped reuse.
        append_text(native / "patches/xc2_boot-frame-rate.diff", "// empty primary\n")
        (fx.install / "work/native/obj/lift.flags").write_text("", encoding="utf-8")
        r = fx.run()
        expect_counts("xc2 empty primary", r, 1, lift_objects, module_count, 0)
        checks += 1

        append_text(native / "patches/xc2_boot-frame-rate.diff", "// missing primary\n")
        (fx.install / "work/native/obj/lift.flags").unlink()
        r = fx.run()
        expect_counts("xc2 missing primary", r, 1, lift_objects, module_count, 0)
        checks += 1

        (fx.install / "work/native/obj/lift.flags").write_text(base_primary + "\n", encoding="utf-8")
        diag = fx.diagnostic("--check-codegen-signature")
        assert_eq("xc2 historical primary diagnostic exit", diag.returncode, 1)
        assert_eq("xc2 historical primary stale modules",
                  sum(1 for line in diag.stdout.splitlines()
                      if line.startswith("module ") and ": stale (" in line),
                  module_count)
        assert_true("xc2 historical primary default reason",
                    diag.stdout.count("lift primary marker conflicts with the current lift action")
                    >= module_count)
        r = fx.run()
        expect_counts("xc2 historical primary", r, 0, lift_objects, module_count, 0)
        unchanged(fx, "xc2 after historical primary")
        checks += 5

        # Invalid generation pointer, missing proof, invalid prior provenance and recovery journal.
        append_text(native / "patches/xc2_boot-frame-rate.diff", "// missing state pointer\n")
        (fx.install / "work/native/obj/state.json").unlink()
        r = fx.run()
        expect_counts("xc2 missing state pointer", r, 1, lift_objects, module_count, 0)
        checks += 1

        append_text(native / "patches/xc2_boot-frame-rate.diff", "// tampered state\n")
        state = fx.state()
        state["modules"]["main"]["objects"][0]["sha256"] = "0" * 64
        (fx.install / "work/native/obj/state.json").write_text(
            json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        r = fx.run()
        expect_counts("xc2 tampered state", r, 1, lift_objects, module_count, 0)
        checks += 1

        append_text(native / "patches/xc2_boot-frame-rate.diff", "// missing build identity\n")
        (fx.install / "work/native/build-identity.json").unlink()
        r = fx.run()
        expect_counts("xc2 missing build identity", r, 1, lift_objects, module_count, 0)
        checks += 1

        append_text(native / "patches/xc2_boot-frame-rate.diff", "// invalid provenance record\n")
        identity_path = fx.install / "work/native/build-identity.json"
        document = json.loads(identity_path.read_text(encoding="utf-8"))
        document["provenance"]["status"] = "incomplete"
        identity_path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        r = fx.run()
        expect_counts("xc2 invalid published provenance", r, 1, lift_objects, module_count, 0)
        checks += 1

        append_text(native / "patches/xc2_boot-frame-rate.diff", "// recovered journal\n")
        journal = fx.install / "work/native/obj/.publish-pending"
        journal.write_text('{"schema":"interrupted"}\n', encoding="utf-8")
        r = fx.run()
        expect_counts("xc2 recovered journal", r, boot_count, lift_objects, module_count, 0)
        assert_true("xc2 recovered journal removed", not journal.exists())
        checks += 2

        # Invalid current provenance keeps every module stale in check_reuse until restored.
        append_text(native / "patches/xc2_boot-frame-rate.diff", "// current provenance check\n")
        provenance_path = fx.install / "work/native/logs/lift-provenance.json"
        provenance_original = provenance_path.read_bytes()
        provenance_path.unlink()
        diag = fx.diagnostic("--check-codegen-signature")
        assert_eq("xc2 current provenance diagnostic exit", diag.returncode, 1)
        assert_true("xc2 current provenance stale reason",
                    "generated-source provenance is unverified-incomplete" in diag.stdout)
        provenance_path.write_bytes(provenance_original)
        r = fx.run()
        expect_counts("xc2 restored current provenance", r, 1, 0, 0, 0)
        checks += 3

        # A changed helper header or compiler is not scoped reuse.
        header = fx.rt / "recomp/include/nxrecomp/ctx.h"
        append_text(header, "// changed helper header\n")
        append_text(native / "patches/xc2_boot-frame-rate.diff", "// changed helper header\n")
        r = fx.run()
        expect_counts("xc2 helper header change", r, boot_count, lift_objects, module_count, 0)
        checks += 1

        r = fx.run({"FAKE_CXX_VERSION": "fixture-clang 23.1.8"})
        fx.extra_env = {"FAKE_CXX_VERSION": "fixture-clang 23.1.8"}
        expect_counts("xc2 compiler change", r, boot_count, lift_objects, module_count, 0)
        unchanged(fx, "xc2 after compiler change")
        checks += 2

        # A generic extra file is not eligible for scoped reuse.
        builder = native / "build_native_boot.sh"
        original_builder = builder.read_bytes()
        builder_stat = builder.stat()
        builder_text = builder.read_text(encoding="utf-8")
        needle = '    "$RT/games/xc2ns2/xc2_frame_policy.h"\n'
        assert_true("xc2 generic extra needle present", needle in builder_text)
        replacement = (
            '    "$RT/games/xc2ns2/xc2_frame_policy.h" \\\n'
            '    "$RT/targets/xc2ns2/native/msvc_int64_compat.h"\n'
        )
        builder.write_text(builder_text.replace(needle, replacement, 1), encoding="utf-8")
        r = fx.run()
        expect_counts("xc2 generic extra change", r, 0, lift_objects, module_count, 0)
        builder.write_bytes(original_builder)
        os.utime(builder, ns=(builder_stat.st_atime_ns, builder_stat.st_mtime_ns))
        checks += 1

        print(f"scoped reuse contract xc2ns2: {checks} checks passed")
        return checks
    finally:
        fx.close()


def test_xc3() -> int:
    fx = F.Fixture("xc3ns2")
    checks = 0
    try:
        cfg = fx.cfg
        modules = cfg["modules"]
        module_count = len(modules)
        lift_objects = module_count * 2
        boot_count = len(cfg["boot_relative"])
        native = fx.native
        sites = native / "sites"

        r = fx.run()
        expect_counts("xc3 first", r, boot_count, lift_objects, module_count, 1)
        unchanged(fx, "xc3 unchanged cycle 1")
        unchanged(fx, "xc3 unchanged cycle 2")
        initial_primary = (fx.install / "work/native/obj/lift.flags").read_text(encoding="utf-8").strip()
        before_site_doc = fx.build_identity()
        checks += 5

        # A per-module site change regenerates and rebuilds only that module.
        main_site = sites / "sites-main.txt"
        append_text(main_site, "# main site change\n")
        old_payload = lift_payload(fx)
        r = fx.run()
        expect_counts("xc3 main site change", r, 0, 2, 1, 1)
        assert_eq("xc3 main site change compiled sources",
                  [pathlib.Path(path).name for path in r["lift_compiles"]],
                  ["c_0000.cpp", "c_0001.cpp"])
        assert_true("xc3 main site change compiled main",
                    all(f"/build/lift/main/" in path for path in r["lift_compiles"]))
        after_site_doc = fx.build_identity()
        expected_main_input = F.NM.lift_inputs_hash(
            fx.install / "app", fx.exefs, fx.install / cfg["app_sites"], modules
        )["modules"]["main"]
        assert_eq("xc3 main site lifter input",
                  after_site_doc["lifter_inputs"]["modules"]["main"]["input"],
                  expected_main_input)
        assert_true("xc3 main site lifter input changed",
                    after_site_doc["lifter_inputs"]["modules"]["main"]["input"]
                    != before_site_doc["lifter_inputs"]["modules"]["main"]["input"])
        assert_eq("xc3 main site sdk lifter input kept",
                  after_site_doc["lifter_inputs"]["modules"]["sdk"]["input"],
                  before_site_doc["lifter_inputs"]["modules"]["sdk"]["input"])
        assert_true("xc3 main site generated changed",
                    after_site_doc["generated_sources"]["modules"]["main"]["digest"]
                    != before_site_doc["generated_sources"]["modules"]["main"]["digest"])
        assert_eq("xc3 main site sdk generated kept",
                  after_site_doc["generated_sources"]["modules"]["sdk"]["digest"],
                  before_site_doc["generated_sources"]["modules"]["sdk"]["digest"])
        assert_eq("xc3 main site sdk object bytes kept",
                  {k: v for k, v in lift_payload(fx).items() if "/sdk/" in k or k.endswith("libxc3_sdk.a")},
                  {k: v for k, v in old_payload.items() if "/sdk/" in k or k.endswith("libxc3_sdk.a")})
        assert_eq("xc3 main site provenance", after_site_doc["provenance"]["status"], "verified-reproduced")
        for module in modules:
            marker = fx.module_marker(module)
            assert_eq(f"xc3 main site marker action {module}",
                      marker["compile_action"], after_site_doc["compile_actions"]["lift"]["signature"])
        settle(fx, "xc3 settle after main site change")
        unchanged(fx, "xc3 after main site change")
        checks += 14

        # A second module's site change reuses the other modules.
        sdk_site = sites / "sites-sdk.txt"
        append_text(sdk_site, "# sdk site change\n")
        before_sdk_doc = fx.build_identity()
        r = fx.run()
        expect_counts("xc3 sdk site change", r, 0, 2, 1, 1)
        assert_true("xc3 sdk site compiled sdk",
                    all(f"/build/lift/sdk/" in path for path in r["lift_compiles"]))
        after_sdk_doc = fx.build_identity()
        assert_true("xc3 sdk site lifter input changed",
                    after_sdk_doc["lifter_inputs"]["modules"]["sdk"]["input"]
                    != before_sdk_doc["lifter_inputs"]["modules"]["sdk"]["input"])
        assert_eq("xc3 sdk site main generated kept",
                  after_sdk_doc["generated_sources"]["modules"]["main"]["digest"],
                  before_sdk_doc["generated_sources"]["modules"]["main"]["digest"])
        settle(fx, "xc3 settle after sdk site change")
        unchanged(fx, "xc3 after sdk site change")
        checks += 5

        # A non-site XB3 extra file invalidates scoped reuse.
        config = native / "games/xc3ns2/config.py"
        append_text(config, "# changed config extra\n")
        r = fx.run()
        expect_counts("xc3 non-site extra change", r, 0, lift_objects, module_count, 1)
        unchanged(fx, "xc3 after non-site extra change")
        checks += 2

        # Tampered lift evidence with a different module's site change.
        def tamper_step(label: str, tamper, site_module: str) -> None:
            append_text(sites / f"sites-{site_module}.txt", f"# {label} site change\n")
            tamper()
            r = fx.run()
            expect_counts(f"xc3 {label}", r, 0, 4, 2, 1)
            settle(fx, f"xc3 {label} settle")
            unchanged(fx, f"xc3 {label} followed by unchanged")

        def tamper_object() -> None:
            obj = fx.install / "work/native/obj/lift/main/c_0000.o"
            obj.write_bytes(obj.read_bytes() + b"tampered object\n")
        tamper_step("tampered object", tamper_object, "rtld")
        def tamper_dep() -> None:
            (fx.install / "work/native/obj/lift/sdk/c_0001.o.d").unlink()
        tamper_step("missing dependency file", tamper_dep, "main")
        def tamper_object_marker() -> None:
            marker = fx.install / "work/native/obj/lift/subsdk0/c_0000.o.identity.json"
            append_text(marker, " ")
        tamper_step("tampered object marker", tamper_object_marker, "sdk")
        def tamper_module_marker() -> None:
            marker = fx.install / "work/native/obj/lift/subsdk1/.generated-source"
            append_text(marker, " ")
        tamper_step("tampered module marker", tamper_module_marker, "main")
        def tamper_archive() -> None:
            archive = fx.install / "build/native/lift/libxc3_subsdk2.a"
            archive.write_bytes(archive.read_bytes() + b"tampered archive\n")
        tamper_step("tampered archive", tamper_archive, "rtld")
        checks += 20

        # A changed generated source is rejected by the per-module proof and rebuilt.
        generated = fx.install / "build/lift/subsdk3/c_0000.cpp"
        append_text(sites / "sites-main.txt", "# generated source change\n")
        generated.write_text("// tampered generated source\n", encoding="utf-8")
        fx.write_provenance("complete")
        r = fx.run()
        expect_counts("xc3 generated source change", r, 0, 4, 2, 1)
        checks += 1

        # Conflicting primary markers and invalid proof sources rebuild every module.
        def global_step(label: str, mutate, boot: int = 0, extra_change: bool = True) -> None:
            if extra_change:
                append_text(sites / "sites-rtld.txt", f"# {label}\n")
            mutate()
            r = fx.run()
            expect_counts(f"xc3 {label}", r, boot, lift_objects, module_count, 1)
            settle(fx, f"xc3 {label} settle")
            unchanged(fx, f"xc3 {label} followed by unchanged")

        append_text(sites / "sites-rtld.txt", "# empty primary\n")
        (fx.install / "work/native/obj/lift.flags").write_text("", encoding="utf-8")
        r = fx.run()
        expect_counts("xc3 empty primary", r, 0, lift_objects, module_count, 1)
        checks += 1

        def set_historical() -> None:
            (fx.install / "work/native/obj/lift.flags").write_text(
                initial_primary + "\n", encoding="utf-8"
            )
        global_step("historical primary", set_historical, extra_change=True)
        checks += 1

        def tamper_state() -> None:
            state = fx.state()
            state["modules"]["main"]["objects"][0]["sha256"] = "0" * 64
            (fx.install / "work/native/obj/state.json").write_text(
                json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8"
            )
        global_step("tampered state", tamper_state)
        checks += 1

        def remove_identity() -> None:
            (fx.install / "work/native/build-identity.json").unlink()
        global_step("missing build identity", remove_identity)
        checks += 1

        def invalidate_provenance() -> None:
            identity_path = fx.install / "work/native/build-identity.json"
            document = json.loads(identity_path.read_text(encoding="utf-8"))
            document["provenance"]["status"] = "incomplete"
            identity_path.write_text(json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        global_step("invalid published provenance", invalidate_provenance)
        checks += 1

        append_text(sites / "sites-rtld.txt", "# recovered journal\n")
        journal = fx.install / "work/native/obj/.publish-pending"
        journal.write_text('{"schema":"interrupted"}\n', encoding="utf-8")
        r = fx.run()
        expect_counts("xc3 recovered journal", r, boot_count, lift_objects, module_count, 1)
        assert_true("xc3 recovered journal removed", not journal.exists())
        settle(fx, "xc3 settle after recovered journal")
        unchanged(fx, "xc3 after recovered journal")
        checks += 3

        print(f"scoped reuse contract xc3ns2: {checks} checks passed")
        return checks
    finally:
        fx.close()


def test_non_scoped(title: str) -> int:
    fx = F.Fixture(title)
    checks = 0
    try:
        cfg = fx.cfg
        modules = cfg["modules"]
        module_count = len(modules)
        lift_objects = module_count * 2
        boot_count = len(cfg["boot_relative"])
        if not cfg["complete_provenance"]:
            fx.write_provenance("complete")
            cfg["complete_provenance"] = True
        r = fx.run()
        expect_counts(f"{title} first", r, boot_count, lift_objects, module_count, 1)
        unchanged(fx, f"{title} unchanged cycle")
        append_text(fx.native / "sites/sites-sdk.txt", "# non-scoped site change\n")
        r = fx.run()
        expect_counts(f"{title} site change", r, 0, lift_objects, module_count, 1)
        doc = fx.build_identity()
        assert_true(f"{title} site provenance verified",
                    doc["provenance"]["status"] in ("verified-complete", "verified-reproduced"))
        settle(fx, f"{title} settle after site change")
        unchanged(fx, f"{title} after site change")
        checks += 8
        print(f"scoped reuse contract {title}: {checks} checks passed")
        return checks
    finally:
        fx.close()


def main() -> int:
    checks = 0
    checks += test_xc2()
    checks += test_xc3()
    checks += test_non_scoped("xc1de")
    checks += test_non_scoped("xcxns2")
    print(f"scoped reuse contract: {checks} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
