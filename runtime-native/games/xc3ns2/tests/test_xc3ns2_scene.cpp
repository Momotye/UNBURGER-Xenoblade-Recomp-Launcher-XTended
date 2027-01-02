// SPDX-License-Identifier: GPL-3.0-or-later
// Scene management for Xenoblade 3 (Switch 2 Edition): the effective-size arithmetic and the
// fail-predictably site check. No game data is read and no hook callback runs: the "guest" here is
// a host buffer the test fills with the instruction words documented in xc3ns2_scene_sites.h.
#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "api_dlss.h"
#include "nxrt/cheats.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/hooks.h"
#include "nxrt/module.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/nxmodule.h"
#include "nxrt/play.h"
#include "nxrt/render_quality.h"
#include "play/play_game.h"
#include "play/play_types.h"
#include "play/play_ui.h"

#include "xc3ns2_game.h"
#include "xc3ns2_scene_sites.h"
#include "test_framework.h"

NXTEST_GROUP(play_xc3_scene)

namespace {

using namespace nxrt::games::xc3ns2;

void check_size(SceneSize s, uint32_t w, uint32_t h) {
    CHECK_EQ(s.width, w);
    CHECK_EQ(s.height, h);
}

// The site table as a reader: the expected word for every documented offset, 0 elsewhere.
uint32_t expected_word(uint64_t offset) {
    for (const SceneSiteWord& site : kSceneSiteWords)
        if (site.offset == offset) return site.word;
    return 0;
}

struct HostImage {
    std::vector<uint8_t> bytes;
    explicit HostImage(size_t size) : bytes(size, 0) {}
    uint64_t base() const { return reinterpret_cast<uint64_t>(bytes.data()); }
    void put(uint64_t offset, uint32_t word) { std::memcpy(bytes.data() + offset, &word, sizeof word); }
    template <typename T> void store(uint64_t offset, T value) {
        std::memcpy(bytes.data() + offset, &value, sizeof value);
    }
    template <typename T> T load(uint64_t offset) const {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof value);
        return value;
    }
};

void fill_scene_sites(HostImage& image, bool with_jitter) {
    for (const SceneSiteWord& site : kSceneSiteWords) image.put(site.offset, site.word);
    if (with_jitter) image.put(kJitterSite.offset, kJitterSite.word);
}

void fill_high_rate_sites(HostImage& image) {
    image.put(kFramePeriodSite.offset, kFramePeriodSite.word);
    for (const SceneSiteWord& site : kFastRateSites) image.put(site.offset, site.word);
}

void fill_animation_sites(HostImage& image) {
    image.put(kClipUpdateSite.offset, kClipUpdateSite.word);
    for (const SceneSiteWord& site : kModelUpdateSites) image.put(site.offset, site.word);
}

uint32_t expected_high_rate_word(uint64_t offset) {
    if (offset == kFramePeriodSite.offset) return kFramePeriodSite.word;
    for (const SceneSiteWord& site : kFastRateSites)
        if (site.offset == offset) return site.word;
    return 0;
}

void original_frame_period(::Ctx*) {}

int g_clip_calls = 0;
float g_clip_seen = 0.0f;
uint64_t g_clip_reenter_addr = 0;
int g_clip_reenter_result = -1;
void original_clip_update(::Ctx* c) {
    ++g_clip_calls;
    if (g_clip_reenter_addr) g_clip_reenter_result = nx_hook_entry(c, g_clip_reenter_addr);
    if (!c || !c->x[0]) return;
    std::memcpy(&g_clip_seen, reinterpret_cast<const void*>(c->x[0] + 0x64), sizeof g_clip_seen);
}

int g_model_calls[2] = {0, 0};
float g_model_seen_from = 0.0f;
float g_model_seen_factor = -1.0f;
uint64_t g_model_reenter_addr = 0;
int g_model_reenter_result = -1;
void original_model_update0(::Ctx* c) {
    ++g_model_calls[0];
    if (g_model_reenter_addr) g_model_reenter_result = nx_hook_entry(c, g_model_reenter_addr);
    if (!c || !c->x[0]) return;
    uint64_t data = 0;
    std::memcpy(&data, reinterpret_cast<const void*>(c->x[0] + 0x30), sizeof data);
    if (data) {
        uint64_t ring = 0;
        std::memcpy(&ring, reinterpret_cast<const void*>(data + 0x1e8), sizeof ring);
        if (ring) std::memcpy(&g_model_seen_from, reinterpret_cast<const void*>(ring + 0xc), sizeof g_model_seen_from);
    }
    uint64_t state = 0;
    std::memcpy(&state, reinterpret_cast<const void*>(c->x[0] + 0x78), sizeof state);
    if (state) std::memcpy(&g_model_seen_factor, reinterpret_cast<const void*>(state + 0x70), sizeof g_model_seen_factor);
}
void original_model_update1(::Ctx* c) {
    ++g_model_calls[1];
    if (!c || !c->x[0]) return;
    uint64_t state = 0;
    std::memcpy(&state, reinterpret_cast<const void*>(c->x[0] + 0x78), sizeof state);
    if (state) std::memcpy(&g_model_seen_factor, reinterpret_cast<const void*>(state + 0x70), sizeof g_model_seen_factor);
}

// The lifter calls the entry hook first and runs the lifted body only when it returns 0. A nonzero
// return means the hook already ran the original update itself.
int run_clip_update(::Ctx* c, uint64_t addr) {
    if (nx_hook_entry(c, addr)) return 1;
    original_clip_update(c);
    return 0;
}
int run_model_update0(::Ctx* c, uint64_t addr) {
    if (nx_hook_entry(c, addr)) return 1;
    original_model_update0(c);
    return 0;
}
int run_model_update1(::Ctx* c, uint64_t addr) {
    if (nx_hook_entry(c, addr)) return 1;
    original_model_update1(c);
    return 0;
}

// Restores the recorded main build id after a test changes it.
struct BuildIdGuard {
    std::string previous = nxrt::cheats::main_build_id();
    explicit BuildIdGuard(const char* build_id) { nxrt::cheats::register_main_nso(build_id, 0); }
    ~BuildIdGuard() { nxrt::cheats::register_main_nso(previous, 0); }
};

constexpr const char* kXc3BuildId = "d93b70bcb9347c11c815f29b6f18bda0c4acbef1";

double close_to(double a, double b, double eps = 1e-9) { return std::fabs(a - b) <= eps; }

// An NSO0 image with one uncompressed text segment of `text_size` bytes and the XC3 build id in its
// header. The text bytes in the returned file start at 0x100.
std::vector<uint8_t> synthetic_nso(size_t text_size) {
    std::vector<uint8_t> nso(0x100 + text_size, 0);
    auto put32 = [](std::vector<uint8_t>& v, size_t at, uint32_t value) { std::memcpy(v.data() + at, &value, sizeof value); };
    std::memcpy(nso.data(), "NSO0", 4);
    put32(nso, 0x0c, 0);                      // segments stored uncompressed
    put32(nso, 0x10, 0x100);                  // text file offset
    put32(nso, 0x14, 0);
    put32(nso, 0x18, static_cast<uint32_t>(text_size));
    put32(nso, 0x60, static_cast<uint32_t>(text_size));
    put32(nso, 0x20, static_cast<uint32_t>(0x100 + text_size));   // empty ro segment after text
    put32(nso, 0x24, static_cast<uint32_t>(text_size));
    put32(nso, 0x64, 0);
    put32(nso, 0x30, static_cast<uint32_t>(0x100 + text_size));   // empty data segment
    put32(nso, 0x34, static_cast<uint32_t>(text_size));
    put32(nso, 0x68, 0);
    put32(nso, 0x3c, 0);
    for (size_t i = 0; i < 20; ++i) {
        const auto hex = [](char c) -> unsigned { return c >= '0' && c <= '9' ? static_cast<unsigned>(c - '0') : static_cast<unsigned>(c - 'a' + 10); };
        nso[0x40 + i] = static_cast<uint8_t>((hex(kXc3BuildId[2 * i]) << 4) | hex(kXc3BuildId[2 * i + 1]));
    }
    return nso;
}

}  // namespace

// The XC3 factory display settings keep the stock 60 fps limit and leave the scene-quality pin off.
NXTEST(xc3_display_defaults_are_stock_60_and_pin_off) {
    nxrt::config_clear();
    const nxrt::play::Settings defaults = nxrt::play::default_settings();
    CHECK_EQ(defaults.display.fps_cap, -1);
    CHECK(!defaults.display.pin_scene_quality);
    CHECK(!defaults.display.render_above_1080p);
    CHECK(nxrt::play::resolve_steps_at_frame_limit_hz(defaults.display.fps_cap, false) == 60.0);
    CHECK(nxrt::play::resolve_steps_at_frame_limit_hz(defaults.display.fps_cap, true) == 60.0);
}

// The share is of the output width and height, rounded to 4-texel groups, floored at 0.5x for the
// DLSS network, then capped at 1920x1080. Console (0) means "no pin".
NXTEST(scene_math_1080p_2160p_and_720p) {
    check_size(scene_size_for(1920, 1080, 1.0), 1920, 1080);                  // native
    check_size(scene_size_for(1920, 1080, 2.0 / 3.0), 1280, 720);             // quality
    check_size(scene_size_for(1920, 1080, 0.58), 1112, 628);                  // balanced
    check_size(scene_size_for(1920, 1080, 0.5), 960, 540);                    // performance
    check_size(scene_size_for(1920, 1080, 1.0 / 3.0), 960, 540);              // ultra performance: DLSS floor
    check_size(scene_size_for(1920, 1080, 0.0), 0, 0);                        // console: the guest sizes itself

    check_size(scene_size_for(3840, 2160, 1.0), 1920, 1080);                  // native 4K: guest clamp
    check_size(scene_size_for(3840, 2160, 2.0 / 3.0), 1920, 1080);            // quality 4K: 2560x1440 clamped
    check_size(scene_size_for(3840, 2160, 0.5), 1920, 1080);                  // performance 4K
    check_size(scene_size_for(3840, 2160, 1.0 / 3.0), 1920, 1080);            // ultra 4K: 0.5x floor of 4K

    check_size(scene_size_for(1280, 720, 1.0), 1280, 720);                    // native 720p
    check_size(scene_size_for(1280, 720, 0.5), 640, 360);                      // performance 720p
    check_size(scene_size_for(0, 1080, 1.0), 0, 0);                           // no output: nothing to pin
}

NXTEST(site_table_matches_the_patched_3_0_0_main) {
    CHECK(verify_scene_sites(&expected_word) == nullptr);
}

NXTEST(a_moved_site_is_reported_by_name) {
    auto moved = [](uint64_t offset) {
        return offset == 0x107a170 ? uint32_t{0xd65f03c0} : expected_word(offset);   // "ret", not the entry word
    };
    const char* bad = verify_scene_sites(moved);
    CHECK(bad != nullptr);
    CHECK(std::strcmp(bad, "use_full_size_effects[0]") == 0);
}

