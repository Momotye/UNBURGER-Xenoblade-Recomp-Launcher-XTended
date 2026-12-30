// SPDX-License-Identifier: GPL-3.0-or-later
// Pool import / destruction policy and live Vulkan external-host-memory re-import tests (issues #162, #163).
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdlib>
#endif

#include "nvn_bind_plan.h"
#include "nvn_core.h"
#include "nvn_enums.h"
#include "nvn_gpu.h"
#include "nvn_gpu_internal.h"
#include "nvn_pool_policy.h"
#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_pool_import)

using nxrt::gfx::Device;
using nxrt::gfx::DeviceDesc;
using nxrt::gfx::ValidationStats;
using nxrt::nvn::be::MemoryPool;
using nxrt::nvn::be::Ref;
using nxrt::nvn::be::pool_register;
using nxrt::nvn::be::pool_unregister;
namespace gpu = nxrt::nvn::be::gpu;

namespace {

constexpr uint64_t MiB = 1ull << 20;

struct Rig {
    std::unique_ptr<Device> dev;
    uint64_t baseline_allocs = 0;
};

bool bring_up(Rig& r) {
    DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    if (!r.dev) {
        std::printf("    device: %s\n", err.c_str());
        return false;
    }
    CHECK(r.dev->validation_enabled());
    r.baseline_allocs = r.dev->memory_stats().allocations;
    if (!gpu::init_for_test(*r.dev, nullptr)) {
        std::printf("    back end did not start\n");
        return false;
    }
    return true;
}

void teardown(Rig& r) {
    if (!r.dev) return;
    gpu::finish();
    gpu::run_on_render_thread([] { gpu::flush_deferred_destroys(); });
    gpu::shutdown_for_test();
    const ValidationStats v = r.dev->validation_stats();
    std::printf("    validation: %llu errors, %llu warnings\n",
                static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings));
    if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    CHECK_EQ(r.dev->memory_stats().allocations, r.baseline_allocs);
    r.dev.reset();
}

void* alloc_page_aligned(size_t bytes) {
#ifdef _WIN32
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = nullptr;
    if (posix_memalign(&p, 4096, bytes) != 0) return nullptr;
    std::memset(p, 0, bytes);
    return p;
#endif
}

void free_page_aligned(void* p) {
    if (!p) return;
#ifdef _WIN32
    VirtualFree(p, 0, MEM_RELEASE);
#else
    std::free(p);
#endif
}

}  // namespace

NXTEST(chunk_unviewed_auto_enables_for_nvidia_and_mirror_capture) {
    // NVIDIA always allows unviewed chunking (even without mirror_capture).
    CHECK(gpu::pool_chunk_unviewed_auto(0x10DE, false));
    CHECK(gpu::pool_chunk_unviewed_auto(0x10DE, true));
    // Non-NVIDIA (AMD 0x1002, Intel 0x8086) enables disjoint unviewed chunking when mirror_capture is active,
    // staying whole-pool when mirror_capture is off.
    CHECK(!gpu::pool_chunk_unviewed_auto(0x1002, false));
    CHECK(gpu::pool_chunk_unviewed_auto(0x1002, true));
    CHECK(!gpu::pool_chunk_unviewed_auto(0x8086, false));
    CHECK(gpu::pool_chunk_unviewed_auto(0x8086, true));
}

