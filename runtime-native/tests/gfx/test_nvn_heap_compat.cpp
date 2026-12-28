// SPDX-License-Identifier: GPL-3.0-or-later
// Linux heap selection across the actual startup order (Vulkan device before guest heap), CPU/GPU coherency of an
// imported private heap range, explicit heap_section overrides, and the capture safety gate on a private fallback.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "nvn_core.h"
#include "nvn_enums.h"
#include "nvn_gpu_internal.h"
#include "nvn_pool_policy.h"
#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_nvn_heap_compat)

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
    std::printf("    validation: %llu errors, %llu warnings %s\n", static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    CHECK_EQ(r.dev->memory_stats().allocations, r.baseline_allocs);
    r.dev.reset();
}

void reset_heap_config() {
    nxrt::config_set("memory", "heap_section", "auto");
    nxrt::config_set("nvn", "pool_mirror", "on");
    nxrt::config_set("nvn", "mirror_capture", "auto");
}

}  // namespace

NXTEST(host_import_probe_alignment_requires_pointer_and_size) {
    namespace gpu_policy = nxrt::nvn::be::gpu;
    CHECK(gpu_policy::host_import_pointer_aligned(0x10000, 0x10000, 1));
    CHECK(gpu_policy::host_import_pointer_aligned(0x10000, 0x10000, 0x10000));
    CHECK(!gpu_policy::host_import_pointer_aligned(0x18000, 0x10000, 0x10000));   // pointer not aligned
    CHECK(!gpu_policy::host_import_pointer_aligned(0x10000, 0x18000, 0x10000));   // size not aligned
    CHECK(!gpu_policy::host_import_pointer_aligned(0, 0x10000, 1));
    CHECK(!gpu_policy::host_import_pointer_aligned(0x10000, 0, 1));
}

// Explicit mirror_capture keeps the shared section path when a driver refuses shared-section import; the automatic
// fallback must not silently turn an explicit capture request into a private heap.
NXTEST(explicit_capture_keeps_shared_section) {
    nxrt::mem::shutdown();
    reset_heap_config();
    nxrt::config_set("memory", "heap_section", "auto");
    nxrt::config_set("nvn", "mirror_capture", "1");
    CHECK(nxrt::mem::init());
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        nxrt::mem::shutdown();
        return;
    }
    const bool unavailable = nxrt::mem::shared_host_import_unavailable();
    CHECK(nxrt::mem::heap_create(16 * MiB));
    std::printf("    device: %s; shared unavailable %d; explicit capture -> section %d, private fallback %d\n",
                r.dev->properties().deviceName, unavailable ? 1 : 0, nxrt::mem::heap_has_section() ? 1 : 0,
                nxrt::mem::heap_private_fallback() ? 1 : 0);
    CHECK(nxrt::mem::heap_has_section());
    CHECK(!nxrt::mem::heap_private_fallback());
    nxrt::mem::shutdown();
    teardown(r);
    reset_heap_config();
}

NXTEST(explicit_heap_section_overrides) {
    nxrt::mem::shutdown();
    reset_heap_config();
    CHECK(nxrt::mem::init());
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        nxrt::mem::shutdown();
        return;
    }
    const bool unavailable = nxrt::mem::shared_host_import_unavailable();
    std::printf("    device: %s; shared unavailable %d\n", r.dev->properties().deviceName, unavailable ? 1 : 0);
    nxrt::config_set("memory", "heap_section", "1");
    CHECK(nxrt::mem::heap_create(16 * MiB));
    CHECK(nxrt::mem::heap_has_section());
    CHECK(!nxrt::mem::heap_private_fallback());
    nxrt::mem::shutdown();

    nxrt::config_set("memory", "heap_section", "0");
    CHECK(nxrt::mem::init());
    CHECK(nxrt::mem::heap_create(16 * MiB));
    CHECK(!nxrt::mem::heap_has_section());
    CHECK(!nxrt::mem::heap_private_fallback());   // explicit private memory, not the automatic fallback
    CHECK(nxrt::mem::heap_commit(0, 4096));
    *reinterpret_cast<volatile uint32_t*>(nxrt::mem::kHeapBase + 128) = 0x5a5a1234u;
    CHECK_EQ(*reinterpret_cast<volatile uint32_t*>(nxrt::mem::kHeapBase + 128), 0x5a5a1234u);
    CHECK(nxrt::mem::heap_private_view(0, 4096) == nullptr);
    CHECK_EQ(nxrt::mem::heap_alias(0, 64 * 1024), 0ull);
    nxrt::mem::shutdown();
    teardown(r);
    reset_heap_config();
}

