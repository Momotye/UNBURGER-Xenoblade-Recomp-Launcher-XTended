// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade X: the second screen (Phase 4 MVP — interactive Mira map, live telemetry,
// segment/FN site layer, and confirmed Skip Travel).
//
// Zero-asset rule: no game art ships in this source or DLL. Map rects and hex grids are loaded at
// run time from the player's effective common.bdat. Optional swappable background PNGs can be
// placed in [xcx] second_screen_assets_dir (default: <install_root>/second_screen_assets/) as
// `map_<suffix>.png` (e.g. map_1501.png) or `zone_<zone_idx>.png` (e.g. zone_2.png).
#include "xcxns2_second_screen.h"
#include "xcxns2_second_screen_map.h"
#include "xcxns2_second_screen_state.h"
#include "xcxns2_character_data.h"
#include "xcxns2_wilay.h"

#include "nxrt/config.h"
#include "nxrt/log.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace nxrt::games::xcxns2::second_screen {

#ifndef _WIN32

bool start(const Options&) {
    if (config_get_bool("xcx", "second_screen", false))
        NXLOG_W("xcx.screen2", "second_screen = 1 is ignored: the second screen is Windows-only for now");
    return false;
}
void sync() {}
void stop() {}
bool running() { return false; }

#else

namespace {

constexpr const char* kTag = "xcx.screen2";
constexpr wchar_t kClass[] = L"XCXSecondScreen";
constexpr UINT kWakeMsg = WM_APP + 0x51;

// Logical 16:9 canvas sizes (scaled uniformly into the window client area, letterboxed).
constexpr float kCanvasW = 960.f;
constexpr float kCanvasH = 540.f;
constexpr float kWiiUCanvasW = 854.f;
constexpr float kWiiUCanvasH = 480.f;

// Layout rects in logical canvas coordinates (Placeholder / Modern).
constexpr float kHeaderH = 42.f;
constexpr float kVpX = 10.f;
constexpr float kVpY = 50.f;
constexpr float kVpW = 684.f;
constexpr float kVpH = 454.f;
constexpr float kLegendY = 510.f;
constexpr float kPanelX = 704.f;
constexpr float kPanelY = 50.f;
constexpr float kPanelW = kCanvasW - kPanelX - 10.f;
constexpr float kPanelH = kCanvasH - kPanelY - 10.f;

constexpr float kDragThresholdPx = 7.0f;   // Matches CTouchManager SwipeLength (WIIU_GAMEPAD_SPEC §4.1)

struct RectF {
    float x = 0.f, y = 0.f, w = 0.f, h = 0.f;
    bool contains(float px, float py) const { return px >= x && py >= y && px <= x + w && py <= y + h; }
};

enum class ButtonId : int {
    None = 0,
    ZonePrev,
    ZoneNext,
    ModeView,
    ModeSeg,
    ModeFnet,
    CycleMode,
    CycleSkin,
    ToggleSidebar,
    ToggleInfoCard,
    CloseCard,
    ZoomIn,
    ZoomOut,
    FitZone,
    AutoFollow,
    SkipTravel,
    ConfirmTravel,
    CancelTravel,
};

struct UiButton {
    ButtonId id = ButtonId::None;
    RectF r;
    bool enabled = true;
};

struct Config {
    bool enabled = false;
    int monitor = 0;
    bool borderless = false;
    int width = 1280, height = 720;
    int fps = 60;
    bool noactivate = true;
    Skin skin = Skin::Placeholder;
    std::string assets_dir;

    bool same_placement(const Config& o) const {
        return monitor == o.monitor && borderless == o.borderless && width == o.width && height == o.height &&
               fps == o.fps && noactivate == o.noactivate;
    }
};

struct MonitorInfo {
    HMONITOR handle = nullptr;
    RECT rect{};
    RECT work{};
    bool primary = false;
    char name[CCHDEVICENAME] = {};
};

struct State {
    Config cfg;
    Provider provider;
    HWND game_hwnd = nullptr;
    std::string install_root;
    std::string exefs_dir;
    bool configured = false;
    bool user_closed = false;
    CRITICAL_SECTION lock{};
    bool lock_init = false;

    HANDLE thread = nullptr;
    DWORD thread_id = 0;
    HANDLE ready = nullptr;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> alive{false};
    std::atomic<int> active_skin{static_cast<int>(Skin::Placeholder)};

    // Everything below belongs to the second-screen thread.
    Skin rendered_skin = Skin::Placeholder;
    bool wiiu_sidebar_open = true;
    bool wiiu_info_open = false;
    HWND hwnd = nullptr;
    int monitor_number = 0, monitor_count = 0;
    bool com_init = false;
    ID2D1Factory* d2d = nullptr;
    IDWriteFactory* dw = nullptr;
    IWICImagingFactory* wic = nullptr;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1SolidColorBrush* brush = nullptr;
    IDWriteTextFormat* font_title = nullptr;
    IDWriteTextFormat* font_body = nullptr;
    IDWriteTextFormat* font_small = nullptr;
    IDWriteTextFormat* font_glyph = nullptr;
    ID2D1PathGeometry* unit_hex = nullptr;

    // Optional swappable background bitmaps keyed by zone_idx (nullptr = checked & absent).
    std::map<int, ID2D1Bitmap*> zone_bitmaps;
    std::string assets_dir_resolved;

    // Switch 2 DE runtime-decoded .wilay textures from sts.ard (Zero-asset rule: read at run time).
    std::unordered_map<uint64_t, ID2D1Bitmap*> tile_bitmaps;
    ID2D1Bitmap* font_icon_bmp = nullptr;
    bool font_icon_attempted = false;

    // canvas -> client transform
    float scale = 1.f, off_x = 0.f, off_y = 0.f;

    // Map catalog & view state
    MapCatalog catalog;
    bool catalog_attempted = false;
    std::string catalog_error;
    int view_zone_idx = 2;              // Default to Primordia (zone_idx 2, SEG_Terminal1501)
    int last_live_zone_idx = -1;
    MapMode mode = MapMode::Segment;
    ViewCamera cam;
    bool cam_fitted = false;
    int hover_hex = -1;
    int selected_hex = -1;
    bool confirm_travel = false;
    int confirm_skip_id = 0;
    std::vector<UiButton> buttons;

    // Pointer / drag interaction in canvas coordinates
    bool mouse_in = false;
    float mx = 0.f, my = 0.f;
    bool dragging = false;
    bool drag_moved = false;
    float drag_start_x = 0.f, drag_start_y = 0.f;
    float drag_last_x = 0.f, drag_last_y = 0.f;
    double click_t = -10.0;
    float click_x = 0.f, click_y = 0.f;

    // Timing & snapshots
    LARGE_INTEGER freq{}, t0{};
    uint64_t frames = 0;
    double fps = 0.0, draw_ms = 0.0;
    double fps_t = 0.0;
    uint64_t fps_frames = 0;
    double game_fps = 0.0, game_fps_t = 0.0;
    uint64_t game_fps_frames = 0;
    Snapshot snap;
    LiveGameState live;
    std::vector<HexCell> active_hexes;   // BDAT hexes merged with live CSegmentManager/CFnetData state
    uint64_t last_action_seq = 0;
    std::string action_banner;
    double action_banner_t = -10.0;
};

State& g = *new State;

template <class T>
void release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

double now_s() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart - g.t0.QuadPart) / static_cast<double>(g.freq.QuadPart);
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

Skin parse_skin(const std::string& s) {
    if (s == "wiiu" || s == "wii_u" || s == "drc") return Skin::WiiU;
    if (s == "modern" || s == "switch2" || s == "de") return Skin::Modern;
    return Skin::Placeholder;
}

const char* skin_name(Skin s) {
    switch (s) {
        case Skin::WiiU: return "wiiu";
        case Skin::Modern: return "modern";
        default: return "placeholder";
    }
}

Config read_config() {
    Config c;
    c.enabled = config_get_bool("xcx", "second_screen", false);
    c.monitor = static_cast<int>(config_get_int("xcx", "second_screen_monitor", 0));
    const std::string mode = config_get_str("xcx", "second_screen_mode", "windowed");
    c.borderless = mode == "borderless" || mode == "fullscreen";
    c.width = static_cast<int>(std::clamp<int64_t>(config_get_int("xcx", "second_screen_width", 1280), 320, 7680));
    c.height = static_cast<int>(std::clamp<int64_t>(config_get_int("xcx", "second_screen_height", 720), 180, 4320));
    c.fps = static_cast<int>(std::clamp<int64_t>(config_get_int("xcx", "second_screen_fps", 60), 10, 240));
    c.noactivate = config_get_bool("xcx", "second_screen_noactivate", true);
    c.skin = parse_skin(config_get_str("xcx", "second_screen_skin", "placeholder"));
    c.assets_dir = config_get_str("xcx", "second_screen_assets_dir", "");
    return c;
}

BOOL CALLBACK collect_monitor(HMONITOR m, HDC, LPRECT, LPARAM p) {
    auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(p);
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoA(m, &mi)) return TRUE;
    MonitorInfo info;
    info.handle = m;
    info.rect = mi.rcMonitor;
    info.work = mi.rcWork;
    info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    std::snprintf(info.name, sizeof info.name, "%s", mi.szDevice);
    out->push_back(info);
    return TRUE;
}

std::vector<MonitorInfo> monitors() {
    std::vector<MonitorInfo> list;
    EnumDisplayMonitors(nullptr, nullptr, &collect_monitor, reinterpret_cast<LPARAM>(&list));
    std::stable_sort(list.begin(), list.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.rect.left != b.rect.left) return a.rect.left < b.rect.left;
        return a.rect.top < b.rect.top;
    });
    return list;
}

// ---- Map catalog & swappable placeholder asset loader -------------------------------------------

const ZoneData* current_zone() {
    if (!g.catalog.loaded) return nullptr;
    if (const ZoneData* z = g.catalog.find_zone(g.view_zone_idx)) return z;
    return g.catalog.zones.empty() ? nullptr : &g.catalog.zones[0];
}

void ensure_catalog() {
    if (g.catalog_attempted) return;
    g.catalog_attempted = true;
    std::filesystem::path root = g.install_root.empty() ? std::filesystem::current_path() : std::filesystem::path(g.install_root);
    g.assets_dir_resolved = g.cfg.assets_dir.empty() ? (root / "second_screen_assets").string() : g.cfg.assets_dir;
    std::string err;
    if (g.catalog.load_from_bdat(root, &err)) {
        NXLOG_I(kTag, "loaded %s", g.catalog.source_note.c_str());
        if (!g.catalog.find_zone(g.view_zone_idx) && !g.catalog.zones.empty()) {
            g.view_zone_idx = g.catalog.zones[0].zone_idx;
        }
    } else {
        g.catalog_error = err;
        NXLOG_W(kTag, "map tables unavailable (%s); showing placeholder canvas", err.c_str());
    }
    g.cam_fitted = false;
}

void clear_zone_bitmaps() {
    for (auto& kv : g.zone_bitmaps) {
        if (kv.second) kv.second->Release();
    }
    g.zone_bitmaps.clear();
    for (auto& kv : g.tile_bitmaps) {
        if (kv.second) kv.second->Release();
    }
    g.tile_bitmaps.clear();
    release(g.font_icon_bmp);
    g.font_icon_attempted = false;
}

ID2D1Bitmap* try_load_bitmap_file(const std::filesystem::path& path) {
    if (!g.wic || !g.rt) return nullptr;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return nullptr;

    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    ID2D1Bitmap* bmp = nullptr;

    HRESULT hr = g.wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = g.wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr)) {
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f,
                              WICBitmapPaletteTypeCustom);
    }
    if (SUCCEEDED(hr)) hr = g.rt->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
    if (SUCCEEDED(hr) && bmp) {
        NXLOG_I(kTag, "loaded override map image: %s", path.string().c_str());
    }
    release(conv);
    release(frame);
    release(decoder);
    return bmp;
}

