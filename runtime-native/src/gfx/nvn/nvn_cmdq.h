// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] record_thread: the render thread decides what to draw and a second thread makes the Vulkan recording calls.
// The replay calls vkCmd* as before. start() replaces those pointers with functions that copy the arguments into a ring; the record
// thread takes them out in order and calls the driver. Only command buffers opened with begin() on the render thread are queued;
// every other command buffer, and every other thread, goes straight to the driver. A session has one producer thread: begin()
// claims it and rejects another thread, and stop() is called after the producer has stopped recording.
#pragma once
#include <cstddef>
#include <cstdint>

#include <volk.h>

namespace nxrt::nvn::be::gpu::cmdq {

void start(VkDevice dev, uint32_t vendor);   // vendor: the default of [nvn] record_thread
bool stop();   // producer quiesced: drains every queued record before restoring hooks; false on worker failure
bool active();                                // the record thread is running and accepting queued recording calls
bool failed();                                // the worker stopped or a recording command was dropped

// Only one producer thread may open command buffers in a session; begin() fails closed on a second thread or after
// a worker failure. begin()/end() synchronize with the record thread and return the driver result.
VkResult begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi);   // `bi` without pNext or inheritance
VkResult end(VkCommandBuffer cb);
// Waits until the queued records present when called have reached the driver. False when the worker failed or the
// call came from the record thread with work still pending. Needed before a command buffer is submitted, before its
// pool is touched and before code that records without these pointers (an SDK) gets one.
bool sync();
// sync(), and forgets the command buffers that were left open (their pool is about to be reset).
bool abandon();

// These two descriptor-template calls take their data size from the template.
void push_template(VkCommandBuffer cb, VkDescriptorUpdateTemplate tpl, VkPipelineLayout layout, uint32_t set, const void* data, size_t bytes);
void update_template(VkDevice dev, VkDescriptorSet ds, VkDescriptorUpdateTemplate tpl, const void* data, size_t bytes);

// Test-only seams used by synthetic tests; the test objects compile them in with NXRT_CMD_TEST_HOOKS.
#if defined(NXRT_CMD_TEST_HOOKS) && NXRT_CMD_TEST_HOOKS
void test_set_next_begin_result(VkResult r);
void test_set_next_end_result(VkResult r);
void test_arm_worker_failure(int64_t after_records);   // further records; -1 disables
uint64_t test_records_recorded();
bool test_worker_waiting();
bool test_is_queued(VkCommandBuffer cb);
void test_set_worker_pause(bool pause);
uint64_t test_sync_waiters();
void test_expect_records_before_direct_update(uint64_t records);
void test_clear_direct_update_expectation();
uint64_t test_order_violations();
#endif

}  // namespace nxrt::nvn::be::gpu::cmdq