// An unmapped base must be refused, never dereferenced: the reader treats unreadable bytes as 0.
NXTEST(verify_refuses_unmapped_memory) {
    HostImage page(4096);
    const char* bad = verify_guest_sites(page.base());
    CHECK(bad != nullptr);
    CHECK(std::strcmp(bad, "frame_update") == 0);   // the table's first site
}

// The install is all-or-nothing: a mismatch registers no hook at all and publishes no size.
NXTEST(install_scene_hooks_binds_nothing_on_a_mismatch) {
    HostImage page(4096);
    const uint64_t base = page.base();
    const size_t before = nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline);
    nxrt::gfx::tuning().fixed_scene_width.store(0);
    nxrt::gfx::tuning().fixed_scene_height.store(0);
    CHECK(!install_scene_hooks(base, {1920, 1080}));
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), before);
    CHECK_EQ(nxrt::hook_count_at(base + 0x1079770, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::gfx::tuning().fixed_scene_width.load(), 0);
    CHECK_EQ(nxrt::gfx::tuning().fixed_scene_height.load(), 0);
}

// The core table carries the play table in a graphics build: the boot registers the core part, so the
// play table must be reachable from it, and play mode needs exactly one frame boundary.
NXTEST(core_info_carries_the_play_table_and_one_frame_boundary) {
    const nxrt::game::Info& core = core_info();
    const nxrt::game::Info& full = full_info();
    CHECK(core.play != nullptr);
    CHECK(core.play == full.play);
    CHECK_EQ(core.play->frame_update, kFrameUpdate);
    CHECK(core.play->fixed_render_resolution);
    CHECK(core.play->steps_at_frame_limit);
    CHECK(core.play->high_rate_ready != nullptr);
    CHECK(core.play->scene_quality_pin);
    CHECK(core.play->render_above_1080p);
    CHECK(core.play->install_render != nullptr);
    CHECK(core.play->remove != nullptr);
}

// With the eight words in place the seven callbacks are bound at their own addresses (five inline,
// two function entries) and removed again without residue.
NXTEST(install_scene_hooks_binds_the_seven_sites_when_verified) {
    HostImage image(0x148d404);
    for (const SceneSiteWord& site : kSceneSiteWords) image.put(site.offset, site.word);
    const uint64_t base = image.base();
    CHECK(verify_guest_sites(base) == nullptr);
    CHECK(install_scene_hooks(base, {1920, 1080}));
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fed068, nxrt::HookKind::Inline), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fed098, nxrt::HookKind::Inline), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fed180, nxrt::HookKind::Inline), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x1079770, nxrt::HookKind::Entry), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x10749ac, nxrt::HookKind::Inline), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x107a170, nxrt::HookKind::Entry), 1u);
    remove_scene_hooks();
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 0u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x1079770, nxrt::HookKind::Entry), 0u);
}

// F1 lists the sizes XC3 renders: without the opt-in it is the 1920x1080-capped scene the game builds;
// with the opt-in the host renders that verified fixed scene at the requested share, larger or smaller.
NXTEST(the_play_table_reports_the_rendered_scene_sizes) {
    const auto& play = xc3_game_play();
    REQUIRE(play.scene_size != nullptr);
    nxrt::gfx::tuning().fixed_scene_width.store(0, std::memory_order_relaxed);
    nxrt::gfx::tuning().fixed_scene_height.store(0, std::memory_order_relaxed);
    int w = 0, h = 0;
    CHECK(play.scene_size(2560, 1440, 1.0, false, &w, &h));
    CHECK_EQ(w, 1920);
    CHECK_EQ(h, 1080);
    CHECK(play.scene_size(2560, 1440, 1.0, true, &w, &h));
    CHECK_EQ(w, 2560);
    CHECK_EQ(h, 1440);
    CHECK(play.scene_size(3840, 2160, 1.0, true, &w, &h));
    CHECK_EQ(w, 3840);
    CHECK_EQ(h, 2160);
    CHECK(play.scene_size(3840, 2160, 2.0 / 3.0, true, &w, &h));
    CHECK_EQ(w, 2560);
    CHECK_EQ(h, 1440);
    CHECK(play.scene_size(3840, 2160, 0.5, true, &w, &h));   // the scene already matches 0.5x of 4K
    CHECK_EQ(w, 1920);
    CHECK_EQ(h, 1080);
    CHECK(play.scene_size(1920, 1080, 1.0, true, &w, &h));
    CHECK_EQ(w, 1920);
    CHECK_EQ(h, 1080);
    CHECK(play.scene_size(2560, 1440, 0.5, true, &w, &h));
    CHECK_EQ(w, 1280);
    CHECK_EQ(h, 720);
    CHECK(play.scene_size(2560, 1440, 1.0 / 3.0, true, &w, &h));   // below the 0.5x the game builds: the host draws it smaller
    CHECK_EQ(w, 853);
    CHECK_EQ(h, 480);
    CHECK(play.scene_size(3840, 2160, 1.0 / 3.0, true, &w, &h));   // 4K at 1/3 from a 1080-line guest scene
    CHECK_EQ(w, 1280);
    CHECK_EQ(h, 720);
    CHECK(play.scene_size(1920, 1200, 1.0, true, &w, &h));   // tall: guest 1728x1080 scaled up
    CHECK_EQ(w, 1920);
    CHECK_EQ(h, 1200);
    const SceneSize guest_wide = scene_size_for(2560, 1080, 1.0);
    CHECK(play.scene_size(2560, 1080, 1.0, true, &w, &h));   // wide: keeps the guest scene's own aspect
    CHECK(w > 0 && w <= 2560);
    CHECK_EQ(h, 1080);
    CHECK(std::fabs(static_cast<double>(w) / h -
                    static_cast<double>(guest_wide.width) / guest_wide.height) < 0.01);
    CHECK(!play.scene_size(2560, 1440, 0.0, true, &w, &h));   // console: the game sizes itself
    CHECK(!play.scene_size(2560, 1440, 1.0, true, nullptr, &h));
    CHECK(!play.scene_size(2560, 1440, 1.0, true, &w, nullptr));
    CHECK(play.steps_at_frame_limit);
    CHECK(play.high_rate_ready != nullptr);
    CHECK(play.scene_quality_pin);
    CHECK(play.render_above_1080p);
}

// The preview uses the existing output-size policy and the production scene callback for both the
// default capped path and the explicit opt-in.
NXTEST(scene_size_choices_match_the_production_scene_size) {
    namespace play = nxrt::play;
    const auto& gp = xc3_game_play();
    REQUIRE(gp.scene_size != nullptr);
    auto& tuning = nxrt::gfx::tuning();
    const int saved_w = tuning.fixed_scene_width.load(std::memory_order_relaxed);
    const int saved_h = tuning.fixed_scene_height.load(std::memory_order_relaxed);
    tuning.fixed_scene_width.store(0, std::memory_order_relaxed);
    tuning.fixed_scene_height.store(0, std::memory_order_relaxed);
    int ow = 0, oh = 0, selected = -1;
    play::resolve_preview_output_size("", "auto", &ow, &oh);
    CHECK_EQ(ow, 1920);
    CHECK_EQ(oh, 1080);
    auto choices = play::scene_size_choices(&gp, ow, oh, 4, &selected);
    REQUIRE(choices.size() == 5u);
    CHECK_EQ(selected, 3);   // ultra performance shares the 0.5x DLSS floor with performance
    CHECK(choices[0].label == "1920x1080");
    CHECK(choices[1].label == "1280x720");
    CHECK(choices[2].label == "1112x628");
    CHECK(choices[3].label == "960x540");
    CHECK(choices[4].label == "Console (dynamic 720p)");
    CHECK_EQ(choices[0].preset, 0);
    CHECK_EQ(choices[1].preset, 1);
    CHECK_EQ(choices[2].preset, 2);
    CHECK_EQ(choices[3].preset, 3);
    CHECK_EQ(choices[4].preset, 5);

    play::resolve_preview_output_size("2560x1440", "auto", &ow, &oh);
    CHECK_EQ(ow, 2560);
    CHECK_EQ(oh, 1440);
    choices = play::scene_size_choices(&gp, ow, oh, 1, &selected);
    REQUIRE(choices.size() == 5u);
    CHECK_EQ(selected, 1);
    CHECK(choices[0].label == "1920x1080");   // default: native share is capped by the title
    CHECK(choices[1].label == "1708x960");
    CHECK(choices[2].label == "1484x836");
    CHECK(choices[3].label == "1280x720");
    CHECK(choices[4].label == "Console (dynamic 720p)");
    choices = play::scene_size_choices(&gp, ow, oh, 1, &selected, true);
    REQUIRE(choices.size() == 6u);
    CHECK_EQ(selected, 1);
    CHECK(choices[0].label == "2560x1440");
    CHECK(choices[1].label == "1708x960");
    CHECK(choices[2].label == "1484x836");
    CHECK(choices[3].label == "1280x720");
    CHECK(choices[4].label == "853x480");
    CHECK(choices[5].label == "Console (dynamic 720p)");

    play::resolve_preview_output_size("3840x2160", "auto", &ow, &oh);
    CHECK_EQ(ow, 3840);
    CHECK_EQ(oh, 2160);
    choices = play::scene_size_choices(&gp, ow, oh, 5, &selected);
    REQUIRE(choices.size() == 2u);
    CHECK_EQ(selected, 1);
    CHECK(choices[0].label == "1920x1080");
    CHECK_EQ(choices[0].preset, 0);
    CHECK(choices[1].label == "Console (dynamic 720p)");
    CHECK_EQ(choices[1].preset, 5);
    choices = play::scene_size_choices(&gp, ow, oh, 4, &selected, true);
    REQUIRE(choices.size() == 6u);
    CHECK_EQ(selected, 4);
    CHECK(choices[0].label == "3840x2160");
    CHECK(choices[1].label == "2560x1440");
    CHECK(choices[2].label == "2227x1253");
    CHECK(choices[3].label == "1920x1080");
    CHECK(choices[4].label == "1280x720");
    CHECK(choices[5].label == "Console (dynamic 720p)");
    CHECK_EQ(choices[5].preset, 5);

    // A running session keeps the guest scene it built at start-up: with the opt-in active the preview reports that scene
    // scaled to each preset (including down), matching the live render path rather than a fresh start at the preset.
    tuning.fixed_scene_width.store(1920, std::memory_order_relaxed);
    tuning.fixed_scene_height.store(1080, std::memory_order_relaxed);
    play::resolve_preview_output_size("2560x1440", "auto", &ow, &oh);
    choices = play::scene_size_choices(&gp, ow, oh, 1, &selected, true);
    REQUIRE(choices.size() == 6u);
    CHECK_EQ(selected, 1);
    CHECK(choices[0].label == "2560x1440");
    CHECK(choices[1].label == "1707x960");   // 1920x1080 guest scene * 8/9
    CHECK(choices[2].label == "1485x835");
    CHECK(choices[3].label == "1280x720");
    CHECK(choices[4].label == "853x480");
    CHECK(choices[5].label == "Console (dynamic 720p)");
    tuning.fixed_scene_width.store(0, std::memory_order_relaxed);
    tuning.fixed_scene_height.store(0, std::memory_order_relaxed);

    // Every fixed label equals the production scene size for its preset's share and opt-in state.
    for (const bool host : {false, true}) {
        play::resolve_preview_output_size("3840x2160", "auto", &ow, &oh);
        const auto list = play::scene_size_choices(&gp, ow, oh, 0, &selected, host);
        for (const play::SceneSizeChoice& c : list) {
            if (c.preset == 5) continue;
            int w = 0, h = 0;
            CHECK(gp.scene_size(ow, oh, play::kRenderQuality[c.preset].share, host, &w, &h));
            CHECK(c.label == std::to_string(w) + "x" + std::to_string(h));
        }
    }
    tuning.fixed_scene_width.store(saved_w, std::memory_order_relaxed);
    tuning.fixed_scene_height.store(saved_h, std::memory_order_relaxed);
    CHECK(play::scene_size_choices(nullptr, 1920, 1080, 0, &selected).empty());
    play::GamePlay no_callback;
    CHECK(play::scene_size_choices(&no_callback, 1920, 1080, 0, &selected).empty());
}