ID2D1Bitmap* zone_bitmap(const ZoneData& zone) {
    auto it = g.zone_bitmaps.find(zone.zone_idx);
    if (it != g.zone_bitmaps.end()) return it->second;
    ID2D1Bitmap* bmp = nullptr;
    if (!g.assets_dir_resolved.empty()) {
        const std::filesystem::path dir(g.assets_dir_resolved);
        bmp = try_load_bitmap_file(dir / (std::string("map_") + zone.suffix + ".png"));
        if (!bmp) bmp = try_load_bitmap_file(dir / (std::string("zone_") + std::to_string(zone.zone_idx) + ".png"));
    }
    g.zone_bitmaps[zone.zone_idx] = bmp;
    return bmp;
}

ID2D1Bitmap* create_bitmap_from_wilay(const std::string& romfs_path, bool premultiply_alpha) {
    if (!g.rt) return nullptr;
    const std::filesystem::path root =
        g.install_root.empty() ? std::filesystem::current_path() : std::filesystem::path(g.install_root);
    std::vector<uint8_t> raw;
    DataError derr;
    if (!read_romfs_member(root, romfs_path, &raw, &derr)) return nullptr;

    wilay::DecodedImage img;
    std::string werr;
    if (!wilay::decode_wilay_image(raw, &img, &werr, true) || !img.valid()) return nullptr;

    if (premultiply_alpha) {
        for (size_t i = 0; i < img.bgra.size(); i += 4) {
            const uint32_t a = img.bgra[i + 3];
            if (a < 255) {
                img.bgra[i + 0] = static_cast<uint8_t>((img.bgra[i + 0] * a + 127) / 255);
                img.bgra[i + 1] = static_cast<uint8_t>((img.bgra[i + 1] * a + 127) / 255);
                img.bgra[i + 2] = static_cast<uint8_t>((img.bgra[i + 2] * a + 127) / 255);
            }
        }
    }

    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          premultiply_alpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE));
    ID2D1Bitmap* bmp = nullptr;
    const HRESULT hr = g.rt->CreateBitmap(D2D1::SizeU(img.width, img.height), img.bgra.data(),
                                          img.width * 4u, &props, &bmp);
    return SUCCEEDED(hr) ? bmp : nullptr;
}

ID2D1Bitmap* ensure_font_icon_bmp() {
    if (!g.font_icon_attempted) {
        g.font_icon_attempted = true;
        g.font_icon_bmp = create_bitmap_from_wilay("ui/image/font_icon.wilay", true);
        if (g.font_icon_bmp) {
            NXLOG_I(kTag, "loaded Switch 2 DE font_icon.wilay glyphs");
        }
    }
    return g.font_icon_bmp;
}

void draw_font_icon_cell(int col, int row, float dx, float dy, float dw, float dh, float alpha = 0.92f) {
    ID2D1Bitmap* bmp = ensure_font_icon_bmp();
    if (!bmp) return;
    constexpr float kCellW = 46.f;
    constexpr float kCellH = 50.f;
    const D2D1_RECT_F src = D2D1::RectF(col * kCellW, row * kCellH, (col + 1) * kCellW, (row + 1) * kCellH);
    const D2D1_RECT_F dst = D2D1::RectF(dx, dy, dx + dw, dy + dh);
    g.rt->DrawBitmap(bmp, dst, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, src);
}

struct MapTileSource {
    int map_id = 0;
    const char* prefix = "";
    int cols = 0;
    int rows = 0;
    float tile_size = 256.f;
    float origin_mx = 0.f;
    float origin_my = 0.f;
};

bool map_tile_source_for_zone(const ZoneData& zone, MapTileSource* out) {
    if (zone.zone_idx == 10) {
        *out = MapTileSource{3, "map03", 15, 9, 256.f, 280.f - 1920.f, -94.f - 1152.f};
        return true;
    }
    if (zone.in_nla) {
        *out = MapTileSource{2, "map02", 16, 16, 256.f, -2765.f - 2048.f, 10632.f - 2048.f};
        return true;
    }
    *out = MapTileSource{1, "map01", 16, 16, 256.f, -2048.f, -2048.f};
    return true;
}

bool draw_switch2_map_tiles(const ZoneData& zone, float vp_x, float vp_y, float vp_w, float vp_h) {
    MapTileSource src{};
    if (!map_tile_source_for_zone(zone, &src)) return false;

    float vp_mx0 = 0.f, vp_my0 = 0.f, vp_mx1 = 0.f, vp_my1 = 0.f;
    g.cam.screen_to_map(vp_x, vp_y, vp_x, vp_y, vp_w, vp_h, &vp_mx0, &vp_my0);
    g.cam.screen_to_map(vp_x + vp_w, vp_y + vp_h, vp_x, vp_y, vp_w, vp_h, &vp_mx1, &vp_my1);

    const float vis_mx0 = std::max(vp_mx0, zone.rect.left - src.tile_size * 0.5f);
    const float vis_my0 = std::max(vp_my0, zone.rect.top - src.tile_size * 0.5f);
    const float vis_mx1 = std::min(vp_mx1, zone.rect.left + zone.rect.width + src.tile_size * 0.5f);
    const float vis_my1 = std::min(vp_my1, zone.rect.top + zone.rect.height + src.tile_size * 0.5f);

    const int tx0 = std::clamp(static_cast<int>(std::floor((vis_mx0 - src.origin_mx) / src.tile_size)), 0, src.cols - 1);
    const int tx1 = std::clamp(static_cast<int>(std::floor((vis_mx1 - src.origin_mx) / src.tile_size)), 0, src.cols - 1);
    const int ty0 = std::clamp(static_cast<int>(std::floor((vis_my0 - src.origin_my) / src.tile_size)), 0, src.rows - 1);
    const int ty1 = std::clamp(static_cast<int>(std::floor((vis_my1 - src.origin_my) / src.tile_size)), 0, src.rows - 1);

    int decoded_this_frame = 0;
    bool any_drawn = false;
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            const uint64_t key = (static_cast<uint64_t>(src.map_id) << 16) |
                                 (static_cast<uint64_t>(tx) << 8) | static_cast<uint64_t>(ty);
            ID2D1Bitmap* bmp = nullptr;
            auto it = g.tile_bitmaps.find(key);
            if (it != g.tile_bitmaps.end()) {
                bmp = it->second;
            } else if (decoded_this_frame < 4) {
                char path_buf[64];
                std::snprintf(path_buf, sizeof(path_buf), "ui/image/%s_%02d%02d.wilay", src.prefix, tx, ty);
                bmp = create_bitmap_from_wilay(path_buf, false);
                g.tile_bitmaps[key] = bmp;
                ++decoded_this_frame;
            }
            if (!bmp) continue;

            const float mx0 = src.origin_mx + static_cast<float>(tx) * src.tile_size;
            const float my0 = src.origin_my + static_cast<float>(ty) * src.tile_size;
            const float mx1 = mx0 + src.tile_size;
            const float my1 = my0 + src.tile_size;
            float sx0 = 0.f, sy0 = 0.f, sx1 = 0.f, sy1 = 0.f;
            g.cam.map_to_screen(mx0, my0, vp_x, vp_y, vp_w, vp_h, &sx0, &sy0);
            g.cam.map_to_screen(mx1, my1, vp_x, vp_y, vp_w, vp_h, &sx1, &sy1);
            // Expand by 0.5px to prevent sub-pixel seams between adjacent tiles.
            g.rt->DrawBitmap(bmp, D2D1::RectF(sx0 - 0.5f, sy0 - 0.5f, sx1 + 0.5f, sy1 + 0.5f),
                             0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            any_drawn = true;
        }
    }
    return any_drawn;
}

void cycle_zone(int delta) {
    if (!g.catalog.loaded || g.catalog.zones.empty()) return;
    int idx = 0;
    for (size_t i = 0; i < g.catalog.zones.size(); ++i) {
        if (g.catalog.zones[i].zone_idx == g.view_zone_idx) {
            idx = static_cast<int>(i);
            break;
        }
    }
    const int n = static_cast<int>(g.catalog.zones.size());
    idx = (idx + delta + n) % n;
    g.view_zone_idx = g.catalog.zones[static_cast<size_t>(idx)].zone_idx;
    g.cam_fitted = false;
    g.selected_hex = -1;
    g.hover_hex = -1;
    g.confirm_travel = false;
    g.confirm_skip_id = 0;
    if (g.catalog.zones[static_cast<size_t>(idx)].in_nla && g.mode == MapMode::FrontierNav) {
        g.mode = MapMode::Segment;
    }
}

void rebuild_active_hexes(const ZoneData& zone) {
    g.active_hexes = zone.hexes;
    if (g.live.hexes_zone_idx != zone.zone_idx || g.live.hexes.empty()) return;
    for (const HexLiveState& lh : g.live.hexes) {
        const int idx = zone.find_hex(lh.pos_x, lh.pos_y);
        if (idx < 0 || static_cast<size_t>(idx) >= g.active_hexes.size()) continue;
        HexCell& h = g.active_hexes[static_cast<size_t>(idx)];
        h.has_live = true;
        h.open = lh.open;
        h.completed = lh.completed;
        h.evt_stat = lh.evt_stat;
        h.icon_type = lh.icon_type;
        h.vein_id = lh.vein_id;
        h.skip_travel_id = lh.skip_travel_id;
        h.loc_open_flag = lh.loc_open_flag;
        h.loc_discovered = lh.loc_discovered;
        h.probe_id = lh.probe_id;
    }
}

bool hex_can_skip_travel(const HexCell& h, std::string* out_reason) {
    if (!g.live.mem_ready) {
        if (out_reason) *out_reason = "Not in game";
        return false;
    }
    if (g.live.in_cutscene) {
        if (out_reason) *out_reason = "Cutscene active";
        return false;
    }
    if (g.live.menu_open) {
        if (out_reason) *out_reason = "Close in-game menu";
        return false;
    }
    if (g.live.in_combat) {
        if (out_reason) *out_reason = "Blocked during combat";
        return false;
    }
    if (!h.has_live || h.skip_travel_id == 0) {
        if (out_reason) *out_reason = "No Skip Travel point";
        return false;
    }
    const bool unlocked = (h.seg_type == 1) ? (h.probe_id >= 1 || h.loc_discovered) : h.loc_discovered;
    if (!unlocked) {
        if (out_reason) *out_reason = "Undiscovered / no probe";
        return false;
    }
    if (!g.live.ui_can_skip_travel) {
        if (out_reason) *out_reason = "Skip Travel locked";
        return false;
    }
    return true;
}

// ---- Direct2D resources -------------------------------------------------------------------------

