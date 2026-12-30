// SPDX-License-Identifier: GPL-3.0-or-later
// Guest-memory bridge for the Dual-Instance Native Companion Second Screen.
//
// Primary Instance 1:
//   - Hooks CPadManager::move (0x71001e7a00) dynamically via nxrt::fn_register (armed via SDK boot
//     entry hook 0x7500150244 at startup, or immediately when toggled on live from F1).
//   - Samples live player world position, exact MenuMap arrow yaw (entry + 0xd70), 3D camera cone
//     yaw (0x710057bd7c), active zone / map_zone_id, currencies, CfGameFlag (0x226e8 B), FNetSave
//     (436 B), and Data Probe inventory (category 0x1c) into CompanionSharedMemory.
//   - Drains Skip Travel (0x710057b8d8) and Probe Install (0x710057e104) commands from Companion
//     on Primary's guest main thread and publishes CompanionResult responses.
//
// Companion Instance 2:
//   - Replaces hid::InputSource with an isolated synthetic source (blocking physical pads/keyboard).
//   - Auto-advances Title Screen ("ma9901" -> Continue) and opens MenuMapRoot (BtnMinus) on field.
//   - Hooks MenuMap::move (0x7100823048 / 0x71007cc3b4 / 0x7100855f38), MenuMapRoot::~MenuMapRoot
//     (0x71008667a8 / 0x7100866adc), Skip Travel UI confirm (0x71007e04f8), and ProbeMenu::move
//     (0x710089c040) via nxrt::fn_register.
//   - Syncs CfGameFlag, FNetSave, Probe Inventory, Credits, and Miranium in-place, updates the
//     player pin + arrow + camera view cone every frame, auto-switches map tabs on Primary zone
//     transitions, toggles 3D G-buffer/shadow skipping while MenuMap is open, and translates Win32
//     mouse drag/click/right-click/wheel onto MapCamera2D and synthetic Npad pulses.
#include "xcxns2_second_screen_state.h"

#include "nxrt/abi.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/input_source.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#ifdef NXRT_WITH_GFX
#include "nxrt/nvn_backend.h"
#include "nxrt/play.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>

namespace nxrt::games::xcxns2::second_screen {
namespace {

constexpr const char* kTag = "xcx.screen2.state";

// Verified Switch 2 DE 2.0.0 main Build ID (NSO0 + 0x40).
constexpr uint8_t kMainBuildId[20] = {
    0xCE, 0xCD, 0x40, 0x49, 0x55, 0x03, 0x5A, 0x51, 0x74, 0x7C,
    0x74, 0x6C, 0xFA, 0x65, 0x2E, 0x10, 0xD3, 0xEB, 0xBB, 0xB2,
};

// Existing lifted site hooks used strictly to arm fn_register hooks after nxmodule_register().
constexpr uint64_t kSdkBootHookAddr       = 0x7500150244ULL;
constexpr uint64_t kModelUpdateHookAddr   = 0x7100194a70ULL;

// Static roots / globals in Switch 2 DE 2.0.0 main (.bss / .got).
constexpr uint64_t kAddrGameDataPtr       = 0x7101e94408ULL;
constexpr uint64_t kAddrLevelStr          = 0x710206aee8ULL;
constexpr uint64_t kAddrZoneMgrPtr        = 0x7101ecf498ULL;
constexpr uint64_t kAddrPartyTable        = 0x7101ec88d0ULL;
constexpr uint64_t kAddrPartyInitFlag     = 0x7101ec8950ULL;
constexpr uint64_t kAddrPartyMgrPtr       = 0x7101ec8970ULL;
constexpr uint64_t kAddrActorPool         = 0x7101e94868ULL;
constexpr uint64_t kAddrActorPoolInit     = 0x7101ec88c0ULL;
constexpr uint64_t kAddrGameFlagPtr       = 0x7102067e08ULL;
constexpr uint64_t kAddrFnetTaskPtr       = 0x71020c2cf0ULL;
constexpr uint64_t kAddrItemMgrInit       = 0x7102064c20ULL;
constexpr uint64_t kAddrItemMgrBase       = 0x71020649b0ULL;
constexpr uint64_t kAddrBattleSingleton   = 0x7101e94498ULL;
constexpr uint64_t kAddrBattleInitFlag    = 0x7101e94620ULL;
constexpr uint64_t kAddrEventActiveFlag   = 0x71027b55e0ULL;
constexpr uint64_t kAddrMenuBridgePtr     = 0x71020c66a8ULL;
constexpr uint64_t kAddrGotMapSwitchVtbl  = 0x7101e310f0ULL;

// Indirectly dispatched guest functions hooked via nxrt::fn_register.
constexpr uint64_t kFnPadManagerMove      = 0x71001e7d80ULL;
constexpr uint64_t kFnPadManagerMoveThunkA= 0x71001e8b08ULL;
constexpr uint64_t kFnPadManagerMoveThunkB= 0x71001e8b0cULL;
constexpr uint64_t kFnMenuMapMoveMira     = 0x7100823048ULL;
constexpr uint64_t kFnMenuMapMoveBase     = 0x71007cc3b4ULL;
constexpr uint64_t kFnMenuMapMoveThunk    = 0x7100855f38ULL;
constexpr uint64_t kFnMenuMapRootDtor     = 0x71008667a8ULL;
constexpr uint64_t kFnMenuMapRootDtorDel  = 0x7100866adcULL;
constexpr uint64_t kFnSkipTravelConfirmUI = 0x71007e04f8ULL;
constexpr uint64_t kFnProbeMenuMove       = 0x710089c040ULL;

// Helper guest functions invoked on the guest main thread via nxrt::dispatch_call.
constexpr uint64_t kFnExecSkipTravelUI    = 0x710057b8d8ULL;
constexpr uint64_t kFnExecInstallProbeUI  = 0x710057e104ULL;
constexpr uint64_t kFnIncPlayStat         = 0x710041b074ULL;
constexpr uint64_t kFnGetCameraYawDeg     = 0x710057bd7cULL;
constexpr uint64_t kFnFnetSetSiteProbe    = 0x71003345d4ULL;
constexpr uint64_t kFnFnetRecalcYields    = 0x7100333dc0ULL;
constexpr uint64_t kFnMenuMapRefreshIcons = 0x71007ca240ULL;
constexpr uint64_t kFnMenuMapInitPlayer   = 0x71007d04b8ULL;
constexpr uint64_t kFnMapCamRegisterPin   = 0x710056fc24ULL;
constexpr uint64_t kFnPlayerConeSetYaw    = 0x7100691e58ULL;
constexpr uint64_t kFnPlayerEdgeSetYaw    = 0x710068cc30ULL;
constexpr uint64_t kFnPlayerEdgeSetVis    = 0x710068cbc8ULL;
constexpr uint64_t kFnMenuMapZoomIn       = 0x71007cc600ULL;
constexpr uint64_t kFnMenuMapZoomInGauge  = 0x710086b794ULL;
constexpr uint64_t kFnMenuMapZoomOut      = 0x71007cc9c0ULL;
constexpr uint64_t kFnMenuMapZoomOutGauge = 0x710086b7a8ULL;
constexpr uint64_t kFnMenuMapSwitchCat    = 0x7100866b08ULL;
constexpr uint64_t kFnGetMenuContext      = 0x71007b7934ULL;
constexpr uint64_t kFnShowMenuErrorPopup  = 0x71009578a4ULL;
constexpr uint64_t kFnIndoorMapCheck      = 0x710041b574ULL;
constexpr uint64_t kFnIndoorMapProject    = 0x710041b638ULL;

constexpr size_t kMaxVeins = 144u;
constexpr uint32_t kItemCatDataProbe = 0x1cu;

uint64_t steady_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

template <class T>
bool guest_read(uint64_t addr, T* out) {
    if (addr == 0 || !nxrt::mem::is_mapped(addr, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), sizeof(T));
    return true;
}

template <class T>
bool guest_write(uint64_t addr, const T& val) {
    if (addr == 0 || !nxrt::mem::is_mapped(addr, sizeof(T))) return false;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), &val, sizeof(T));
    return true;
}

bool guest_read_bytes(uint64_t addr, void* out, size_t n) {
    if (addr == 0 || n == 0 || !nxrt::mem::is_mapped(addr, n)) return false;
    std::memcpy(out, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), n);
    return true;
}

bool guest_write_bytes(uint64_t addr, const void* src, size_t n) {
    if (addr == 0 || n == 0 || !nxrt::mem::is_mapped(addr, n)) return false;
    std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(addr)), src, n);
    return true;
}

// Isolated InputSource for Companion Instance 2: ignores physical gamepads and host keyboard
// bindings, feeding only synthetic Npad button pulses advanced by guest CPadManager::move frames.
class CompanionInputSource final : public nxrt::hid::InputSource {
public:
    void poll(nxrt::hid::InputSnapshot& out) override {
        out = nxrt::hid::InputSnapshot{};
        nxrt::hid::NpadInput& pad = out.npad[0];
        pad.connected = true;
        pad.style = nxrt::hid::NpadStyle::FullKey;
        pad.buttons = active_buttons_.load(std::memory_order_acquire);
    }

    void enqueue_pulse(uint64_t buttons, int hold_frames = 3, int gap_frames = 3) {
        if (buttons == 0) return;
        std::lock_guard<std::mutex> lk(mu_);
        if (queue_.size() >= 16) return;
        queue_.push_back(Pulse{buttons, std::max(1, hold_frames), std::max(1, gap_frames)});
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.clear();
        cur_ = {};
        phase_ = Phase::Idle;
        frames_left_ = 0;
        active_buttons_.store(0, std::memory_order_release);
    }

    bool busy() const {
        std::lock_guard<std::mutex> lk(mu_);
        return phase_ != Phase::Idle || !queue_.empty();
    }