// A saved console preset survives an F1 hydration/restart for XC3: the scene hooks read raw console dynamic resolution, and
// the F1 scene-size list selects its Console row. A fixed-scene title without console support keeps the native fallback.
NXTEST(console_preset_survives_restart_and_selects_the_console_row) {
    nxrt::config_clear();
    nxrt::config_load_string("[am]\nresolution = 1920x1080\n[upscale]\nrender_quality = console\n");
    const nxrt::game::Info* previous = nxrt::game::current();
    nxrt::game::set_current(&full_info());
    const nxrt::play::Game3dSettings hydrated = nxrt::play::hydrate_game3d_from_config();
    CHECK_EQ(hydrated.res_preset, 5);
    CHECK_EQ(nxrt::config_get_str("upscale", "render_quality", ""), std::string("console"));
    int selected = -1;
    const auto choices = nxrt::play::scene_size_choices(&xc3_game_play(), 1920, 1080, hydrated.res_preset, &selected);
    REQUIRE(selected >= 0 && static_cast<size_t>(selected) < choices.size());
    CHECK_EQ(choices[static_cast<size_t>(selected)].preset, 5);
    CHECK(choices[static_cast<size_t>(selected)].label == "Console (dynamic 720p)");

    nxrt::play::GamePlay fixed_without_console;
    fixed_without_console.fixed_render_resolution = true;
    nxrt::game::Info other;
    other.play = &fixed_without_console;
    nxrt::game::set_current(&other);
    CHECK_EQ(nxrt::play::hydrate_game3d_from_config().res_preset, 0);
    nxrt::game::set_current(previous);
    nxrt::config_clear();
}

NXTEST(render_above_1080p_publishes_host_scale_only_when_opted_in_and_verified) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x148d404);
    fill_scene_sites(image, false);
    const uint64_t base = image.base();
    const auto& play = xc3_game_play();
    auto& tuning = nxrt::gfx::tuning();

    // Default off: the scene hooks still pin the title's 1920x1080 scene, but the host adds no scale.
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK_EQ(tuning.fixed_scene_width.load(), 1920);
    CHECK_EQ(tuning.fixed_scene_height.load(), 1080);
    CHECK(!tuning.fixed_scene_host_scale_enabled.load());
    {
        // Turning the restart-only opt-in on in F1 does not change this session's active host state.
        nxrt::play::Settings enable_opt_in;
        enable_opt_in.display.render_above_1080p = true;
        play.settings_changed(enable_opt_in);
        CHECK(!tuning.fixed_scene_host_scale_enabled.load());
    }
    play.remove();
    CHECK_EQ(tuning.fixed_scene_width.load(), 0);
    CHECK(!tuning.fixed_scene_host_scale_enabled.load());

    // Explicit opt-in on the verified build and scene sites enables the host scale and keeps the guest scene size.
    nxrt::play::DisplaySettings opt_in;
    opt_in.render_above_1080p = true;
    play.install_render(base, opt_in, 1280, 720);
    CHECK(tuning.fixed_scene_host_scale_enabled.load());
    CHECK_EQ(tuning.fixed_scene_width.load(), 1920);
    CHECK_EQ(tuning.fixed_scene_height.load(), 1080);
    CHECK(close_to(nxrt::fixed_scene_host_scale(1440, 1.0, 1080), 4.0 / 3.0, 1e-5));
    {
        nxrt::play::Settings reset_to_default;
        reset_to_default.display.render_above_1080p = false;
        play.settings_changed(reset_to_default);   // saved for the next start; this session keeps its start-up state
        CHECK(tuning.fixed_scene_host_scale_enabled.load());
    }
    play.remove();

    // A mismatching build id keeps the scene pin but leaves the host scale off.
    {
        BuildIdGuard wrong("1111111111111111111111111111111111111111");
        play.install_render(base, opt_in, 1280, 720);
        CHECK(!tuning.fixed_scene_host_scale_enabled.load());
        CHECK_EQ(tuning.fixed_scene_width.load(), 1920);
        play.remove();
    }

    // A failing scene site install leaves no hook or published scene state; a later good install recovers.
    HostImage bad(0x148d404);
    play.install_render(bad.base(), opt_in, 1280, 720);
    CHECK(!tuning.fixed_scene_host_scale_enabled.load());
    CHECK_EQ(tuning.fixed_scene_width.load(), 0);
    CHECK_EQ(nxrt::hook_count_at(bad.base() + 0x0fec414, nxrt::HookKind::Inline), 0u);
    play.install_render(base, opt_in, 1280, 720);
    CHECK(tuning.fixed_scene_host_scale_enabled.load());
    play.remove();

    // Console mode uses the game's own dynamic resolution and no host scale.
    nxrt::config_load_string("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = console\n");
    play.install_render(base, opt_in, 1280, 720);
    CHECK(!tuning.fixed_scene_host_scale_enabled.load());
    CHECK_EQ(tuning.fixed_scene_width.load(), 0);
    play.remove();

    nxrt::config_clear();
    nxrt::hooks_clear();
}

NXTEST(render_above_1080p_is_independent_of_the_frame_limit) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[am]\nresolution = 2560x1440\n[upscale]\nrender_quality = native\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x148d404);
    fill_scene_sites(image, false);
    const uint64_t base = image.base();
    const auto& play = xc3_game_play();
    nxrt::play::DisplaySettings opt_in;
    opt_in.render_above_1080p = true;
    for (const double hz : {30.0, 60.0, 144.0}) {
        nxrt::set_present_interval_hz(hz);
        play.install_render(base, opt_in, 1280, 720);
        CHECK(nxrt::gfx::tuning().fixed_scene_host_scale_enabled.load());
        int w = 0, h = 0;
        CHECK(play.scene_size(2560, 1440, 1.0, true, &w, &h));
        CHECK_EQ(w, 2560);
        CHECK_EQ(h, 1440);
        play.remove();
    }
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// The jitter hook is installed after the scene sites verify, handles only an explicit Off/bilinear
// upscaler, and guards every output pointer access.
NXTEST(jitter_hook_zeroes_only_when_upscaler_is_off_and_guards_the_output) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    HostImage image(0x148d404);
    fill_scene_sites(image, true);
    const uint64_t base = image.base();
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry) == 1u);

    struct Output {
        uint64_t value;
        uint64_t sentinel;
    } out{0x1122334455667788ull, 0xdeadbeefcafef00dull};
    ::Ctx c{};
    c.x[8] = reinterpret_cast<uint64_t>(&out);
    for (const char* off : {"off", "none", "spatial", "bilinear"}) {
        const std::string ini = std::string("[dlss]\nupscaler = ") + off + "\n";
        nxrt::config_load_string(ini.c_str());
        CHECK(nxrt::nvn::dlss_live_info().upscaler == "bilinear");
        out.value = 0x1122334455667788ull;
        out.sentinel = 0xdeadbeefcafef00dull;
        CHECK_EQ(nx_hook_entry(&c, base + kJitterSite.offset), 1);
        CHECK_EQ(out.value, 0ull);
        CHECK_EQ(out.sentinel, 0xdeadbeefcafef00dull);
    }
    for (const char* on : {"taau", "fsr3", "dlss", "auto", "unexpected"}) {
        const std::string ini = std::string("[dlss]\nupscaler = ") + on + "\n";
        nxrt::config_load_string(ini.c_str());
        CHECK(nxrt::nvn::dlss_live_info().upscaler != "bilinear");
        out.value = 0x1122334455667788ull;
        CHECK_EQ(nx_hook_entry(&c, base + kJitterSite.offset), 0);
        CHECK_EQ(out.value, 0x1122334455667788ull);
    }

    nxrt::config_load_string("[dlss]\nupscaler = bilinear\n");
    for (uint64_t bad : {uint64_t{0}, std::numeric_limits<uint64_t>::max() - 3, uint64_t{0x1000}}) {
        c.x[8] = bad;
        CHECK_EQ(nx_hook_entry(&c, base + kJitterSite.offset), 0);
    }
    void* ro = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(ro != nullptr);
    *static_cast<uint64_t*>(ro) = 0x123456789abcdef0ull;
    DWORD old = 0;
    REQUIRE(VirtualProtect(ro, 4096, PAGE_READONLY, &old) != 0);
    c.x[8] = reinterpret_cast<uint64_t>(ro);
    CHECK_EQ(nx_hook_entry(&c, base + kJitterSite.offset), 0);
    CHECK_EQ(*static_cast<uint64_t*>(ro), 0x123456789abcdef0ull);
    VirtualProtect(ro, 4096, PAGE_READWRITE, &old);
    VirtualFree(ro, 0, MEM_RELEASE);

    play.remove();
    CHECK_EQ(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry), 0u);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// A bad jitter site leaves the scene hooks installed without jitter; a bad scene site installs
// nothing; reinstalling replaces both without residue.
NXTEST(jitter_hook_falls_back_on_site_mismatch_and_leaves_no_partial_hooks) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    HostImage image(0x148d404);
    fill_scene_sites(image, false);
    const uint64_t base = image.base();
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK_EQ(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 1u);
    uint64_t out = 0x55;
    ::Ctx c{};
    c.x[8] = reinterpret_cast<uint64_t>(&out);
    nxrt::config_load_string("[dlss]\nupscaler = bilinear\n");
    CHECK_EQ(nx_hook_entry(&c, base + kJitterSite.offset), 0);
    CHECK_EQ(out, 0x55ull);
    play.remove();
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 0u);

    image.put(kJitterSite.offset, kJitterSite.word);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK_EQ(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry), 1u);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);   // replace, never duplicate
    CHECK_EQ(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry), 1u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 1u);
    play.remove();
    CHECK_EQ(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 0u);

    HostImage bad(0x148d404);
    bad.put(kJitterSite.offset, kJitterSite.word);
    play.install_render(bad.base(), nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK_EQ(nxrt::hook_count_at(bad.base() + 0x0fec414, nxrt::HookKind::Inline), 0u);
    CHECK_EQ(nxrt::hook_count_at(bad.base() + kJitterSite.offset, nxrt::HookKind::Entry), 0u);
    play.remove();

    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK_EQ(nxrt::hook_count_at(base + 0x0fec414, nxrt::HookKind::Inline), 0u);
    CHECK_EQ(nxrt::hook_count_at(base + kJitterSite.offset, nxrt::HookKind::Entry), 1u);
    play.remove();
    nxrt::config_clear();
    nxrt::hooks_clear();
}

