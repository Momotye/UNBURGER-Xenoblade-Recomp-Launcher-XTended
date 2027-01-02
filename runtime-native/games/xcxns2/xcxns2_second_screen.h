// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade X: Dual-Instance Native Companion Second Screen (FrontierNav / MenuMap).
//
// Replaces the legacy Direct2D prototype with a lightweight second instance of xcx_boot.exe
// dedicated permanently to running Switch 2 DE's native in-game Map / FrontierNav UI on a second
// window or monitor:
//   - Primary Instance 1 samples live player transform, camera view cone, active zone, CfGameFlag
//     progression/recon/landmark flags, FrontierNav probe table, currencies, and Data Probe
//     inventory into named shared memory, and executes Skip Travel / Probe Install commands
//     forwarded back from the Companion Map.
//   - Companion Instance 2 boots against an isolated temporary clone of the committed save folder
//     (never touching Primary's saves), mutes audio, ignores physical gamepads, disables the F1
//     overlay, auto-loads into MenuMapRoot, suppresses 3D G-buffer/shadow rendering while the map
//     is open, and supports focus-free mouse/touch drag, zoom, click, and right-click navigation.
//
// Configuration (nxrt.ini, section [xcx]; environment NXRT_XCX_<KEY>):
//   second_screen = 0                 1: launch the companion FrontierNav window alongside the game
//   second_screen_monitor = 0         0: auto (first monitor not holding the main game window); N: monitor N
//   second_screen_mode = windowed     windowed | borderless
//   second_screen_width = 1280        windowed client size in pixels
//   second_screen_height = 720
//   second_screen_fps = 60            frame-rate cap of the companion instance (15..240)
//   second_screen_noactivate = 0      0: true independent window (focusable, separate taskbar entry); 1: focus-free WS_EX_NOACTIVATE overlay
//   second_screen_auto_switch = 1     1: auto-switch Mira / NLA / Barracks / Volitaris map on zone change
//   second_screen_skip_3d = 1         1: skip 3D world G-buffer & shadow draws once MenuMap is open
#pragma once

#include <cstdint>
#include <functional>

namespace nxrt::games::xcxns2::second_screen {

struct Snapshot {
    uint64_t game_frames = 0;       // frames the renderer has submitted
    bool game_focused = false;      // whether this instance's window has keyboard focus
};
using Provider = std::function<void(Snapshot&)>;

struct Options {
    Provider provider;
    void* game_hwnd = nullptr;           // main SDL window HWND
    const char* install_root = nullptr;  // game install root (nxrt.ini folder)
    const char* exefs_dir = nullptr;     // ExeFS directory (for main Build ID verification & child launch)
};

// True when this process was spawned as Companion Instance 2 (NXRT_XCX_COMPANION_PID is set).
bool is_companion_process();
// Primary PID passed via NXRT_XCX_COMPANION_PID (0 in Primary Instance 1).
uint32_t companion_primary_pid();

// Called in Companion Instance 2 right after nxrt::init() and before nxrt::play::load() / window
// creation so display, audio, mouse-capture, and FPS cap overrides take effect cleanly.
void companion_configure_boot();

// Starts the Primary supervisor (or attaches the Companion controller when is_companion_process()).
bool start(const Options& opt);
// Re-reads [xcx] second_screen* settings live (spawns/closes Companion or updates window placement).
void sync();
// Cleanly shuts down hooks, shared memory, and any spawned Companion process.
void stop();
// True while the Companion process is alive (in Primary) or attached (in Companion).
bool running();

// Forwards a mouse interaction from Companion's Win32 WndProc subclass into the MenuMap controller:
//   pan_px:      drag delta in client pixels (dx, dy)
//   click_norm:  left-click at normalized client coordinates (0..1, 0..1)
//   right_click: right-click cancel (BtnB inside sub-modals only; never closes top-level MenuMapRoot)
//   wheel_steps: +N wheel up (zoom in / list up), -N wheel down (zoom out / list down)
void companion_on_mouse_pan(float dx_px, float dy_px, int client_w, int client_h);
void companion_on_mouse_drag_state(bool dragging);
void companion_on_mouse_click(float norm_x, float norm_y);
void companion_on_mouse_right_click();
void companion_on_mouse_wheel(int steps);

}  // namespace nxrt::games::xcxns2::second_screen