NXTEST(auto_heap_roundtrip_and_capture_gate) {
    nxrt::mem::shutdown();
    reset_heap_config();
    CHECK(nxrt::mem::init());
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        nxrt::mem::shutdown();
        return;
    }
    const bool unavailable = nxrt::mem::shared_host_import_unavailable();
    constexpr uint64_t kHeapBytes = 16 * MiB;
    const uint64_t epoch_before_heap = nxrt::mem::heap_policy_epoch();
    const bool early_capture = gpu::mirror_capture_on();   // before the heap exists: policy must refresh after heap_create
    (void)early_capture;
    CHECK(nxrt::mem::heap_create(kHeapBytes));
    const bool section = nxrt::mem::heap_has_section();
    const bool fallback = nxrt::mem::heap_private_fallback();
    CHECK(nxrt::mem::heap_policy_epoch() != epoch_before_heap);
    const bool capture = gpu::mirror_capture_on();
    CHECK_EQ(gpu::mirror_capture_on(), capture);
    CHECK_EQ(nxrt::nvn::vram_live_info().capture_on, capture);
    std::printf("    device: %s; shared unavailable %d; heap %s; fallback %d; mirror_capture %d\n",
                r.dev->properties().deviceName, unavailable ? 1 : 0, section ? "section" : "private", fallback ? 1 : 0,
                capture ? 1 : 0);
    CHECK_EQ(fallback, unavailable);
    CHECK_EQ(section, !fallback);
    if (fallback) CHECK(!capture);
    CHECK(nxrt::mem::heap_commit(0, kHeapBytes));
    if (fallback) {
        CHECK(nxrt::mem::heap_private_view(0, 4096) == nullptr);
        CHECK_EQ(nxrt::mem::heap_alias(0, 64 * 1024), 0ull);
        CHECK_EQ(nxrt::mem::heap_alias_count(), 0u);
    }

    Ref<MemoryPool> p(new MemoryPool());
    p->base = reinterpret_cast<uint8_t*>(nxrt::mem::kHeapBase);
    p->gpu_base = nxrt::mem::kHeapBase;
    p->size = kHeapBytes;
    p->flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED;
    pool_register(p.get());
    gpu::BufRef ref, read_ref;
    VkBuffer dummy = VK_NULL_HANDLE;
    gpu::run_on_render_thread([&] {
        dummy = gpu::dummy_buffer();
        ref = gpu::resolve_buffer(p->gpu_base, 4096);
        read_ref = gpu::resolve_read(p->gpu_base, 4096, gpu::kReadVertex);
    });
    CHECK(ref.ok);
    CHECK(ref.buffer != VK_NULL_HANDLE && ref.buffer != dummy);
    CHECK(read_ref.buffer != VK_NULL_HANDLE && read_ref.buffer != dummy);
    const auto st_ip = nxrt::nvn::backend_stats();
    CHECK(gpu::pool_imports() > 0);
    CHECK_EQ(st_ip.unresolved_addresses, 0ull);

    constexpr VkDeviceSize kCopy = 4096;
    nxrt::gfx::Buffer up, rb;
    CHECK_EQ(r.dev->create_buffer(kCopy, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, nxrt::gfx::MemoryUse::Upload, &up, "heap compat upload"), VK_SUCCESS);
    CHECK_EQ(r.dev->create_buffer(kCopy, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nxrt::gfx::MemoryUse::Readback, &rb, "heap compat readback"), VK_SUCCESS);
    if (up && rb) {
        std::vector<uint8_t> a(kCopy), b(kCopy);
        for (size_t i = 0; i < kCopy; ++i) { a[i] = static_cast<uint8_t>((i * 37 + 11) & 0xff); b[i] = static_cast<uint8_t>((i * 53 + 7) & 0xff); }
        uint8_t* heap = reinterpret_cast<uint8_t*>(nxrt::mem::kHeapBase);
        std::memcpy(up.mapped, a.data(), kCopy);
        r.dev->flush_buffer(up);
        bool ok = r.dev->submit_once([&](VkCommandBuffer cb) {
            VkBufferCopy copy{0, ref.offset, kCopy};
            vkCmdCopyBuffer(cb, up.buffer, ref.buffer, 1, &copy);
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        });
        CHECK(ok);
        CHECK(std::memcmp(heap, a.data(), kCopy) == 0);   // GPU write visible through the imported host pages

        std::memcpy(heap, b.data(), kCopy);                // CPU write visible to a later GPU read
        ok = r.dev->submit_once([&](VkCommandBuffer cb) {
            VkBufferCopy copy{0, 0, kCopy};
            vkCmdCopyBuffer(cb, ref.buffer, rb.buffer, 1, &copy);
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        });
        CHECK(ok);
        r.dev->invalidate_buffer(rb);
        CHECK(std::memcmp(rb.mapped, b.data(), kCopy) == 0);
    }
    r.dev->destroy_buffer(up);
    r.dev->destroy_buffer(rb);
    pool_unregister(p.get());
    p->dead.store(true);
    p = Ref<MemoryPool>();
    const uint64_t epoch_live = nxrt::mem::heap_policy_epoch();
    nxrt::mem::shutdown();
    CHECK(nxrt::mem::heap_policy_epoch() != epoch_live);
    teardown(r);
    reset_heap_config();
}
