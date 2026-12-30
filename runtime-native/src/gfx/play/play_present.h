// SPDX-License-Identifier: GPL-3.0-or-later
// Present-mode choice shared by play mode and its tests.
#pragma once

#include <string>

#include "nxrt/gfx.h"
#include "play_types.h"

namespace nxrt::play {

// The configured [gfx] present_mode (environment or ini) after parsing it as a mode name.
struct PresentModeConfig {
    bool configured = false;      // a valid mode name is set
    bool env_override = false;    // the valid value comes from the environment, not the ini
    gfx::PresentMode mode = gfx::PresentMode::Fifo;
};

// Resolves the present mode the display settings ask for.
//
// A valid NXRT_GFX_PRESENT_MODE environment value wins over the file and over VSync. A file whose Display page has
// not changed VSync (DisplaySettings::vsync_explicit false) keeps a valid [gfx] present_mode value. Once the Display
// page has changed VSync, its on/off choice decides: off presents immediately except that an explicit mailbox
// selection stays mailbox; on keeps explicit mailbox, fifo_relaxed or fifo, turns explicit immediate into FIFO
// (mailbox when [display] fps_limit = 0), and without an explicit mode uses FIFO (mailbox when fps_limit = 0).
inline gfx::PresentMode resolve_present_mode(const DisplaySettings& d, const PresentModeConfig& config) {
    if (config.env_override) return config.mode;
    if (!d.vsync_explicit) {
        if (config.configured) return config.mode;
        if (!d.vsync) return gfx::PresentMode::Immediate;
        return d.fps_cap == 0 ? gfx::PresentMode::Mailbox : gfx::PresentMode::Fifo;
    }
    if (!d.vsync) {
        if (config.configured && config.mode == gfx::PresentMode::Mailbox) return gfx::PresentMode::Mailbox;
        return gfx::PresentMode::Immediate;
    }
    if (config.configured) {
        if (config.mode == gfx::PresentMode::Mailbox) return gfx::PresentMode::Mailbox;
        if (config.mode == gfx::PresentMode::FifoRelaxed) return gfx::PresentMode::FifoRelaxed;
        if (config.mode == gfx::PresentMode::Fifo) return gfx::PresentMode::Fifo;
    }
    return d.fps_cap == 0 ? gfx::PresentMode::Mailbox : gfx::PresentMode::Fifo;
}

}  // namespace nxrt::play
