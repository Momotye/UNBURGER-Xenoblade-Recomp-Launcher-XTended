// SPDX-License-Identifier: GPL-3.0-or-later
// Host placement planning for [sched] render_place and bg_cpus (include/nxrt/sched_place.h): spare-core selection from
// process affinity and physical-core masks, CPU 0 exclusion, render-core reservation and the small-host/cpuset fallbacks.
#include <cstdint>

#include "nxrt/sched_place.h"
#include "test_framework.h"

NXTEST_GROUP(kernel_sched_place)

using nxrt::kernel::sched_place_plan;
using nxrt::kernel::SchedPlaceInput;
using nxrt::kernel::SchedPlacePlan;

namespace {

constexpr uint64_t bit(int cpu) { return 1ull << cpu; }

// 12 physical cores with SMT pairs (cpu, cpu+16); the process may use all 24 hardware threads.
std::vector<uint64_t> smt12_cores() {
    std::vector<uint64_t> cores;
    for (int i = 0; i < 12; ++i) cores.push_back(bit(i) | bit(i + 16));
    return cores;
}

uint64_t all_of(const std::vector<uint64_t>& cores) {
    uint64_t m = 0;
    for (uint64_t c : cores) m |= c;
    return m;
}

// 16 physical cores with SMT pairs (cpu, cpu+16): the topology of a 32-thread host.
std::vector<uint64_t> smt16_cores() {
    std::vector<uint64_t> cores;
    for (int i = 0; i < 16; ++i) cores.push_back(bit(i) | bit(i + 16));
    return cores;
}

}  // namespace

NXTEST(auto_placement_uses_spare_cores_and_excludes_cpu0) {
    const std::vector<uint64_t> cores = smt12_cores();
    // Guest pool uses cores 1..6; cores 0, 7..11 are spare, CPU 0's core is dropped because other spare cores remain.
    uint64_t guest = 0;
    for (int i = 1; i <= 6; ++i) guest |= bit(i) | bit(i + 16);
    SchedPlaceInput in;
    in.process_mask = all_of(cores);
    in.guest_pool = guest;
    in.core_masks = cores.data();
    in.core_count = cores.size();
    in.want_bg = true;
    in.want_render = true;
    const SchedPlacePlan plan = sched_place_plan(in);
    // Spare cores after CPU 0 exclusion: 7..11 (5 cores). Render takes core 7; background gets cores 8..11.
    CHECK_EQ(plan.render_core, 7);
    CHECK_EQ(plan.render_mask, cores[7]);
    uint64_t expect_bg = 0;
    for (int i = 8; i <= 11; ++i) expect_bg |= cores[i];
    CHECK_EQ(plan.bg_mask, expect_bg);
    CHECK_EQ(plan.spare_cores, 4u);
    CHECK_EQ(plan.bg_mask & guest, 0ull);
    CHECK_EQ(plan.bg_mask & plan.render_mask, 0ull);
}

NXTEST(background_only_takes_all_spare_cores) {
    const std::vector<uint64_t> cores = smt12_cores();
    uint64_t guest = 0;
    for (int i = 1; i <= 6; ++i) guest |= cores[i];
    SchedPlaceInput in;
    in.process_mask = all_of(cores);
    in.guest_pool = guest;
    in.core_masks = cores.data();
    in.core_count = cores.size();
    in.want_bg = true;
    const SchedPlacePlan plan = sched_place_plan(in);
    CHECK_EQ(plan.render_mask, 0ull);
    CHECK_EQ(plan.render_core, -1);
    uint64_t expect = 0;
    for (int i = 7; i <= 11; ++i) expect |= cores[i];
    CHECK_EQ(plan.bg_mask, expect);
    CHECK_EQ(plan.spare_cores, 5u);
}

NXTEST(small_host_and_restricted_cpuset_fall_back_to_unrestricted) {
    std::vector<uint64_t> cores8;
    for (int i = 0; i < 8; ++i) cores8.push_back(bit(i));
    uint64_t guest = 0;
    for (int i = 1; i <= 4; ++i) guest |= bit(i);
    SchedPlaceInput in;
    in.process_mask = all_of(cores8);
    in.guest_pool = guest;
    in.core_masks = cores8.data();
    in.core_count = cores8.size();
    in.want_bg = in.want_render = true;
    SchedPlacePlan plan = sched_place_plan(in);
    CHECK_EQ(plan.bg_mask, 0ull);
    CHECK_EQ(plan.render_mask, 0ull);

    const std::vector<uint64_t> cores = smt12_cores();
    in.process_mask = all_of(cores);
    in.guest_pool = cores[1] | cores[2];
    in.core_masks = cores.data();
    in.core_count = cores.size();
    in.cpuset_restricted = true;
    plan = sched_place_plan(in);
    CHECK_EQ(plan.bg_mask, 0ull);
    CHECK_EQ(plan.render_mask, 0ull);

    // All cores in the guest pool: no spare core, no placement.
    in.cpuset_restricted = false;
    in.guest_pool = all_of(cores);
    plan = sched_place_plan(in);
    CHECK_EQ(plan.bg_mask, 0ull);
    CHECK_EQ(plan.render_mask, 0ull);
}

