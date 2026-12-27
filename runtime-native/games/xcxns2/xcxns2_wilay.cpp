// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime decoder for Switch 2 .wilay (LAHD/LAGP + LBIM) Tegra X1 block-linear BC7/RGBA8 textures.
#include "xcxns2_wilay.h"

#include <algorithm>
#include <cstring>

namespace nxrt::games::xcxns2::wilay {
namespace {

uint32_t read_u32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

// ---- BC7 Decoder (Khronos BPTC specification, modes 0..7) ---------------------------------------

struct BitReader {
    const uint8_t* data;
    uint32_t bit_pos = 0;

    uint32_t read(uint32_t count) {
        if (count == 0) return 0;
        uint32_t val = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t byte_idx = bit_pos >> 3;
            const uint32_t bit_idx = bit_pos & 7;
            val |= ((data[byte_idx] >> bit_idx) & 1u) << i;
            ++bit_pos;
        }
        return val;
    }
};

// 64 2-subset partition tables (4x4 = 16 pixels, 1 bit/pixel packed).
// Each entry is 16 1-bit subset indices packed into a uint16_t (pixel i = (p >> i) & 1).
constexpr uint16_t kPart2[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80,
    0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce,
    0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
    0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a,
    0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c, 0x9966, 0x0660,
    0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c,
    0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22,
};

// 64 3-subset partition tables (16 2-bit subset indices packed into uint32_t: (p >> (2*i)) & 3).
constexpr uint32_t kPart3[64] = {
    0xaa685050u, 0x6a5a5040u, 0x5a5a4200u, 0x5450a0a8u, 0xa5a50000u, 0xa0a05050u, 0x5555a0a0u, 0x5a5a5050u,
    0xaa550000u, 0xaa555500u, 0xaaaa5500u, 0x90909090u, 0x94949494u, 0xa4a4a4a4u, 0xa9a59450u, 0x2a0a4250u,
    0xa5945040u, 0x0a425054u, 0xa5a5a500u, 0x55a0a0a0u, 0xa8a85454u, 0x6a6a4040u, 0xa4a45000u, 0x1a1a0500u,
    0x0050a4a4u, 0xaaa59090u, 0x14696914u, 0x69691400u, 0xa08585a0u, 0xaa821414u, 0x50a4a450u, 0x6a5a0200u,
    0xa9a58000u, 0x5090a0a8u, 0xa8a09050u, 0x24242424u, 0x00aa5500u, 0x24924924u, 0x24499224u, 0x50a50a50u,
    0x500aa550u, 0xaaaa4444u, 0x66660000u, 0xa5a0a5a0u, 0x50a050a0u, 0x69286928u, 0x44aaaa44u, 0x66666600u,
    0xaa444444u, 0x54a854a8u, 0x95809580u, 0x96969600u, 0xa85454a8u, 0x80959580u, 0xaa141414u, 0x96960000u,
    0xaaaa1414u, 0xa05050a0u, 0xa0a5a5a0u, 0x96000000u, 0x40804080u, 0xa9a8a9a8u, 0xaaaaaa44u, 0x2a4a5254u,
};

constexpr uint8_t kAnchor2[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15,  2,  8,  2,  2,  8,  8, 15,  2,  8,  2,  2,  8,  8,  2,  2,
    15, 15,  6,  8,  2,  8, 15, 15,  2,  8,  2,  2,  2, 15, 15,  6,
     6,  2,  6,  8, 15, 15,  2,  2, 15, 15, 15, 15, 15,  2,  2, 15,
};

constexpr uint8_t kAnchor3a[64] = {
     3,  3, 15, 15,  8,  3, 15, 15,  8,  8,  6,  6,  6,  5,  3,  3,
     3,  3,  8, 15,  3,  3,  6, 10,  5,  8,  8,  6,  8,  5, 15, 15,
     8, 15,  3,  5,  6, 10,  8, 15, 15,  3, 15,  5, 15, 15, 15, 15,
     3, 15,  5,  5,  5,  8,  5, 10,  5, 10,  8, 13, 15, 12,  3,  3,
};

constexpr uint8_t kAnchor3b[64] = {
    15,  8,  8,  3, 15, 15,  3,  8, 15, 15, 15, 15, 15, 15, 15,  8,
    15,  8, 15,  3, 15,  8, 15,  8,  3, 15,  6, 10, 15, 15, 10,  8,
    15,  3, 15, 10, 10,  8,  9, 10,  6, 15,  8, 15,  3,  6,  6,  8,
    15,  3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,  3, 15, 15,  8,
};

constexpr uint8_t kWeights2[4] = {0, 21, 43, 64};
constexpr uint8_t kWeights3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr uint8_t kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

uint8_t interpolate(uint8_t e0, uint8_t e1, uint8_t w) {
    return static_cast<uint8_t>((static_cast<uint32_t>(e0) * (64 - w) + static_cast<uint32_t>(e1) * w + 32) >> 6);
}

uint8_t expand_quant(uint8_t val, uint32_t bits) {
    if (bits == 8) return val;
    uint32_t v = static_cast<uint32_t>(val) << (8 - bits);
    v |= v >> bits;
    return static_cast<uint8_t>(v);
}

struct ModeDesc {
    uint8_t ns;   // subsets (1..3)
    uint8_t pb;   // partition bits
    uint8_t rb;   // rotation bits
    uint8_t isb;  // index selection bit
    uint8_t cb;   // color bits
    uint8_t ab;   // alpha bits
    uint8_t epb;  // endpoint p-bits
    uint8_t spb;  // shared p-bits
    uint8_t ib;   // index bits
    uint8_t ib2;  // secondary index bits
};

constexpr ModeDesc kModes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 0, 3, 0},  // mode 0
    {2, 6, 0, 0, 6, 0, 0, 1, 3, 0},  // mode 1
    {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},  // mode 2
    {2, 6, 0, 0, 7, 0, 1, 0, 2, 0},  // mode 3
    {1, 0, 2, 1, 5, 6, 0, 0, 2, 3},  // mode 4
    {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},  // mode 5
    {1, 0, 0, 0, 7, 7, 1, 0, 4, 0},  // mode 6
    {2, 6, 0, 0, 5, 5, 1, 0, 2, 0},  // mode 7
};

}  // namespace

