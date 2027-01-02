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

#include <cmath>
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
    {0x0010cd0, 0x1e201821, "layout_step"},         // fdiv s1, s1, s0; s0 = 60 / interval, the shortest step the layouts take
    {0x11496a4, 0x1e210800, "effect_step"},         // fmul s0, s0, s1; s1 = measured frame time, at least 1/60 s
    {0x0063380, 0xd503237f, "release_queue"},       // pacibsp; frees scene data a few calls after its last use
};

// The per-frame update of a map object's animation clip, a virtual: x0 = the clip. The logic sets the clip's time on its 30 Hz tick, and
// this update shows that time unchanged until the next tick, where the game blends its other animations between two ticks.
inline constexpr SceneSiteWord kClipUpdateSite = {0x10d36e0, 0xd503237f, "clip_update"};   // pacibsp

// The update of a model for one frame, virtuals: x0 = the model. The first is for models on screen.
inline constexpr SceneSiteWord kModelUpdateSites[] = {
    {0x1030c10, 0xd503237f, "model_update"},         // pacibsp
    {0x1031870, 0xd503237f, "model_update_hidden"},  // pacibsp
};

// Fixed words in the main image that the animation blending reads: the current frame rate, the
// current tick slot, and the tick flag and remaining fraction of the logic step.
inline constexpr uint64_t kFrameRateWordOffset = 0x1b089a0;
inline constexpr uint64_t kTickSlotOffset = 0x1b408e0;
inline constexpr uint64_t kTickFlagOffset = 0x1be6c9b;
inline constexpr uint64_t kTickFractionOffset = 0x1be6c9c;

// The clip time to show between two ticks: `from` and `to` are the times set on them, `ticks` how far the frame is from the first to the
// second (a little above 1 on the frame that ran the next tick), `length` the clip's length in the same unit, for a clip that loops.
// Non-finite inputs and negative lengths leave `from` unchanged.
inline float clip_time_between(float from, float to, float ticks, float length) {
    if (!std::isfinite(from) || !std::isfinite(to) || !std::isfinite(ticks) || !std::isfinite(length) || length < 0.0f) return from;
    float step = to - from;
    if (length > 0.0f && step < -0.5f * length) step += length;
    if (length > 0.0f && step > 0.5f * length) step -= length;
    if (step > 8.0f || step < -8.0f) return from;   // a jump to another place, not motion: a tick is one frame of the clip at normal speed
    float time = from + step * ticks;
    if (length > 0.0f && time >= length) time = to < from ? time - length : length;
    if (time < 0.0f) time = to > from && length > 0.0f ? time + length : 0.0f;
    if (!std::isfinite(time)) return from;
    return time;
}

// Values the logic sets on a model on its 30 Hz tick: how far a weapon has appeared, glows, tints. Each group is a ring of three ticks and,
// after it, the copy on display. A record has one "set" bit per value; the model update copies the values that are set to the copy on display
// and clears the bits.
struct TickField {
    uint8_t bit;       // its "set" bit
    uint8_t floats;    // 1, or 3 or 4 for a vector
    uint16_t offset;   // in the record
};
struct TickRing {
    uint16_t pointer;   // where [model+0x30] points at the ring
    uint16_t stride;    // the size of a record
    uint16_t flags;     // the "set" bits, in the record
    uint8_t bits;       // how many there are
    bool parts;         // one ring per part of the model ([[model+0x30]+0x20]+0x95 of them), one after the other
    const TickField* fields;
    int count;
};
inline constexpr TickField kTickA[] = {{0, 3, 0x0}, {1, 1, 0xc}, {2, 1, 0x10}, {3, 1, 0x14}, {4, 1, 0x18}, {5, 1, 0x1c}};
inline constexpr TickField kTickAppear[] = {
    {0, 1, 0x0},   {2, 1, 0x8},   {3, 1, 0xc},   {4, 1, 0x10},  {5, 1, 0x14},  {6, 1, 0x18},  {7, 1, 0x1c},  {8, 1, 0x20},  {9, 1, 0x24},
    {10, 3, 0x30}, {11, 1, 0x40}, {12, 1, 0x44}, {13, 3, 0x48}, {14, 1, 0x54}, {15, 3, 0x58}, {16, 3, 0x64}, {17, 1, 0x70}, {19, 1, 0x78},
    {20, 1, 0x7c}, {21, 1, 0x80}, {22, 1, 0x84}, {23, 1, 0x88}, {24, 1, 0x8c}, {25, 1, 0x90}, {26, 1, 0x94}, {27, 3, 0x98}, {28, 1, 0xa4},
    {29, 1, 0xa8}, {30, 1, 0xac}, {31, 1, 0xb0}, {32, 1, 0xb4}, {33, 1, 0xb8}, {34, 1, 0xbc}, {35, 1, 0xc0}, {36, 1, 0xc4}, {37, 1, 0xc8},
    {38, 3, 0xcc}, {39, 3, 0xd8}, {40, 3, 0xe4}, {41, 1, 0xf0}, {42, 1, 0xf4}, {43, 1, 0xf8}, {44, 1, 0xfc}};
