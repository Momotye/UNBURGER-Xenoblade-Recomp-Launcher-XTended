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
// effects, scene unloading, animated objects, faces and appearing weapons above 60 fps. The
// frame-period, menu/effect and scene-unloading group requires the XC3 3.0.0 title, main build id
// and its instruction words, and otherwise leaves the stock 60 fps behavior. The animation hooks
// check their own instruction words and stay off, without disabling that group, when their sites
// or originals are unavailable.
#include "xc3ns2_game.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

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
#include "nxrt/module.h"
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
// The loader state of the frame-rate word read: disabled before install and after removal, synthetic
// when no loader-registered main exists (host-memory tests), or the lifetime token of the pinned main
// module instance. The values are written and read as one atomically ordered state, so a teardown
// or a failed pin can never be mistaken for the synthetic fallback.
constexpr uint64_t kRateWordStateDisabled = 0;
constexpr uint64_t kRateWordStateSynthetic = UINT64_MAX;
std::atomic<uint64_t> g_rate_word_state{kRateWordStateDisabled};
std::atomic<bool> g_optional_active{false};
std::atomic<bool> g_pin_scene_quality{false};
std::atomic<uint64_t> g_release_last_ns{0};
std::atomic<int> g_release_cap_milli{0};
uint32_t g_clip_hook = 0;
uint32_t g_model_hooks[2]{};

// What a model shows of the current tick, for the frames up to the next one.
struct ShownTick {
    std::chrono::steady_clock::time_point since;
    uint64_t epoch = 0;
    uint64_t data = 0;
    uint64_t state = 0;
    uint64_t marker = 0;
    uint32_t slot = 0;
    bool fade = false;
    float fade_from = 0.0f;
    std::vector<uint64_t> set;   // per ring and part, in the order of kTickRings
};
std::mutex g_shown_mutex;   // models are updated on several threads
std::unordered_map<uint64_t, ShownTick> g_shown;
std::atomic<size_t> g_shown_count{0};
std::atomic<uint64_t> g_shown_epoch{1};
thread_local uint64_t t_active_entry = 0;

struct ActiveEntryGuard {
    uint64_t prev;
    explicit ActiveEntryGuard(uint64_t addr) : prev(t_active_entry) { t_active_entry = addr; }
    ~ActiveEntryGuard() { t_active_entry = prev; }
};

void clear_shown_models() {
    std::lock_guard lock(g_shown_mutex);
    g_shown_epoch.fetch_add(1, std::memory_order_acq_rel);
    g_shown.clear();
    g_shown_count.store(0, std::memory_order_release);
}

void forget_shown_model(uint64_t model) {
    if (!model) return;
    std::lock_guard lock(g_shown_mutex);
    if (g_shown.erase(model)) g_shown_count.store(g_shown.size(), std::memory_order_release);
}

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

// Bounds-checked access to a guest field at base+offset. A bad base, an overflowing offset,
// an unmapped field or an unwritable destination refuses the access instead of touching host memory.
bool guest_field_address(uint64_t base, uint64_t offset, uint64_t* at) {
    if (!base || base > UINT64_MAX - offset) return false;
    *at = base + offset;
    return *at != 0;
}

template <typename T>
bool read_guest_field(uint64_t base, uint64_t offset, T& value) {
    uint64_t at = 0;
    if (!guest_field_address(base, offset, &at) || !mem::is_mapped(at, sizeof value)) return false;
    value = guest_read<T>(at);
    return true;
}