NXTEST(release_queue_pacing_follows_the_configured_limit) {
    CHECK(!release_queue_pacing_active(30.0));
    CHECK(!release_queue_pacing_active(60.0));
    CHECK(release_queue_pacing_active(120.0));
    CHECK(release_queue_pacing_active(144.0));
    CHECK(release_queue_pacing_active(240.0));
    CHECK(!release_queue_pacing_active(0.0));
    CHECK(!release_queue_pacing_active(std::numeric_limits<double>::quiet_NaN()));
    CHECK(!release_queue_pacing_active(frame_limit_hz(120.0, true)));   // a film at a high limit is capped at 60
    CHECK(!release_queue_pacing_active(frame_limit_hz(30.0, true)));    // an explicit 30 fps limit stays 30
    // Slow samples still leave the configured 120 fps limit pacing the first fast burst.
    const float slow_ms[] = {50.0f, 50.0f, 50.0f, 50.0f, 50.0f};
    const double slow_period = frame_step_period(120.0, slow_ms, 5);
    CHECK(close_to(slow_period, 0.05));
    CHECK_EQ(high_rate_above_60(slow_period), 0);
    CHECK(release_queue_pacing_active(120.0));

    const uint64_t interval = 1000000000ull / 60ull;
    CHECK(!release_queue_hold(0, 0));
    CHECK(release_queue_hold(1000, 1000));
    CHECK(release_queue_hold(1000 + interval - 1, 1000));
    CHECK(!release_queue_hold(1000 + interval, 1000));
    CHECK(!release_queue_hold(1000 + 2 * interval, 1000));
    CHECK(!release_queue_hold(999, 1000));   // a backwards clock never holds a call
}

NXTEST(release_queue_pacing_uses_cap_transitions_and_resets) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x148d404);
    fill_high_rate_sites(image);
    const uint64_t base = image.base();
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    const uint64_t release = base + kFastRateSites[3].offset;
    ::Ctx rc{};
    nxrt::set_present_interval_hz(120.0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 1);
    CHECK_EQ(nx_hook_entry(&rc, release), 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 1);
    // A cap change resets the clock, so the first call at the new rate is not held by the previous interval.
    nxrt::set_present_interval_hz(60.0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    nxrt::set_present_interval_hz(120.0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 1);
    nxrt::set_present_interval_hz(30.0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    nxrt::set_present_interval_hz(240.0);
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 1);
    play.remove();
    // Reinstall starts with a fresh clock and the same original frame-period target.
    nxrt::set_present_interval_hz(120.0);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK_EQ(nx_hook_entry(&rc, release), 0);
    CHECK_EQ(nx_hook_entry(&rc, release), 1);
    play.remove();
    CHECK(!high_rate_ready());
    CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// The boot-order fixture: a synthetic NSO registers the 64-hex main build id (lower-cased, matched by
// its 40-hex prefix), the lifted module registration puts the frame-period function in fn_lookup, and
// play mode's install_render then binds the high-rate hooks, as play::start does after the module loop
// in the patched xb3_boot.cpp on both hosts.
NXTEST(high_rate_hooks_activate_through_the_module_load_register_play_order) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::modules_unload_all();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    const std::string previous_build_id = nxrt::cheats::main_build_id();
    nxrt::cheats::register_main_nso("", 0);

    constexpr uint64_t kBase = 0x7100000000ull;
    constexpr size_t kTextSize = 0x1455cc4;   // covers every high-rate site word
    std::vector<uint8_t> nso(0x100 + kTextSize, 0);
    auto put32 = [](std::vector<uint8_t>& v, size_t at, uint32_t value) { std::memcpy(v.data() + at, &value, sizeof value); };
    std::memcpy(nso.data(), "NSO0", 4);
    put32(nso, 0x0c, 0);                     // segments stored uncompressed
    put32(nso, 0x10, 0x100);                 // text file offset
    put32(nso, 0x14, 0);                     // text memory offset
    put32(nso, 0x18, static_cast<uint32_t>(kTextSize));
    put32(nso, 0x60, static_cast<uint32_t>(kTextSize));
    put32(nso, 0x20, static_cast<uint32_t>(0x100 + kTextSize));   // empty ro segment after text
    put32(nso, 0x24, static_cast<uint32_t>(kTextSize));
    put32(nso, 0x28, 0);
    put32(nso, 0x64, 0);
    put32(nso, 0x30, static_cast<uint32_t>(0x100 + kTextSize));   // empty data segment
    put32(nso, 0x34, static_cast<uint32_t>(kTextSize));
    put32(nso, 0x38, 0);
    put32(nso, 0x68, 0);
    put32(nso, 0x3c, 0);                     // bss
    // NSO0 build id at 0x40..0x60: the published 40-hex prefix in the first 20 bytes, zeros after it.
    for (size_t i = 0; i < 20; ++i) {
        const auto hex = [](char c) -> unsigned { return c >= '0' && c <= '9' ? static_cast<unsigned>(c - '0') : static_cast<unsigned>(c - 'a' + 10); };
        nso[0x40 + i] = static_cast<uint8_t>((hex(kXc3BuildId[2 * i]) << 4) | hex(kXc3BuildId[2 * i + 1]));
    }

    nxrt::LoadOptions opt;
    opt.name = "main";
    opt.base = kBase;
    std::string err;
    nxrt::Module* m = nxrt::module_load_nso_memory(nso.data(), nso.size(), opt, &err);
    if (!m) std::printf("    module load error: %s\n", err.c_str());
    REQUIRE(m != nullptr);
    CHECK_EQ(m->base(), kBase);
    const std::string registered = nxrt::cheats::main_build_id();
    CHECK_EQ(registered.size(), 64u);
    CHECK(registered.compare(0, 40, kXc3BuildId) == 0);
    CHECK(registered.compare(40, 24, std::string(24, '0')) == 0);

    // The module is mapped: write the expected instruction words and register the lifted functions.
    auto write_word = [](uint64_t at, uint32_t word) { std::memcpy(reinterpret_cast<void*>(at), &word, sizeof word); };
    write_word(kBase + kFramePeriodSite.offset, kFramePeriodSite.word);
    for (const SceneSiteWord& site : kFastRateSites) write_word(kBase + site.offset, site.word);
    const uint64_t frame_period_addr = kBase + kFramePeriodSite.offset;
    const FnEntry fns[] = {{frame_period_addr, &original_frame_period}};
    const NxModule nx = {"main", 0u, kBase, kBase + kTextSize, fns, 1, nullptr, 0, nullptr, 0, nullptr};
    REQUIRE(nxrt::nxmodule_register(m, &nx, nxrt::kAbiVersion).ok());
    CHECK(nxrt::fn_lookup(frame_period_addr) == &original_frame_period);

    const auto& play = xc3_game_play();
    play.install_render(kBase, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK(nxrt::fn_lookup(frame_period_addr) != &original_frame_period);
    ::Ctx c{};
    c.x[30] = kBase + kLimiterReturns[0];
    nxrt::set_present_interval_hz(120.0);
    nxrt::GuestFn installed = nxrt::fn_lookup(frame_period_addr);
    REQUIRE(installed != nullptr);
    installed(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));

    play.remove();
    CHECK(!high_rate_ready());
    CHECK(nxrt::fn_lookup(frame_period_addr) == &original_frame_period);
    nxrt::modules_unload_all();
    nxrt::cheats::register_main_nso(previous_build_id, 0);
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// The frame-rate word read follows one explicit loader state: the synthetic mapping-safe read when
// no main module is registered, a failed pin declines the read without touching raw memory, and
// teardown leaves the read disabled.
NXTEST(rate_word_read_declines_failed_pin_and_teardown) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::modules_unload_all();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1b089a8);
    fill_high_rate_sites(image);
    image.put(kFrameRateWordOffset, 60);
    const uint64_t base = image.base();
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    const auto& play = xc3_game_play();

    // No loader-registered main: the synthetic state uses the mapping-safe read.
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    CHECK_EQ(frame_rate_word_for_test(base), 60u);
    image.put(kFrameRateWordOffset, 30);
    CHECK_EQ(frame_rate_word_for_test(base), 30u);
    image.put(kFrameRateWordOffset, 60);

    // Removal disables the read: the still-mapped host word must not be read through the fallback.
    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(frame_rate_word_for_test(base), 0u);
    CHECK_EQ(frame_rate_word_for_test(0), 0u);

    // A loader-registered main at another base fails the pin (Unreadable). The host word stays
    // mapped as 60; the failed pin must decline the read instead of falling back to raw memory.
    constexpr uint64_t kOtherBase = 0x7100000000ull;
    std::vector<uint8_t> nso = synthetic_nso(0x2000);
    nxrt::LoadOptions opt;
    opt.name = "main";
    opt.base = kOtherBase;
    std::string err;
    nxrt::Module* m = nxrt::module_load_nso_memory(nso.data(), nso.size(), opt, &err);
    if (!m) std::printf("    module load error: %s\n", err.c_str());
    REQUIRE(m != nullptr);
    nxrt::cheats::register_main_nso(kXc3BuildId, 0);   // the NSO header gives the verified build id
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    CHECK_EQ(frame_rate_word_for_test(base), 0u);
    nxrt::set_present_interval_hz(120.0);
    ::Ctx c{};
    c.x[0] = 7;
    CHECK_EQ(nx_hook_entry(&c, base + kFastRateSites[0].offset), 0);
    CHECK_EQ(c.x[0], 7u);
    play.remove();
    CHECK_EQ(frame_rate_word_for_test(base), 0u);
    nxrt::modules_unload_all();
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// A readable main module pins the frame-rate word to its mapped instance; the read follows that
// module's memory, stops when the instance unloads, and does not read a new module loaded at the
// same base with the old token.
NXTEST(rate_word_read_tracks_pinned_main_and_invalidates_on_unload) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::modules_unload_all();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    constexpr uint64_t kBase = 0x7100000000ull;
    constexpr size_t kTextSize = static_cast<size_t>(kFrameRateWordOffset) + 0x100;
    std::vector<uint8_t> nso = synthetic_nso(kTextSize);
    auto put_text = [&](uint64_t offset, uint32_t word) { std::memcpy(nso.data() + 0x100 + offset, &word, sizeof word); };
    put_text(kFramePeriodSite.offset, kFramePeriodSite.word);
    for (const SceneSiteWord& site : kFastRateSites) put_text(site.offset, site.word);
    put_text(kFrameRateWordOffset, 60);
    nxrt::LoadOptions opt;
    opt.name = "main";
    opt.base = kBase;
    std::string err;
    nxrt::Module* m = nxrt::module_load_nso_memory(nso.data(), nso.size(), opt, &err);
    if (!m) std::printf("    module load error: %s\n", err.c_str());
    REQUIRE(m != nullptr);
    CHECK_EQ(m->base(), kBase);
    nxrt::fn_register(kBase + kFramePeriodSite.offset, &original_frame_period);
    const auto& play = xc3_game_play();
    play.install_render(kBase, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    CHECK_EQ(frame_rate_word_for_test(kBase), 60u);

    // The pinned read follows the mapped word while that module instance lives.
    nxrt::set_present_interval_hz(120.0);
    ::Ctx c{};
    c.x[0] = 7;
    CHECK_EQ(nx_hook_entry(&c, kBase + kFastRateSites[0].offset), 1);
    CHECK_EQ(c.x[0], 120u);
    uint32_t thirty = 30;
    std::memcpy(reinterpret_cast<void*>(kBase + kFrameRateWordOffset), &thirty, sizeof thirty);
    CHECK_EQ(frame_rate_word_for_test(kBase), 30u);
    c.x[0] = 7;
    CHECK_EQ(nx_hook_entry(&c, kBase + kFastRateSites[0].offset), 0);
    CHECK_EQ(c.x[0], 7u);
    uint32_t sixty = 60;
    std::memcpy(reinterpret_cast<void*>(kBase + kFrameRateWordOffset), &sixty, sizeof sixty);

    // Unloading the instance invalidates its token; a new module at the same base with the word
    // readable as 60 must not be read with the old token.
    nxrt::modules_unload_all();
    CHECK_EQ(frame_rate_word_for_test(kBase), 0u);
    nso = synthetic_nso(kTextSize);
    put_text(kFrameRateWordOffset, 60);
    opt.name = "main";
    opt.base = kBase;
    nxrt::Module* m2 = nxrt::module_load_nso_memory(nso.data(), nso.size(), opt, &err);
    if (!m2) std::printf("    module reload error: %s\n", err.c_str());
    REQUIRE(m2 != nullptr);
    CHECK_EQ(m2->base(), kBase);
    CHECK_EQ(frame_rate_word_for_test(kBase), 0u);
    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(frame_rate_word_for_test(kBase), 0u);
    nxrt::modules_unload_all();
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

NXTEST(high_rate_hooks_preserve_the_original_after_a_failed_reinstall) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1b089a8);
    fill_high_rate_sites(image);
    image.put(0x1b089a0, 60);
    const uint64_t base = image.base();
    const uint64_t period = base + kFramePeriodSite.offset;
    nxrt::fn_register(period, &original_frame_period);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    CHECK(nxrt::fn_lookup(period) != &original_frame_period);
    play.remove();
    CHECK(nxrt::fn_lookup(period) == &original_frame_period);
    image.put(kFastRateSites[3].offset, 0);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(!high_rate_ready());
    CHECK(nxrt::fn_lookup(period) == &original_frame_period);
    for (const SceneSiteWord& site : kFastRateSites)
        CHECK_EQ(nxrt::hook_count_at(base + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 0u);
    play.remove();
    fill_high_rate_sites(image);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK(nxrt::fn_lookup(period) != &original_frame_period);
    play.remove();
    CHECK(nxrt::fn_lookup(period) == &original_frame_period);
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

NXTEST(high_rate_site_table_checks_every_word) {
    CHECK(verify_high_rate_sites(&expected_high_rate_word) == nullptr);
    auto moved = [](uint64_t offset) {
        return offset == kFastRateSites[3].offset ? uint32_t{0xd65f03c0} : expected_high_rate_word(offset);
    };
    const char* bad = verify_high_rate_sites(moved);
    REQUIRE(bad != nullptr);
    CHECK(std::strcmp(bad, "release_queue") == 0);
}

NXTEST(frame_rate_policy_handles_caps_movies_and_frame_samples) {
    CHECK(close_to(frame_limit_hz(0.0, false), 60.0));
    CHECK(close_to(frame_limit_hz(-5.0, false), 60.0));
    CHECK(close_to(frame_limit_hz(std::numeric_limits<double>::quiet_NaN(), false), 60.0));
    CHECK(close_to(frame_limit_hz(30.0, false), 30.0));
    CHECK(close_to(frame_limit_hz(60.0, false), 60.0));
    CHECK(close_to(frame_limit_hz(120.0, false), 120.0));
    CHECK(close_to(frame_limit_hz(144.0, false), 144.0));
    CHECK(close_to(frame_limit_hz(240.0, false), 240.0));
    CHECK(close_to(frame_limit_hz(360.0, false), 240.0));
    CHECK(close_to(frame_limit_hz(120.0, true), 60.0));   // films stay on the 60 Hz clock
    CHECK(close_to(frame_limit_hz(30.0, true), 30.0));
    CHECK(close_to(frame_limit_hz(60.0, true), 60.0));

    const float fast[] = {8.0f, 8.0f};
    CHECK(close_to(frame_step_period(120.0, fast, 2), 1.0 / 120.0));
    const float slow[] = {12.0f, 12.0f, 12.0f};
    CHECK(close_to(frame_step_period(120.0, slow, 3), 0.012));
    const float loading[] = {500.0f, 100.0f};
    CHECK(close_to(frame_step_period(120.0, loading, 2), 0.050));
    const float bad[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -1.0f, 0.0f};
    CHECK(close_to(frame_step_period(120.0, bad, 4), 1.0 / 120.0));
    CHECK(close_to(frame_step_period(0.0, fast, 2), 1.0 / 60.0));
    CHECK(close_to(frame_step_period(120.0, nullptr, 0), 1.0 / 120.0));

    CHECK_EQ(high_rate_above_60(1.0 / 120.0), 120);
    CHECK_EQ(high_rate_above_60(1.0 / 144.0), 144);
    CHECK_EQ(high_rate_above_60(1.0 / 60.0), 0);
    CHECK_EQ(high_rate_above_60(0.0), 0);
    CHECK_EQ(high_rate_above_60(std::numeric_limits<double>::quiet_NaN()), 0);
    CHECK_EQ(high_rate_above_60(1.0 / 100000.0), 0);
}

NXTEST(dlss_hot_file_uses_shared_parser_and_keeps_live_state_in_sync) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[dlss]\nupscaler = taau\n");
    const std::filesystem::path path = std::filesystem::temp_directory_path() / "nxrt_xc3_dlss_hot_test.txt";
    auto write_hot = [&](const char* text) {
        std::ofstream out(path, std::ios::trunc);
        out << text;
    };
    const uint32_t gen0 = nxrt::nvn::be::dlss_upscaler_generation_for_test();
    CHECK(!nxrt::nvn::dlss_upscaler_is_bilinear());
    write_hot("upscaler = off\nsharpness = 0.25\n");
    CHECK(nxrt::nvn::be::dlss_hot_file_apply_for_test(path.string().c_str()));
    CHECK(nxrt::nvn::dlss_upscaler_is_bilinear());
    CHECK(nxrt::nvn::dlss_live_info().upscaler == "bilinear");
    CHECK(nxrt::nvn::dlss_live_info().sharpness == 0.25f);
    CHECK(nxrt::gfx::tuning().drop_game_lod_bias.load());
    const uint32_t gen_off = nxrt::nvn::be::dlss_upscaler_generation_for_test();
    CHECK(gen_off > gen0);

    write_hot("upscaler = none\n");
    CHECK(nxrt::nvn::be::dlss_hot_file_apply_for_test(path.string().c_str()));
    CHECK(nxrt::nvn::dlss_upscaler_is_bilinear());
    CHECK_EQ(nxrt::nvn::be::dlss_upscaler_generation_for_test(), gen_off);   // same alias, no history reset

    write_hot("upscaler = taau\n");
    CHECK(nxrt::nvn::be::dlss_hot_file_apply_for_test(path.string().c_str()));
    CHECK(!nxrt::nvn::dlss_upscaler_is_bilinear());
    CHECK(nxrt::nvn::dlss_live_info().upscaler == "taau");
    CHECK(!nxrt::gfx::tuning().drop_game_lod_bias.load());
    CHECK(nxrt::nvn::be::dlss_upscaler_generation_for_test() > gen_off);

    nxrt::nvn::set_dlss_live("off", nullptr, -1.0f);
    CHECK(nxrt::nvn::dlss_upscaler_is_bilinear());
    nxrt::nvn::set_dlss_live("taau", nullptr, -1.0f);
    CHECK(!nxrt::nvn::dlss_upscaler_is_bilinear());

    std::error_code ec;
    std::filesystem::remove(path, ec);
    nxrt::config_clear();
}

