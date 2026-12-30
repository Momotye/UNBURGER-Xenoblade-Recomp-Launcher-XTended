// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade 3 - Nintendo Switch 2 Edition: play mode's scene management.
//
// XC3 owns its 3D scene: it creates the primary view's targets, sizes them through its own
// dynamic-resolution machine and reconstructs them itself. The runtime must therefore not scale
// that scene a second time. This module pins the scene at the effective [upscale] render_quality
// size through seven hooks, publishes the exact size to the shared renderer
// (gfx::tuning().fixed_scene_w/h; docs/RENDER_RESOLUTION_CONTRACT.md §3) and installs the single
// frame-boundary hook play mode needs. The explicit [display] render_above_1080p opt-in lets the
// host render that verified fixed scene and its half/quarter targets at the selected render-quality
// size, larger or smaller than the title's 1920x1080 cap after a live preset switch; it is off by
// default and applies after a restart. Optional high-rate hooks drive the logic step, menus,
// effects and scene unloading above 60 fps; they require the XC3 3.0.0 title, main build id and
// every instruction word in xc3ns2_scene_sites.h, and otherwise leave the stock 60 fps behavior.
#include "xc3ns2_game.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include "nxrt/win_compat.h"
#endif

#include "nxrt/cheats.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gauge.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/movie_vdec.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/render_quality.h"
#include "play_game.h"
#include "play_types.h"
#include "xc3ns2_scene_sites.h"

