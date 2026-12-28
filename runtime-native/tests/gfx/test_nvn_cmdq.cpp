// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] record_thread: synthetic command-buffer checks for the record thread, argument copying, ring wrap,
// oversize fallback, descriptor update ordering, lifecycle and the non-NVIDIA default.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <volk.h>

#include "nvn_cmdq.h"
#include "nvn_gpu_internal.h"
#include "nvn_pool_policy.h"
#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_nvn_cmdq)

using nxrt::gfx::Device;
using nxrt::gfx::DeviceDesc;
using nxrt::gfx::MemoryUse;
using nxrt::gfx::ValidationStats;
namespace cmdq = nxrt::nvn::be::gpu::cmdq;
using nxrt::nvn::be::gpu::kVendorNvidia;
namespace nvngpu = nxrt::nvn::be::gpu;

namespace {

constexpr uint64_t MiB = 1ull << 20;

struct Rig {
    std::unique_ptr<Device> dev;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = false;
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
    if (!r.dev->validation_enabled()) {
        std::printf("    validation is not active\n");
        return false;
    }
    VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    ci.queueFamilyIndex = r.dev->queue_family();
    if (vkCreateCommandPool(r.dev->device(), &ci, nullptr, &r.pool) != VK_SUCCESS) return false;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(r.dev->device(), &fi, nullptr, &r.fence) != VK_SUCCESS) return false;
    std::printf("    device: %s, vendor 0x%04x, %u logical processors\n", r.dev->properties().deviceName, r.dev->properties().vendorID,
                std::thread::hardware_concurrency());
    r.ok = true;
    return true;
}

void teardown(Rig& r) {
    cmdq::stop();
    if (r.dev) {
        const ValidationStats v = r.dev->validation_stats();
        std::printf("    validation: %llu errors, %llu warnings %s\n", static_cast<unsigned long long>(v.errors),
                    static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        if (r.fence) vkDestroyFence(r.dev->device(), r.fence, nullptr);
        if (r.pool) vkDestroyCommandPool(r.dev->device(), r.pool, nullptr);
        r.fence = VK_NULL_HANDLE;
        r.pool = VK_NULL_HANDLE;
        r.dev.reset();
    }
    nxrt::config_clear();
}

VkCommandBuffer alloc_cb(Rig& r) {
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = r.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(r.dev->device(), &ai, &cb) != VK_SUCCESS) return VK_NULL_HANDLE;
    return cb;
}

bool submit_wait(Rig& r, VkCommandBuffer cb) {
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VkResult sr = VK_ERROR_UNKNOWN;
    {
        std::lock_guard<std::mutex> lk(r.dev->queue_mutex());
        sr = vkQueueSubmit(r.dev->queue(), 1, &si, r.fence);
    }
    if (sr != VK_SUCCESS) {
        std::printf("    vkQueueSubmit failed (%d)\n", static_cast<int>(sr));
        return false;
    }
    const VkResult wr = vkWaitForFences(r.dev->device(), 1, &r.fence, VK_TRUE, 5000000000ull);
    if (wr != VK_SUCCESS) {
        std::printf("    vkWaitForFences failed (%d)\n", static_cast<int>(wr));
        return false;
    }
    vkResetFences(r.dev->device(), 1, &r.fence);
    return true;
}


template <class F>
bool wait_until(F&& fn, int spins = 4000000) {
    for (int i = 0; i < spins; ++i) {
        if (fn()) return true;
        std::this_thread::yield();
    }
    return false;
}