    // Called once per guest frame BEFORE orig_pad_move(c) samples Npad state.
    void step_guest_frame() {
        std::lock_guard<std::mutex> lk(mu_);
        if (phase_ == Phase::Hold) {
            if (--frames_left_ <= 0) {
                phase_ = Phase::Gap;
                frames_left_ = cur_.gap;
                active_buttons_.store(0, std::memory_order_release);
            }
            return;
        }
        if (phase_ == Phase::Gap) {
            if (--frames_left_ > 0) return;
            phase_ = Phase::Idle;
        }
        if (phase_ == Phase::Idle && !queue_.empty()) {
            cur_ = queue_.front();
            queue_.pop_front();
            phase_ = Phase::Hold;
            frames_left_ = cur_.hold;
            active_buttons_.store(cur_.buttons, std::memory_order_release);
        }
    }

private:
    enum class Phase { Idle, Hold, Gap };
    struct Pulse {
        uint64_t buttons = 0;
        int hold = 3;
        int gap = 3;
    };

    mutable std::mutex mu_;
    std::deque<Pulse> queue_;
    Pulse cur_{};
    Phase phase_ = Phase::Idle;
    int frames_left_ = 0;
    std::atomic<uint64_t> active_buttons_{0};
};

struct PendingMouseClick {
    bool valid = false;
    float norm_x = 0.5f;
    float norm_y = 0.5f;
};

struct StateBridge {
    std::atomic<bool> active{false};
    std::atomic<bool> build_verified{false};
    std::atomic<bool> dyn_hooks_installed{false};
    bool is_companion = false;
    CompanionSharedMemory* shm = nullptr;

    uint32_t sdk_boot_hook_id = 0;
    uint32_t model_hook_id = 0;

    // Saved original lifted GuestFn entries restored on shutdown.
    nxrt::GuestFn orig_pad_move          = nullptr;
    nxrt::GuestFn orig_pad_move_thunk_a  = nullptr;
    nxrt::GuestFn orig_pad_move_thunk_b  = nullptr;
    nxrt::GuestFn orig_map_move_mira     = nullptr;
    nxrt::GuestFn orig_map_move_base     = nullptr;
    nxrt::GuestFn orig_map_move_thunk    = nullptr;
    nxrt::GuestFn orig_map_root_dtor     = nullptr;
    nxrt::GuestFn orig_map_root_dtor_del = nullptr;
    nxrt::GuestFn orig_skip_confirm      = nullptr;
    nxrt::GuestFn orig_probe_menu_move   = nullptr;

    // Primary Instance 1 state.
    uint32_t save_epoch = 0;
    bool prev_on_field = false;
    uint32_t frame_counter = 0;
    float cached_cam_yaw_deg = 0.f;
    bool have_cam_yaw = false;
    uint64_t last_bulk_hash = 0;
    bool force_bulk_sync = true;
    CompanionBulkPayload scratch_bulk{};

    // Companion Instance 2 state.
    std::shared_ptr<CompanionInputSource> input_src;
    std::shared_ptr<nxrt::hid::InputSource> prev_input_src;
    uint64_t active_menu_map = 0;
    uint64_t active_menu_map_root = 0;
    uint64_t applied_bulk_gen = 0;
    int32_t last_primary_map_cat = 0;
    uint32_t last_seen_save_epoch = 0;
    uint32_t companion_frames = 0;
    uint32_t field_ready_frames = 0;
    uint32_t last_auto_pulse_frame = 0;
    bool need_icon_refresh = false;
    bool player_pin_hidden = false;
    CompanionBulkPayload companion_bulk_buf{};

    // Thread-safe mouse interaction queue (Win32 window thread -> Companion guest main thread).
    std::mutex mouse_mu;
    float pan_dx_px = 0.f;
    float pan_dy_px = 0.f;
    int pan_client_w = 1280;
    int pan_client_h = 720;
    int wheel_steps = 0;
    bool right_click_pending = false;
    PendingMouseClick click_pending{};
};

StateBridge& sb() {
    static StateBridge* s = new StateBridge;
    return *s;
}

uint64_t resolve_actor_handle(uint32_t h) {
    if ((h & 0x7ffffu) == 0) return 0;
    uint8_t init = 0;
    if (!guest_read(kAddrActorPoolInit, &init) || (init & 1u) == 0) return 0;
    uint32_t key = 0;
    uint64_t ptr = 0;
    if (static_cast<int32_t>(h) < 0) {
        const uint64_t idx = (h >> 19) & 0xfffu;
        if (guest_read(kAddrActorPool + idx * 0x18ULL + 0x1a048ULL, &key) && key == (h & 0x7ffffu)) {
            if (guest_read(kAddrActorPool + idx * 0x18ULL + 0x1a038ULL, &ptr)) return ptr;
        }
    } else if ((h & 0x8007ffffu) != 0) {
        const uint64_t idx = (h >> 19);
        if (idx < 0x1000u && guest_read(kAddrActorPool + idx * 0x18ULL + 0x20ULL, &key) && key == (h & 0x7ffffu)) {
            if (guest_read(kAddrActorPool + idx * 0x18ULL + 0x10ULL, &ptr)) return ptr;
        }
    }
    return 0;
}

const char* skip_travel_err_text(uint32_t err) {
    switch (err) {
        case 0: return "Skip Travel triggered";
        case 1: return "Locked by current condition";
        case 2: return "Cannot fast travel here in a Skell";
        case 3: return "Blocked by current game state";
        default: return "Skip Travel unavailable";
    }
}

const char* probe_install_err_text(int32_t err) {
    switch (err) {
        case 0: return "Data Probe installed";
        case 1: return "Invalid FrontierNav site or probe";
        case 3: return "No available Data Probe of this type";
        case 4: return "Insufficient Credits";
        case 5: return "Same Data Probe already installed";
        default: return "Data Probe change unavailable";
    }
}

// Forward declarations of dynamic guest wrappers.
void hook_pad_manager_move(::Ctx* c);
void hook_pad_manager_move_thunk_a(::Ctx* c);
void hook_pad_manager_move_thunk_b(::Ctx* c);
void hook_menu_map_move_mira(::Ctx* c);
void hook_menu_map_move_base(::Ctx* c);
void hook_menu_map_move_thunk(::Ctx* c);
void hook_menu_map_root_dtor(::Ctx* c);
void hook_menu_map_root_dtor_del(::Ctx* c);
void hook_skip_travel_confirm(::Ctx* c);
void hook_probe_menu_move(::Ctx* c);

void install_fn_hook(uint64_t addr, nxrt::GuestFn wrapper, nxrt::GuestFn* out_orig) {
    if (!out_orig) return;
    nxrt::GuestFn cur = nxrt::fn_lookup(addr);
    if (cur && cur != wrapper) {
        *out_orig = cur;
    }
    if (*out_orig) {
        nxrt::fn_register(addr, wrapper);
    }
}

void restore_fn_hook(uint64_t addr, nxrt::GuestFn wrapper, nxrt::GuestFn* orig_slot) {
    if (!orig_slot || !*orig_slot) return;
    if (nxrt::fn_lookup(addr) == wrapper) {
        nxrt::fn_register(addr, *orig_slot);
    }
}

bool try_install_dynamic_hooks() {
    StateBridge& g = sb();
    if (!g.active.load(std::memory_order_acquire)) return false;
    if (g.dyn_hooks_installed.load(std::memory_order_acquire)) return true;

    // Wait until nxmodule_register() has populated main's function table.
    if (!nxrt::fn_lookup(kFnPadManagerMove)) return false;

    install_fn_hook(kFnPadManagerMove, &hook_pad_manager_move, &g.orig_pad_move);
    install_fn_hook(kFnPadManagerMoveThunkA, &hook_pad_manager_move_thunk_a, &g.orig_pad_move_thunk_a);
    install_fn_hook(kFnPadManagerMoveThunkB, &hook_pad_manager_move_thunk_b, &g.orig_pad_move_thunk_b);
    if (!g.orig_pad_move && !g.orig_pad_move_thunk_a && !g.orig_pad_move_thunk_b) return false;

    if (g.is_companion) {
        install_fn_hook(kFnMenuMapMoveMira, &hook_menu_map_move_mira, &g.orig_map_move_mira);
        install_fn_hook(kFnMenuMapMoveBase, &hook_menu_map_move_base, &g.orig_map_move_base);
        install_fn_hook(kFnMenuMapMoveThunk, &hook_menu_map_move_thunk, &g.orig_map_move_thunk);
        install_fn_hook(kFnMenuMapRootDtor, &hook_menu_map_root_dtor, &g.orig_map_root_dtor);
        install_fn_hook(kFnMenuMapRootDtorDel, &hook_menu_map_root_dtor_del, &g.orig_map_root_dtor_del);
        install_fn_hook(kFnSkipTravelConfirmUI, &hook_skip_travel_confirm, &g.orig_skip_confirm);
        install_fn_hook(kFnProbeMenuMove, &hook_probe_menu_move, &g.orig_probe_menu_move);
    }

    g.dyn_hooks_installed.store(true, std::memory_order_release);
    NXLOG_I(kTag, "%s dynamic guest hooks installed (CPadManager::move=0x%llx)",
            g.is_companion ? "companion" : "primary",
            static_cast<unsigned long long>(kFnPadManagerMove));
    return true;
}

int arm_hooks_site_cb(::Ctx*, uint64_t, void*) {
    try_install_dynamic_hooks();
    return 0;
}

// ---- Primary Instance 1 helpers --------------------------------------------------------------------

void primary_read_probe_inventory(CompanionBulkPayload& out) {
    std::memset(out.probe_counts, 0, sizeof out.probe_counts);
    std::memset(out.probe_present, 0, sizeof out.probe_present);
    uint8_t init = 0;
    if (!guest_read(kAddrItemMgrInit, &init) || (init & 1u) == 0) return;

    uint64_t begin = 0, end = 0;
    uint16_t stride = 0;
    if (!guest_read(kAddrItemMgrBase + 0x148ULL, &begin) ||
        !guest_read(kAddrItemMgrBase + 0x150ULL, &end) ||
        !guest_read(kAddrItemMgrBase + 0x168ULL, &stride)) {
        return;
    }
    if (begin == 0 || end <= begin || stride < 4u || stride > 64u) return;
    const uint64_t max_bytes = std::min<uint64_t>(end - begin, static_cast<uint64_t>(stride) * 2048ULL);
    for (uint64_t off = 0; off + 4ULL <= max_bytes; off += stride) {
        uint32_t word0 = 0;
        if (!guest_read(begin + off, &word0)) break;
        const uint32_t item_id = word0 & 0x1fffu;
        if (item_id == 0) break;
        uint32_t cat = (word0 >> 13) & 0x3fu;
        if (cat == 0x3fu && stride >= 16u) {
            guest_read(begin + off + 12ULL, &cat);
        }
        const uint8_t owned = static_cast<uint8_t>((word0 >> 19) & 0xffu);
        if (cat == kItemCatDataProbe && item_id < kMaxDataProbeId && owned > 0) {
            out.probe_counts[item_id] = owned;
            out.probe_present[item_id] = 1u;
        }
    }
}

