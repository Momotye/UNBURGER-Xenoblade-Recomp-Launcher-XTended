// SPDX-License-Identifier: GPL-3.0-or-later
// Shared-memory protocol between the Primary Xenoblade X instance and the Companion Map instance.
//
// Header-only and free of guest/OS dependencies so unit tests can exercise SeqLock snapshots,
// command/result rings, map-category classification, and pin coordinate transforms directly.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace nxrt::games::xcxns2::second_screen {

inline constexpr uint64_t kCompanionShmMagic   = 0x5843584D41503231ULL;  // "XCXMAP21"
inline constexpr uint32_t kCompanionShmVersion = 1u;

// Exact Switch 2 DE 2.0.0 CGameData sub-block sizes verified in Ghidra:
//   FUN_7100360560(): CfGameFlag raw buffer starts at CGameData + 0x72e78
//   FUN_7100360580(): next CGameData sub-struct starts at CGameData + 0x95560
//   -> CfGameFlag buffer size = 0x95560 - 0x72e78 = 0x226e8 bytes (141,032 B).
inline constexpr size_t kCfGameFlagOffset = 0x72e78u;
inline constexpr size_t kCfGameFlagBytes  = 0x226e8u;

// FrontierNav save block at CGameData + 0x9a200: 4-byte header + 144 veins * 3 bytes = 436 B.
inline constexpr size_t kFnetSaveOffset   = 0x9a200u;
inline constexpr size_t kFnetSaveBytes    = 436u;

// Data Probe inventory items (category 0x1c in CItemManager, IDs 0..127).
inline constexpr size_t kMaxDataProbeId   = 128u;

inline constexpr size_t kCompanionRingCap = 16u;

// MenuMapRoot + 0x144 map categories in Switch 2 DE:
//   1 = Mira (map01, continents: zones 2, 4, 5, 6, 7)
//   2 = New LA (map02, districts: zones 3, 13, 14, 15, 16)
//   3 = BLADE Barracks (map03, zone 10 / ma0301)
//   4 = Volitaris (map04, Ch.13 area)
enum class MapCategory : int32_t {
    Unknown   = 0,
    Mira      = 1,
    NewLA     = 2,
    Barracks  = 3,
    Volitaris = 4,
};

enum class CompanionCmdType : uint8_t {
    None         = 0,
    SkipTravel   = 1,   // arg0 = skip_travel_id (uint16_t)
    InstallProbe = 2,   // arg0 = vein_id (uint16_t), arg1 = dp_id (uint8_t)
};

// Naming convention for the Windows file-mapping object linking Primary -> Companion.
inline std::string companion_shm_name(uint32_t primary_pid) {
    char buf[96]{};
    std::snprintf(buf, sizeof buf, "Local\\XCXCompanionMap_v1_%u", primary_pid);
    return buf;
}