NXTEST(mirror_bind_policy_scales_large_cards_and_fits_100mib_vertex_buffer) {
    constexpr uint64_t GiB = 1ull << 30;
    CHECK_EQ(gpu::mirror_bind_limit_bytes(8 * GiB, -1), 64 * MiB);
    CHECK_EQ(gpu::mirror_bind_limit_bytes(12 * GiB, -1), 128 * MiB);
    CHECK_EQ(gpu::mirror_bind_limit_bytes(16 * GiB, -1), 128 * MiB);
    CHECK_EQ(gpu::mirror_bind_limit_bytes(16 * GiB, 64), 64 * MiB);
    CHECK_EQ(gpu::mirror_bind_limit_bytes(16 * GiB, 192), 192 * MiB);
    CHECK_EQ(gpu::mirror_bind_limit_bytes(16 * GiB, 0), 4 * MiB);      // clamped lower bound
    const uint64_t base = 32 * MiB;
    CHECK_EQ(gpu::mirror_chunk_granule_bytes(base, 16 * GiB, 320 * MiB, -1), 128 * MiB);
    CHECK_EQ(gpu::mirror_chunk_granule_bytes(base, 8 * GiB, 320 * MiB, -1), base);
    CHECK_EQ(gpu::mirror_chunk_granule_bytes(base, 16 * GiB, 128 * MiB, -1), base);
    CHECK_EQ(gpu::mirror_chunk_granule_bytes(base, 16 * GiB, 320 * MiB, 64), base);
    CHECK_EQ(gpu::mirror_chunk_granule_bytes(64 * MiB, 16 * GiB, 320 * MiB, -1), 128 * MiB);
    // XB3: a 104,857,600 B vertex buffer at pool offset 0x3d0 of a 320 MiB pool fits one 128 MiB chunk with 12 MiB overlap.
    const uint64_t pool = 335544320ull, npages = pool / 4096;
    const uint64_t gran = gpu::mirror_chunk_granule_bytes(base, 16 * GiB, pool, -1);
    const uint64_t max_pages = gpu::mirror_bind_limit_bytes(16 * GiB, -1) / 4096;
    struct AllChunks {
        bool operator()(uint64_t) const { return true; }
    };
    const auto fit = nxrt::nvn::plan_bind(0x3d0, 104857600ull, 0, pool, npages, 4096, gran, 12 * MiB, max_pages, AllChunks{});
    CHECK_EQ(static_cast<int>(fit.escape), static_cast<int>(nxrt::nvn::BindEscape::None));
    CHECK_EQ(fit.chunk, static_cast<size_t>(0));
    CHECK_EQ(fit.size, 104857600ull);
    // The original 64 MiB cap / 32 MiB granule still rejects it, which is what mirror_max_bind_mb = 64 restores.
    const auto old = nxrt::nvn::plan_bind(0x3d0, 104857600ull, 0, pool, npages, 4096, base, 12 * MiB, (64 * MiB) / 4096, AllChunks{});
    CHECK_EQ(old.escape, nxrt::nvn::BindEscape::TooBig);
}

NXTEST(span_overlap_guard_blocks_amd_when_chunk_imported) {
    const std::vector<bool> imported = {true, false, false, true};
    auto has_chunk = [&](size_t k) { return k < imported.size() && imported[k]; };
    const uint64_t stride = 32 * MiB;

    // Disjoint AMD span touching chunk 0 (imported) or chunk 3 (imported) must be skipped to avoid -1000072003.
    CHECK(gpu::pool_span_overlaps_disjoint_chunk(false, stride, stride, 0x1002, 0, 2 * stride, imported.size(), has_chunk));
    CHECK(gpu::pool_span_overlaps_disjoint_chunk(false, stride, stride, 0x1002, 2 * stride, 4 * stride, imported.size(), has_chunk));
    // Non-overlapping span across untouched chunks [1, 3) is allowed.
    CHECK(!gpu::pool_span_overlaps_disjoint_chunk(false, stride, stride, 0x1002, stride, 3 * stride, imported.size(), has_chunk));
    // Intel obeys the same disjoint guard.
    CHECK(gpu::pool_span_overlaps_disjoint_chunk(false, stride, stride, 0x8086, 0, 2 * stride, imported.size(), has_chunk));
    // NVIDIA, viewed pools (private section views), and overlapping-chunk mode do not trip the guard.
    CHECK(!gpu::pool_span_overlaps_disjoint_chunk(false, stride, stride, 0x10DE, 0, 2 * stride, imported.size(), has_chunk));
    CHECK(!gpu::pool_span_overlaps_disjoint_chunk(true, stride, stride, 0x1002, 0, 2 * stride, imported.size(), has_chunk));
    CHECK(!gpu::pool_span_overlaps_disjoint_chunk(false, stride + 8 * MiB, stride, 0x1002, 0, 2 * stride, imported.size(), has_chunk));
}

NXTEST(destroy_spread_skips_single_chunk_pool) {
    CHECK(!gpu::pool_destroy_should_spread(false, true, 0, 0));
    CHECK(!gpu::pool_destroy_should_spread(false, true, 1, 0));
    CHECK(!gpu::pool_destroy_should_spread(false, true, 0, 1));
    CHECK(gpu::pool_destroy_should_spread(false, true, 2, 0));
    CHECK(gpu::pool_destroy_should_spread(false, true, 1, 1));
    CHECK(!gpu::pool_destroy_should_spread(true, true, 4, 2));
    CHECK(!gpu::pool_destroy_should_spread(false, false, 4, 2));
}