void primary_sync_bulk(StateBridge& g, uint64_t gd) {
    if (!g.shm || gd == 0) return;
    CompanionBulkPayload& b = g.scratch_bulk;
    bool ok_flags = guest_read_bytes(gd + kCfGameFlagOffset, b.cf_game_flag, kCfGameFlagBytes);
    if (!ok_flags) {
        uint64_t gf = 0, gf_p = 0, flag_buf = 0;
        if (guest_read(kAddrGameFlagPtr, &gf) && gf != 0 &&
            guest_read(gf + 0x08ULL, &gf_p) && gf_p != 0 &&
            guest_read(gf_p, &flag_buf) && flag_buf != 0) {
            ok_flags = guest_read_bytes(flag_buf, b.cf_game_flag, kCfGameFlagBytes);
        }
    }
    if (!ok_flags) return;
    if (!guest_read_bytes(gd + kFnetSaveOffset, b.fnet_save, kFnetSaveBytes)) return;
    primary_read_probe_inventory(b);

    uint64_t h = fnv1a64(b.cf_game_flag, kCfGameFlagBytes);
    h = fnv1a64(b.fnet_save, kFnetSaveBytes, h);
    h = fnv1a64(b.probe_counts, kMaxDataProbeId, h);
    h = fnv1a64(b.probe_present, kMaxDataProbeId, h);
    b.content_hash = h;

    if (g.force_bulk_sync || h != g.last_bulk_hash ||
        g.shm->bulk_gen.load(std::memory_order_relaxed) == 0ULL) {
        shm_write_bulk(g.shm, b);
        g.last_bulk_hash = h;
        g.force_bulk_sync = false;
    }
}

void primary_drain_commands(StateBridge& g, ::Ctx* c, uint64_t gd, bool on_field,
                            bool in_cutscene, bool menu_open) {
    if (!g.shm) return;
    CompanionCmd cmd{};
    while (shm_pop_command(g.shm, &cmd)) {
        if (!on_field || gd == 0) {
            shm_push_result(g.shm, cmd.seq, cmd.type, false, 3, "Main game is not on field");
            continue;
        }
        if (in_cutscene) {
            shm_push_result(g.shm, cmd.seq, cmd.type, false, 3, "Blocked during cutscene");
            continue;
        }
        if (menu_open) {
            shm_push_result(g.shm, cmd.seq, cmd.type, false, 3, "Close main-screen menu first");
            continue;
        }

        if (cmd.type == CompanionCmdType::SkipTravel) {
            const uint16_t skip_id = cmd.arg0;
            if (skip_id == 0) {
                shm_push_result(g.shm, cmd.seq, cmd.type, false, 1, "Invalid Skip Travel target");
                continue;
            }
            const ::Ctx saved = *c;
            const uint64_t scratch = (c->x[31] - 16ULL) & ~15ULL;
            if (nxrt::mem::is_mapped(scratch, 16)) {
                uint32_t err = 0;
                guest_write(scratch, err);
                c->x[31] = scratch;
                c->x[0] = static_cast<uint64_t>(skip_id);
                c->x[1] = scratch;
                nxrt::dispatch_call(c, kFnExecSkipTravelUI);
                const bool ok = (c->x[0] & 1ULL) != 0;
                guest_read(scratch, &err);
                if (ok) {
                    c->x[31] = scratch;
                    c->x[0] = 0x2a3ULL;
                    c->x[1] = 1ULL;
                    nxrt::dispatch_call(c, kFnIncPlayStat);
                }
                shm_push_result(g.shm, cmd.seq, cmd.type, ok, err,
                                ok ? "Skip Travel triggered" : skip_travel_err_text(err));
                NXLOG_I(kTag, "Primary execSkipTravelFromUI(%u) -> ok=%d err=%u",
                        static_cast<unsigned>(skip_id), ok ? 1 : 0, err);
            } else {
                shm_push_result(g.shm, cmd.seq, cmd.type, false, 3, "Guest stack scratch unmapped");
            }
            *c = saved;
        } else if (cmd.type == CompanionCmdType::InstallProbe) {
            const uint16_t vein_id = cmd.arg0;
            const uint16_t dp_id = cmd.arg1;
            if (vein_id >= kMaxVeins || dp_id == 0 || dp_id >= kMaxDataProbeId) {
                shm_push_result(g.shm, cmd.seq, cmd.type, false, 1, "Invalid probe parameters");
                continue;
            }
            const ::Ctx saved = *c;
            const uint64_t scratch = (c->x[31] - 16ULL) & ~15ULL;
            if (nxrt::mem::is_mapped(scratch, 16)) {
                int32_t err = 0;
                guest_write(scratch, err);
                c->x[31] = scratch;
                c->x[0] = static_cast<uint64_t>(vein_id);
                c->x[1] = static_cast<uint64_t>(dp_id);
                c->x[2] = scratch;
                nxrt::dispatch_call(c, kFnExecInstallProbeUI);
                const int32_t chain = static_cast<int32_t>(c->x[0]);
                guest_read(scratch, &err);
                const bool ok = (chain >= 0 && err == 0);
                g.force_bulk_sync = true;
                shm_push_result(g.shm, cmd.seq, cmd.type, ok, static_cast<uint32_t>(err),
                                ok ? "Data Probe installed" : probe_install_err_text(err));
                NXLOG_I(kTag, "Primary execInstallProbeFromUI(vein=%u, dp=%u) -> chain=%d err=%d",
                        static_cast<unsigned>(vein_id), static_cast<unsigned>(dp_id), chain, err);
            } else {
                shm_push_result(g.shm, cmd.seq, cmd.type, false, 3, "Guest stack scratch unmapped");
            }
            *c = saved;
        }
    }
}