// Fast 64-bit FNV-1a hash used by Primary to detect changes in CfGameFlag / FNetSave / inventory.
inline uint64_t fnv1a64(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

// Classifies which MenuMapRoot map tab (1..4) corresponds to Primary's current level & zone.
// Matches Switch 2 DE's MenuMapRoot category selection in FUN_7100863200 / FUN_7100418dd0.
inline int32_t classify_map_category(const char* level_id, int32_t zone_idx, uint32_t map_zone_id) {
    if (level_id) {
        if (std::strncmp(level_id, "ma0301", 6) == 0) return static_cast<int32_t>(MapCategory::Barracks);
        if (std::strncmp(level_id, "ma2201", 6) == 0 || std::strncmp(level_id, "ma2101", 6) == 0) {
            return static_cast<int32_t>(MapCategory::Volitaris);
        }
    }
    const uint32_t z = (zone_idx > 0) ? static_cast<uint32_t>(zone_idx) : map_zone_id;
    if (z == 10u) return static_cast<int32_t>(MapCategory::Barracks);
    // FUN_7100418dd0: NLA zone bitmask 0x1e408 -> bits 3, 10 (handled above), 13, 14, 15, 16.
    constexpr uint32_t kNlaOnlyMask = 0x1e008u;  // bits 3, 13, 14, 15, 16
    if (z < 32u && ((kNlaOnlyMask >> z) & 1u) != 0) {
        return static_cast<int32_t>(MapCategory::NewLA);
    }
    if (z >= 21u && z <= 24u) {
        return static_cast<int32_t>(MapCategory::Volitaris);
    }
    if (z > 0u) {
        return static_cast<int32_t>(MapCategory::Mira);
    }
    if (level_id && std::strncmp(level_id, "ma0101", 6) == 0) {
        return static_cast<int32_t>(MapCategory::Mira);
    }
    return static_cast<int32_t>(MapCategory::Unknown);
}

// Exact world -> MenuMap 2D pin space transform verified in FUN_71007d04b8 / FUN_710056fc24:
//   rel_x = world_x - world_off_x
//   rel_z = world_z - world_off_z
//   map_x = (map_span_x / world_span_x) * rel_x + 0.5f * map_span_x
//   map_y = (map_span_y / world_span_z) * rel_z + 0.5f * map_span_y
//   norm_x = map_x / cam_norm_scale_x
//   norm_y = map_y / cam_norm_scale_y
struct MenuMapPinCoords {
    float rel_x = 0.f;
    float rel_z = 0.f;
    float map_x = 0.f;
    float map_y = 0.f;
    float norm_x = 0.f;
    float norm_y = 0.f;
};

inline bool compute_menu_map_pin_coords(float world_x, float world_z,
                                        float map_span_x, float map_span_y,
                                        float world_span_x, float world_span_z,
                                        float world_off_x, float world_off_z,
                                        float cam_scale_x, float cam_scale_y,
                                        MenuMapPinCoords* out) {
    if (!out) return false;
    if (!std::isfinite(world_x) || !std::isfinite(world_z) ||
        !std::isfinite(map_span_x) || !std::isfinite(map_span_y) ||
        !std::isfinite(world_span_x) || !std::isfinite(world_span_z) ||
        std::fabs(world_span_x) < 1e-4f || std::fabs(world_span_z) < 1e-4f) {
        return false;
    }
    out->rel_x = world_x - world_off_x;
    out->rel_z = world_z - world_off_z;
    out->map_x = (map_span_x / world_span_x) * out->rel_x + 0.5f * map_span_x;
    out->map_y = (map_span_y / world_span_z) * out->rel_z + 0.5f * map_span_y;
    out->norm_x = (std::fabs(cam_scale_x) > 1e-6f) ? (out->map_x / cam_scale_x) : out->map_x;
    out->norm_y = (std::fabs(cam_scale_y) > 1e-6f) ? (out->map_y / cam_scale_y) : out->map_y;
    return std::isfinite(out->map_x) && std::isfinite(out->map_y);
}

// Inverse of compute_menu_map_pin_coords + FUN_710056eb80 (matching FUN_71007cffe4):
// projects a normalized [0..1] viewport click on MenuMap back into 2D map & 3D world XZ space.
struct MenuMapClickWorldCoords {
    float map_norm_x = 0.f;
    float map_norm_y = 0.f;
    float map_x      = 0.f;
    float map_y      = 0.f;
    float world_x    = 0.f;
    float world_z    = 0.f;
};

inline bool compute_menu_map_click_world_coords(float click_norm_x, float click_norm_y,
                                                float canvas_w, float canvas_h,
                                                float cam_span_x, float cam_span_y,
                                                float cur_cam_norm_x, float cur_cam_norm_y,
                                                float cur_zoom,
                                                float map_span_x, float map_span_y,
                                                float world_span_x, float world_span_z,
                                                float world_off_x, float world_off_z,
                                                MenuMapClickWorldCoords* out) {
    if (!out) return false;
    if (!std::isfinite(click_norm_x) || !std::isfinite(click_norm_y) ||
        !std::isfinite(canvas_w) || !std::isfinite(canvas_h) ||
        !std::isfinite(cam_span_x) || !std::isfinite(cam_span_y) ||
        !std::isfinite(cur_cam_norm_x) || !std::isfinite(cur_cam_norm_y) ||
        !std::isfinite(cur_zoom) ||
        !std::isfinite(map_span_x) || !std::isfinite(map_span_y) ||
        !std::isfinite(world_span_x) || !std::isfinite(world_span_z) ||
        !std::isfinite(world_off_x) || !std::isfinite(world_off_z) ||
        canvas_w <= 1.f || canvas_h <= 1.f ||
        std::fabs(cam_span_x) < 1e-4f || std::fabs(cam_span_y) < 1e-4f ||
        cur_zoom <= 1e-4f ||
        std::fabs(map_span_x) < 1e-4f || std::fabs(map_span_y) < 1e-4f) {
        return false;
    }

    const float off_sx = (click_norm_x - 0.5f) * canvas_w;
    const float off_sy = (click_norm_y - 0.5f) * canvas_h;
    out->map_norm_x = cur_cam_norm_x + off_sx / (cam_span_x * cur_zoom);
    out->map_norm_y = cur_cam_norm_y + off_sy / (cam_span_y * cur_zoom);
    out->map_x = out->map_norm_x * cam_span_x;
    out->map_y = out->map_norm_y * cam_span_y;
    out->world_x = (out->map_x - 0.5f * map_span_x) * (world_span_x / map_span_x) + world_off_x;
    out->world_z = (out->map_y - 0.5f * map_span_y) * (world_span_z / map_span_y) + world_off_z;
    return std::isfinite(out->world_x) && std::isfinite(out->world_z);
}

// Matches Switch 2 DE's MenuMapMira NLA zone predicate FUN_710057b220 (0x710057b220):
// bits 3 (Industrial), 10 (Barracks), 13 (Administrative), 14 (Commercial), 15 (Residential), 16 (Ma-non Ship).
inline bool is_nla_zone_id(uint32_t zone_id) {
    constexpr uint32_t kNlaZoneMask = 0x1e408u;
    return zone_id < 17u && ((kNlaZoneMask >> zone_id) & 1u) != 0u;
}

// Geometric NLA circle bounds on Mira (UI coordinates ~ X: -4.55, Y: 1.00), measured directly from
// Switch 2 DE's /zone/zone0001.atr 10m zone raster: circular wall centered at (-1965, 7470) with
// 805 m interior radius (+20 m painted wall rim tolerance).
inline bool is_mira_world_pos_in_nla_circle(float world_x, float world_z) {
    if (!std::isfinite(world_x) || !std::isfinite(world_z)) return false;
    constexpr float kNlaCenterWorldX = -1965.0f;
    constexpr float kNlaCenterWorldZ =  7470.0f;
    constexpr float kNlaRadiusMeters =   825.0f;
    return std::hypot(world_x - kNlaCenterWorldX, world_z - kNlaCenterWorldZ) <= kNlaRadiusMeters;
}

// True when a canvas click on MenuMapMira hits NLA (circular wall or Ma-non Ship eastern wing).
inline bool is_mira_click_inside_nla(uint32_t hit_zone, float world_x, float world_z) {
    return is_nla_zone_id(hit_zone) || is_mira_world_pos_in_nla_circle(world_x, world_z);
}

// True when a canvas click on MenuMapNewLA lands outside NLA (and not on any selectable NLA pin),
// which returns the Companion view back to the Mira continent map.
inline bool is_nla_map_click_outside_nla(uint32_t hit_zone,
                                         float world_x,
                                         float world_z,
                                         bool hits_selectable_pin) {
    if (!std::isfinite(world_x) || !std::isfinite(world_z)) return false;
    if (hits_selectable_pin) return false;
    return !is_mira_click_inside_nla(hit_zone, world_x, world_z);
}

// Clamps normalized [0..1] MapCamera2D coordinates against MenuMap's min & border margin bounds
// (matching FUN_710056ddcc + FUN_710056df9c at MenuMap + 0x500).
inline void clamp_menu_map_camera_norm(float& norm_x, float& norm_y,
                                       float min_x, float min_y,
                                       float margin_x, float margin_y) {
    const float safe_min_x = std::isfinite(min_x) ? min_x : 0.f;
    const float safe_min_y = std::isfinite(min_y) ? min_y : 0.f;
    const float safe_margin_x = (std::isfinite(margin_x) && margin_x > 0.f) ? margin_x : 0.f;
    const float safe_margin_y = (std::isfinite(margin_y) && margin_y > 0.f) ? margin_y : 0.f;

    const float lo_x = std::max(safe_min_x, safe_margin_x);
    const float hi_x = std::min(safe_min_x + 1.0f, 1.0f - safe_margin_x);
    const float lo_y = std::max(safe_min_y, safe_margin_y);
    const float hi_y = std::min(safe_min_y + 1.0f, 1.0f - safe_margin_y);

    if (hi_x >= lo_x) norm_x = std::clamp(norm_x, lo_x, hi_x);
    else norm_x = std::clamp(norm_x, 0.f, 1.f);
    if (hi_y >= lo_y) norm_y = std::clamp(norm_y, lo_y, hi_y);
    else norm_y = std::clamp(norm_y, 0.f, 1.f);
}

// True when Switch 2 DE's MenuMap is at its fully zoomed-out overview step.
// Verified in FUN_71007cc600 / FUN_71007cc9c0 / FUN_71007ce2f4:
//   - *(int32_t*)(menu_map + 0x140) is the discrete zoom tier index (0 = fully zoomed out, 1 = zoomed in).
//   - *(float*)(menu_map + 0x4e8) is min_zoom (tier 0), *(float*)(menu_map + 0x4ec) is max_zoom (tier 1),
//     and *(float*)(menu_map + 0x560) is MapCamera2D's target zoom scale.
inline bool is_menu_map_fully_zoomed_out(int32_t zoom_idx,
                                         float target_zoom,
                                         float min_zoom,
                                         float max_zoom) {
    if (zoom_idx <= 0) return true;
    if (std::isfinite(target_zoom) && std::isfinite(min_zoom) && std::isfinite(max_zoom) &&
        min_zoom > 0.f && max_zoom > min_zoom + 1e-4f) {
        if (target_zoom <= min_zoom + 1e-4f) return true;
    }
    return false;
}

// Tracks live horizontal player motion from Primary telemetry to drive automatic camera centering
// on the Companion MenuMap whenever the player is moving and the map is not fully zoomed out.
struct PlayerFollowTracker {
    static constexpr float    kMoveThresholdMeters     = 0.05f;
    static constexpr float    kTeleportThresholdMeters = 250.0f;
    static constexpr uint64_t kMoveHoldMs              = 180ULL;
    static constexpr uint64_t kManualOverrideHoldMs    = 1500ULL;

    bool     initialized           = false;
    bool     moving                = false;
    uint32_t last_save_epoch       = 0;
    int32_t  last_map_category     = 0;
    float    anchor_x              = 0.f;
    float    anchor_z              = 0.f;
    uint64_t last_move_ms          = 0;
    uint64_t manual_pause_until_ms = 0;

    void reset() { *this = PlayerFollowTracker{}; }

    void note_manual_camera_interaction(uint64_t now_ms) {
        manual_pause_until_ms = now_ms + kManualOverrideHoldMs;
    }

    bool update(bool have_player,
                bool in_cutscene,
                uint32_t save_epoch,
                int32_t target_map_category,
                float player_x,
                float player_z,
                uint64_t now_ms) {
        if (!have_player || !std::isfinite(player_x) || !std::isfinite(player_z) ||
            target_map_category <= 0) {
            moving = false;
            initialized = false;
            return false;
        }

        if (!initialized || save_epoch != last_save_epoch) {
            initialized = true;
            moving = false;
            last_save_epoch = save_epoch;
            last_map_category = target_map_category;
            anchor_x = player_x;
            anchor_z = player_z;
            last_move_ms = 0;
            manual_pause_until_ms = 0;
            return false;
        }

        if (in_cutscene) {
            // Re-seed during cutscenes so stage teleports never register as player movement.
            moving = false;
            last_map_category = target_map_category;
            anchor_x = player_x;
            anchor_z = player_z;
            return false;
        }

        if (target_map_category != last_map_category) {
            // Re-seed anchor across zone/category transitions (e.g. walking from Mira into NLA),
            // preserving active `moving` state if the player was actively walking through the gate.
            last_map_category = target_map_category;
            anchor_x = player_x;
            anchor_z = player_z;
            if (moving && now_ms >= last_move_ms && (now_ms - last_move_ms) <= kMoveHoldMs) {
                return true;
            }
            moving = false;
            return false;
        }

        const float dist_xz = std::hypot(player_x - anchor_x, player_z - anchor_z);
        if (dist_xz > kTeleportThresholdMeters) {
            // Skip Travel / warp discontinuity within the same map category: re-seed without motion.
            anchor_x = player_x;
            anchor_z = player_z;
            moving = false;
            return false;
        }

        const bool was_moving = moving;
        if (dist_xz >= kMoveThresholdMeters) {
            anchor_x = player_x;
            anchor_z = player_z;
            last_move_ms = now_ms;
            moving = true;
            if (!was_moving) {
                // Starting to move from a standstill immediately clears any prior manual pan pause.
                manual_pause_until_ms = 0;
            }
        } else if (moving) {
            if (now_ms < last_move_ms || (now_ms - last_move_ms) > kMoveHoldMs) {
                moving = false;
            }
        }
        return moving;
    }

    bool should_follow(bool active_cat_matches,
                       bool submodal_open,
                       bool fully_zoomed_out,
                       bool mouse_dragging,
                       uint64_t now_ms) const {
        if (!moving || !active_cat_matches || submodal_open || fully_zoomed_out || mouse_dragging) {
            return false;
        }
        if (manual_pause_until_ms != 0 && now_ms < manual_pause_until_ms) {
            return false;
        }
        return true;
    }
};

struct CompanionWindowConfig {
    uint8_t want_quit        = 0;
    uint8_t borderless       = 0;
    uint8_t noactivate       = 1;
    uint8_t auto_switch_map  = 1;
    uint8_t skip_3d_world    = 1;
    uint8_t pad_[3]          = {};
    int32_t monitor          = 0;      // 0 = auto non-primary monitor, 1..N = display index
    int32_t width            = 1280;
    int32_t height           = 720;
    int32_t fps_cap          = 60;
    uint64_t primary_hwnd    = 0;      // HWND of Primary's main window
};

struct CompanionTelemetry {
    uint64_t primary_heartbeat_ms = 0;
    uint32_t save_epoch           = 0;
    uint8_t  build_verified       = 0;
    uint8_t  mem_ready            = 0;
    uint8_t  have_player          = 0;
    uint8_t  in_skell             = 0;
    uint8_t  have_camera_yaw      = 0;
    uint8_t  in_combat            = 0;
    uint8_t  in_cutscene          = 0;
    uint8_t  menu_open            = 0;
    uint8_t  ui_can_skip_travel   = 0;
    uint8_t  fnet_unlock_stage    = 0;
    uint8_t  pad_[2]              = {};
    char     level_id[32]         = {};
    int32_t  zone_idx             = -1;
    uint32_t map_zone_id          = 0;
    int32_t  target_map_category  = 0;
    float    player_x             = 0.f;
    float    player_y             = 0.f;
    float    player_z             = 0.f;
    float    player_yaw_deg       = 0.f;   // exact MenuMap arrow yaw (entry + 0xd70 convention)
    float    camera_yaw_deg       = 0.f;   // FUN_710057bd7c convention
    uint32_t credits              = 0;
    uint32_t miranium             = 0;
};

struct CompanionStatus {
    uint64_t companion_heartbeat_ms = 0;
    uint32_t companion_pid          = 0;
    uint8_t  booted                 = 0;
    uint8_t  field_loaded           = 0;
    uint8_t  map_open               = 0;
    uint8_t  submodal_open          = 0;
    int32_t  active_map_category    = 0;
    int32_t  active_map_mode        = 0;
    uint64_t applied_state_gen      = 0;
};

struct CompanionBulkPayload {
    uint64_t content_hash                     = 0;
    uint8_t  cf_game_flag[kCfGameFlagBytes]   = {};
    uint8_t  fnet_save[kFnetSaveBytes]        = {};
    uint8_t  probe_counts[kMaxDataProbeId]    = {};
    uint8_t  probe_present[kMaxDataProbeId]   = {};
};

struct CompanionCmd {
    uint64_t         seq  = 0;
    CompanionCmdType type = CompanionCmdType::None;
    uint8_t          pad_ = 0;
    uint16_t         arg0 = 0;   // skip_travel_id or vein_id
    uint16_t         arg1 = 0;   // dp_id (for InstallProbe)
    uint16_t         pad2_ = 0;
};

struct CompanionResult {
    uint64_t         cmd_seq     = 0;
    CompanionCmdType type        = CompanionCmdType::None;
    uint8_t          ok          = 0;
    uint16_t         pad_        = 0;
    uint32_t         err_code    = 0;
    char             message[96] = {};
};

struct CompanionSharedMemory {
    uint64_t magic       = 0;
    uint32_t version     = 0;
    uint32_t primary_pid = 0;

    // Window & lifecycle configuration (Primary writes, Companion reads).
    std::atomic<uint64_t> config_seq{0};
    CompanionWindowConfig config{};

    // High-frequency live player/camera/resource telemetry (Primary writes, Companion reads).
    std::atomic<uint64_t> telemetry_seq{0};
    CompanionTelemetry    telemetry{};

    // Companion liveness & UI status (Companion writes, Primary reads).
    std::atomic<uint64_t> status_seq{0};
    CompanionStatus       status{};

    // Progression / FrontierNav / Probe inventory state (Primary writes on hash diff, Companion reads).
    std::atomic<uint64_t> bulk_seq{0};
    std::atomic<uint64_t> bulk_gen{0};
    CompanionBulkPayload  bulk{};

    // SPSC Command Ring (Companion produces -> Primary consumes).
    std::atomic<uint64_t> cmd_write_idx{0};
    std::atomic<uint64_t> cmd_read_idx{0};
    CompanionCmd          cmd_ring[kCompanionRingCap]{};

    // SPSC Result Ring (Primary produces -> Companion consumes).
    std::atomic<uint64_t> res_write_idx{0};
    std::atomic<uint64_t> res_read_idx{0};
    CompanionResult       res_ring[kCompanionRingCap]{};
};

inline void shm_init(CompanionSharedMemory* shm, uint32_t primary_pid) {
    if (!shm) return;
    std::memset(static_cast<void*>(shm), 0, sizeof(CompanionSharedMemory));
    shm->primary_pid = primary_pid;
    shm->version = kCompanionShmVersion;
    std::atomic_thread_fence(std::memory_order_release);
    shm->magic = kCompanionShmMagic;
}

inline bool shm_valid(const CompanionSharedMemory* shm) {
    if (!shm) return false;
    return shm->magic == kCompanionShmMagic && shm->version == kCompanionShmVersion;
}

template <class T>
inline void seqlock_write(std::atomic<uint64_t>& seq, T& slot, const T& value) {
    const uint64_t s0 = seq.load(std::memory_order_relaxed);
    seq.store(s0 + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_acq_rel);
    std::memcpy(&slot, &value, sizeof(T));
    std::atomic_thread_fence(std::memory_order_release);
    seq.store(s0 + 2u, std::memory_order_release);
}

template <class T>
inline bool seqlock_read(const std::atomic<uint64_t>& seq, const T& slot, T* out) {
    if (!out) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint64_t s0 = seq.load(std::memory_order_acquire);
        if ((s0 & 1ULL) != 0ULL) continue;
        if (s0 == 0ULL) return false;
        std::memcpy(out, &slot, sizeof(T));
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s1 = seq.load(std::memory_order_acquire);
        if (s0 == s1) return true;
    }
    return false;
}

