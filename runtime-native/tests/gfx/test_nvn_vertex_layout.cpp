// SPDX-License-Identifier: GPL-3.0-or-later
// Pure bounded mirror-window decisions (src/gfx/nvn/nvn_vertex_layout.h): draw reach, stream required bytes,
// window fit at offsets/chunk/pool tails, attribute sizes/alignments and integer overflow/unknown reach.
#include <cstdint>

#include "nvn_vertex_layout.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_vertex_layout)

using namespace nxrt::nvn;

namespace {
constexpr uint64_t KiB = 1ull << 10;
constexpr uint64_t MiB = 1ull << 20;
constexpr uint64_t kWindow = kMirrorVertexWindowBytes;

VertexReachAttr rattr(uint32_t binding, uint32_t format, uint32_t offset) {
    return VertexReachAttr{binding, format, offset};
}
}  // namespace

NXTEST(draw_reach_arrays_and_elements_are_exact_or_unknown) {
    DrawReach a = draw_reach_arrays(4, 6, 2, 3);
    CHECK(a.known);
    CHECK_EQ(a.vertices, 10ull);
    CHECK_EQ(a.instances, 5ull);
    DrawReach empty = draw_reach_arrays(100, 0, 0, 0);
    CHECK(empty.known);
    CHECK_EQ(empty.vertices, 0ull);
    CHECK_EQ(empty.instances, 1ull);   // NVN/Vulkan draw uses max(1, instance_count)

    DrawReach e1 = draw_reach_elements(1, -10, 0, 1, 6);
    CHECK(e1.known);
    CHECK_EQ(e1.vertices, 246ull);      // 0xff - 10 + 1
    DrawReach e2 = draw_reach_elements(2, 16, 1, 2, 6);
    CHECK(e2.known);
    CHECK_EQ(e2.vertices, uint64_t(0xffff) + 16 + 1);
    CHECK_EQ(e2.instances, 3ull);
    DrawReach neg = draw_reach_elements(1, -300, 0, 1, 6);
    CHECK(neg.known);
    CHECK_EQ(neg.vertices, 0ull);
    DrawReach zero = draw_reach_elements(4, 0, 0, 1, 0);
    CHECK(zero.known);                  // zero indices draw nothing even with 32-bit indices
    CHECK_EQ(zero.vertices, 0ull);
    DrawReach i32 = draw_reach_elements(4, 0, 0, 1, 6);
    CHECK(!i32.known);                  // 32-bit indices are never truncated to a guessed maximum
    CHECK(!draw_reach_elements(3, 0, 0, 1, 6).known);
}

NXTEST(stream_required_bytes_handles_stride_offsets_instances_and_overflow) {
    const VertexReachAttr attrs[] = {rattr(0, VK_FORMAT_R32G32B32_SFLOAT, 0)};
    uint64_t need = 0;
    DrawReach r = draw_reach_arrays(0, 6, 0, 1);
    CHECK(vertex_stream_required_bytes(attrs, 1, 0, 12, 0, r, &need));
    CHECK_EQ(need, 72ull);              // (6 - 1) * 12 + 12
    DrawReach r2 = draw_reach_arrays(5, 3, 0, 1);
    CHECK(vertex_stream_required_bytes(attrs, 1, 0, 12, 0, r2, &need));
    CHECK_EQ(need, 96ull);              // reaches vertices 5..7: (8 - 1) * 12 + 12
    CHECK(!vertex_stream_required_bytes(attrs, 1, 1, 12, 0, r, &need));   // no active attr on binding 1
    CHECK(!vertex_stream_required_bytes(attrs, 1, 0, 12, 0, DrawReach{}, &need));   // unknown reach is not 0
    DrawReach none = draw_reach_arrays(0, 0, 0, 1);
    CHECK(vertex_stream_required_bytes(attrs, 1, 0, 12, 0, none, &need));
    CHECK_EQ(need, 0ull);

    // Instances: base_instance is included; ceil((base + max(1, count)) / divisor), not a guessed +1 record.
    DrawReach inst = draw_reach_arrays(0, 0, 1, 4);   // instances 1..5 fetched, divisor 2 -> records 3
    CHECK(vertex_stream_required_bytes(attrs, 1, 0, 16, 2, inst, &need));
    CHECK_EQ(need, 44ull);              // (3 - 1) * 16 + 12
    const VertexReachAttr ra[] = {rattr(0, VK_FORMAT_R32G32B32_SFLOAT, 20)};
    DrawReach two = draw_reach_arrays(0, 2, 0, 1);
    CHECK(vertex_stream_required_bytes(ra, 1, 0, 12, 0, two, &need));
    CHECK_EQ(need, 44ull);              // final attribute past stride: (2 - 1) * 12 + 20 + 12

    // Overflow and unknown formats fail closed.
    DrawReach huge = draw_reach_arrays(0xffffffffu, 0xffffffffu, 0, 1);
    CHECK(!vertex_stream_required_bytes(attrs, 1, 0, 0x7fffffffffffffffll, 0, huge, &need));
    const VertexReachAttr bad[] = {rattr(0, 0xdeadbeefu, 0)};
    CHECK(!vertex_stream_required_bytes(bad, 1, 0, 12, 0, r, &need));
}