struct Producer {
    std::mutex m;
    std::condition_variable cv;
    std::function<void()> task;
    bool has = false;
    bool stop = false;
    std::thread th;
    Producer() {
        th = std::thread([this] {
            for (;;) {
                std::function<void()> f;
                {
                    std::unique_lock<std::mutex> lk(m);
                    cv.wait(lk, [&] { return stop || has; });
                    if (stop) return;
                    f = std::move(task);
                    has = false;
                }
                f();
            }
        });
    }
    ~Producer() {
        {
            std::lock_guard<std::mutex> lk(m);
            stop = true;
        }
        cv.notify_one();
        if (th.joinable()) th.join();
    }
    void run(const std::function<void()>& fn) {
        auto done = std::make_shared<std::promise<void>>();
        auto fut = done->get_future();
        {
            std::lock_guard<std::mutex> lk(m);
            task = [fn, done] {
                fn();
                done->set_value();
            };
            has = true;
        }
        cv.notify_one();
        fut.wait();
    }
};

}  // namespace
// Vendor guard and disabled passthrough: the default is on for NVIDIA only, a non-NVIDIA vendor stays direct,
// and record_thread = 0 leaves every function pointer untouched.
NXTEST(vendor_guard_and_disable_passthrough) {
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const auto cmd_copy_before = vkCmdCopyBuffer;
    const auto update_sets_before = vkUpdateDescriptorSets;
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    nxrt::config_clear();
    const bool default_on = nxrt::config_get_bool("nvn", "record_thread", actual_vendor == kVendorNvidia);
    const bool can_record = default_on && std::thread::hardware_concurrency() >= 6;

    cmdq::start(r.dev->device(), 0x1002u);
    std::printf("    non-NVIDIA vendor guard: active=%d cmd_hook_changed=%d update_hook_changed=%d\n", cmdq::active() ? 1 : 0,
                vkCmdCopyBuffer != cmd_copy_before ? 1 : 0, vkUpdateDescriptorSets != update_sets_before ? 1 : 0);
    CHECK(!cmdq::active());
    CHECK(vkCmdCopyBuffer == cmd_copy_before);
    CHECK(vkUpdateDescriptorSets == update_sets_before);
    CHECK(cmdq::stop());

    nxrt::config_clear();
    cmdq::start(r.dev->device(), actual_vendor);
    std::printf("    vendor default on this device (0x%04x): active=%d cmd_hook_changed=%d update_hook_changed=%d\n", actual_vendor,
                cmdq::active() ? 1 : 0, vkCmdCopyBuffer != cmd_copy_before ? 1 : 0, vkUpdateDescriptorSets != update_sets_before ? 1 : 0);
    CHECK_EQ(cmdq::active(), can_record);
    CHECK_EQ(vkCmdCopyBuffer != cmd_copy_before, can_record);
    CHECK_EQ(vkUpdateDescriptorSets != update_sets_before, can_record);
    CHECK(cmdq::stop());
    CHECK(vkCmdCopyBuffer == cmd_copy_before);
    CHECK(vkUpdateDescriptorSets == update_sets_before);

    nxrt::config_set("nvn", "record_thread", "0");
    cmdq::start(r.dev->device(), actual_vendor);
    std::printf("    disabled flag: active=%d cmd_hook_changed=%d update_hook_changed=%d\n", cmdq::active() ? 1 : 0,
                vkCmdCopyBuffer != cmd_copy_before ? 1 : 0, vkUpdateDescriptorSets != update_sets_before ? 1 : 0);
    CHECK(!cmdq::active());
    CHECK(vkCmdCopyBuffer == cmd_copy_before);
    CHECK(vkUpdateDescriptorSets == update_sets_before);

    nxrt::gfx::Buffer src, dst;
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &src, "cmdq passthrough src"), VK_SUCCESS);
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &dst, "cmdq passthrough dst"), VK_SUCCESS);
    if (src && dst) {
        std::vector<uint8_t> want(256);
        for (size_t i = 0; i < want.size(); ++i) want[i] = static_cast<uint8_t>(i * 29 + 7);
        std::memcpy(src.mapped, want.data(), want.size());
        r.dev->flush_buffer(src);
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        VkBufferCopy region = {0, 0, want.size()};
        vkCmdCopyBuffer(cb, src.buffer, dst.buffer, 1, &region);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        vkResetCommandPool(r.dev->device(), r.pool, 0);
        r.dev->invalidate_buffer(dst);
        CHECK(std::memcmp(dst.mapped, want.data(), want.size()) == 0);
    }
    r.dev->destroy_buffer(src);
    r.dev->destroy_buffer(dst);
    nxrt::config_clear();
    teardown(r);
}