inline void shm_write_config(CompanionSharedMemory* shm, const CompanionWindowConfig& cfg) {
    if (!shm) return;
    seqlock_write(shm->config_seq, shm->config, cfg);
}

inline bool shm_read_config(const CompanionSharedMemory* shm, CompanionWindowConfig* out) {
    if (!shm_valid(shm)) return false;
    return seqlock_read(shm->config_seq, shm->config, out);
}

inline void shm_write_telemetry(CompanionSharedMemory* shm, const CompanionTelemetry& t) {
    if (!shm) return;
    seqlock_write(shm->telemetry_seq, shm->telemetry, t);
}

inline bool shm_read_telemetry(const CompanionSharedMemory* shm, CompanionTelemetry* out) {
    if (!shm_valid(shm)) return false;
    return seqlock_read(shm->telemetry_seq, shm->telemetry, out);
}

inline void shm_write_status(CompanionSharedMemory* shm, const CompanionStatus& st) {
    if (!shm) return;
    seqlock_write(shm->status_seq, shm->status, st);
}

inline bool shm_read_status(const CompanionSharedMemory* shm, CompanionStatus* out) {
    if (!shm_valid(shm)) return false;
    return seqlock_read(shm->status_seq, shm->status, out);
}

inline uint64_t shm_write_bulk(CompanionSharedMemory* shm, const CompanionBulkPayload& payload) {
    if (!shm) return 0;
    const uint64_t s0 = shm->bulk_seq.load(std::memory_order_relaxed);
    shm->bulk_seq.store(s0 + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_acq_rel);
    std::memcpy(&shm->bulk, &payload, sizeof(CompanionBulkPayload));
    const uint64_t gen = shm->bulk_gen.load(std::memory_order_relaxed) + 1u;
    shm->bulk_gen.store(gen, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    shm->bulk_seq.store(s0 + 2u, std::memory_order_release);
    return gen;
}

inline bool shm_read_bulk_if_newer(const CompanionSharedMemory* shm, uint64_t last_gen,
                                   CompanionBulkPayload* out, uint64_t* out_gen) {
    if (!shm_valid(shm) || !out || !out_gen) return false;
    const uint64_t cur_gen = shm->bulk_gen.load(std::memory_order_acquire);
    if (cur_gen == 0ULL || cur_gen == last_gen) return false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const uint64_t s0 = shm->bulk_seq.load(std::memory_order_acquire);
        if ((s0 & 1ULL) != 0ULL || s0 == 0ULL) continue;
        const uint64_t g0 = shm->bulk_gen.load(std::memory_order_acquire);
        std::memcpy(out, &shm->bulk, sizeof(CompanionBulkPayload));
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint64_t s1 = shm->bulk_seq.load(std::memory_order_acquire);
        if (s0 == s1 && g0 > last_gen) {
            *out_gen = g0;
            return true;
        }
    }
    return false;
}

