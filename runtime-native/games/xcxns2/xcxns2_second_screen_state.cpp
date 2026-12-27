// SPDX-License-Identifier: GPL-3.0-or-later
// Implementation of live game-state reading and queued Skip Travel execution (RE_NOTES.md).
#include "xcxns2_second_screen_state.h"

#include "nxrt/abi.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>

namespace nxrt::games::xcxns2::second_screen {
namespace {

constexpr const char* kTag = "xcx.screen2.state";

// Verified Switch 2 DE 2.0.0 main Build ID (RE_NOTES.md).
constexpr uint8_t kMainBuildId[20] = {
    0xCE, 0xCD, 0x40, 0x49, 0x55, 0x03, 0x5A, 0x51, 0x74, 0x7C,
    0x74, 0x6C, 0xFA, 0x65, 0x2E, 0x10, 0xD3, 0xEB, 0xBB, 0xB2,
};

// Static roots / globals (RE_NOTES.md §2).
constexpr uint64_t kAddrGameDataPtr      = 0x7101e94408ULL;
constexpr uint64_t kAddrLevelStr         = 0x710206aee8ULL;
constexpr uint64_t kAddrZoneMgrPtr       = 0x7101ecf498ULL;
constexpr uint64_t kAddrPartyTable       = 0x7101ec88d0ULL;
constexpr uint64_t kAddrPartyInitFlag    = 0x7101ec8950ULL;
constexpr uint64_t kAddrActorPool        = 0x7101e94868ULL;
constexpr uint64_t kAddrActorPoolInit    = 0x7101ec88c0ULL;
constexpr uint64_t kAddrGameFlagPtr      = 0x7102067e08ULL;
constexpr uint64_t kAddrFnetTaskPtr      = 0x71020c2cf0ULL;
constexpr uint64_t kAddrSegMgrPtr        = 0x71027ab810ULL;
constexpr uint64_t kAddrBattleSingleton  = 0x7101e94498ULL;
constexpr uint64_t kAddrBattleInitFlag   = 0x7101e94620ULL;
constexpr uint64_t kAddrEventActiveFlag  = 0x71027b55e0ULL;
constexpr uint64_t kAddrMenuBridgePtr    = 0x71020c66a8ULL;

// Verified guest functions (RE_NOTES.md §6.1).
constexpr uint64_t kFnExecSkipTravelUI   = 0x710057b8d8ULL;
constexpr uint64_t kFnGetCameraYawDeg    = 0x710057bd7cULL;

// Existing lifted site hook in targets/xcxns2/native/sites/sites-main.txt (runs on guest thread).
constexpr uint64_t kModelUpdateHookAddr  = 0x7100194a70ULL;

constexpr uint32_t kZoneInNlaMask = 0x1e408u;   // FUN_7100418dd0
constexpr int kMaxSegZones = 24;
constexpr uint64_t kSegZoneStride = 0x2510ULL;
constexpr uint64_t kSegEntryStride = 0x24ULL;
constexpr uint64_t kFnetSiteStride = 0x1d0ULL;
constexpr int kMaxVeinId = 144;

struct StateGlobals {
    std::atomic<bool> build_verified{false};
    uint32_t hook_id = 0;

    std::atomic<bool> have_cam_yaw{false};
    std::atomic<float> cam_yaw_deg{0.f};