bool create_independent_resources() {
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) g.com_init = true;
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g.d2d);
    if (FAILED(hr)) {
        NXLOG_E(kTag, "D2D1CreateFactory failed (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(&g.dw));
    if (FAILED(hr)) {
        NXLOG_E(kTag, "DWriteCreateFactory failed (0x%08lx)", static_cast<unsigned long>(hr));
        return false;
    }
    // WIC is optional (only needed when user places override map PNGs).
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g.wic));

    auto font = [](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** out) {
        return SUCCEEDED(g.dw->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", out));
    };
    if (!font(L"Segoe UI", 18.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &g.font_title) ||
        !font(L"Consolas", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, &g.font_body) ||
        !font(L"Segoe UI", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, &g.font_small) ||
        !font(L"Segoe UI", 10.f, DWRITE_FONT_WEIGHT_BOLD, &g.font_glyph)) {
        NXLOG_E(kTag, "DirectWrite text formats could not be created");
        return false;
    }
    g.font_glyph->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    g.font_glyph->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    hr = g.d2d->CreatePathGeometry(&g.unit_hex);
    if (SUCCEEDED(hr)) {
        ID2D1GeometrySink* sink = nullptr;
        hr = g.unit_hex->Open(&sink);
        if (SUCCEEDED(hr)) {
            const float r = 0.94f;  // subtle gap between hex cells
            for (int i = 0; i < 6; ++i) {
                const float a = (60.f * static_cast<float>(i) - 30.f) * 3.14159265f / 180.f;
                const D2D1_POINT_2F p = D2D1::Point2F(r * std::cos(a), r * std::sin(a));
                if (i == 0) sink->BeginFigure(p, D2D1_FIGURE_BEGIN_FILLED);
                else sink->AddLine(p);
            }
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            hr = sink->Close();
            sink->Release();
        }
    }
    return SUCCEEDED(hr);
}

void release_device_resources() {
    clear_zone_bitmaps();
    release(g.brush);
    release(g.rt);
}

bool create_device_resources() {
    if (g.rt) return true;
    RECT rc{};
    GetClientRect(g.hwnd, &rc);
    const UINT w = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    const UINT h = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
    const D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
    const D2D1_HWND_RENDER_TARGET_PROPERTIES hp =
        D2D1::HwndRenderTargetProperties(g.hwnd, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
    HRESULT hr = g.d2d->CreateHwndRenderTarget(rp, hp, &g.rt);
    if (FAILED(hr)) return false;
    g.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    g.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    hr = g.rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &g.brush);
    if (FAILED(hr)) {
        release_device_resources();
        return false;
    }
    return true;
}

// ---- Drawing helpers ----------------------------------------------------------------------------

D2D1_COLOR_F rgb(uint32_t c, float a = 1.f) {
    return D2D1::ColorF(static_cast<float>((c >> 16) & 0xff) / 255.f, static_cast<float>((c >> 8) & 0xff) / 255.f,
                        static_cast<float>(c & 0xff) / 255.f, a);
}

void fill_rect(float x, float y, float w, float h, uint32_t color, float a = 1.f) {
    g.brush->SetColor(rgb(color, a));
    g.rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), g.brush);
}

void stroke_rect(float x, float y, float w, float h, uint32_t color, float thickness = 1.f, float a = 1.f) {
    g.brush->SetColor(rgb(color, a));
    g.rt->DrawRectangle(D2D1::RectF(x, y, x + w, y + h), g.brush, thickness);
}

void text(const wchar_t* s, IDWriteTextFormat* f, float x, float y, float w, float h, uint32_t color, float a = 1.f) {
    g.brush->SetColor(rgb(color, a));
    g.rt->DrawText(s, static_cast<UINT32>(std::wcslen(s)), f, D2D1::RectF(x, y, x + w, y + h), g.brush);
}

void text_a(const std::string& s, IDWriteTextFormat* f, float x, float y, float w, float h, uint32_t color, float a = 1.f) {
    const std::wstring ws = widen(s);
    text(ws.c_str(), f, x, y, w, h, color, a);
}

void add_button(ButtonId id, float x, float y, float w, float h, const wchar_t* label,
                bool active, bool enabled, uint32_t active_bg = 0x1e5c8a) {
    const bool hover = enabled && g.mouse_in && RectF{x, y, w, h}.contains(g.mx, g.my);
    const uint32_t bg = !enabled ? 0x111a24 : (active ? active_bg : (hover ? 0x1b344d : 0x132436));
    const uint32_t border = !enabled ? 0x263544 : (active ? 0x70c4ff : (hover ? 0x5ca4d6 : 0x2e4c66));
    const uint32_t fg = !enabled ? 0x506273 : (active ? 0xf0faff : 0xb8d4ea);
    fill_rect(x, y, w, h, bg);
    stroke_rect(x, y, w, h, border, active ? 1.5f : 1.f);
    g.brush->SetColor(rgb(fg));
    g.rt->DrawText(label, static_cast<UINT32>(std::wcslen(label)), g.font_glyph, D2D1::RectF(x, y, x + w, y + h), g.brush);
    g.buttons.push_back(UiButton{id, RectF{x, y, w, h}, enabled});
}

Skin current_skin() {
    return static_cast<Skin>(std::clamp(g.active_skin.load(std::memory_order_relaxed), 0, 2));
}

float active_canvas_w() {
    return current_skin() == Skin::WiiU ? kWiiUCanvasW : kCanvasW;
}

float active_canvas_h() {
    return current_skin() == Skin::WiiU ? kWiiUCanvasH : kCanvasH;
}

RectF active_viewport() {
    if (current_skin() == Skin::WiiU) {
        return RectF{0.f, 40.f, kWiiUCanvasW, kWiiUCanvasH - 40.f};
    }
    return RectF{kVpX, kVpY, kVpW, kVpH};
}

void update_layout() {
    const D2D1_SIZE_F sz = g.rt->GetSize();
    const float cw = active_canvas_w();
    const float ch = active_canvas_h();
    g.scale = std::min(sz.width / cw, sz.height / ch);
    if (g.scale <= 0.f) g.scale = 1.f;
    g.off_x = (sz.width - cw * g.scale) * 0.5f;
    g.off_y = (sz.height - ch * g.scale) * 0.5f;
}

D2D1::Matrix3x2F canvas_xform() {
    return D2D1::Matrix3x2F::Scale(g.scale, g.scale) * D2D1::Matrix3x2F::Translation(g.off_x, g.off_y);
}

uint32_t hex_fill_color(const HexCell& h) {
    if (g.mode == MapMode::FrontierNav) {
        if (h.seg_type == 1 || h.seg_type == 4) {
            if (h.has_live && h.probe_id >= 1) return 0x229977;
            if (h.has_live && h.probe_id == 0) return 0xc99a2e;
            return 0x6b5624;
        }
        return 0x13202e;
    }
    if (!h.has_live) {
        // Static BDAT preview (title screen / offline)
        if (h.seg_type == 1) return 0xb38a28;
        if (h.seg_type == 2) return 0x1f5378;
        if (h.seg_type == 3) return 0x456280;
        if (h.seg_type == 4) return 0x2c8070;
        return 0x1a2836;
    }
    if (h.seg_type == 1) return (h.probe_id >= 1) ? 0xd9a830 : (h.probe_id == 0 ? 0x997728 : 0x3f3622);
    if (h.seg_type == 2) {
        if (h.completed) return 0x2a8f63;
        if (h.open) return 0x24628f;
        return 0x192533;
    }
    if (h.seg_type == 3) return 0x4a6b8c;
    if (h.seg_type == 4) return 0x2d8a78;
    return h.loc_discovered ? 0x2e5873 : 0x172330;
}

const wchar_t* hex_glyph(const HexCell& h) {
    if (h.seg_type == 1) return (h.has_live && h.probe_id >= 1) ? L"P" : L"FN";
    if (h.seg_type == 4) return L"H";
    if (h.seg_type == 3) return L"B";
    if (h.seg_type == 2) {
        if (h.completed) return L"\u2713";
        if (h.has_live && !h.open) return L"";
        if (h.icon_type == 4) return L"T";
        if (h.icon_type == 2) return L"A";
        return L"M";
    }
    if (h.loc_discovered || h.skip_travel_id != 0) return L"L";
    return L"";
}

