// SPDX-License-Identifier: GPL-3.0-or-later
// Test-only fault injection for Renderer::set_present_mode. The test object copy of vk_renderer.cpp
// compiles this seam with NXRT_GFX_TEST_HOOKS; the production library has no such symbol.
#pragma once

namespace nxrt::gfx {

class Renderer;

// The next set_present_mode call on this renderer reports a failed swapchain recreation once and
// leaves the requested mode pending for the next call or begin_frame.
void test_fail_next_present_mode_recreate(Renderer& renderer);

}  // namespace nxrt::gfx