    std::atomic<int> pending_skip_id{0};
    std::atomic<uint64_t> action_seq{0};
    std::mutex result_mu;
    ActionResult last_result;
};

StateGlobals& gs() {
    static StateGlobals* g = new StateGlobals;
    return *g;
}

template <class T>
bool guest_read(uint64_t addr, T* out) {
    if (addr == 0 || !nxrt::mem::is_mapped(addr, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(addr), sizeof(T));
    return true;
}

bool guest_read_bytes(uint64_t addr, void* out, size_t n) {
    if (addr == 0 || n == 0 || !nxrt::mem::is_mapped(addr, n)) return false;
    std::memcpy(out, reinterpret_cast<const void*>(addr), n);
    return true;
}

bool verify_build_id(const char* exefs_dir) {
    if (!exefs_dir || !*exefs_dir) return false;
    const std::string path = std::string(exefs_dir) + "/main";
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    uint8_t header[0x60]{};
    file.read(reinterpret_cast<char*>(header), sizeof header);
    if (file.gcount() != static_cast<std::streamsize>(sizeof header)) return false;
    if (std::memcmp(header, "NSO0", 4) != 0) return false;
    return std::memcmp(header + 0x40, kMainBuildId, sizeof kMainBuildId) == 0;
}

bool read_flag_1bit(uint64_t flag_buf, uint32_t index) {
    if (flag_buf == 0) return false;
    uint32_t word = 0;
    if (!guest_read(flag_buf + static_cast<uint64_t>(index >> 5) * 4ULL, &word)) return false;
    return ((word >> (index & 0x1fu)) & 1u) != 0;
}

uint8_t read_flag_2bit(uint64_t flag_buf, uint32_t index) {
    if (flag_buf == 0) return 0;
    uint32_t word = 0;
    const uint64_t off = 0x2000ULL + static_cast<uint64_t>((index >> 4) & 0x7ffffffu) * 4ULL;
    if (!guest_read(flag_buf + off, &word)) return 0;
    return static_cast<uint8_t>((word >> ((index & 0xfu) * 2u)) & 3u);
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

void set_result(bool ok, uint32_t err_code, const std::string& msg) {
    StateGlobals& g = gs();
    std::lock_guard<std::mutex> lk(g.result_mu);
    g.last_result.seq = g.action_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    g.last_result.ok = ok;
    g.last_result.err_code = err_code;
    g.last_result.message = msg;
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

int guest_frame_hook(::Ctx* c, uint64_t, void*) {
    StateGlobals& g = gs();
    if (!c || !g.build_verified.load(std::memory_order_relaxed)) return 0;

    // Drain any queued Skip Travel action on the guest thread (RE_NOTES.md §6.3).
    const int skip_id = g.pending_skip_id.exchange(0, std::memory_order_acq_rel);
    if (skip_id > 0) {
        // Basic safety guard before invoking guest UI bridge.
        uint64_t gd = 0;
        uint8_t evt = 0;
        uint64_t menu_ptr = 0;
        uint32_t menu_mask = 0;
        const bool ok_gd = guest_read(kAddrGameDataPtr, &gd) && gd != 0;
        guest_read(kAddrEventActiveFlag, &evt);
        if (guest_read(kAddrMenuBridgePtr, &menu_ptr) && menu_ptr != 0) guest_read(menu_ptr + 0x44ULL, &menu_mask);
        if (!ok_gd) {
            set_result(false, 3, "Game data not ready");
        } else if ((evt & 1u) != 0) {
            set_result(false, 3, "Blocked during cutscene");
        } else if ((menu_mask & 0x40au) != 0) {
            set_result(false, 3, "Close in-game menu first");
        } else {
            const ::Ctx saved = *c;
            const uint64_t scratch = (c->x[31] - 16ULL) & ~15ULL;
            c->x[31] = scratch;
            if (nxrt::mem::is_mapped(scratch, 4)) {
                std::memset(reinterpret_cast<void*>(scratch), 0, 4);
                c->x[0] = static_cast<uint64_t>(skip_id);
                c->x[1] = scratch;
                nxrt::dispatch_call(c, kFnExecSkipTravelUI);
                const bool ok = (c->x[0] & 1ULL) != 0;
                uint32_t err = 0;
                std::memcpy(&err, reinterpret_cast<const void*>(scratch), 4);
                set_result(ok, err, ok ? "Skip Travel triggered" : skip_travel_err_text(err));
                NXLOG_I(kTag, "execSkipTravelFromUI(%d) -> ok=%d err=%u", skip_id, ok ? 1 : 0, err);
            } else {
                set_result(false, 3, "Guest stack scratch unmapped");
            }
            *c = saved;
        }
    }

    // Throttle camera yaw sampling (acquires guest mutex inside FUN_710057bd7c).
    static std::atomic<uint32_t> s_div{0};
    if ((s_div.fetch_add(1, std::memory_order_relaxed) & 7u) == 0) {
        uint64_t gd = 0;
        if (guest_read(kAddrGameDataPtr, &gd) && gd != 0) {
            char lvl[8]{};
            if (guest_read_bytes(kAddrLevelStr, lvl, sizeof lvl) && lvl[0] != '\0' &&
                std::strncmp(lvl, "ma9901", 6) != 0) {
                const ::Ctx saved = *c;
                nxrt::dispatch_call(c, kFnGetCameraYawDeg);
                float yaw = 0.f;
                std::memcpy(&yaw, &c->v[0], sizeof yaw);
                *c = saved;
                if (std::isfinite(yaw)) {
                    g.cam_yaw_deg.store(yaw, std::memory_order_relaxed);
                    g.have_cam_yaw.store(true, std::memory_order_relaxed);
                }
            }
        }
    }
    return 0;
}

}  // namespace

bool live_state_init(const char* exefs_dir) {
    StateGlobals& g = gs();
    const bool ok = verify_build_id(exefs_dir);
    g.build_verified.store(ok, std::memory_order_release);
    if (!ok) {
        NXLOG_W(kTag, "live second-screen telemetry disabled: main Build ID mismatch (expected "
                      "CECD404955035A51747C746CFA652E10D3EBBBB2)");
        return false;
    }
    if (g.hook_id == 0) {
        g.hook_id = nxrt::hook_add_entry(kModelUpdateHookAddr, guest_frame_hook, nullptr);
        if (g.hook_id != 0) {
            NXLOG_I(kTag, "live telemetry + Skip Travel action hook installed at 0x%llx",
                    static_cast<unsigned long long>(kModelUpdateHookAddr));
        }
    }
    return true;
}

void live_state_shutdown() {
    StateGlobals& g = gs();
    if (g.hook_id != 0) {
        nxrt::hook_remove(g.hook_id);
        g.hook_id = 0;
    }
    g.build_verified.store(false, std::memory_order_release);
}

void sample_live_state(int want_zone_idx, LiveGameState* out) {
    if (!out) return;
    *out = LiveGameState{};
    StateGlobals& g = gs();
    out->build_verified = g.build_verified.load(std::memory_order_acquire);
    if (!out->build_verified) return;

    uint64_t gd = 0;
    if (!guest_read(kAddrGameDataPtr, &gd) || gd == 0) return;

    guest_read_bytes(kAddrLevelStr, out->level_id, sizeof(out->level_id) - 1);
    out->level_id[sizeof(out->level_id) - 1] = '\0';
    if (out->level_id[0] == '\0' || std::strncmp(out->level_id, "ma9901", 6) == 0) return;

    out->mem_ready = true;

    // Active zone ID.
    uint64_t zm = 0;
    if (guest_read(kAddrZoneMgrPtr, &zm) && zm != 0) {
        uint32_t zid = 0;
        if (guest_read(zm + 0xa8ULL, &zid) && zid < 32u) {
            out->zone_idx = static_cast<int>(zid);
            out->in_nla = ((kZoneInNlaMask >> zid) & 1u) != 0;
        }
    }

    // Lockout & status flags (RE_NOTES.md §5).
    uint16_t skip_mask = 0;
    if (guest_read(gd + 0x98344ULL, &skip_mask)) {
        out->ui_can_skip_travel = (skip_mask & 0x0ffeu) == 0x0ffeu;
    }
    uint8_t btl_init = 0;
    if (guest_read(kAddrBattleInitFlag, &btl_init) && (btl_init & 1u) != 0) {
        int32_t btl = 0;
        if (guest_read(kAddrBattleSingleton + 0x180ULL, &btl)) {
            out->in_combat = (btl == 1 || btl == 2);
        }
    }
    uint8_t evt = 0;
    if (guest_read(kAddrEventActiveFlag, &evt)) out->in_cutscene = (evt & 1u) != 0;
    uint64_t menu_ptr = 0;
    if (guest_read(kAddrMenuBridgePtr, &menu_ptr) && menu_ptr != 0) {
        uint32_t mm = 0;
        if (guest_read(menu_ptr + 0x44ULL, &mm)) out->menu_open = (mm & 0x40au) != 0;
    }

    // Resources (RE_NOTES.md §4.4).
    guest_read(gd + 0x1b5ccULL, &out->credits);
    guest_read(gd + 0x1b5d0ULL, &out->miranium);

    uint64_t fnet_task = 0;
    uint64_t fnet_data = 0;
    if (guest_read(kAddrFnetTaskPtr, &fnet_task) && fnet_task != 0) {
        guest_read(fnet_task + 0x1aULL, &out->fnet_unlock_stage);
        if (guest_read(fnet_task + 0x10ULL, &fnet_data) && fnet_data != 0) {
            guest_read(fnet_data + 0x10500ULL, &out->miranium_per_tick);
            guest_read(fnet_data + 0x13764ULL, &out->storage_cap);
            guest_read(fnet_data + 0x1051aULL, &out->installed_probes);
            uint32_t rev_a = 0, rev_b = 0, t_num = 30, t_den = 15;
            guest_read(fnet_data + 0x10504ULL, &rev_a);
            guest_read(fnet_data + 0x10514ULL, &rev_b);
            guest_read(fnet_task + 0x20ULL, &t_num);
            guest_read(fnet_task + 0x24ULL, &t_den);
            const uint32_t div = (t_den > 0 && t_num >= t_den) ? (t_num / t_den) : 2u;
            out->revenue_per_tick = rev_a / div + rev_b / div;
        }
    }

    // Player & party leader transform (RE_NOTES.md §3.2).
    uint8_t party_init = 0;
    if (guest_read(kAddrPartyInitFlag, &party_init) && (party_init & 1u) != 0) {
        for (uint64_t s = 0; s < 4; ++s) {
            const uint64_t base = kAddrPartyTable + s * 0x14ULL;
            uint8_t is_leader = 0;
            if (!guest_read(base + 0x15ULL, &is_leader) || is_leader == 0) continue;
            uint8_t on_foot = 1;
            uint32_t inner_h = 0, doll_h = 0;
            guest_read(base + 0x16ULL, &on_foot);
            guest_read(base + 0x0cULL, &inner_h);
            guest_read(base + 0x10ULL, &doll_h);
            const uint64_t actor = resolve_actor_handle(on_foot ? inner_h : doll_h);
            if (actor != 0) {
                float pos[3]{};
                float m00 = 1.f, m20 = 0.f;
                if (guest_read_bytes(actor + 0x50ULL, pos, sizeof pos) &&
                    std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2])) {
                    out->have_player = true;
                    out->player_x = pos[0];
                    out->player_y = pos[1];
                    out->player_z = pos[2];
                    out->in_skell = (on_foot == 0);
                    if (guest_read(actor + 0x10ULL, &m00) && guest_read(actor + 0x30ULL, &m20)) {
                        out->player_yaw_rad = std::atan2(m20, m00);
                    }
                }
            }
            break;
        }
    }

    if (g.have_cam_yaw.load(std::memory_order_relaxed)) {
        out->have_camera_yaw = true;
        out->camera_yaw_deg = g.cam_yaw_deg.load(std::memory_order_relaxed);
    }

    // Live per-hex state for requested zone (CSegmentManager + CfGameFlag + CFnetData).
    const int target_zone = (want_zone_idx >= 0) ? want_zone_idx : out->zone_idx;
    if (target_zone >= 0 && target_zone < kMaxSegZones) {
        uint64_t seg_mgr = 0, gf = 0, gf_p = 0, flag_buf = 0;
        if (guest_read(kAddrGameFlagPtr, &gf) && gf != 0 && guest_read(gf + 0x08ULL, &gf_p) && gf_p != 0) {
            guest_read(gf_p, &flag_buf);
        }
        if (guest_read(kAddrSegMgrPtr, &seg_mgr) && seg_mgr != 0) {
            const uint64_t zone_blk = seg_mgr + 0x20ULL + static_cast<uint64_t>(target_zone) * kSegZoneStride;
            uint64_t count = 0;
            if (guest_read(zone_blk + 0x1210ULL, &count) && count > 0 && count <= 128) {
                out->hexes_zone_idx = target_zone;
                out->hexes.reserve(static_cast<size_t>(count));
                for (uint64_t i = 0; i < count; ++i) {
                    const uint64_t e = zone_blk + 0x10ULL + i * kSegEntryStride;
                    uint8_t raw[kSegEntryStride]{};
                    if (!guest_read_bytes(e, raw, sizeof raw)) break;
                    HexLiveState h;
                    h.pos_x = static_cast<int8_t>(raw[0x00]);
                    h.pos_y = static_cast<int8_t>(raw[0x01]);
                    uint16_t flg_open = 0, stat_flag = 0;
                    std::memcpy(&flg_open, raw + 0x08, 2);
                    h.seg_type = raw[0x0a];
                    std::memcpy(&h.vein_id, raw + 0x10, 2);
                    std::memcpy(&stat_flag, raw + 0x12, 2);
                    h.icon_type = raw[0x14];
                    std::memcpy(&h.skip_travel_id, raw + 0x1c, 2);
                    std::memcpy(&h.loc_open_flag, raw + 0x1e, 2);
                    h.open = read_flag_1bit(flag_buf, flg_open);
                    if (h.seg_type == 2) {
                        h.evt_stat = read_flag_2bit(flag_buf, stat_flag);
                        h.completed = (h.evt_stat == 3);
                    }
                    if (h.loc_open_flag != 0) h.loc_discovered = read_flag_1bit(flag_buf, h.loc_open_flag);
                    if ((h.seg_type == 1 || h.seg_type == 4) && h.vein_id < kMaxVeinId && fnet_data != 0) {
                        uint64_t save_entry = 0;
                        if (guest_read(fnet_data + static_cast<uint64_t>(h.vein_id) * kFnetSiteStride, &save_entry) &&
                            save_entry != 0) {
                            int8_t dp = -1;
                            if (guest_read(save_entry, &dp)) h.probe_id = dp;
                        }
                    }
                    out->hexes.push_back(h);
                }
            }
        }
    }
}

bool queue_skip_travel(int skip_travel_id) {
    StateGlobals& g = gs();
    if (!g.build_verified.load(std::memory_order_acquire) || skip_travel_id <= 0) return false;
    g.pending_skip_id.store(skip_travel_id, std::memory_order_release);
    set_result(true, 0, "Queued Skip Travel #" + std::to_string(skip_travel_id) + "...");
    return true;
}

ActionResult last_action_result() {
    StateGlobals& g = gs();
    std::lock_guard<std::mutex> lk(g.result_mu);
    return g.last_result;
}

}  // namespace nxrt::games::xcxns2::second_screen
