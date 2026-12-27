// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime decoder for Xenoblade Chronicles X DE (Switch 2) .wilay (LAHD/LAGP + LBIM) textures.
// Zero-asset rule: decodes directly from bytes read from the player's own sts.ard at run time.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::games::xcxns2::wilay {

struct DecodedImage {
    uint32_t width = 0;
    uint32_t height = 0;
    // Straight BGRA8 (4 bytes per pixel, width * 4 stride) for Direct2D / WIC.
    std::vector<uint8_t> bgra;

    bool valid() const {
        return width > 0 && height > 0 && bgra.size() == static_cast<size_t>(width) * height * 4;
    }
};

// Decode the primary LBIM texture embedded in a .wilay (LAHD/LAGP) buffer into BGRA8.
// Returns false if the buffer has no usable texture (e.g., 8x8 dummy placeholder or unsupported format).
bool decode_wilay_image(const std::vector<uint8_t>& file_bytes, DecodedImage* out,
                        std::string* out_error = nullptr, bool skip_tiny_dummy = true);

// Decode a single 4x4 BC7 block into 16 RGBA8 pixels (64 bytes). Exposed for unit testing.
void decode_bc7_block(const uint8_t block[16], uint8_t out_rgba[64]);

}  // namespace nxrt::games::xcxns2::wilay
