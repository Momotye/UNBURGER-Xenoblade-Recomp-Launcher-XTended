// SPDX-License-Identifier: GPL-3.0-or-later
// Pure vertex-stream reach and mirror-window decisions shared by the NVN replay and its unit tests: how many
// bytes a draw can read from a vertex stream, and when an oversized stream may use the bounded 16 MiB mirror
// window (only for a known, bounded reach and a window wholly inside one chunk).
#pragma once

#include <volk.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace nxrt::nvn {

constexpr uint64_t kMirrorVertexWindowBytes = 16ull << 20;

// ---- draw reach -------------------------------------------------------------------------------------------------------
struct DrawReach {
    bool known = false;        // false: indirect, index32, DrawTransformFeedback or an overflowed calculation
    uint64_t vertices = 0;     // highest vertex index the draw can fetch, plus one (from stream index 0)
    uint64_t instances = 0;    // highest instance number fetched, plus one (base_instance + max(1, instance_count))
};

inline DrawReach draw_reach_arrays(uint32_t first, uint32_t count, uint32_t base_instance, uint32_t instance_count) {
    DrawReach r;
    r.known = true;
    r.vertices = count ? static_cast<uint64_t>(first) + count : 0;
    r.instances = static_cast<uint64_t>(base_instance) + (instance_count ? instance_count : 1);
    return r;
}

inline DrawReach draw_reach_elements(uint32_t index_bytes, int32_t base_vertex, uint32_t base_instance, uint32_t instance_count,
                                     uint32_t count) {
    DrawReach r;
    r.instances = static_cast<uint64_t>(base_instance) + (instance_count ? instance_count : 1);
    if (count == 0) {
        r.known = true;
        r.vertices = 0;
        return r;
    }
    if (index_bytes != 1 && index_bytes != 2) {
        r.known = false;      // 32-bit indices stay unbounded: their maximum value is not a proven reach
        return r;
    }
    const int64_t max_index = index_bytes == 1 ? 255 : 65535;
    const int64_t last = max_index + static_cast<int64_t>(base_vertex);
    r.known = true;
    r.vertices = last < 0 ? 0 : static_cast<uint64_t>(last) + 1;
    return r;
}

// ---- vertex attribute format sizes and alignments ----------------------------------------------------------------------
inline uint32_t vertex_attr_size_bytes(uint32_t format) {
    switch (static_cast<VkFormat>(format)) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_USCALED: case VK_FORMAT_R8_SSCALED:
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:
            return 1;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_USCALED: case VK_FORMAT_R8G8_SSCALED:
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB:
            return 2;
        case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8_SNORM: case VK_FORMAT_R8G8B8_USCALED: case VK_FORMAT_R8G8B8_SSCALED:
        case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8_SRGB:
            return 3;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_USCALED:
        case VK_FORMAT_R8G8B8A8_SSCALED: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R8G8B8A8_SRGB:
            return 4;
        case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_USCALED: case VK_FORMAT_R16_SSCALED:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
            return 2;
        case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_USCALED:
        case VK_FORMAT_R16G16_SSCALED: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16_SFLOAT:
            return 4;
        case VK_FORMAT_R16G16B16_UNORM: case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R16G16B16_USCALED:
        case VK_FORMAT_R16G16B16_SSCALED: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16_SFLOAT:
            return 6;
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_USCALED:
        case VK_FORMAT_R16G16B16A16_SSCALED: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return 8;
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:
            return 4;
        case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:
            return 8;
        case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32_SFLOAT:
            return 12;
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
            return 16;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_SNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
            return 4;
        default:
            return 0;      // not a vertex format this helper can size: callers refuse the copy
    }
}

inline uint32_t vertex_attr_align_bytes(uint32_t format) {
    const uint32_t bytes = vertex_attr_size_bytes(format);
    if (!bytes) return 0;
    switch (static_cast<VkFormat>(format)) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_USCALED: case VK_FORMAT_R8_SSCALED:
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_USCALED: case VK_FORMAT_R8G8_SSCALED:
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB:
        case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8_SNORM: case VK_FORMAT_R8G8B8_USCALED: case VK_FORMAT_R8G8B8_SSCALED:
        case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8_SRGB:
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_USCALED:
        case VK_FORMAT_R8G8B8A8_SSCALED: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R8G8B8A8_SRGB:
            return 1;
        case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_USCALED: case VK_FORMAT_R16_SSCALED:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_USCALED:
        case VK_FORMAT_R16G16_SSCALED: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R16G16B16_UNORM: case VK_FORMAT_R16G16B16_SNORM: case VK_FORMAT_R16G16B16_USCALED:
        case VK_FORMAT_R16G16B16_SSCALED: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16_SFLOAT:
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_USCALED:
        case VK_FORMAT_R16G16B16A16_SSCALED: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return 2;
        default:
            return 4;
    }
}