NXTEST(range_crosses_chunk_detects_disjoint_and_film_boundaries) {
    const uint64_t stride = 32 * MiB;
    const uint64_t overlap = 8 * MiB;
    const uint64_t pool_size = 1024 * MiB;

    // Wholly inside chunk 0 or fitting inside the 8 MiB overlap tail when chunks overlap.
    CHECK(!gpu::pool_range_crosses_chunk(0, 16 * MiB, stride, stride, pool_size));
    CHECK(!gpu::pool_range_crosses_chunk(stride - 4096, 4096, stride, stride, pool_size));
    CHECK(!gpu::pool_range_crosses_chunk(stride - 4 * MiB, 8 * MiB, stride, stride + overlap, pool_size));
    // Longer than the 8 MiB overlap crosses even with overlapping chunks.
    CHECK(gpu::pool_range_crosses_chunk(stride - 4 * MiB, 16 * MiB, stride, stride + overlap, pool_size));

    // Disjoint chunks (clen == stride): crossing the 32 MiB boundary is detected, including XC2's 3840x2160
    // RGBA8 film texture storage at offset 0x0AB5A000 (+0x01FE0000 -> 0x0CB3A000 across 0x0C000000).
    CHECK(gpu::pool_range_crosses_chunk(stride - 4096, 8192, stride, stride, pool_size));
    CHECK(gpu::pool_range_crosses_chunk(0x0AB5A000ull, 0x01FE0000ull, stride, stride, pool_size));
    CHECK(!gpu::pool_range_crosses_chunk(0x0A000000ull, 0x01FE0000ull, stride, stride, pool_size));

    // Zero size, zero stride, or out-of-bounds ranges return false (handled as unresolved elsewhere).
    CHECK(!gpu::pool_range_crosses_chunk(0, 0, stride, stride, pool_size));
    CHECK(!gpu::pool_range_crosses_chunk(0, 4096, 0, 0, pool_size));
    CHECK(!gpu::pool_range_crosses_chunk(pool_size, 4096, stride, stride, pool_size));
    CHECK(!gpu::pool_range_crosses_chunk(pool_size - 4096, 8192, stride, stride, pool_size));
}

NXTEST(oversized_pool_import_plan_splits_and_never_truncates) {
    constexpr uint64_t stride = 32 * MiB;
    constexpr uint64_t overlap = 8 * MiB;
    constexpr uint64_t align = 4096;
    constexpr uint64_t limit = 2048 * MiB;

    // A viewed pool larger than one chunk keeps its overlap and lazy chunking.
    {
        const auto p = gpu::plan_pool_import(1024 * MiB, limit, align, stride, overlap, true, false, true, 0x1002);
        CHECK(!p.alignment_failed);
        CHECK_EQ(p.stride, stride);
        CHECK_EQ(p.overlap, overlap);
        CHECK(!p.disjoint);
        CHECK(p.chunked);
    }
    // A pool larger than maxBufferSize is split even with chunking otherwise off, and non-NVIDIA unviewed splits are disjoint.
    {
        const auto p = gpu::plan_pool_import(3000 * MiB, limit, align, 0, 0, false, false, false, 0x1002);
        CHECK(!p.alignment_failed);
        CHECK_EQ(p.stride, limit);
        CHECK_EQ(p.overlap, 0ull);
        CHECK(p.disjoint);
        CHECK(p.chunked);
    }
    // An oversized NVIDIA unviewed pool may keep overlapping imports when the overlap fits the device limit.
    {
        const auto p = gpu::plan_pool_import(3000 * MiB, limit, align, stride, overlap, false, false, false, 0x10DE);
        CHECK(!p.alignment_failed);
        CHECK_EQ(p.stride, stride);
        CHECK_EQ(p.overlap, overlap);
        CHECK(!p.disjoint);
        CHECK(p.chunked);
    }
    // When the configured stride exceeds maxBufferSize, the stride drops to the limit and the overlap is removed.
    {
        const uint64_t small_limit = 24 * MiB;
        const auto p = gpu::plan_pool_import(100 * MiB, small_limit, align, stride, overlap, true, false, false, 0x1002);
        CHECK(!p.alignment_failed);
        CHECK_EQ(p.stride, small_limit);
        CHECK_EQ(p.overlap, 0ull);
        CHECK(p.chunked);
    }
    // maxBufferSize below the host import alignment fails closed instead of truncating.
    {
        const auto p = gpu::plan_pool_import(1 * MiB, 4096, 8192, stride, overlap, true, false, true, 0x1002);
        CHECK(p.alignment_failed);
        CHECK_EQ(p.stride, 0ull);
        CHECK(!p.chunked);
    }
    // Mirror capture keeps unviewed imports disjoint regardless of the vendor.
    {
        const auto p = gpu::plan_pool_import(512 * MiB, limit, align, stride, overlap, false, true, true, 0x10DE);
        CHECK(!p.alignment_failed);
        CHECK(p.disjoint);
        CHECK_EQ(p.overlap, 0ull);
        CHECK(p.chunked);
    }
    // A normal small unviewed pool stays a whole import when chunking is disabled for it.
    {
        const auto p = gpu::plan_pool_import(16 * MiB, limit, align, stride, overlap, false, false, false, 0x8086);
        CHECK(!p.alignment_failed);
        CHECK(!p.disjoint);
        CHECK(!p.chunked);
        CHECK_EQ(p.overlap, overlap);
    }
}