// Push a command from Companion -> Primary. Returns assigned command sequence (>0) or 0 if full.
inline uint64_t shm_push_command(CompanionSharedMemory* shm, CompanionCmdType type,
                                 uint16_t arg0, uint16_t arg1 = 0) {
    if (!shm_valid(shm) || type == CompanionCmdType::None) return 0;
    const uint64_t w = shm->cmd_write_idx.load(std::memory_order_relaxed);
    const uint64_t r = shm->cmd_read_idx.load(std::memory_order_acquire);
    if (w - r >= kCompanionRingCap) return 0;
    CompanionCmd cmd{};
    cmd.seq  = w + 1u;
    cmd.type = type;
    cmd.arg0 = arg0;
    cmd.arg1 = arg1;
    shm->cmd_ring[w % kCompanionRingCap] = cmd;
    std::atomic_thread_fence(std::memory_order_release);
    shm->cmd_write_idx.store(w + 1u, std::memory_order_release);
    return cmd.seq;
}

inline bool shm_pop_command(CompanionSharedMemory* shm, CompanionCmd* out) {
    if (!shm_valid(shm) || !out) return false;
    const uint64_t r = shm->cmd_read_idx.load(std::memory_order_relaxed);
    const uint64_t w = shm->cmd_write_idx.load(std::memory_order_acquire);
    if (r >= w) return false;
    *out = shm->cmd_ring[r % kCompanionRingCap];
    std::atomic_thread_fence(std::memory_order_release);
    shm->cmd_read_idx.store(r + 1u, std::memory_order_release);
    return true;
}

