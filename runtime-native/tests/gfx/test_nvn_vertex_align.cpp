// SPDX-License-Identifier: GPL-3.0-or-later
// Pure aligned-vertex-copy decisions (src/gfx/nvn/nvn_vertex_align.h): attribute-offset-only and stride/address
// misalignment, repacked offsets/stride, final attribute past stride, copy extent limits and source safety.
#include <cstdint>

#include "nvn_vertex_align.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_vertex_align)

using namespace nxrt::nvn;

namespace {
constexpr uint64_t MiB = 1ull << 20;
VertexLayoutAttr attr(uint32_t loc, uint32_t binding, uint32_t format, uint32_t offset) {
    return VertexLayoutAttr{loc, binding, format, offset};
}
}  // namespace

NXTEST(misalignment_detects_address_stride_and_attribute_offset_only) {
    constexpr uint32_t F = VK_FORMAT_R32G32B32_SFLOAT;
    const VertexLayoutAttr a[] = {attr(0, 0, F, 0)};
    CHECK(vertex_stream_misaligned(a, 1, 0, 0x1002, 12));      // address + 2
    CHECK(vertex_stream_misaligned(a, 1, 0, 0x1000, 34));      // 34-byte stride
    CHECK(!vertex_stream_misaligned(a, 1, 0, 0x1000, 12));     // aligned

    const VertexLayoutAttr offset_only[] = {attr(0, 0, F, 2)};
    CHECK(vertex_stream_misaligned(offset_only, 1, 0, 0x1000, 16));   // base and stride aligned, offset not
    const VertexLayoutAttr half[] = {attr(0, 0, VK_FORMAT_R16G16_SFLOAT, 2)};
    CHECK(!vertex_stream_misaligned(half, 1, 0, 0x1000, 12));         // 2-byte format at offset 2, stride 12: aligned
    const VertexLayoutAttr half_bad[] = {attr(0, 0, VK_FORMAT_R16G16_SFLOAT, 1)};
    CHECK(vertex_stream_misaligned(half_bad, 1, 0, 0x1000, 12));
    CHECK(!vertex_stream_misaligned(a, 1, 1, 0x1000, 12));            // another binding: this one is aligned
}