void primary_on_frame(StateBridge& g, ::Ctx* c) {
    if (!g.shm) return;
    ++g.frame_counter;

    CompanionTelemetry t{};
    t.primary_heartbeat_ms = steady_ms();
    t.build_verified = 1u;

    uint64_t gd = 0;
    guest_read(kAddrGameDataPtr, &gd);
    guest_read_bytes(kAddrLevelStr, t.level_id, sizeof(t.level_id) - 1);
    t.level_id[sizeof(t.level_id) - 1] = '\0';

    const bool on_field = (gd != 0 && t.level_id[0] != '\0' && std::strncmp(t.level_id, "ma9901", 6) != 0);
    if (on_field && !g.prev_on_field) {
        ++g.save_epoch;
        g.force_bulk_sync = true;
    }
    g.prev_on_field = on_field;
    t.save_epoch = g.save_epoch;
    t.mem_ready = on_field ? 1u : 0u;

    if (!on_field) {
        shm_write_telemetry(g.shm, t);
        primary_drain_commands(g, c, gd, false, false, false);
        return;
    }

    uint64_t zm = 0;
    if (guest_read(kAddrZoneMgrPtr, &zm) && zm != 0) {
        uint32_t zid = 0, mzid = 0;
        if (guest_read(zm + 0xa8ULL, &zid) && zid < 64u) t.zone_idx = static_cast<int32_t>(zid);
        if (guest_read(zm + 0xb0ULL, &mzid)) t.map_zone_id = mzid;
    }
    t.target_map_category = classify_map_category(t.level_id, t.zone_idx, t.map_zone_id);

    uint16_t skip_mask = 0;
    if (guest_read(gd + 0x98344ULL, &skip_mask)) {
        t.ui_can_skip_travel = ((skip_mask & 0x0ffeu) == 0x0ffeu) ? 1u : 0u;
    }
    uint8_t btl_init = 0;
    if (guest_read(kAddrBattleInitFlag, &btl_init) && (btl_init & 1u) != 0) {
        int32_t btl = 0;
        if (guest_read(kAddrBattleSingleton + 0x180ULL, &btl)) {
            t.in_combat = (btl == 1 || btl == 2) ? 1u : 0u;
        }
    }
    uint8_t evt = 0;
    if (guest_read(kAddrEventActiveFlag, &evt)) t.in_cutscene = (evt & 1u) != 0 ? 1u : 0u;
    uint64_t menu_ptr = 0;
    if (guest_read(kAddrMenuBridgePtr, &menu_ptr) && menu_ptr != 0) {
        uint32_t mm = 0;
        if (guest_read(menu_ptr + 0x44ULL, &mm)) t.menu_open = (mm & 0x40au) != 0 ? 1u : 0u;
    }

    uint64_t fnet_task = 0;
    if (guest_read(kAddrFnetTaskPtr, &fnet_task) && fnet_task != 0) {
        guest_read(fnet_task + 0x1aULL, &t.fnet_unlock_stage);
    }
    guest_read(gd + 0x1b5ccULL, &t.credits);
    guest_read(gd + 0x1b5d0ULL, &t.miranium);

    // Exact MenuMap player transform & arrow yaw (FUN_710057b56c -> entry + 0xd50 / entry + 0xd70).
    uint64_t pmgr = 0;
    if (guest_read(kAddrPartyMgrPtr, &pmgr) && pmgr != 0) {
        uint8_t invalid_flag = 1;
        int32_t leader_idx = -1;
        if (guest_read(pmgr + 0x210d4ULL, &invalid_flag) && invalid_flag == 0 &&
            guest_read(pmgr + 0x210c8ULL, &leader_idx) && leader_idx >= 0 && leader_idx < 16) {
            const uint64_t entry = pmgr + 0x1d240ULL + static_cast<uint64_t>(leader_idx) * 0xdd0ULL;
            float pos[3]{};
            float yaw_deg = 0.f;
            if (guest_read_bytes(entry + 0xd50ULL, pos, sizeof pos) &&
                guest_read(entry + 0xd70ULL, &yaw_deg) &&
                std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]) &&
                std::isfinite(yaw_deg)) {
                // Apply indoor-to-parent-map projection when on non-Barracks maps (FUN_710057b56c).
                if (t.map_zone_id != 0 &&
                    t.target_map_category != static_cast<int32_t>(MapCategory::Barracks)) {
                    const ::Ctx saved = *c;
                    const uint64_t scratch = (c->x[31] - 16ULL) & ~15ULL;
                    if (nxrt::mem::is_mapped(scratch, 16)) {
                        c->x[31] = scratch;
                        c->x[0] = 0xfULL;
                        c->x[1] = static_cast<uint64_t>(t.map_zone_id);
                        nxrt::dispatch_call(c, kFnIndoorMapCheck);
                        if (static_cast<int32_t>(c->x[0]) == 1) {
                            guest_write_bytes(scratch, pos, sizeof pos);
                            c->x[31] = scratch;
                            c->x[0] = 0xfULL;
                            c->x[1] = static_cast<uint64_t>(t.map_zone_id);
                            c->x[2] = scratch;
                            nxrt::dispatch_call(c, kFnIndoorMapProject);
                            guest_read_bytes(scratch, pos, sizeof pos);
                        }
                    }
                    *c = saved;
                }
                t.have_player = 1u;
                t.player_x = pos[0];
                t.player_y = pos[1];
                t.player_z = pos[2];
                t.player_yaw_deg = yaw_deg;
            }
        }
    }

    // Skell mount state + fallback Actor* transform if PartyMgr entry was unavailable.
    uint8_t party_init = 0;
    if (guest_read(kAddrPartyInitFlag, &party_init) && (party_init & 1u) != 0) {
        for (uint64_t s = 0; s < 4; ++s) {
            const uint64_t base = kAddrPartyTable + s * 0x14ULL;
            uint8_t is_leader = 0;
            if (!guest_read(base + 0x15ULL, &is_leader) || is_leader == 0) continue;
            uint8_t on_foot = 1;
            uint32_t inner_h = 0, doll_h = 0;
            guest_read(base + 0x16ULL, &on_foot);
            t.in_skell = (on_foot == 0) ? 1u : 0u;
            if (!t.have_player) {
                guest_read(base + 0x0cULL, &inner_h);
                guest_read(base + 0x10ULL, &doll_h);
                const uint64_t actor = resolve_actor_handle(on_foot ? inner_h : doll_h);
                if (actor != 0) {
                    float pos[3]{};
                    float m00 = 1.f, m20 = 0.f;
                    if (guest_read_bytes(actor + 0x50ULL, pos, sizeof pos) &&
                        std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2])) {
                        t.have_player = 1u;
                        t.player_x = pos[0];
                        t.player_y = pos[1];
                        t.player_z = pos[2];
                        if (guest_read(actor + 0x10ULL, &m00) && guest_read(actor + 0x30ULL, &m20)) {
                            t.player_yaw_deg = std::atan2(m20, m00) * 57.2957795f + 180.f;
                        }
                    }
                }
            }
            break;
        }
    }

    // Sample 3D camera view-cone yaw on the guest main thread every 2nd frame.
    if ((g.frame_counter & 1u) == 0) {
        const ::Ctx saved = *c;
        nxrt::dispatch_call(c, kFnGetCameraYawDeg);
        float yaw = 0.f;
        std::memcpy(&yaw, &c->v[0], sizeof yaw);
        *c = saved;
        if (std::isfinite(yaw)) {
            g.cached_cam_yaw_deg = yaw;
            g.have_cam_yaw = true;
        }
    }
    if (g.have_cam_yaw) {
        t.have_camera_yaw = 1u;
        t.camera_yaw_deg = g.cached_cam_yaw_deg;
    }

    shm_write_telemetry(g.shm, t);

    // Drain incoming Skip Travel / Probe Install commands first (may set force_bulk_sync).
    primary_drain_commands(g, c, gd, true, t.in_cutscene != 0, t.menu_open != 0);

    // Check bulk progression/probe changes at 4 Hz (or immediately after a mutation).
    if (g.force_bulk_sync || (g.frame_counter % 15u) == 0u) {
        primary_sync_bulk(g, gd);
    }

    if ((g.frame_counter % 120u) == 1u) {
        NXLOG_D(kTag, "primary frame=%u level='%s' zone=%d map_zone=%u cat=%d have_p=%u pos=(%.1f,%.1f,%.1f) yaw=%.1f bulk_gen=%llu",
                g.frame_counter, t.level_id, t.zone_idx, t.map_zone_id, t.target_map_category,
                static_cast<unsigned>(t.have_player), t.player_x, t.player_y, t.player_z, t.player_yaw_deg,
                static_cast<unsigned long long>(g.shm->bulk_gen.load(std::memory_order_relaxed)));
    }
}

// ---- Companion Instance 2 helpers ------------------------------------------------------------------

bool companion_is_submodal_open(uint64_t menu_map, uint64_t menu_map_root) {
    if (menu_map == 0) return false;
    uint8_t top_focus = 0;
    if (guest_read(menu_map + 0x713ULL, &top_focus) && top_focus == 0) return true;
    uint8_t overlap_list = 0;
    if (guest_read(menu_map + 0x12cULL, &overlap_list) && overlap_list != 0) return true;
    if (menu_map_root != 0) {
        uint64_t sub_a = 0, sub_b = 0, sub_c = 0;
        guest_read(menu_map_root + 0x2d8ULL, &sub_a);
        guest_read(menu_map_root + 0x2e0ULL, &sub_b);
        guest_read(menu_map_root + 0x2e8ULL, &sub_c);
        if (sub_a != 0 || sub_b != 0 || sub_c != 0) return true;
    }
    return false;
}

void companion_apply_probe_inventory(const CompanionBulkPayload& bulk) {
    uint8_t init = 0;
    if (!guest_read(kAddrItemMgrInit, &init) || (init & 1u) == 0) return;

    uint64_t begin = 0, end = 0;
    uint16_t stride = 0;
    if (!guest_read(kAddrItemMgrBase + 0x148ULL, &begin) ||
        !guest_read(kAddrItemMgrBase + 0x150ULL, &end) ||
        !guest_read(kAddrItemMgrBase + 0x168ULL, &stride)) {
        return;
    }
    if (begin == 0 || end <= begin || stride < 4u || stride > 64u) return;
    const uint64_t cap_slots = std::min<uint64_t>((end - begin) / stride, 512ULL);

    // Build contiguous active probe slots so FUN_7100141380 never stops early on a zeroed hole.
    uint64_t write_idx = 0;
    uint8_t zero_slot[64]{};
    for (uint32_t dp_id = 1; dp_id < kMaxDataProbeId && write_idx < cap_slots; ++dp_id) {
        if (bulk.probe_present[dp_id] == 0 || bulk.probe_counts[dp_id] == 0) continue;
        const uint64_t slot_addr = begin + write_idx * stride;
        uint32_t prev_word0 = 0;
        guest_read(slot_addr, &prev_word0);
        if ((prev_word0 & 0x1fffu) != dp_id) {
            guest_write_bytes(slot_addr, zero_slot, stride);
            prev_word0 = 0;
        }
        const uint32_t word0 = (prev_word0 & 0xf8000000u) |
                               (dp_id & 0x1fffu) |
                               (kItemCatDataProbe << 13) |
                               (static_cast<uint32_t>(bulk.probe_counts[dp_id]) << 19);
        guest_write(slot_addr, word0);
        ++write_idx;
    }
    for (uint64_t idx = write_idx; idx < cap_slots; ++idx) {
        const uint64_t slot_addr = begin + idx * stride;
        uint32_t w0 = 0;
        if (guest_read(slot_addr, &w0) && w0 == 0) continue;
        guest_write_bytes(slot_addr, zero_slot, stride);
    }
}

void companion_apply_bulk_state(StateBridge& g, ::Ctx* c, uint64_t gd) {
    if (!g.shm || gd == 0) return;
    uint64_t new_gen = 0;
    if (!shm_read_bulk_if_newer(g.shm, g.applied_bulk_gen, &g.companion_bulk_buf, &new_gen)) return;

    const CompanionBulkPayload& bulk = g.companion_bulk_buf;

    // 1. Sync CfGameFlag raw buffer in-place (both CGameData sub-block and CfGameFlag singleton view).
    guest_write_bytes(gd + kCfGameFlagOffset, bulk.cf_game_flag, kCfGameFlagBytes);
    uint64_t gf = 0, gf_p = 0, flag_buf = 0;
    if (guest_read(kAddrGameFlagPtr, &gf) && gf != 0 &&
        guest_read(gf + 0x08ULL, &gf_p) && gf_p != 0 &&
        guest_read(gf_p, &flag_buf) && flag_buf != 0 && flag_buf != gd + kCfGameFlagOffset) {
        guest_write_bytes(flag_buf, bulk.cf_game_flag, kCfGameFlagBytes);
    }

    // 2. Sync FrontierNav probe table & recompute yields/combos when any site changed.
    uint64_t fnet_task = 0, fnet_data = 0;
    if (guest_read(kAddrFnetTaskPtr, &fnet_task) && fnet_task != 0) {
        guest_read(fnet_task + 0x10ULL, &fnet_data);
    }
    guest_write_bytes(gd + kFnetSaveOffset, bulk.fnet_save, 4);
    bool any_probe_changed = false;
    for (uint32_t vein = 0; vein < kMaxVeins; ++vein) {
        const size_t off = 4u + vein * 3u;
        const uint64_t entry_addr = gd + kFnetSaveOffset + off;
        int8_t cur_dp = 0;
        guest_read(entry_addr, &cur_dp);
        const int8_t target_dp = static_cast<int8_t>(bulk.fnet_save[off]);

        uint8_t cur_sight = 0, cur_b2 = 0;
        guest_read(entry_addr + 1ULL, &cur_sight);
        guest_read(entry_addr + 2ULL, &cur_b2);
        if (cur_sight != bulk.fnet_save[off + 1u]) {
            guest_write(entry_addr + 1ULL, bulk.fnet_save[off + 1u]);
            any_probe_changed = true;
        }
        if (cur_b2 != bulk.fnet_save[off + 2u]) {
            guest_write(entry_addr + 2ULL, bulk.fnet_save[off + 2u]);
        }

        if (cur_dp != target_dp) {
            any_probe_changed = true;
            if (fnet_data != 0) {
                const ::Ctx saved = *c;
                c->x[0] = fnet_data;
                c->x[1] = vein;
                c->x[2] = static_cast<uint64_t>(static_cast<int64_t>(target_dp));
                nxrt::dispatch_call(c, kFnFnetSetSiteProbe);
                *c = saved;
            } else {
                guest_write(entry_addr, target_dp);
            }
        }
    }
    if (any_probe_changed && fnet_data != 0) {
        const ::Ctx saved = *c;
        c->x[0] = fnet_data;
        nxrt::dispatch_call(c, kFnFnetRecalcYields);
        *c = saved;
    }

    // 3. Sync Data Probe inventory counts.
    companion_apply_probe_inventory(bulk);

    g.applied_bulk_gen = new_gen;
    g.need_icon_refresh = true;
}

