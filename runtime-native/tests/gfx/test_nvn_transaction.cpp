// SPDX-License-Identifier: GPL-3.0-or-later
// Failure-safe submission transactions: explicit outcome states, pre-admission allocation failures,
// failed submit wake-up and readback suppression, split-submit cancellation, and the isolated
// device-loss diagnostic path. Isolated GPU fixtures run offscreen with validation enabled.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "nvn_cmd.h"
#include "nvn_gpu.h"
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"
#include "nvn_transaction.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gfx.h"
#include "nxrt/gauge.h"
#include "nxrt/win_compat.h"
#include "test_framework.h"
#include "vk_gauges.h"

NXTEST_GROUP(gfx_nvn_transaction)

using nxrt::gfx::Device;
using nxrt::gfx::DeviceDesc;
using nxrt::gfx::ValidationStats;
namespace gpu = nxrt::nvn::be::gpu;
namespace fs = std::filesystem;

namespace {

struct Rig {
    std::unique_ptr<Device> dev;
    uint64_t baseline_allocs = 0;
};

bool bring_up(Rig& r, bool validation) {
    DeviceDesc dd;
    dd.validation = validation ? 1 : 0;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    if (!r.dev) {
        std::printf("    device: %s\n", err.c_str());
        return false;
    }
    r.baseline_allocs = r.dev->memory_stats().allocations;
    if (!gpu::init_for_test(*r.dev, nullptr)) {
        std::printf("    back end did not start\n");
        return false;
    }
    return true;
}

void teardown_layouts(Rig& r, const VkDescriptorSetLayout* layouts, size_t layout_count, bool expect_validation) {
    if (!r.dev) return;
    gpu::finish();
    gpu::run_on_render_thread([] { gpu::flush_deferred_destroys(); });
    gpu::shutdown_for_test();
    for (size_t i = 0; i < layout_count; ++i)
        if (layouts && layouts[i] != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(r.dev->device(), layouts[i], nullptr);
    if (expect_validation) {
        const ValidationStats v = r.dev->validation_stats();
        std::printf("    validation: %llu errors, %llu warnings\n",
                    static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings));
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
    }
    CHECK_EQ(r.dev->memory_stats().allocations, r.baseline_allocs);
    r.dev.reset();
}

void teardown(Rig& r, bool expect_validation) { teardown_layouts(r, nullptr, 0, expect_validation); }

uint64_t gauge_value(const char* name) {
    for (const auto& kv : nxrt::gauge_read_all())
        if (kv.first == name) return static_cast<uint64_t>(kv.second);
    return 0;
}

VkDescriptorSetLayout make_uniform_layout(VkDevice dev) {
    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL};
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = 1;
    ci.pBindings = &binding;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    CHECK(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &layout) == VK_SUCCESS);
    return layout;
}

}  // namespace

NXTEST(coherent_host_import_type_selection) {
    const uint32_t flags[4] = {
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    };
    uint32_t ty = 99;
    bool noncoherent = true;
    CHECK(gpu::select_coherent_host_import_type(0x3u, flags, 4, &ty, &noncoherent));
    CHECK_EQ(ty, 1u);   // first coherent host-visible type wins over the earlier device-local type
    CHECK(!noncoherent);
    CHECK(gpu::select_coherent_host_import_type(0x8u, flags, 4, &ty, &noncoherent));
    CHECK_EQ(ty, 3u);
    CHECK(!gpu::select_coherent_host_import_type(0x4u, flags, 4, &ty, &noncoherent));
    CHECK(noncoherent);   // visible but non-coherent is reported separately
    CHECK(!gpu::select_coherent_host_import_type(0x1u, flags, 4, &ty, &noncoherent));
    CHECK(!noncoherent);
}