inline void shm_push_result(CompanionSharedMemory* shm, uint64_t cmd_seq, CompanionCmdType type,
                            bool ok, uint32_t err_code, const char* msg) {
    if (!shm_valid(shm)) return;
    const uint64_t w = shm->res_write_idx.load(std::memory_order_relaxed);
    uint64_t r = shm->res_read_idx.load(std::memory_order_acquire);
    // Drop oldest unread result if full so Primary never blocks.
    if (w - r >= kCompanionRingCap) {
        shm->res_read_idx.store(w - kCompanionRingCap + 1u, std::memory_order_release);
    }
    CompanionResult res{};
    res.cmd_seq  = cmd_seq;
    res.type     = type;
    res.ok       = ok ? 1u : 0u;
    res.err_code = err_code;
    if (msg) {
        std::snprintf(res.message, sizeof res.message, "%s", msg);
    }
    shm->res_ring[w % kCompanionRingCap] = res;
    std::atomic_thread_fence(std::memory_order_release);
    shm->res_write_idx.store(w + 1u, std::memory_order_release);
}

inline bool shm_pop_result(CompanionSharedMemory* shm, CompanionResult* out) {
    if (!shm_valid(shm) || !out) return false;
    const uint64_t r = shm->res_read_idx.load(std::memory_order_relaxed);
    const uint64_t w = shm->res_write_idx.load(std::memory_order_acquire);
    if (r >= w) return false;
    *out = shm->res_ring[r % kCompanionRingCap];
    std::atomic_thread_fence(std::memory_order_release);
    shm->res_read_idx.store(r + 1u, std::memory_order_release);
    return true;
}