void decode_bc7_block(const uint8_t block[16], uint8_t out_rgba[64]) {
    if (block[0] == 0) {
        std::memset(out_rgba, 0, 64);
        return;
    }
    uint32_t mode = 0;
    while (mode < 8 && ((block[0] >> mode) & 1u) == 0) ++mode;
    if (mode >= 8) {
        std::memset(out_rgba, 0, 64);
        return;
    }

    const ModeDesc& m = kModes[mode];
    BitReader br{block, mode + 1};

    const uint32_t part = br.read(m.pb);
    const uint32_t rot = br.read(m.rb);
    const uint32_t isel = br.read(m.isb);

    uint8_t ep[6][4] = {};  // [endpoint][R,G,B,A]
    const uint32_t num_ep = static_cast<uint32_t>(m.ns) * 2;
    for (uint32_t ch = 0; ch < 3; ++ch) {
        for (uint32_t e = 0; e < num_ep; ++e) {
            ep[e][ch] = static_cast<uint8_t>(br.read(m.cb));
        }
    }
    if (m.ab > 0) {
        for (uint32_t e = 0; e < num_ep; ++e) {
            ep[e][3] = static_cast<uint8_t>(br.read(m.ab));
        }
    } else {
        for (uint32_t e = 0; e < num_ep; ++e) {
            ep[e][3] = 255;
        }
    }

    uint32_t color_bits = m.cb;
    uint32_t alpha_bits = m.ab;
    if (m.epb) {
        for (uint32_t e = 0; e < num_ep; ++e) {
            const uint8_t p = static_cast<uint8_t>(br.read(1));
            for (uint32_t ch = 0; ch < 3; ++ch) ep[e][ch] = static_cast<uint8_t>((ep[e][ch] << 1) | p);
            if (m.ab > 0) ep[e][3] = static_cast<uint8_t>((ep[e][3] << 1) | p);
        }
        ++color_bits;
        if (m.ab > 0) ++alpha_bits;
    } else if (m.spb) {
        for (uint32_t s = 0; s < m.ns; ++s) {
            const uint8_t p = static_cast<uint8_t>(br.read(1));
            for (uint32_t k = 0; k < 2; ++k) {
                for (uint32_t ch = 0; ch < 3; ++ch) ep[s * 2 + k][ch] = static_cast<uint8_t>((ep[s * 2 + k][ch] << 1) | p);
            }
        }
        ++color_bits;
    }

    for (uint32_t e = 0; e < num_ep; ++e) {
        for (uint32_t ch = 0; ch < 3; ++ch) ep[e][ch] = expand_quant(ep[e][ch], color_bits);
        if (m.ab > 0) ep[e][3] = expand_quant(ep[e][3], alpha_bits);
    }

    uint8_t subset_of[16] = {};
    if (m.ns == 2) {
        const uint16_t p = kPart2[part & 63u];
        for (uint32_t i = 0; i < 16; ++i) subset_of[i] = static_cast<uint8_t>((p >> i) & 1u);
    } else if (m.ns == 3) {
        const uint32_t p = kPart3[part & 63u];
        for (uint32_t i = 0; i < 16; ++i) subset_of[i] = static_cast<uint8_t>((p >> (i * 2)) & 3u);
    }

    auto is_anchor = [&](uint32_t i) -> bool {
        if (i == 0) return true;
        if (m.ns == 2 && i == kAnchor2[part & 63u]) return true;
        if (m.ns == 3 && (i == kAnchor3a[part & 63u] || i == kAnchor3b[part & 63u])) return true;
        return false;
    };

    uint8_t idx1[16] = {};
    uint8_t idx2[16] = {};
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t cnt = is_anchor(i) ? (m.ib - 1) : m.ib;
        idx1[i] = static_cast<uint8_t>(br.read(cnt));
    }
    if (m.ib2 > 0) {
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t cnt = (i == 0) ? (m.ib2 - 1) : m.ib2;
            idx2[i] = static_cast<uint8_t>(br.read(cnt));
        }
    }

    const uint8_t* w1_tbl = (m.ib == 2) ? kWeights2 : (m.ib == 3 ? kWeights3 : kWeights4);
    const uint8_t* w2_tbl = (m.ib2 == 2) ? kWeights2 : kWeights3;

    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t s = subset_of[i];
        const uint8_t* e0 = ep[s * 2];
        const uint8_t* e1 = ep[s * 2 + 1];
        const uint8_t wc = (m.ib2 > 0 && isel) ? w2_tbl[idx2[i]] : w1_tbl[idx1[i]];
        const uint8_t wa = (m.ib2 > 0) ? (isel ? w1_tbl[idx1[i]] : w2_tbl[idx2[i]]) : wc;

        uint8_t rgba[4] = {
            interpolate(e0[0], e1[0], wc),
            interpolate(e0[1], e1[1], wc),
            interpolate(e0[2], e1[2], wc),
            interpolate(e0[3], e1[3], wa),
        };
        if (rot == 1) std::swap(rgba[0], rgba[3]);
        else if (rot == 2) std::swap(rgba[1], rgba[3]);
        else if (rot == 3) std::swap(rgba[2], rgba[3]);
        std::memcpy(out_rgba + i * 4, rgba, 4);
    }
}