void companion_mark_fn_widgets_dirty(uint64_t menu_map) {
    uint64_t begin = 0, end = 0;
    if (!guest_read(menu_map + 0xef8ULL, &begin) || !guest_read(menu_map + 0xf00ULL, &end)) return;
    if (begin == 0 || end <= begin || (end - begin) > 256ULL * 8ULL) return;
    for (uint64_t p = begin; p < end; p += 8ULL) {
        uint64_t widget = 0;
        if (guest_read(p, &widget) && widget != 0) {
            guest_write<uint8_t>(widget + 0x250ULL, 1u);
        }
    }
}

void companion_update_player_pin(StateBridge& g, ::Ctx* c, uint64_t menu_map, int32_t active_cat,
                                 const CompanionTelemetry& t) {
    if (!t.have_player || t.target_map_category <= 0) return;

    uint64_t pin_widget = 0;
    guest_read(menu_map + 0x800ULL, &pin_widget);
    uint64_t edge_widget = 0;
    guest_read(menu_map + 0x4e0ULL, &edge_widget);

    if (t.target_map_category != active_cat) {
        if (pin_widget != 0 && !g.player_pin_hidden) {
            uint64_t vtbl = 0, fn_vis = 0;
            if (guest_read(pin_widget, &vtbl) && guest_read(vtbl + 0x10ULL, &fn_vis) && fn_vis != 0) {
                const ::Ctx saved = *c;
                c->x[0] = pin_widget;
                c->x[1] = 0ULL;
                nxrt::dispatch_call(c, fn_vis);
                *c = saved;
            }
            if (edge_widget != 0) {
                const ::Ctx saved = *c;
                c->x[0] = edge_widget;
                c->x[1] = 0ULL;
                nxrt::dispatch_call(c, kFnPlayerEdgeSetVis);
                *c = saved;
            }
            g.player_pin_hidden = true;
        }
        return;
    }

    // Lazily spawn the player pin widget on this MenuMap if Companion's dummy body wasn't in this area.
    if (pin_widget == 0) {
        const ::Ctx saved = *c;
        const uint64_t scratch = (c->x[31] - 32ULL) & ~15ULL;
        if (nxrt::mem::is_mapped(scratch, 16)) {
            const float pos[3] = {t.player_x, t.player_y, t.player_z};
            guest_write_bytes(scratch, pos, sizeof pos);
            c->x[31] = scratch;
            c->x[0] = menu_map;
            c->x[1] = scratch;
            std::memcpy(&c->v[0], &t.player_yaw_deg, sizeof(float));
            nxrt::dispatch_call(c, kFnMenuMapInitPlayer);
        }
        *c = saved;
        guest_read(menu_map + 0x800ULL, &pin_widget);
        g.player_pin_hidden = false;
        if (pin_widget == 0) return;
    } else if (g.player_pin_hidden) {
        uint64_t vtbl = 0, fn_vis = 0;
        if (guest_read(pin_widget, &vtbl) && guest_read(vtbl + 0x10ULL, &fn_vis) && fn_vis != 0) {
            const ::Ctx saved = *c;
            c->x[0] = pin_widget;
            c->x[1] = 1ULL;
            nxrt::dispatch_call(c, fn_vis);
            *c = saved;
        }
        g.player_pin_hidden = false;
    }

    float map_span_x = 0.f, map_span_y = 0.f, world_span_x = 0.f, world_span_z = 0.f;
    float world_off_x = 0.f, world_off_z = 0.f, cam_scale_x = 0.f, cam_scale_y = 0.f, pin_scale = 1.f;
    if (!guest_read(menu_map + 0x90ULL, &map_span_x) ||
        !guest_read(menu_map + 0x94ULL, &map_span_y) ||
        !guest_read(menu_map + 0xa0ULL, &world_span_x) ||
        !guest_read(menu_map + 0xa4ULL, &world_span_z) ||
        !guest_read(menu_map + 0xb0ULL, &world_off_x) ||
        !guest_read(menu_map + 0xb4ULL, &world_off_z) ||
        !guest_read(menu_map + 0x520ULL, &cam_scale_x) ||
        !guest_read(menu_map + 0x524ULL, &cam_scale_y)) {
        return;
    }
    guest_read(menu_map + 0x79cULL, &pin_scale);
    if (!std::isfinite(pin_scale) || std::fabs(pin_scale) < 1e-4f) pin_scale = 1.f;

    MenuMapPinCoords coords{};
    if (!compute_menu_map_pin_coords(t.player_x, t.player_z, map_span_x, map_span_y,
                                     world_span_x, world_span_z, world_off_x, world_off_z,
                                     cam_scale_x * pin_scale, cam_scale_y * pin_scale, &coords)) {
        return;
    }

    guest_write(menu_map + 0x780ULL, coords.map_x);
    guest_write(menu_map + 0x784ULL, coords.map_y);
    guest_write(menu_map + 0x7b0ULL, coords.rel_x);
    guest_write(menu_map + 0x7b4ULL, t.player_y);
    guest_write(menu_map + 0x7b8ULL, coords.rel_z);
    guest_write(menu_map + 0x7c0ULL, t.player_yaw_deg);

    // Update the player pin entry inside MapCamera2D's 64-byte pin vector (+0x4f0 + 0x130).
    int32_t pin_id = 0;
    uint32_t pin_idx = 0;
    uint64_t vec_begin = 0, vec_end = 0;
    guest_read(menu_map + 0x7c4ULL, &pin_id);
    guest_read(menu_map + 0x7c8ULL, &pin_idx);
    guest_read(menu_map + 0x620ULL, &vec_begin);
    guest_read(menu_map + 0x628ULL, &vec_end);

    if (pin_id <= 0) {
        // Lazily register the player pin struct (menu_map + 0x780) with MapCamera2D (+0x4f0).
        guest_write<uint8_t>(menu_map + 0x794ULL, 1u);
        guest_write<uint16_t>(menu_map + 0x796ULL, 1u);
        guest_write<float>(menu_map + 0x79cULL, 1.0f);
        const ::Ctx saved = *c;
        c->x[0] = menu_map + 0x4f0ULL;
        c->x[1] = menu_map + 0x780ULL;
        c->x[2] = menu_map + 0x7c8ULL;
        nxrt::dispatch_call(c, kFnMapCamRegisterPin);
        const int32_t new_id = static_cast<int32_t>(c->x[0]);
        *c = saved;
        if (new_id > 0) {
            pin_id = new_id;
            guest_write(menu_map + 0x7c4ULL, pin_id);
            guest_read(menu_map + 0x7c8ULL, &pin_idx);
            guest_read(menu_map + 0x620ULL, &vec_begin);
            guest_read(menu_map + 0x628ULL, &vec_end);
            NXLOG_I(kTag, "Registered Companion player pin in MapCamera2D: id=%d idx=%u", pin_id, pin_idx);
        }
    }

    if (pin_id > 0 && vec_begin != 0 && vec_end > vec_begin) {
        const uint64_t count = (vec_end - vec_begin) >> 6;
        uint64_t target_entry = 0;
        if (pin_idx < count) {
            const uint64_t cand = vec_begin + static_cast<uint64_t>(pin_idx) * 0x40ULL;
            int32_t cand_id = 0;
            if (guest_read(cand + 0x30ULL, &cand_id) && cand_id == pin_id) {
                target_entry = cand;
            }
        }
        if (target_entry == 0 && count <= 2048ULL) {
            for (uint64_t i = 0; i < count; ++i) {
                const uint64_t cand = vec_begin + i * 0x40ULL;
                int32_t cand_id = 0;
                if (guest_read(cand + 0x30ULL, &cand_id) && cand_id == pin_id) {
                    target_entry = cand;
                    guest_write(menu_map + 0x7c8ULL, static_cast<uint32_t>(i));
                    break;
                }
            }
        }
        if (target_entry != 0) {
            guest_write(target_entry + 0x00ULL, coords.norm_x);
            guest_write(target_entry + 0x04ULL, coords.norm_y);
            guest_write(target_entry + 0x20ULL, coords.map_x);
            guest_write(target_entry + 0x24ULL, coords.map_y);
        }
    }

    // Rotate player arrow (pin_widget vtable + 0x20) & offscreen edge arrow.
    uint64_t vtbl = 0, fn_rot = 0;
    if (guest_read(pin_widget, &vtbl) && guest_read(vtbl + 0x20ULL, &fn_rot) && fn_rot != 0) {
        const ::Ctx saved = *c;
        c->x[0] = pin_widget;
        std::memcpy(&c->v[0], &t.player_yaw_deg, sizeof(float));
        nxrt::dispatch_call(c, fn_rot);
        *c = saved;
    }
    if (edge_widget != 0) {
        const ::Ctx saved = *c;
        c->x[0] = edge_widget;
        std::memcpy(&c->v[0], &t.player_yaw_deg, sizeof(float));
        nxrt::dispatch_call(c, kFnPlayerEdgeSetYaw);
        *c = saved;
    }

    // Rotate 3D camera view cone.
    if (t.have_camera_yaw) {
        const ::Ctx saved = *c;
        c->x[0] = pin_widget;
        std::memcpy(&c->v[0], &t.camera_yaw_deg, sizeof(float));
        nxrt::dispatch_call(c, kFnPlayerConeSetYaw);
        *c = saved;
    }

    if ((g.companion_frames % 120u) == 1u) {
        NXLOG_D(kTag, "pin_sync cat=%d/%d pin_w=0x%llx id=%d idx=%u map=(%.1f,%.1f) norm=(%.3f,%.3f) span=(%.0f,%.0f) cam_s=(%.1f,%.1f) p=(%.1f,%.1f) yaw=%.1f",
                active_cat, t.target_map_category,
                static_cast<unsigned long long>(pin_widget), pin_id, pin_idx,
                coords.map_x, coords.map_y, coords.norm_x, coords.norm_y,
                map_span_x, map_span_y, cam_scale_x, cam_scale_y,
                t.player_x, t.player_z, t.player_yaw_deg);
    }
}