void draw_map_viewport(const ZoneData* zone, const D2D1::Matrix3x2F& base, double t,
                       const RectF& vp = RectF{kVpX, kVpY, kVpW, kVpH}, bool draw_default_rail = true) {
    const float vp_x = vp.x, vp_y = vp.y, vp_w = vp.w, vp_h = vp.h;
    fill_rect(vp_x, vp_y, vp_w, vp_h, current_skin() == Skin::WiiU ? 0x050e17 : 0x071019);
    if (current_skin() != Skin::WiiU) {
        stroke_rect(vp_x, vp_y, vp_w, vp_h, current_skin() == Skin::Modern ? 0x315470 : 0x25425c, 1.f);
    }

    if (!zone) {
        text(L"No common.bdat map tables loaded", g.font_title, vp_x + 24, vp_y + vp_h * 0.4f, vp_w - 48, 30, 0x8fa8bf);
        text_a(g.catalog_error.empty() ? "Waiting for romfs/sts.ard or mods/UNBURGER" : g.catalog_error,
               g.font_body, vp_x + 24, vp_y + vp_h * 0.4f + 36, vp_w - 48, 40, 0x5c768e);
        return;
    }

    if (!g.cam_fitted) {
        g.cam.fit_zone(*zone, vp_w, vp_h, 0.90f);
        g.cam_fitted = true;
    }

    // Auto-follow player when player is in the currently viewed zone.
    if (g.cam.auto_follow && g.live.have_player && g.live.zone_idx == zone->zone_idx) {
        float pmx = 0.f, pmy = 0.f;
        world_to_map(*zone, g.live.player_x, g.live.player_z, &pmx, &pmy);
        g.cam.center_x = pmx;
        g.cam.center_y = pmy;
        g.cam.clamp_to_zone(*zone);
    }

    g.rt->PushAxisAlignedClip(D2D1::RectF(vp_x, vp_y, vp_x + vp_w, vp_y + vp_h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // Optional swappable map PNG overlay drawn inside zone.rect.
    float rx0 = 0.f, ry0 = 0.f, rx1 = 0.f, ry1 = 0.f;
    g.cam.map_to_screen(zone->rect.left, zone->rect.top, vp_x, vp_y, vp_w, vp_h, &rx0, &ry0);
    g.cam.map_to_screen(zone->rect.left + zone->rect.width, zone->rect.top + zone->rect.height,
                        vp_x, vp_y, vp_w, vp_h, &rx1, &ry1);

    ID2D1Bitmap* bg_bmp = zone_bitmap(*zone);
    bool drew_switch2_tiles = false;
    if (bg_bmp) {
        g.rt->DrawBitmap(bg_bmp, D2D1::RectF(rx0, ry0, rx1, ry1), 0.92f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else if (current_skin() == Skin::Modern) {
        fill_rect(rx0, ry0, rx1 - rx0, ry1 - ry0, 0x07121c, 0.96f);
        drew_switch2_tiles = draw_switch2_map_tiles(*zone, vp_x, vp_y, vp_w, vp_h);
        if (!drew_switch2_tiles) {
            const float grid_step = std::max(100.f, zone->rect.width / 8.f);
            g.brush->SetColor(rgb(0x1b364f, 0.55f));
            for (float gx = zone->rect.left; gx <= zone->rect.left + zone->rect.width + 0.1f; gx += grid_step) {
                float sx = 0.f, sy = 0.f;
                g.cam.map_to_screen(gx, zone->rect.top, vp_x, vp_y, vp_w, vp_h, &sx, &sy);
                g.rt->DrawLine(D2D1::Point2F(sx, ry0), D2D1::Point2F(sx, ry1), g.brush, 0.8f);
            }
            for (float gy = zone->rect.top; gy <= zone->rect.top + zone->rect.height + 0.1f; gy += grid_step) {
                float sx = 0.f, sy = 0.f;
                g.cam.map_to_screen(zone->rect.left, gy, vp_x, vp_y, vp_w, vp_h, &sx, &sy);
                g.rt->DrawLine(D2D1::Point2F(rx0, sy), D2D1::Point2F(rx1, sy), g.brush, 0.8f);
            }
        }
    } else {
        // Procedural radar terrain backdrop (zero game assets).
        fill_rect(rx0, ry0, rx1 - rx0, ry1 - ry0, 0x0b1824, 0.95f);
        const float grid_step = std::max(100.f, zone->rect.width / 8.f);
        g.brush->SetColor(rgb(0x1b364f, 0.55f));
        for (float gx = zone->rect.left; gx <= zone->rect.left + zone->rect.width + 0.1f; gx += grid_step) {
            float sx = 0.f, sy = 0.f;
            g.cam.map_to_screen(gx, zone->rect.top, vp_x, vp_y, vp_w, vp_h, &sx, &sy);
            g.rt->DrawLine(D2D1::Point2F(sx, ry0), D2D1::Point2F(sx, ry1), g.brush, 0.8f);
        }
        for (float gy = zone->rect.top; gy <= zone->rect.top + zone->rect.height + 0.1f; gy += grid_step) {
            float sx = 0.f, sy = 0.f;
            g.cam.map_to_screen(zone->rect.left, gy, vp_x, vp_y, vp_w, vp_h, &sx, &sy);
            g.rt->DrawLine(D2D1::Point2F(rx0, sy), D2D1::Point2F(rx1, sy), g.brush, 0.8f);
        }
    }
    stroke_rect(rx0, ry0, rx1 - rx0, ry1 - ry0, 0x3b6c94, 1.2f, 0.85f);

    // Draw hex cells.
    const float ppu = g.cam.pixels_per_unit();
    const float hex_px_r = zone->grid.radius * ppu;
    for (size_t i = 0; i < g.active_hexes.size(); ++i) {
        const HexCell& h = g.active_hexes[i];
        float hmx = 0.f, hmy = 0.f;
        hex_center_map(zone->grid, h.pos_x, h.pos_y, &hmx, &hmy);
        float sx = 0.f, sy = 0.f;
        g.cam.map_to_screen(hmx, hmy, vp_x, vp_y, vp_w, vp_h, &sx, &sy);
        if (sx + hex_px_r < vp_x || sx - hex_px_r > vp_x + vp_w || sy + hex_px_r < vp_y || sy - hex_px_r > vp_y + vp_h) {
            continue;
        }
        const bool is_hover = (static_cast<int>(i) == g.hover_hex);
        const bool is_sel = (static_cast<int>(i) == g.selected_hex);
        const float fill_alpha = (g.mode == MapMode::ViewMap) ? (is_sel || is_hover ? 0.55f : 0.16f) : (is_hover ? 0.95f : 0.78f);

        g.rt->SetTransform(D2D1::Matrix3x2F::Scale(hex_px_r, hex_px_r) * D2D1::Matrix3x2F::Translation(sx, sy) * base);
        g.brush->SetColor(rgb(hex_fill_color(h), fill_alpha));
        g.rt->FillGeometry(g.unit_hex, g.brush);

        if (is_sel) {
            g.brush->SetColor(rgb(0xffffff, 1.f));
            g.rt->DrawGeometry(g.unit_hex, g.brush, 2.4f / std::max(1.f, hex_px_r));
        } else if (is_hover) {
            g.brush->SetColor(rgb(0x9ee0ff, 0.95f));
            g.rt->DrawGeometry(g.unit_hex, g.brush, 1.8f / std::max(1.f, hex_px_r));
        } else if (g.mode != MapMode::ViewMap) {
            g.brush->SetColor(rgb(0x4f7596, 0.45f));
            g.rt->DrawGeometry(g.unit_hex, g.brush, 0.9f / std::max(1.f, hex_px_r));
        }

        // Fast-travel ring on discovered landmarks / probed FN sites.
        g.rt->SetTransform(base);
        const bool ft_ready = h.has_live && h.skip_travel_id != 0 &&
                              ((h.seg_type == 1) ? (h.probe_id >= 1 || h.loc_discovered) : h.loc_discovered);
        if (ft_ready && hex_px_r >= 7.f) {
            g.brush->SetColor(rgb(current_skin() == Skin::WiiU ? 0xffa833 : 0x66e3ff, 0.92f));
            g.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), hex_px_r * 0.56f, hex_px_r * 0.56f), g.brush, 1.3f);
        }

        if (hex_px_r >= 11.f) {
            const wchar_t* glyph = hex_glyph(h);
            if (glyph && *glyph) {
                g.brush->SetColor(rgb(h.completed ? 0xd9ffe8 : 0xf2f8ff, 0.92f));
                g.rt->DrawText(glyph, static_cast<UINT32>(std::wcslen(glyph)), g.font_glyph,
                               D2D1::RectF(sx - hex_px_r * 0.7f, sy - 9.f, sx + hex_px_r * 0.7f, sy + 9.f), g.brush);
            }
        }
    }

    // Live player marker + camera view cone (when player is inside viewed zone).
    if (g.live.have_player && g.live.zone_idx == zone->zone_idx) {
        float pmx = 0.f, pmy = 0.f, psx = 0.f, psy = 0.f;
        world_to_map(*zone, g.live.player_x, g.live.player_z, &pmx, &pmy);
        g.cam.map_to_screen(pmx, pmy, vp_x, vp_y, vp_w, vp_h, &psx, &psy);

        if (g.live.have_camera_yaw) {
            const float rad = g.live.camera_yaw_deg * 3.14159265f / 180.f;
            const float spread = 0.45f;
            const float len = 34.f;
            const D2D1_POINT_2F p0 = D2D1::Point2F(psx, psy);
            // Verified in-game: (-sin, -cos) matches both left/right and up/down for cone and chevron.
            const D2D1_POINT_2F p1 = D2D1::Point2F(psx - std::sin(rad - spread) * len, psy - std::cos(rad - spread) * len);
            const D2D1_POINT_2F p2 = D2D1::Point2F(psx - std::sin(rad + spread) * len, psy - std::cos(rad + spread) * len);
            ID2D1PathGeometry* cone = nullptr;
            if (SUCCEEDED(g.d2d->CreatePathGeometry(&cone))) {
                ID2D1GeometrySink* sk = nullptr;
                if (SUCCEEDED(cone->Open(&sk))) {
                    sk->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
                    sk->AddLine(p1);
                    sk->AddLine(p2);
                    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sk->Close();
                    sk->Release();
                }
                g.brush->SetColor(rgb(0x63d5ff, 0.22f));
                g.rt->FillGeometry(cone, g.brush);
                cone->Release();
            }
        }

        const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(t * 4.5));
        const uint32_t pcol = g.live.in_skell ? 0xffbb33 : 0x45e3ff;
        g.brush->SetColor(rgb(pcol, 0.35f + 0.45f * pulse));
        g.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(psx, psy), 9.f + 5.f * pulse, 9.f + 5.f * pulse), g.brush, 1.5f);

        // Directional facing chevron (flipped 180 deg relative to vision cone's (-sin, -cos)).
        const float yr = g.live.player_yaw_rad;
        const float fx = std::sin(yr), fy = std::cos(yr);
        const float lx = fy, ly = -fx;
        ID2D1PathGeometry* arrow = nullptr;
        if (SUCCEEDED(g.d2d->CreatePathGeometry(&arrow))) {
            ID2D1GeometrySink* sk = nullptr;
            if (SUCCEEDED(arrow->Open(&sk))) {
                sk->BeginFigure(D2D1::Point2F(psx + fx * 10.f, psy + fy * 10.f), D2D1_FIGURE_BEGIN_FILLED);
                sk->AddLine(D2D1::Point2F(psx - fx * 6.f + lx * 6.f, psy - fy * 6.f + ly * 6.f));
                sk->AddLine(D2D1::Point2F(psx - fx * 3.f, psy - fy * 3.f));
                sk->AddLine(D2D1::Point2F(psx - fx * 6.f - lx * 6.f, psy - fy * 6.f - ly * 6.f));
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                sk->Release();
            }
            g.brush->SetColor(rgb(pcol, 1.f));
            g.rt->FillGeometry(arrow, g.brush);
            g.brush->SetColor(rgb(0x051018, 1.f));
            g.rt->DrawGeometry(arrow, g.brush, 1.f);
            arrow->Release();
        }
    }

    // Subtle placeholder badge if no override map image is present.
    if (!bg_bmp && current_skin() == Skin::Placeholder) {
        text(L"procedural placeholder map (override PNG supported)", g.font_small, vp_x + 8, vp_y + 6, 330, 18, 0x62809c, 0.78f);
    }

    // Click ripple feedback.
    const double since_click = t - g.click_t;
    if (since_click >= 0.0 && since_click < 0.45 && vp.contains(g.click_x, g.click_y)) {
        const float k = static_cast<float>(since_click / 0.45);
        g.brush->SetColor(rgb(0xffffff, 0.8f * (1.f - k)));
        g.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(g.click_x, g.click_y), 4 + 22 * k, 4 + 22 * k), g.brush, 1.6f);
    }

    g.rt->PopAxisAlignedClip();

    if (draw_default_rail) {
        const float by = vp_y + vp_h - 32.f;
        add_button(ButtonId::ZoomIn, vp_x + 8, by, 30, 24, L"+", false, true);
        add_button(ButtonId::ZoomOut, vp_x + 42, by, 30, 24, L"-", false, true);
        add_button(ButtonId::FitZone, vp_x + 76, by, 40, 24, L"FIT", false, true);
        add_button(ButtonId::AutoFollow, vp_x + 120, by, 54, 24, L"AUTO", g.cam.auto_follow, true, 0x1c6e5a);
    }
}