template <typename T>
bool write_guest_field(uint64_t base, uint64_t offset, T value) {
    uint64_t at = 0;
    if (!guest_field_address(base, offset, &at) || !guest_writable(at, sizeof value)) return false;
    guest_write<T>(at, value);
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

// The game's effective frame limit and the optional animation gate. The map of shown model state is
// cleared when the gate opens or closes, so a state switch cannot reuse the other mode's entries.
double effective_limit_hz() {
    return frame_limit_hz(present_interval_hz_override(), media::is_movie_playing());
}

void sync_optional_active(bool active) {
    const bool prev = g_optional_active.exchange(active, std::memory_order_acq_rel);
    if (prev != active) clear_shown_models();
}

bool optional_rate_active() {
    const bool active = g_high_rate_ready.load(std::memory_order_acquire) && effective_limit_hz() > 60.0;
    if (g_optional_active.load(std::memory_order_acquire) != active) sync_optional_active(active);
    return active;
}

// The frame-rate word is read every call, never cached: it changes between 30 and 60 during play.
// A pinned main module reads through the loader with its lifetime instance token; a failed pin, an
// unknown real image or the disabled state after removal returns 0 without a raw read. Only the
// explicit synthetic state (no loader-registered main; host-memory tests) uses the mapping-safe
// reader.
uint32_t frame_rate_word(uint64_t base, uint64_t at) {
    const uint64_t state = g_rate_word_state.load(std::memory_order_acquire);
    if (state == kRateWordStateDisabled) return 0;
    if (state == kRateWordStateSynthetic) return read_guest_word(at);
    uint32_t word = 0;
    return module_read_pinned_u32(state, "main", base, at, &word) ? word : 0;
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

// main+0x143d4e0: the frame rate, 60, or 30 where the game asked for it. The hook runs on every
// use of the rate, so the word is read every time: it changes between 30 and 60 during play.
int real_frame_rate(::Ctx* c, uint64_t, void*) {
    if (!c || !g_high_rate_ready.load(std::memory_order_acquire)) return 0;
    const uint64_t base = g_main_base.load(std::memory_order_acquire);
    if (!base || frame_rate_word(base, base + kFrameRateWordOffset) != 60) return 0;
    const int rate = rate_above_60();
    if (rate <= 0) return 0;
    c->x[0] = static_cast<uint64_t>(rate);
    return 1;
}

// main+0x10cd0: s0 = the layouts' frame rate; their step is the measured frame time, at least one
// period of this rate. The rate itself, stored just before, stays at 60: the names of picked up items
// turn a time in frames into seconds with it.
void real_layout_rate(::Ctx* c, uint64_t, void*) {
    if (!c || !g_high_rate_ready.load(std::memory_order_acquire)) return;
    if (!std::isfinite(c->v[0].f[0]) || c->v[0].f[0] != 60.0f) return;
    const int rate = rate_above_60();
    if (rate > 0) c->v[0].f[0] = static_cast<float>(rate);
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

// main+0x10d36e0 (kClipUpdateSite). The times set on the last three ticks sit in a ring at +0x64,
// with "set" flags at +0xc; the game shows the slot two ticks back and clears its flag. It gets the
// time between that slot and the next one instead. The flag stays set until the frame of the next
// tick, so every frame of the interval comes through here. Any unreadable or unwritable field,
// any input outside the three-slot tick state, and every limit at or below 60 fps run the game's
// own update untouched.
int blend_clip_time(::Ctx* c, uint64_t addr, void*) {
    if (t_active_entry == addr) return 0;
    if (!c) return 0;
    if (!optional_rate_active()) return 0;
    const GuestFn original = fn_lookup(addr);
    if (!original) return 0;
    const auto fallback = [&]() -> int {
        ActiveEntryGuard guard(addr);
        original(c);
        return 1;
    };
    const uint64_t base = g_main_base.load(std::memory_order_acquire);
    if (!base || base > UINT64_MAX - kFrameRateWordOffset) return fallback();
    const uint64_t clip = c->x[0];
    if (!clip) return fallback();
    const uint32_t frame_rate = frame_rate_word(base, base + kFrameRateWordOffset);
    uint32_t slot = 0;
    if (!read_guest_field(base, kTickSlotOffset, slot) || frame_rate != 60 || slot > 2)
        return fallback();
    uint8_t slot_flag = 0;
    if (!read_guest_field(clip, 0xc + slot, slot_flag) || !(slot_flag & 1)) return fallback();
    uint8_t tick_flag = 0;
    float fraction = 0.0f;
    if (!read_guest_field(base, kTickFlagOffset, tick_flag) || !read_guest_field(base, kTickFractionOffset, fraction) ||
        !std::isfinite(fraction))
        return fallback();
    const uint32_t next = (slot + 1) % 3;
    uint8_t next_flag = 0;
    if (!read_guest_field(clip, 0xc + next, next_flag)) return fallback();
    const bool tick = (tick_flag & 1) != 0;
    uint64_t time_addr = 0, flag_addr = 0;
    if (!guest_field_address(clip, 0x64 + slot * 4, &time_addr) ||
        !guest_field_address(clip, 0xc + slot, &flag_addr) || !guest_writable(time_addr, sizeof(float)) ||
        (!tick && !guest_writable(flag_addr, sizeof(uint8_t))))
        return fallback();
    float from = 0.0f;
    if (!read_guest_field(clip, 0x64 + slot * 4, from) || !std::isfinite(from)) return fallback();
    float shown = from;
    if (next_flag & 1) {
        float to = 0.0f, length = 0.0f;
        if (!read_guest_field(clip, 0x64 + next * 4, to) || !std::isfinite(to)) return fallback();
        uint64_t data = 0;
        if (!read_guest_field(clip, 0x40, data)) return fallback();
        if (data) {
            uint16_t frames = 0;
            float scale = 0.0f;
            if (!read_guest_field(data, 0xd86, frames) || !read_guest_field(clip, 0x70, scale) ||
                !std::isfinite(scale) || scale < 0.0f)
                return fallback();
            length = static_cast<float>(frames) * scale;
            if (!std::isfinite(length)) return fallback();
        }
        const float ticks = std::clamp((tick ? 2.0f : 1.0f) - fraction * 30.0f, 0.0f, 2.0f);
        if (std::isfinite(ticks)) shown = clip_time_between(from, to, ticks, length);
    }
    guest_write<float>(time_addr, shown);
    {
        ActiveEntryGuard guard(addr);
        original(c);
    }
    if (guest_writable(time_addr, sizeof(float))) guest_write<float>(time_addr, from);
    if (!tick) {
        uint8_t flag = 0;
        if (read_guest_field(clip, 0xc + slot, flag) && guest_writable(flag_addr, sizeof(uint8_t)))
            guest_write<uint8_t>(flag_addr, static_cast<uint8_t>(flag | 1));
    }
    return 1;
}

bool install_clip_blend(uint64_t base) {
    if (read_guest_word(base + kClipUpdateSite.offset) != kClipUpdateSite.word) {
        NXLOG_W(kTag, "frame rate: site %s does not match XC3 3.0.0; animated map objects move at 30 fps", kClipUpdateSite.name);
        return false;
    }
    const uint64_t addr = base + kClipUpdateSite.offset;
    if (!fn_lookup(addr)) {
        NXLOG_W(kTag, "frame rate: site %s has no registered original; animated map objects move at 30 fps", kClipUpdateSite.name);
        return false;
    }
    g_clip_hook = hook_add_entry(addr, &blend_clip_time);
    if (!g_clip_hook) {
        NXLOG_W(kTag, "frame rate: site %s could not be hooked; animated map objects move at 30 fps", kClipUpdateSite.name);
        return false;
    }
    return true;
}

// Runs the game's update of a model (x0) with the values of kTickRings, and the model's fade,
// blended between two ticks. The game shows them unchanged for a whole tick: a Blade appeared in
// 30 steps a second at any frame rate. The first frame of a tick finds the "set" bits and gets the
// blended values in the ring; the game clears the bits, so the later frames get theirs in the copy
// on display. A model with an unreadable ring or destination, an invalid tick state, or a changed
// data or state identity clears its remembered state and runs the game's own update once with the
// original values.
void update_model_between_ticks(::Ctx* c, GuestFn original, uint64_t addr, uint64_t model, uint64_t main,
                                uint64_t state, uint64_t marker) {
    const auto run_original = [&]() {
        ActiveEntryGuard guard(addr);
        original(c);
    };
    const auto fallback = [&]() {
        forget_shown_model(model);
        run_original();
    };
    using Clock = std::chrono::steady_clock;
    uint32_t slot = 0;
    uint64_t data = 0;
    uint8_t tick_byte = 0;
    float fraction = 0.0f;
    if (!main || main > UINT64_MAX - kFrameRateWordOffset || !state ||
        !read_guest_field(main, kTickSlotOffset, slot) || !read_guest_field(model, 0x30, data) ||
        !read_guest_field(main, kTickFlagOffset, tick_byte) || !read_guest_field(main, kTickFractionOffset, fraction) ||
        !std::isfinite(fraction) || slot > 2 || !data) {
        fallback();
        return;
    }
    const uint32_t next = (slot + 1) % 3;
    const bool tick = (tick_byte & 1) != 0;
    const float ticks = std::clamp((tick ? 2.0f : 1.0f) - fraction * 30.0f, 0.0f, 2.0f);
    if (!std::isfinite(ticks)) {
        fallback();
        return;
    }
    const Clock::time_point now = Clock::now();
    const uint64_t epoch = g_shown_epoch.load(std::memory_order_acquire);

    ShownTick shown;
    bool known = false;
    if (g_shown_count.load(std::memory_order_acquire)) {
        std::lock_guard lock(g_shown_mutex);
        if (const auto it = g_shown.find(model); it != g_shown.end()) {
            const bool valid = it->second.epoch == epoch && it->second.data == data && it->second.state == state &&
                               it->second.marker == marker && it->second.slot == slot && now >= it->second.since &&
                               now - it->second.since < std::chrono::milliseconds(60);
            if (valid) {
                known = true;
                shown = it->second;
            } else {
                g_shown.erase(it);
                g_shown_count.store(g_shown.size(), std::memory_order_release);
            }
        }
    }
    bool any = shown.fade;
    struct ModelWrite {
        uint64_t at;
        float value;
        float old;
        bool temporary;
    };
    struct Range {
        uint64_t at;
        uint64_t bytes;
    };
    std::vector<ModelWrite> writes;
    std::vector<Range> ranges;
    bool ok = true;

    uint64_t info = 0;
    for (const TickRing& ring : kTickRings) {
        if (ring.parts) {
            if (!read_guest_field(data, 0x20, info)) {
                ok = false;
                break;
            }
            break;
        }
    }
    uint8_t info_flags = 0, part_count = 0;
    if (ok && info) {
        if (!read_guest_field(info, 3, info_flags) || !read_guest_field(info, 0x95, part_count)) {
            ok = false;
        }
    }

    size_t set_count = 0;
    for (const TickRing& ring : kTickRings) {
        if (!ok) break;
        uint64_t ring_base = 0;
        if (!read_guest_field(data, ring.pointer, ring_base)) {
            ok = false;
            break;
        }
        const size_t parts = ring.parts && info ? std::max<size_t>(part_count, 1) : 1;
        const size_t first = set_count;
        set_count += parts;
        if (!ring_base || (ring.parts && (!info || !(info_flags & 2)))) continue;
        const uint64_t mask = ring.bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << ring.bits) - 1);
        const auto set_bits = [&](uint64_t record, uint64_t& bits) {
            if (ring.bits > 6) {
                bits = guest_read<uint64_t>(record + ring.flags);
                return;
            }
            bits = guest_read<uint32_t>(record + ring.flags);
        };
        const uint64_t record_bytes = uint64_t{4} * ring.stride;
        const uint64_t records_bytes = record_bytes * uint64_t{parts};
        if (ring_base > UINT64_MAX - records_bytes || !guest_writable(ring_base, records_bytes)) {
            ok = false;
            break;
        }
        ranges.push_back({ring_base, records_bytes});
        for (size_t part = 0; part < parts && ok; ++part) {
            const uint64_t records = ring_base + uint64_t{4} * part * ring.stride;
            const uint64_t from = records + uint64_t{slot} * ring.stride;
            const uint64_t to = records + uint64_t{next} * ring.stride;
            uint64_t fresh = 0, next_bits = 0;
            set_bits(from, fresh);
            set_bits(to, next_bits);
            fresh &= mask;
            next_bits &= mask;
            if (!fresh && first + part >= shown.set.size()) continue;
            if (first + part >= shown.set.size()) shown.set.resize(set_count);
            uint64_t& set = shown.set[first + part];
            if (!(fresh | set)) continue;
            set = (set | fresh) & next_bits;
            any |= set != 0;
            for (int f = 0; f < ring.count && set && ok; ++f) {
                const TickField& field = ring.fields[f];
                const uint64_t bit = uint64_t{1} << field.bit;
                if (!(set & bit)) continue;
                for (uint32_t i = 0; i < field.floats; ++i) {
                    const uint32_t at = field.offset + i * 4;
                    const float a = guest_read<float>(from + at), b = guest_read<float>(to + at);
                    if (!std::isfinite(a) || !std::isfinite(b)) {
                        ok = false;
                        break;
                    }
                    // The start of another appearance is not motion.
                    if (ring.parts && field.bit == 0 && std::abs(b - a) > 0.5f) continue;
                    const float value = tick_value_between(a, b, ticks);
                    if (fresh & bit) {
                        writes.push_back({from + at, value, a, true});
                    } else {
                        const uint64_t dest = records + uint64_t{3} * ring.stride + at;
                        writes.push_back({dest, value, guest_read<float>(dest), false});
                    }
                }
            }
        }
    }

    if (ok && shown.set.size() > set_count) shown.set.resize(set_count);

    // The fade: a ring of floats at +0xa70, FLT_MAX where the logic set none, and the value on
    // display at +0xa88.
    constexpr float kNone = std::numeric_limits<float>::max();
    uint8_t model_flags = 0;
    if (ok && !read_guest_field(model, 0xac6, model_flags)) ok = false;
    if (ok && !(model_flags & 4)) {
        const uint64_t from_offset = 0xa70 + slot * 4;
        const uint64_t next_offset = 0xa70 + next * 4;
        float fresh = 0.0f, to = 0.0f;
        if (!read_guest_field(model, from_offset, fresh) || !read_guest_field(model, next_offset, to) ||
            !std::isfinite(fresh) || !std::isfinite(to)) {
            ok = false;
        } else {
            if (fresh != kNone) shown.fade_from = fresh;
            shown.fade = (shown.fade || fresh != kNone) && to != kNone;
            any |= shown.fade;
            if (shown.fade) {
                const uint64_t dest_offset = fresh != kNone ? from_offset : 0xa88;
                const float value = tick_value_between(shown.fade_from, to, ticks);
                uint64_t dest = 0;
                if (!guest_field_address(model, dest_offset, &dest) || !guest_writable(dest, sizeof(float))) {
                    ok = false;
                } else {
                    ranges.push_back({dest, sizeof(float)});
                    writes.push_back({dest, value, guest_read<float>(dest), false});
                }
            }
        }
    }

    if (!ok) {
        fallback();
        return;
    }
    for (const Range& range : ranges) {
        if (!guest_writable(range.at, range.bytes)) {
            fallback();
            return;
        }
    }
    for (const ModelWrite& w : writes) guest_write<float>(w.at, w.value);

    run_original();

    bool restore_ok = true;
    for (const Range& range : ranges) {
        if (!guest_writable(range.at, range.bytes)) {
            restore_ok = false;
            break;
        }
    }
    if (restore_ok)
        for (const ModelWrite& w : writes)
            if (w.temporary) guest_write<float>(w.at, w.old);
    if (!any && !known) return;
    std::lock_guard lock(g_shown_mutex);
    if (g_shown_epoch.load(std::memory_order_acquire) != epoch) {
        g_shown.erase(model);
        g_shown_count.store(g_shown.size(), std::memory_order_release);
        return;
    }
    if (any && !tick) {
        if (shown.since == Clock::time_point{}) shown.since = now;
        shown.epoch = epoch;
        shown.data = data;
        shown.state = state;
        shown.marker = marker;
        shown.slot = slot;
        g_shown.insert_or_assign(model, std::move(shown));
        if (g_shown.size() > 1024) {
            std::erase_if(g_shown, [&](const auto& e) {
                return e.second.since <= now && now - e.second.since > std::chrono::seconds(1);
            });
            while (g_shown.size() > 1024) {
                auto oldest = g_shown.begin();
                for (auto it = g_shown.begin(); it != g_shown.end(); ++it)
                    if (it->second.since < oldest->second.since) oldest = it;
                g_shown.erase(oldest);
            }
        }
    } else {
        g_shown.erase(model);
    }
    g_shown_count.store(g_shown.size(), std::memory_order_release);
}

// The updates of a model for one frame, on screen and off (kModelUpdateSites). They blend the face
// (brows, lids, mouth, eyes) between two ticks with the factor at [model+0x78]+0x70. On a factor of
// exactly 0 the game copies the tick's values and drops their "set" flags, so the later frames of
// that tick have nothing to blend and the face stands still until the next one. A factor just above
// 0 shows the same values and leaves the flags alone. The face factor is raised for any eligible
// face state while the effective limit is above 60, independent of whether tick values are blended,
// and restored to 0 after the game's update.
template <int I> int keep_face_blend(::Ctx* c, uint64_t addr, void*) {
    if (t_active_entry == addr) return 0;
    if (!c) return 0;
    if (!optional_rate_active()) return 0;
    const GuestFn original = fn_lookup(addr);
    if (!original) return 0;
    const auto call_without_face = [&]() -> int {
        ActiveEntryGuard guard(addr);
        original(c);
        return 1;
    };
    const uint64_t model = c->x[0];
    const uint64_t main = g_main_base.load(std::memory_order_acquire);
    if (!model || !main || main > UINT64_MAX - kFrameRateWordOffset) {
        forget_shown_model(model);
        return call_without_face();
    }
    if (frame_rate_word(main, main + kFrameRateWordOffset) != 60) {
        forget_shown_model(model);
        return call_without_face();
    }
    uint64_t state = 0, marker = 0, factor_at = 0;
    float factor = 0.0f;
    if (!read_guest_field(model, 0x78, state) || !read_guest_field(model, 0xd38, marker) || !state || !marker ||
        !guest_field_address(state, 0x70, &factor_at) || !read_guest_field(state, 0x70, factor) ||
        !std::isfinite(factor)) {
        forget_shown_model(model);
        return call_without_face();
    }
    const bool zero_face = factor == 0.0f && guest_writable(factor_at, sizeof(float));
    const bool face_raised = zero_face && write_guest_field(state, 0x70, 1e-6f);
    update_model_between_ticks(c, original, addr, model, main, state, marker);
    if (face_raised) write_guest_field(state, 0x70, 0.0f);
    return 1;
}

bool install_face_blend(uint64_t base) {
    for (const SceneSiteWord& site : kModelUpdateSites) {
        if (read_guest_word(base + site.offset) != site.word) {
            NXLOG_W(kTag, "frame rate: site %s does not match XC3 3.0.0; faces and appearing weapons can move at 30 fps", site.name);
            return false;
        }
    }
    for (const SceneSiteWord& site : kModelUpdateSites) {
        if (!fn_lookup(base + site.offset)) {
            NXLOG_W(kTag, "frame rate: site %s has no registered original; faces and appearing weapons can move at 30 fps", site.name);
            return false;
        }
    }
    const uint32_t first = hook_add_entry(base + kModelUpdateSites[0].offset, &keep_face_blend<0>);
    if (!first) {
        NXLOG_W(kTag, "frame rate: site %s could not be hooked; faces and appearing weapons can move at 30 fps", kModelUpdateSites[0].name);
        return false;
    }
    const uint32_t second = hook_add_entry(base + kModelUpdateSites[1].offset, &keep_face_blend<1>);
    if (!second) {
        hook_remove(first);
        NXLOG_W(kTag, "frame rate: site %s could not be hooked; faces and appearing weapons can move at 30 fps", kModelUpdateSites[1].name);
        return false;
    }
    g_model_hooks[0] = first;
    g_model_hooks[1] = second;
    return true;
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
    if (g_clip_hook) hook_remove(g_clip_hook);
    g_clip_hook = 0;
    for (uint32_t& id : g_model_hooks) {
        if (id) hook_remove(id);
        id = 0;
    }
    g_rate_word_state.store(kRateWordStateDisabled, std::memory_order_release);
    g_optional_active.store(false, std::memory_order_release);
    clear_shown_models();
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
    const bool clip_blend = install_clip_blend(base);
    const bool face_blend = install_face_blend(base);
    uint64_t rate_state = kRateWordStateDisabled;
    if (base <= UINT64_MAX - kFrameRateWordOffset) {
        uint64_t rate_token = 0;
        const ModulePin rate_pin = module_pin_readable_range("main", base, base + kFrameRateWordOffset, sizeof(uint32_t), &rate_token);
        if (rate_pin == ModulePin::Pinned && rate_token != kRateWordStateDisabled && rate_token != kRateWordStateSynthetic)
            rate_state = rate_token;
        else if (rate_pin == ModulePin::Missing)
            rate_state = kRateWordStateSynthetic;
        // A loader-registered main whose range is not readable (Unreadable), or a pin without a usable
        // instance token, stays disabled and declines the high-rate path without a raw read.
    }
    g_rate_word_state.store(rate_state, std::memory_order_release);
    g_high_rate_ready.store(true, std::memory_order_release);
    NXLOG_I(kTag, "frame rate: XC3 high-rate hooks installed (frame period, menus, effects, scene unloading%s%s); above 60 fps applies only when a limit above 60 is selected",
            clip_blend ? ", animated objects" : "", face_blend ? ", faces and appearing weapons" : "");
    return true;
}

}  // namespace

uint32_t frame_rate_word_for_test(uint64_t base) {
    if (!base || base > UINT64_MAX - kFrameRateWordOffset) return 0;
    return frame_rate_word(base, base + kFrameRateWordOffset);
}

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