namespace nxrt::games::xc3ns2 {

namespace {

constexpr const char* kTag = "xc3ns2";

// The primary view's resolution record is selected by the render context. Other views have their
// own sizes, including the fixed-size targets used by the title screen and overlays. Offsets read
// from the 3.0.0 code (same constants as the reference: xc3/sites/sites-main.txt).
constexpr uint64_t kActiveDimensions = 0xb40;
constexpr uint64_t kWidth = 0x18, kHeight = 0x1c, kViewIndex = 0x4c;
constexpr uint64_t kBaseWidth = 0x28, kBaseHeight = 0x2c;
constexpr uint64_t kSecondaryWidth = 0x3c, kSecondaryHeight = 0x40;
constexpr uint64_t kRenderRatio = 0xabc, kRenderPercent = 0xac4, kTimingFeedback = 0xac8;
constexpr uint64_t kRebuildStage = 0xaf8, kRebuildFrames = 0xafc;

constexpr const char* kXc3MainBuildId = "d93b70bcb9347c11c815f29b6f18bda0c4acbef1";
constexpr uint64_t kReleaseQueueMinIntervalNs = 1000000000ull / 60ull;
constexpr uint64_t kFrameRateWordOffset = 0x1b089a0;

SceneSize g_scene;                   // the size the callbacks pin (0, 0: nothing installed)
uint64_t g_rebuild_view = 0;         // the view whose stage machine drives the rebuild
uint32_t g_rebuild_stage = 0;
uint32_t g_hook_ids[7]{};            // inline/entry ids, 0 = unused
uint32_t g_jitter_hook = 0;
uint32_t g_fast_rate_hooks[4]{};
bool g_published_scene = false;      // this module wrote gfx::tuning().fixed_scene_*
bool g_render_above_1080p = false;   // the opt-in applied at install_render_hooks
std::atomic<uint64_t> g_main_base{0};
nxrt::GuestFn g_frame_period_original = nullptr;
uint64_t g_frame_period_addr = 0;
bool g_frame_period_installed = false;
std::atomic<bool> g_high_rate_ready{false};
std::atomic<bool> g_pin_scene_quality{false};
std::atomic<uint64_t> g_release_last_ns{0};
std::atomic<int> g_release_cap_milli{0};

template <typename T>
T guest_read(uint64_t at) {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof value);
    return value;
}

template <typename T>
void guest_write(uint64_t at, T value) {
    std::memcpy(reinterpret_cast<void*>(at), &value, sizeof value);
}

// A resolution record belongs to the primary view when its view index is 0.
bool primary_dimensions(uint64_t dims) {
    return dims && mem::is_mapped(dims, kViewIndex + sizeof(uint32_t)) && guest_read<uint32_t>(dims + kViewIndex) == 0;
}

uint64_t active_dimensions(uint64_t render) {
    const uint64_t at = render + kActiveDimensions;
    return mem::is_mapped(at, sizeof(uint64_t)) ? guest_read<uint64_t>(at) : 0;
}

// ---- the seven callbacks --------------------------------------------------------------------

// main+0xfec414: target creation. Writes the pinned size into every dimension the guest fills in
// (width/height, the two auxiliary pairs and the pixel counts).
void pin_target_creation(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = c->x[8];
    if (!primary_dimensions(dims)) return;
    guest_write(dims + kWidth, g_scene.width);
    guest_write(dims + kHeight, g_scene.height);
    guest_write(dims + 0x20, g_scene.width);
    guest_write(dims + 0x24, g_scene.height);
    guest_write(dims + kSecondaryWidth, g_scene.width);
    guest_write(dims + kSecondaryHeight, g_scene.height);
    const uint32_t pixels = g_scene.width * g_scene.height;
    guest_write(dims + 0x30, pixels);
    guest_write(dims + 0x44, pixels);
}

// main+0xfed068: timing feedback would make the guest re-evaluate its dynamic resolution against
// the pinned ratio every frame; clear it.
void disable_timing_feedback(::Ctx* c, uint64_t, void*) {
    const uint64_t at = c->x[0] + kTimingFeedback;
    if (primary_dimensions(c->x[8]) && mem::is_mapped(at, 1)) guest_write(at, uint8_t{0});
}

// main+0xfed098: the per-frame scene-size update. Keeps the view's shader ratios in sync with the
// pinned targets and drives the double/triple-buffered rebuild one stage per frame so the
// alternate slot does not stay at the boot-time size.
void keep_scene_size(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = active_dimensions(c->x[19]);
    if (!primary_dimensions(dims)) return;
    // The view's ratio block is reached through the table at [x29 - 0x40] indexed by [x22 + 0x88].
    const uint64_t index = c->x[22] + 0x88;
    const uint64_t table = c->x[29] - 0x40;
    uint64_t view = 0;
    if (mem::is_mapped(index, 4) && mem::is_mapped(table, 8)) {
        const uint64_t slot = guest_read<uint64_t>(table) + 8ull * guest_read<uint32_t>(index);
        const uint32_t base_w = guest_read<uint32_t>(dims + kBaseWidth);
        const uint32_t base_h = guest_read<uint32_t>(dims + kBaseHeight);
        if (base_w && base_h && mem::is_mapped(slot, 8)) {
            view = guest_read<uint64_t>(slot);
            if (mem::is_mapped(view + kRenderRatio, 12)) {
                const float rx = static_cast<float>(g_scene.width) / base_w;
                const float ry = static_cast<float>(g_scene.height) / base_h;
                guest_write(view + kRenderRatio, rx);
                guest_write(view + kRenderRatio + 4, ry);
                const uint32_t px = static_cast<uint32_t>(rx * 100.0f);
                const uint32_t py = static_cast<uint32_t>(ry * 100.0f);
                guest_write(view + kRenderPercent, px | (py << 8));
            }
        }
    }
    const bool size_mismatch = guest_read<uint32_t>(dims + kWidth) != g_scene.width ||
                               guest_read<uint32_t>(dims + kHeight) != g_scene.height ||
                               guest_read<uint32_t>(dims + kSecondaryWidth) != g_scene.width ||
                               guest_read<uint32_t>(dims + kSecondaryHeight) != g_scene.height;
    const bool forced = (c->x[21] & 1) != 0;   // the guest itself asked for a resize this frame
    if (view && mem::is_mapped(view + kRebuildStage, 6)) {
        const uint32_t stage = guest_read<uint32_t>(view + kRebuildStage);
        if (size_mismatch || forced) {
            if (stage == 0) {
                g_rebuild_view = 0;
                g_rebuild_stage = 0;
            } else {
                g_rebuild_view = view;
                g_rebuild_stage = 1;
                guest_write<uint32_t>(view + kRebuildStage, 1);
                guest_write<int16_t>(view + kRebuildFrames, 2);
            }
            c->x[0] = 1;   // the guest rebuilds the scene targets
            return;
        }
        if (g_rebuild_view == view && g_rebuild_stage > 0 && g_rebuild_stage < 3) {
            ++g_rebuild_stage;
            guest_write<uint32_t>(view + kRebuildStage, g_rebuild_stage);
            guest_write<int16_t>(view + kRebuildFrames, static_cast<int16_t>(3 - g_rebuild_stage));
            c->x[0] = 1;
            return;
        }
        if (g_rebuild_view == view) {
            g_rebuild_view = 0;
            g_rebuild_stage = 0;
        }
        // Keep stage idle (4) with one frame left so the ratio evaluator takes its no-op path
        // instead of re-entering dynamic-resolution evaluation against the pinned ratio.
        guest_write<uint32_t>(view + kRebuildStage, 4);
        guest_write<int16_t>(view + kRebuildFrames, 1);
        c->x[0] = 0;
        return;
    }
    c->x[0] = size_mismatch ? 1 : 0;
}

// main+0xfed180: the alternate resize path. The guest's own ratios must not shrink the pinned
// target before reconstruction.
void pin_alternate_resize(::Ctx* c, uint64_t, void*) {
    const uint64_t dims = c->x[8];
    if (!primary_dimensions(dims)) return;
    guest_write(dims + kWidth, g_scene.width);
    guest_write(dims + kHeight, g_scene.height);
    c->v[2].f[0] = 1.0f;
    c->v[3].f[0] = 1.0f;
}

// main+0x1079770: the scene-size writer. The entry hook answers the call and leaves x0 = 1.
int write_scene_size(::Ctx* c, uint64_t, void*) {
    if (!g_scene.width || !g_scene.height) return 0;
    const uint64_t dims = c->x[1] - kWidth;
    if (!primary_dimensions(dims) || c->x[2] != dims + kHeight || c->x[3] != dims + kSecondaryWidth ||
        c->x[4] != dims + kSecondaryHeight)
        return 0;
    guest_write(dims + kWidth, g_scene.width);
    guest_write(dims + kHeight, g_scene.height);
    guest_write(dims + kSecondaryWidth, g_scene.width);
    guest_write(dims + kSecondaryHeight, g_scene.height);
    return 1;
}

// main+0x10749ac: the reconstruction-output check compares the freshly built target against the
// cached scene record. At native resolution they match on the first update while the output is
// still 8x8; clear Z so the guest takes the resize branch.
void check_reconstruction_output(::Ctx* c, uint64_t, void*) {
    if (!c->Z) return;
    const uint64_t target = c->x[19];
    if (!mem::is_mapped(target, 0x40)) return;
    const uint64_t render = guest_read<uint64_t>(target);
    if (!primary_dimensions(active_dimensions(render))) return;
    const uint64_t output_size = guest_read<uint64_t>(target + 8) + 0x1914;
    if (!mem::is_mapped(output_size, 8)) return;
    const uint32_t width = guest_read<uint32_t>(output_size);
    const uint32_t height = guest_read<uint32_t>(output_size + 4);
    if (width > 8 && height > 8 &&
        (width != guest_read<uint32_t>(target + 0x38) || height != guest_read<uint32_t>(target + 0x3c)))
        c->Z = 0;
}

// main+0x107a170: the guest uses this selector for both allocation and rendering. At a fixed
// scene size the half-size path must not allocate half the scene; answer "full size" and return.
int use_full_size_effects(::Ctx* c, uint64_t, void*) {
    c->x[0] = 0;
    return 1;
}

// True when [at, at + bytes) is mapped and writable for a guest write. The heap page table answers
// the primary heap quickly for the whole range; other mappings walk every host region the range
// covers and require committed, non-guard, writable pages in each one.
bool guest_writable(uint64_t at, size_t bytes) {
    if (!at || bytes == 0 || bytes > UINT64_MAX - at) return false;
    const uint64_t end = at + bytes;
    if (!mem::is_mapped(at, bytes)) return false;
    const int rw = mem::heap_rw_pages(at, bytes);
    if (rw >= 0) return rw == 1;
    uint64_t cur = at;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof mbi) != sizeof mbi) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD)) return false;
        const DWORD p = mbi.Protect & 0xFFu;
        if (p != PAGE_READWRITE && p != PAGE_WRITECOPY && p != PAGE_EXECUTE_READWRITE && p != PAGE_EXECUTE_WRITECOPY) return false;
        const uint64_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uint64_t region = static_cast<uint64_t>(mbi.RegionSize);
        if (region == 0 || base > UINT64_MAX - region) return false;
        const uint64_t next = base + region;
        if (next <= cur) return false;
        cur = std::min(end, next);
    }
    return true;
}

