// SPDX-License-Identifier: GPL-3.0-or-later
// Implementation of the pure Phase 4 second-screen map model, math, and runtime BDAT loader.
#include "xcxns2_second_screen_map.h"

#include "xcxns2_character_data.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace nxrt::games::xcxns2::second_screen {
namespace {

constexpr float kSqrt3 = 1.7320508075688772f;

// Verified Switch 2 DE CSegmentManager zone_idx -> SegmentMapInfo row & SEG_Terminal suffix
// (RE_NOTES.md §3.1, WIIU_GAMEPAD_SPEC.md §4.3). Only identifiers — zero game asset data.
const std::vector<ZoneDescriptor> kZones = {
    {2,  6,  "1501", "Primordia",       false},
    {4,  7,  "1601", "Noctilum",        false},
    {5,  8,  "1701", "Oblivia",         false},
    {6,  9,  "2001", "Sylvalum",        false},
    {7,  10, "2201", "Cauldros",        false},
    {13, 2,  "1001", "NLA Admin",       true},
    {14, 3,  "1201", "NLA Commercial",  true},
    {3,  1,  "1101", "NLA Industrial",  true},
    {15, 4,  "1301", "NLA Residential", true},
    {16, 5,  "1401", "Ma-non Ship",     true},
    {10, 12, "5000", "BLADE Barracks",  true},
};

float cell_or(const std::vector<double>& row, size_t idx, float fallback) {
    if (idx >= row.size()) return fallback;
    const double v = row[idx];
    return std::isfinite(v) ? static_cast<float>(v) : fallback;
}

int cell_i(const std::vector<double>& row, size_t idx, int fallback) {
    if (idx >= row.size()) return fallback;
    const double v = row[idx];
    return std::isfinite(v) ? static_cast<int>(std::llround(v)) : fallback;
}

}  // namespace

const std::vector<ZoneDescriptor>& zone_descriptors() { return kZones; }

const ZoneDescriptor* find_zone_descriptor(int zone_idx) {
    for (const ZoneDescriptor& z : kZones) {
        if (z.zone_idx == zone_idx) return &z;
    }
    return nullptr;
}

int ZoneData::find_hex(int col, int row) const {
    for (size_t i = 0; i < hexes.size(); ++i) {
        if (hexes[i].pos_x == col && hexes[i].pos_y == row) return static_cast<int>(i);
    }
    return -1;
}

const ZoneData* MapCatalog::find_zone(int zone_idx) const {
    for (const ZoneData& z : zones) {
        if (z.zone_idx == zone_idx) return &z;
    }
    return nullptr;
}

HexGridLayout compute_placeholder_grid(const MapRect& rect, const std::vector<HexCell>& hexes) {
    HexGridLayout layout;
    if (hexes.empty()) {
        layout.origin_x = rect.center_x();
        layout.origin_y = rect.center_y();
        layout.radius = 40.f;
        return layout;
    }
    int min_c = hexes[0].pos_x, max_c = hexes[0].pos_x;
    int min_r = hexes[0].pos_y, max_r = hexes[0].pos_y;
    for (const HexCell& h : hexes) {
        min_c = std::min<int>(min_c, h.pos_x);
        max_c = std::max<int>(max_c, h.pos_x);
        min_r = std::min<int>(min_r, h.pos_y);
        max_r = std::max<int>(max_r, h.pos_y);
    }
    // Normalized pointy-top odd-r extent with radius = 1.
    float min_ux = std::numeric_limits<float>::max();
    float max_ux = -std::numeric_limits<float>::max();
    float min_uy = std::numeric_limits<float>::max();
    float max_uy = -std::numeric_limits<float>::max();
    for (const HexCell& h : hexes) {
        const float ux = kSqrt3 * (static_cast<float>(h.pos_x) + 0.5f * static_cast<float>(h.pos_y & 1));
        const float uy = 1.5f * static_cast<float>(h.pos_y);
        min_ux = std::min(min_ux, ux - kSqrt3 * 0.5f);
        max_ux = std::max(max_ux, ux + kSqrt3 * 0.5f);
        min_uy = std::min(min_uy, uy - 1.f);
        max_uy = std::max(max_uy, uy + 1.f);
    }
    const float span_x = std::max(1.f, max_ux - min_ux);
    const float span_y = std::max(1.f, max_uy - min_uy);
    const float pad = 0.90f;
    const float r_x = (rect.width * pad) / span_x;
    const float r_y = (rect.height * pad) / span_y;
    layout.radius = std::max(1.f, std::min(r_x, r_y));

    const float mid_ux = (min_ux + max_ux) * 0.5f;
    const float mid_uy = (min_uy + max_uy) * 0.5f;
    layout.origin_x = rect.center_x() - mid_ux * layout.radius;
    layout.origin_y = rect.center_y() - mid_uy * layout.radius;
    (void)min_c;
    (void)max_c;
    (void)min_r;
    (void)max_r;
    return layout;
}