NXTEST(subpage_interior_cpu_recent_skips_clean_64_page_blocks) {
    constexpr uint32_t kWindow = 8;
    constexpr uint32_t kNow = 100;
    constexpr size_t kPages = 256;
    std::vector<uint32_t> at(kPages, 0);
    std::vector<uint32_t> blk((kPages + 63) / 64, 0);
    auto mark = [&](size_t p, uint32_t stamp) {
        at[p] = stamp;
        const size_t b = p >> 6;
        if (stamp > blk[b]) blk[b] = stamp;
    };
    // A recent write in an interior page is found through clean surrounding blocks.
    mark(130, kNow - 2);
    CHECK(gpu::subpage_interior_cpu_recent(at.data(), blk.data(), 0, 240, kNow, kWindow));
    // The same write in the boundary page is outside the interior range.
    CHECK(!gpu::subpage_interior_cpu_recent(at.data(), blk.data(), 130, 240, kNow, kWindow));
    // Stale block maxima skip whole blocks without finding a recent page.
    at[130] = kNow - 20;
    blk[2] = kNow - 20;
    CHECK(!gpu::subpage_interior_cpu_recent(at.data(), blk.data(), 0, 240, kNow, kWindow));
    // A recent write after a clean block is found inside the dirty block.
    mark(65, kNow);
    CHECK(gpu::subpage_interior_cpu_recent(at.data(), blk.data(), 1, 130, kNow, kWindow));
    // A boundary-page write alone does not count; a following interior write does.
    std::vector<uint32_t> edge_at(kPages, 0);
    std::vector<uint32_t> edge_blk((kPages + 63) / 64, 0);
    edge_at[64] = kNow;
    edge_blk[1] = kNow;
    CHECK(!gpu::subpage_interior_cpu_recent(edge_at.data(), edge_blk.data(), 64, 66, kNow, kWindow));
    edge_at[65] = kNow;
    CHECK(gpu::subpage_interior_cpu_recent(edge_at.data(), edge_blk.data(), 64, 67, kNow, kWindow));
}