// Queue copy, array deep copy, command order, oversized fallback, ring wrap and drain with the record thread active.
NXTEST(queue_order_arrays_oversize_and_wrap) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices; this synthetic active test runs on NVIDIA only");
        teardown(r);
        return;
    }
    const auto cmd_copy_before = vkCmdCopyBuffer;
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    cmdq::start(r.dev->device(), actual_vendor);
    std::printf("    record thread: active=%d\n", cmdq::active() ? 1 : 0);
    CHECK(cmdq::active());
    REQUIRE(cmdq::active());

    // 1. Deep-copied arrays, stack data and command order in one command buffer.
    nxrt::gfx::Buffer src, dst;
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Upload, &src, "cmdq order src"),
             VK_SUCCESS);
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &dst, "cmdq order dst"), VK_SUCCESS);
    if (src && dst) {
        std::vector<uint8_t> pattern(256);
        for (size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<uint8_t>(i * 17 + 3);
        std::memcpy(src.mapped, pattern.data(), pattern.size());
        r.dev->flush_buffer(src);
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        VkBufferCopy copies[2] = {{0, 0, 64}, {64, 128, 64}};
        vkCmdCopyBuffer(cb, src.buffer, dst.buffer, 2, copies);
        copies[0].dstOffset = 220;   // the queued copy must have captured the original array
        copies[1].srcOffset = 200;
        uint8_t mid[64];
        for (size_t i = 0; i < sizeof mid; ++i) mid[i] = static_cast<uint8_t>(0xA0 + i);
        vkCmdUpdateBuffer(cb, dst.buffer, 64, sizeof mid, mid);
        std::memset(mid, 0, sizeof mid);   // the queued update must have captured the bytes
        VkBufferCopy last = {192, 192, 64};
        vkCmdCopyBuffer(cb, src.buffer, dst.buffer, 1, &last);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        vkResetCommandPool(r.dev->device(), r.pool, 0);
        r.dev->invalidate_buffer(dst);
        const auto* got = static_cast<const uint8_t*>(dst.mapped);
        std::vector<uint8_t> want(256, 0);
        std::memcpy(want.data() + 0, pattern.data() + 0, 64);
        std::memcpy(want.data() + 128, pattern.data() + 64, 64);
        for (size_t i = 0; i < 64; ++i) want[64 + i] = static_cast<uint8_t>(0xA0 + i);
        std::memcpy(want.data() + 192, pattern.data() + 192, 64);
        CHECK(std::memcmp(got, want.data(), want.size()) == 0);
        r.dev->destroy_buffer(src);
        r.dev->destroy_buffer(dst);
    }

    // 2. Oversize: 12000 VkBufferCopy regions (288000 bytes, above the 256 KiB queued-record cap) go through the
    // sync + direct fallback; the queued command after it must still follow in order.
    nxrt::gfx::Buffer big_src, big_dst;
    CHECK_EQ(r.dev->create_buffer(128 * 1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &big_src, "cmdq oversize src"), VK_SUCCESS);
    CHECK_EQ(r.dev->create_buffer(128 * 1024, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &big_dst, "cmdq oversize dst"), VK_SUCCESS);
    if (big_src && big_dst) {
        std::vector<uint8_t> bytes(128 * 1024);
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>((i * 7 + 11) & 0xff);
        std::memcpy(big_src.mapped, bytes.data(), bytes.size());
        r.dev->flush_buffer(big_src);
        constexpr uint32_t kRegions = 12000;
        std::vector<VkBufferCopy> regions(kRegions);
        for (uint32_t i = 0; i < kRegions; ++i) regions[i] = {static_cast<VkDeviceSize>(i) * 8, static_cast<VkDeviceSize>(i) * 8, 4};
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        vkCmdCopyBuffer(cb, big_src.buffer, big_dst.buffer, kRegions, regions.data());
        const uint32_t marker = 0xDEADBEEFu;
        vkCmdUpdateBuffer(cb, big_dst.buffer, 0, sizeof marker, &marker);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        vkResetCommandPool(r.dev->device(), r.pool, 0);
        r.dev->invalidate_buffer(big_dst);
        const auto* got = static_cast<const uint8_t*>(big_dst.mapped);
        uint32_t first = 0;
        std::memcpy(&first, got, sizeof first);
        CHECK_EQ(first, marker);
        bool all = true;
        for (uint32_t i = 0; i < kRegions; ++i) {
            const size_t off = static_cast<size_t>(i) * 8;
            if (off + 4 > bytes.size() || (i == 0 ? first != marker : std::memcmp(got + off, bytes.data() + off, 4) != 0)) {
                all = false;
                break;
            }
        }
        CHECK(all);
        r.dev->destroy_buffer(big_src);
        r.dev->destroy_buffer(big_dst);
    }

    // 3. Ring wrap and drain: 2200 update-buffer records of 4 KiB each (8.59 MiB of payload) exceed the 8 MiB ring.
    nxrt::gfx::Buffer wrap;
    CHECK_EQ(r.dev->create_buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &wrap, "cmdq wrap dst"), VK_SUCCESS);
    if (wrap) {
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        std::vector<uint8_t> chunk(4096);
        uint8_t last = 0;
        for (uint32_t i = 0; i < 2200; ++i) {
            last = static_cast<uint8_t>((i * 13 + 5) & 0xff);
            std::memset(chunk.data(), last, chunk.size());
            vkCmdUpdateBuffer(cb, wrap.buffer, 0, chunk.size(), chunk.data());
        }
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        vkResetCommandPool(r.dev->device(), r.pool, 0);
        r.dev->invalidate_buffer(wrap);
        const auto* got = static_cast<const uint8_t*>(wrap.mapped);
        bool same = true;
        for (size_t i = 0; i < chunk.size(); ++i)
            if (got[i] != last) {
                same = false;
                break;
            }
        CHECK(same);
        r.dev->destroy_buffer(wrap);
    }

    // 4. Descriptor updates through the hook: the host call is queued in command order and copied.
    nxrt::gfx::Buffer desc_buf;
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Upload, &desc_buf,
                                  "cmdq desc buf"),
             VK_SUCCESS);
    if (desc_buf) {
        VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 1;
        li.pBindings = &binding;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        CHECK_EQ(vkCreateDescriptorSetLayout(r.dev->device(), &li, nullptr, &layout), VK_SUCCESS);
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 1;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        CHECK_EQ(vkCreateDescriptorPool(r.dev->device(), &pi, nullptr, &dpool), VK_SUCCESS);
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        CHECK_EQ(vkAllocateDescriptorSets(r.dev->device(), &ai, &set), VK_SUCCESS);
        if (layout && dpool && set) {
            VkDescriptorBufferInfo info = {desc_buf.buffer, 0, 256};
            VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.dstBinding = 0;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &info;
            VkCommandBuffer cb = alloc_cb(r);
            REQUIRE(cb != VK_NULL_HANDLE);
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
            vkUpdateDescriptorSets(r.dev->device(), 1, &write, 0, nullptr);
            info.buffer = VK_NULL_HANDLE;   // the queued update must have copied the descriptor data
            write.descriptorCount = 0;
            CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
            CHECK(cmdq::sync());
            CHECK(submit_wait(r, cb));
            CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);
        }
        if (dpool) vkDestroyDescriptorPool(r.dev->device(), dpool, nullptr);
        if (layout) vkDestroyDescriptorSetLayout(r.dev->device(), layout, nullptr);
        r.dev->destroy_buffer(desc_buf);
    }

    CHECK(cmdq::stop());
    CHECK(!cmdq::active());
    CHECK(vkCmdCopyBuffer == cmd_copy_before);
    teardown(r);
}

