// SPDX-License-Identifier: GPL-3.0-or-later
// Host processor placement helpers for [sched] render_place and bg_cpus. The pure planner is shared by the runtime and
// the host tests; the platform queries and the thread-affinity calls live in src/kernel/sched.cpp and host_place.cpp.
#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::kernel {

struct SchedPlaceInput {
    uint64_t process_mask = 0;       // processors this process may run on
    uint64_t guest_pool = 0;         // processors the guest threads may use (SchedInfo::pool)
    const uint64_t* core_masks = 0;  // physical cores as full SMT sibling masks
    size_t core_count = 0;
    bool cpuset_restricted = false;  // the process mask is a proper subset of the host topology
    bool want_bg = false;            // compute a spare mask for background workers
    bool want_render = false;        // choose a dedicated spare core for nvn-render
};

struct SchedPlacePlan {
    uint64_t bg_mask = 0;            // 0: leave background workers unrestricted
    uint64_t render_mask = 0;        // 0: leave the render thread where it is
    int render_core = -1;            // index into core_masks of the chosen render core
    size_t spare_cores = 0;          // spare physical cores left after excluding CPU 0 and the render core
};

// Chooses spare physical cores outside guest_pool. More than 8 physical cores are required, the process affinity must
// not be restricted, and the physical core holding processor 0 is left out. A core counts as used when any of its
// hardware threads is in guest_pool. Background workers use all remaining spare cores; render placement takes the
// spare core with the lowest processor number and leaves it out of bg_mask.
inline SchedPlacePlan sched_place_plan(const SchedPlaceInput& in) {
    SchedPlacePlan out;
    if (!in.core_masks || !in.core_count || !in.process_mask || !in.guest_pool || in.cpuset_restricted) return out;
    struct SpareCore { uint64_t mask; int index; };
    std::vector<SpareCore> spare;
    size_t usable_cores = 0;
    for (size_t i = 0; i < in.core_count; ++i) {
        const uint64_t m = in.core_masks[i] & in.process_mask;
        if (!m) continue;
        ++usable_cores;
        if (m & 1ull) continue;                           // the physical core holding processor 0 carries the host's interrupt work
        if ((m & in.guest_pool) == 0) spare.push_back({m, static_cast<int>(i)});
    }
    if (usable_cores <= 8) return out;
    if (spare.empty()) return out;
    size_t render_idx = spare.size();
    if (in.want_render) {
        render_idx = 0;
        for (size_t i = 1; i < spare.size(); ++i) {
            if (std::countr_zero(spare[i].mask) < std::countr_zero(spare[render_idx].mask)) render_idx = i;
        }
        out.render_mask = spare[render_idx].mask;
        out.render_core = spare[render_idx].index;
    }
    out.spare_cores = spare.size() - (render_idx < spare.size() ? 1 : 0);
    if (in.want_bg) {
        uint64_t mask = 0;
        for (size_t i = 0; i < spare.size(); ++i)
            if (i != render_idx) mask |= spare[i].mask;
        out.bg_mask = mask;
    }
    return out;
}

// Picks one processor from each distinct physical core that intersects `usable`, ordered by processor number descending
// (the highest-numbered usable processor of each core). Writes up to count single-bit masks to out and returns how many
// were written; fewer than count when usable spans fewer physical cores.
inline int sched_select_ideal_cores(uint64_t usable, const uint64_t* core_masks, size_t core_count, int count, uint64_t* out) {
    if (!usable || !core_masks || !core_count || count <= 0 || !out) return 0;
    std::vector<uint64_t> picks;
    picks.reserve(core_count);
    for (size_t i = 0; i < core_count; ++i) {
        const uint64_t m = core_masks[i] & usable;
        if (m) picks.push_back(1ull << (63 - std::countl_zero(m)));
    }
    std::sort(picks.begin(), picks.end(), [](uint64_t a, uint64_t b) { return a > b; });
    picks.erase(std::unique(picks.begin(), picks.end()), picks.end());
    int n = 0;
    for (uint64_t p : picks) {
        if (n >= count) break;
        out[n++] = p;
    }
    return n;
}

// [sched] bg_cpus = auto: spare-processor mask for background workers on Linux; 0 leaves them unrestricted.
uint64_t sched_background_mask();
// Applies sched_background_mask() to the calling thread (Linux). True when a mask was applied.
bool sched_apply_background_affinity();
// Diagnostic snapshot: one record per background thread role that called sched_apply_background_affinity() (Linux).
struct HostThreadPlacement {
    std::string role;
    uint32_t host_tid = 0;
};
std::vector<HostThreadPlacement> sched_background_placements();
// [sched] render_place = auto: dedicated spare-core mask for nvn-render; 0 when no spare core is available.
uint64_t sched_auto_render_mask(int* core_index = nullptr);

}  // namespace nxrt::kernel
