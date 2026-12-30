// SPDX-License-Identifier: GPL-3.0-or-later
// Device checkpoints and the opt-in AMD buffer-marker command trace: fallback selection, marker decoding,
// trace on and off, teardown and repeated device creation with validation enabled.
#include <cstdio>
#include <memory>
#include <string>

#include "gpu_trace.h"
#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_gpu_trace)

namespace {

using nxrt::gfx::Device;
using nxrt::gfx::DeviceDesc;
using nxrt::gfx::ValidationStats;

std::unique_ptr<Device> make_device(DeviceDesc* used) {
    DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    std::unique_ptr<Device> dev = Device::create(dd, &err);
    if (!dev) std::printf("    device: %s\n", err.c_str());
    if (used) *used = dd;
    return dev;
}

bool submit_marker_and_barrier(Device& dev, const char* tag) {
    return dev.submit_once([&](VkCommandBuffer cb) {
        VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cb, &di);
        dev.cmd_checkpoint(cb, tag);
    });
}

bool check_validation(Device& dev, const char* where) {
    const ValidationStats v = dev.validation_stats();
    std::printf("    validation (%s): %llu errors, %llu warnings %s\n", where, static_cast<unsigned long long>(v.errors),
                static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    return v.errors == 0;
}

}  // namespace

NXTEST(marker_checkpoints_default_and_trace_lifecycle) {
    nxrt::config_clear();
    nxrt::config_set("nvn", "gpu_trace", "0");
    DeviceDesc dd;
    std::unique_ptr<Device> d0 = make_device(&dd);
    REQUIRE(d0 != nullptr);
    const uint32_t vendor = d0->properties().vendorID;
    const bool diag = d0->features().device_diagnostic_checkpoints;
    const bool nv = vendor == 0x10de;
    std::printf("    device: %s, vendor 0x%04x, diagnostic checkpoints %d, trace %d\n", d0->properties().deviceName, vendor, diag ? 1 : 0,
                nxrt::gfx::gputrace::on() ? 1 : 0);
    CHECK_EQ(d0->validation_enabled(), true);
    if (!diag) {
        check_validation(*d0, "no checkpoints");
        d0.reset();
        nxtest::skip("this GPU advertises neither VK_NV_device_diagnostic_checkpoints nor VK_AMD_buffer_marker");
        return;
    }
    CHECK(!nxrt::gfx::gputrace::on());
    CHECK(submit_marker_and_barrier(*d0, "default marker"));
    const std::string q0 = d0->query_checkpoints();
    std::printf("    default checkpoints: %.240s\n", q0.c_str());
    if (!nv) CHECK(q0.find("default marker") != std::string::npos);
    else if (!q0.empty()) CHECK(q0.find("default marker") != std::string::npos);
    CHECK(check_validation(*d0, "default checkpoints"));
    d0.reset();

    nxrt::config_clear();
    nxrt::config_set("nvn", "gpu_trace", "1");
    std::unique_ptr<Device> d1 = make_device(&dd);
    REQUIRE(d1 != nullptr);
    const bool marker_path = nxrt::gfx::gputrace::on();
    std::printf("    trace on: marker path %d, checkpoints %d\n", marker_path ? 1 : 0, d1->features().device_diagnostic_checkpoints ? 1 : 0);
    if (!nv && d1->features().device_diagnostic_checkpoints) {
        CHECK(marker_path);
        CHECK(submit_marker_and_barrier(*d1, "traced marker"));
        const std::string q1 = d1->query_checkpoints();
        std::printf("    traced checkpoints: %.600s\n", q1.c_str());
        CHECK(q1.find("GPU started #") != std::string::npos);
        CHECK(q1.find("PipelineBarrier2") != std::string::npos);
        CHECK(q1.find("traced marker") != std::string::npos);
        CHECK(check_validation(*d1, "trace on"));
    } else {
        CHECK(!marker_path);
        CHECK(submit_marker_and_barrier(*d1, "native checkpoint"));
        const std::string q1 = d1->query_checkpoints();
        std::printf("    native checkpoints: %.240s\n", q1.c_str());
        if (!q1.empty()) CHECK(q1.find("native checkpoint") != std::string::npos);
        CHECK(check_validation(*d1, "trace requested on native checkpoints"));
    }
    d1.reset();
    CHECK(!nxrt::gfx::gputrace::on());

    // A second device must install and remove the hooks cleanly after the first teardown.
    nxrt::config_clear();
    nxrt::config_set("nvn", "gpu_trace", "1");
    std::unique_ptr<Device> d2 = make_device(&dd);
    REQUIRE(d2 != nullptr);
    const bool marker_path2 = nxrt::gfx::gputrace::on();
    if (!nv && d2->features().device_diagnostic_checkpoints) {
        CHECK(marker_path2);
        CHECK(submit_marker_and_barrier(*d2, "second traced marker"));
        const std::string q2 = d2->query_checkpoints();
        std::printf("    second device traced checkpoints: %.360s\n", q2.c_str());
        CHECK(q2.find("PipelineBarrier2") != std::string::npos);
        CHECK(q2.find("second traced marker") != std::string::npos);
    } else {
        CHECK(!marker_path2);
    }
    CHECK(check_validation(*d2, "second device"));
    d2.reset();
    CHECK(!nxrt::gfx::gputrace::on());
    nxrt::config_clear();
}
