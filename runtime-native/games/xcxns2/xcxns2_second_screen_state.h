// SPDX-License-Identifier: GPL-3.0-or-later
// Guest-memory bridge for the Dual-Instance Native Companion Second Screen.
//
// In Primary Instance 1:
//   - Verifies Switch 2 DE 2.0.0 main Build ID (CECD404955035A51747C746CFA652E10D3EBBBB2).
//   - Samples live player position, exact MenuMap arrow yaw, camera cone yaw, zone ID, currencies,
//     CfGameFlag (0x226e8 B), FrontierNav probe save table (436 B), and Data Probe inventory into
//     CompanionSharedMemory.
//   - Drains Skip Travel (0x710057b8d8) and Probe Install (0x710057e104) commands forwarded from
//     Companion Instance 2 on Primary's guest main thread.
//
// In Companion Instance 2:
//   - Installs a dedicated hid::InputSource (isolating Companion from keyboard/gamepad bindings).
//   - Auto-advances Title Screen ("ma9901" -> Continue) and opens MenuMapRoot once the field loads.
//   - Hooks MenuMap::move (0x7100823048 / 0x71007cc3b4), MenuMapRoot::~MenuMapRoot (0x71008667a8),
//     Skip Travel UI confirm (0x71007e04f8), and ProbeMenu::move (0x710089c040) dynamically via
//     nxrt::fn_register (zero xcx_boot.exe re-lifting required).
//   - Applies synced flags/probes/inventory in-place, refreshes live hex icons & FNet yields,
//     updates the player pin + arrow + camera cone every frame, and translates Win32 mouse input
//     onto MapCamera2D and synthetic Npad pulses.
#pragma once

#include "xcxns2_second_screen_shm.h"

#include <cstdint>

namespace nxrt::games::xcxns2::second_screen {

// Verify main NSO0 Build ID and install Primary or Companion guest hooks against `shm`.
bool live_state_init(const char* exefs_dir, CompanionSharedMemory* shm, bool is_companion);
void live_state_shutdown();

// True if ExeFS main matches the supported Switch 2 DE 2.0.0 Build ID.
bool verify_main_build_id(const char* exefs_dir);

// Companion mouse input entry points (safe from the Win32 window thread).
void state_companion_mouse_pan(float dx_px, float dy_px, int client_w, int client_h);
void state_companion_mouse_drag_state(bool dragging);
void state_companion_mouse_click(float norm_x, float norm_y);
void state_companion_mouse_right_click();
void state_companion_mouse_wheel(int steps);

}  // namespace nxrt::games::xcxns2::second_screen