NXTEST(jitter_hook_rejects_partial_and_guarded_output_pages) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    HostImage image(0x1074d24);
    image.put(kJitterSite.offset, kJitterSite.word);
    nxrt::config_load_string("[dlss]\nupscaler = bilinear\n[upscale]\nrender_quality = console\n");
    const auto& play = xc3_game_play();
    play.install_render(image.base(), nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(nxrt::hook_count_at(image.base() + kJitterSite.offset, nxrt::HookKind::Entry) == 1u);

    void* mem = VirtualAlloc(nullptr, 2 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(mem != nullptr);
    const uint64_t page = reinterpret_cast<uint64_t>(mem);
    std::memset(mem, 0x5a, 2 * 4096);
    DWORD old = 0;
    ::Ctx c{};
    const uint64_t call = image.base() + kJitterSite.offset;

    // First page writable, second read-only: an 8-byte write straddles into the read-only page.
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page + 4096), 4096, PAGE_READONLY, &old) != 0);
    c.x[8] = page + 4096 - 4;
    CHECK_EQ(nx_hook_entry(&c, call), 0);
    CHECK_EQ(*reinterpret_cast<const uint32_t*>(page + 4096 - 4), 0x5a5a5a5au);
    CHECK_EQ(*reinterpret_cast<const uint32_t*>(page + 4096), 0x5a5a5a5au);
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page + 4096), 4096, PAGE_READWRITE, &old) != 0);

    // First read-only, second writable: the same range starts in a protected page.
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page), 4096, PAGE_READONLY, &old) != 0);
    c.x[8] = page + 4096 - 4;
    CHECK_EQ(nx_hook_entry(&c, call), 0);
    CHECK_EQ(*reinterpret_cast<const uint32_t*>(page + 4096 - 4), 0x5a5a5a5au);
    CHECK_EQ(*reinterpret_cast<const uint32_t*>(page + 4096), 0x5a5a5a5au);
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page), 4096, PAGE_READWRITE, &old) != 0);

    // A guard page after a writable page is refused before any byte is written.
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page + 4096), 4096, PAGE_READWRITE | PAGE_GUARD, &old) != 0);
    c.x[8] = page + 4096 - 4;
    CHECK_EQ(nx_hook_entry(&c, call), 0);
    CHECK_EQ(*reinterpret_cast<const uint32_t*>(page + 4096 - 4), 0x5a5a5a5au);
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page + 4096), 4096, PAGE_READWRITE, &old) != 0);

    // A no-access page is refused as well.
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page + 4096), 4096, PAGE_NOACCESS, &old) != 0);
    c.x[8] = page + 4096;
    CHECK_EQ(nx_hook_entry(&c, call), 0);
    CHECK_EQ(*reinterpret_cast<const uint32_t*>(page + 4096 - 4), 0x5a5a5a5au);
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(page + 4096), 4096, PAGE_READWRITE, &old) != 0);

    VirtualFree(mem, 0, MEM_RELEASE);
    play.remove();
    nxrt::config_clear();
    nxrt::hooks_clear();
}