void draw_inspector(const ZoneData* zone, double t) {
    fill_rect(kPanelX, kPanelY, kPanelW, kPanelH, 0x0e1c2b);
    stroke_rect(kPanelX, kPanelY, kPanelW, kPanelH, 0x243f57, 1.f);

    float x = kPanelX + 10.f;
    float w = kPanelW - 20.f;
    float y = kPanelY + 8.f;
    wchar_t buf[160];
    auto line = [&](const wchar_t* s, uint32_t col = 0xcce0f0, float dy = 16.5f) {
        text(s, g.font_body, x, y, w, 17, col);
        y += dy;
    };

    // SYSTEM
    line(L"SYSTEM", 0x79aacf, 15.f);
    std::swprintf(buf, 160, L"scr %4.1f fps %4.1f ms", g.fps, g.draw_ms);
    line(buf);
    std::swprintf(buf, 160, L"gam %4.1f fps  m%d/%d", g.game_fps, g.monitor_number, g.monitor_count);
    line(buf);

    y += 5.f;
    fill_rect(x, y, w, 1.f, 0x20374d);
    y += 6.f;

    // TELEMETRY
    line(L"TELEMETRY", 0x79aacf, 15.f);
    if (g.live.mem_ready) {
        std::swprintf(buf, 160, L"lvl %hs  zone %d", g.live.level_id, g.live.zone_idx);
        line(buf);
        if (g.live.have_player) {
            std::swprintf(buf, 160, L"pos %.0f %.0f %.0f", g.live.player_x, g.live.player_y, g.live.player_z);
            line(buf);
            std::swprintf(buf, 160, L"rig %ls  yaw %.0f\u00b0",
                          g.live.in_skell ? L"Skell" : L"Foot", g.live.player_yaw_rad * 57.29578f);
            line(buf, g.live.in_skell ? 0xffcc66 : 0xcce0f0);
        } else {
            line(L"pos (loading...)", 0x8fa6b8);
        }
        std::swprintf(buf, 160, L"cr  %u", g.live.credits);
        line(buf);
        std::swprintf(buf, 160, L"mir %u / %u", g.live.miranium, g.live.storage_cap);
        line(buf);
        std::swprintf(buf, 160, L"+%uM  +%uR  %up", g.live.miranium_per_tick, g.live.revenue_per_tick,
                      static_cast<unsigned>(g.live.installed_probes));
        line(buf, 0x8de0b4);
    } else if (!g.live.build_verified) {
        line(L"build ID mismatch", 0xc28a59);
    } else {
        line(L"standby (title/boot)", 0x8fa6b8);
    }

    y += 5.f;
    fill_rect(x, y, w, 1.f, 0x20374d);
    y += 6.f;

    // SELECTED HEX
    line(L"SEGMENT", 0x79aacf, 15.f);
    if (zone && g.selected_hex >= 0 && static_cast<size_t>(g.selected_hex) < g.active_hexes.size()) {
        const HexCell& h = g.active_hexes[static_cast<size_t>(g.selected_hex)];
        const wchar_t* type_name = (h.seg_type == 1) ? L"FN Site" :
                                   (h.seg_type == 2) ? L"Recon" :
                                   (h.seg_type == 3) ? L"Barracks" :
                                   (h.seg_type == 4) ? L"NLA Hub" : L"Landmark";
        std::swprintf(buf, 160, L"(%d, %d)  %ls", static_cast<int>(h.pos_x), static_cast<int>(h.pos_y), type_name);
        line(buf, 0xf0f8ff);
        std::swprintf(buf, 160, L"id %u  lv %u  loc %u", h.seg_id, h.val_lv, h.field_loc_id);
        line(buf);
        if (h.has_live) {
            std::swprintf(buf, 160, L"open %ls  clr %ls", h.open ? L"yes" : L"no", h.completed ? L"DONE" : L"-");
            line(buf, h.completed ? 0x6ce8a0 : 0xcce0f0);
            if (h.seg_type == 1 || h.seg_type == 4) {
                std::swprintf(buf, 160, L"vein %u  probe %d", h.vein_id, static_cast<int>(h.probe_id));
                line(buf);
            }
            if (h.skip_travel_id != 0) {
                std::swprintf(buf, 160, L"skip_id %u", h.skip_travel_id);
                line(buf, 0x7cdfff);
            }
        } else {
            line(L"live flags pending", 0x8fa6b8);
        }

        // Fast Travel button + confirmation
        std::string reason;
        const bool can_ft = hex_can_skip_travel(h, &reason);
        y += 8.f;
        if (g.confirm_travel && g.confirm_skip_id == h.skip_travel_id && can_ft) {
            add_button(ButtonId::ConfirmTravel, x, y, (w - 6) * 0.52f, 28, L"CONFIRM", true, true, 0x1d7a4f);
            add_button(ButtonId::CancelTravel, x + (w - 6) * 0.52f + 6, y, (w - 6) * 0.48f, 28, L"CANCEL", false, true);
            y += 33.f;
        } else {
            add_button(ButtonId::SkipTravel, x, y, w, 28, L"SKIP TRAVEL", false, can_ft);
            y += 33.f;
            if (!can_ft && !reason.empty()) {
                text_a(reason, g.font_small, x, y, w, 16, 0xb89660);
                y += 16.f;
            }
        }
    } else {
        line(L"Click a hex to inspect", 0x8fa6b8);
        line(L"Drag to pan, wheel zoom", 0x5f7b94);
    }

    // Action feedback banner at bottom of inspector.
    if (!g.action_banner.empty() && (t - g.action_banner_t) < 6.0) {
        fill_rect(x, kPanelY + kPanelH - 42, w, 20, 0x153147);
        text_a(g.action_banner, g.font_small, x + 5, kPanelY + kPanelH - 40, w - 10, 18, 0xa8e6ff);
    }
    text(L"Close leaves game running.", g.font_small, x, kPanelY + kPanelH - 19, w, 16, 0x567087);
}

void draw_standby_screen(double t, bool in_game_locked) {
    const float cw = active_canvas_w();
    const float ch = active_canvas_h();
    // Faithful Wii U DRCBG standby screen shown on title/boot, during cutscenes, and whenever
    // FrontierNav has not yet been unlocked in the loaded save (fnet_unlock_stage == 0).
    fill_rect(0, 0, cw, ch, 0x060f18);

    // Subtle geometric scan grid backdrop (zero game assets).
    g.brush->SetColor(rgb(0x132b40, 0.42f));
    for (float gx = 0; gx <= cw; gx += 48.f) {
        g.rt->DrawLine(D2D1::Point2F(gx, 0.f), D2D1::Point2F(gx, ch), g.brush, 0.8f);
    }
    for (float gy = 0; gy <= ch; gy += 48.f) {
        g.rt->DrawLine(D2D1::Point2F(0.f, gy), D2D1::Point2F(cw, gy), g.brush, 0.8f);
    }

    // Centered minimal emblem & pulse ring (placeholder for DRCBG artwork).
    const float cx = cw * 0.5f;
    const float cy = ch * 0.46f;
    const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(t * 1.8));
    g.brush->SetColor(rgb(0x2d8bc9, 0.25f + 0.35f * pulse));
    g.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 68.f + 10.f * pulse, 68.f + 10.f * pulse), g.brush, 1.5f);
    g.brush->SetColor(rgb(0x3ea6e8, 0.55f));
    g.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 52.f, 52.f), g.brush, 2.0f);

    // Diamond reticle inside the ring.
    ID2D1PathGeometry* diamond = nullptr;
    if (SUCCEEDED(g.d2d->CreatePathGeometry(&diamond))) {
        ID2D1GeometrySink* sk = nullptr;
        if (SUCCEEDED(diamond->Open(&sk))) {
            sk->BeginFigure(D2D1::Point2F(cx, cy - 28.f), D2D1_FIGURE_BEGIN_FILLED);
            sk->AddLine(D2D1::Point2F(cx + 28.f, cy));
            sk->AddLine(D2D1::Point2F(cx, cy + 28.f));
            sk->AddLine(D2D1::Point2F(cx - 28.f, cy));
            sk->EndFigure(D2D1_FIGURE_END_CLOSED);
            sk->Close();
            sk->Release();
        }
        g.brush->SetColor(rgb(0x143b59, 0.75f));
        g.rt->FillGeometry(diamond, g.brush);
        g.brush->SetColor(rgb(0x66c9ff, 0.85f));
        g.rt->DrawGeometry(diamond, g.brush, 1.8f);
        diamond->Release();
    }

    g.brush->SetColor(rgb(0xdaf0ff, 0.92f));
    g.font_title->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    g.rt->DrawText(L"FRONTIERNAV", 11, g.font_title, D2D1::RectF(cx - 160.f, cy + 84.f, cx + 160.f, cy + 114.f),
                   g.brush);
    g.font_title->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    const wchar_t* sub = in_game_locked ? L"FrontierNav Offline" : L"Standby";
    g.brush->SetColor(rgb(0x7ca6c9, 0.82f));
    g.font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    g.rt->DrawText(sub, static_cast<UINT32>(std::wcslen(sub)), g.font_small,
                   D2D1::RectF(cx - 180.f, cy + 114.f, cx + 180.f, cy + 136.f), g.brush);
    g.font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
}

// ---- Wii U Faithful Skin (854x480 native DRC coordinate canvas) --------------------------------

void draw_wiiu_rail_btn(ButtonId id, float x, float y, float w, float h, const wchar_t* label,
                        bool active = false, bool enabled = true, uint32_t accent = 0xff9b28) {
    const bool hover = enabled && g.mouse_in && RectF{x, y, w, h}.contains(g.mx, g.my);
    const uint32_t bg = !enabled ? 0x0e1822 : (active ? 0x263a4d : (hover ? 0x1e3346 : 0x102030));
    const uint32_t border = !enabled ? 0x2a3b4c : (active ? accent : (hover ? 0x80c8ff : 0x456985));
    const uint32_t fg = !enabled ? 0x566a7c : (active ? accent : 0xe8f6ff);
    fill_rect(x, y, w, h, bg, 0.90f);
    stroke_rect(x, y, w, h, border, active ? 1.8f : 1.2f, 0.95f);
    g.brush->SetColor(rgb(fg));
    g.rt->DrawText(label, static_cast<UINT32>(std::wcslen(label)), g.font_glyph, D2D1::RectF(x, y, x + w, y + h), g.brush);
    g.buttons.push_back(UiButton{id, RectF{x, y, w, h}, enabled});
}

void draw_wiiu_detail_card(const ZoneData* zone, double t) {
    const float cw = 264.f, ch = 196.f;
    const float cx = (kWiiUCanvasW - cw) * 0.5f;
    const float cy = kWiiUCanvasH - ch - 18.f;
    fill_rect(cx, cy, cw, ch, 0x0c1b29, 0.95f);
    stroke_rect(cx, cy, cw, ch, 0x528db5, 1.6f);
    fill_rect(cx, cy, cw, 24.f, 0x16324a);
    text(L"SEGMENT / FN INFO", g.font_small, cx + 10.f, cy + 4.f, cw - 50.f, 18.f, 0xffd27a);
    add_button(ButtonId::CloseCard, cx + cw - 28.f, cy + 3.f, 22.f, 18.f, L"X", false, true);

    float x = cx + 12.f, y = cy + 32.f, w = cw - 24.f;
    wchar_t buf[160];
    if (zone && g.selected_hex >= 0 && static_cast<size_t>(g.selected_hex) < g.active_hexes.size()) {
        const HexCell& h = g.active_hexes[static_cast<size_t>(g.selected_hex)];
        const wchar_t* tn = (h.seg_type == 1) ? L"FN Site" :
                            (h.seg_type == 2) ? L"Recon" :
                            (h.seg_type == 3) ? L"Barracks" :
                            (h.seg_type == 4) ? L"NLA Hub" : L"Landmark";
        std::swprintf(buf, 160, L"(%d, %d)  %ls   id %u  lv %u", static_cast<int>(h.pos_x), static_cast<int>(h.pos_y), tn, h.seg_id, h.val_lv);
        text(buf, g.font_body, x, y, w, 18.f, 0xf2f8ff); y += 20.f;
        if (h.has_live) {
            std::swprintf(buf, 160, L"open %ls   status %ls", h.open ? L"yes" : L"no", h.completed ? L"COMPLETE" : L"active");
            text(buf, g.font_body, x, y, w, 18.f, h.completed ? 0x6ce8a0 : 0xcce0f0); y += 18.f;
            if (h.seg_type == 1 || h.seg_type == 4) {
                std::swprintf(buf, 160, L"vein %u   probe %d", h.vein_id, static_cast<int>(h.probe_id));
                text(buf, g.font_body, x, y, w, 18.f, 0xffd27a); y += 18.f;
            }
        }
        std::string reason;
        const bool can_ft = hex_can_skip_travel(h, &reason);
        y += 8.f;
        if (g.confirm_travel && g.confirm_skip_id == h.skip_travel_id && can_ft) {
            add_button(ButtonId::ConfirmTravel, x, y, (w - 6) * 0.52f, 28, L"CONFIRM", true, true, 0x1d7a4f);
            add_button(ButtonId::CancelTravel, x + (w - 6) * 0.52f + 6, y, (w - 6) * 0.48f, 28, L"CANCEL", false, true);
        } else {
            add_button(ButtonId::SkipTravel, x, y, w, 28, L"SKIP TRAVEL", false, can_ft, 0xb86d1a);
            if (!can_ft && !reason.empty()) {
                text_a(reason, g.font_small, x, y + 32.f, w, 16.f, 0xb89660);
            }
        }
    } else {
        std::swprintf(buf, 160, L"CR %u   MIR %u / %u", g.live.credits, g.live.miranium, g.live.storage_cap);
        text(buf, g.font_body, x, y, w, 18.f, 0xf2f8ff); y += 20.f;
        std::swprintf(buf, 160, L"YIELD +%uM  +%uR   %u probes", g.live.miranium_per_tick, g.live.revenue_per_tick,
                      static_cast<unsigned>(g.live.installed_probes));
        text(buf, g.font_body, x, y, w, 18.f, 0x8de0b4); y += 22.f;
        std::swprintf(buf, 160, L"pos %.0f, %.0f, %.0f   %ls", g.live.player_x, g.live.player_y, g.live.player_z,
                      g.live.in_skell ? L"Skell" : L"Foot");
        text(buf, g.font_small, x, y, w, 18.f, 0x9fc2db); y += 20.f;
        text(L"Tap a hex to inspect or Skip Travel.", g.font_small, x, y, w, 18.f, 0x6f92ad);
    }
    if (!g.action_banner.empty() && (t - g.action_banner_t) < 6.0) {
        fill_rect(x, cy + ch - 26.f, w, 18.f, 0x16344d);
        text_a(g.action_banner, g.font_small, x + 4.f, cy + ch - 25.f, w - 8.f, 16.f, 0xa8e6ff);
    }
}