inline constexpr TickField kTickC[] = {
    {0, 1, 0x0},   {1, 1, 0x4},   {2, 1, 0x8},   {3, 1, 0xc},   {4, 1, 0x10},  {5, 1, 0x14},  {6, 1, 0x18},
    {7, 1, 0x1c},  {8, 1, 0x20},  {9, 1, 0x24},  {10, 1, 0x28}, {11, 1, 0x2c}, {12, 1, 0x30}, {13, 1, 0x34},
    {14, 1, 0x38}, {15, 1, 0x3c}, {16, 1, 0x40}, {17, 4, 0x44}, {18, 1, 0x54}, {20, 3, 0x60}, {21, 3, 0x70}};
inline constexpr TickField kTickD[] = {{0, 3, 0x0},  {1, 3, 0x10}, {2, 1, 0x20}, {3, 1, 0x24}, {4, 1, 0x28},
                                       {5, 1, 0x2c}, {8, 3, 0x38}, {9, 1, 0x44}, {10, 1, 0x48}};
inline constexpr TickField kTickE[] = {
    {0, 1, 0x0},   {1, 1, 0x4},   {2, 1, 0x8},   {3, 1, 0xc},   {4, 1, 0x10},  {5, 1, 0x14},  {6, 1, 0x18},  {7, 1, 0x1c},  {8, 1, 0x20}, {9, 1, 0x24},
    {10, 1, 0x28}, {11, 1, 0x2c}, {12, 1, 0x30}, {13, 1, 0x34}, {14, 1, 0x38}, {15, 1, 0x3c}, {16, 4, 0x40}, {17, 4, 0x50}, {18, 4, 0x60}};
inline constexpr TickField kTickF[] = {
    {0, 3, 0x0},  {1, 3, 0x10}, {2, 3, 0x20}, {3, 4, 0x30},  {4, 4, 0x40},  {5, 1, 0x50},  {6, 1, 0x54},  {7, 1, 0x58},  {8, 1, 0x5c},
    {9, 1, 0x60}, {10, 1, 0x64}, {11, 1, 0x68}, {12, 1, 0x6c}, {13, 1, 0x70}, {14, 1, 0x74}, {15, 1, 0x78}, {16, 1, 0x7c}};
template <int N> constexpr TickRing tick_ring(uint16_t pointer, uint16_t stride, uint16_t flags, uint8_t bits, bool parts, const TickField (&fields)[N]) {
    return {pointer, stride, flags, bits, parts, fields, N};
}
inline constexpr TickRing kTickRings[] = {
    tick_ring(0x1e8, 0x24, 0x20, 6, false, kTickA),          // applied by main+0x103fd40
    tick_ring(0x1f0, 0x110, 0x100, 45, true, kTickAppear),   // main+0x103fe20; its first value is how far the model has appeared, 0 to 1
    tick_ring(0x1f8, 0x90, 0x80, 22, false, kTickC),         // main+0x10402c0
    tick_ring(0x208, 0x60, 0x50, 11, false, kTickD),         // main+0x1040480
    tick_ring(0x200, 0x78, 0x70, 19, false, kTickE),         // main+0x10405e0
    tick_ring(0x218, 0xa0, 0x90, 23, false, kTickF),         // main+0x10407c0
};

// Non-finite inputs or results leave `from` unchanged. Values that are not sensible numbers
// (an integer, a "not set" mark) also leave `from` unchanged.
inline float tick_value_between(float from, float to, float ticks) {
    if (!std::isfinite(from) || !std::isfinite(to) || !std::isfinite(ticks)) return from;
    const auto number = [](float v) { return v == 0.0f || (v > 1e-20f && v < 1e7f) || (v < -1e-20f && v > -1e7f); };
    if (!number(from) || !number(to)) return from;
    const float value = from + (to - from) * ticks;
    if (!std::isfinite(value)) return from;
    if (from < 0.0f || to < 0.0f || value < 0.0f) return from < 0.0f || to < 0.0f ? value : 0.0f;
    return from <= 1.0f && to <= 1.0f && value > 1.0f ? 1.0f : value;   // an amount stays an amount
}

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