// Lifecycle: stop restores the function pointers, restart hooks again, abandon drains before a pool reset, and
// stop with an open command buffer drains and clears the thread-local state.
NXTEST(lifecycle_restart_abort_and_shutdown) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices; this lifecycle test runs on NVIDIA only");
        teardown(r);
        return;
    }
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    const auto cmd_copy_before = vkCmdCopyBuffer;
    const auto update_sets_before = vkUpdateDescriptorSets;

    cmdq::start(r.dev->device(), actual_vendor);
    CHECK(cmdq::active());
    CHECK(vkCmdCopyBuffer != cmd_copy_before);
    CHECK(vkUpdateDescriptorSets != update_sets_before);
    CHECK(cmdq::stop());
    CHECK(!cmdq::active());
    CHECK(vkCmdCopyBuffer == cmd_copy_before);
    CHECK(vkUpdateDescriptorSets == update_sets_before);
    CHECK(cmdq::stop());   // idempotent

    nxrt::gfx::Buffer dst;
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &dst, "cmdq lifecycle dst"),
             VK_SUCCESS);
    if (dst) {
        std::memset(dst.mapped, 0, 256);
        r.dev->flush_buffer(dst);
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        uint8_t old_bytes[16];
        std::memset(old_bytes, 0x11, sizeof old_bytes);
        vkCmdUpdateBuffer(cb, dst.buffer, 0, sizeof old_bytes, old_bytes);
        CHECK(cmdq::abandon());   // drains the queued record, then forgets the open buffer
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);
        CHECK(cmdq::abandon());   // no open buffer: harmless
        r.dev->invalidate_buffer(dst);
        bool untouched = true;
        for (size_t i = 0; i < sizeof old_bytes; ++i)
            if (static_cast<const uint8_t*>(dst.mapped)[i] != 0) untouched = false;
        CHECK(untouched);   // the discarded command buffer never ran

        cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        uint8_t new_bytes[16];
        std::memset(new_bytes, 0x22, sizeof new_bytes);
        vkCmdUpdateBuffer(cb, dst.buffer, 0, sizeof new_bytes, new_bytes);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        vkResetCommandPool(r.dev->device(), r.pool, 0);
        r.dev->invalidate_buffer(dst);
        bool applied = true;
        for (size_t i = 0; i < sizeof new_bytes; ++i)
            if (static_cast<const uint8_t*>(dst.mapped)[i] != 0x22) applied = false;
        CHECK(applied);

        // Stop while a command buffer is open and has queued commands: the thread drains, hooks are restored and
        // the pool can be reset afterwards.
        cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        uint8_t stop_bytes[16];
        std::memset(stop_bytes, 0x33, sizeof stop_bytes);
        vkCmdUpdateBuffer(cb, dst.buffer, 0, sizeof stop_bytes, stop_bytes);
        CHECK(cmdq::stop());
        CHECK(!cmdq::active());
        CHECK(vkCmdCopyBuffer == cmd_copy_before);
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        // Restart once more and prove a new submission still records and copies correctly.
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        std::memset(dst.mapped, 0, 256);
        r.dev->flush_buffer(dst);
        uint8_t final_bytes[16];
        std::memset(final_bytes, 0x44, sizeof final_bytes);
        vkCmdUpdateBuffer(cb, dst.buffer, 0, sizeof final_bytes, final_bytes);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        r.dev->invalidate_buffer(dst);
        bool restarted = true;
        for (size_t i = 0; i < sizeof final_bytes; ++i)
            if (static_cast<const uint8_t*>(dst.mapped)[i] != 0x44) restarted = false;
        CHECK(restarted);
        CHECK(cmdq::stop());
        CHECK(vkCmdCopyBuffer == cmd_copy_before);
        CHECK(vkUpdateDescriptorSets == update_sets_before);
    }
    r.dev->destroy_buffer(dst);
    teardown(r);
}