namespace {

// ---- Tegra X1 Block-Linear Deswizzle ------------------------------------------------------------

uint32_t gob_offset(uint32_t x_byte, uint32_t y_row) {
    return ((x_byte & 0x3fu) >> 5) * 256u +
           ((y_row & 0x06u) >> 1) * 64u +
           ((x_byte & 0x10u) >> 4) * 32u +
           (y_row & 0x01u) * 16u +
           (x_byte & 0x0fu);
}

uint32_t calc_block_height_gobs(uint32_t height_in_blocks) {
    const uint32_t gobs_y = (height_in_blocks + 7u) / 8u;
    uint32_t bh = 16u;
    while (bh > 1u && bh > gobs_y) bh >>= 1u;
    // Largest power-of-two <= gobs_y, clamped to [1, 16].
    return bh;
}

bool deswizzle_tegra_2d(const uint8_t* src, size_t src_size, uint32_t w_blocks, uint32_t h_blocks,
                        uint32_t bytes_per_block, std::vector<uint8_t>* out_linear) {
    const uint32_t row_bytes = w_blocks * bytes_per_block;
    const uint32_t gobs_in_x = (row_bytes + 63u) / 64u;
    const uint32_t block_height = calc_block_height_gobs(h_blocks);
    out_linear->assign(static_cast<size_t>(w_blocks) * h_blocks * bytes_per_block, 0);

    for (uint32_t yb = 0; yb < h_blocks; ++yb) {
        const uint32_t gob_y = yb >> 3;
        const uint32_t y_in_gob = yb & 7u;
        const uint32_t block_y = gob_y / block_height;
        const uint32_t gob_in_block_y = gob_y % block_height;
        const uint32_t block_row_base = block_y * gobs_in_x * block_height;

        for (uint32_t xb = 0; xb < w_blocks; ++xb) {
            const uint32_t x_byte = xb * bytes_per_block;
            const uint32_t gob_x = x_byte >> 6;
            const uint32_t x_in_gob = x_byte & 63u;
            const uint32_t gob_idx = block_row_base + gob_x * block_height + gob_in_block_y;
            const size_t src_off = static_cast<size_t>(gob_idx) * 512u + gob_offset(x_in_gob, y_in_gob);
            if (src_off + bytes_per_block > src_size) return false;
            const size_t dst_off = (static_cast<size_t>(yb) * w_blocks + xb) * bytes_per_block;
            std::memcpy(out_linear->data() + dst_off, src + src_off, bytes_per_block);
        }
    }
    return true;
}

}  // namespace