bool MapCatalog::load_from_bdat(const std::filesystem::path& install_root, std::string* out_error) {
    loaded = false;
    zones.clear();
    source_note.clear();

    std::vector<BdatTableRequest> reqs;
    reqs.push_back(BdatTableRequest{
        "SegmentMapInfo",
        {"left", "top", "width", "height", "size", "worldSize", "minScale", "midScale", "maxScale", "startX", "startY"},
    });
    for (const ZoneDescriptor& zd : kZones) {
        reqs.push_back(BdatTableRequest{
            std::string("SEG_Terminal") + zd.suffix,
            {"pos_x", "pos_y", "flg_open", "seg_type", "seg_id", "fieldLoc_id", "val_lv", "val_lv2", "active_flag"},
        });
    }

    std::vector<BdatTableDump> dumps;
    DataError err;
    if (!load_common_tables(install_root, reqs, &dumps, &err)) {
        if (out_error) *out_error = err.message.empty() ? "could not read common.bdat" : err.message;
        return false;
    }
    if (dumps.empty() || !dumps[0].found) {
        if (out_error) *out_error = "SegmentMapInfo table missing from common.bdat";
        return false;
    }

    const BdatTableDump& smi = dumps[0];
    size_t total_hexes = 0;
    for (size_t i = 0; i < kZones.size(); ++i) {
        const ZoneDescriptor& zd = kZones[i];
        ZoneData z;
        z.zone_idx = zd.zone_idx;
        z.smi_row = zd.smi_row;
        z.suffix = zd.suffix;
        z.label = zd.label;
        z.in_nla = zd.in_nla;

        if (zd.smi_row >= 0 && static_cast<size_t>(zd.smi_row) < smi.cells.size()) {
            const auto& r = smi.cells[static_cast<size_t>(zd.smi_row)];
            z.rect.valid = true;
            z.rect.left = cell_or(r, 0, -1000.f);
            z.rect.top = cell_or(r, 1, -1000.f);
            z.rect.width = std::max(1.f, cell_or(r, 2, 2000.f));
            z.rect.height = std::max(1.f, cell_or(r, 3, 2000.f));
            z.rect.size = std::max(1.f, cell_or(r, 4, 3076.f));
            z.rect.world_size = std::max(1.f, cell_or(r, 5, 20000.f));
            z.rect.min_scale = std::clamp(cell_or(r, 6, 4000.f) / 10000.f, 0.1f, 2.0f);
            z.rect.mid_scale = std::clamp(cell_or(r, 7, 10000.f) / 10000.f, z.rect.min_scale, 4.0f);
            z.rect.max_scale = std::clamp(cell_or(r, 8, 15000.f) / 10000.f, z.rect.mid_scale, 8.0f);
            z.rect.start_x = cell_or(r, 9, 0.f);
            z.rect.start_y = cell_or(r, 10, 0.f);
        }

        const BdatTableDump& td = dumps[1 + i];
        if (td.found) {
            z.hexes.reserve(td.cells.size());
            for (size_t ri = 0; ri < td.cells.size(); ++ri) {
                const auto& r = td.cells[ri];
                HexCell h;
                h.pos_x = static_cast<int8_t>(cell_i(r, 0, 0));
                h.pos_y = static_cast<int8_t>(cell_i(r, 1, 0));
                h.flg_open = static_cast<uint16_t>(std::max(0, cell_i(r, 2, 0)));
                h.seg_type = static_cast<uint8_t>(std::max(0, cell_i(r, 3, 0)));
                h.seg_id = static_cast<uint16_t>(std::max(0, cell_i(r, 4, 0)));
                h.field_loc_id = static_cast<uint16_t>(std::max(0, cell_i(r, 5, 0)));
                h.val_lv = static_cast<uint8_t>(std::max(0, cell_i(r, 6, 0)));
                h.val_lv2 = static_cast<uint8_t>(std::max(0, cell_i(r, 7, 0)));
                h.active_flag = static_cast<uint16_t>(std::max(0, cell_i(r, 8, 0)));
                if (ri == 0) {
                    z.min_col = z.max_col = h.pos_x;
                    z.min_row = z.max_row = h.pos_y;
                } else {
                    z.min_col = std::min<int>(z.min_col, h.pos_x);
                    z.max_col = std::max<int>(z.max_col, h.pos_x);
                    z.min_row = std::min<int>(z.min_row, h.pos_y);
                    z.max_row = std::max<int>(z.max_row, h.pos_y);
                }
                z.hexes.push_back(h);
            }
            total_hexes += z.hexes.size();
        }
        z.grid = compute_placeholder_grid(z.rect, z.hexes);
        zones.push_back(std::move(z));
    }

    loaded = !zones.empty();
    source_note = "common.bdat (" + std::to_string(zones.size()) + " zones, " + std::to_string(total_hexes) + " hexes)";
    return loaded;
}