NXTEST(repack_fixes_address_stride_and_offset_and_preserves_tail_attribute) {
    constexpr uint32_t F = VK_FORMAT_R32G32B32_SFLOAT;
    // address + 2, 12-byte aligned stride: base rebased, same offset and stride is already valid.
    {
        const VertexLayoutAttr a[] = {attr(0, 0, F, 0)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1002, 12, 2048);
        CHECK(p.needed && p.possible);
        CHECK_EQ(p.attr_count, 1u);
        CHECK_EQ(p.attrs[0].new_offset, 0u);
        CHECK_EQ(p.new_stride, 12u);
        CHECK_EQ(p.max_old_end, 12ull);
        CHECK(vertex_layout_aligned(p.attrs, p.attr_count, 256, p.new_stride));
    }
    // 34-byte stride: packed to an aligned 12-byte record stride, the source tail is still accounted for.
    {
        const VertexLayoutAttr a[] = {attr(0, 0, F, 0)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1000, 34, 2048);
        CHECK(p.needed && p.possible);
        CHECK_EQ(p.new_stride, 12u);
        CHECK_EQ(p.max_old_end, 12ull);
        CHECK(vertex_layout_aligned(p.attrs, p.attr_count, 256, p.new_stride));
    }
    // Attribute-offset-only: base and stride aligned (16), offset 2. A rebase alone would leave offset 2 misaligned;
    // the plan moves the attribute to an aligned offset and records the original offset for the copy.
    {
        const VertexLayoutAttr a[] = {attr(0, 0, F, 2)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1000, 16, 2048);
        CHECK(p.needed && p.possible);
        CHECK_EQ(p.attrs[0].old_offset, 2u);
        CHECK_EQ(p.attrs[0].new_offset, 0u);
        CHECK_EQ(p.new_stride, 12u);
        CHECK(vertex_stream_misaligned(a, 1, 0, 0x1000, 16));
        CHECK(vertex_layout_aligned(p.attrs, p.attr_count, 256, p.new_stride));
        // Without the offset rewrite the unchanged attribute still fails alignment: a pure rebase is not a fix.
        const AlignedAttrOut unchanged[] = {{0, 2, 2, 12, 4}};
        CHECK(!vertex_layout_aligned(unchanged, 1, 256, 16));
    }
    // Final attribute beyond stride: two attributes, second at offset 16 with stride 12; both are copied and the
    // source span includes the last record's tail.
    {
        const VertexLayoutAttr a[] = {attr(0, 0, F, 0), attr(1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16)};
        const VertexAlignPlan p = plan_vertex_repack(a, 2, 0, 0x1002, 12, 2048);
        CHECK(p.needed && p.possible);
        CHECK_EQ(p.attr_count, 2u);
        CHECK_EQ(p.attrs[0].new_offset, 0u);
        CHECK_EQ(p.attrs[1].old_offset, 16u);
        CHECK_EQ(p.attrs[1].new_offset, 12u);
        CHECK_EQ(p.new_stride, 28u);
        CHECK_EQ(p.max_old_end, 32ull);
        CHECK(vertex_layout_aligned(p.attrs, p.attr_count, 256, p.new_stride));
        DrawReach three = draw_reach_arrays(0, 3, 0, 1);
        const VertexCopyExtent e = vertex_copy_extent(three, 0, 12, p.new_stride, p.max_old_end, p.max_new_end, 64, 1 * MiB, 2048);
        CHECK(e.ok);
        CHECK_EQ(e.records, 3ull);
        CHECK_EQ(e.source_span, 56ull);   // (3 - 1) * 12 + 32
        CHECK_EQ(e.dest_bytes, 84ull);    // 3 * 28
    }
    // Misaligned 16-bit-only formats use 2-byte alignment and a 2-byte stride multiple.
    {
        const VertexLayoutAttr a[] = {attr(0, 0, VK_FORMAT_R16G16_SFLOAT, 1)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1000, 6, 2048);
        CHECK(p.needed && p.possible);
        CHECK_EQ(p.attrs[0].new_offset, 0u);
        CHECK_EQ(p.new_stride, 4u);
        CHECK(vertex_layout_aligned(p.attrs, p.attr_count, 256, p.new_stride));
    }
}

NXTEST(repack_fails_closed_for_unsupported_and_over_limit_forms) {
    constexpr uint32_t F = VK_FORMAT_R32G32B32_SFLOAT;
    {
        const VertexLayoutAttr a[] = {attr(0, 0, F, 0)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1000, -4, 2048);
        CHECK(p.needed && !p.possible);
    }
    {
        const VertexLayoutAttr a[] = {attr(0, 0, VK_FORMAT_UNDEFINED, 0)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1002, 12, 2048);
        CHECK(!p.possible);
    }
    {
        // Aligned stream: no copy is needed.
        const VertexLayoutAttr a[] = {attr(0, 0, F, 0)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1000, 12, 2048);
        CHECK(!p.needed && !p.possible);
    }
    {
        // 16 RGBA32F attributes packed need 256 bytes; a 128-byte device limit refuses the repack instead of binding
        // a stride the device forbids (VUID-vkCmdBindVertexBuffers2-pStrides-06209).
        VertexLayoutAttr a[16];
        for (uint32_t i = 0; i < 16; ++i) a[i] = attr(i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0);
        const VertexAlignPlan p = plan_vertex_repack(a, 16, 0, 0x1002, 12, 128);
        CHECK(p.needed && !p.possible);
        CHECK(p.reason != nullptr);
    }
    {
        const VertexLayoutAttr a[] = {attr(0, 1, F, 0)};
        const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1002, 12, 2048);
        CHECK(!p.possible);
    }
}