NXTEST(high_rate_hooks_drive_menus_effects_unloading_and_scene_quality_pin) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1b089a8);
    fill_high_rate_sites(image);
    image.put(0x1b089a0, 60);
    const uint64_t base = image.base();
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    for (const SceneSiteWord& site : kFastRateSites) CHECK_EQ(nxrt::hook_count_at(base + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 1u);
    nxrt::GuestFn frame_fn = nxrt::fn_lookup(base + kFramePeriodSite.offset);
    REQUIRE(frame_fn != nullptr);
    CHECK(frame_fn != &original_frame_period);

    nxrt::set_present_interval_hz(120.0);
    ::Ctx c{};
    c.x[30] = base + kLimiterReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));
    c.x[30] = base + kLimiterReturns[1];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));
    c.x[30] = base + 0x123456;
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));
    c.x[30] = base - 4;
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));

    // Scene quality pin is off by default; turning it on changes only the GPU-load caller.
    c.x[30] = base + kGpuLoadReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));
    {
        nxrt::play::Settings s;
        s.display.pin_scene_quality = true;
        play.settings_changed(s);
    }
    c.x[30] = base + kGpuLoadReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1000.0));
    c.x[30] = base + kLimiterReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));
    {
        nxrt::play::Settings s;
        play.settings_changed(s);
    }
    c.x[30] = base + kGpuLoadReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 120.0, 1e-6));

    const uint64_t layout = base + kFastRateSites[1].offset;
    const uint64_t effect = base + kFastRateSites[2].offset;
    const uint64_t frame_rate = base + kFastRateSites[0].offset;
    const uint64_t release = base + kFastRateSites[3].offset;

    ::Ctx layout_ctx{};
    layout_ctx.x[8] = 0x1234;
    layout_ctx.v[0].f[0] = 60.0f;
    layout_ctx.v[0].f[1] = 2.5f;
    nx_site_inline(&layout_ctx, layout);
    CHECK_EQ(layout_ctx.v[0].f[0], 120.0f);
    CHECK_EQ(layout_ctx.x[8], 0x1234ull);
    CHECK_EQ(layout_ctx.v[0].f[1], 2.5f);
    ::Ctx layout_30{};
    layout_30.v[0].f[0] = 30.0f;
    nx_site_inline(&layout_30, layout);
    CHECK_EQ(layout_30.v[0].f[0], 30.0f);

    ::Ctx effect_ctx{};
    effect_ctx.v[1].f[0] = 1.0f / 60.0f;
    nx_site_inline(&effect_ctx, effect);
    CHECK(close_to(effect_ctx.v[1].f[0], 1.0 / 120.0, 1e-6));
    ::Ctx effect_long{};
    effect_long.v[1].f[0] = 0.02f;
    nx_site_inline(&effect_long, effect);
    CHECK(close_to(effect_long.v[1].f[0], 0.02, 1e-6));
    ::Ctx effect_nan{};
    effect_nan.v[1].f[0] = std::numeric_limits<float>::quiet_NaN();
    nx_site_inline(&effect_nan, effect);
    CHECK(std::isnan(effect_nan.v[1].f[0]));

    ::Ctx rate_ctx{};
    rate_ctx.x[0] = 9;
    CHECK_EQ(nx_hook_entry(&rate_ctx, frame_rate), 1);
    CHECK_EQ(rate_ctx.x[0], 120ull);
    image.put(0x1b089a0, 30);
    rate_ctx.x[0] = 9;
    CHECK_EQ(nx_hook_entry(&rate_ctx, frame_rate), 0);
    CHECK_EQ(rate_ctx.x[0], 9ull);
    image.put(0x1b089a0, 60);

    ::Ctx release_ctx{};
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 0);
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 1);   // within 1/60 s: held
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 0);

    // At 60 fps every high-rate callback leaves the stock behavior in place.
    nxrt::set_present_interval_hz(60.0);
    c.x[30] = base + kLimiterReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 60.0, 1e-6));
    c.x[30] = base + 0x123456;
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 60.0, 1e-6));
    ::Ctx layout_60{};
    layout_60.x[8] = 0x55;
    layout_60.v[0].f[0] = 60.0f;
    nx_site_inline(&layout_60, layout);
    CHECK_EQ(layout_60.v[0].f[0], 60.0f);
    CHECK_EQ(layout_60.x[8], 0x55ull);
    ::Ctx effect_60{};
    effect_60.v[1].f[0] = 0.02f;
    nx_site_inline(&effect_60, effect);
    CHECK(close_to(effect_60.v[1].f[0], 0.02, 1e-6));
    rate_ctx.x[0] = 9;
    CHECK_EQ(nx_hook_entry(&rate_ctx, frame_rate), 0);
    CHECK_EQ(rate_ctx.x[0], 9ull);
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 0);
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 0);

    // 30 fps steps at 1/30 s while the high-rate menu, effect and release callbacks stay off.
    nxrt::set_present_interval_hz(30.0);
    c.x[30] = base + kLimiterReturns[0];
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 30.0, 1e-6));
    c.x[30] = base + 0x123456;
    frame_fn(&c);
    CHECK(close_to(c.v[0].f[0], 1.0 / 30.0, 1e-6));
    ::Ctx layout_30b{};
    layout_30b.v[0].f[0] = 60.0f;
    nx_site_inline(&layout_30b, layout);
    CHECK_EQ(layout_30b.v[0].f[0], 60.0f);
    ::Ctx effect_30{};
    effect_30.v[1].f[0] = 0.02f;
    nx_site_inline(&effect_30, effect);
    CHECK(close_to(effect_30.v[1].f[0], 0.02, 1e-6));
    rate_ctx.x[0] = 9;
    CHECK_EQ(nx_hook_entry(&rate_ctx, frame_rate), 0);
    CHECK_EQ(rate_ctx.x[0], 9ull);
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 0);
    CHECK_EQ(nx_hook_entry(&release_ctx, release), 0);

    play.remove();
    CHECK(!high_rate_ready());
    CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
    for (const SceneSiteWord& site : kFastRateSites)
        CHECK_EQ(nxrt::hook_count_at(base + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 0u);

    // A second install replaces the callback without losing the original and removes it again.
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) != &original_frame_period);
    play.remove();
    CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