NXTEST(smt16_guest_pool_0xfe00fe_places_render_on_core8_and_bg_on_spare_cores) {
    const std::vector<uint64_t> cores = smt16_cores();
    SchedPlaceInput in;
    in.process_mask = all_of(cores);   // all 32 hardware threads
    in.guest_pool = 0xfe00feull;       // cores 1..7: bits 1..7 and their SMT siblings 17..23
    in.core_masks = cores.data();
    in.core_count = cores.size();
    in.want_bg = true;
    in.want_render = true;
    const SchedPlacePlan plan = sched_place_plan(in);
    CHECK_EQ(plan.render_core, 8);
    CHECK_EQ(plan.render_mask, 0x1000100ull);   // core 8: bits 8 and 24
    CHECK_EQ(plan.bg_mask, 0xfe00fe00ull);      // cores 9..15: bits 9..15 and 25..31
    CHECK_EQ(plan.spare_cores, 7u);
    CHECK_EQ(plan.bg_mask & in.guest_pool, 0ull);
    CHECK_EQ(plan.bg_mask & plan.render_mask, 0ull);
    CHECK_EQ(plan.render_mask & in.guest_pool, 0ull);
}

NXTEST(ideal_cores_choose_one_processor_per_physical_core) {
    const std::vector<uint64_t> cores = smt16_cores();
    uint64_t out[6] = {};
    // 0xfe00fe is cores 1..7 with SMT pairs (cpu, cpu+16): six guest cores take bits 23..18, one from each core 7..2.
    const int n = nxrt::kernel::sched_select_ideal_cores(0xfe00feull, cores.data(), cores.size(), 6, out);
    CHECK_EQ(n, 6);
    const uint64_t want[6] = {1ull << 23, 1ull << 22, 1ull << 21, 1ull << 20, 1ull << 19, 1ull << 18};
    for (int i = 0; i < 6; ++i) CHECK_EQ(out[i], want[i]);
    // Every pick is one bit inside the mask, and no two picks share a physical core.
    for (int i = 0; i < 6; ++i) {
        CHECK((out[i] & 0xfe00feull) == out[i]);
        CHECK(out[i] && (out[i] & (out[i] - 1)) == 0);
        for (int j = i + 1; j < 6; ++j) {
            CHECK(out[i] != out[j]);
            for (uint64_t c : cores) CHECK(!((out[i] & c) && (out[j] & c)));
        }
    }
    // Adjacent SMT siblings (2i, 2i+1) keep the previous top-down every-second masks: bits 7, 5, 3 for three cores.
    std::vector<uint64_t> adjacent;
    for (int i = 0; i < 8; ++i) adjacent.push_back((1ull << (2 * i)) | (1ull << (2 * i + 1)));
    uint64_t adj_out[3] = {};
    CHECK_EQ(nxrt::kernel::sched_select_ideal_cores(0xffull, adjacent.data(), adjacent.size(), 3, adj_out), 3);
    CHECK_EQ(adj_out[0], 1ull << 7);
    CHECK_EQ(adj_out[1], 1ull << 5);
    CHECK_EQ(adj_out[2], 1ull << 3);
    // All eight cores selected in descending order, and fewer physical cores than requested returns only those found.
    uint64_t eight[8] = {};
    CHECK_EQ(nxrt::kernel::sched_select_ideal_cores(0xffffull, adjacent.data(), adjacent.size(), 8, eight), 8);
    for (int i = 0; i < 8; ++i) CHECK_EQ(eight[i], 1ull << (15 - 2 * i));
    uint64_t four[6] = {};
    std::vector<uint64_t> four_cores(adjacent.begin(), adjacent.begin() + 4);
    CHECK_EQ(nxrt::kernel::sched_select_ideal_cores(0xffffull, four_cores.data(), four_cores.size(), 6, four), 4);
}

NXTEST(cpu0_core_is_not_used_when_no_other_spare_core_remains) {
    const std::vector<uint64_t> cores = smt12_cores();
    uint64_t guest = 0;
    for (int i = 1; i < 12; ++i) guest |= cores[i];
    SchedPlaceInput in;
    in.process_mask = all_of(cores);
    in.guest_pool = guest;
    in.core_masks = cores.data();
    in.core_count = cores.size();
    in.want_bg = true;
    in.want_render = true;
    const SchedPlacePlan plan = sched_place_plan(in);
    CHECK_EQ(plan.render_core, -1);
    CHECK_EQ(plan.render_mask, 0ull);
    CHECK_EQ(plan.bg_mask, 0ull);
    CHECK_EQ(plan.spare_cores, 0u);
}