// Production Linux heap path: heap_create(auto) builds a SEC_RESERVE memfd section on native Linux and imports go
// through heap_private_view (a shared view of that section). The heap is created before the Vulkan device here as
// a shared-section control separate from the device-first startup order tests.
NXTEST(production_heap_section_pool_import) {
    nxrt::mem::shutdown();
    nxrt::config_set("memory", "heap_section", "auto");
    CHECK(nxrt::mem::init());
    constexpr uint64_t kHeapBytes = 16 * MiB;
    CHECK(nxrt::mem::heap_create(kHeapBytes));
    const bool section = nxrt::mem::heap_has_section();
    std::printf("    heap: %s, reserved %llu MiB\n", section ? "shared section" : "private memory",
                static_cast<unsigned long long>(nxrt::mem::heap_reserved() >> 20));
    CHECK(nxrt::mem::heap_commit(0, kHeapBytes));
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        nxrt::mem::shutdown();
        return;
    }
    const std::string device = r.dev->properties().deviceName;
    std::printf("    device: %s (vendor 0x%04x), external_memory_host %d\n", device.c_str(),
                static_cast<unsigned>(r.dev->properties().vendorID), r.dev->features().external_memory_host ? 1 : 0);
    if (!r.dev->features().external_memory_host) {
        teardown(r);
        nxrt::mem::shutdown();
        nxtest::skip("VK_EXT_external_memory_host is not available on this GPU");
        return;
    }
    Ref<MemoryPool> p(new MemoryPool());
    p->base = reinterpret_cast<uint8_t*>(nxrt::mem::kHeapBase);
    p->gpu_base = nxrt::mem::kHeapBase;
    p->size = kHeapBytes;
    p->flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED;
    pool_register(p.get());
    gpu::BufRef resolved;
    gpu::BufRef read_ref;
    VkBuffer dummy = VK_NULL_HANDLE;
    gpu::run_on_render_thread([&] {
        dummy = gpu::dummy_buffer();
        resolved = gpu::resolve_buffer(p->gpu_base, 4096);
        read_ref = gpu::resolve_read(p->gpu_base, 4096, gpu::kReadVertex);
    });
    const auto st = nxrt::nvn::backend_stats();
    std::printf("    import: ok %d, dummy %d, imports %llu, unresolved %llu, read ok %d dummy %d\n", resolved.ok ? 1 : 0,
                resolved.buffer == dummy ? 1 : 0, static_cast<unsigned long long>(gpu::pool_imports()),
                static_cast<unsigned long long>(st.unresolved_addresses), read_ref.ok ? 1 : 0,
                read_ref.buffer == dummy ? 1 : 0);
    CHECK(resolved.ok);
    CHECK(resolved.buffer != VK_NULL_HANDLE && resolved.buffer != dummy);
    CHECK_EQ(resolved.offset, 0ull);
    CHECK_EQ(resolved.avail, static_cast<VkDeviceSize>(kHeapBytes));
    CHECK_EQ(st.unresolved_addresses, 0ull);
    CHECK(read_ref.buffer != VK_NULL_HANDLE && read_ref.buffer != dummy);
    pool_unregister(p.get());
    p->dead.store(true);
    p = Ref<MemoryPool>();
    teardown(r);
    nxrt::mem::shutdown();
}

NXTEST(import_retry_waits_for_a_later_submission) {
    CHECK(!gpu::import_retry_ready(false, 0, 0));
    CHECK(!gpu::import_retry_ready(true, 0, 0));
    CHECK(!gpu::import_retry_ready(true, 7, 7));
    CHECK(gpu::import_retry_ready(true, 7, 8));
    CHECK(!gpu::import_retry_ready(false, 7, 8));
}

NXTEST(flush_deferred_destroys_drains_chained_closures_and_is_noop_off_render_thread) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    std::atomic<int> stage1{0};
    std::atomic<int> stage2{0};
    gpu::defer_destroy([&] {
        stage1.fetch_add(1);
        gpu::defer_destroy([&] { stage2.fetch_add(1); });
    });

    // Calling outside the render thread must safely no-op without deadlocking.
    CHECK(!gpu::flush_deferred_destroys());
    CHECK_EQ(stage1.load(), 0);
    CHECK_EQ(stage2.load(), 0);

    // Calling on the render thread drains both the outer closure and the closure it chained.
    bool drained = false, failed = true, retained = true;
    gpu::run_on_render_thread([&] {
        drained = gpu::flush_deferred_destroys(&failed, &retained);
        CHECK(gpu::flush_deferred_destroys(&failed, &retained));
        CHECK(!failed);
        CHECK(!retained);
    });
    CHECK(drained);
    CHECK_EQ(stage1.load(), 1);
    CHECK_EQ(stage2.load(), 1);
    teardown(r);
}

NXTEST(flush_deferred_destroys_keeps_what_the_recording_may_use) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    std::atomic<int> freed{0};
    bool all_freed = true;
    bool failed = true, retained = false;
    int freed_while_recording = -1;
    gpu::run_frame_sync([&](gpu::Frame&) {
        gpu::defer_destroy([&] { freed.fetch_add(1); });   // an image the commands recorded so far draw into
        all_freed = gpu::flush_deferred_destroys(&failed, &retained);
        freed_while_recording = freed.load();
    });
    CHECK(!all_freed);
    CHECK(!failed);
    CHECK(retained);
    CHECK_EQ(freed_while_recording, 0);
    CHECK_EQ(freed.load(), 1);
    teardown(r);
}