void world_to_map(const ZoneData& zone, float world_x, float world_z, float* out_mx, float* out_my) {
    const float s = zone.rect.map_scale();
    if (out_mx) *out_mx = world_x * s;
    if (out_my) *out_my = world_z * s;
}

void map_to_world(const ZoneData& zone, float mx, float my, float* out_world_x, float* out_world_z) {
    const float s = zone.rect.map_scale();
    const float inv = (s > 0.f) ? (1.f / s) : 1.f;
    if (out_world_x) *out_world_x = mx * inv;
    if (out_world_z) *out_world_z = my * inv;
}

void hex_center_map(const HexGridLayout& grid, int col, int row, float* out_mx, float* out_my) {
    if (out_mx) *out_mx = grid.origin_x + kSqrt3 * grid.radius * (static_cast<float>(col) + 0.5f * static_cast<float>(row & 1));
    if (out_my) *out_my = grid.origin_y + 1.5f * grid.radius * static_cast<float>(row);
}

int hex_hit_test(const ZoneData& zone, float mx, float my) {
    if (zone.hexes.empty()) return -1;
    const float x = mx - zone.grid.origin_x;
    const float y = my - zone.grid.origin_y;
    const float r = std::max(1.f, zone.grid.radius);
    const float fq = (kSqrt3 / 3.f * x - 1.f / 3.f * y) / r;
    const float fr = (2.f / 3.f * y) / r;
    const float fs = -fq - fr;
    float rq = std::round(fq), rr = std::round(fr), rs = std::round(fs);
    const float dq = std::fabs(rq - fq), dr = std::fabs(rr - fr), ds = std::fabs(rs - fs);
    if (dq > dr && dq > ds) rq = -rr - rs;
    else if (dr > ds) rr = -rq - rs;
    const int q = static_cast<int>(rq);
    const int row = static_cast<int>(rr);
    const int col = q + (row - (row & 1)) / 2;
    return zone.find_hex(col, row);
}

