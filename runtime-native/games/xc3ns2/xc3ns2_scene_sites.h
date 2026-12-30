// SPDX-License-Identifier: GPL-3.0-or-later
// The XC3 3.0.0 scene-management and high-rate hook sites, as four-byte words at fixed offsets in
// `main`.
//
// Every word below was read out of the *patched* ExeFS main
// (Build ID D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1, UNBURGER IPS applied) and compared
// with the unpatched dump; the words are identical in both. A future recomp definition, a wrong
// ExeFS or a patch that moved a site therefore fails the check instead of binding a hook to an
// unrelated instruction. The check is read-only (mem::is_mapped + a word read).
//
// The table is header-only so the runtime and the hermetic tests describe the same facts.
#pragma once

#include <cstdint>

namespace nxrt::games::xc3ns2 {

struct SceneSiteWord {
    uint64_t offset;    // offset in main
    uint32_t word;      // the instruction word at that offset
    const char* name;   // the callback the host binds there / the function it guards
};

// main+0x148d400 is the per-frame loop body (`while (f_710148d400())` in f_7101481500); play
// mode's single frame-boundary hook, not a scene hook. The seven scene sites follow the
// reference order: target creation, timing feedback, scene size, alternate resize, scene-size
// writer, reconstruction output, full-size effects.
inline constexpr SceneSiteWord kSceneSiteWords[] = {
    {0x148d400, 0xd503237f, "frame_update"},                  // pacibsp; f_710148d400 entry
    {0x0fec414, 0x29430d02, "pin_target_creation"},           // ldp w2, w3, [x8, #0x18]
    {0x0fed068, 0x29451103, "disable_timing_feedback"},       // ldp w3, w4, [x8, #0x28]
    {0x0fed098, 0x2a0002a8, "keep_scene_size"},               // orr w8, w21, w0
    {0x0fed180, 0x2d430500, "pin_alternate_resize"},          // ldp s0, s1, [x8, #0x18]
    {0x1079770, 0x396abc08, "write_scene_size[0]"},           // ldrb w8, [x0, #0xaaf]; f_7101079770 entry
    {0x1079774, 0x7100051f, "write_scene_size[1]"},           // cmp w8, #1
    {0x1079778, 0x540002a1, "write_scene_size[2]"},           // b.ne #0x10797cc
    {0x107977c, 0xbd400020, "write_scene_size[3]"},           // ldr s0, [x1]
    {0x10749ac, 0x540007e0, "check_reconstruction_output"},   // b.eq #0x1074aa8
    {0x107a170, 0x39719808, "use_full_size_effects[0]"},      // ldrb w8, [x0, #0xc66]; f_710107a170 entry
    {0x107a174, 0x52800029, "use_full_size_effects[1]"},      // mov w9, #1
    {0x107a178, 0x0a280120, "use_full_size_effects[2]"},      // bic w0, w9, w8, lsl #0
    {0x107a17c, 0xd65f03c0, "use_full_size_effects[3]"},      // ret
};

// The Halton(2,3) sub-pixel jitter getter: x0 = object (frame index at +0x4c), x8 = the two floats it writes. Kept out of the
// scene table: it does not depend on the scene pin, and a mismatch here must not cost the scene hooks.
inline constexpr SceneSiteWord kJitterSite = {0x1074d20, 0xb9404c09, "camera_jitter"};   // ldr w9, [x0, #0x4c]

// The display refresh period, a virtual that returns the constant 1/60 s. The game's own frame limiter and the length of its
// logic step (period x interval) both ask it, so answering it sets the frame rate and keeps the game's speed. The limiter loop
// has two call sites; every other caller wants the logic step. The GPU load calculation makes two calls of its own; the
// optional scene-quality pin answers those near zero instead of the frame period.
inline constexpr SceneSiteWord kFramePeriodSite = {0x1455cc0, 0x52911128, "frame_period"};   // mov w8, #0x8889
inline constexpr uint64_t kLimiterReturns[] = {0x1443394, 0x1443410};
inline constexpr uint64_t kGpuLoadReturns[] = {0x1442da0, 0x1442db8};

// Code that never steps by less than 1/60 s, or counts frames, and so runs too fast above 60 fps. The release-queue hook only
// paces its countdown at high rates; at 60 fps and below its callback leaves the stock code untouched.
inline constexpr SceneSiteWord kFastRateSites[] = {
    {0x143d4e0, 0xf0003648, "frame_rate"},          // adrp x8; returns the game's frame rate (30 or 60)
    {0x0010cc4, 0x1e220100, "layout_step"},         // scvtf s0, w8; w8 = 60 / interval, the shortest step the layouts take
    {0x11496a4, 0x1e210800, "effect_step"},         // fmul s0, s0, s1; s1 = measured frame time, at least 1/60 s
    {0x0063380, 0xd503237f, "release_queue"},       // pacibsp; frees scene data a few calls after its last use
};

// Returns the first site whose `read(offset)` word differs from the table, or nullptr. `read`
// must return 0 for an unreadable address (every expected word is nonzero, so that is a
// mismatch). Pure and header-only: the runtime passes a mem::is_mapped + memcpy reader, the
// tests a fixed map.
template <typename Read>
const char* verify_scene_sites(Read read) {
    for (const SceneSiteWord& site : kSceneSiteWords)
        if (read(site.offset) != site.word) return site.name;
    return nullptr;
}

// The same check for the frame-period and high-rate sites. The runtime installs none of these hooks unless the whole table
// matches and the main build id is the XC3 3.0.0 build.
template <typename Read>
const char* verify_high_rate_sites(Read read) {
    if (read(kFramePeriodSite.offset) != kFramePeriodSite.word) return kFramePeriodSite.name;
    for (const SceneSiteWord& site : kFastRateSites)
        if (read(site.offset) != site.word) return site.name;
    return nullptr;
}

}  // namespace nxrt::games::xc3ns2