NXTEST(flush_deferred_destroys_flushes_a_batched_serial_before_freeing) {
    nxrt::config_set("nvn", "submit_batch", "frame");
    Rig r;
    if (!bring_up(r)) {
        nxrt::config_clear();
        CHECK(false);
        return;
    }
    std::atomic<int> freed{0};
    bool all_freed = false;
    bool failed = true, retained = true;
    uint64_t serial = 0;
    gpu::run_on_render_thread([&] {
        serial = gpu::submit({});
        gpu::defer_destroy([&] { freed.fetch_add(1); });
        all_freed = gpu::flush_deferred_destroys(&failed, &retained);
    });
    CHECK(serial > 0);
    CHECK(all_freed);
    CHECK(!failed);
    CHECK(!retained);
    CHECK_EQ(freed.load(), 1);
    teardown(r);
    nxrt::config_clear();
}

NXTEST(overlapping_pool_import_refusal_retries_in_a_later_submission) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    if (!r.dev->features().external_memory_host) {
        teardown(r);
        nxtest::skip("VK_EXT_external_memory_host is not available on this GPU");
        return;
    }
    constexpr size_t kBytes = 64 * 1024;
    void* mem = alloc_page_aligned(kBytes);
    CHECK(mem != nullptr);
    if (!mem) {
        teardown(r);
        return;
    }
    const uint64_t addr = reinterpret_cast<uint64_t>(mem);
    auto make_pool = [&](const char* name) {
        Ref<MemoryPool> p(new MemoryPool());
        p->base = static_cast<uint8_t*>(mem);
        p->gpu_base = addr;
        p->size = kBytes;
        p->flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED;
        pool_register(p.get());
        (void)name;
        return p;
    };
    Ref<MemoryPool> first = make_pool("first");
    Ref<MemoryPool> second = make_pool("second");
    gpu::BufRef r1, r2;
    VkBuffer dummy = VK_NULL_HANDLE;
    gpu::run_frame_sync([&](gpu::Frame&) {
        dummy = gpu::dummy_buffer();
        r1 = gpu::resolve_buffer(addr, 4096);
        r2 = gpu::resolve_buffer(addr, 4096);
    });
    CHECK(r1.ok && r1.buffer != dummy);
    if (r2.ok && r2.buffer != dummy) {
        std::printf("    driver accepted the overlapping host import; next-submission retry not needed here\n");
    } else {
        std::printf("    overlapping host import refused; retrying after the first pool is released\n");
        pool_unregister(first.get());
        first->dead.store(true);
        first = Ref<MemoryPool>();
        gpu::run_on_render_thread([] { gpu::flush_deferred_destroys(); });
        gpu::BufRef retry;
        VkBuffer dummy2 = VK_NULL_HANDLE;
        gpu::run_frame_sync([&](gpu::Frame&) {
            dummy2 = gpu::dummy_buffer();
            retry = gpu::resolve_buffer(addr, 4096);
        });
        CHECK(retry.ok);
        CHECK(retry.buffer != VK_NULL_HANDLE && retry.buffer != dummy2);
    }
    if (first) {
        pool_unregister(first.get());
        first->dead.store(true);
        first = Ref<MemoryPool>();
    }
    pool_unregister(second.get());
    second->dead.store(true);
    second = Ref<MemoryPool>();
    teardown(r);
    free_page_aligned(mem);
}