// Axis-aligned normalized viewport rectangle [0..1] x [0..1] (origin top-left).
struct UiNormRect {
    float x_min = 0.f;
    float y_min = 0.f;
    float x_max = 0.f;
    float y_max = 0.f;
};

// Projects a UIPane's local unit quad [0,1]x[0,1] into normalized viewport coordinates using the
// column-major 4x4 world matrix (pane + 64 + buf_idx * 64) and UI projection matrix
// (proj_base + 1488 + proj_idx * 64), matching Switch 2 DE's UIPane transform (0x7100a58f98).
inline bool project_ui_pane_quad_to_norm_rect(const float world_mtx[16],
                                              const float proj_mtx[16],
                                              UiNormRect* out_rect,
                                              float* out_anchor_nx = nullptr,
                                              float* out_anchor_ny = nullptr) {
    if (!world_mtx || !proj_mtx || !out_rect) return false;
    float mvp[16]{};
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.f;
            for (int k = 0; k < 4; ++k) {
                sum += proj_mtx[k * 4 + row] * world_mtx[col * 4 + k];
            }
            if (!std::isfinite(sum)) return false;
            mvp[col * 4 + row] = sum;
        }
    }

    auto project_pt = [&](float x, float y, float* nx, float* ny) -> bool {
        const float cx = mvp[0] * x + mvp[4] * y + mvp[12];
        const float cy = mvp[1] * x + mvp[5] * y + mvp[13];
        const float cw = mvp[3] * x + mvp[7] * y + mvp[15];
        if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cw) ||
            std::fabs(cw) < 1e-6f) {
            return false;
        }
        const float ndc_x = cx / cw;
        const float ndc_y = cy / cw;
        const float out_x = (ndc_x + 1.0f) * 0.5f;
        const float out_y = (1.0f - ndc_y) * 0.5f;
        if (!std::isfinite(out_x) || !std::isfinite(out_y)) return false;
        *nx = out_x;
        *ny = out_y;
        return true;
    };

    float anchor_x = 0.f, anchor_y = 0.f;
    if (!project_pt(0.f, 0.f, &anchor_x, &anchor_y)) return false;

    float min_x = anchor_x, max_x = anchor_x;
    float min_y = anchor_y, max_y = anchor_y;
    const float corners[3][2] = {{1.f, 0.f}, {0.f, 1.f}, {1.f, 1.f}};
    for (const auto& pt : corners) {
        float px = 0.f, py = 0.f;
        if (!project_pt(pt[0], pt[1], &px, &py)) return false;
        min_x = std::min(min_x, px);
        max_x = std::max(max_x, px);
        min_y = std::min(min_y, py);
        max_y = std::max(max_y, py);
    }

    out_rect->x_min = min_x;
    out_rect->y_min = min_y;
    out_rect->x_max = max_x;
    out_rect->y_max = max_y;
    if (out_anchor_nx) *out_anchor_nx = anchor_x;
    if (out_anchor_ny) *out_anchor_ny = anchor_y;
    return true;
}

