// SPDX-License-Identifier: GPL-3.0-or-later
// Pure pool import/destruction and renderer-default policy helpers shared between the NVN back end and unit tests.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "nvn_mirror_cap.h"

namespace nxrt::nvn::be::gpu {

constexpr uint32_t kVendorNvidia = 0x10DE;

// VK_EXT_external_memory_host requires imported host pointers and allocation sizes to be multiples of
// minImportedHostPointerAlignment. A probe that cannot meet that alignment is inconclusive, not a refusal.
inline bool host_import_pointer_aligned(uintptr_t pointer, uint64_t size, uint64_t alignment) {
    if (!pointer || !size) return false;
    if (alignment <= 1) return true;
    return pointer % alignment == 0 && size % alignment == 0;
}

// [nvn] mirror_max_bind_mb: the largest binding served by a device-local pool copy. Without an explicit value the cap is
// 128 MiB on a device with at least 12 GiB of device-local memory and 64 MiB otherwise. On the large-memory devices, pools of
// at least 192 MiB also use 128 MiB mirror chunks, so a 100 MiB vertex buffer can fit in one chunk; smaller pools, smaller
// devices and an explicit cap below 128 MiB keep the import granule as the mirror chunk size.
constexpr uint64_t kMirrorLargeVramBytes = 12ull << 30;
constexpr uint64_t kMirrorLargePoolBytes = 192ull << 20;
constexpr uint64_t kMirrorBindSmallBytes = 64ull << 20;
constexpr uint64_t kMirrorBindLargeBytes = 128ull << 20;

inline uint64_t mirror_bind_limit_bytes(uint64_t vram_bytes, int64_t override_mb) {
    if (override_mb >= 0) {
        const int64_t mb = std::clamp<int64_t>(override_mb, 4, 256);
        return static_cast<uint64_t>(mb) << 20;
    }
    return vram_bytes >= kMirrorLargeVramBytes ? kMirrorBindLargeBytes : kMirrorBindSmallBytes;
}

inline uint64_t mirror_chunk_granule_bytes(uint64_t base_granule, uint64_t vram_bytes, uint64_t pool_bytes, int64_t override_mb) {
    if (!base_granule) return 0;
    const uint64_t bind = mirror_bind_limit_bytes(vram_bytes, override_mb);
    if (vram_bytes >= kMirrorLargeVramBytes && pool_bytes >= kMirrorLargePoolBytes && bind >= kMirrorBindLargeBytes)
        return std::max(base_granule, kMirrorBindLargeBytes);
    return base_granule;
}

// [nvn] mirror_capture = auto: the capture serves a whole mirrored pool from one copy, so the copies' budget must hold one
// (kCaptureMinBudget). The four titles ship this value on NVIDIA: a 6 GiB or larger card reaches the minimum, while a 4 GiB
// card keeps the capture off instead of running out of video memory. [nvn] pool_mirror = off has no pool copy to capture into,
// so it wins over the budget; mirror_capture_on() applies the same gate to an explicit on.
inline bool capture_auto_on(bool pool_mirror_on, uint64_t budget_bytes) {
    return pool_mirror_on && budget_bytes >= nxrt::nvn::kCaptureMinBudget;
}

// [nvn] present_ahead = auto: lead the guest by one frame only while the capture owns the submission's bytes. A title that sets
// game::Info::present_ahead_auto_nvidia_only (Xenoblade 3) gets the lead only on NVIDIA; Xenoblade 3's dynamic storage range can
// exceed the mirror bind cap and is read live, so other drivers wait for each present as before.
inline int present_ahead_auto(bool capture_on, uint32_t vendor_id, bool nvidia_only) {
    if (!capture_on) return 0;
    if (nvidia_only && vendor_id != kVendorNvidia) return 0;
    return 1;
}

// Auto decision for unviewed (VAMM / MapPhysicalMemory) chunking when [nvn] pool_chunk_unviewed is unset.
// NVIDIA always chunks; non-NVIDIA (AMD/Intel) chunks under mirror_capture using disjoint 32 MiB host slices. Combined
// with 12 MiB mirror overlap (covering 4K NV12 0xBDD800 SSBOs with 0 escapes) and cross-chunk transfer/SSBO handling,
// this eliminates the RX 6800 XT 4K DLC film flicker (verified 2026-12-02: 60.0 fps, 0 escapes, 0 errors) while fixing
// #162/#163 by default without whole-pool VAMM pinning.
inline bool pool_chunk_unviewed_auto(uint32_t vendor_id, bool mirror_capture) {
    return vendor_id == kVendorNvidia || mirror_capture;
}

// True when a non-NVIDIA disjoint unviewed span [s0, s1) would overlap at least one already-imported chunk.
template <class ChunkImportedFn>
inline bool pool_span_overlaps_disjoint_chunk(bool viewed, uint64_t clen, uint64_t stride, uint32_t vendor_id,
                                              uint64_t s0, uint64_t s1, size_t chunk_count,
                                              ChunkImportedFn&& chunk_imported) {
    if (viewed || !stride || clen != stride || vendor_id == kVendorNvidia || s1 <= s0 || chunk_count == 0) {
        return false;
    }
    const uint64_t k0 = s0 / stride;
    const uint64_t k1 = std::min<uint64_t>((s1 - 1) / stride + 1, static_cast<uint64_t>(chunk_count));
    for (uint64_t k = k0; k < k1; ++k) {
        if (chunk_imported(static_cast<size_t>(k))) return true;
    }
    return false;
}

// A pool import refused with VK_ERROR_INVALID_EXTERNAL_HANDLE while the current submission still holds an older
// import waits for a later submission: at most one retry per chunk or span in each submission, and a retryable refusal
// does not mark the pool permanently failed. Serial 0 has no submission yet, so it does not unlock a retry.
inline bool import_retry_ready(bool retry_pending, uint64_t refused_serial, uint64_t current_serial) {
    return retry_pending && current_serial > refused_serial;
}

// True when [off, off + size) lies inside the pool but crosses past the end of its starting chunk.
inline bool pool_range_crosses_chunk(uint64_t off, uint64_t size, uint64_t stride, uint64_t clen, uint64_t pool_size) {
    if (!size || !stride || off >= pool_size || size > pool_size - off) return false;
    const uint64_t k = off / stride;
    const uint64_t k_off = k * stride;
    const uint64_t k_end = clen >= pool_size - k_off ? pool_size : k_off + clen;
    return off + size > k_end;
}

// Only spread chunk frees when a pool actually has multiple chunks/spans; single-chunk pools are already deferred by destroy_pool_gpu.
inline bool pool_destroy_should_spread(bool shutting_down, bool backend_active, size_t chunk_count, size_t span_count) {
    return !shutting_down && backend_active && (chunk_count + span_count > 1);
}

// True when an interior page in [p_first + 1, p_last) was CPU-written within `window` presents of
// `cpu_stamp`. `cpu_wr_blk` holds the maximum of `cpu_wr_at` in each 64-page block, so a block whose
// maximum is zero or old is skipped as a whole.
inline bool subpage_interior_cpu_recent(const uint32_t* cpu_wr_at, const uint32_t* cpu_wr_blk,
                                        uint64_t p_first, uint64_t p_last, uint32_t cpu_stamp, uint32_t window) {
    if (p_last < p_first + 2) return false;
    for (uint64_t p = p_first + 1; p < p_last;) {
        const uint32_t bm = cpu_wr_blk[static_cast<size_t>(p >> 6)];
        if (bm == 0 || (cpu_stamp >= bm && cpu_stamp - bm > window)) {
            p = (p + 64) & ~uint64_t{63};
            continue;
        }
        const uint64_t blk_end = std::min<uint64_t>(p_last, (p + 64) & ~uint64_t{63});
        for (; p < blk_end; ++p) {
            const uint32_t w = cpu_wr_at[static_cast<size_t>(p)];
            if (w != 0 && cpu_stamp >= w && cpu_stamp - w <= window) return true;
        }
    }
    return false;
}

struct PoolImportPlan {
    uint64_t stride = 0;             // bytes between chunk starts (whole import: size)
    uint64_t overlap = 0;            // bytes a chunk overlaps the next
    bool chunked = false;            // import lazily in chunks instead of one buffer
    bool disjoint = false;           // chunks must not share host pages
    bool alignment_failed = false;   // maxBufferSize cannot hold one aligned chunk
};

// Import layout for a pool of `size` bytes under a device buffer limit. A pool larger than `limit`
// (maxBufferSize) is always split so the tail stays reachable; it is never truncated. Non-NVIDIA
// unviewed splits and mirror captures use disjoint host slices because those drivers reject
// importing the same host pages twice. `configured_overlap` is the configured import overlap, not
// derived from the adjusted stride.
inline PoolImportPlan plan_pool_import(uint64_t size, uint64_t limit, uint64_t align,
                                       uint64_t configured_stride, uint64_t configured_overlap,
                                       bool viewed, bool mirror_capture_on, bool chunk_unviewed,
                                       uint32_t vendor_id) {
    PoolImportPlan p;
    const uint64_t host_align = align ? align : 4096;
    const bool oversized = limit != 0 && size > limit;
    p.stride = configured_stride;
    if (oversized && (!p.stride || p.stride > limit)) p.stride = limit & ~(host_align - 1);
    if (oversized && p.stride == 0) {
        p.alignment_failed = true;
        return p;
    }
    p.disjoint = !viewed && (mirror_capture_on || (oversized && vendor_id != kVendorNvidia));
    p.overlap = (p.disjoint || (oversized && configured_overlap > limit - p.stride)) ? 0 : configured_overlap;
    p.chunked = oversized || ((viewed || chunk_unviewed) && p.stride && size > p.stride + p.overlap);
    return p;
}

}  // namespace nxrt::nvn::be::gpu
