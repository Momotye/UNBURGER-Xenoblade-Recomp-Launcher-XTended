// SPDX-License-Identifier: GPL-3.0-or-later
// Pure aligned-vertex-copy layout decisions (misalignment detection, repacked offsets/stride, copy extent and
// host-source safety) shared by the NVN replay and its unit tests.
#pragma once

#include <volk.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "nvn_vertex_layout.h"

namespace nxrt::nvn {

// ---- aligned vertex copy layout ---------------------------------------------------------------------------------------
struct VertexLayoutAttr {
    uint32_t location = 0;
    uint32_t binding = 0;
    uint32_t format = 0;      // VkFormat
    uint32_t offset = 0;      // byte offset inside the source record
};

struct AlignedAttrOut {
    uint32_t location = 0;
    uint32_t old_offset = 0;
    uint32_t new_offset = 0;
    uint32_t size = 0;
    uint32_t align = 0;
};

struct VertexAlignPlan {
    bool needed = false;      // at least one attribute violates the component alignment rule
    bool possible = false;    // `needed` and an aligned record layout fits the limits
    const char* reason = nullptr;
    uint32_t binding = 0;
    uint32_t new_stride = 0;  // 0 when the source stride is 0 (every vertex reads record 0)
    uint32_t attr_count = 0;
    AlignedAttrOut attrs[16] = {};
    uint64_t max_old_end = 0; // highest source byte any attribute reads inside one record
    uint64_t max_new_end = 0;
};

inline uint64_t align_up_u64(uint64_t value, uint32_t align) {
    if (align <= 1) return value;
    const uint64_t a = align;
    return (value + a - 1) / a * a;
}

// The source stream at `base_addr` with `stride` violates VUID-vkCmdDrawIndexed-None-02721 when an attribute's
// effective address is not a multiple of its component size, or the stride is not. An attribute-offset-only
// violation (base and stride aligned, offset not) is detected here and repacked to an aligned offset.
inline bool vertex_stream_misaligned(const VertexLayoutAttr* attrs, size_t count, uint32_t binding, uint64_t base_addr,
                                     int64_t stride) {
    if (stride < 0) return true;
    for (size_t i = 0; i < count; ++i) {
        if (attrs[i].binding != binding) continue;
        const uint32_t align = vertex_attr_align_bytes(attrs[i].format);
        if (!align) return true;      // unknown format: cannot prove aligned
        if (((base_addr + attrs[i].offset) % align) != 0) return true;
        if ((static_cast<uint64_t>(stride) % align) != 0) return true;
    }
    return false;
}

// An aligned copy layout for one binding. Records are repacked densely: each attribute gets an offset aligned to its
// component size (so a source offset-only error is fixed, not merely rebased) and the destination stride is aligned
// to the largest component size. The last attribute may reach past the source stride; callers account for it in the
// source span and copy its bytes too.
inline VertexAlignPlan plan_vertex_repack(const VertexLayoutAttr* attrs, size_t count, uint32_t binding, uint64_t base_addr,
                                          int64_t stride, uint32_t max_stride) {
    VertexAlignPlan p;
    p.binding = binding;
    // Collect in input order (deterministic; at most 16 attributes).
    const VertexLayoutAttr* sel[16] = {};
    size_t n = 0;
    for (size_t i = 0; i < count && n < 16; ++i)
        if (attrs[i].binding == binding) sel[n++] = &attrs[i];
    if (n == 0) {
        p.reason = "no active attributes on binding";
        return p;
    }
    uint64_t max_align = 1;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t size = vertex_attr_size_bytes(sel[i]->format);
        const uint32_t align = vertex_attr_align_bytes(sel[i]->format);
        if (!size || !align) {
            p.reason = "unsupported vertex attribute format";
            return p;
        }
        max_align = std::max<uint64_t>(max_align, align);
    }
    if (stride < 0) {
        p.needed = true;
        p.reason = "negative vertex stride";
        return p;
    }
    bool misaligned = false;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t align = vertex_attr_align_bytes(sel[i]->format);
        if (((base_addr + sel[i]->offset) % align) != 0 || (static_cast<uint64_t>(stride) % align) != 0) {
            misaligned = true;
            break;
        }
    }
    if (!misaligned) return p;
    p.needed = true;

    uint64_t cursor = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint32_t size = vertex_attr_size_bytes(sel[i]->format);
        const uint32_t align = vertex_attr_align_bytes(sel[i]->format);
        const uint64_t new_off = align_up_u64(cursor, align);
        if (new_off > 65535) {
            p.reason = "aligned attribute offset exceeds 16 bits";
            return p;
        }
        const uint64_t old_end = static_cast<uint64_t>(sel[i]->offset) + size;
        p.max_old_end = std::max(p.max_old_end, old_end);
        p.max_new_end = std::max(p.max_new_end, new_off + size);
        AlignedAttrOut& o = p.attrs[p.attr_count++];
        o.location = sel[i]->location;
        o.old_offset = sel[i]->offset;
        o.new_offset = static_cast<uint32_t>(new_off);
        o.size = size;
        o.align = align;
        cursor = new_off + size;
    }
    if (stride == 0) {
        p.new_stride = 0;
    } else {
        const uint64_t ns = align_up_u64(cursor, static_cast<uint32_t>(max_align));
        if (ns > max_stride) {
            p.reason = "aligned stride exceeds maxVertexInputBindingStride";
            return p;
        }
        p.new_stride = static_cast<uint32_t>(ns);
    }
    // Verify the result itself: every attribute must be aligned after the copy base (an upload allocation is at
    // least 16-aligned) and the new stride must be a multiple of every component size. This refuses a plan that
    // only looks fixed because the base changed while an offset remained misaligned.
    for (uint32_t i = 0; i < p.attr_count; ++i) {
        const AlignedAttrOut& o = p.attrs[i];
        if ((o.new_offset % o.align) != 0) {
            p.reason = "aligned attribute offset is still misaligned";
            return p;
        }
        if (p.new_stride && (p.new_stride % o.align) != 0) {
            p.reason = "aligned stride is still misaligned";
            return p;
        }
    }
    p.possible = true;
    return p;
}

