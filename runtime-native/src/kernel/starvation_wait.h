// SPDX-License-Identifier: GPL-3.0-or-later
// Linux starvation-wait decision shared by the guard and its deterministic tests.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nxrt::kernel::starvation_wait {

// Sample validity bits filled by win_compat_sysinfo.cpp. A missing counter is marked invalid rather than trusted as zero.
constexpr uint32_t kStatValid = 1u << 0;
constexpr uint32_t kSchedstatValid = 1u << 1;
constexpr uint32_t kSchedstatMissing = 1u << 2;
constexpr uint32_t kCtxtValid = 1u << 3;
constexpr uint32_t kStartValid = 1u << 4;
constexpr uint32_t kOngoingValid = kStatValid | kSchedstatValid | kCtxtValid | kStartValid;
constexpr uint32_t kRunDelayUnknown = 0xffffffffu;
constexpr uint32_t kContextSwitchesUnknown = 0xffffffffu;

struct Sample {
    bool ready = false;
    uint32_t valid = 0;
    uint64_t identity = 0;     // /proc/<tid>/stat starttime
    uint64_t cpu_100ns = 0;    // rounded /proc stat CPU time; cross-check for stale schedstat samples
    uint64_t wait_ms = 0;      // cumulative runqueue delay
    uint64_t runtime_ns = 0;   // schedstat runtime
    uint64_t slices = 0;       // schedstat run slices
    uint64_t switches = 0;     // validated voluntary + nonvoluntary context switches
};

enum class Decision { None, CompletedRunqueue, OngoingNoProgress, CpuFallback };

// Decide from the last need_polls samples of one thread's guard history. sample_at returns
// nullptr when that snapshot has no record for the thread.
template <class SampleAt>
inline Decision decide_samples(size_t count, int need_polls, int poll_ms, SampleAt sample_at) {
    if (need_polls < 2 || poll_ms <= 0) return Decision::None;
    const size_t window = static_cast<size_t>(need_polls);
    if (count < window) return Decision::None;
    const size_t base = count - window;
    const Sample* first = sample_at(base);
    if (!first || !first->ready || (first->valid & (kStatValid | kStartValid)) != (kStatValid | kStartValid))
        return Decision::None;
    for (size_t i = 1; i < window; ++i) {
        const Sample* cur = sample_at(base + i);
        if (!cur || !cur->ready || (cur->valid & (kStatValid | kStartValid)) != (kStatValid | kStartValid) ||
            cur->identity != first->identity)
            return Decision::None;
    }
    const Sample* last = sample_at(base + window - 1);
    if (!last) return Decision::None;

    bool all_sched_valid = true;
    bool all_sched_missing = true;
    for (size_t i = 0; i < window; ++i) {
        const Sample* cur = sample_at(base + i);
        if (!cur) return Decision::None;
        all_sched_valid = all_sched_valid && (cur->valid & kSchedstatValid) != 0;
        all_sched_missing = all_sched_missing && (cur->valid & kSchedstatMissing) != 0;
    }
    const uint64_t need_delay_ms = static_cast<uint64_t>(window - 1) * static_cast<uint64_t>(poll_ms);
    if (all_sched_valid) {
        bool wait_monotone = true;
        bool sched_monotone = true;
        const Sample* prev = first;
        for (size_t i = 1; i < window; ++i) {
            const Sample* cur = sample_at(base + i);
            if (!cur) return Decision::None;
            if (cur->wait_ms < prev->wait_ms) wait_monotone = false;
            if (cur->runtime_ns < prev->runtime_ns || cur->slices < prev->slices ||
                cur->cpu_100ns < prev->cpu_100ns)
                sched_monotone = false;
            if ((cur->valid & kCtxtValid) && (prev->valid & kCtxtValid) && cur->switches < prev->switches)
                sched_monotone = false;
            prev = cur;
        }
        if (wait_monotone && sched_monotone && last->wait_ms - first->wait_ms >= need_delay_ms)
            return Decision::CompletedRunqueue;

        bool full_proof = true;
        for (size_t i = 0; i < window; ++i) {
            const Sample* cur = sample_at(base + i);
            if (!cur || (cur->valid & kOngoingValid) != kOngoingValid) full_proof = false;
        }
        if (full_proof) {
            bool monotone = true;
            const Sample* prev = first;
            for (size_t i = 1; i < window; ++i) {
                const Sample* cur = sample_at(base + i);
                if (!cur) return Decision::None;
                if (cur->runtime_ns < prev->runtime_ns || cur->slices < prev->slices ||
                    cur->switches < prev->switches || cur->cpu_100ns < prev->cpu_100ns ||
                    cur->wait_ms < prev->wait_ms) {
                    monotone = false;
                    break;
                }
                prev = cur;
            }
            if (monotone && last->runtime_ns == first->runtime_ns && last->slices == first->slices &&
                last->switches == first->switches && last->cpu_100ns == first->cpu_100ns)
                return Decision::OngoingNoProgress;
        }
        return Decision::None;
    }
    if (all_sched_missing) {
        bool cpu_monotone = true;
        const Sample* prev = first;
        for (size_t i = 1; i < window; ++i) {
            const Sample* cur = sample_at(base + i);
            if (!cur) return Decision::None;
            if (cur->cpu_100ns < prev->cpu_100ns) cpu_monotone = false;
            prev = cur;
        }
        if (cpu_monotone && last->cpu_100ns - first->cpu_100ns < need_delay_ms * 10000ull / 4ull)
            return Decision::CpuFallback;
    }
    return Decision::None;
}

inline Decision decide(const Sample* samples, size_t count, int need_polls, int poll_ms) {
    if (!samples) return Decision::None;
    return decide_samples(count, need_polls, poll_ms, [samples](size_t i) -> const Sample* { return &samples[i]; });
}

}  // namespace nxrt::kernel::starvation_wait