void companion_apply_mouse_inputs(StateBridge& g, ::Ctx* c, uint64_t menu_map, bool submodal_open) {
    float pan_dx = 0.f, pan_dy = 0.f;
    int client_w = 1280, client_h = 720;
    int wheel = 0;
    bool rclick = false;
    PendingMouseClick lclick{};
    {
        std::lock_guard<std::mutex> lk(g.mouse_mu);
        pan_dx = g.pan_dx_px;
        pan_dy = g.pan_dy_px;
        g.pan_dx_px = 0.f;
        g.pan_dy_px = 0.f;
        client_w = std::max(1, g.pan_client_w);
        client_h = std::max(1, g.pan_client_h);
        wheel = g.wheel_steps;
        g.wheel_steps = 0;
        rclick = g.right_click_pending;
        g.right_click_pending = false;
        lclick = g.click_pending;
        g.click_pending = {};
    }

    if (rclick) {
        // Right-click backs out of sub-modals only; never closes top-level MenuMapRoot.
        if (submodal_open && g.input_src) {
            g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnB));
        }
    }

    const uint64_t inner = menu_map + 0x500ULL;
    float canvas_w = 1920.f, canvas_h = 1080.f;
    float span_x = 0.f, span_y = 0.f, min_x = 0.f, min_y = 0.f, margin_x = 0.f, margin_y = 0.f;
    float zoom = 1.f;
    const bool have_cam =
        guest_read(inner + 0x10ULL, &canvas_w) &&
        guest_read(inner + 0x14ULL, &canvas_h) &&
        guest_read(inner + 0x20ULL, &span_x) &&
        guest_read(inner + 0x24ULL, &span_y) &&
        guest_read(inner + 0x30ULL, &min_x) &&
        guest_read(inner + 0x34ULL, &min_y) &&
        guest_read(inner + 0x60ULL, &zoom) &&
        canvas_w > 64.f && canvas_h > 64.f &&
        span_x > 1.f && span_y > 1.f && zoom > 1e-3f;
    if (have_cam) {
        guest_read(inner + 0x200ULL, &margin_x);
        guest_read(inner + 0x204ULL, &margin_y);
    }

    auto clamp_cam_norm = [&](float& nx, float& ny) {
        const float lo_x = std::max(min_x, margin_x);
        const float hi_x = std::min(min_x + 1.0f, 1.0f - margin_x);
        const float lo_y = std::max(min_y, margin_y);
        const float hi_y = std::min(min_y + 1.0f, 1.0f - margin_y);
        if (hi_x >= lo_x) nx = std::clamp(nx, lo_x, hi_x);
        else nx = std::clamp(nx, 0.f, 1.f);
        if (hi_y >= lo_y) ny = std::clamp(ny, lo_y, hi_y);
        else ny = std::clamp(ny, 0.f, 1.f);
    };

    if (!submodal_open && have_cam && (std::fabs(pan_dx) > 0.01f || std::fabs(pan_dy) > 0.01f)) {
        float cur_nx = 0.5f, cur_ny = 0.5f;
        guest_read(inner + 0x110ULL, &cur_nx);
        guest_read(inner + 0x114ULL, &cur_ny);
        const float dx_canvas = pan_dx * (canvas_w / static_cast<float>(client_w));
        const float dy_canvas = pan_dy * (canvas_h / static_cast<float>(client_h));
        float new_nx = cur_nx - dx_canvas / (span_x * zoom);
        float new_ny = cur_ny - dy_canvas / (span_y * zoom);
        clamp_cam_norm(new_nx, new_ny);
        guest_write(inner + 0xb0ULL, new_nx);
        guest_write(inner + 0xb4ULL, new_ny);
        guest_write(inner + 0xc0ULL, new_nx);
        guest_write(inner + 0xc4ULL, new_ny);
        guest_write(inner + 0xd0ULL, 1.0f);
        guest_write(inner + 0x110ULL, new_nx);
        guest_write(inner + 0x114ULL, new_ny);
        guest_write<uint8_t>(inner + 0x211ULL, 1u);
    }

    if (wheel != 0) {
        if (submodal_open) {
            if (g.input_src) {
                const uint64_t btn = (wheel > 0) ? nxrt::hid::btn(nxrt::hid::kBtnUp)
                                                 : nxrt::hid::btn(nxrt::hid::kBtnDown);
                const int reps = std::min(4, std::abs(wheel));
                for (int i = 0; i < reps; ++i) g.input_src->enqueue_pulse(btn, 2, 2);
            }
        } else {
            const ::Ctx saved = *c;
            if (wheel > 0) {
                c->x[0] = menu_map;
                c->x[1] = 1ULL;
                nxrt::dispatch_call(c, kFnMenuMapZoomIn);
                if ((c->x[0] & 1ULL) != 0) {
                    c->x[0] = menu_map;
                    nxrt::dispatch_call(c, kFnMenuMapZoomInGauge);
                }
            } else {
                c->x[0] = menu_map;
                c->x[1] = 1ULL;
                nxrt::dispatch_call(c, kFnMenuMapZoomOut);
                if ((c->x[0] & 1ULL) != 0) {
                    c->x[0] = menu_map;
                    nxrt::dispatch_call(c, kFnMenuMapZoomOutGauge);
                }
            }
            *c = saved;
        }
    }

    if (lclick.valid) {
        if (submodal_open) {
            if (g.input_src) g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnA));
        } else if (lclick.norm_y < 0.085f) {
            // Top MenuMapRoot header bar hotzones: L/R mode tabs on the left, Select Area (Y) on the right.
            if (g.input_src) {
                if (lclick.norm_x < 0.20f) {
                    g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnL));
                } else if (lclick.norm_x < 0.45f) {
                    g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnR));
                } else if (lclick.norm_x > 0.78f) {
                    g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnY));
                }
            }
        } else if (have_cam) {
            const float click_sx = lclick.norm_x * canvas_w;
            const float click_sy = lclick.norm_y * canvas_h;
            const float off_sx = click_sx - 0.5f * canvas_w;
            const float off_sy = click_sy - 0.5f * canvas_h;
            const float dist_px = std::hypot(off_sx, off_sy);

            float cur_nx = 0.5f, cur_ny = 0.5f;
            guest_read(inner + 0x110ULL, &cur_nx);
            guest_read(inner + 0x114ULL, &cur_ny);
            float new_nx = cur_nx + off_sx / (span_x * zoom);
            float new_ny = cur_ny + off_sy / (span_y * zoom);
            clamp_cam_norm(new_nx, new_ny);
            guest_write(inner + 0xb0ULL, new_nx);
            guest_write(inner + 0xb4ULL, new_ny);
            guest_write(inner + 0xc0ULL, new_nx);
            guest_write(inner + 0xc4ULL, new_ny);
            guest_write(inner + 0xd0ULL, 1.0f);
            guest_write(inner + 0x110ULL, new_nx);
            guest_write(inner + 0x114ULL, new_ny);
            guest_write<uint8_t>(inner + 0x211ULL, 1u);

            // Clicking an already-centered hex/pin (within 36 canvas px) confirms it (Skip Travel / ProbeMenu).
            if (dist_px <= 36.0f && g.input_src) {
                g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnA));
            }
        }
    }
}