// ---- ViewCamera ---------------------------------------------------------------------------------

void ViewCamera::map_to_screen(float mx, float my, float vp_x, float vp_y, float vp_w, float vp_h,
                               float* out_sx, float* out_sy) const {
    const float ppu = pixels_per_unit();
    if (out_sx) *out_sx = vp_x + vp_w * 0.5f + (mx - center_x) * ppu;
    if (out_sy) *out_sy = vp_y + vp_h * 0.5f + (my - center_y) * ppu;
}

void ViewCamera::screen_to_map(float sx, float sy, float vp_x, float vp_y, float vp_w, float vp_h,
                               float* out_mx, float* out_my) const {
    const float ppu = std::max(1e-4f, pixels_per_unit());
    if (out_mx) *out_mx = center_x + (sx - (vp_x + vp_w * 0.5f)) / ppu;
    if (out_my) *out_my = center_y + (sy - (vp_y + vp_h * 0.5f)) / ppu;
}

void ViewCamera::fit_zone(const ZoneData& zone, float vp_w, float vp_h, float padding) {
    const float zw = std::max(1.f, zone.rect.width);
    const float zh = std::max(1.f, zone.rect.height);
    const float sx = (std::max(1.f, vp_w) * padding) / zw;
    const float sy = (std::max(1.f, vp_h) * padding) / zh;
    fit_scale = std::max(1e-4f, std::min(sx, sy));
    zoom = 1.0f;
    center_x = zone.rect.center_x();
    center_y = zone.rect.center_y();
}

void ViewCamera::clamp_to_zone(const ZoneData& zone) {
    const float min_z = std::min(0.85f, zone.rect.min_scale);
    const float max_z = std::max(4.0f, zone.rect.max_scale * 2.5f);
    zoom = std::clamp(zoom, min_z, max_z);

    const float pad_x = zone.rect.width * 0.35f;
    const float pad_y = zone.rect.height * 0.35f;
    center_x = std::clamp(center_x, zone.rect.left - pad_x, zone.rect.left + zone.rect.width + pad_x);
    center_y = std::clamp(center_y, zone.rect.top - pad_y, zone.rect.top + zone.rect.height + pad_y);
}

void ViewCamera::zoom_at(const ZoneData& zone, float sx, float sy, float vp_x, float vp_y, float vp_w, float vp_h,
                         float factor) {
    float before_x = 0.f, before_y = 0.f;
    screen_to_map(sx, sy, vp_x, vp_y, vp_w, vp_h, &before_x, &before_y);
    zoom *= factor;
    clamp_to_zone(zone);
    float after_x = 0.f, after_y = 0.f;
    screen_to_map(sx, sy, vp_x, vp_y, vp_w, vp_h, &after_x, &after_y);
    center_x += (before_x - after_x);
    center_y += (before_y - after_y);
    clamp_to_zone(zone);
}

void ViewCamera::step_zoom(const ZoneData& zone, int direction) {
    // 3 canonical zoom steps relative to fit_scale.
    const float steps[3] = {1.0f, 1.8f, 3.0f};
    int cur = 0;
    float best_d = std::fabs(zoom - steps[0]);
    for (int i = 1; i < 3; ++i) {
        const float d = std::fabs(zoom - steps[i]);
        if (d < best_d) {
            best_d = d;
            cur = i;
        }
    }
    const int next = std::clamp(cur + (direction > 0 ? 1 : -1), 0, 2);
    zoom = steps[next];
    clamp_to_zone(zone);
}

void ViewCamera::pan_by_screen(const ZoneData& zone, float dx_px, float dy_px) {
    const float ppu = std::max(1e-4f, pixels_per_unit());
    center_x -= dx_px / ppu;
    center_y -= dy_px / ppu;
    clamp_to_zone(zone);
}

}  // namespace nxrt::games::xcxns2::second_screen