bool decode_wilay_image(const std::vector<uint8_t>& file_bytes, DecodedImage* out,
                        std::string* out_error, bool skip_tiny_dummy) {
    if (!out) return false;
    out->width = 0;
    out->height = 0;
    out->bgra.clear();

    if (file_bytes.size() < 40) {
        if (out_error) *out_error = "wilay file too small";
        return false;
    }
    const uint8_t* p = file_bytes.data();
    if (std::memcmp(p, "LAHD", 4) != 0 && std::memcmp(p, "LAGP", 4) != 0) {
        if (out_error) *out_error = "not a LAHD/LAGP wilay container";
        return false;
    }

    const size_t lbim_off = file_bytes.size() - 40;
    if (std::memcmp(p + lbim_off + 36, "LBIM", 4) != 0) {
        if (out_error) *out_error = "missing LBIM footer";
        return false;
    }

    const uint32_t data_size = read_u32(p + lbim_off + 0);
    const uint32_t width = read_u32(p + lbim_off + 8);
    const uint32_t height = read_u32(p + lbim_off + 12);
    const uint32_t format = read_u32(p + lbim_off + 24);
    if (width == 0 || height == 0 || width > 8192 || height > 8192) {
        if (out_error) *out_error = "invalid LBIM dimensions";
        return false;
    }
    if (skip_tiny_dummy && width <= 8 && height <= 8) {
        if (out_error) *out_error = "tiny dummy LBIM";
        return false;
    }
    if (data_size < 40 || data_size > file_bytes.size()) {
        if (out_error) *out_error = "invalid LBIM data_size";
        return false;
    }

    const size_t tex_off = file_bytes.size() - data_size;
    const uint8_t* tex_ptr = p + tex_off;
    const size_t tex_avail = data_size - 40;

    if (format == 77) {  // BC7_UNORM
        const uint32_t bw = (width + 3u) / 4u;
        const uint32_t bh = (height + 3u) / 4u;
        std::vector<uint8_t> linear;
        if (!deswizzle_tegra_2d(tex_ptr, tex_avail, bw, bh, 16u, &linear)) {
            if (out_error) *out_error = "BC7 deswizzle out of bounds";
            return false;
        }
        out->width = width;
        out->height = height;
        out->bgra.resize(static_cast<size_t>(width) * height * 4u);
        uint8_t block_rgba[64];
        for (uint32_t by = 0; by < bh; ++by) {
            for (uint32_t bx = 0; bx < bw; ++bx) {
                const uint8_t* blk = linear.data() + (static_cast<size_t>(by) * bw + bx) * 16u;
                decode_bc7_block(blk, block_rgba);
                for (uint32_t py = 0; py < 4; ++py) {
                    const uint32_t y = by * 4 + py;
                    if (y >= height) break;
                    for (uint32_t px = 0; px < 4; ++px) {
                        const uint32_t x = bx * 4 + px;
                        if (x >= width) break;
                        const uint8_t* s = block_rgba + (py * 4 + px) * 4;
                        uint8_t* d = out->bgra.data() + (static_cast<size_t>(y) * width + x) * 4u;
                        d[0] = s[2];  // B
                        d[1] = s[1];  // G
                        d[2] = s[0];  // R
                        d[3] = s[3];  // A
                    }
                }
            }
        }
        return true;
    }

    if (format == 37) {  // RGBA8
        std::vector<uint8_t> linear;
        if (!deswizzle_tegra_2d(tex_ptr, tex_avail, width, height, 4u, &linear)) {
            if (out_error) *out_error = "RGBA8 deswizzle out of bounds";
            return false;
        }
        out->width = width;
        out->height = height;
        out->bgra.resize(linear.size());
        for (size_t i = 0; i < linear.size(); i += 4) {
            out->bgra[i + 0] = linear[i + 2];
            out->bgra[i + 1] = linear[i + 1];
            out->bgra[i + 2] = linear[i + 0];
            out->bgra[i + 3] = linear[i + 3];
        }
        return true;
    }

    if (out_error) *out_error = "unsupported LBIM format " + std::to_string(format);
    return false;
}

}  // namespace nxrt::games::xcxns2::wilay