// main+0x1074d20: the sub-pixel jitter the game gives its camera for its temporal reconstruction (and,
// through the second caller, the per-frame rotation of its noise). With the upscaler off nothing
// accumulates frames, so the offset only makes the picture shake. The call is evaluated on every
// entry because F1 or the hot file switches the upscaler while the game runs.
int zero_jitter_when_off(::Ctx* c, uint64_t, void*) {
    if (!c || !nvn::dlss_upscaler_is_bilinear()) return 0;
    const uint64_t out = c->x[8];
    if (!guest_writable(out, sizeof(uint64_t))) return 0;
    guest_write<uint64_t>(out, 0);
    return 1;
}

uint32_t read_guest_word(uint64_t at) {
    uint32_t word = 0;
    if (mem::is_mapped(at, sizeof word)) std::memcpy(&word, reinterpret_cast<const void*>(at), sizeof word);
    return word;
}

bool build_id_matches() {
    const std::string bid = cheats::main_build_id();
    return bid.size() >= 40 && bid.compare(0, 40, kXc3MainBuildId) == 0;
}

bool returns_to(uint64_t lr, uint64_t base, const uint64_t* sites, size_t count) {
    if (!base || lr < base) return false;
    const uint64_t from = lr - base;
    for (size_t i = 0; i < count; ++i)
        if (from == sites[i]) return true;
    return false;
}

double step_period() {
    const double hz = frame_limit_hz(present_interval_hz_override(), media::is_movie_playing());
    float ms[5];
    const size_t n = frame_times_recent(ms, 5);
    return frame_step_period(hz, ms, n);
}