void draw_frame_wiiu(const ZoneData* zone, const D2D1::Matrix3x2F& base, double t) {
    // Full-bleed 854x480 DRC viewport below the 40px DRCInfo bar.
    const RectF vp = active_viewport();
    fill_rect(0, 0, kWiiUCanvasW, kWiiUCanvasH, 0x050e17);
    draw_map_viewport(zone, base, t, vp, false);

    // Classic DRCInfo top bar (0..40 px)
    fill_rect(0, 0, kWiiUCanvasW, 40.f, 0x0d2134, 0.94f);
    fill_rect(0, 39.f, kWiiUCanvasW, 1.5f, 0x3f7ca6, 0.9f);
    const wchar_t* mode_title = (g.mode == MapMode::FrontierNav) ? L"FRONTIERNAV" :
                                (g.mode == MapMode::Segment) ? L"SEGMENT RECON" : L"VIEW MAP";
    text(mode_title, g.font_title, 14, 7, 180, 26, 0xffd27a);

    if (zone) {
        wchar_t zbuf[96];
        std::swprintf(zbuf, 96, L"%hs", zone->label);
        text(zbuf, g.font_body, 198, 11, 160, 22, 0xe8f6ff);
    }
    wchar_t fbuf[128];
    if (g.mode == MapMode::FrontierNav) {
        std::swprintf(fbuf, 128, L"MIR %u/%u (+%u)   REV +%u   CR %u",
                      g.live.miranium, g.live.storage_cap, g.live.miranium_per_tick,
                      g.live.revenue_per_tick, g.live.credits);
    } else {
        std::swprintf(fbuf, 128, L"CR %u   MIR %u/%u   %.0f fps", g.live.credits, g.live.miranium, g.live.storage_cap, g.fps);
    }
    text(fbuf, g.font_small, 376, 12, 340, 20, 0xa8d4f0);

    // Quick skin pill in top-right of DRCInfo bar
    add_button(ButtonId::CycleSkin, kWiiUCanvasW - 108.f, 8.f, 96.f, 24.f, L"SKIN: WII U", true, true, 0x35536e);

    // Exact 854x480 Left Rail from drc_touchbutton_01.bmn (center-origin x=-413 -> 14px, 70px vertical pitch)
    constexpr float kRailBtnW = 58.f;
    constexpr float kRailBtnH = 54.f;
    constexpr float kLeftX = 14.f;
    draw_wiiu_rail_btn(ButtonId::ZoneNext,   kLeftX,  63.f, kRailBtnW, kRailBtnH, L"MAP",  false, g.catalog.loaded);
    draw_wiiu_rail_btn(ButtonId::ZoomIn,     kLeftX, 133.f, kRailBtnW, kRailBtnH, L"+",    false, true);
    draw_wiiu_rail_btn(ButtonId::ZoomOut,    kLeftX, 203.f, kRailBtnW, kRailBtnH, L"-",    false, true);
    draw_wiiu_rail_btn(ButtonId::AutoFollow, kLeftX, 273.f, kRailBtnW, kRailBtnH, L"POS",  g.cam.auto_follow, true, 0x45d8ff);

    // Exact 854x480 Right Rail from drc_touchbutton_01/00/02.bmn (center-origin x=+333..334 -> 760..761px, 70px pitch)
    constexpr float kRightX = 760.f;
    const bool seg_ok = g.live.fnet_unlock_stage >= 2;
    draw_wiiu_rail_btn(ButtonId::CycleMode, kRightX + 1.f, 63.f, kRailBtnW, kRailBtnH, L"MODE", seg_ok, seg_ok, 0xffaa33);
    if (g.wiiu_sidebar_open) {
        draw_wiiu_rail_btn(ButtonId::ToggleInfoCard, kRightX, 172.f, kRailBtnW, kRailBtnH, L"INFO", g.wiiu_info_open, true, 0x66e0ff);
    }
    draw_wiiu_rail_btn(ButtonId::ToggleSidebar, kRightX, 240.f, kRailBtnW, kRailBtnH, g.wiiu_sidebar_open ? L">>" : L"<<", false, true);
    if (g.wiiu_sidebar_open) {
        draw_wiiu_rail_btn(ButtonId::CycleSkin, kRightX, 312.f, kRailBtnW, kRailBtnH, L"SCR", false, true);
        draw_wiiu_rail_btn(ButtonId::FitZone,   kRightX, 382.f, kRailBtnW, kRailBtnH, L"FIT", false, true);
    }

    // Pop-up DRCSegmentWindow-style card when toggled or hex selected
    if (g.wiiu_info_open || g.selected_hex >= 0) {
        draw_wiiu_detail_card(zone, t);
    }
}

void draw_frame_modern(const ZoneData* zone, const D2D1::Matrix3x2F& base, double t) {
    // Switch 2 DE modern layout on 960x540 canvas (uses runtime-decoded Switch 2 map tiles & glyphs)
    fill_rect(0, 0, kCanvasW, kCanvasH, 0x070d14);

    // Floating minimal header strip with Switch 2 cyan accent bar
    fill_rect(10, 8, kCanvasW - 20, 34, 0x101823, 0.96f);
    stroke_rect(10, 8, kCanvasW - 20, 34, 0x2c4863, 1.f);
    fill_rect(10, 8, 3, 34, 0x38d6ff);
    text(L"FRONTIERNAV", g.font_title, 22, 12, 140, 26, 0xf0f6ff);

    // Clean zone selector with Switch 2 L / R shoulder glyphs
    const bool has_glyphs = ensure_font_icon_bmp() != nullptr;
    add_button(ButtonId::ZonePrev, 168, 13, 28, 24, has_glyphs ? L"" : L"<", false, g.catalog.loaded);
    if (has_glyphs) draw_font_icon_cell(5, 4, 173, 16, 18, 18, g.catalog.loaded ? 0.95f : 0.35f);
    fill_rect(200, 13, 122, 24, 0x0b121c);
    stroke_rect(200, 13, 122, 24, 0x2f4d68, 1.f);
    if (zone) {
        g.brush->SetColor(rgb(0xe8f4ff));
        const std::wstring zl = widen(zone->label);
        g.rt->DrawText(zl.c_str(), static_cast<UINT32>(zl.size()), g.font_glyph, D2D1::RectF(200, 13, 322, 37), g.brush);
    }
    add_button(ButtonId::ZoneNext, 326, 13, 28, 24, has_glyphs ? L"" : L">", false, g.catalog.loaded);
    if (has_glyphs) draw_font_icon_cell(6, 4, 331, 16, 18, 18, g.catalog.loaded ? 0.95f : 0.35f);

    // Mode pill bar
    const bool seg_ok = g.live.fnet_unlock_stage >= 2;
    const bool fnet_ok = seg_ok && zone && !zone->in_nla;
    add_button(ButtonId::ModeView, 374, 13, 62, 24, L"MAP", g.mode == MapMode::ViewMap, true, 0x1e6ca8);
    if (seg_ok) {
        add_button(ButtonId::ModeSeg, 440, 13, 62, 24, L"SEG", g.mode == MapMode::Segment, true, 0x1e6ca8);
        add_button(ButtonId::ModeFnet, 506, 13, 66, 24, L"FNET", g.mode == MapMode::FrontierNav, fnet_ok, 0x1b8a72);
    }

    // Skin selector pill
    add_button(ButtonId::CycleSkin, kCanvasW - 216, 13, 108, 24, L"SKIN: MODERN", true, true, 0x264159);

    // Live status pill
    uint32_t badge_col = 0x5c7a94;
    const wchar_t* badge_txt = L"STANDBY";
    if (g.live.mem_ready) {
        if (g.live.in_combat) { badge_col = 0xf05656; badge_txt = L"COMBAT"; }
        else if (g.live.menu_open) { badge_col = 0xd9a030; badge_txt = L"MENU"; }
        else { badge_col = 0x42e88a; badge_txt = L"LIVE"; }
    }
    const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(t * 4.0));
    g.brush->SetColor(rgb(badge_col, g.live.mem_ready ? (0.45f + 0.55f * pulse) : 0.7f));
    g.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kCanvasW - 88, 25), 4.f, 4.f), g.brush);
    text(badge_txt, g.font_small, kCanvasW - 78, 17, 62, 18, badge_col);

    // Main map viewport + right floating touch control cluster
    draw_map_viewport(zone, base, t, RectF{kVpX, kVpY, kVpW, kVpH}, false);
    const float rx = kVpX + kVpW - 44.f;
    const float ry = kVpY + kVpH - 134.f;
    add_button(ButtonId::ZoomIn, rx, ry, 34, 28, has_glyphs ? L"" : L"+", false, true);
    if (has_glyphs) draw_font_icon_cell(4, 3, rx + 8.f, ry + 5.f, 18, 18, 0.95f);
    add_button(ButtonId::ZoomOut, rx, ry + 32, 34, 28, has_glyphs ? L"" : L"-", false, true);
    if (has_glyphs) draw_font_icon_cell(3, 3, rx + 8.f, ry + 37.f, 18, 18, 0.95f);
    add_button(ButtonId::FitZone, rx, ry + 64, 34, 28, L"FIT", false, true);
    add_button(ButtonId::AutoFollow, rx, ry + 96, 34, 28, L"POS", g.cam.auto_follow, true, 0x1b8a72);

    draw_inspector(zone, t);

    // Minimal legend footer
    text(L"Drag to pan \u00b7 Scroll to zoom \u00b7 Click hex to inspect \u00b7 Cyan ring = Skip Travel",
         g.font_small, kVpX + 8, kLegendY + 2, kVpW - 16, 18, 0x7b95ad);
}

