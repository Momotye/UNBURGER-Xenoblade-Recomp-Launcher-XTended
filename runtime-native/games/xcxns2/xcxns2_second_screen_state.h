// SPDX-License-Identifier: GPL-3.0-or-later
// Live game-state reader and guest main-thread action queue for the Xenoblade X second screen.
// Addresses & struct layouts come from docs/RE_NOTES.md (main Build ID
// CECD404955035A51747C746CFA652E10D3EBBBB2). Guarded by Build ID check + nxrt::mem::is_mapped().
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::games::xcxns2::second_screen {

struct HexLiveState {
    int8_t pos_x = 0;
    int8_t pos_y = 0;
    uint8_t seg_type = 0;
    uint8_t icon_type = 0;
    uint8_t evt_stat = 0;
    bool open = false;
    bool completed = false;
    uint16_t vein_id = 0;
    uint16_t skip_travel_id = 0;
    uint16_t loc_open_flag = 0;
    bool loc_discovered = false;
    int8_t probe_id = -1;       // -1 undiscovered, 0 no probe, 1 basic, 2+ specific probe
};

struct LiveGameState {
    bool build_verified = false;
    bool mem_ready = false;     // CGameData* non-null and not on title screen ("ma9901")
    char level_id[16] = {};
    int zone_idx = -1;
    bool in_nla = false;

    bool have_player = false;
    float player_x = 0.f;
    float player_y = 0.f;
    float player_z = 0.f;
    float player_yaw_rad = 0.f;
    bool in_skell = false;

    bool have_camera_yaw = false;
    float camera_yaw_deg = 0.f;

    uint8_t fnet_unlock_stage = 0;   // 0=locked, 1=map only, 2+=segment+FNet
    uint32_t credits = 0;
    uint32_t miranium = 0;
    uint32_t miranium_per_tick = 0;
    uint32_t revenue_per_tick = 0;
    uint32_t storage_cap = 0;
    uint16_t installed_probes = 0;

    bool in_combat = false;
    bool in_cutscene = false;
    bool menu_open = false;
    bool ui_can_skip_travel = false;

    // Live hex records for the requested zone (if mapped).
    int hexes_zone_idx = -1;
    std::vector<HexLiveState> hexes;
};

struct ActionResult {
    uint64_t seq = 0;
    bool ok = false;
    uint32_t err_code = 0;
    std::string message;
};

// Verify main NSO0 Build ID and install the guest-thread hook (for camera yaw + queued Skip Travel).
bool live_state_init(const char* exefs_dir);
void live_state_shutdown();

// Sample flat scalar/array guest memory safely from the second-screen thread.
// If `want_zone_idx >= 0`, also copies live SegmentHexEntry + CfGameFlag + CFnetData state for that zone.
void sample_live_state(int want_zone_idx, LiveGameState* out);

// Queue a Skip Travel request to be executed on the guest main thread via nxrt::dispatch_call.
// Returns true if queued (false if Build ID isn't verified or skip_travel_id <= 0).
bool queue_skip_travel(int skip_travel_id);

// Poll the latest action result reported by the guest main thread.
ActionResult last_action_result();

}  // namespace nxrt::games::xcxns2::second_screen