// A small unpublished batch is drained before stop restores hooks or frees the ring, the sleeping worker wakes,
// and a second session on the same producer thread has no stale tail state.
NXTEST(stop_drains_small_batch_wakes_and_restarts_across_threads) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices");
        teardown(r);
        return;
    }
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    nxrt::gfx::Buffer buf;
    CHECK_EQ(r.dev->create_buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &buf,
                                  "cmdq stop batch buf"),
             VK_SUCCESS);
    if (buf) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};

        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        vkCmdUpdateBuffer(cb, buf.buffer, 0, sizeof payload, payload);
        CHECK_EQ(cmdq::test_records_recorded(), 0ull);   // below the 4 KiB publish step: still unpublished
        CHECK(cmdq::stop());
        CHECK(cmdq::test_records_recorded() >= 1ull);    // stop published and drained the final small record
        CHECK(!cmdq::active());
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        // Wake a sleeping worker rather than only draining a non-empty queue.
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        CHECK(wait_until([] { return cmdq::test_worker_waiting(); }));
        CHECK(cmdq::stop());
        CHECK(!cmdq::active());

        // Two sessions with the same producer thread: an earlier session's tail position must not leak into the new
        // ring wrap arithmetic.
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        VkCommandBuffer cb_a = alloc_cb(r);
        REQUIRE(cb_a != VK_NULL_HANDLE);
        Producer producer;
        std::atomic<bool> session_a_ok{false};
        producer.run([&] {
            bool ok = cmdq::begin(cb_a, &bi) == VK_SUCCESS;
            if (ok) vkCmdUpdateBuffer(cb_a, buf.buffer, 0, sizeof payload, payload);
            if (ok) ok = cmdq::end(cb_a) == VK_SUCCESS;
            if (ok) ok = cmdq::sync();
            session_a_ok.store(ok, std::memory_order_release);
        });
        CHECK(session_a_ok.load());
        CHECK(cmdq::stop());
        CHECK(!cmdq::active());
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        VkCommandBuffer cb_b = alloc_cb(r);
        REQUIRE(cb_b != VK_NULL_HANDLE);
        std::atomic<bool> session_b_ok{false};
        producer.run([&] {
            bool ok = cmdq::begin(cb_b, &bi) == VK_SUCCESS;
            if (ok) vkCmdUpdateBuffer(cb_b, buf.buffer, 0, sizeof payload, payload);
            if (ok) ok = cmdq::end(cb_b) == VK_SUCCESS;
            if (ok) ok = cmdq::sync();
            session_b_ok.store(ok, std::memory_order_release);
        });
        CHECK(session_b_ok.load());
        CHECK_EQ(cmdq::test_records_recorded(), 1ull);
        CHECK(cmdq::stop());
        CHECK(!cmdq::active());
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);
    }
    r.dev->destroy_buffer(buf);
    teardown(r);
}

// Observer threads calling sync while the producer keeps emitting small records: sync waits only for the snapshot it
// published, and every observer returns true.
NXTEST(concurrent_observer_sync_with_producer) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices");
        teardown(r);
        return;
    }
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    nxrt::gfx::Buffer dst;
    CHECK_EQ(r.dev->create_buffer(8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &dst, "cmdq observer dst"), VK_SUCCESS);
    if (dst) {
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        std::atomic<bool> go{false}, done{false}, ok{true}, idle_ok{true};
        std::atomic<uint64_t> calls{0};
        std::thread observer([&] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            bool first = true;
            while (!done.load(std::memory_order_acquire)) {
                const bool s = cmdq::sync();
                if (first) {
                    first = false;
                    if (r.dev->wait_idle_result() != VK_SUCCESS) idle_ok.store(false, std::memory_order_release);
                }
                calls.fetch_add(1, std::memory_order_relaxed);
                if (!s) ok.store(false, std::memory_order_release);
            }
        });
        go.store(true, std::memory_order_release);
        CHECK(wait_until([&] { return calls.load() > 0; }));
        for (uint32_t i = 0; i < 1500; ++i) {
            const uint32_t v = i;
            vkCmdUpdateBuffer(cb, dst.buffer, 0, sizeof v, &v);
        }
        done.store(true, std::memory_order_release);
        observer.join();
        CHECK(ok.load());
        CHECK(idle_ok.load());
        CHECK(calls.load() > 0);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK(submit_wait(r, cb));
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);
        r.dev->invalidate_buffer(dst);
        uint32_t got = 0;
        std::memcpy(&got, dst.mapped, sizeof got);
        CHECK_EQ(got, 1499u);
        CHECK(cmdq::stop());
    }
    r.dev->destroy_buffer(dst);
    teardown(r);
}

