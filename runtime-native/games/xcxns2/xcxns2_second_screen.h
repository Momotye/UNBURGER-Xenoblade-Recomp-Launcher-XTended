// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade X: the second screen (the Wii U GamePad's FrontierNav view, restored on PC).
//
// Phase 4 MVP: interactive Mira / NLA / Barracks map rendered on its own OS window & thread with
// Direct2D/DirectWrite, completely isolated from the game's SDL3/Vulkan/Streamline/ImGui pipeline.
//
// Zero-asset rule: no game assets ship in the repository or DLL. Map rectangles and hex grids are
// read at run time from the player's own effective common.bdat, and visuals use procedural Direct2D
// placeholders unless optional override PNGs exist in [xcx] second_screen_assets_dir (default:
// <install_root>/second_screen_assets/map_<suffix>.png or zone_<zone_idx>.png).
//
// Configuration (nxrt.ini, section [xcx]; environment NXRT_XCX_<KEY>):
//   second_screen = 0                 1: open the second screen when the game window opens
//   second_screen_monitor = 0         0: auto (first monitor not holding the game window); N: monitor N
//   second_screen_mode = windowed     windowed | borderless
//   second_screen_width = 1280        windowed client size in pixels
//   second_screen_height = 720
//   second_screen_fps = 60            redraw rate of the second screen (10..240)
//   second_screen_noactivate = 1      0: clicking the window activates it like a normal window
//   second_screen_skin = placeholder  placeholder | wiiu | modern
//   second_screen_assets_dir =        optional folder with swappable map PNG overlays
#pragma once
#include <cstdint>
#include <functional>

namespace nxrt::games::xcxns2::second_screen {

// Visual skin / layout target for the second screen.
enum class Skin : int {
    Placeholder = 0,   // Basic procedural placeholder graphics (960x540 layout)
    WiiU = 1,          // Faithful Wii U GamePad layout (854x480 rail coordinates, 70px pitch)
    Modern = 2,        // Modern Switch 2 / DE aesthetic with floating touch controls
};

// The host-side game facts one second-screen frame shows. Live guest memory telemetry is sampled
// directly inside xcxns2_second_screen_state.{h,cpp} after Build ID verification.
struct Snapshot {
    uint64_t game_frames = 0;       // frames the game's renderer has submitted
    bool game_focused = false;      // the game window has keyboard focus
};
using Provider = std::function<void(Snapshot&)>;

struct Options {
    Provider provider;              // optional; null leaves the snapshot at its defaults
    void* game_hwnd = nullptr;      // the game window (HWND), used to pick the other monitor
    const char* install_root = nullptr;  // game install root (for common.bdat & optional assets)
    const char* exefs_dir = nullptr;     // ExeFS dir (for main Build ID verification)
};

// Registers the game handle, paths, and snapshot provider; launches the window if enabled.
// Calling sync() later opens, closes, or repositions the window live on INI changes.
bool start(const Options& opt);
void sync();
// Closes the window, removes guest hooks, and joins its thread. Safe from atexit.
void stop();
// True while the second-screen window exists.
bool running();

}  // namespace nxrt::games::xcxns2::second_screen