void companion_on_menu_map_move(StateBridge& g, ::Ctx* c, uint64_t menu_map) {
    if (menu_map == 0) return;
    const bool first_open = (g.active_menu_map == 0);
    g.active_menu_map = menu_map;
    uint64_t root = 0;
    guest_read(menu_map + 0xc0ULL, &root);
    g.active_menu_map_root = root;
    if (first_open) {
        int32_t cat = 0, mode = 0;
        if (root != 0) guest_read(root + 0x144ULL, &cat);
        guest_read(menu_map + 0x134ULL, &mode);
        NXLOG_I(kTag, "Companion MenuMap opened (menu_map=0x%llx root=0x%llx cat=%d mode=%d)",
                static_cast<unsigned long long>(menu_map),
                static_cast<unsigned long long>(root), cat, mode);
    }

    CompanionWindowConfig cfg{};
    if (g.shm) shm_read_config(g.shm, &cfg);

    uint64_t gd = 0;
    guest_read(kAddrGameDataPtr, &gd);

    CompanionTelemetry t{};
    const bool have_telemetry = g.shm && shm_read_telemetry(g.shm, &t) && t.mem_ready != 0;
    if (have_telemetry && gd != 0) {
        if (t.save_epoch != g.last_seen_save_epoch) {
            g.last_seen_save_epoch = t.save_epoch;
            g.last_primary_map_cat = t.target_map_category;
        }
        // Keep Companion's Credits, Miranium, and FrontierNav unlock stage live for ProbeMenu & header UI.
        guest_write(gd + 0x1b5ccULL, t.credits);
        guest_write(gd + 0x1b5d0ULL, t.miranium);
        uint64_t fnet_task = 0;
        if (guest_read(kAddrFnetTaskPtr, &fnet_task) && fnet_task != 0) {
            uint8_t cur_stage = 0;
            guest_read(fnet_task + 0x1aULL, &cur_stage);
            if (t.fnet_unlock_stage > cur_stage) {
                guest_write(fnet_task + 0x1aULL, t.fnet_unlock_stage);
            }
        }
    }

    // Apply any newer CfGameFlag / FNetSave / Probe inventory snapshot from Primary.
    if (gd != 0) {
        companion_apply_bulk_state(g, c, gd);
    }

    if (g.need_icon_refresh) {
        g.need_icon_refresh = false;
        companion_mark_fn_widgets_dirty(menu_map);
        const ::Ctx saved = *c;
        c->x[0] = menu_map;
        nxrt::dispatch_call(c, kFnMenuMapRefreshIcons);
        *c = saved;
    }

    int32_t active_cat = 0;
    if (root != 0) guest_read(root + 0x144ULL, &active_cat);
    const bool submodal_open = companion_is_submodal_open(menu_map, root);

    // Drain any Primary action error results and surface native error banners when needed.
    if (g.shm) {
        CompanionResult res{};
        while (shm_pop_result(g.shm, &res)) {
            if (!res.ok) {
                NXLOG_W(kTag, "Companion action #%llu failed (err=%u): %s",
                        static_cast<unsigned long long>(res.cmd_seq), res.err_code, res.message);
                if (res.type == CompanionCmdType::SkipTravel && root != 0) {
                    const uint32_t popup_id = (res.err_code == 2u) ? 0xe33fc19cu : 0xea454b16u;
                    const ::Ctx saved = *c;
                    c->x[0] = root;
                    nxrt::dispatch_call(c, kFnGetMenuContext);
                    const uint64_t mctx = c->x[0];
                    if (mctx != 0) {
                        c->x[0] = mctx;
                        c->x[1] = popup_id;
                        nxrt::dispatch_call(c, kFnShowMenuErrorPopup);
                    }
                    *c = saved;
                }
            }
        }
    }

    // Auto-switch map tab when Primary transitions into a different map category (Mira / NLA / Barracks / Volitaris).
    if (have_telemetry && cfg.auto_switch_map != 0 && root != 0 && !submodal_open &&
        t.target_map_category >= 1 && t.target_map_category <= 4) {
        if (g.last_primary_map_cat == 0) g.last_primary_map_cat = t.target_map_category;
        if (t.target_map_category != g.last_primary_map_cat ||
            (g.companion_frames < 600u && active_cat != t.target_map_category)) {
            uint8_t root_ready = 0, root_busy = 1;
            guest_read(root + 0x139ULL, &root_ready);
            guest_read(root + 0x13aULL, &root_busy);
            if (root_ready != 0 && root_busy == 0 && active_cat != t.target_map_category) {
                uint64_t vtbl_base = 0;
                if (guest_read(kAddrGotMapSwitchVtbl, &vtbl_base) && vtbl_base != 0) {
                    const ::Ctx saved = *c;
                    const uint64_t scratch = (c->x[31] - 64ULL) & ~15ULL;
                    if (nxrt::mem::is_mapped(scratch, 48)) {
                        uint8_t zero[48]{};
                        guest_write_bytes(scratch, zero, sizeof zero);
                        guest_write<uint64_t>(scratch + 0x00ULL, vtbl_base + 0x10ULL);
                        guest_write<int32_t>(scratch + 0x08ULL, t.target_map_category);
                        c->x[31] = scratch;
                        c->x[0] = root;
                        c->x[1] = scratch;
                        nxrt::dispatch_call(c, kFnMenuMapSwitchCat);
                        active_cat = t.target_map_category;
                        g.need_icon_refresh = true;
                        NXLOG_I(kTag, "Companion auto-switched MenuMapRoot to category %d", active_cat);
                    }
                    *c = saved;
                }
            }
            g.last_primary_map_cat = t.target_map_category;
        }
    }

    // Update player pin position, arrow yaw, and camera view cone every frame.
    if (have_telemetry) {
        companion_update_player_pin(g, c, menu_map, active_cat, t);
    }

    // Apply Win32 mouse pan, zoom, left-click, and right-click.
    companion_apply_mouse_inputs(g, c, menu_map, submodal_open);
}

void companion_on_frame(StateBridge& g, ::Ctx* c) {
    ++g.companion_frames;

    uint64_t gd = 0;
    guest_read(kAddrGameDataPtr, &gd);
    char level_id[16]{};
    guest_read_bytes(kAddrLevelStr, level_id, sizeof(level_id) - 1);

    // On Switch 2 DE 2.0.0, CGameData is already allocated on the Title Screen (level 'ma9990'),
    // so check PartyMgr's live leader slot to distinguish Title Screen / loading from in-field.
    bool companion_on_field = false;
    if (gd != 0 && level_id[0] != '\0' && std::strncmp(level_id, "ma9901", 6) != 0) {
        uint64_t pmgr = 0;
        if (guest_read(kAddrPartyMgrPtr, &pmgr) && pmgr != 0) {
            uint8_t invalid_flag = 1;
            int32_t leader_idx = -1;
            if (guest_read(pmgr + 0x210d4ULL, &invalid_flag) && invalid_flag == 0 &&
                guest_read(pmgr + 0x210c8ULL, &leader_idx) && leader_idx >= 0 && leader_idx < 16) {
                companion_on_field = true;
            }
        }
    }
    const bool on_title = !companion_on_field;
    const bool map_open = (companion_on_field && g.active_menu_map != 0);

    CompanionWindowConfig cfg{};
    const bool have_cfg = g.shm && shm_read_config(g.shm, &cfg);
#ifdef NXRT_WITH_GFX
    const bool want_skip_3d = (!have_cfg || cfg.skip_3d_world != 0) && map_open;
    if (nxrt::nvn::companion_ui_only() != want_skip_3d) {
        nxrt::nvn::set_companion_ui_only(want_skip_3d);
    }
#else
    (void)have_cfg;
#endif

    if (on_title) {
        g.active_menu_map = 0;
        g.active_menu_map_root = 0;
        g.field_ready_frames = 0;
        // Auto-advance Title Screen ("Press Any Button" -> "Continue") using gentle BtnA pulses.
        if (g.input_src && !g.input_src->busy() &&
            g.companion_frames - g.last_auto_pulse_frame >= 45u) {
            g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnA), 3, 6);
            g.last_auto_pulse_frame = g.companion_frames;
        }
    } else {
        ++g.field_ready_frames;
        // Sync initial flags/unlock stage even before MenuMapRoot opens so FrontierNav is unlocked.
        companion_apply_bulk_state(g, c, gd);

        if (!map_open && g.field_ready_frames >= 35u) {
            if (g.input_src && !g.input_src->busy() &&
                g.companion_frames - g.last_auto_pulse_frame >= 60u) {
                g.input_src->enqueue_pulse(nxrt::hid::btn(nxrt::hid::kBtnY), 6, 6);
                g.last_auto_pulse_frame = g.companion_frames;
                NXLOG_I(kTag, "Companion pulsed BtnY (open map) at frame=%u (field_frames=%u)",
                        g.companion_frames, g.field_ready_frames);
            }
        }
    }

    if ((g.companion_frames % 120u) == 1u) {
        uint8_t evt = 0;
        guest_read(kAddrEventActiveFlag, &evt);
        NXLOG_D(kTag, "companion frame=%u gd=0x%llx level='%s' on_title=%d map_open=%d evt=%u field_frames=%u bulk_gen=%llu busy=%d",
                g.companion_frames, static_cast<unsigned long long>(gd), level_id,
                on_title ? 1 : 0, map_open ? 1 : 0, static_cast<unsigned>(evt), g.field_ready_frames,
                static_cast<unsigned long long>(g.applied_bulk_gen),
                (g.input_src && g.input_src->busy()) ? 1 : 0);
    }

    // Publish CompanionStatus heartbeat back to Primary.
    if (g.shm) {
        CompanionStatus st{};
        st.companion_heartbeat_ms = steady_ms();
        st.booted = 1u;
        st.field_loaded = on_title ? 0u : 1u;
        st.map_open = map_open ? 1u : 0u;
        if (map_open) {
            st.submodal_open = companion_is_submodal_open(g.active_menu_map, g.active_menu_map_root) ? 1u : 0u;
            if (g.active_menu_map_root != 0) {
                guest_read(g.active_menu_map_root + 0x144ULL, &st.active_map_category);
            }
            guest_read(g.active_menu_map + 0x134ULL, &st.active_map_mode);
        }
        st.applied_state_gen = g.applied_bulk_gen;
        shm_write_status(g.shm, st);
    }
}

// ---- Dynamic GuestFn Hook Bodies -------------------------------------------------------------------

void run_pad_manager_move_wrapper(::Ctx* c, nxrt::GuestFn orig) {
    StateBridge& g = sb();
    static thread_local bool t_in_pad_hook = false;
    if (t_in_pad_hook) {
        if (orig) orig(c);
        return;
    }
    t_in_pad_hook = true;
    if (g.is_companion && g.input_src) {
        g.input_src->step_guest_frame();
    }
    if (orig) {
        orig(c);
    }
    if (g.active.load(std::memory_order_relaxed)) {
        if (g.is_companion) {
            companion_on_frame(g, c);
        } else {
            primary_on_frame(g, c);
        }
    }
    t_in_pad_hook = false;
}

void hook_pad_manager_move(::Ctx* c) { run_pad_manager_move_wrapper(c, sb().orig_pad_move); }
void hook_pad_manager_move_thunk_a(::Ctx* c) { run_pad_manager_move_wrapper(c, sb().orig_pad_move_thunk_a); }
void hook_pad_manager_move_thunk_b(::Ctx* c) { run_pad_manager_move_wrapper(c, sb().orig_pad_move_thunk_b); }

static thread_local int t_menu_map_depth = 0;

