// SPDX-License-Identifier: GPL-3.0-or-later
// Pure map model, coordinate projection, hex-grid math, pan/zoom camera, and runtime BDAT loader
// for the Xenoblade Chronicles X second screen (Phase 4 MVP).
//
// Zero-asset rule: this file contains NO game assets, NO map tiles, NO icon bitmaps, and NO
// extracted segment coordinates. Every zone rectangle and hex cell is read at run time from the
// player's own effective common.bdat (SegmentMapInfo + SEG_Terminal*), and falls back cleanly when
// no game files are present (e.g. unit tests or standalone builds).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nxrt::games::xcxns2::second_screen {

// Map display modes matching the Wii U GamePad DRCSegment toolbar.
enum class MapMode : int {
    ViewMap = 0,      // Clean map, player, landmarks/FN sites (hex outlines subtle)
    Segment = 1,      // Full segment recon hex grid
    FrontierNav = 2,  // FrontierNav probe & site layer (Mira continents only)
};

// Map coordinate bounds & zoom range from SegmentMapInfo (loaded at run time).
struct MapRect {
    bool valid = false;
    float left = -1000.f;
    float top = -1000.f;
    float width = 2000.f;
    float height = 2000.f;
    float size = 3076.f;
    float world_size = 20000.f;
    float min_scale = 0.40f;
    float mid_scale = 1.00f;
    float max_scale = 1.50f;
    float start_x = 0.f;
    float start_y = 0.f;

    float map_scale() const { return (world_size > 0.f) ? (size / world_size) : 1.f; }
    float center_x() const { return left + width * 0.5f; }
    float center_y() const { return top + height * 0.5f; }
};

// One hex cell from SEG_Terminal{XXXX} (static layout loaded from common.bdat).
struct HexCell {
    int8_t pos_x = 0;
    int8_t pos_y = 0;
    uint16_t flg_open = 0;
    uint8_t seg_type = 0;       // 0=Empty/Landmark, 1=FN Site, 2=Normal Recon, 3=Barracks, 4=NLA Hub
    uint16_t seg_id = 0;
    uint16_t field_loc_id = 0;
    uint8_t val_lv = 0;
    uint8_t val_lv2 = 0;
    uint16_t active_flag = 0;

    // Optional live-merged fields from CSegmentManager / FLD_Location / CFnetData.
    bool has_live = false;
    bool open = false;
    bool completed = false;     // seg_type == 2 and stat == 3
    uint8_t evt_stat = 0;       // 0..3
    uint8_t icon_type = 0;      // 1=FN, 2=Affinity, 3=Mission/Treasure, 4=Tyrant, 5=Barracks
    uint16_t vein_id = 0;       // FN site ID (seg_type == 1 or 4)
    uint16_t skip_travel_id = 0;
    uint16_t loc_open_flag = 0;
    bool loc_discovered = false;
    int8_t probe_id = -1;       // -1=undiscovered, 0=no probe, 1=basic, 2+=probe type
};

// Computed odd-r pointy-top hex grid placement inside a zone's map coordinate space.
// Placeholder fit derived purely from the runtime SegmentMapInfo rect and SEG_Terminal bounds;
// easily replaced once real .seg / map image assets are pulled on initial recompilation.
struct HexGridLayout {
    float origin_x = 0.f;       // map-space center of hex (col=0, row=0)
    float origin_y = 0.f;
    float radius = 32.f;        // map-space circumradius (center to corner)
};

struct ZoneData {
    int zone_idx = -1;          // CSegmentManager zone_idx (RE_NOTES.md §3.1)
    int smi_row = -1;           // SegmentMapInfo row index
    const char* suffix = "";    // e.g. "1501"
    const char* label = "";     // short UI label (generic region identifier)
    bool in_nla = false;
    MapRect rect;
    HexGridLayout grid;
    std::vector<HexCell> hexes;
    int min_col = 0, max_col = 0;
    int min_row = 0, max_row = 0;

    int find_hex(int col, int row) const;
};

// Static zone metadata table (indices & BDAT suffixes only — zero game asset data).
struct ZoneDescriptor {
    int zone_idx;
    int smi_row;
    const char* suffix;
    const char* label;
    bool in_nla;
};

const std::vector<ZoneDescriptor>& zone_descriptors();
const ZoneDescriptor* find_zone_descriptor(int zone_idx);

// Loads SegmentMapInfo and all SEG_Terminal* tables from the player's effective common.bdat.
struct MapCatalog {
    bool loaded = false;
    std::string source_note;
    std::vector<ZoneData> zones;

    const ZoneData* find_zone(int zone_idx) const;
    bool load_from_bdat(const std::filesystem::path& install_root, std::string* out_error = nullptr);
};

// ---- Coordinate math ----------------------------------------------------------------------------

// Convert world (x, z) coordinates to map-space (mx, my) for the given zone.
void world_to_map(const ZoneData& zone, float world_x, float world_z, float* out_mx, float* out_my);
void map_to_world(const ZoneData& zone, float mx, float my, float* out_world_x, float* out_world_z);

// Pointy-top odd-r hex center in map space.
void hex_center_map(const HexGridLayout& grid, int col, int row, float* out_mx, float* out_my);

// Hit-test a map-space point (mx, my) to the nearest hex cell index in zone.hexes, or -1 if none.
int hex_hit_test(const ZoneData& zone, float mx, float my);

// Compute a clean placeholder HexGridLayout fitting all hexes inside zone.rect.
HexGridLayout compute_placeholder_grid(const MapRect& rect, const std::vector<HexCell>& hexes);

// ---- Viewport pan/zoom camera -------------------------------------------------------------------

struct ViewCamera {
    float center_x = 0.f;       // map-space coordinate at viewport center
    float center_y = 0.f;
    float zoom = 1.f;           // viewport pixels per map-space unit (relative to fit_scale)
    float fit_scale = 1.f;      // base pixels-per-map-unit so the zone fills the viewport at zoom=1
    bool auto_follow = true;

    float pixels_per_unit() const { return fit_scale * zoom; }

    void map_to_screen(float mx, float my, float vp_x, float vp_y, float vp_w, float vp_h,
                       float* out_sx, float* out_sy) const;
    void screen_to_map(float sx, float sy, float vp_x, float vp_y, float vp_w, float vp_h,
                       float* out_mx, float* out_my) const;

    void fit_zone(const ZoneData& zone, float vp_w, float vp_h, float padding = 0.90f);
    void clamp_to_zone(const ZoneData& zone);
    void zoom_at(const ZoneData& zone, float sx, float sy, float vp_x, float vp_y, float vp_w, float vp_h,
                 float factor);
    void step_zoom(const ZoneData& zone, int direction);  // +1 zoom in, -1 zoom out (3-step thresholds)
    void pan_by_screen(const ZoneData& zone, float dx_px, float dy_px);
};

}  // namespace nxrt::games::xcxns2::second_screen