NXTEST(high_rate_hooks_fail_closed_on_build_or_site_mismatch) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    HostImage image(0x148d408);
    fill_scene_sites(image, true);
    fill_high_rate_sites(image);
    const uint64_t base = image.base();
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    const auto& play = xc3_game_play();

    {
        BuildIdGuard wrong("1111111111111111111111111111111111111111");
        play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
        CHECK(!high_rate_ready());
        CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
        for (const SceneSiteWord& site : kFastRateSites)
            CHECK_EQ(nxrt::hook_count_at(base + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 0u);
        play.remove();
    }
    {
        BuildIdGuard unknown("");
        play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
        CHECK(!high_rate_ready());
        CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
        play.remove();
    }
    {
        BuildIdGuard good(kXc3BuildId);
        image.put(kFastRateSites[3].offset, 0);   // one mismatching high-rate site
        play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
        CHECK(!high_rate_ready());
        CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
        for (const SceneSiteWord& site : kFastRateSites)
            CHECK_EQ(nxrt::hook_count_at(base + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 0u);
        play.remove();

        fill_high_rate_sites(image);
        image.put(kFramePeriodSite.offset, 0);
        play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
        CHECK(!high_rate_ready());
        CHECK(nxrt::fn_lookup(base + kFramePeriodSite.offset) == &original_frame_period);
        play.remove();
        image.put(kFramePeriodSite.offset, kFramePeriodSite.word);

        // Without a registered original frame_period target the install refuses to replace it and leaves no hooks.
        HostImage no_original(0x148d404);
        fill_high_rate_sites(no_original);
        play.install_render(no_original.base(), nxrt::play::DisplaySettings{}, 1280, 720);
        CHECK(!high_rate_ready());
        for (const SceneSiteWord& site : kFastRateSites)
            CHECK_EQ(nxrt::hook_count_at(no_original.base() + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 0u);
        play.remove();

        // Scene-site mismatch still removes every render hook, including the high-rate group.
        nxrt::config_load_string("[upscale]\nrender_quality = native\n");
        HostImage scene_bad(0x148d404);
        fill_high_rate_sites(scene_bad);
        play.install_render(scene_bad.base(), nxrt::play::DisplaySettings{}, 1280, 720);
        CHECK(!high_rate_ready());
        for (const SceneSiteWord& site : kFastRateSites)
            CHECK_EQ(nxrt::hook_count_at(scene_bad.base() + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 0u);
        play.remove();
    }
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// The time an animated map object shows between two 30 Hz ticks.
NXTEST(clip_time_moves_evenly_between_ticks) {
    CHECK_EQ(clip_time_between(10.0f, 11.0f, 0.25f, 100.0f), 10.25f);
    CHECK_EQ(clip_time_between(10.0f, 11.0f, 1.0f, 100.0f), 11.0f);
    CHECK_EQ(clip_time_between(10.0f, 9.0f, 0.5f, 100.0f), 9.5f);        // backwards
    CHECK_EQ(clip_time_between(99.5f, 0.5f, 0.25f, 100.0f), 99.75f);     // a loop
    CHECK_EQ(clip_time_between(99.5f, 0.5f, 0.75f, 100.0f), 0.25f);
    CHECK_EQ(clip_time_between(0.5f, 99.5f, 0.75f, 100.0f), 99.75f);     // a loop backwards
    CHECK_EQ(clip_time_between(99.5f, 100.0f, 1.5f, 100.0f), 100.0f);    // stays inside the clip at its end
    CHECK_EQ(clip_time_between(60.0f, 0.0f, 0.5f, 100.0f), 60.0f);       // a restart is not motion
    CHECK_EQ(clip_time_between(10.0f, 11.0f, 0.5f, 0.0f), 10.5f);        // no known length
    CHECK_EQ(clip_time_between(10.0f, 11.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f), 10.0f);
    CHECK_EQ(clip_time_between(10.0f, 11.0f, 0.5f, -1.0f), 10.0f);
}

NXTEST(tick_values_move_between_ticks) {
    CHECK_EQ(tick_value_between(0.25f, 0.75f, 0.0f), 0.25f);
    CHECK_EQ(tick_value_between(0.25f, 0.75f, 0.5f), 0.5f);
    CHECK_EQ(tick_value_between(0.25f, 0.75f, 1.0f), 0.75f);
    CHECK_EQ(tick_value_between(0.25f, 0.5f, 1.5f), 0.625f);
    CHECK_EQ(tick_value_between(0.75f, 1.0f, 1.5f), 1.0f);     // an amount stays between 0 and 1
    CHECK_EQ(tick_value_between(0.25f, 0.0f, 1.5f), 0.0f);
    CHECK_EQ(tick_value_between(1.0f, 2.0f, 1.5f), 2.5f);
    CHECK_EQ(tick_value_between(-1.0f, 1.0f, 0.25f), -0.5f);
    CHECK_EQ(tick_value_between(1.0f, std::numeric_limits<float>::max(), 0.5f), 1.0f);   // a "not set" mark
    CHECK_EQ(tick_value_between(1.4e-45f, 1.0f, 0.5f), 1.4e-45f);                        // an integer
    CHECK_EQ(tick_value_between(1.0f, 2.0f, std::numeric_limits<float>::quiet_NaN()), 1.0f);

    for (const TickRing& ring : kTickRings) {
        uint64_t bits = 0;
        uint32_t end = 0;
        for (int i = 0; i < ring.count; ++i) {
            const TickField& f = ring.fields[i];
            CHECK(f.bit < ring.bits);
            CHECK_EQ(bits >> f.bit & 1, uint64_t{0});
            CHECK(f.offset >= end);
            bits |= uint64_t{1} << f.bit;
            end = f.offset + f.floats * 4u;
        }
        CHECK(end <= ring.flags);
        CHECK(ring.flags + (ring.bits > 6 ? 8u : 4u) <= ring.stride);
    }
}

// Clip blending interpolates between two ticks only above an effective 60 fps. At stock 60 or 30,
// with the guest word still 60, and with the guest word 30, it leaves registers and fields stock
// and runs the game's own update exactly once. Invalid state and missing input fall back once too.
NXTEST(clip_blend_interpolates_and_falls_back_to_stock) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1be6ca0);
    fill_high_rate_sites(image);
    fill_animation_sites(image);
    image.store<uint32_t>(kFrameRateWordOffset, 60);
    image.store<uint32_t>(kTickSlotOffset, 0);
    image.store<uint8_t>(kTickFlagOffset, 0);
    image.store<float>(kTickFractionOffset, 0.025f);   // 1 - 0.025 * 30 = 0.25
    const uint64_t base = image.base();
    HostImage clip(0x100);
    clip.store<uint8_t>(0xc, 1);
    clip.store<uint8_t>(0xd, 1);
    clip.store<float>(0x64, 10.0f);
    clip.store<float>(0x68, 11.0f);
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    nxrt::fn_register(base + kClipUpdateSite.offset, &original_clip_update);
    nxrt::fn_register(base + kModelUpdateSites[0].offset, &original_model_update0);
    nxrt::fn_register(base + kModelUpdateSites[1].offset, &original_model_update1);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    const uint64_t clip_addr = base + kClipUpdateSite.offset;
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);

    ::Ctx c{};
    c.x[0] = clip.base();
    c.x[8] = 0x1234;
    c.v[0].f[0] = 9.5f;
    nxrt::set_present_interval_hz(120.0);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.25, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    CHECK_EQ(clip.load<uint8_t>(0xc), uint8_t{1});
    CHECK_EQ(c.x[8], 0x1234ull);
    CHECK_EQ(c.x[0], clip.base());
    CHECK_EQ(c.v[0].f[0], 9.5f);

    // The lifted original enters the same site: the nested entry hook declines and the original runs once.
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    g_clip_reenter_addr = clip_addr;
    g_clip_reenter_result = -1;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK_EQ(g_clip_reenter_result, 0);
    CHECK(close_to(g_clip_seen, 10.25, 1e-6));
    g_clip_reenter_addr = 0;

    // Stock 60: the guest word is still 60, but no blend or input change happens.
    nxrt::set_present_interval_hz(60.0);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 0);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    CHECK_EQ(clip.load<uint8_t>(0xc), uint8_t{1});
    CHECK_EQ(c.x[8], 0x1234ull);
    CHECK_EQ(c.x[0], clip.base());

    // 30 F1: still stock while the guest word is 60.
    nxrt::set_present_interval_hz(30.0);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 0);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));

    // Back above 60 with the guest word still 60: the blend resumes.
    nxrt::set_present_interval_hz(120.0);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.25, 1e-6));

    // At 120 with the guest word 30 the stock update runs unchanged.
    image.store<uint32_t>(kFrameRateWordOffset, 30);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    image.store<uint32_t>(kFrameRateWordOffset, 60);

    image.store<uint32_t>(kTickSlotOffset, 3);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));

    ::Ctx missing{};
    g_clip_calls = 0;
    CHECK_EQ(run_clip_update(&missing, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);

    // A slot without a next tick flag runs the stock update without changing the clip time.
    image.store<uint32_t>(kTickSlotOffset, 0);
    clip.store<uint8_t>(0xd, 0);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    clip.store<uint8_t>(0xd, 1);

    // A non-finite tick fraction and an unreadable data pointer refuse the blend before changing
    // the clip time.
    image.store<float>(kTickFractionOffset, std::numeric_limits<float>::quiet_NaN());
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    image.store<float>(kTickFractionOffset, 0.025f);

    clip.store<uint64_t>(0x40, std::numeric_limits<uint64_t>::max() - 3);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));

    // A non-finite next tick time or clip length runs the stock update unchanged.
    clip.store<float>(0x68, std::numeric_limits<float>::quiet_NaN());
    clip.store<uint64_t>(0x40, 0);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    clip.store<float>(0x68, 11.0f);

    HostImage clip_data(0x1000);
    clip_data.store<uint16_t>(0xd86, 100);
    clip.store<uint64_t>(0x40, clip_data.base());
    clip.store<float>(0x70, std::numeric_limits<float>::quiet_NaN());
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));
    clip.store<float>(0x70, -1.0f);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 1);
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    CHECK(close_to(clip.load<float>(0x64), 10.0, 1e-6));

    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);
    CHECK(nxrt::fn_lookup(base + kModelUpdateSites[0].offset) == &original_model_update0);
    CHECK(nxrt::fn_lookup(base + kModelUpdateSites[1].offset) == &original_model_update1);
    g_clip_calls = 0;
    g_clip_seen = 0.0f;
    CHECK_EQ(run_clip_update(&c, clip_addr), 0);   // no hook left: the lifted body runs once
    CHECK_EQ(g_clip_calls, 1);
    CHECK(close_to(g_clip_seen, 10.0, 1e-6));
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);
    play.remove();
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// The hidden model update is a separate site from the on-screen model: at 120 the entry hook runs
// the original once with the face factor raised for the call and restored, at 60 it declines so
// the lifted body runs once, and removal restores the original function.
NXTEST(hidden_model_update_hook_handles_120_and_falls_back_at_60) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1be6ca0);
    fill_high_rate_sites(image);
    fill_animation_sites(image);
    image.store<uint32_t>(kFrameRateWordOffset, 60);
    image.store<uint32_t>(kTickSlotOffset, 0);
    image.store<uint8_t>(kTickFlagOffset, 0);
    image.store<float>(kTickFractionOffset, 0.025f);
    const uint64_t base = image.base();
    HostImage model(0x1000), data(0x400), state(0x100);
    model.store<uint64_t>(0x30, data.base());
    model.store<uint64_t>(0x78, state.base());
    model.store<uint64_t>(0xd38, 1ull);
    model.store<uint8_t>(0xac6, 4);   // fade disabled; exercise the face factor
    state.store<float>(0x70, 0.0f);
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    nxrt::fn_register(base + kModelUpdateSites[0].offset, &original_model_update0);
    nxrt::fn_register(base + kModelUpdateSites[1].offset, &original_model_update1);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    const uint64_t model_addr = base + kModelUpdateSites[1].offset;
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(model_addr) == &original_model_update1);
    ::Ctx c{};
    c.x[0] = model.base();

    nxrt::set_present_interval_hz(120.0);
    g_model_calls[1] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update1(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[1], 1);
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(state.load<float>(0x70), 0.0, 1e-8));

    nxrt::set_present_interval_hz(60.0);
    g_model_calls[1] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update1(&c, model_addr), 0);
    CHECK_EQ(g_model_calls[1], 1);
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));
    CHECK(close_to(state.load<float>(0x70), 0.0, 1e-8));

    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(model_addr) == &original_model_update1);
    g_model_calls[1] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update1(&c, model_addr), 0);
    CHECK_EQ(g_model_calls[1], 1);
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// Model blending writes the tick value for the update and restores the tick record, then writes
// the display copy on the following frame; the face factor is raised only for the update call
// when the effective limit is above 60. Transitions, reused addresses, changed data or state,
// missing state and removal never reuse stale shown state, and the original runs once per call.
NXTEST(model_update_blends_tick_fields_and_face_and_restores_on_remove) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1be6ca0);
    fill_high_rate_sites(image);
    fill_animation_sites(image);
    image.store<uint32_t>(kFrameRateWordOffset, 60);
    image.store<uint32_t>(kTickSlotOffset, 0);
    image.store<uint8_t>(kTickFlagOffset, 0);
    image.store<float>(kTickFractionOffset, 0.025f);   // 1 - 0.025 * 30 = 0.25
    const uint64_t base = image.base();
    HostImage model(0x1000), data(0x400), data2(0x400), info(0x100), state(0x100), state2(0x100),
        ring(4 * 0x24 + 0x20), ring2(4 * 0x24 + 0x20);
    model.store<uint64_t>(0x30, data.base());
    model.store<uint64_t>(0x78, state.base());
    model.store<uint64_t>(0xd38, 1ull);
    model.store<uint8_t>(0xac6, 4);   // fade disabled for the tick-field test
    state.store<float>(0x70, 0.0f);
    state2.store<float>(0x70, 0.0f);
    data.store<uint64_t>(0x1e8, ring.base());
    data.store<uint64_t>(0x20, info.base());
    data2.store<uint64_t>(0x1e8, ring2.base());
    ring.store<uint32_t>(0x20, 1u << 1);
    ring.store<uint32_t>(0x24 + 0x20, 1u << 1);
    ring.store<float>(0x0 + 0xc, 0.25f);
    ring.store<float>(0x24 + 0xc, 0.75f);
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    nxrt::fn_register(base + kClipUpdateSite.offset, &original_clip_update);
    nxrt::fn_register(base + kModelUpdateSites[0].offset, &original_model_update0);
    nxrt::fn_register(base + kModelUpdateSites[1].offset, &original_model_update1);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    const uint64_t model_addr = base + kModelUpdateSites[0].offset;
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(model_addr) == &original_model_update0);

    nxrt::set_present_interval_hz(120.0);
    ::Ctx c{};
    c.x[0] = model.base();
    c.x[8] = 0x4321;
    c.v[0].f[0] = 7.5f;
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.375, 1e-6));
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(state.load<float>(0x70), 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(0xc), 0.25, 1e-6));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.0, 1e-6));
    CHECK_EQ(c.x[8], 0x4321ull);
    CHECK_EQ(c.x[0], model.base());
    CHECK_EQ(c.v[0].f[0], 7.5f);

    // Second frame of the same tick: the set bit is remembered in the host map, the game update
    // sees the tick record untouched, and the display copy receives the blended value. The lifted
    // original re-enters the site and the nested entry hook declines.
    ring.store<uint32_t>(0x20, 0u);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    g_model_reenter_addr = model_addr;
    g_model_reenter_result = -1;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK_EQ(g_model_reenter_result, 0);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(state.load<float>(0x70), 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.375, 1e-6));
    g_model_reenter_addr = 0;

    // An unreadable ring-info pointer runs the stock update once with the face factor raised for
    // the call and restored afterwards, as the face hook does without tick blending.
    data.store<uint64_t>(0x20, ~uint64_t{0});
    ring.store<uint32_t>(0x20, 1u << 1);
    ring.store<float>(0xc, 0.25f);
    ring.store<float>(3 * 0x24 + 0xc, 0.0f);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(state.load<float>(0x70), 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(0xc), 0.25, 1e-6));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.0, 1e-6));
    data.store<uint64_t>(0x20, info.base());

    // Stock 60: the guest word still says 60, but the optional blend and face factor stay off.
    nxrt::set_present_interval_hz(60.0);
    ring.store<uint32_t>(0x20, 1u << 1);
    ring.store<float>(3 * 0x24 + 0xc, 0.0f);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 0);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));
    CHECK(close_to(state.load<float>(0x70), 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.0, 1e-6));
    CHECK_EQ(c.x[8], 0x4321ull);

    // 30 F1: still stock while the guest word is 60.
    nxrt::set_present_interval_hz(30.0);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 0);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.0, 1e-6));

    // At 120 with the guest word 30 the stock update runs unchanged.
    nxrt::set_present_interval_hz(120.0);
    image.store<uint32_t>(kFrameRateWordOffset, 30);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.0, 1e-6));
    image.store<uint32_t>(kFrameRateWordOffset, 60);

    // The same model address and slot with a different data pointer must not reuse the shown set bits.
    ring.store<uint32_t>(0x20, 1u << 1);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);   // remembers the shown bit for data
    model.store<uint64_t>(0x30, data2.base());
    ring2.store<uint32_t>(0x20, 0u);
    ring2.store<float>(0xc, 0.0f);
    ring2.store<float>(3 * 0x24 + 0xc, 0.5f);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(ring2.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));
    model.store<uint64_t>(0x30, data.base());

    // The same model address, data and slot with a different state pointer must not reuse the shown state either.
    ring.store<uint32_t>(0x20, 1u << 1);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    ring.store<uint32_t>(0x20, 0u);
    ring.store<float>(3 * 0x24 + 0xc, 0.5f);
    model.store<uint64_t>(0x78, state2.base());
    g_model_calls[0] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(state2.load<float>(0x70), 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));
    model.store<uint64_t>(0x78, state.base());

    // A missing state falls back once and clears the remembered state; restoring it does not revive it.
    ring.store<uint32_t>(0x20, 1u << 1);
    ring.store<float>(0xc, 0.25f);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    model.store<uint64_t>(0x78, 0);
    ring.store<uint32_t>(0x20, 0u);
    ring.store<float>(3 * 0x24 + 0xc, 0.5f);
    g_model_calls[0] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_factor, -1.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));
    model.store<uint64_t>(0x78, state.base());
    g_model_calls[0] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));

    // A missing marker falls back once and clears the remembered state; restoring it does not
    // revive the old set bits.
    ring.store<uint32_t>(0x20, 1u << 1);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    model.store<uint64_t>(0xd38, 0ull);
    ring.store<uint32_t>(0x20, 0u);
    ring.store<float>(3 * 0x24 + 0xc, 0.5f);
    g_model_calls[0] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));
    model.store<uint64_t>(0xd38, 1ull);
    g_model_calls[0] = 0;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));

    // A 120 to 60 F1 transition clears the shown state, so returning to 120 does not reuse it.
    ring.store<uint32_t>(0x20, 1u << 1);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    nxrt::set_present_interval_hz(60.0);
    ring.store<uint32_t>(0x20, 0u);
    ring.store<float>(3 * 0x24 + 0xc, 0.5f);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 0);
    CHECK_EQ(g_model_calls[0], 1);
    nxrt::set_present_interval_hz(120.0);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.5, 1e-6));

    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(base + kClipUpdateSite.offset) == &original_clip_update);
    CHECK(nxrt::fn_lookup(base + kModelUpdateSites[0].offset) == &original_model_update0);
    CHECK(nxrt::fn_lookup(base + kModelUpdateSites[1].offset) == &original_model_update1);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 0);   // no hook left: the lifted body runs once
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 0.0, 1e-8));

    // Removal clears the model's remembered tick state, so a reinstall starts fresh and a frame
    // without fresh set bits leaves the display copy alone.
    image.store<uint32_t>(kFrameRateWordOffset, 60);
    image.store<uint32_t>(kTickSlotOffset, 0);
    ring.store<uint32_t>(0x20, 0);
    ring.store<float>(0xc, 0.25f);
    ring.store<float>(3 * 0x24 + 0xc, 0.125f);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(model_addr) == &original_model_update0);
    g_model_calls[0] = 0;
    g_model_seen_from = 0.0f;
    g_model_seen_factor = -1.0f;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(g_model_seen_from, 0.25, 1e-6));
    CHECK(close_to(g_model_seen_factor, 1e-6, 1e-8));
    CHECK(close_to(ring.load<float>(3 * 0x24 + 0xc), 0.125, 1e-6));
    play.remove();
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// The model fade blends between ticks, remembers the fresh value for the rest of the tick, then
// writes the display copy; removal clears that remembered state.
NXTEST(model_fade_blends_and_remembers_between_frames) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1be6ca0);
    fill_high_rate_sites(image);
    fill_animation_sites(image);
    image.store<uint32_t>(kFrameRateWordOffset, 60);
    image.store<uint32_t>(kTickSlotOffset, 0);
    image.store<uint8_t>(kTickFlagOffset, 0);
    image.store<float>(kTickFractionOffset, 0.025f);   // 1 - 0.025 * 30 = 0.25
    const uint64_t base = image.base();
    HostImage model(0x1000), data(0x400), state(0x100);
    constexpr float kNone = std::numeric_limits<float>::max();
    model.store<uint64_t>(0x30, data.base());
    model.store<uint64_t>(0x78, state.base());
    model.store<uint64_t>(0xd38, 1ull);
    model.store<uint8_t>(0xac6, 0);
    model.store<float>(0xa70, 0.25f);
    model.store<float>(0xa74, 0.75f);
    model.store<float>(0xa88, 0.05f);
    state.store<float>(0x70, 0.0f);
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    nxrt::fn_register(base + kClipUpdateSite.offset, &original_clip_update);
    nxrt::fn_register(base + kModelUpdateSites[0].offset, &original_model_update0);
    nxrt::fn_register(base + kModelUpdateSites[1].offset, &original_model_update1);
    const auto& play = xc3_game_play();
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    REQUIRE(high_rate_ready());
    const uint64_t model_addr = base + kModelUpdateSites[0].offset;
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(model_addr) == &original_model_update0);
    ::Ctx c{};
    c.x[0] = model.base();
    nxrt::set_present_interval_hz(120.0);

    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(model.load<float>(0xa70), 0.375, 1e-6));
    CHECK(close_to(model.load<float>(0xa88), 0.05, 1e-6));

    // The next frame of the tick has no fresh fade value, so the remembered start blends into the
    // display copy.
    model.store<float>(0xa70, kNone);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(model.load<float>(0xa88), 0.375, 1e-6));

    // Removal clears the remembered start, so after reinstall the display copy stays untouched.
    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(model_addr) == &original_model_update0);
    model.store<float>(0xa88, 0.05f);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(model_addr, nxrt::HookKind::Entry), 1u);
    g_model_calls[0] = 0;
    CHECK_EQ(run_model_update0(&c, model_addr), 1);
    CHECK_EQ(g_model_calls[0], 1);
    CHECK(close_to(model.load<float>(0xa88), 0.05, 1e-6));
    play.remove();
    nxrt::set_present_interval_hz(0.0);
    nxrt::config_clear();
    nxrt::hooks_clear();
}