// ---- bytes a draw can reach in one vertex stream -----------------------------------------------------------------------
struct VertexReachAttr {
    uint32_t binding = 0;
    uint32_t format = 0;      // VkFormat
    uint32_t offset = 0;
};

// Bytes from the binding start that the draw can fetch for `binding`. False when the reach, stride or format is
// unknown, the binding has no active attribute, or a calculation overflows. A zero count is a valid zero-byte reach;
// unknown reach is never folded into zero.
inline bool vertex_stream_required_bytes(const VertexReachAttr* attrs, size_t count, uint32_t binding, int64_t stride,
                                         uint32_t divisor, const DrawReach& reach, uint64_t* out) {
    if (!out || !reach.known || stride < 0) return false;
    uint64_t max_end = 0;
    bool found = false;
    for (size_t i = 0; i < count; ++i) {
        if (attrs[i].binding != binding) continue;
        const uint32_t size = vertex_attr_size_bytes(attrs[i].format);
        if (!size) return false;
        const uint64_t end = static_cast<uint64_t>(attrs[i].offset) + size;
        max_end = std::max(max_end, end);
        found = true;
    }
    if (!found) return false;
    uint64_t records = 0;
    if (divisor) {
        records = reach.instances / divisor + (reach.instances % divisor != 0 ? 1 : 0);
    } else {
        records = reach.vertices;
    }
    if (records == 0) {
        *out = 0;
        return true;
    }
    if (stride == 0) {
        *out = max_end;
        return true;
    }
    const uint64_t last = records - 1;
    if (last > (UINT64_MAX - max_end) / static_cast<uint64_t>(stride)) return false;
    *out = last * static_cast<uint64_t>(stride) + max_end;
    return true;
}

// Whether an oversized binding can be served from the bounded 16 MiB mirror window. Returns the window length or 0
// (keep the full binding). The window must fit the configured bind cap, one mirror chunk (including its overlap),
// the pool tail and the mirror page table.
enum class MirrorWindowWhy : uint8_t {
    Cut = 0,
    NotRequested,
    NotOversized,
    UnknownReach,
    NeedTooLarge,
    CapBelowWindow,
    PoolTail,
    ChunkTail,
};
constexpr const char* mirror_window_why_name(MirrorWindowWhy w) {
    switch (w) {
        case MirrorWindowWhy::Cut: return "cut";
        case MirrorWindowWhy::NotRequested: return "not requested";
        case MirrorWindowWhy::NotOversized: return "fits bind cap";
        case MirrorWindowWhy::UnknownReach: return "unknown reach";
        case MirrorWindowWhy::NeedTooLarge: return "reach exceeds window";
        case MirrorWindowWhy::CapBelowWindow: return "bind cap below window";
        case MirrorWindowWhy::PoolTail: return "pool tail";
        case MirrorWindowWhy::ChunkTail: return "chunk tail";
    }
    return "?";
}

inline uint64_t mirror_window_decision(uint64_t size, uint64_t need, bool need_known, uint64_t bind_cap, uint64_t pool_off,
                                       uint64_t pool_size, uint64_t npages, uint64_t chunk_lo, uint64_t chunk_hi,
                                       MirrorWindowWhy* why = nullptr) {
    constexpr uint64_t kWindow = kMirrorVertexWindowBytes;
    auto fail = [&](MirrorWindowWhy w) {
        if (why) *why = w;
        return uint64_t{0};
    };
    if (!need_known) return fail(MirrorWindowWhy::UnknownReach);
    if (need == 0 || need > kWindow) return fail(need == 0 ? MirrorWindowWhy::NotRequested : MirrorWindowWhy::NeedTooLarge);
    if (size <= bind_cap) return fail(MirrorWindowWhy::NotOversized);
    if (kWindow > bind_cap) return fail(MirrorWindowWhy::CapBelowWindow);
    if (pool_off > pool_size || pool_size - pool_off < kWindow) return fail(MirrorWindowWhy::PoolTail);
    if (chunk_lo > pool_off || chunk_hi <= pool_off || chunk_hi - pool_off < kWindow) return fail(MirrorWindowWhy::ChunkTail);
    const uint64_t last_page = (pool_off + kWindow - 1) / 4096;
    if (last_page >= npages) return fail(MirrorWindowWhy::PoolTail);
    if (why) *why = MirrorWindowWhy::Cut;
    return kWindow;
}

}  // namespace nxrt::nvn