// Slot upload buffers are allocated on first use and reused through the pool after a submission completes; the back end
// starts without the 72 x 16 MiB eager allocation and releases everything at shutdown.
NXTEST(slot_upload_buffers_are_lazy_and_reused) {
    Rig r;
    DeviceDesc dd;
    dd.validation = 0;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    REQUIRE(r.dev != nullptr);
    r.baseline_allocs = r.dev->memory_stats().allocations;
    REQUIRE(gpu::init_for_test(*r.dev, nullptr));
    const uint64_t after_init = r.dev->memory_stats().allocations;
    std::printf("    VMA allocations: before back end %llu, after back end %llu\n",
                static_cast<unsigned long long>(r.baseline_allocs), static_cast<unsigned long long>(after_init));
    CHECK_MSG(after_init <= r.baseline_allocs + 4, "upload buffers were allocated before first use");

    bool first_ok = false, second_ok = false;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        gpu::UploadAlloc u = f.upload(1024, 256);
        first_ok = static_cast<bool>(u);
        if (u) std::memset(u.ptr, 0x5a, static_cast<size_t>(u.size));
    });
    REQUIRE(first_ok);
    const uint64_t after_first = r.dev->memory_stats().allocations;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        gpu::UploadAlloc u = f.upload(1024, 256);
        second_ok = static_cast<bool>(u);
        if (u) std::memset(u.ptr, 0x5a, static_cast<size_t>(u.size));
    });
    REQUIRE(second_ok);
    const uint64_t after_second = r.dev->memory_stats().allocations;
    std::printf("    VMA allocations after first upload %llu, after second %llu\n",
                static_cast<unsigned long long>(after_first), static_cast<unsigned long long>(after_second));
    CHECK(after_first > after_init);
    CHECK_EQ(after_second, after_first);   // the completed slot's buffer came back from the pool
    teardown(r, false);
}

NXTEST(program_sets_are_reused_across_slot_wrap_and_released_on_teardown) {
    Rig r;
    DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    REQUIRE(r.dev != nullptr);
    r.baseline_allocs = r.dev->memory_stats().allocations;
    REQUIRE(gpu::init_for_test(*r.dev, nullptr));
    const VkDescriptorSetLayout layout = make_uniform_layout(r.dev->device());
    REQUIRE(layout != VK_NULL_HANDLE);
    const nxrt::nvn::BackendStats s0 = nxrt::nvn::backend_stats();
    const int64_t gauge_sets0 = nxrt::vk_gauge_descriptor_sets().get();
    const uint64_t kept0 = gauge_value("nvn.descriptor_sets_kept");
    const uint64_t kept_pools0 = gauge_value("nvn.descriptor_pools_kept");
    uint64_t allocated = 0;
    for (int i = 0; i < 145; ++i)
        gpu::run_frame_sync([&](gpu::Frame& f) { if (f.alloc_program_set(layout)) ++allocated; });
    const nxrt::nvn::BackendStats s1 = nxrt::nvn::backend_stats();
    const uint64_t new_sets = s1.descriptor_sets - s0.descriptor_sets;
    const uint64_t reused = s1.descriptor_sets_reused - s0.descriptor_sets_reused;
    const uint64_t kept = gauge_value("nvn.descriptor_sets_kept") - kept0;
    const uint64_t kept_pools = gauge_value("nvn.descriptor_pools_kept") - kept_pools0;
    std::printf("    allocations %llu, new sets %llu, reused %llu, kept %llu, kept pools %llu, live gauge delta %lld\n",
                static_cast<unsigned long long>(allocated), static_cast<unsigned long long>(new_sets), static_cast<unsigned long long>(reused),
                static_cast<unsigned long long>(kept), static_cast<unsigned long long>(kept_pools),
                static_cast<long long>(nxrt::vk_gauge_descriptor_sets().get() - gauge_sets0));
    CHECK_EQ(allocated, 145ull);
    CHECK_EQ(new_sets, 72ull);       // one retained set per slot; frames 72..144 reuse them
    CHECK_EQ(reused, 73ull);
    CHECK_EQ(kept, 72ull);
    CHECK(kept_pools >= 1 && kept_pools <= 144);   // at most 2 retained pools per slot
    CHECK_EQ(static_cast<int64_t>(kept), nxrt::vk_gauge_descriptor_sets().get() - gauge_sets0);
    const VkDescriptorSetLayout layouts[1] = {layout};
    teardown_layouts(r, layouts, 1, true);
    CHECK_EQ(static_cast<uint64_t>(nxrt::vk_gauge_descriptor_sets().get()), static_cast<uint64_t>(gauge_sets0));
    CHECK_EQ(gauge_value("nvn.descriptor_sets_kept"), kept0);
    CHECK_EQ(gauge_value("nvn.descriptor_pools_kept"), kept_pools0);
}