int rate_above_60() {
    if (!g_high_rate_ready.load(std::memory_order_acquire)) return 0;
    return high_rate_above_60(step_period());
}

// main+0x1455cc0 (kFramePeriodSite). The limiter gets the period of the player's frame limit. The
// logic step follows the frames really shown when they take longer, so the game keeps its speed
// instead of running slow. A film is capped at the 60 Hz clock it was made for when the selected
// limit is above 60; an explicit 30 fps limit applies to films too. The optional scene-quality pin
// answers the GPU load calculation with a near-zero load so it keeps the top scene quality level.
void frame_period(::Ctx* c) {
    if (!c) return;
    double period = 1.0 / 60.0;
    const bool ready = g_high_rate_ready.load(std::memory_order_acquire);
    const uint64_t base = ready ? g_main_base.load(std::memory_order_acquire) : 0;
    if (ready && base) {
        const uint64_t lr = c->x[30];
        const double hz = frame_limit_hz(present_interval_hz_override(), media::is_movie_playing());
        if (returns_to(lr, base, kLimiterReturns, sizeof kLimiterReturns / sizeof kLimiterReturns[0])) {
            period = 1.0 / hz;
        } else if (g_pin_scene_quality.load(std::memory_order_relaxed) &&
                   returns_to(lr, base, kGpuLoadReturns, sizeof kGpuLoadReturns / sizeof kGpuLoadReturns[0])) {
            period = 1000.0;
        } else if (hz <= 60.0) {
            // At 60 fps (and a film at a higher limit) the stock constant period is preserved exactly; 30 fps
            // needs the period the game limiter and logic step both read.
            period = 1.0 / hz;
        } else {
            period = step_period();
        }
    }
    if (!(period > 0.0) || !std::isfinite(period)) period = 1.0 / 60.0;
    c->v[0] = {};
    c->v[0].f[0] = static_cast<float>(period);
}

// main+0x143d4e0: the frame rate, 60, or 30 where the game asked for it.
int real_frame_rate(::Ctx* c, uint64_t, void*) {
    if (!c || !g_high_rate_ready.load(std::memory_order_acquire)) return 0;
    const uint64_t base = g_main_base.load(std::memory_order_acquire);
    if (!base || read_guest_word(base + kFrameRateWordOffset) != 60) return 0;
    const int rate = rate_above_60();
    if (rate <= 0) return 0;
    c->x[0] = static_cast<uint64_t>(rate);
    return 1;
}

// main+0x10cc4: w8 = the layouts' frame rate; their step is the measured frame time, at least one
// period of this rate.
void real_layout_rate(::Ctx* c, uint64_t, void*) {
    if (!c || !g_high_rate_ready.load(std::memory_order_acquire)) return;
    if (static_cast<uint32_t>(c->x[8]) != 60) return;
    const int rate = rate_above_60();
    if (rate > 0) c->x[8] = static_cast<uint64_t>(rate);
}

// main+0x11496a4: s1 = the effects' step, clamped to at least 1/60 s. At 60 fps and below the game's
// own code is already right and runs untouched.
void real_effect_step(::Ctx* c, uint64_t, void*) {
    if (!c || !g_high_rate_ready.load(std::memory_order_acquire)) return;
    const int rate = rate_above_60();
    if (rate <= 0) return;
    const float current = c->v[1].f[0];
    if (!std::isfinite(current) || current > 1.001f / 60.0f) return;
    const double target = std::min(step_period(), 1.0 / 60.0);
    if (!(target > 0.0) || !std::isfinite(target)) return;
    c->v[1].f[0] = static_cast<float>(target);
}

// main+0x63380: counts frames down before it frees the data of a scene that is no longer shown. At
// high rates the count runs out while the render thread still draws; it is paced to at most 60
// calls a second whenever the configured effective limit is above 60. The configured limit, not a
// moving average of earlier frame times, decides: after a slow load the first fast frames are still
// paced. At 60 fps and below every call passes through as in the stock code; a film at a higher
// limit is capped at 60 fps and is not paced. The timestamp resets on a cap change and on reinstall.
int pace_release_queue(::Ctx*, uint64_t, void*) {
    if (!g_high_rate_ready.load(std::memory_order_acquire)) return 0;
    const double hz = frame_limit_hz(present_interval_hz_override(), media::is_movie_playing());
    const int cap_milli = (std::isfinite(hz) && hz > 0.0) ? static_cast<int>(std::lround(std::min(hz, 1000.0) * 1000.0)) : 0;
    const int prev_cap = g_release_cap_milli.exchange(cap_milli, std::memory_order_acq_rel);
    if (prev_cap != cap_milli) g_release_last_ns.store(0, std::memory_order_release);
    if (!release_queue_pacing_active(hz)) return 0;
    const uint64_t now = FrameLimiter::now_ns();
    uint64_t prev = g_release_last_ns.load(std::memory_order_acquire);
    for (;;) {
        if (release_queue_hold(now, prev)) return 1;
        if (g_release_last_ns.compare_exchange_weak(prev, now, std::memory_order_acq_rel, std::memory_order_acquire)) return 0;
    }
}