NXTEST(mirror_window_fits_dynamic_cap_granule_overlap_and_tails) {
    const uint64_t pool = 320 * MiB, pages = pool / 4096;
    MirrorWindowWhy why = MirrorWindowWhy::NotRequested;
    // 100 MiB fits the 128 MiB large-card cap: no window, so the existing XB3 100 MiB coverage stays.
    CHECK_EQ(mirror_window_decision(100 * MiB, 4 * MiB, true, 128 * MiB, 0x3d0, pool, pages, 0, 140 * MiB, &why), 0ull);
    CHECK(why == MirrorWindowWhy::NotOversized);
    // Oversized on the 64 MiB cap: a known reach <= 16 MiB fits one 32 MiB chunk with 12 MiB overlap at 0x3d0.
    CHECK_EQ(mirror_window_decision(100 * MiB, 48 * KiB, true, 64 * MiB, 0x3d0, pool, pages, 0, 44 * MiB, &why), kWindow);
    CHECK(why == MirrorWindowWhy::Cut);
    // A 16 MiB window in chunk 1 [32, 60): offset 38 MiB ends at 54 MiB and fits; offset 44 MiB + 1 crosses the
    // chunk tail; offset 44 MiB ends exactly at 60 MiB.
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow, true, 64 * MiB, 34 * MiB, 64 * MiB, 64 * MiB / 4096,
                                    32 * MiB, 60 * MiB), kWindow);
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow, true, 64 * MiB, 38 * MiB, 64 * MiB, 64 * MiB / 4096,
                                    32 * MiB, 60 * MiB), kWindow);
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow, true, 64 * MiB, 44 * MiB + 1, 64 * MiB, 64 * MiB / 4096,
                                    32 * MiB, 60 * MiB), 0ull);
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow, true, 64 * MiB, 44 * MiB, 64 * MiB, 64 * MiB / 4096,
                                    32 * MiB, 60 * MiB), kWindow);
    // Reach larger than the window, unknown reach, and a cap below 16 MiB refuse the window.
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow + 1, true, 64 * MiB, 0, pool, pages, 0, 44 * MiB), 0ull);
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow, false, 64 * MiB, 0, pool, pages, 0, 44 * MiB), 0ull);
    CHECK_EQ(mirror_window_decision(100 * MiB, kWindow, true, 4 * MiB, 0, pool, pages, 0, 16 * MiB), 0ull);
    // Pool tail and page table.
    CHECK_EQ(mirror_window_decision(100 * MiB, KiB, true, 64 * MiB, 15 * MiB, 16 * MiB, 16 * MiB / 4096,
                                    0, 16 * MiB), 0ull);   // window crosses pool end
    CHECK_EQ(mirror_window_decision(100 * MiB, KiB, true, 64 * MiB, 4096, 16 * MiB, 4,
                                    0, 16 * MiB), 0ull);   // first page 1, last page past a 4-page mirror table
    CHECK_EQ(mirror_window_decision(100 * MiB, KiB, true, 64 * MiB, 0, 16 * MiB, 16 * MiB / 4096,
                                    0, 16 * MiB, &why), kWindow);
    CHECK(why == MirrorWindowWhy::Cut);
}

NXTEST(vertex_formats_have_component_sizes_and_alignments) {
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_R8G8B8A8_UNORM), 4u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_R8G8B8A8_UNORM), 1u);
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_R16G16B16A16_SFLOAT), 8u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_R16G16B16A16_SFLOAT), 2u);
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_R32G32B32_SFLOAT), 12u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_R32G32B32_SFLOAT), 4u);
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_R32G32B32A32_SFLOAT), 16u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_R32G32B32A32_SFLOAT), 4u);
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_A2B10G10R10_UNORM_PACK32), 4u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_A2B10G10R10_UNORM_PACK32), 4u);
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_B10G11R11_UFLOAT_PACK32), 4u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_B10G11R11_UFLOAT_PACK32), 4u);
    CHECK_EQ(vertex_attr_size_bytes(VK_FORMAT_UNDEFINED), 0u);
    CHECK_EQ(vertex_attr_align_bytes(VK_FORMAT_UNDEFINED), 0u);
}