NXTEST(copy_extent_accounts_last_record_missing_size_and_limits) {
    constexpr uint32_t F = VK_FORMAT_R32G32B32_SFLOAT;
    const VertexLayoutAttr a[] = {attr(0, 0, F, 0)};
    const VertexAlignPlan p = plan_vertex_repack(a, 1, 0, 0x1000, 34, 2048);
    CHECK(p.possible);
    DrawReach r = draw_reach_arrays(0, 6, 0, 1);
    VertexCopyExtent e = vertex_copy_extent(r, 0, 34, p.new_stride, p.max_old_end, p.max_new_end, 6 * 34, 16 * MiB, 2048);
    CHECK(e.ok);
    CHECK_EQ(e.records, 6ull);
    CHECK_EQ(e.source_span, (6 - 1) * 34ull + 12);
    CHECK_EQ(e.dest_bytes, 6 * 12ull);
    // Source bound one byte short of the last attribute: refuse rather than read past the bound source.
    e = vertex_copy_extent(r, 0, 34, p.new_stride, p.max_old_end, p.max_new_end, 5 * 34 + 11, 16 * MiB, 2048);
    CHECK(!e.ok);
    // Unknown reach copies all complete records of the bound range; a partial final record is refused explicitly.
    DrawReach unknown;
    e = vertex_copy_extent(unknown, 0, 34, p.new_stride, p.max_old_end, p.max_new_end, 3 * 34, 16 * MiB, 2048);
    CHECK(e.ok);
    CHECK_EQ(e.records, 3ull);
    CHECK_EQ(e.dest_bytes, 3 * 12ull);
    e = vertex_copy_extent(unknown, 0, 34, p.new_stride, p.max_old_end, p.max_new_end, 3 * 34 + 4, 16 * MiB, 2048);
    CHECK(!e.ok);
    // Zero-record reach still yields one record for a valid binding, and size limits refuse.
    DrawReach zero = draw_reach_arrays(0, 0, 0, 1);
    e = vertex_copy_extent(zero, 0, 12, 12, 12, 12, 12, 12, 2048);
    CHECK(e.ok);
    CHECK_EQ(e.records, 1ull);
    CHECK_EQ(e.dest_bytes, 12ull);
    e = vertex_copy_extent(r, 0, 34, p.new_stride, p.max_old_end, p.max_new_end, 6 * 34, 6 * 12 - 1, 2048);
    CHECK(!e.ok);
    e = vertex_copy_extent(r, 0, 34, p.new_stride, p.max_old_end, p.max_new_end, 6 * 34, 16 * MiB, 8);
    CHECK(!e.ok);
    // Instanced divisor uses the exact instance record count.
    DrawReach inst = draw_reach_arrays(0, 1, 0, 5);   // 5 instances
    e = vertex_copy_extent(inst, 2, 34, p.new_stride, p.max_old_end, p.max_new_end, 3 * 34, 16 * MiB, 2048);
    CHECK(e.ok);
    CHECK_EQ(e.records, 3ull);              // ceil(5 / 2)
    // Stride 0 (single record for every vertex) copies one record.
    const VertexAlignPlan p0 = plan_vertex_repack(a, 1, 0, 0x1002, 0, 2048);
    CHECK(p0.needed && p0.possible);
    CHECK_EQ(p0.new_stride, 0u);
    e = vertex_copy_extent(r, 0, 0, p0.new_stride, p0.max_old_end, p0.max_new_end, p0.max_old_end, 16 * MiB, 2048);
    CHECK(e.ok);
    CHECK_EQ(e.records, 1ull);
    CHECK_EQ(e.dest_bytes, p0.max_new_end);
}

NXTEST(source_safety_refuses_mirrored_inflight_and_unmapped_ranges) {
    VertexSourceState s;
    s.mapped_pool = true;
    CHECK(vertex_source_copy_safe(s));
    s.mirror_capture = true;
    CHECK(!vertex_source_copy_safe(s));
    s.mirror_capture = false;
    s.gpu_write_in_flight = true;
    CHECK(!vertex_source_copy_safe(s));
    s.gpu_write_in_flight = false;
    s.held_gpu_result = true;
    CHECK(!vertex_source_copy_safe(s));
    s.held_gpu_result = false;
    s.mapped_pool = false;
    CHECK(!vertex_source_copy_safe(s));
}