void remove_fast_rate_hooks() {
    for (uint32_t& id : g_fast_rate_hooks) {
        if (id) hook_remove(id);
        id = 0;
    }
    g_release_last_ns.store(0, std::memory_order_relaxed);
    g_release_cap_milli.store(0, std::memory_order_relaxed);
}

bool install_fast_rate_hooks(uint64_t base) {
    remove_fast_rate_hooks();
    for (size_t i = 0; i < sizeof kFastRateSites / sizeof kFastRateSites[0]; ++i) {
        const uint64_t addr = base + kFastRateSites[i].offset;
        if (i == 0)
            g_fast_rate_hooks[i] = hook_add_entry(addr, &real_frame_rate);
        else if (i == 1)
            g_fast_rate_hooks[i] = hook_add_inline(addr, &real_layout_rate);
        else if (i == 2)
            g_fast_rate_hooks[i] = hook_add_inline(addr, &real_effect_step);
        else if (i == 3)
            g_fast_rate_hooks[i] = hook_add_entry(addr, &pace_release_queue);
        else
            g_fast_rate_hooks[i] = 0;
        if (!g_fast_rate_hooks[i]) {
            NXLOG_W(kTag, "high frame rate: site %s could not be hooked; frame limit limited to 60 fps", kFastRateSites[i].name);
            remove_fast_rate_hooks();
            return false;
        }
    }
    return true;
}

void remove_high_rate_hooks() {
    g_high_rate_ready.store(false, std::memory_order_release);
    remove_fast_rate_hooks();
    if (g_frame_period_installed && g_frame_period_original) fn_register(g_frame_period_addr, g_frame_period_original);
    g_frame_period_installed = false;
    g_frame_period_original = nullptr;
    g_frame_period_addr = 0;
    g_main_base.store(0, std::memory_order_release);
    g_release_last_ns.store(0, std::memory_order_relaxed);
    g_release_cap_milli.store(0, std::memory_order_relaxed);
}

bool install_high_rate_hooks(uint64_t base) {
    remove_high_rate_hooks();
    if (!base) {
        NXLOG_W(kTag, "high frame rate: no main build address; frame limit limited to 60 fps");
        return false;
    }
    const game::Info& title = game::info();
    if (!title.id || std::strcmp(title.id, "xc3ns2") != 0 || !title.version || std::strcmp(title.version, "3.0.0") != 0) {
        NXLOG_W(kTag, "high frame rate: the registered title is not XC3 3.0.0; frame limit limited to 60 fps");
        return false;
    }
    if (!build_id_matches()) {
        const std::string bid = cheats::main_build_id();
        NXLOG_W(kTag, "high frame rate: main build id '%s' does not match XC3 3.0.0 build %s; frame limit limited to 60 fps",
                bid.empty() ? "unknown" : bid.c_str(), kXc3MainBuildId);
        return false;
    }
    if (const char* bad = verify_high_rate_sites([base](uint64_t offset) { return read_guest_word(base + offset); })) {
        NXLOG_W(kTag, "high frame rate: site %s does not match XC3 3.0.0 build %s; frame limit limited to 60 fps", bad, kXc3MainBuildId);
        return false;
    }
    const uint64_t period_addr = base + kFramePeriodSite.offset;
    nxrt::GuestFn original = fn_lookup(period_addr);
    if (!original || original == &frame_period) {
        NXLOG_W(kTag, "high frame rate: frame_period function at main+0x%llx has no registered original; frame limit limited to 60 fps",
                static_cast<unsigned long long>(kFramePeriodSite.offset));
        return false;
    }
    g_main_base.store(base, std::memory_order_release);
    g_frame_period_original = original;
    g_frame_period_addr = period_addr;
    fn_register(period_addr, &frame_period);
    g_frame_period_installed = true;
    if (!install_fast_rate_hooks(base)) {
        remove_high_rate_hooks();
        return false;
    }
    g_high_rate_ready.store(true, std::memory_order_release);
    NXLOG_I(kTag, "frame rate: XC3 high-rate hooks installed (frame period, menus, effects, scene unloading); above 60 fps applies only when a limit above 60 is selected");
    return true;
}

}  // namespace

double frame_limit_hz(double override_hz, bool movie_playing) {
    double hz = override_hz;
    if (!std::isfinite(hz) || hz <= 0.0) hz = 60.0;
    if (hz < 30.0) hz = 30.0;
    if (hz > 240.0) hz = 240.0;
    return movie_playing && hz > 60.0 ? 60.0 : hz;
}