// Optional animation hooks isolate a mismatching site from the working high-rate hooks and
// from each other, and a missing original leaves the lifted function untouched.
NXTEST(high_rate_animation_hooks_isolate_mismatches_and_clean_up) {
    nxrt::hooks_clear();
    nxrt::config_clear();
    nxrt::config_load_string("[upscale]\nrender_quality = console\n");
    BuildIdGuard build_id(kXc3BuildId);
    HostImage image(0x1be6ca0);
    fill_high_rate_sites(image);
    fill_animation_sites(image);
    const uint64_t base = image.base();
    nxrt::fn_register(base + kFramePeriodSite.offset, &original_frame_period);
    nxrt::fn_register(base + kClipUpdateSite.offset, &original_clip_update);
    nxrt::fn_register(base + kModelUpdateSites[0].offset, &original_model_update0);
    nxrt::fn_register(base + kModelUpdateSites[1].offset, &original_model_update1);
    const auto& play = xc3_game_play();
    const uint64_t clip_addr = base + kClipUpdateSite.offset;
    const uint64_t model0_addr = base + kModelUpdateSites[0].offset;
    const uint64_t model1_addr = base + kModelUpdateSites[1].offset;

    // A bad clip site and a bad model site keep the fast hooks; neither optional wrapper registers.
    image.put(kClipUpdateSite.offset, 0);
    image.put(kModelUpdateSites[0].offset, 0);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    for (const SceneSiteWord& site : kFastRateSites)
        CHECK_EQ(nxrt::hook_count_at(base + site.offset, site.offset == 0x143d4e0 || site.offset == 0x0063380 ? nxrt::HookKind::Entry : nxrt::HookKind::Inline), 1u);
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(model0_addr, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(model1_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);
    CHECK(nxrt::fn_lookup(model0_addr) == &original_model_update0);
    CHECK(nxrt::fn_lookup(model1_addr) == &original_model_update1);
    play.remove();

    // A good clip site installs alone while the model group refuses a half-matching site.
    image.put(kClipUpdateSite.offset, kClipUpdateSite.word);
    image.put(kModelUpdateSites[0].offset, kModelUpdateSites[0].word);
    image.put(kModelUpdateSites[1].offset, 0);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 1u);
    CHECK_EQ(nxrt::hook_count_at(model0_addr, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(model1_addr, nxrt::HookKind::Entry), 0u);
    play.remove();
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);

    // Both groups install after the full site table matches and are removed again.
    image.put(kModelUpdateSites[1].offset, kModelUpdateSites[1].word);
    play.install_render(base, nxrt::play::DisplaySettings{}, 1280, 720);
    CHECK(high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 1u);
    CHECK_EQ(nxrt::hook_count_at(model0_addr, nxrt::HookKind::Entry), 1u);
    CHECK_EQ(nxrt::hook_count_at(model1_addr, nxrt::HookKind::Entry), 1u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);
    CHECK(nxrt::fn_lookup(model0_addr) == &original_model_update0);
    CHECK(nxrt::fn_lookup(model1_addr) == &original_model_update1);
    play.remove();
    CHECK(!high_rate_ready());
    CHECK_EQ(nxrt::hook_count_at(clip_addr, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(model0_addr, nxrt::HookKind::Entry), 0u);
    CHECK_EQ(nxrt::hook_count_at(model1_addr, nxrt::HookKind::Entry), 0u);
    CHECK(nxrt::fn_lookup(clip_addr) == &original_clip_update);
    CHECK(nxrt::fn_lookup(model0_addr) == &original_model_update0);
    CHECK(nxrt::fn_lookup(model1_addr) == &original_model_update1);
    nxrt::config_clear();
    nxrt::hooks_clear();
}
