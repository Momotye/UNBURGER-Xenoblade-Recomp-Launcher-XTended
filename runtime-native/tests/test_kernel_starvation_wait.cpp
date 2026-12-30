// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic coverage for the Linux starvation-guard wait decision.
#include "test_framework.h"

#include "../src/kernel/starvation_wait.h"

#include <array>
#include <cstdint>

NXTEST_GROUP(kernel_starvation_wait)

namespace {

namespace swait = nxrt::kernel::starvation_wait;

constexpr uint32_t kFull = swait::kStatValid | swait::kSchedstatValid | swait::kCtxtValid | swait::kStartValid;

swait::Sample make_sample(uint64_t identity = 42, uint64_t cpu = 100000, uint64_t wait = 50, uint64_t runtime = 1000,
                          uint64_t slices = 5, uint64_t switches = 7, uint32_t valid = kFull, bool ready = true) {
    swait::Sample s;
    s.ready = ready;
    s.valid = valid;
    s.identity = identity;
    s.cpu_100ns = cpu;
    s.wait_ms = wait;
    s.runtime_ns = runtime;
    s.slices = slices;
    s.switches = switches;
    return s;
}

std::array<swait::Sample, 3> quiet_window() {
    std::array<swait::Sample, 3> w;
    for (auto& s : w) s = make_sample();
    return w;
}

}  // namespace

NXTEST(needs_full_poll_window) {
    auto w = quiet_window();
    CHECK_EQ(swait::decide(w.data(), 2, 3, 50), swait::Decision::None);
    CHECK_EQ(swait::decide(w.data(), 3, 3, 50), swait::Decision::OngoingNoProgress);
}

NXTEST(detects_ongoing_wait_without_progress) {
    auto w = quiet_window();
    for (auto& s : w) s = make_sample(42, 0, 40, 0, 0, 0);
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::OngoingNoProgress);
}

NXTEST(detects_completed_runqueue_growth) {
    auto w = quiet_window();
    w[0].wait_ms = 100;
    w[1].wait_ms = 160;
    w[2].wait_ms = 200;
    w[1].runtime_ns = 2000;
    w[2].runtime_ns = 3000;
    w[2].slices = 6;
    w[2].switches = 8;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::CompletedRunqueue);

    for (auto& s : w) s.valid &= ~swait::kCtxtValid;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::CompletedRunqueue);

    w[0].wait_ms = 100;
    w[1].wait_ms = 150;
    w[2].wait_ms = 199;
    w[1].runtime_ns = 2000;
    w[2].runtime_ns = 3000;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::None);
}

NXTEST(rejects_wait_growth_with_a_gap) {
    auto w = quiet_window();
    w[0].wait_ms = 100;
    w[1].wait_ms = 160;
    w[2].wait_ms = 200;
    w[1].ready = false;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::None);

    auto first = w;
    first[1].ready = true;
    first[0].ready = false;
    CHECK_EQ(swait::decide(first.data(), first.size(), 3, 50), swait::Decision::None);
}

NXTEST(rejects_running_thread_progress) {
    auto w = quiet_window();
    w[1].runtime_ns = 2000;
    w[2].runtime_ns = 3000;
    w[1].slices = 6;
    w[2].slices = 7;
    w[1].switches = 8;
    w[2].switches = 9;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::None);

    auto runtime_only = quiet_window();
    runtime_only[2].runtime_ns = 1001;
    CHECK_EQ(swait::decide(runtime_only.data(), runtime_only.size(), 3, 50), swait::Decision::None);

    auto slice_only = quiet_window();
    slice_only[2].slices = 6;
    CHECK_EQ(swait::decide(slice_only.data(), slice_only.size(), 3, 50), swait::Decision::None);

    auto stat_cpu_only = quiet_window();
    stat_cpu_only[1].cpu_100ns = 150000;
    stat_cpu_only[2].cpu_100ns = 200000;
    CHECK_EQ(swait::decide(stat_cpu_only.data(), stat_cpu_only.size(), 3, 50), swait::Decision::None);
}

NXTEST(rejects_sleep_or_wake_between_polls) {
    auto w = quiet_window();
    w[1].switches = 8;
    w[2].switches = 9;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::None);
}