double frame_step_period(double limit_hz, const float* samples_ms, std::size_t count) {
    if (!std::isfinite(limit_hz) || limit_hz <= 0.0) limit_hz = 60.0;
    const double limit = 1.0 / limit_hz;
    if (!samples_ms || count == 0) return limit;
    double sum = 0.0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const float sample = samples_ms[i];
        if (!std::isfinite(sample) || sample <= 0.0f) continue;
        sum += std::min(static_cast<double>(sample), 50.0);
        ++n;
    }
    if (n == 0 || !(sum > 0.0)) return limit;
    const double mean_ms = sum / static_cast<double>(n);
    return mean_ms > limit * 1000.0 * 1.08 ? mean_ms / 1000.0 : limit;
}

int high_rate_above_60(double step_period) {
    if (!std::isfinite(step_period) || !(step_period > 0.0)) return 0;
    const double rate = 1.0 / step_period;
    if (!std::isfinite(rate) || rate > 1000.0) return 0;
    const long rounded = std::lround(rate);
    return rounded > 60 ? static_cast<int>(rounded) : 0;
}

bool release_queue_pacing_active(double effective_hz) {
    return std::isfinite(effective_hz) && effective_hz > 60.0;
}

bool release_queue_hold(uint64_t now_ns, uint64_t last_ns) {
    return last_ns != 0 && now_ns >= last_ns && now_ns - last_ns < kReleaseQueueMinIntervalNs;
}