// Begin/end driver failures and worker death fail closed: no invalid command buffer is submitted, failures are
// visible, queued work is not silently marked complete and a clean restart works.
NXTEST(worker_failure_begin_end_errors_fail_closed) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices");
        teardown(r);
        return;
    }
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    nxrt::gfx::Buffer buf;
    CHECK_EQ(r.dev->create_buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Upload, &buf, "cmdq failure buf"), VK_SUCCESS);
    if (buf) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        VkCommandBuffer cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        CHECK(!cmdq::test_is_queued(VK_NULL_HANDLE));

        // The open-buffer table is bounded: a fifth open command buffer fails closed without touching the driver.
        VkCommandBuffer open_cbs[4] = {};
        bool opened = true;
        for (int i = 0; i < 4; ++i) {
            open_cbs[i] = alloc_cb(r);
            opened = opened && open_cbs[i] != VK_NULL_HANDLE && cmdq::begin(open_cbs[i], &bi) == VK_SUCCESS;
        }
        CHECK(opened);
        VkCommandBuffer fifth = alloc_cb(r);
        REQUIRE(fifth != VK_NULL_HANDLE);
        CHECK_EQ(cmdq::begin(fifth, &bi), VK_ERROR_UNKNOWN);
        CHECK(!cmdq::test_is_queued(fifth));
        CHECK(cmdq::abandon());
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        cmdq::test_set_next_begin_result(VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(!cmdq::test_is_queued(cb));
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        CHECK(cmdq::test_is_queued(cb));
        CHECK(!cmdq::test_is_queued(VK_NULL_HANDLE));
        CHECK(cmdq::abandon());
        CHECK(!cmdq::test_is_queued(cb));
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        vkCmdUpdateBuffer(cb, buf.buffer, 0, sizeof data, data);
        cmdq::test_set_next_end_result(VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK_EQ(cmdq::end(cb), VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(!cmdq::test_is_queued(cb));
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        cmdq::test_arm_worker_failure(1);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        vkCmdUpdateBuffer(cb, buf.buffer, 0, 4, data);
        CHECK(wait_until([] { return cmdq::test_worker_waiting() || cmdq::failed(); }));
        // Publish the queued record; the worker processes one and then stops by the injected failure.
        cmdq::sync();
        CHECK(wait_until([] { return cmdq::failed(); }));
        const uint64_t before = cmdq::test_records_recorded();
        CHECK(before >= 1);
        vkCmdUpdateBuffer(cb, buf.buffer, 4, 4, data);   // must be dropped, not sent to the driver or queued
        CHECK_EQ(cmdq::test_records_recorded(), before);
        CHECK(!cmdq::sync());
        CHECK(cmdq::end(cb) != VK_SUCCESS);
        CHECK(!cmdq::active());
        CHECK(!cmdq::test_is_queued(cb));
        const bool drained = cmdq::stop();
        CHECK(!drained);
        CHECK(!cmdq::active());
        CHECK(cmdq::failed());
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);

        // Restart after a clean stop: failures are cleared and a normal recording works again.
        cmdq::start(r.dev->device(), actual_vendor);
        REQUIRE(cmdq::active());
        cb = alloc_cb(r);
        REQUIRE(cb != VK_NULL_HANDLE);
        CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
        vkCmdUpdateBuffer(cb, buf.buffer, 0, 4, data);
        CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
        CHECK(cmdq::sync());
        CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);
        CHECK(cmdq::stop());
        CHECK(!cmdq::active());
    }
    r.dev->destroy_buffer(buf);
    teardown(r);
}