void run_menu_map_move_wrapper(::Ctx* c, nxrt::GuestFn orig) {
    StateBridge& g = sb();
    const uint64_t menu_map = c->x[0];
    ++t_menu_map_depth;
    if (orig) orig(c);
    --t_menu_map_depth;
    if (t_menu_map_depth == 0 && g.active.load(std::memory_order_relaxed) && g.is_companion) {
        const uint64_t saved_ret = c->x[0];
        companion_on_menu_map_move(g, c, menu_map);
        c->x[0] = saved_ret;
    }
}

void hook_menu_map_move_mira(::Ctx* c) { run_menu_map_move_wrapper(c, sb().orig_map_move_mira); }
void hook_menu_map_move_base(::Ctx* c) { run_menu_map_move_wrapper(c, sb().orig_map_move_base); }
void hook_menu_map_move_thunk(::Ctx* c) { run_menu_map_move_wrapper(c, sb().orig_map_move_thunk); }

void on_menu_map_root_closing(uint64_t root_ptr) {
    StateBridge& g = sb();
    if (root_ptr == 0 || g.active_menu_map_root == 0 || root_ptr == g.active_menu_map_root) {
        g.active_menu_map = 0;
        g.active_menu_map_root = 0;
        g.player_pin_hidden = false;
#ifdef NXRT_WITH_GFX
        nxrt::nvn::set_companion_ui_only(false);
#endif
    }
}

void hook_menu_map_root_dtor(::Ctx* c) {
    on_menu_map_root_closing(c->x[0]);
    if (auto orig = sb().orig_map_root_dtor) orig(c);
}

void hook_menu_map_root_dtor_del(::Ctx* c) {
    on_menu_map_root_closing(c->x[0]);
    if (auto orig = sb().orig_map_root_dtor_del) orig(c);
}

void hook_skip_travel_confirm(::Ctx* c) {
    StateBridge& g = sb();
    if (!g.active.load(std::memory_order_relaxed) || !g.is_companion || !g.shm) {
        if (g.orig_skip_confirm) g.orig_skip_confirm(c);
        return;
    }
    const uint16_t skip_id = static_cast<uint16_t>(c->x[1] & 0xffffULL);
    if (skip_id != 0) {
        const uint64_t seq = shm_push_command(g.shm, CompanionCmdType::SkipTravel, skip_id);
        NXLOG_I(kTag, "Companion forwarded SkipTravel(skip_id=%u, seq=%llu) to Primary",
                static_cast<unsigned>(skip_id), static_cast<unsigned long long>(seq));
    }
    // Return 0 without invoking Companion's warp or MenuMapRoot close event so the Yes/No prompt
    // dismisses cleanly and Companion remains open on MenuMapRoot.
    c->x[0] = 0;
}

void hook_probe_menu_move(::Ctx* c) {
    StateBridge& g = sb();
    const uint64_t probe_menu = c->x[0];
    uint32_t vein_id = 0;
    int8_t before_dp = -1;
    uint64_t gd = 0;
    const bool track = g.active.load(std::memory_order_relaxed) && g.is_companion && g.shm &&
                       probe_menu != 0 &&
                       guest_read(kAddrGameDataPtr, &gd) && gd != 0 &&
                       guest_read(probe_menu + 0xb4ULL, &vein_id) && vein_id < kMaxVeins &&
                       guest_read(gd + kFnetSaveOffset + 4ULL + static_cast<uint64_t>(vein_id) * 3ULL, &before_dp);

    if (g.orig_probe_menu_move) {
        g.orig_probe_menu_move(c);
    }

    if (track) {
        int8_t after_dp = before_dp;
        if (guest_read(gd + kFnetSaveOffset + 4ULL + static_cast<uint64_t>(vein_id) * 3ULL, &after_dp) &&
            after_dp > 0 && after_dp != before_dp) {
            const uint64_t seq = shm_push_command(
                g.shm, CompanionCmdType::InstallProbe,
                static_cast<uint16_t>(vein_id),
                static_cast<uint16_t>(static_cast<uint8_t>(after_dp)));
            g.need_icon_refresh = true;
            NXLOG_I(kTag, "Companion forwarded InstallProbe(vein=%u, dp=%d, seq=%llu) to Primary",
                    vein_id, static_cast<int>(after_dp), static_cast<unsigned long long>(seq));
        }
    }
}

}  // namespace

bool verify_main_build_id(const char* exefs_dir) {
    if (!exefs_dir || !*exefs_dir) return false;
    const std::filesystem::path main_path = std::filesystem::path(exefs_dir) / "main";
    std::ifstream file(main_path, std::ios::binary);
    if (!file) return false;
    uint8_t header[0x60]{};
    file.read(reinterpret_cast<char*>(header), sizeof header);
    if (file.gcount() != static_cast<std::streamsize>(sizeof header)) return false;
    if (std::memcmp(header, "NSO0", 4) != 0) return false;
    return std::memcmp(header + 0x40, kMainBuildId, sizeof kMainBuildId) == 0;
}

bool live_state_init(const char* exefs_dir, CompanionSharedMemory* shm, bool is_companion) {
    StateBridge& g = sb();
    const bool ok = verify_main_build_id(exefs_dir);
    g.build_verified.store(ok, std::memory_order_release);
    if (!ok) {
        NXLOG_W(kTag, "second-screen guest bridge disabled: ExeFS main Build ID mismatch "
                      "(expected CECD404955035A51747C746CFA652E10D3EBBBB2)");
        return false;
    }

    g.shm = shm;
    g.is_companion = is_companion;
    g.force_bulk_sync = true;
    g.active.store(true, std::memory_order_release);

    if (is_companion) {
#ifdef NXRT_WITH_GFX
        nxrt::play::set_external_mouse_capture(true);
#endif
        if (!g.input_src) {
            g.input_src = std::make_shared<CompanionInputSource>();
        } else {
            g.input_src->clear();
        }
        g.prev_input_src = nxrt::hid::input_source();
        nxrt::hid::set_input_source(g.input_src);
    }

    // Attempt immediate hook registration (succeeds when toggled on live during gameplay).
    // When called at boot before nxmodule_register(), arm site hooks to install immediately at guest entry.
    if (!try_install_dynamic_hooks()) {
        if (g.sdk_boot_hook_id == 0) {
            g.sdk_boot_hook_id = nxrt::hook_add_entry(kSdkBootHookAddr, &arm_hooks_site_cb, nullptr);
        }
        if (g.model_hook_id == 0) {
            g.model_hook_id = nxrt::hook_add_entry(kModelUpdateHookAddr, &arm_hooks_site_cb, nullptr);
        }
    }
    return true;
}

void live_state_shutdown() {
    StateBridge& g = sb();
    g.active.store(false, std::memory_order_release);

    if (g.is_companion) {
#ifdef NXRT_WITH_GFX
        nxrt::nvn::set_companion_ui_only(false);
#endif
        if (g.input_src) g.input_src->clear();
        if (g.prev_input_src) {
            nxrt::hid::set_input_source(g.prev_input_src);
            g.prev_input_src.reset();
        }
    }

    if (g.sdk_boot_hook_id != 0) {
        nxrt::hook_remove(g.sdk_boot_hook_id);
        g.sdk_boot_hook_id = 0;
    }
    if (g.model_hook_id != 0) {
        nxrt::hook_remove(g.model_hook_id);
        g.model_hook_id = 0;
    }

    restore_fn_hook(kFnPadManagerMove, &hook_pad_manager_move, &g.orig_pad_move);
    restore_fn_hook(kFnPadManagerMoveThunkA, &hook_pad_manager_move_thunk_a, &g.orig_pad_move_thunk_a);
    restore_fn_hook(kFnPadManagerMoveThunkB, &hook_pad_manager_move_thunk_b, &g.orig_pad_move_thunk_b);
    restore_fn_hook(kFnMenuMapMoveMira, &hook_menu_map_move_mira, &g.orig_map_move_mira);
    restore_fn_hook(kFnMenuMapMoveBase, &hook_menu_map_move_base, &g.orig_map_move_base);
    restore_fn_hook(kFnMenuMapMoveThunk, &hook_menu_map_move_thunk, &g.orig_map_move_thunk);
    restore_fn_hook(kFnMenuMapRootDtor, &hook_menu_map_root_dtor, &g.orig_map_root_dtor);
    restore_fn_hook(kFnMenuMapRootDtorDel, &hook_menu_map_root_dtor_del, &g.orig_map_root_dtor_del);
    restore_fn_hook(kFnSkipTravelConfirmUI, &hook_skip_travel_confirm, &g.orig_skip_confirm);
    restore_fn_hook(kFnProbeMenuMove, &hook_probe_menu_move, &g.orig_probe_menu_move);
    g.dyn_hooks_installed.store(false, std::memory_order_release);

    g.active_menu_map = 0;
    g.active_menu_map_root = 0;
    g.shm = nullptr;
}

void state_companion_mouse_pan(float dx_px, float dy_px, int client_w, int client_h) {
    StateBridge& g = sb();
    if (!g.is_companion || !g.active.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g.mouse_mu);
    g.pan_dx_px += dx_px;
    g.pan_dy_px += dy_px;
    if (client_w > 0) g.pan_client_w = client_w;
    if (client_h > 0) g.pan_client_h = client_h;
}

void state_companion_mouse_click(float norm_x, float norm_y) {
    StateBridge& g = sb();
    if (!g.is_companion || !g.active.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g.mouse_mu);
    g.click_pending.valid = true;
    g.click_pending.norm_x = std::clamp(norm_x, 0.f, 1.f);
    g.click_pending.norm_y = std::clamp(norm_y, 0.f, 1.f);
}

void state_companion_mouse_right_click() {
    StateBridge& g = sb();
    if (!g.is_companion || !g.active.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g.mouse_mu);
    g.right_click_pending = true;
}

void state_companion_mouse_wheel(int steps) {
    if (steps == 0) return;
    StateBridge& g = sb();
    if (!g.is_companion || !g.active.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g.mouse_mu);
    g.wheel_steps = std::clamp(g.wheel_steps + steps, -16, 16);
}

}  // namespace nxrt::games::xcxns2::second_screen
