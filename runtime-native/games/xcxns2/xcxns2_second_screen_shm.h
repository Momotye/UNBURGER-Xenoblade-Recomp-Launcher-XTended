// SPDX-License-Identifier: GPL-3.0-or-later
// Shared-memory protocol between the Primary Xenoblade X instance and the Companion Map instance.
//
// Header-only and free of guest/OS dependencies so unit tests can exercise SeqLock snapshots,
// command/result rings, map-category classification, and pin coordinate transforms directly.
#pragma once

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

}  // namespace nxrt::games::xcxns2::second_screen