// Oversized host descriptor updates with an open command buffer must sync the queued records before the direct
// driver call, and copy updates must follow the same rule.
NXTEST(descriptor_update_oversize_falls_back_after_sync) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices");
        teardown(r);
        return;
    }
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    nxrt::gfx::Buffer buf;
    CHECK_EQ(r.dev->create_buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Upload, &buf,
                                  "cmdq descriptor buf"),
             VK_SUCCESS);
    if (buf) {
        VkDescriptorSetLayoutBinding binding = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = 1;
        li.pBindings = &binding;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        CHECK_EQ(vkCreateDescriptorSetLayout(r.dev->device(), &li, nullptr, &layout), VK_SUCCESS);
        VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 140};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 140;
        pi.poolSizeCount = 1;
        pi.pPoolSizes = &ps;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        CHECK_EQ(vkCreateDescriptorPool(r.dev->device(), &pi, nullptr, &dpool), VK_SUCCESS);
        std::vector<VkDescriptorSetLayout> layouts(132, layout);
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = dpool;
        ai.descriptorSetCount = static_cast<uint32_t>(layouts.size());
        ai.pSetLayouts = layouts.data();
        std::vector<VkDescriptorSet> sets(layouts.size(), VK_NULL_HANDLE);
        CHECK_EQ(vkAllocateDescriptorSets(r.dev->device(), &ai, sets.data()), VK_SUCCESS);
        if (layout && dpool && sets[0]) {
            cmdq::start(r.dev->device(), actual_vendor);
            REQUIRE(cmdq::active());
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            VkDescriptorBufferInfo info = {buf.buffer, 0, 256};
            std::vector<VkWriteDescriptorSet> writes(129);
            for (size_t i = 0; i < writes.size(); ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[i].dstSet = sets[i];
                writes[i].dstBinding = 0;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[i].pBufferInfo = &info;
            }
            auto run_oversized = [&](auto&& call) {
                cmdq::test_set_worker_pause(true);
                VkCommandBuffer cb = alloc_cb(r);
                REQUIRE(cb != VK_NULL_HANDLE);
                CHECK_EQ(cmdq::begin(cb, &bi), VK_SUCCESS);
                for (int i = 0; i < 5; ++i) vkCmdUpdateBuffer(cb, buf.buffer, 0, sizeof data, data);
                const uint64_t target = cmdq::test_records_recorded() + 5;
                cmdq::test_expect_records_before_direct_update(target);
                std::atomic<bool> call_done{false};
                std::thread release([&] {
                    while (!call_done.load(std::memory_order_acquire) && cmdq::test_sync_waiters() == 0) std::this_thread::yield();
                    cmdq::test_set_worker_pause(false);
                });
                call();
                call_done.store(true, std::memory_order_release);
                release.join();
                cmdq::test_clear_direct_update_expectation();
                CHECK_EQ(cmdq::test_order_violations(), 0ull);
                CHECK(cmdq::test_records_recorded() >= target);
                CHECK_EQ(cmdq::end(cb), VK_SUCCESS);
                CHECK(cmdq::sync());
                CHECK_EQ(vkResetCommandPool(r.dev->device(), r.pool, 0), VK_SUCCESS);
            };
            run_oversized([&] { vkUpdateDescriptorSets(r.dev->device(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr); });
            std::vector<VkCopyDescriptorSet> copies(129);
            for (size_t i = 0; i < copies.size(); ++i) {
                copies[i] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
                copies[i].srcSet = sets[0];
                copies[i].srcBinding = 0;
                copies[i].dstSet = sets[i + 1];
                copies[i].dstBinding = 0;
                copies[i].descriptorCount = 1;
            }
            run_oversized([&] { vkUpdateDescriptorSets(r.dev->device(), 0, nullptr, static_cast<uint32_t>(copies.size()), copies.data()); });
            // No open command buffer and no pending records: the direct path also runs after the queued work is done.
            const uint64_t now = cmdq::test_records_recorded();
            cmdq::test_expect_records_before_direct_update(now);
            vkUpdateDescriptorSets(r.dev->device(), static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
            cmdq::test_clear_direct_update_expectation();
            CHECK_EQ(cmdq::test_order_violations(), 0ull);
            CHECK(cmdq::stop());
        }
        if (dpool) vkDestroyDescriptorPool(r.dev->device(), dpool, nullptr);
        if (layout) vkDestroyDescriptorSetLayout(r.dev->device(), layout, nullptr);
        r.dev->destroy_buffer(buf);
    }
    teardown(r);
}