void draw_frame(double t) {
    ensure_catalog();
    g.buttons.clear();

    const Skin skin = current_skin();
    if (skin != g.rendered_skin) {
        g.rendered_skin = skin;
        g.cam_fitted = false;
        g.hover_hex = -1;
        g.wiiu_info_open = false;
    }

    update_layout();
    const D2D1::Matrix3x2F base = canvas_xform();
    g.rt->BeginDraw();
    g.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    g.rt->Clear(rgb(0x05090e));
    g.rt->SetTransform(base);

    // Faithful Wii U progression & cutscene gating (WIIU_GAMEPAD_SPEC §5, RE_NOTES §4.3):
    //   * Not in game / title screen / cutscene / fnet_unlock_stage == 0 -> BLADE standby screen.
    //   * fnet_unlock_stage == 1 -> View Map (Mode 0) only.
    //   * fnet_unlock_stage >= 2 -> View Map + Segment Recon (+ FrontierNav on Mira continents).
    const bool standby = !g.live.mem_ready || g.live.in_cutscene || g.live.fnet_unlock_stage == 0;
    if (standby) {
        draw_standby_screen(t, g.live.mem_ready && !g.live.in_cutscene);
        g.rt->SetTransform(D2D1::Matrix3x2F::Identity());
        const HRESULT hr = g.rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            NXLOG_I(kTag, "render target lost; recreating");
            release_device_resources();
        }
        return;
    }

    if (g.live.fnet_unlock_stage < 2) {
        g.mode = MapMode::ViewMap;
    }

    const ZoneData* zone = current_zone();
    if (zone) rebuild_active_hexes(*zone);

    if (skin == Skin::WiiU) {
        draw_frame_wiiu(zone, base, t);
        g.rt->SetTransform(D2D1::Matrix3x2F::Identity());
        const HRESULT hr = g.rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            NXLOG_I(kTag, "render target lost; recreating");
            release_device_resources();
        }
        return;
    }
    if (skin == Skin::Modern) {
        draw_frame_modern(zone, base, t);
        g.rt->SetTransform(D2D1::Matrix3x2F::Identity());
        const HRESULT hr = g.rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            NXLOG_I(kTag, "render target lost; recreating");
            release_device_resources();
        }
        return;
    }

    // ---- Placeholder Skin (basic procedural graphics, 960x540 layout) ----
    fill_rect(0, 0, kCanvasW, kCanvasH, 0x0a1420);

    // Header bar
    fill_rect(0, 0, kCanvasW, kHeaderH, 0x102438);
    text(L"FrontierNav", g.font_title, 12, 8, 120, 26, 0xdaf2ff);

    // Zone selector
    add_button(ButtonId::ZonePrev, 134, 9, 24, 24, L"<", false, g.catalog.loaded);
    fill_rect(161, 9, 132, 24, 0x0d1c2b);
    stroke_rect(161, 9, 132, 24, 0x2b4963, 1.f);
    if (zone) {
        g.brush->SetColor(rgb(0xe6f4ff));
        const std::wstring zl = widen(zone->label);
        g.rt->DrawText(zl.c_str(), static_cast<UINT32>(zl.size()), g.font_glyph, D2D1::RectF(161, 9, 293, 33), g.brush);
    }
    add_button(ButtonId::ZoneNext, 296, 9, 24, 24, L">", false, g.catalog.loaded);

    // Mode tabs (respect fnet_unlock_stage and in_nla).
    const bool seg_ok = g.live.fnet_unlock_stage >= 2;
    const bool fnet_ok = seg_ok && zone && !zone->in_nla;
    add_button(ButtonId::ModeView, 340, 9, 58, 24, L"MAP", g.mode == MapMode::ViewMap, true);
    if (seg_ok) {
        add_button(ButtonId::ModeSeg, 402, 9, 58, 24, L"SEG", g.mode == MapMode::Segment, true);
        add_button(ButtonId::ModeFnet, 464, 9, 64, 24, L"FNET", g.mode == MapMode::FrontierNav, fnet_ok);
    }

    // Skin selector button
    add_button(ButtonId::CycleSkin, kCanvasW - 208, 9, 98, 24, L"SKIN: BASIC", false, true);

    // Live status badge
    uint32_t badge_col = 0x5c7a94;
    const wchar_t* badge_txt = L"STANDBY";
    if (g.live.mem_ready) {
        if (g.live.in_cutscene) { badge_col = 0xd9a030; badge_txt = L"CUTSCENE"; }
        else if (g.live.in_combat) { badge_col = 0xf05656; badge_txt = L"COMBAT"; }
        else if (g.live.menu_open) { badge_col = 0xd9a030; badge_txt = L"MENU"; }
        else { badge_col = 0x42e88a; badge_txt = L"LIVE"; }
    }
    const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(t * 4.0));
    g.brush->SetColor(rgb(badge_col, g.live.mem_ready ? (0.45f + 0.55f * pulse) : 0.7f));
    g.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kCanvasW - 92, 21), 4.5f, 4.5f), g.brush);
    text(badge_txt, g.font_small, kCanvasW - 82, 13, 74, 18, badge_col);

    // Main map & right inspector
    draw_map_viewport(zone, base, t);
    draw_inspector(zone, t);

    // Legend bar
    static const struct { uint32_t c; const wchar_t* n; } kLegend[] = {
        {0x192533, L"unexplored"},
        {0x24628f, L"recon"},
        {0x2a8f63, L"complete"},
        {0x997728, L"FN site"},
        {0xd9a830, L"probed"},
    };
    float lx = kVpX + 4.f;
    for (const auto& item : kLegend) {
        fill_rect(lx, kLegendY + 4, 11, 11, item.c);
        stroke_rect(lx, kLegendY + 4, 11, 11, 0x3b5873, 0.7f);
        text(item.n, g.font_small, lx + 15, kLegendY + 1, 72, 18, 0x9cb8cf);
        lx += 88.f;
    }
    text(L"cyan ring = Skip Travel", g.font_small, lx + 4, kLegendY + 1, 180, 18, 0x66c9e8);

    g.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    const HRESULT hr = g.rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        NXLOG_I(kTag, "render target lost; recreating");
        release_device_resources();
    }
}

void frame() {
    const double t0 = now_s();
    if (g.provider) g.provider(g.snap);
    sample_live_state(g.view_zone_idx, &g.live);

    if (g.live.mem_ready) {
        static int s_last_stage = -1;
        static int s_last_zone = -99;
        static char s_last_lvl[16]{};
        if (s_last_stage != static_cast<int>(g.live.fnet_unlock_stage) || s_last_zone != g.live.zone_idx ||
            std::strcmp(s_last_lvl, g.live.level_id) != 0) {
            s_last_stage = static_cast<int>(g.live.fnet_unlock_stage);
            s_last_zone = g.live.zone_idx;
            std::strncpy(s_last_lvl, g.live.level_id, sizeof(s_last_lvl) - 1);
            NXLOG_I(kTag, "state: lvl=%s zone=%d fnet_stage=%d in_nla=%d player=%d (%.0f,%.0f,%.0f) yaw=%.1fdeg cam=%.1fdeg",
                    g.live.level_id, g.live.zone_idx, s_last_stage, g.live.in_nla ? 1 : 0,
                    g.live.have_player ? 1 : 0, g.live.player_x, g.live.player_y, g.live.player_z,
                    g.live.player_yaw_rad * 57.29578f, g.live.camera_yaw_deg);
        }
    }
    // Follow player's active zone automatically when transitioning zones in-game.
    if (g.live.mem_ready && g.live.zone_idx >= 0 && g.live.zone_idx != g.last_live_zone_idx) {
        g.last_live_zone_idx = g.live.zone_idx;
        if (g.cam.auto_follow && g.catalog.find_zone(g.live.zone_idx)) {
            g.view_zone_idx = g.live.zone_idx;
            g.cam_fitted = false;
            g.selected_hex = -1;
            g.confirm_travel = false;
        }
    }

    const ActionResult ar = last_action_result();
    if (ar.seq != g.last_action_seq) {
        g.last_action_seq = ar.seq;
        g.action_banner = ar.message;
        g.action_banner_t = t0;
    }

    if (!create_device_resources()) return;
    draw_frame(t0);
    const double t1 = now_s();
    g.draw_ms = g.draw_ms * 0.9 + (t1 - t0) * 1000.0 * 0.1;
    ++g.frames;
    if (t1 - g.fps_t >= 0.5) {
        g.fps = static_cast<double>(g.frames - g.fps_frames) / (t1 - g.fps_t);
        g.fps_frames = g.frames;
        g.fps_t = t1;
        if (g.game_fps_t > 0.0)
            g.game_fps = static_cast<double>(g.snap.game_frames - g.game_fps_frames) / (t1 - g.game_fps_t);
        g.game_fps_frames = g.snap.game_frames;
        g.game_fps_t = t1;
    }
}

// ---- Window & Input -----------------------------------------------------------------------------

void update_pointer(LPARAM lp) {
    const float cx = static_cast<float>(static_cast<short>(LOWORD(lp)));
    const float cy = static_cast<float>(static_cast<short>(HIWORD(lp)));
    g.mx = (cx - g.off_x) / g.scale;
    g.my = (cy - g.off_y) / g.scale;
    g.mouse_in = true;
    const ZoneData* zone = current_zone();
    const RectF vp = active_viewport();
    if (zone && vp.contains(g.mx, g.my)) {
        float hmx = 0.f, hmy = 0.f;
        g.cam.screen_to_map(g.mx, g.my, vp.x, vp.y, vp.w, vp.h, &hmx, &hmy);
        g.hover_hex = hex_hit_test(*zone, hmx, hmy);
    } else {
        g.hover_hex = -1;
    }
}