inline bool vertex_layout_aligned(const AlignedAttrOut* attrs, uint32_t count, uint64_t base_offset, uint64_t stride) {
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t align = attrs[i].align;
        if (!align) return false;
        if (((base_offset + attrs[i].new_offset) % align) != 0) return false;
        if ((stride % align) != 0) return false;
    }
    return true;
}

struct VertexCopyExtent {
    bool ok = false;
    const char* reason = nullptr;
    uint64_t records = 0;
    uint64_t source_span = 0;   // bytes read from the source stream, from its start to the last record's last attribute
    uint64_t dest_bytes = 0;    // size of the aligned copy buffer (records * new_stride, or one record for stride 0)
};

inline uint64_t vertex_copy_records(const DrawReach& reach, uint32_t divisor, uint32_t old_stride, uint64_t available,
                                    const char* * why) {
    if (why) *why = nullptr;
    if (!reach.known) {
        if (old_stride == 0) return 1;
        if (available == 0) {
            if (why) *why = "empty source range";
            return 0;
        }
        if (available % old_stride != 0) {
            if (why) *why = "partial final record for an unknown reach";
            return 0;
        }
        const uint64_t r = available / old_stride;
        if (!r) {
            if (why) *why = "empty source range";
            return 0;
        }
        return r;
    }
    uint64_t r = 0;
    if (divisor) {
        r = reach.instances / divisor + (reach.instances % divisor != 0 ? 1 : 0);
    } else {
        r = reach.vertices;
    }
    if (r == 0) r = 1;      // keep a valid aligned binding for a zero-vertex draw
    if (old_stride == 0) r = 1;
    return r;
}

inline VertexCopyExtent vertex_copy_extent(const DrawReach& reach, uint32_t divisor, uint32_t old_stride,
                                           uint32_t new_stride, uint64_t max_old_end, uint64_t max_new_end,
                                           uint64_t available, uint64_t max_copy_bytes, uint32_t max_stride_limit) {
    VertexCopyExtent e;
    const char* why = nullptr;
    const uint64_t records = vertex_copy_records(reach, divisor, old_stride, available, &why);
    if (!records) {
        e.reason = why ? why : "no records";
        return e;
    }
    if (old_stride && records > 1 && (records - 1) > (UINT64_MAX - max_old_end) / old_stride) {
        e.reason = "source span overflow";
        return e;
    }
    const uint64_t source_span = old_stride ? (records - 1) * static_cast<uint64_t>(old_stride) + max_old_end : max_old_end;
    if (source_span > available) {
        e.reason = "attribute needs bytes past the bound source";
        return e;
    }
    if (new_stride && new_stride > max_stride_limit) {
        e.reason = "aligned stride exceeds maxVertexInputBindingStride";
        return e;
    }
    uint64_t dest = 0;
    if (old_stride == 0 || new_stride == 0) {
        dest = max_new_end;
    } else {
        if (records > UINT64_MAX / new_stride) {
            e.reason = "destination size overflow";
            return e;
        }
        dest = records * new_stride;
    }
    if (!dest || dest > max_copy_bytes) {
        e.reason = !dest ? "empty aligned copy" : "aligned copy exceeds size limit";
        return e;
    }
    e.ok = true;
    e.records = records;
    e.source_span = source_span;
    e.dest_bytes = dest;
    return e;
}

// Source safety flags used before reading host pool bytes: the range can be copied only when it is in a
// mapped non-virtual pool, no GPU write is in flight, no held compute result is newer in the mirror copy, and a
// mirror capture does not own the pool bytes.
struct VertexSourceState {
    bool mapped_pool = false;
    bool mirror_capture = false;
    bool held_gpu_result = false;
    bool gpu_write_in_flight = false;
};
inline bool vertex_source_copy_safe(const VertexSourceState& s, const char** why = nullptr) {
    if (!s.mapped_pool) { if (why) *why = "source is not a mapped non-virtual pool range"; return false; }
    if (s.mirror_capture) { if (why) *why = "mirror capture owns the pool bytes"; return false; }
    if (s.gpu_write_in_flight) { if (why) *why = "a GPU write to the source is in flight"; return false; }
    if (s.held_gpu_result) { if (why) *why = "a held GPU result is newer than the pool bytes"; return false; }
    if (why) *why = nullptr;
    return true;
}

}  // namespace nxrt::nvn