// Integrated backend paths: prologue begin/end, split_flush, begin/end failure recovery, injected worker failure
// and fallback to direct recording. Validation stays active throughout.
NXTEST(backend_split_prologue_and_failure_recovery) {
    if (std::thread::hardware_concurrency() < 6) {
        nxtest::skip("fewer than six logical processors: record_thread is off by design");
        return;
    }
    Rig r;
    if (!bring_up(r)) {
        CHECK(false);
        teardown(r);
        return;
    }
    const uint32_t actual_vendor = r.dev->properties().vendorID;
    if (actual_vendor != kVendorNvidia) {
        nxtest::skip("record_thread defaults off on non-NVIDIA devices");
        teardown(r);
        return;
    }
    nxrt::config_clear();
    if (!nxrt::config_get_bool("nvn", "record_thread", true)) {
        nxtest::skip("record_thread is disabled by configuration or environment");
        teardown(r);
        return;
    }
    if (!nvngpu::init_for_test(*r.dev, nullptr)) {
        CHECK(false);
        teardown(r);
        return;
    }
    REQUIRE(cmdq::active());
    nxrt::gfx::Buffer buf;
    CHECK_EQ(r.dev->create_buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &buf,
                                  "cmdq backend buf"),
             VK_SUCCESS);
    auto read_u32 = [&](size_t index) {
        r.dev->invalidate_buffer(buf);
        uint32_t v = 0;
        if (buf.mapped) std::memcpy(&v, static_cast<const uint8_t*>(buf.mapped) + index * sizeof v, sizeof v);
        return v;
    };
    if (buf) {
        std::memset(buf.mapped, 0, 16);
        r.dev->flush_buffer(buf);
        bool pro_ok = false, split_ok = false;
        const uint64_t serial = nvngpu::run_frame_sync([&](nvngpu::Frame& f) {
            const VkCommandBuffer pro = f.prologue();
            pro_ok = pro != VK_NULL_HANDLE;
            if (pro) vkCmdFillBuffer(pro, buf.buffer, 0, 4, 0x11111111u);
            vkCmdFillBuffer(f.cb, buf.buffer, 4, 4, 0x22222222u);
            split_ok = nvngpu::split_flush(f);
            if (!split_ok) return;
            vkCmdFillBuffer(f.cb, buf.buffer, 8, 4, 0x33333333u);
        });
        CHECK(serial > 0);
        CHECK(pro_ok);
        CHECK(split_ok);
        CHECK_EQ(read_u32(0), 0x11111111u);
        CHECK_EQ(read_u32(1), 0x22222222u);
        CHECK_EQ(read_u32(2), 0x33333333u);
        CHECK(!r.dev->device_lost());
        CHECK(cmdq::active());

        // Split flush fails while ending the earlier command buffer: the frame is dropped, the serial completes,
        // and the next frame records normally.
        cmdq::test_set_next_end_result(VK_ERROR_OUT_OF_HOST_MEMORY);
        const uint64_t s2 = nvngpu::run_frame_sync([&](nvngpu::Frame& f) {
            vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0x44444444u);
            (void)nvngpu::split_flush(f);
            vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0x55555555u);
        });
        CHECK(s2 > 0);
        CHECK(!r.dev->device_lost());
        CHECK_EQ(read_u32(0), 0x11111111u);
        CHECK(cmdq::active());
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) { vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0x66666666u); }) > 0);
        CHECK_EQ(read_u32(0), 0x66666666u);

        // Begin failure: the callback is not run, the serial completes and a later frame works.
        bool called = false;
        cmdq::test_set_next_begin_result(VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) {
                  called = true;
                  vkCmdFillBuffer(f.cb, buf.buffer, 4, 4, 0x77777777u);
              }) > 0);
        CHECK(!called);
        CHECK(!r.dev->device_lost());
        CHECK(cmdq::active());
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) { vkCmdFillBuffer(f.cb, buf.buffer, 4, 4, 0x88888888u); }) > 0);
        CHECK_EQ(read_u32(1), 0x88888888u);

        // End failure drops the frame at the command-buffer boundary and preserves the serial path.
        cmdq::test_set_next_end_result(VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) { vkCmdFillBuffer(f.cb, buf.buffer, 8, 4, 0x99999999u); }) > 0);
        CHECK(!r.dev->device_lost());
        CHECK_EQ(read_u32(2), 0x33333333u);
        CHECK(cmdq::active());
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) { vkCmdFillBuffer(f.cb, buf.buffer, 8, 4, 0xAAAAAAAAu); }) > 0);
        CHECK_EQ(read_u32(2), 0xAAAAAAAAu);

        // A failure after split_flush has submitted the earlier part: the recovery path keeps that pool alive
        // until its serial completes, starts a fresh recovery command buffer, and does not submit the incomplete
        // final part.
        const uint64_t s_split = nvngpu::run_frame_sync([&](nvngpu::Frame& f) {
            vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0xDDDDDDDDu);
            if (!nvngpu::split_flush(f)) return;
            cmdq::test_set_next_end_result(VK_ERROR_OUT_OF_HOST_MEMORY);
            vkCmdFillBuffer(f.cb, buf.buffer, 4, 4, 0xEEEEEEEEu);
        });
        CHECK(s_split > 0);
        CHECK(!r.dev->device_lost());
        CHECK_EQ(read_u32(0), 0xDDDDDDDDu);
        CHECK_EQ(read_u32(1), 0x88888888u);
        CHECK(cmdq::active());
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) { vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0xFFFFFFFFu); }) > 0);
        CHECK_EQ(read_u32(0), 0xFFFFFFFFu);

        // Worker failure: the submission is dropped, the serial completes, record_thread falls back to direct
        // recording and later frames still draw correctly.
        cmdq::test_arm_worker_failure(1);
        const uint64_t s3 = nvngpu::run_frame_sync([&](nvngpu::Frame& f) {
            for (int i = 0; i < 8; ++i) vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0xBBBBBBBBu);
        });
        CHECK(s3 > 0);
        CHECK(!r.dev->device_lost());
        CHECK(!cmdq::active());
        CHECK_EQ(read_u32(0), 0xFFFFFFFFu);
        CHECK(nvngpu::run_frame_sync([&](nvngpu::Frame& f) { vkCmdFillBuffer(f.cb, buf.buffer, 0, 4, 0xCCCCCCCCu); }) > 0);
        CHECK_EQ(read_u32(0), 0xCCCCCCCCu);

        nvngpu::finish();
        nvngpu::run_on_render_thread([] { nvngpu::flush_deferred_destroys(); });
        nvngpu::shutdown_for_test();
    } else {
        nvngpu::finish();
        nvngpu::run_on_render_thread([] { nvngpu::flush_deferred_destroys(); });
        nvngpu::shutdown_for_test();
    }
    r.dev->destroy_buffer(buf);
    teardown(r);
}
