#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the XB2 native boot source keeps handheld display overrides off and binds the wardrobe F1 rows live.

This read-only check reads the runtime source tree from this script's location and verifies that
resolve_xc2_render_intent() returns the handheld base before the docked resolution/ultrawide
overrides, xc2_live_res_apply() gates ultrawide on the docked operation mode, xc2_play_defaults()
reserves the combined choice vector before inserting the wardrobe then draw rows and binds the
wardrobe slice after the inserts, and the wardrobe syncs bound rows through the release-fenced
row copy helper in play_types.h.
"""
from __future__ import annotations

import pathlib
import re
import sys

sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent
RUNTIME = HERE.parents[3]
BOOT_SOURCE = RUNTIME / "vendor/xc2/src/xc2_boot.cpp"
WARDROBE_CPP = RUNTIME / "vendor/xc2/src/xc2_wardrobe.cpp"
WARDROBE_H = RUNTIME / "vendor/xc2/src/xc2_wardrobe.h"
PLAY_TYPES = RUNTIME / "src/gfx/play/play_types.h"
DISPLAY_PLAN = RUNTIME / "include/nxrt/display_plan.h"


def block_after(text: str, marker: str) -> str:
    start = text.find(marker)
    if start < 0:
        raise AssertionError("missing source block: %s" % marker)
    open_index = text.find("{", start)
    if open_index < 0:
        raise AssertionError("missing opening brace after %s" % marker)
    depth = 0
    for index in range(open_index, len(text)):
        char = text[index]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
    raise AssertionError("unbalanced source block: %s" % marker)


def expect(condition: bool, message: str, checks: list[str]) -> None:
    if not condition:
        raise AssertionError(message)
    checks.append(message)


def main() -> int:
    for path in (BOOT_SOURCE, WARDROBE_CPP, WARDROBE_H, PLAY_TYPES, DISPLAY_PLAN):
        if not path.is_file():
            raise AssertionError("missing input: %s" % path)

    source = BOOT_SOURCE.read_text(encoding="utf-8")
    wardrobe = WARDROBE_CPP.read_text(encoding="utf-8")
    wardrobe_h = WARDROBE_H.read_text(encoding="utf-8")
    play_types = PLAY_TYPES.read_text(encoding="utf-8")
    display_plan = DISPLAY_PLAN.read_text(encoding="utf-8")
    checks: list[str] = []

    for symbol in ("is_handheld_mode", "handheld_render_base", "live_ultrawide_wanted"):
        expect(symbol in display_plan, "display_plan.h defines %s" % symbol, checks)

    resolve_block = block_after(source, "static Xc2RenderIntent resolve_xc2_render_intent()")
    handheld_block = block_after(resolve_block, "if (handheld)")
    expect("handheld_render_base()" in handheld_block, "handheld intent uses handheld_render_base()", checks)
    expect(
        resolve_block.find("if (handheld)") < resolve_block.find("ultrawide_base_size"),
        "handheld intent returns before the docked ultrawide branch",
        checks,
    )
    expect(
        resolve_block.find("if (handheld)") < resolve_block.find("config_get_str(\"am\", \"resolution\""),
        "handheld intent returns before reading the docked [am] resolution",
        checks,
    )

    live_block = block_after(source, "static bool xc2_live_res_apply(")
    expect(
        "is_handheld_mode(" in live_block and "live_ultrawide_wanted(handheld, ultrawide_auto, out_w, out_h)" in live_block,
        "live resolution apply skips ultrawide in handheld mode",
        checks,
    )

    defaults_block = block_after(source, "static const nxrt::play::GameDefaults& xc2_play_defaults()")
    reserve_at = defaults_block.find("combined_choices.reserve(wardrobe_count + draw_count);")
    wardrobe_insert = defaults_block.find(
        "if (wardrobe_choices) combined_choices.insert(combined_choices.end(), wardrobe_choices, wardrobe_choices + wardrobe_count);"
    )
    draw_insert = defaults_block.find(
        "if (draw_choices) combined_choices.insert(combined_choices.end(), draw_choices, draw_choices + draw_count);"
    )
    bind_at = defaults_block.find(
        "if (wardrobe_choices && wardrobe_count > 0) xc2::wardrobe::bind_f1_choices(combined_choices.data(), wardrobe_count);"
    )
    choices_at = defaults_block.find("g.choices = combined_choices.empty()")
    expect(reserve_at >= 0, "play defaults reserves the combined choice vector", checks)
    expect(wardrobe_insert >= 0 and draw_insert >= 0, "play defaults inserts wardrobe then draw choices", checks)
    expect(bind_at >= 0, "play defaults binds the wardrobe choice slice", checks)
    expect(
        0 <= reserve_at < wardrobe_insert < draw_insert < bind_at < choices_at,
        "the wardrobe slice is bound after reserve and all inserts and before publishing g.choices",
        checks,
    )
    expect("publish_live_choice_rows" in play_types, "play_types.h defines publish_live_choice_rows", checks)
    row_copy = block_after(play_types, "inline size_t publish_live_choice_rows(")
    fence_at = row_copy.find("std::atomic_thread_fence(std::memory_order_release);")
    count_at = row_copy.find("to.option_count = from.option_count;")
    expect(0 <= fence_at < count_at, "row copy publishes option_count after a release fence", checks)

    expect(
        re.search(r"void\s+bind_f1_choices\s*\(\s*nxrt::play::GameChoice\*\s+dst,\s*unsigned\s+count\s*\)\s*;", wardrobe_h)
        is not None,
        "xc2_wardrobe.h declares bind_f1_choices",
        checks,
    )
    sync_block = block_after(wardrobe, "void sync_bound_f1_choices()")
    expect(
        "publish_live_choice_rows(g_bound_f1_choices, g_bound_f1_count, g_f1_rows->rows.data()" in sync_block,
        "wardrobe sync copies the live F1 rows into the bound slice",
        checks,
    )
    publish_block = block_after(wardrobe, "void publish_mod_options() {")
    expect("sync_bound_f1_choices();" in publish_block, "publish_mod_options syncs the bound F1 rows", checks)
    bind_block = block_after(wardrobe, "void bind_f1_choices(")
    expect(
        "g_bound_f1_choices = dst;" in bind_block
        and "g_bound_f1_count = count;" in bind_block
        and "sync_bound_f1_choices();" in bind_block,
        "bind_f1_choices records the slice and syncs it",
        checks,
    )

    print("test_boot_display_wardrobe_source: %d checks passed" % len(checks))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print("FAIL: %s" % error, file=sys.stderr)
        raise SystemExit(1)