NXTEST(same_host_va_pool_reimport_succeeds_without_dummy_fallback) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    if (!r.dev->features().external_memory_host) {
        teardown(r);
        nxtest::skip("VK_EXT_external_memory_host is not available on this GPU");
        return;
    }

    constexpr size_t kBytes = 64 * 1024;
    void* mem = alloc_page_aligned(kBytes);
    CHECK(mem != nullptr);
    if (!mem) {
        teardown(r);
        return;
    }

    const uint64_t addr = reinterpret_cast<uint64_t>(mem);
    for (int iter = 0; iter < 3; ++iter) {
        Ref<MemoryPool> p(new MemoryPool());
        p->base = static_cast<uint8_t*>(mem);
        p->gpu_base = addr;
        p->size = kBytes;
        p->flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED;
        pool_register(p.get());

        gpu::BufRef resolved;
        VkBuffer dummy = VK_NULL_HANDLE;
        gpu::run_on_render_thread([&] {
            dummy = gpu::dummy_buffer();
            resolved = gpu::resolve_buffer(addr, 4096);
        });
        CHECK(resolved.ok);
        CHECK(resolved.buffer != VK_NULL_HANDLE);
        CHECK(resolved.buffer != dummy);
        CHECK_EQ(resolved.offset, 0ull);
        CHECK_EQ(resolved.avail, static_cast<VkDeviceSize>(kBytes));

        pool_unregister(p.get());
        p->dead.store(true);
        // Drop the pool immediately before the next same-VA iteration without manually calling gpu::finish()
        // so deferred pool teardown + render-thread flush/retry paths are exercised cleanly.
        p = Ref<MemoryPool>();
    }

    teardown(r);
    free_page_aligned(mem);
}

NXTEST(oversized_pool_copies_split_nv12_frame_to_tail) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        return;
    }
    constexpr size_t bytes = 0xa031c000ull;
    constexpr size_t frame = 0xbdd800;
    constexpr size_t start = 0x1f68100;
    constexpr size_t tail = 0x80000000ull;
    const auto limit = r.dev->limits_ext().max_buffer_size;
    std::printf("    GPU %s, maxBufferSize %llu\n", r.dev->properties().deviceName, static_cast<unsigned long long>(limit));
    if (!r.dev->features().external_memory_host || !limit || limit >= bytes) {
        teardown(r);
        nxtest::skip("requires host imports and a buffer limit below the reported pool size");
        return;
    }
    auto* mem = static_cast<uint8_t*>(alloc_page_aligned(bytes));
    CHECK(mem != nullptr);
    if (!mem) {
        teardown(r);
        return;
    }
    Ref<MemoryPool> p(new MemoryPool());
    p->base = mem;
    p->size = bytes;
    p->gpu_base = reinterpret_cast<uint64_t>(mem);
    p->flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED;
    pool_register(p.get());
    for (size_t i = 0; i < frame; ++i) mem[start + i] = static_cast<uint8_t>(i % 251);
    bool submitted = false;
    gpu::run_on_render_thread([&] {
        const auto addr = p->gpu_base + start;
        const auto first = gpu::resolve_buffer(addr, 4);
        const auto dst = gpu::resolve_buffer(p->gpu_base + tail, frame);
        const auto last = gpu::resolve_buffer(p->gpu_base + bytes - 4, 4);
        CHECK(first.ok && dst.ok && last.ok);
        if (!first.ok || !dst.ok || !last.ok) return;
        const auto copies = gpu::plan_pool_copy(addr, frame, first, false, gpu::resolve_buffer);
        CHECK(!copies.empty());
        if (copies.empty()) return;
        std::printf("    NV12 copy regions: %zu\n", copies.size());
        const auto reverse = gpu::plan_pool_copy(addr, frame, first, true, gpu::resolve_buffer);
        CHECK_EQ(reverse.size(), copies.size());
        for (size_t i = 0; i < copies.size() && i < reverse.size(); ++i) {
            CHECK_EQ(reverse[i].region.srcOffset, copies[i].region.dstOffset);
            CHECK_EQ(reverse[i].region.dstOffset, copies[i].region.srcOffset);
        }
        if (first.avail < frame) {
            CHECK(copies.size() >= 2);
            CHECK(gpu::plan_pool_copy(addr, frame, first, false,
                                      [](uint64_t, uint64_t) { return gpu::BufRef{}; }).empty());
        }
        CHECK(gpu::plan_pool_copy(p->gpu_base + bytes - 4, 8, last, true, gpu::resolve_buffer).empty());
        submitted = r.dev->submit_once([&](VkCommandBuffer cb) {
            for (const auto& copy : copies) {
                auto region = copy.region;
                region.dstOffset += dst.offset;
                vkCmdCopyBuffer(cb, copy.buffer, dst.buffer, 1, &region);
            }
            VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 1, &barrier, 0, nullptr, 0, nullptr);
        });
    });
    CHECK(submitted);
    CHECK(std::memcmp(mem + start, mem + tail, frame) == 0);
    pool_unregister(p.get());
    p->dead.store(true);
    p = Ref<MemoryPool>();
    teardown(r);
    free_page_aligned(mem);
}