NXTEST(program_set_reuse_separates_layouts_and_resets_on_layout_generation) {
    Rig r;
    DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    REQUIRE(r.dev != nullptr);
    r.baseline_allocs = r.dev->memory_stats().allocations;
    REQUIRE(gpu::init_for_test(*r.dev, nullptr));
    const VkDescriptorSetLayout layout_a = make_uniform_layout(r.dev->device());
    const VkDescriptorSetLayout layout_b = make_uniform_layout(r.dev->device());
    REQUIRE(layout_a != VK_NULL_HANDLE && layout_b != VK_NULL_HANDLE);
    const nxrt::nvn::BackendStats s0 = nxrt::nvn::backend_stats();
    uint64_t ok_a = 0, ok_b = 0, ok_hit = 0, ok_reset = 0;
    for (int i = 0; i < 72; ++i)
        gpu::run_frame_sync([&](gpu::Frame& f) { if (f.alloc_program_set(layout_a) != VK_NULL_HANDLE) ++ok_a; });
    const nxrt::nvn::BackendStats s1 = nxrt::nvn::backend_stats();
    gpu::run_frame_sync([&](gpu::Frame& f) { if (f.alloc_program_set(layout_b) != VK_NULL_HANDLE) ++ok_b; });   // slot 0 gets a second layout
    const nxrt::nvn::BackendStats s2 = nxrt::nvn::backend_stats();
    gpu::run_frame_sync([&](gpu::Frame& f) { if (f.alloc_program_set(layout_a) != VK_NULL_HANDLE) ++ok_hit; });   // slot 1 reuses layout A
    const nxrt::nvn::BackendStats s3 = nxrt::nvn::backend_stats();
    gpu::run_on_render_thread([] { gpu::pipeline_shutdown(); });   // bumps prog_layout_gen
    gpu::run_frame_sync([&](gpu::Frame& f) { if (f.alloc_program_set(layout_a) != VK_NULL_HANDLE) ++ok_reset; });   // slot 2 resets and allocates
    const nxrt::nvn::BackendStats s4 = nxrt::nvn::backend_stats();
    std::printf("    72 slots: new %llu reused %llu | layout B: new %llu | layout A hit: reused %llu | generation reset: new %llu reused %llu\n",
                static_cast<unsigned long long>(s1.descriptor_sets - s0.descriptor_sets),
                static_cast<unsigned long long>(s1.descriptor_sets_reused - s0.descriptor_sets_reused),
                static_cast<unsigned long long>(s2.descriptor_sets - s1.descriptor_sets),
                static_cast<unsigned long long>(s3.descriptor_sets_reused - s2.descriptor_sets_reused),
                static_cast<unsigned long long>(s4.descriptor_sets - s3.descriptor_sets),
                static_cast<unsigned long long>(s4.descriptor_sets_reused - s3.descriptor_sets_reused));
    CHECK_EQ(ok_a, 72ull);
    CHECK_EQ(ok_b, 1ull);
    CHECK_EQ(ok_hit, 1ull);
    CHECK_EQ(ok_reset, 1ull);
    CHECK_EQ(s1.descriptor_sets - s0.descriptor_sets, 72ull);
    CHECK_EQ(s2.descriptor_sets - s1.descriptor_sets, 1ull);      // an incompatible layout gets its own retained set
    CHECK_EQ(s3.descriptor_sets - s2.descriptor_sets, 0ull);
    CHECK_EQ(s3.descriptor_sets_reused - s2.descriptor_sets_reused, 1ull);
    CHECK_EQ(s4.descriptor_sets - s3.descriptor_sets, 1ull);      // a new layout generation clears the slot's retained sets
    CHECK_EQ(s4.descriptor_sets_reused - s3.descriptor_sets_reused, 0ull);
    const VkDescriptorSetLayout layouts[2] = {layout_a, layout_b};
    teardown_layouts(r, layouts, 2, true);
}