NXTEST(rejects_missing_or_malformed_counters) {
    auto mixed = quiet_window();
    mixed[1].valid = (mixed[1].valid | swait::kSchedstatMissing) & ~swait::kSchedstatValid;
    CHECK_EQ(swait::decide(mixed.data(), mixed.size(), 3, 50), swait::Decision::None);

    auto malformed = quiet_window();
    malformed[1].valid &= ~(swait::kSchedstatValid | swait::kSchedstatMissing);
    CHECK_EQ(swait::decide(malformed.data(), malformed.size(), 3, 50), swait::Decision::None);

    auto ctxt = quiet_window();
    ctxt[1].valid &= ~swait::kCtxtValid;
    CHECK_EQ(swait::decide(ctxt.data(), ctxt.size(), 3, 50), swait::Decision::None);

    auto completed = quiet_window();
    completed[0].wait_ms = 100;
    completed[1].wait_ms = 160;
    completed[2].wait_ms = 200;
    completed[1].valid &= ~(swait::kSchedstatValid | swait::kSchedstatMissing);
    CHECK_EQ(swait::decide(completed.data(), completed.size(), 3, 50), swait::Decision::None);
}

NXTEST(rejects_missing_stat_or_identity) {
    auto stat = quiet_window();
    stat[1].valid &= ~swait::kStatValid;
    CHECK_EQ(swait::decide(stat.data(), stat.size(), 3, 50), swait::Decision::None);

    auto start = quiet_window();
    start[1].valid &= ~swait::kStartValid;
    CHECK_EQ(swait::decide(start.data(), start.size(), 3, 50), swait::Decision::None);

    auto reused = quiet_window();
    reused[1].identity = 43;
    CHECK_EQ(swait::decide(reused.data(), reused.size(), 3, 50), swait::Decision::None);
}

NXTEST(rejects_reset_counters) {
    auto runtime = quiet_window();
    runtime[1].runtime_ns = 500;
    runtime[2].runtime_ns = 1000;
    CHECK_EQ(swait::decide(runtime.data(), runtime.size(), 3, 50), swait::Decision::None);

    auto slices = quiet_window();
    slices[1].slices = 4;
    slices[2].slices = 5;
    CHECK_EQ(swait::decide(slices.data(), slices.size(), 3, 50), swait::Decision::None);

    auto switches = quiet_window();
    switches[1].switches = 6;
    switches[2].switches = 7;
    CHECK_EQ(swait::decide(switches.data(), switches.size(), 3, 50), swait::Decision::None);

    auto wait = quiet_window();
    wait[0].wait_ms = 100;
    wait[1].wait_ms = 160;
    wait[2].wait_ms = 150;
    CHECK_EQ(swait::decide(wait.data(), wait.size(), 3, 50), swait::Decision::None);

    auto completed_reset = quiet_window();
    completed_reset[0].wait_ms = 100;
    completed_reset[1].wait_ms = 160;
    completed_reset[2].wait_ms = 200;
    completed_reset[1].runtime_ns = 500;
    completed_reset[2].runtime_ns = 1000;
    CHECK_EQ(swait::decide(completed_reset.data(), completed_reset.size(), 3, 50), swait::Decision::None);
}

NXTEST(preserves_unavailable_schedstat_fallback) {
    auto w = quiet_window();
    for (auto& s : w) s.valid = swait::kStatValid | swait::kStartValid | swait::kSchedstatMissing;
    w[0].cpu_100ns = 0;
    w[1].cpu_100ns = 50000;
    w[2].cpu_100ns = 100000;
    CHECK_EQ(swait::decide(w.data(), w.size(), 3, 50), swait::Decision::CpuFallback);

    auto high = w;
    high[1].cpu_100ns = 150000;
    high[2].cpu_100ns = 300000;
    CHECK_EQ(swait::decide(high.data(), high.size(), 3, 50), swait::Decision::None);

    auto malformed = w;
    for (auto& s : malformed) s.valid = swait::kStatValid | swait::kStartValid;
    CHECK_EQ(swait::decide(malformed.data(), malformed.size(), 3, 50), swait::Decision::None);

    auto reset = w;
    reset[0].cpu_100ns = 200000;
    reset[1].cpu_100ns = 100000;
    reset[2].cpu_100ns = 200000;
    CHECK_EQ(swait::decide(reset.data(), reset.size(), 3, 50), swait::Decision::None);
}