SceneSize scene_size_for(int out_w, int out_h, double share) {
    if (out_w <= 0 || out_h <= 0 || !(share > 0.0)) return {};
    // XC3's DLSS network (method 0, up to 2x) rejects inputs below 0.5x output.
    const double s = std::max(share, 0.5);
    int w = fixed_render_dimension(out_w, s);
    int h = fixed_render_dimension(out_h, s);
    if (w <= 0 || h <= 0) return {};
    clamp_xc3_scene(w, h);   // the guest never builds a scene above 1920x1080
    return {static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
}

SceneSize output_size_for_config() {
    const int h = play::render_output_height();
    int w = h * 16 / 9;
    const std::string am = config_get_str("am", "resolution", "");
    const size_t x = am.find_first_of("xX");
    if (x != std::string::npos) {
        const int pw = std::atoi(am.c_str());
        if (pw >= 640 && pw <= 7680) w = pw;
    }
    return {static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
}

const char* verify_guest_sites(uint64_t base) {
    return verify_scene_sites([base](uint64_t offset) { return read_guest_word(base + offset); });
}

bool install_scene_hooks(uint64_t base, SceneSize scene) {
    remove_scene_hooks();
    g_scene = scene;
    if (!g_scene.width || !g_scene.height) {
        NXLOG_W(kTag, "scene: no pinned size, not installing the scene hooks");
        g_scene = {};
        return false;
    }
    if (const char* bad = verify_guest_sites(base)) {
        NXLOG_E(kTag, "scene: main at 0x%llx does not match XC3 3.0.0 (site %s); refusing to install the scene hooks and "
                      "leaving the shared renderer's scaling in charge",
                static_cast<unsigned long long>(base), bad);
        g_scene = {};
        return false;
    }
    g_hook_ids[0] = hook_add_inline(base + 0x0fec414, &pin_target_creation);
    g_hook_ids[1] = hook_add_inline(base + 0x0fed068, &disable_timing_feedback);
    g_hook_ids[2] = hook_add_inline(base + 0x0fed098, &keep_scene_size);
    g_hook_ids[3] = hook_add_inline(base + 0x0fed180, &pin_alternate_resize);
    g_hook_ids[4] = hook_add_entry(base + 0x1079770, &write_scene_size);
    g_hook_ids[5] = hook_add_inline(base + 0x10749ac, &check_reconstruction_output);
    g_hook_ids[6] = hook_add_entry(base + 0x107a170, &use_full_size_effects);
    for (const uint32_t id : g_hook_ids) {
        if (id) continue;
        NXLOG_W(kTag, "scene: not every scene hook could be bound; removing the partial install");
        remove_scene_hooks();
        return false;
    }
    return true;
}

void remove_scene_hooks() {
    for (uint32_t& id : g_hook_ids) {
        if (id) hook_remove(id);
        id = 0;
    }
    g_rebuild_view = 0;
    g_rebuild_stage = 0;
    g_scene = {};
    if (g_published_scene) {
        gfx::tuning().fixed_scene_width.store(0, std::memory_order_relaxed);
        gfx::tuning().fixed_scene_height.store(0, std::memory_order_relaxed);
        gfx::tuning().fixed_scene_host_scale_enabled.store(false, std::memory_order_release);
        g_published_scene = false;
    }
}

namespace {

void remove_jitter_hook() {
    if (g_jitter_hook) hook_remove(g_jitter_hook);
    g_jitter_hook = 0;
}

bool install_jitter_hook(uint64_t base) {
    remove_jitter_hook();
    if (read_guest_word(base + kJitterSite.offset) != kJitterSite.word) {
        NXLOG_W(kTag, "jitter: site %s does not match XC3 3.0.0; the camera jitter stays on with the upscaler off", kJitterSite.name);
        return false;
    }
    g_jitter_hook = hook_add_entry(base + kJitterSite.offset, &zero_jitter_when_off);
    if (!g_jitter_hook)
        NXLOG_W(kTag, "jitter: site %s could not be hooked; the camera jitter stays on with the upscaler off", kJitterSite.name);
    return g_jitter_hook != 0;
}

void apply_play_settings(const play::Settings& s) {
    g_pin_scene_quality.store(s.display.pin_scene_quality, std::memory_order_relaxed);
    if (s.display.pin_scene_quality && !g_high_rate_ready.load(std::memory_order_acquire))
        NXLOG_W(kTag, "scene quality pin: XC3 high-rate hook sites are not active; the option has no effect and the frame limit stays at 60 fps");
    if (s.display.render_above_1080p != g_render_above_1080p)
        NXLOG_I(kTag, "render_above_1080p: saved; the change applies after the game restarts");
}

void remove_render_hooks();

void install_render_hooks(uint64_t base, const play::DisplaySettings& d, int, int) {
    remove_render_hooks();
    g_pin_scene_quality.store(d.pin_scene_quality, std::memory_order_relaxed);
    g_render_above_1080p = d.render_above_1080p;
    const SceneSize out = output_size_for_config();
    const std::string key = config_get_str("upscale", "render_quality", "native");
    const RenderQualityMode* quality = render_quality_mode(key.c_str());
    // A share of 0 is the console mode: the game's own dynamic resolution. No pin and no scene hooks,
    // exactly what a build without them does.
    if (!quality || quality->share <= 0.0) {
        install_jitter_hook(base);
        install_high_rate_hooks(base);
        if (d.pin_scene_quality && !g_high_rate_ready.load(std::memory_order_acquire))
            NXLOG_W(kTag, "scene quality pin: XC3 high-rate hook sites are not active; the option has no effect and the frame limit stays at 60 fps");
        if (d.render_above_1080p)
            NXLOG_W(kTag, "render_above_1080p: inactive in console mode (the game sizes its own scene)");
        NXLOG_I(kTag, "scene: the game's own dynamic resolution (render_quality=%s), output %ux%u, no scene pin",
                quality ? quality->key : key.c_str(), out.width, out.height);
        nvn::set_game_viewport_info(out.width, out.height, out.width, out.height, false);
        return;
    }
    const SceneSize scene = scene_size_for(static_cast<int>(out.width), static_cast<int>(out.height), quality->share);
    if (quality->share < 0.5)
        NXLOG_W(kTag, "render_quality=%s (%.0f%%) clamped to 50%% (%ux%u) because XC3's DLSS network requires >= 0.5x input",
                quality->key, quality->share * 100.0, scene.width, scene.height);
    const bool host_verified = d.render_above_1080p && build_id_matches();
    const float host = fixed_scene_host_scale_for(host_verified, static_cast<int>(out.height), quality->share,
                                                  static_cast<int>(scene.height));
    // The title's scene and reconstruction stop at 1920x1080. A share above that is not
    // silently rescaled into a larger buffer: report the selection the title cannot honour so
    // the setting is not mistaken for a higher-resolution render.
    {
        const double share = std::max(quality->share, 0.5);
        const int requested_w = fixed_render_dimension(static_cast<int>(out.width), share);
        const int requested_h = fixed_render_dimension(static_cast<int>(out.height), share);
        if (requested_w > 0 && requested_h > 0 &&
            (requested_w != static_cast<int>(scene.width) || requested_h != static_cast<int>(scene.height)) &&
            !(host_verified && host != 1.0f)) {
            NXLOG_W(kTag, "render_quality=%s requests %dx%d at a %ux%u output, but XC3's scene tops out at %dx%d; "
                          "rendering %ux%u. The fixed presets above the title's limit therefore share this scene size.",
                    quality->key, requested_w, requested_h, out.width, out.height,
                    kXc3SceneMaxWidth, kXc3SceneMaxHeight, scene.width, scene.height);
        }
    }
    if (!install_scene_hooks(base, scene)) {
        remove_render_hooks();
        return;
    }
    install_jitter_hook(base);   // independent of the scene pin; a mismatch leaves the scene hooks installed
    install_high_rate_hooks(base);
    if (d.pin_scene_quality && !g_high_rate_ready.load(std::memory_order_acquire))
        NXLOG_W(kTag, "scene quality pin: XC3 high-rate hook sites are not active; the option has no effect and the frame limit stays at 60 fps");
    // The shared renderer reads this once, before the first scene texture: leave a scene target of
    // exactly this size at 1x and do not derive the size from the share a second time. The explicit
    // opt-in additionally lets the host render that verified fixed scene and its half/quarter targets
    // at the selected size, including smaller sizes after a live switch to a lower preset; every other
    // case keeps the stock fixed-scene rule.
    if (d.render_above_1080p && !host_verified) {
        const std::string bid = cheats::main_build_id();
        NXLOG_W(kTag, "render_above_1080p: inactive because main build id '%s' does not match XC3 3.0.0 build %s",
                bid.empty() ? "unknown" : bid.c_str(), kXc3MainBuildId);
    }
    gfx::tuning().fixed_scene_width.store(static_cast<int>(scene.width), std::memory_order_relaxed);
    gfx::tuning().fixed_scene_height.store(static_cast<int>(scene.height), std::memory_order_relaxed);
    gfx::tuning().fixed_scene_host_scale_enabled.store(host_verified, std::memory_order_release);
    g_published_scene = true;
    nvn::set_game_viewport_info(scene.width, scene.height, out.width, out.height, false);
    if (host_verified && host != 1.0f) {
        int rendered_w = 0, rendered_h = 0;
        fixed_scene_render_extent(static_cast<int>(scene.width), static_cast<int>(scene.height), host, &rendered_w, &rendered_h);
        NXLOG_I(kTag, "scene: the game builds %ux%u, rendered at %dx%d (render_quality=%s, output %ux%u)",
                scene.width, scene.height, rendered_w, rendered_h, quality->key, out.width, out.height);
    } else if (d.render_above_1080p && host_verified)
        NXLOG_I(kTag, "render_above_1080p: enabled, the scene already matches the selected share (%s at %ux%u output)",
                quality->key, out.width, out.height);
    NXLOG_I(kTag, "fixed primary scene %ux%u (%s), output %ux%u, hook sites verified against build "
                  "D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1",
            scene.width, scene.height, quality->key, out.width, out.height);
}

void remove_render_hooks() {
    remove_jitter_hook();
    remove_high_rate_hooks();
    remove_scene_hooks();
    g_pin_scene_quality.store(false, std::memory_order_relaxed);
    g_render_above_1080p = false;
}

}  // namespace

bool high_rate_ready() { return g_high_rate_ready.load(std::memory_order_acquire); }

const play::GamePlay& xc3_game_play() {
    static const play::GamePlay play = [] {
        play::GamePlay p;
        p.frame_update = kFrameUpdate;             // the one frame boundary; play.cpp adds it before install
        p.steps_at_frame_limit = true;             // frame_period drives the logic step from the selected limit
        p.high_rate_ready = &high_rate_ready;      // above 60 requires the verified sites above
        p.scene_quality_pin = true;                // the frame_period callback can pin the scene quality level
        p.render_above_1080p = true;               // the verified fixed scene can opt in to host scaling above or below its 1920x1080 guest scene
        p.settings_changed = &apply_play_settings; // F1 Display page toggles the scene-quality pin live
        p.fixed_render_resolution = true;          // the scene hooks below size the scene; NVN must not
        p.fixed_render_resolution_console = true;  // console mode leaves the scene to the game's own dynamic resolution
        p.scene_size = [](int out_w, int out_h, double share, bool render_above_1080p, int* w, int* h) {
            if (!w || !h) return false;
            const SceneSize s = scene_size_for(out_w, out_h, share);
            if (!s.width || !s.height) return false;
            int fixed_w = static_cast<int>(s.width), fixed_h = static_cast<int>(s.height);
            if (render_above_1080p) {
                // A running session keeps the guest scene it built at start-up; the host scale brings that scene to the
                // selected share. Without a published scene (or with the opt-in off), report the scene a fresh start builds.
                const int published_w = gfx::tuning().fixed_scene_width.load(std::memory_order_acquire);
                const int published_h = gfx::tuning().fixed_scene_height.load(std::memory_order_acquire);
                if (published_w > 0 && published_h > 0) {
                    fixed_w = published_w;
                    fixed_h = published_h;
                }
            }
            const float host = fixed_scene_host_scale_for(render_above_1080p, out_h, share, fixed_h);
            fixed_scene_render_extent(fixed_w, fixed_h, host, w, h);
            return *w > 0 && *h > 0;
        };
        p.install_render = &install_render_hooks;  // called before the frame-boundary hook
        p.remove = &remove_render_hooks;           // called by play::stop()
        return p;
    }();
    return play;
}

const game::Info& full_info() {
    static const game::Info info = core_info();   // core_info already carries play in a gfx build
    return info;
}

}  // namespace nxrt::games::xc3ns2

void nxrt_register_game_xc3ns2() { nxrt::game::set_current(&nxrt::games::xc3ns2::full_info()); }