bool handle_button_click(ButtonId id) {
    const ZoneData* zone = current_zone();
    const RectF vp = active_viewport();
    switch (id) {
        case ButtonId::ZonePrev: cycle_zone(-1); return true;
        case ButtonId::ZoneNext: cycle_zone(1); return true;
        case ButtonId::ModeView: g.mode = MapMode::ViewMap; return true;
        case ButtonId::ModeSeg: g.mode = MapMode::Segment; return true;
        case ButtonId::ModeFnet: if (zone && !zone->in_nla) g.mode = MapMode::FrontierNav; return true;
        case ButtonId::CycleMode: {
            const int max_modes = (g.live.fnet_unlock_stage < 2 || (zone && zone->in_nla)) ? 2 : 3;
            g.mode = static_cast<MapMode>((static_cast<int>(g.mode) + 1) % max_modes);
            return true;
        }
        case ButtonId::CycleSkin: {
            const int next = (g.active_skin.load(std::memory_order_relaxed) + 1) % 3;
            g.active_skin.store(next, std::memory_order_relaxed);
            NXLOG_I(kTag, "skin switched live to '%s'", skin_name(static_cast<Skin>(next)));
            return true;
        }
        case ButtonId::ToggleSidebar:
            g.wiiu_sidebar_open = !g.wiiu_sidebar_open;
            return true;
        case ButtonId::ToggleInfoCard:
            g.wiiu_info_open = !g.wiiu_info_open;
            return true;
        case ButtonId::CloseCard:
            g.wiiu_info_open = false;
            g.selected_hex = -1;
            g.confirm_travel = false;
            g.confirm_skip_id = 0;
            return true;
        case ButtonId::ZoomIn: if (zone) g.cam.step_zoom(*zone, 1); return true;
        case ButtonId::ZoomOut: if (zone) g.cam.step_zoom(*zone, -1); return true;
        case ButtonId::FitZone:
            if (zone) {
                g.cam.auto_follow = false;
                g.cam.fit_zone(*zone, vp.w, vp.h, 0.90f);
            }
            return true;
        case ButtonId::AutoFollow:
            g.cam.auto_follow = !g.cam.auto_follow;
            return true;
        case ButtonId::SkipTravel:
            if (zone && g.selected_hex >= 0 && static_cast<size_t>(g.selected_hex) < g.active_hexes.size()) {
                const HexCell& h = g.active_hexes[static_cast<size_t>(g.selected_hex)];
                if (hex_can_skip_travel(h, nullptr)) {
                    g.confirm_travel = true;
                    g.confirm_skip_id = h.skip_travel_id;
                }
            }
            return true;
        case ButtonId::ConfirmTravel:
            if (g.confirm_travel && g.confirm_skip_id > 0) {
                queue_skip_travel(g.confirm_skip_id);
            }
            g.confirm_travel = false;
            g.confirm_skip_id = 0;
            return true;
        case ButtonId::CancelTravel:
            g.confirm_travel = false;
            g.confirm_skip_id = 0;
            return true;
        default:
            return false;
    }
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            if (g.cfg.noactivate) return MA_NOACTIVATE;
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            ValidateRect(hwnd, nullptr);
            return 0;
        case WM_SIZE:
            if (g.rt) g.rt->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = 480;
            mmi->ptMinTrackSize.y = 270;
            return 0;
        }
        case WM_DPICHANGED:
            if (!g.cfg.borderless) {
                const RECT* r = reinterpret_cast<const RECT*>(lp);
                SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        case WM_MOUSEMOVE: {
            if (!g.mouse_in) {
                TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            update_pointer(lp);
            if (g.dragging) {
                const float dx_total = g.mx - g.drag_start_x;
                const float dy_total = g.my - g.drag_start_y;
                if (!g.drag_moved && (dx_total * dx_total + dy_total * dy_total) >= kDragThresholdPx * kDragThresholdPx) {
                    g.drag_moved = true;
                    g.cam.auto_follow = false;
                }
                if (g.drag_moved) {
                    if (const ZoneData* zone = current_zone()) {
                        g.cam.pan_by_screen(*zone, g.mx - g.drag_last_x, g.my - g.drag_last_y);
                    }
                }
                g.drag_last_x = g.mx;
                g.drag_last_y = g.my;
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            g.mouse_in = false;
            g.hover_hex = -1;
            return 0;
        case WM_LBUTTONDOWN: {
            update_pointer(lp);
            g.click_x = g.mx;
            g.click_y = g.my;
            g.click_t = now_s();

            // Check UI buttons first (never start a drag on a button).
            for (const UiButton& b : g.buttons) {
                if (b.enabled && b.r.contains(g.mx, g.my)) {
                    handle_button_click(b.id);
                    return 0;
                }
            }
            if (active_viewport().contains(g.mx, g.my)) {
                g.dragging = true;
                g.drag_moved = false;
                g.drag_start_x = g.drag_last_x = g.mx;
                g.drag_start_y = g.drag_last_y = g.my;
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            update_pointer(lp);
            if (g.dragging) {
                const bool was_tap = !g.drag_moved;
                g.dragging = false;
                ReleaseCapture();
                if (was_tap) {
                    g.selected_hex = g.hover_hex;
                    g.confirm_travel = false;
                    g.confirm_skip_id = 0;
                }
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            ScreenToClient(hwnd, &pt);
            const float mx = (static_cast<float>(pt.x) - g.off_x) / g.scale;
            const float my = (static_cast<float>(pt.y) - g.off_y) / g.scale;
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            const RectF vp = active_viewport();
            if (const ZoneData* zone = current_zone()) {
                if (vp.contains(mx, my)) {
                    const float factor = (delta > 0) ? 1.18f : (1.f / 1.18f);
                    g.cam.zoom_at(*zone, mx, my, vp.x, vp.y, vp.w, vp.h, factor);
                }
            }
            return 0;
        }
        case WM_CLOSE:
            NXLOG_I(kTag, "closed by the player; the game keeps running");
            g.user_closed = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            g.hwnd = nullptr;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void make_thread_dpi_aware() {
    using Fn = void*(WINAPI*)(void*);
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(user32, "SetThreadDpiAwarenessContext"))))
            fn(reinterpret_cast<void*>(static_cast<intptr_t>(-4)));
    }
}

void name_thread() {
    using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(k32, "SetThreadDescription"))))
            fn(GetCurrentThread(), L"xcx second screen");
    }
}

bool create_window() {
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    const std::vector<MonitorInfo> list = monitors();
    const HMONITOR game_mon = g.game_hwnd ? MonitorFromWindow(g.game_hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
    int pick = -1;
    if (g.cfg.monitor >= 1 && g.cfg.monitor <= static_cast<int>(list.size())) {
        pick = g.cfg.monitor - 1;
    } else {
        for (size_t i = 0; i < list.size() && pick < 0; ++i) {
            if (list[i].handle == game_mon) continue;
            if ((list[i].rect.right - list[i].rect.left) >= (list[i].rect.bottom - list[i].rect.top))
                pick = static_cast<int>(i);
        }
        for (size_t i = 0; i < list.size() && pick < 0; ++i)
            if (list[i].handle != game_mon) pick = static_cast<int>(i);
        if (pick < 0 && !list.empty()) pick = 0;
    }
    g.monitor_count = static_cast<int>(list.size());
    g.monitor_number = pick + 1;

    RECT mon{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    RECT work = mon;
    if (pick >= 0) {
        mon = list[static_cast<size_t>(pick)].rect;
        work = list[static_cast<size_t>(pick)].work;
    }

    DWORD style, ex = WS_EX_APPWINDOW;
    if (g.cfg.noactivate) ex |= WS_EX_NOACTIVATE;
    int x, y, w, h;
    if (g.cfg.borderless) {
        style = WS_POPUP;
        x = mon.left;
        y = mon.top;
        w = mon.right - mon.left;
        h = mon.bottom - mon.top;
    } else {
        style = WS_OVERLAPPEDWINDOW;
        RECT r{0, 0, g.cfg.width, g.cfg.height};
        AdjustWindowRectEx(&r, style, FALSE, ex);
        const int ww = work.right - work.left, wh = work.bottom - work.top;
        w = std::min<int>(r.right - r.left, ww);
        h = std::min<int>(r.bottom - r.top, wh);
        x = work.left + (ww - w) / 2;
        y = work.top + (wh - h) / 2;
    }
    g.hwnd = CreateWindowExW(ex, kClass, L"Xenoblade Chronicles X \u2014 FrontierNav Second Screen", style, x, y, w, h,
                             nullptr, nullptr, inst, nullptr);
    if (!g.hwnd) return false;
    ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
    NXLOG_I(kTag, "window %dx%d at %d,%d on monitor %d (%s, %d fps%s)", w, h, x, y, g.monitor_number,
            g.cfg.borderless ? "borderless" : "windowed", g.cfg.fps, g.cfg.noactivate ? ", no-activate" : "");
    return true;
}

void cleanup_thread_resources() {
    release_device_resources();
    release(g.unit_hex);
    release(g.font_title);
    release(g.font_body);
    release(g.font_small);
    release(g.font_glyph);
    release(g.wic);
    release(g.dw);
    release(g.d2d);
    if (g.hwnd) {
        DestroyWindow(g.hwnd);
        g.hwnd = nullptr;
    }
    if (g.com_init) {
        CoUninitialize();
        g.com_init = false;
    }
}

DWORD WINAPI thread_main(void*) {
    name_thread();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    make_thread_dpi_aware();
    QueryPerformanceFrequency(&g.freq);
    QueryPerformanceCounter(&g.t0);

    MSG msg;
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    const bool ok = create_independent_resources() && create_window() && create_device_resources();
    if (!ok) {
        cleanup_thread_resources();
        SetEvent(g.ready);
        return 1;
    }
    g.alive.store(true);
    SetEvent(g.ready);

    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    const double period = 1.0 / static_cast<double>(g.cfg.fps);
    double next = now_s();

    while (!g.stop_requested.load(std::memory_order_relaxed) && g.hwnd) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g.stop_requested.load(std::memory_order_relaxed) || !g.hwnd) break;
        double t = now_s();
        if (t >= next) {
            if (!IsIconic(g.hwnd)) frame();
            next += period;
            t = now_s();
            if (next < t) next = t + period;
        }
        const double wait = next - t;
        if (timer && wait > 0.0) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(wait * 1e7);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            MsgWaitForMultipleObjectsEx(1, &timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        } else if (wait > 0.0) {
            MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(wait * 1000.0) + 1, QS_ALLINPUT,
                                        MWMO_INPUTAVAILABLE);
        }
    }
    if (timer) CloseHandle(timer);
    NXLOG_I(kTag, "stopped after %llu frames", static_cast<unsigned long long>(g.frames));
    cleanup_thread_resources();
    g.alive.store(false);
    return 0;
}

void ensure_lock() {
    static std::atomic<int> state{0};
    int expected = 0;
    if (state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        InitializeCriticalSection(&g.lock);
        g.lock_init = true;
        state.store(2, std::memory_order_release);
    } else {
        while (state.load(std::memory_order_acquire) != 2) Sleep(0);
    }
}

void stop_locked() {
    if (!g.thread) return;
    g.stop_requested.store(true);
    PostThreadMessageW(g.thread_id, kWakeMsg, 0, 0);
    if (WaitForSingleObject(g.thread, 2000) != WAIT_OBJECT_0)
        NXLOG_W(kTag, "the second-screen thread did not stop within 2 s");
    CloseHandle(g.thread);
    g.thread = nullptr;
    g.alive.store(false);
}

bool launch_locked(const Config& cfg) {
    if (g.thread) {
        if (g.alive.load()) return true;
        WaitForSingleObject(g.thread, INFINITE);
        CloseHandle(g.thread);
        g.thread = nullptr;
    }
    g.cfg = cfg;
    g.active_skin.store(static_cast<int>(cfg.skin), std::memory_order_relaxed);
    g.rendered_skin = cfg.skin;
    g.user_closed = false;
    g.stop_requested.store(false);
    g.catalog_attempted = false;
    if (!g.ready) g.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(g.ready);
    g.thread = CreateThread(nullptr, 256 * 1024, &thread_main, nullptr, 0, &g.thread_id);
    if (!g.thread) return false;
    WaitForSingleObject(g.ready, 3000);
    return g.alive.load();
}

}  // namespace

bool start(const Options& opt) {
    ensure_lock();
    EnterCriticalSection(&g.lock);
    g.provider = opt.provider;
    g.game_hwnd = static_cast<HWND>(opt.game_hwnd);
    if (opt.install_root) g.install_root = opt.install_root;
    if (opt.exefs_dir) g.exefs_dir = opt.exefs_dir;
    g.configured = true;
    live_state_init(g.exefs_dir.c_str());
    const Config want = read_config();
    g.active_skin.store(static_cast<int>(want.skin), std::memory_order_relaxed);
    bool ok = false;
    if (!want.enabled) {
        g.cfg = want;
        NXLOG_I(kTag, "off ([xcx] second_screen = 1 or F1 > Gameplay opens it)");
    } else {
        NXLOG_I(kTag, "starting with skin '%s'", skin_name(want.skin));
        ok = launch_locked(want);
    }
    LeaveCriticalSection(&g.lock);
    return ok;
}

void sync() {
    if (!g.configured) return;
    const Config want = read_config();
    if (want.skin != g.cfg.skin) {
        g.cfg.skin = want.skin;
        g.active_skin.store(static_cast<int>(want.skin), std::memory_order_relaxed);
        NXLOG_I(kTag, "skin updated from config to '%s'", skin_name(want.skin));
    }
    if (want.enabled == g.cfg.enabled && (!want.enabled || (g.alive.load() && want.same_placement(g.cfg)) ||
                                          (!g.alive.load() && g.user_closed))) {
        return;
    }
    ensure_lock();
    EnterCriticalSection(&g.lock);
    if (!want.enabled) {
        if (g.thread) stop_locked();
        g.cfg = want;
        g.user_closed = false;
    } else if (g.alive.load()) {
        if (!want.same_placement(g.cfg)) {
            stop_locked();
            launch_locked(want);
        }
    } else if (!g.cfg.enabled || !g.user_closed) {
        launch_locked(want);
    }
    LeaveCriticalSection(&g.lock);
}

void stop() {
    ensure_lock();
    EnterCriticalSection(&g.lock);
    g.configured = false;
    stop_locked();
    live_state_shutdown();
    LeaveCriticalSection(&g.lock);
}

bool running() { return g.alive.load(); }

#endif  // _WIN32

}  // namespace nxrt::games::xcxns2::second_screen