NXTEST(program_set_retention_is_bounded_and_falls_back_to_transient_sets) {
    Rig r;
    DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    r.dev = Device::create(dd, &err);
    REQUIRE(r.dev != nullptr);
    r.baseline_allocs = r.dev->memory_stats().allocations;
    REQUIRE(gpu::init_for_test(*r.dev, nullptr));
    const VkDescriptorSetLayout layout = make_uniform_layout(r.dev->device());
    REQUIRE(layout != VK_NULL_HANDLE);
    const nxrt::nvn::BackendStats s0 = nxrt::nvn::backend_stats();
    const uint64_t kept0 = gauge_value("nvn.descriptor_sets_kept");
    const uint64_t kept_pools0 = gauge_value("nvn.descriptor_pools_kept");
    constexpr int kRequested = 2049;
    uint64_t allocated = 0;
    gpu::run_frame_sync([&](gpu::Frame& f) {
        for (int i = 0; i < kRequested; ++i)
            if (f.alloc_program_set(layout)) ++allocated;
    });
    const nxrt::nvn::BackendStats s1 = nxrt::nvn::backend_stats();
    const uint64_t kept = gauge_value("nvn.descriptor_sets_kept") - kept0;
    const uint64_t kept_pools = gauge_value("nvn.descriptor_pools_kept") - kept_pools0;
    std::printf("    requested %d, allocated %llu, new sets %llu, kept %llu, kept pools %llu\n", kRequested,
                static_cast<unsigned long long>(allocated), static_cast<unsigned long long>(s1.descriptor_sets - s0.descriptor_sets),
                static_cast<unsigned long long>(kept), static_cast<unsigned long long>(kept_pools));
    CHECK_EQ(allocated, static_cast<uint64_t>(kRequested));
    CHECK_EQ(s1.descriptor_sets - s0.descriptor_sets, static_cast<uint64_t>(kRequested));
    CHECK(kept >= 1 && kept <= 2048);              // retained sets are capped per slot
    CHECK(kept < static_cast<uint64_t>(kRequested));   // the rest used transient alloc_set and all succeeded
    CHECK(kept_pools >= 1 && kept_pools <= 2);     // retained pools are capped per slot
    const VkDescriptorSetLayout layouts[1] = {layout};
    teardown_layouts(r, layouts, 1, true);
    CHECK_EQ(gauge_value("nvn.descriptor_sets_kept"), kept0);
    CHECK_EQ(gauge_value("nvn.descriptor_pools_kept"), kept_pools0);
}

NXTEST(host_coherence_diagnostics_and_cpu_gpu_cpu_bytes) {
    gpu::host_coherence_reset_for_test();
    Rig r;
    REQUIRE(bring_up(r, true));
    gpu::run_on_render_thread([] { (void)gpu::dummy_buffer(); });
    {
        const gpu::HostCoherenceStats h = gpu::host_coherence_stats();
        CHECK(h.dummy_flushes >= 1);
        CHECK_EQ(h.dummy_flush_failures, 0ull);
    }
    constexpr size_t kBytes = 8192;
    std::vector<uint8_t> up_data(kBytes), rb_data(kBytes, 0);
    for (size_t i = 0; i < kBytes; ++i) up_data[i] = static_cast<uint8_t>((i * 37 + 11) & 0xff);
    nxrt::gfx::Buffer up, rb;
    const VkBufferUsageFlags up_usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    REQUIRE(r.dev->create_buffer(kBytes, up_usage, nxrt::gfx::MemoryUse::Upload, &up, "coherence upload") == VK_SUCCESS);
    REQUIRE(r.dev->create_buffer(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, nxrt::gfx::MemoryUse::Readback, &rb, "coherence readback") == VK_SUCCESS);
    std::memcpy(up.mapped, up_data.data(), kBytes);
    r.dev->flush_buffer(up);
    // Two adjacent ranges in one submission: the CPU->GPU visibility and the GPU->CPU invalidation
    // cover both ranges independently.
    gpu::run_frame_sync([&](gpu::Frame& f) {
        VkBufferCopy c0{0, 0, kBytes / 2}, c1{kBytes / 2, kBytes / 2, kBytes / 2};
        vkCmdCopyBuffer(f.cb, up.buffer, rb.buffer, 1, &c0);
        vkCmdCopyBuffer(f.cb, up.buffer, rb.buffer, 1, &c1);
        gpu::memory_barrier(f.cb);
    });
    r.dev->invalidate_buffer(rb);
    if (rb.mapped) std::memcpy(rb_data.data(), rb.mapped, kBytes);
    CHECK_EQ(std::memcmp(up_data.data(), rb_data.data(), kBytes), 0);
    {
        const gpu::HostCoherenceStats h = gpu::host_coherence_stats();
        CHECK_EQ(h.flush_failures, 0ull);
        CHECK_EQ(h.invalidate_failures, 0ull);
        CHECK(h.coherent_buffer_allocs + h.noncoherent_buffer_allocs >= 2);
        std::printf("    coherence: coherent allocs %llu, noncoherent %llu, flush calls %llu, invalidate calls %llu, dummy flush %llu\n",
                    static_cast<unsigned long long>(h.coherent_buffer_allocs), static_cast<unsigned long long>(h.noncoherent_buffer_allocs),
                    static_cast<unsigned long long>(h.flush_calls), static_cast<unsigned long long>(h.invalidate_calls),
                    static_cast<unsigned long long>(h.dummy_flushes));
    }
    r.dev->destroy_buffer(up);
    r.dev->destroy_buffer(rb);
    teardown(r, true);
}