// Hit-tests a normalized viewport click against MenuMapRoot's header tab widgets.
// Returns the matching tab index (0 .. tab_count-1) or -1 if outside all tabs.
inline int32_t hit_test_menu_map_tabs(float click_nx,
                                      float click_ny,
                                      const UiNormRect* tab_rects,
                                      const float* tab_anchor_x,
                                      const float* tab_anchor_y,
                                      int32_t tab_count) {
    if (!tab_rects || !tab_anchor_x || !tab_anchor_y || tab_count < 1 || tab_count > 8) return -1;
    if (!std::isfinite(click_nx) || !std::isfinite(click_ny)) return -1;

    bool all_rects_valid = true;
    for (int32_t i = 0; i < tab_count; ++i) {
        const UiNormRect& r = tab_rects[i];
        const float rw = r.x_max - r.x_min;
        const float rh = r.y_max - r.y_min;
        if (!std::isfinite(r.x_min) || !std::isfinite(r.y_min) ||
            !std::isfinite(r.x_max) || !std::isfinite(r.y_max) ||
            rw < 0.02f || rw > 0.35f || rh < 0.01f || rh > 0.15f) {
            all_rects_valid = false;
            break;
        }
    }

    // Path A: valid non-empty rects — expand horizontal bounds to midpoints between neighbors
    // and add gentle vertical padding so clicks anywhere on or between tab labels hit cleanly.
    if (all_rects_valid) {
        int32_t order[8]{};
        for (int32_t i = 0; i < tab_count; ++i) order[i] = i;
        std::sort(order, order + tab_count, [&](int32_t a, int32_t b) {
            const float ca = 0.5f * (tab_rects[a].x_min + tab_rects[a].x_max);
            const float cb = 0.5f * (tab_rects[b].x_min + tab_rects[b].x_max);
            return ca < cb;
        });

        constexpr float kVertPad = 0.012f;
        for (int32_t k = 0; k < tab_count; ++k) {
            const UiNormRect& r = tab_rects[order[k]];
            const float c = 0.5f * (r.x_min + r.x_max);
            float left = r.x_min;
            if (k > 0) {
                const UiNormRect& prev = tab_rects[order[k - 1]];
                const float prev_c = 0.5f * (prev.x_min + prev.x_max);
                left = (prev.x_max <= r.x_min) ? (0.5f * (prev.x_max + r.x_min))
                                               : (0.5f * (prev_c + c));
            }
            float right = r.x_max;
            if (k + 1 < tab_count) {
                const UiNormRect& next = tab_rects[order[k + 1]];
                const float next_c = 0.5f * (next.x_min + next.x_max);
                right = (r.x_max <= next.x_min) ? (0.5f * (r.x_max + next.x_min))
                                                : (0.5f * (c + next_c));
            }
            const float top = std::max(0.0f, r.y_min - kVertPad);
            const float bottom = r.y_max + kVertPad;
            if (click_nx >= left && click_nx <= right && click_ny >= top && click_ny <= bottom) {
                return order[k];
            }
        }
        return -1;
    }

    // Path B: anchor-midpoint fallback when MovieClip container rects have zero/tiny extent.
    bool anchors_usable = (tab_count >= 2);
    if (anchors_usable) {
        for (int32_t i = 0; i < tab_count; ++i) {
            if (!std::isfinite(tab_anchor_x[i]) || !std::isfinite(tab_anchor_y[i])) {
                anchors_usable = false;
                break;
            }
        }
    }

    if (anchors_usable) {
        int32_t order[8]{};
        for (int32_t i = 0; i < tab_count; ++i) order[i] = i;
        std::sort(order, order + tab_count, [&](int32_t a, int32_t b) {
            return tab_anchor_x[a] < tab_anchor_x[b];
        });

        for (int32_t k = 0; k + 1 < tab_count; ++k) {
            if ((tab_anchor_x[order[k + 1]] - tab_anchor_x[order[k]]) < 0.04f) {
                anchors_usable = false;
                break;
            }
        }

        if (anchors_usable) {
            constexpr float kAnchorVertHalf = 0.045f;
            for (int32_t k = 0; k < tab_count; ++k) {
                const float xk = tab_anchor_x[order[k]];
                const float yk = tab_anchor_y[order[k]];
                const float left = (k == 0)
                    ? (xk - 0.5f * (tab_anchor_x[order[1]] - xk))
                    : (0.5f * (tab_anchor_x[order[k - 1]] + xk));
                const float right = (k + 1 == tab_count)
                    ? (xk + 0.5f * (xk - tab_anchor_x[order[k - 1]]))
                    : (0.5f * (xk + tab_anchor_x[order[k + 1]]));
                if (std::fabs(click_ny - yk) <= kAnchorVertHalf && click_nx >= left && click_nx <= right) {
                    return order[k];
                }
            }
            return -1;
        }
    }

    // Path C: verified Switch 2 DE mc_Header 16:9 tab bar fallback when dynamic MovieClip pane
    // transforms do not expose distinct per-tab coordinates (e.g. identical container anchors).
    if (tab_count == 3 && click_ny >= 0.0f && click_ny <= 0.075f) {
        if (click_nx >= 0.28f && click_nx < 0.43f) return 0;   // Map
        if (click_nx >= 0.43f && click_nx < 0.57f) return 1;   // Segments
        if (click_nx >= 0.57f && click_nx <= 0.72f) return 2;  // FrontierNav
    }
    return -1;
}

}  // namespace nxrt::games::xcxns2::second_screen
